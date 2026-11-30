#include "vex.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* Vex v3.0 Optimizing Native AArch64 Machine Code JIT Compiler
 * Passes:
 *   1. Live-across-call register allocation (caller-saved x9..x15 vs callee-saved x20..x27)
 *   2. Shrink-wrapping for early base-case returns before stack prologue
 *   3. Compare + Branch fusion (CMP + B.cond)
 *   4. Dead func-constant load elimination & OP_CALL + OP_MOV fusion
 *   5. Leaf-function zero-frame optimization
 *   6. Native IEEE-754 Float64 (FADD/FSUB/FMUL/FDIV/FNEG/FCMP/SCVTF)
 *   7. Direct PC-relative BL inter-function and recursive calls
 */

typedef struct {
    uint32_t *buf;
    uint32_t  len;
    uint32_t  cap;
    bool      oom;
} JitBuf;

static void jemit(JitBuf *jb, uint32_t insn) {
    if (jb->oom) return;
    if (jb->len >= jb->cap) {
        uint32_t ncap = jb->cap ? jb->cap * 2 : 512;
        uint32_t *nb = (uint32_t *)realloc(jb->buf, ncap * sizeof(uint32_t));
        if (!nb) { jb->oom = true; return; }
        jb->buf = nb;
        jb->cap = ncap;
    }
    jb->buf[jb->len++] = insn;
}

typedef struct {
    bool     is_leaf;
    bool     zero_frame;
    bool     uses_spill;
    bool     has_f64;
    uint32_t callee_pairs;
    uint8_t  reg_type[256]; /* 0=int, 1=f64 */
    int8_t   hw_map[256];   /* >=0: physical GPR (x10..x15 or x20..x27), -1: spill [x19, #off] */
} FuncJitInfo;

static void emit_mov_rr(JitBuf *jb, uint32_t xd, uint32_t xm) {
    if (xd == xm) return;
    jemit(jb, 0xAA0003E0u | (xm << 16) | xd);
}

static void emit_mov_imm64(JitBuf *jb, uint32_t xd, int64_t val) {
    if (val >= 0 && val <= 0xFFFF) {
        jemit(jb, 0xD2800000u | ((uint32_t)val << 5) | xd);
        return;
    }
    if (val < 0 && val >= -0x10000) {
        uint32_t inv = (uint32_t)(~val) & 0xFFFFu;
        jemit(jb, 0x92800000u | (inv << 5) | xd);
        return;
    }
    uint64_t u = (uint64_t)val;
    jemit(jb, 0xD2800000u | ((uint32_t)(u & 0xFFFFu) << 5) | xd);
    for (uint32_t hw = 1; hw < 4; hw++) {
        uint16_t chunk = (uint16_t)((u >> (hw * 16)) & 0xFFFFu);
        if (chunk != 0) {
            jemit(jb, 0xF2800000u | (hw << 21) | ((uint32_t)chunk << 5) | xd);
        }
    }
}

static void emit_ldr_uoff(JitBuf *jb, uint32_t xt, uint32_t xn, uint32_t byte_off) {
    uint32_t uimm12 = byte_off >> 3;
    jemit(jb, 0xF9400000u | ((uimm12 & 0xFFFu) << 10) | (xn << 5) | xt);
}

static void emit_str_uoff(JitBuf *jb, uint32_t xt, uint32_t xn, uint32_t byte_off) {
    uint32_t uimm12 = byte_off >> 3;
    jemit(jb, 0xF9000000u | ((uimm12 & 0xFFFu) << 10) | (xn << 5) | xt);
}

static void emit_stp_off(JitBuf *jb, uint32_t xt1, uint32_t xt2, uint32_t xn, int32_t byte_off) {
    int32_t simm7 = byte_off >> 3;
    jemit(jb, 0xA9000000u | (((uint32_t)simm7 & 0x7Fu) << 15) | (xt2 << 10) | (xn << 5) | xt1);
}

static void emit_ldp_off(JitBuf *jb, uint32_t xt1, uint32_t xt2, uint32_t xn, int32_t byte_off) {
    int32_t simm7 = byte_off >> 3;
    jemit(jb, 0xA9400000u | (((uint32_t)simm7 & 0x7Fu) << 15) | (xt2 << 10) | (xn << 5) | xt1);
}

static uint32_t load_vreg(JitBuf *jb, const FuncJitInfo *fi, uint8_t vreg, uint32_t scratch) {
    if (fi->hw_map[vreg] >= 0) return (uint32_t)fi->hw_map[vreg];
    emit_ldr_uoff(jb, scratch, 19, (uint32_t)vreg * 8u);
    return scratch;
}

static uint32_t dst_vreg(const FuncJitInfo *fi, uint8_t vreg, uint32_t scratch) {
    return (fi->hw_map[vreg] >= 0) ? (uint32_t)fi->hw_map[vreg] : scratch;
}

static void commit_vreg(JitBuf *jb, const FuncJitInfo *fi, uint8_t vreg, uint32_t src_hw) {
    if (fi->hw_map[vreg] >= 0) {
        emit_mov_rr(jb, (uint32_t)fi->hw_map[vreg], src_hw);
    } else {
        emit_str_uoff(jb, src_hw, 19, (uint32_t)vreg * 8u);
    }
}

static void load_vreg_f64(JitBuf *jb, const FuncJitInfo *fi, uint8_t vreg, uint32_t dd, uint32_t gpr_scratch) {
    uint32_t xsrc = load_vreg(jb, fi, vreg, gpr_scratch);
    if (fi->reg_type[vreg] == 1) {
        jemit(jb, 0x9E670000u | (xsrc << 5) | dd); /* FMOV Dd, Xn */
    } else {
        jemit(jb, 0x9E620000u | (xsrc << 5) | dd); /* SCVTF Dd, Xn */
    }
}

static void store_f64_vreg(JitBuf *jb, const FuncJitInfo *fi, uint8_t vreg, uint32_t ds, uint32_t gpr_scratch) {
    uint32_t xd = dst_vreg(fi, vreg, gpr_scratch);
    jemit(jb, 0x9E660000u | (ds << 5) | xd); /* FMOV Xd, Dn */
    if (fi->hw_map[vreg] < 0) {
        emit_str_uoff(jb, xd, 19, (uint32_t)vreg * 8u);
    }
}

enum {
    CC_EQ = 0x0, CC_NE = 0x1,
    CC_GE = 0xA, CC_LT = 0xB,
    CC_GT = 0xC, CC_LE = 0xD,
    CC_MI = 0x4, CC_LS = 0x9
};

static uint32_t op_to_cc(uint8_t op, bool is_f64) {
    if (!is_f64) {
        if (op == OP_EQ) return CC_EQ;
        if (op == OP_NE) return CC_NE;
        if (op == OP_LT || op == OP_LTI) return CC_LT;
        if (op == OP_LE) return CC_LE;
        if (op == OP_GT) return CC_GT;
        return CC_GE;
    } else {
        if (op == OP_EQ) return CC_EQ;
        if (op == OP_NE) return CC_NE;
        if (op == OP_LT || op == OP_LTI) return CC_MI;
        if (op == OP_LE) return CC_LS;
        if (op == OP_GT) return CC_GT;
        return CC_GE;
    }
}

static bool analyze_func_jit(VexProgram *prog, uint32_t fidx, FuncJitInfo *info) {
    memset(info, 0, sizeof(*info));
    for (int r = 0; r < 256; r++) info->hw_map[r] = -1;
    VexFunc *fn = &prog->funcs[fidx];
    if (fn->arity > 8 || fn->num_regs > 240) return false;
    info->is_leaf = true;
    uint32_t start = fn->code_offset;
    uint32_t end = start + fn->code_len;

    bool live_across_call[256] = {false};
    int32_t last_read[256];
    int32_t first_call = -1, last_call = -1;
    bool has_backward_jmp = false;
    for (int r = 0; r < 256; r++) last_read[r] = -1;

    for (uint32_t ip = start; ip < end; ip++) {
        uint64_t ins = prog->code[ip];
        uint8_t op = vex_op(ins), dst = vex_dst(ins), a = vex_a(ins), b = vex_b(ins);
        int32_t imm = vex_imm(ins);
        int32_t rel_ip = (int32_t)(ip - start);
        switch ((VexOp)op) {
            case OP_NOP: case OP_LOAD_BOOL: case OP_LOAD_NONE:
            case OP_RET_NONE:
                break;
            case OP_RET: case OP_HALT:
                last_read[dst] = rel_ip;
                break;
            case OP_JMP:
                if (imm < 0) has_backward_jmp = true;
                break;
            case OP_JMP_IF_FALSE: case OP_JMP_IF_TRUE:
                if (imm < 0) has_backward_jmp = true;
                last_read[dst] = rel_ip;
                break;
            case OP_LOADI:
                info->reg_type[dst] = 0;
                break;
            case OP_MOV:
                info->reg_type[dst] = info->reg_type[a];
                last_read[a] = rel_ip;
                break;
            case OP_LOADK:
                if ((uint32_t)imm >= prog->const_len) return false;
                if (prog->consts[imm].tag == VEX_TAG_FLOAT) {
                    info->reg_type[dst] = 1;
                    info->has_f64 = true;
                } else if (prog->consts[imm].tag == VEX_TAG_INT ||
                           prog->consts[imm].tag == VEX_TAG_BOOL ||
                           prog->consts[imm].tag == VEX_TAG_FUNC) {
                    info->reg_type[dst] = 0;
                } else {
                    return false;
                }
                break;
            case OP_ADD: case OP_SUB: case OP_MUL:
                last_read[a] = rel_ip; last_read[b] = rel_ip;
                if (info->reg_type[a] || info->reg_type[b]) {
                    info->reg_type[dst] = 1; info->has_f64 = true;
                } else {
                    info->reg_type[dst] = 0;
                }
                break;
            case OP_DIV:
                last_read[a] = rel_ip; last_read[b] = rel_ip;
                if (prog->lang == VEX_LANG_C || prog->lang == VEX_LANG_RUST) {
                    if (info->reg_type[a] || info->reg_type[b]) {
                        info->reg_type[dst] = 1; info->has_f64 = true;
                    } else {
                        info->reg_type[dst] = 0;
                    }
                } else {
                    info->reg_type[dst] = 1; info->has_f64 = true;
                }
                break;
            case OP_IDIV: case OP_MOD:
            case OP_BIT_AND: case OP_BIT_OR: case OP_BIT_XOR:
            case OP_SHL: case OP_SHR:
                last_read[a] = rel_ip; last_read[b] = rel_ip;
                if (info->reg_type[a] || info->reg_type[b]) return false;
                info->reg_type[dst] = 0;
                break;
            case OP_ADDI: case OP_SUBI: case OP_BIT_NOT:
                last_read[a] = rel_ip;
                if (info->reg_type[a]) return false;
                info->reg_type[dst] = 0;
                break;
            case OP_NEG:
                last_read[a] = rel_ip;
                info->reg_type[dst] = info->reg_type[a];
                break;
            case OP_NOT: case OP_LTI:
                last_read[a] = rel_ip;
                info->reg_type[dst] = 0;
                break;
            case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
                last_read[a] = rel_ip; last_read[b] = rel_ip;
                info->reg_type[dst] = 0;
                break;
            case OP_JMP_LT: case OP_JMP_LE:
                if (imm < 0) has_backward_jmp = true;
                last_read[dst] = rel_ip; last_read[a] = rel_ip;
                break;
            case OP_GET_GLOBAL:
                if ((uint32_t)imm >= prog->global_len) return false;
                {
                    bool found_fn = false;
                    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
                        if (prog->funcs[fi].name && prog->global_names[imm] &&
                            strcmp(prog->funcs[fi].name, prog->global_names[imm]) == 0) {
                            found_fn = true; break;
                        }
                    }
                    if (!found_fn) return false;
                }
                break;
            case OP_CALL:
                if (b > 8) return false;
                info->is_leaf = false;
                if (first_call < 0) first_call = rel_ip;
                last_call = rel_ip;
                for (uint32_t ai = 0; ai < b; ai++) last_read[dst + 1 + ai] = rel_ip;
                break;
            default:
                return false;
        }
    }

    if (info->is_leaf && fn->num_regs <= 6 && !info->has_f64) {
        info->zero_frame = true;
        for (uint32_t r = 0; r < fn->num_regs; r++) info->hw_map[r] = (int8_t)(10 + r);
        return true;
    }

    if (info->is_leaf) {
        /* Leaf with >6 regs or f64: map r0..r7 -> x20..x27 */
        uint32_t n = fn->num_regs < 8 ? fn->num_regs : 8;
        for (uint32_t r = 0; r < n; r++) info->hw_map[r] = (int8_t)(20 + r);
        info->uses_spill = (fn->num_regs > 8);
        info->callee_pairs = info->uses_spill ? (1 + (n + 1) / 2) : ((n + 1) / 2);
        return true;
    }

    /* Non-leaf: identify registers live across calls vs scratch-only registers!
     * Any register written before a call and read after a call (or in a loop with calls) gets x20..x27.
     * Temps only used between calls get caller-saved x10..x15! */
    for (uint32_t ip = start; ip < end; ip++) {
        uint64_t ins = prog->code[ip];
        uint8_t op = vex_op(ins), dst = vex_dst(ins);
        int32_t rel_ip = (int32_t)(ip - start);
        if (op == OP_CALL) {
            /* Result of call is written at rel_ip; if read after another call (or in loop), it's live across call */
            if (last_read[dst] > rel_ip && (rel_ip < last_call || has_backward_jmp)) {
                live_across_call[dst] = true;
            }
        } else if (op != OP_JMP && op != OP_JMP_IF_FALSE && op != OP_JMP_IF_TRUE &&
                   op != OP_JMP_LT && op != OP_JMP_LE && op != OP_RET && op != OP_RET_NONE && op != OP_HALT) {
            if (last_read[dst] > first_call && rel_ip < last_call) {
                live_across_call[dst] = true;
            }
            if (has_backward_jmp && last_read[dst] >= 0) {
                live_across_call[dst] = true;
            }
        }
    }
    for (uint32_t p_i = 0; p_i < fn->arity; p_i++) {
        if (last_read[p_i] > first_call || has_backward_jmp) live_across_call[p_i] = true;
    }

    uint32_t next_callee = 0; /* 0..7 -> x20..x27 */
    uint32_t next_caller = 0; /* 0..5 -> x10..x15 */
    for (uint32_t r = 0; r < fn->num_regs; r++) {
        if (live_across_call[r]) {
            if (next_callee < 8) info->hw_map[r] = (int8_t)(20 + next_callee++);
            else info->uses_spill = true;
        } else {
            if (next_caller < 6) info->hw_map[r] = (int8_t)(10 + next_caller++);
            else if (next_callee < 8) info->hw_map[r] = (int8_t)(20 + next_callee++);
            else info->uses_spill = true;
        }
    }
    if (info->uses_spill) info->callee_pairs = 1 + ((next_callee + 1) / 2);
    else info->callee_pairs = (next_callee + 1) / 2;
    if (info->callee_pairs > 5) info->callee_pairs = 5;
    return true;
}

typedef struct {
    uint32_t insn_idx;
    uint32_t target_bc_ip;
    uint32_t type; /* 0=B, 1=B.cond, 2=CBZ, 3=CBNZ */
    uint32_t aux;
} JitBranchFixup;

typedef struct {
    uint32_t insn_idx;
    uint32_t target_func;
} JitCallFixup;

static bool compile_all_jittable(VexProgram *prog) {
    bool *jittable = (bool *)calloc(prog->func_len ? prog->func_len : 1, sizeof(bool));
    FuncJitInfo *finfos = (FuncJitInfo *)calloc(prog->func_len ? prog->func_len : 1, sizeof(FuncJitInfo));
    bool any = false;
    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        jittable[fi] = analyze_func_jit(prog, fi, &finfos[fi]);
        if (jittable[fi]) any = true;
    }
    if (!any) { free(jittable); free(finfos); return false; }

    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        if (!jittable[fi]) continue;
        VexFunc *fn = &prog->funcs[fi];
        uint32_t start = fn->code_offset, end = start + fn->code_len;
        int32_t reg_fn[256];
        for (int r = 0; r < 256; r++) reg_fn[r] = -1;
        for (uint32_t ip = start; ip < end; ip++) {
            uint64_t ins = prog->code[ip];
            uint8_t op = vex_op(ins), dst = vex_dst(ins), a = vex_a(ins);
            int32_t imm = vex_imm(ins);
            if (op == OP_GET_GLOBAL) {
                int32_t found = -1;
                for (uint32_t fj = 0; fj < prog->func_len; fj++) {
                    if (prog->funcs[fj].name && prog->global_names[imm] &&
                        strcmp(prog->funcs[fj].name, prog->global_names[imm]) == 0) {
                        found = (int32_t)fj; break;
                    }
                }
                reg_fn[dst] = found;
            } else if (op == OP_LOADK && prog->consts[imm].tag == VEX_TAG_FUNC) {
                reg_fn[dst] = (int32_t)prog->consts[imm].val;
            } else if (op == OP_MOV) {
                reg_fn[dst] = reg_fn[a];
            } else if (op == OP_CALL) {
                if (reg_fn[a] < 0 || !jittable[reg_fn[a]] || finfos[reg_fn[a]].has_f64) {
                    jittable[fi] = false;
                    break;
                }
            }
        }
    }

    JitBuf jb = {0};
    uint32_t *func_start_idx = (uint32_t *)calloc(prog->func_len ? prog->func_len : 1, sizeof(uint32_t));
    JitCallFixup *call_fixups = NULL;
    uint32_t num_call_fixups = 0, cap_call_fixups = 0;

    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        if (!jittable[fi]) { prog->funcs[fi].jit_failed = true; continue; }
        VexFunc *fn = &prog->funcs[fi];
        const FuncJitInfo *finfo = &finfos[fi];
        func_start_idx[fi] = jb.len;

        uint32_t start = fn->code_offset;
        uint32_t len = fn->code_len;
        uint32_t *bc_to_jit = (uint32_t *)calloc(len + 1, sizeof(uint32_t));
        bool *is_target = (bool *)calloc(len + 1, sizeof(bool));
        JitBranchFixup *bfix = (JitBranchFixup *)calloc(len * 2 + 4, sizeof(JitBranchFixup));
        uint32_t nbfix = 0;

        for (uint32_t i = 0; i < len; i++) {
            uint64_t ins = prog->code[start + i];
            uint8_t op = vex_op(ins);
            if (op == OP_JMP || op == OP_JMP_IF_FALSE || op == OP_JMP_IF_TRUE || op == OP_JMP_LT || op == OP_JMP_LE) {
                int32_t t = (int32_t)i + 1 + vex_imm(ins);
                if (t >= 0 && (uint32_t)t <= len) is_target[t] = true;
            }
        }

        /* Pass: Shrink-wrapping check at i = 0 for non-leaf int functions!
         * Pattern A (4 insns): LOADI tmp, imm + CMP cmp, p_a, tmp + JMP_IF_FALSE cmp, +1 + RET ret_r
         * Pattern B (5 insns): MOV prev, p_a + LOADI tmp, imm + CMP cmp, prev, tmp + JMP_IF_FALSE cmp, +1 + RET ret_r
         */
        uint32_t shrink_skip = 0;
        if (!finfo->zero_frame && !finfo->has_f64 && fn->arity >= 1 && len >= 4) {
            uint32_t off_k = 0;
            uint8_t param_a = 255;
            if (vex_op(prog->code[start]) == OP_MOV && vex_a(prog->code[start]) < fn->arity && len >= 5 &&
                !is_target[1] && !is_target[2] && !is_target[3] && !is_target[4]) {
                param_a = vex_a(prog->code[start]);
                off_k = 1;
            } else if (!is_target[1] && !is_target[2] && !is_target[3]) {
                off_k = 0;
            } else {
                off_k = 99;
            }
            if (off_k <= 1) {
                uint64_t i0 = prog->code[start + off_k];
                uint64_t i1 = prog->code[start + off_k + 1];
                uint64_t i2 = prog->code[start + off_k + 2];
                uint64_t i3 = prog->code[start + off_k + 3];
                if (vex_op(i0) == OP_LOADI && vex_imm(i0) >= 0 && vex_imm(i0) <= 4095) {
                    uint8_t op1 = vex_op(i1);
                    uint8_t cmp_a = vex_a(i1);
                    bool a_ok = (off_k == 0) ? (cmp_a < fn->arity) : (cmp_a == vex_dst(prog->code[start]));
                    uint32_t real_a = (off_k == 0) ? cmp_a : param_a;
                    if ((op1 == OP_LT || op1 == OP_LE || op1 == OP_GT || op1 == OP_GE || op1 == OP_EQ || op1 == OP_NE) &&
                        vex_b(i1) == vex_dst(i0) && a_ok &&
                        vex_op(i2) == OP_JMP_IF_FALSE && vex_dst(i2) == vex_dst(i1) && vex_imm(i2) == 1 &&
                        vex_op(i3) == OP_RET && vex_dst(i3) < fn->arity) {
                        int32_t imm = vex_imm(i0);
                        jemit(&jb, 0xF100001Fu | ((uint32_t)imm << 10) | (real_a << 5));
                        uint32_t inv_cc = op_to_cc(op1, false) ^ 1u;
                        uint32_t b_pro = jb.len;
                        jemit(&jb, 0x54000000u);
                        emit_mov_rr(&jb, 0, vex_dst(i3));
                        jemit(&jb, 0xD65F03C0u);
                        int32_t off = (int32_t)jb.len - (int32_t)b_pro;
                        jb.buf[b_pro] = 0x54000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (inv_cc & 0xFu);
                        shrink_skip = off_k + 4;
                        for (uint32_t k = 0; k < shrink_skip; k++) bc_to_jit[k] = 0;
                    }
                }
            }
        }

        uint32_t saved_bytes = 0, spill_bytes = 0, frame_bytes = 0;
        if (!finfo->zero_frame) {
            saved_bytes = 16u + finfo->callee_pairs * 16u;
            spill_bytes = (finfo->uses_spill ? (fn->num_regs * 8u + 15u) & ~15u : 0u);
            frame_bytes = saved_bytes + spill_bytes;
            if (frame_bytes > 4080u) {
                free(bc_to_jit); free(is_target); free(bfix);
                prog->funcs[fi].jit_failed = true;
                continue;
            }
            jemit(&jb, 0xD10003FFu | ((frame_bytes & 0xFFFu) << 10));
            emit_stp_off(&jb, 29, 30, 31, 0);
            jemit(&jb, 0x910003FDu);
            uint32_t first_callee = finfo->uses_spill ? 19u : 20u;
            for (uint32_t pi = 0; pi < finfo->callee_pairs; pi++) {
                uint32_t r1 = first_callee + pi * 2u;
                uint32_t r2 = r1 + 1u;
                emit_stp_off(&jb, r1, r2, 31, (int32_t)(16u + pi * 16u));
            }
            if (spill_bytes > 0) {
                jemit(&jb, 0x910003F3u | ((saved_bytes & 0xFFFu) << 10));
            }
        }

        for (uint32_t ai = 0; ai < fn->arity; ai++) {
            commit_vreg(&jb, finfo, (uint8_t)ai, ai);
        }

        int32_t reg_fn[256];
        for (int r = 0; r < 256; r++) reg_fn[r] = -1;

        uint32_t epilogue_fixups[256];
        uint32_t nepi = 0;

        for (uint32_t i = shrink_skip; i < len; i++) {
            bc_to_jit[i] = jb.len;
            uint64_t ins = prog->code[start + i];
            uint8_t op = vex_op(ins), dst = vex_dst(ins), a = vex_a(ins), b = vex_b(ins);
            int32_t imm = vex_imm(ins);

            /* Peephole 1: LOADI tmp, imm + (LT/LE/GT/GE/EQ/NE) cmp_r, a, tmp + JMP_IF_FALSE/TRUE cmp_r, target */
            if (op == OP_LOADI && imm >= 0 && imm <= 4095 && i + 2 < len && !is_target[i + 1] && !is_target[i + 2]) {
                uint64_t ins1 = prog->code[start + i + 1];
                uint64_t ins2 = prog->code[start + i + 2];
                uint8_t op1 = vex_op(ins1), op2 = vex_op(ins2);
                if ((op1 == OP_LT || op1 == OP_LE || op1 == OP_GT || op1 == OP_GE || op1 == OP_EQ || op1 == OP_NE) &&
                    (op2 == OP_JMP_IF_FALSE || op2 == OP_JMP_IF_TRUE) &&
                    vex_b(ins1) == dst && vex_dst(ins2) == vex_dst(ins1) && !finfo->reg_type[vex_a(ins1)]) {
                    uint32_t xa = load_vreg(&jb, finfo, vex_a(ins1), 9);
                    jemit(&jb, 0xF100001Fu | ((uint32_t)imm << 10) | (xa << 5));
                    uint32_t cc = op_to_cc(op1, false);
                    if (op2 == OP_JMP_IF_FALSE) cc ^= 1u;
                    uint32_t target = (uint32_t)((int32_t)(i + 2) + 1 + vex_imm(ins2));
                    bc_to_jit[i + 1] = jb.len;
                    bc_to_jit[i + 2] = jb.len;
                    bfix[nbfix++] = (JitBranchFixup){ jb.len, target, 1, cc };
                    jemit(&jb, 0x54000000u);
                    i += 2;
                    continue;
                }
            }

            /* Peephole 2: (LT/LE/GT/GE/EQ/NE/LTI) + JMP_IF_FALSE/TRUE */
            if ((op == OP_LT || op == OP_LE || op == OP_GT || op == OP_GE || op == OP_EQ || op == OP_NE || op == OP_LTI) &&
                i + 1 < len && !is_target[i + 1]) {
                uint64_t ins1 = prog->code[start + i + 1];
                uint8_t op1 = vex_op(ins1);
                if ((op1 == OP_JMP_IF_FALSE || op1 == OP_JMP_IF_TRUE) && vex_dst(ins1) == dst) {
                    bool is_fp = finfo->reg_type[a] || (op != OP_LTI && finfo->reg_type[b]);
                    if (op == OP_LTI) {
                        uint32_t xa = load_vreg(&jb, finfo, a, 9);
                        if (imm >= 0 && imm <= 4095) jemit(&jb, 0xF100001Fu | ((uint32_t)imm << 10) | (xa << 5));
                        else { emit_mov_imm64(&jb, 16, (int64_t)imm); jemit(&jb, 0xEB00001Fu | (16u << 16) | (xa << 5)); }
                    } else if (!is_fp) {
                        uint32_t xa = load_vreg(&jb, finfo, a, 9);
                        uint32_t xb = load_vreg(&jb, finfo, b, 16);
                        jemit(&jb, 0xEB00001Fu | (xb << 16) | (xa << 5));
                    } else {
                        load_vreg_f64(&jb, finfo, a, 0, 9);
                        load_vreg_f64(&jb, finfo, b, 1, 16);
                        jemit(&jb, 0x1E612000u);
                    }
                    uint32_t cc = op_to_cc(op, is_fp);
                    if (op1 == OP_JMP_IF_FALSE) cc ^= 1u;
                    uint32_t target = (uint32_t)((int32_t)(i + 1) + 1 + vex_imm(ins1));
                    bc_to_jit[i + 1] = jb.len;
                    bfix[nbfix++] = (JitBranchFixup){ jb.len, target, 1, cc };
                    jemit(&jb, 0x54000000u);
                    i += 1;
                    continue;
                }
            }

            switch ((VexOp)op) {
                case OP_NOP: break;
                case OP_LOADI: {
                    uint32_t xd = dst_vreg(finfo, dst, 9);
                    emit_mov_imm64(&jb, xd, (int64_t)imm);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    reg_fn[dst] = -1;
                    break;
                }
                case OP_LOADK: {
                    if (prog->consts[imm].tag == VEX_TAG_FUNC) {
                        reg_fn[dst] = (int32_t)prog->consts[imm].val;
                    } else {
                        uint32_t xd = dst_vreg(finfo, dst, 9);
                        emit_mov_imm64(&jb, xd, (int64_t)prog->consts[imm].val);
                        if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                        reg_fn[dst] = -1;
                    }
                    break;
                }
                case OP_LOAD_BOOL: {
                    uint32_t xd = dst_vreg(finfo, dst, 9);
                    emit_mov_imm64(&jb, xd, a ? 1 : 0);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    reg_fn[dst] = -1;
                    break;
                }
                case OP_LOAD_NONE: {
                    uint32_t xd = dst_vreg(finfo, dst, 9);
                    emit_mov_imm64(&jb, xd, 0);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    reg_fn[dst] = -1;
                    break;
                }
                case OP_MOV: {
                    if (reg_fn[a] >= 0) {
                        reg_fn[dst] = reg_fn[a];
                    } else {
                        uint32_t xa = load_vreg(&jb, finfo, a, 9);
                        commit_vreg(&jb, finfo, dst, xa);
                        reg_fn[dst] = -1;
                    }
                    break;
                }
                case OP_GET_GLOBAL: {
                    int32_t found = -1;
                    for (uint32_t fj = 0; fj < prog->func_len; fj++) {
                        if (prog->funcs[fj].name && prog->global_names[imm] &&
                            strcmp(prog->funcs[fj].name, prog->global_names[imm]) == 0) {
                            found = (int32_t)fj; break;
                        }
                    }
                    reg_fn[dst] = found;
                    break;
                }
                case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: {
                    bool is_fp = finfo->reg_type[a] || finfo->reg_type[b] ||
                                 (op == OP_DIV && prog->lang != VEX_LANG_C && prog->lang != VEX_LANG_RUST);
                    if (is_fp) {
                        load_vreg_f64(&jb, finfo, a, 0, 9);
                        load_vreg_f64(&jb, finfo, b, 1, 16);
                        uint32_t fenc = (op == OP_ADD) ? 0x1E612800u :
                                        (op == OP_SUB) ? 0x1E613800u :
                                        (op == OP_MUL) ? 0x1E610800u : 0x1E611800u;
                        jemit(&jb, fenc);
                        store_f64_vreg(&jb, finfo, dst, 0, 9);
                    } else {
                        uint32_t xa = load_vreg(&jb, finfo, a, 9);
                        uint32_t xb = load_vreg(&jb, finfo, b, 16);
                        bool fuse_ret = (i + 1 < len && !is_target[i + 1] &&
                                         vex_op(prog->code[start + i + 1]) == OP_RET &&
                                         vex_dst(prog->code[start + i + 1]) == dst);
                        uint32_t xd = fuse_ret ? 0u : dst_vreg(finfo, dst, 17);
                        uint32_t enc = (op == OP_ADD) ? 0x8B000000u :
                                       (op == OP_SUB) ? 0xCB000000u :
                                       (op == OP_MUL) ? 0x9B007C00u : 0x9AC00C00u;
                        jemit(&jb, enc | (xb << 16) | (xa << 5) | xd);
                        if (fuse_ret) {
                            if (finfo->zero_frame) jemit(&jb, 0xD65F03C0u);
                            else {
                                if (nepi < 256) epilogue_fixups[nepi++] = jb.len;
                                jemit(&jb, 0x14000000u);
                            }
                            bc_to_jit[i + 1] = jb.len;
                            i++;
                        } else if (finfo->hw_map[dst] < 0) {
                            commit_vreg(&jb, finfo, dst, xd);
                        }
                    }
                    break;
                }
                case OP_BIT_AND: case OP_BIT_OR: case OP_BIT_XOR:
                case OP_SHL: case OP_SHR: {
                    uint32_t xa = load_vreg(&jb, finfo, a, 9);
                    uint32_t xb = load_vreg(&jb, finfo, b, 16);
                    uint32_t xd = dst_vreg(finfo, dst, 17);
                    uint32_t enc = (op == OP_BIT_AND) ? 0x8A000000u :
                                   (op == OP_BIT_OR) ? 0xAA000000u :
                                   (op == OP_BIT_XOR) ? 0xCA000000u :
                                   (op == OP_SHL) ? 0x9AC02000u : 0x9AC02800u;
                    jemit(&jb, enc | (xb << 16) | (xa << 5) | xd);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    break;
                }
                case OP_IDIV: {
                    uint32_t xa = load_vreg(&jb, finfo, a, 9);
                    uint32_t xb = load_vreg(&jb, finfo, b, 16);
                    uint32_t xd = dst_vreg(finfo, dst, 17);
                    jemit(&jb, 0x9AC00C00u | (xb << 16) | (xa << 5) | xd);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    break;
                }
                case OP_MOD: {
                    uint32_t xa = load_vreg(&jb, finfo, a, 9);
                    uint32_t xb = load_vreg(&jb, finfo, b, 16);
                    uint32_t xd = dst_vreg(finfo, dst, 17);
                    jemit(&jb, 0x9AC00C00u | (xb << 16) | (xa << 5) | 17u);
                    jemit(&jb, 0x9B008000u | (xb << 16) | (xa << 10) | (17u << 5) | xd);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    break;
                }
                case OP_ADDI: case OP_SUBI: {
                    uint32_t xa = load_vreg(&jb, finfo, a, 9);
                    uint32_t xd = dst_vreg(finfo, dst, 17);
                    int32_t v = (op == OP_ADDI) ? imm : -imm;
                    if (v >= 0 && v <= 4095) jemit(&jb, 0x91000000u | ((uint32_t)v << 10) | (xa << 5) | xd);
                    else if (v < 0 && -v <= 4095) jemit(&jb, 0xD1000000u | ((uint32_t)(-v) << 10) | (xa << 5) | xd);
                    else { emit_mov_imm64(&jb, 16, (int64_t)v); jemit(&jb, 0x8B000000u | (16u << 16) | (xa << 5) | xd); }
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    break;
                }
                case OP_NEG: {
                    if (finfo->reg_type[a]) {
                        load_vreg_f64(&jb, finfo, a, 0, 9);
                        jemit(&jb, 0x1E614000u);
                        store_f64_vreg(&jb, finfo, dst, 0, 9);
                    } else {
                        uint32_t xa = load_vreg(&jb, finfo, a, 9);
                        uint32_t xd = dst_vreg(finfo, dst, 17);
                        jemit(&jb, 0xCB0003E0u | (xa << 16) | xd);
                        if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    }
                    break;
                }
                case OP_NOT: {
                    uint32_t xa = load_vreg(&jb, finfo, a, 9);
                    uint32_t xd = dst_vreg(finfo, dst, 17);
                    jemit(&jb, 0xF100001Fu | (xa << 5));
                    jemit(&jb, 0x9A9F07E0u | ((CC_EQ ^ 1u) << 12) | xd);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    break;
                }
                case OP_BIT_NOT: {
                    uint32_t xa = load_vreg(&jb, finfo, a, 9);
                    uint32_t xd = dst_vreg(finfo, dst, 17);
                    jemit(&jb, 0xAA2003E0u | (xa << 16) | xd);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    break;
                }
                case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
                    bool is_fp = finfo->reg_type[a] || finfo->reg_type[b];
                    uint32_t xd = dst_vreg(finfo, dst, 17);
                    if (is_fp) {
                        load_vreg_f64(&jb, finfo, a, 0, 9);
                        load_vreg_f64(&jb, finfo, b, 1, 16);
                        jemit(&jb, 0x1E612000u);
                    } else {
                        uint32_t xa = load_vreg(&jb, finfo, a, 9);
                        uint32_t xb = load_vreg(&jb, finfo, b, 16);
                        jemit(&jb, 0xEB00001Fu | (xb << 16) | (xa << 5));
                    }
                    uint32_t cc = op_to_cc(op, is_fp);
                    jemit(&jb, 0x9A9F07E0u | (((cc ^ 1u) & 0xFu) << 12) | xd);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    break;
                }
                case OP_LTI: {
                    uint32_t xa = load_vreg(&jb, finfo, a, 9);
                    uint32_t xd = dst_vreg(finfo, dst, 17);
                    if (imm >= 0 && imm <= 4095) jemit(&jb, 0xF100001Fu | ((uint32_t)imm << 10) | (xa << 5));
                    else { emit_mov_imm64(&jb, 16, (int64_t)imm); jemit(&jb, 0xEB00001Fu | (16u << 16) | (xa << 5)); }
                    jemit(&jb, 0x9A9F07E0u | (((CC_LT ^ 1u) & 0xFu) << 12) | xd);
                    if (finfo->hw_map[dst] < 0) commit_vreg(&jb, finfo, dst, xd);
                    break;
                }
                case OP_JMP: {
                    uint32_t target = (uint32_t)((int32_t)i + 1 + imm);
                    bfix[nbfix++] = (JitBranchFixup){ jb.len, target, 0, 0 };
                    jemit(&jb, 0x14000000u);
                    break;
                }
                case OP_JMP_IF_FALSE: case OP_JMP_IF_TRUE: {
                    uint32_t xd = load_vreg(&jb, finfo, dst, 9);
                    uint32_t target = (uint32_t)((int32_t)i + 1 + imm);
                    bfix[nbfix++] = (JitBranchFixup){ jb.len, target, (op == OP_JMP_IF_FALSE) ? 2u : 3u, xd };
                    jemit(&jb, 0xB4000000u);
                    break;
                }
                case OP_JMP_LT: case OP_JMP_LE: {
                    bool is_fp = finfo->reg_type[dst] || finfo->reg_type[a];
                    if (is_fp) {
                        load_vreg_f64(&jb, finfo, dst, 0, 9);
                        load_vreg_f64(&jb, finfo, a, 1, 16);
                        jemit(&jb, 0x1E612000u);
                    } else {
                        uint32_t xd = load_vreg(&jb, finfo, dst, 9);
                        uint32_t xa = load_vreg(&jb, finfo, a, 16);
                        jemit(&jb, 0xEB00001Fu | (xa << 16) | (xd << 5));
                    }
                    uint32_t target = (uint32_t)((int32_t)i + 1 + imm);
                    uint32_t cc = (op == OP_JMP_LT) ? (is_fp ? CC_MI : CC_LT) : (is_fp ? CC_LS : CC_LE);
                    bfix[nbfix++] = (JitBranchFixup){ jb.len, target, 1, cc };
                    jemit(&jb, 0x54000000u);
                    break;
                }
                case OP_CALL: {
                    int32_t target_fn = reg_fn[a];
                    if (target_fn < 0) target_fn = 0;
                    for (uint32_t ai = 0; ai < b; ai++) {
                        uint32_t xv = load_vreg(&jb, finfo, (uint8_t)(dst + 1 + ai), 9);
                        emit_mov_rr(&jb, ai, xv);
                    }
                    if (num_call_fixups >= cap_call_fixups) {
                        cap_call_fixups = cap_call_fixups ? cap_call_fixups * 2 : 32;
                        call_fixups = (JitCallFixup *)realloc(call_fixups, cap_call_fixups * sizeof(JitCallFixup));
                    }
                    /* Tail-call optimization: OP_CALL + [OP_MOV r2, dst +] OP_RET -> restore frame + B target_func */
                    bool is_tail = false;
                    uint32_t tail_skip = 0;
                    if (i + 1 < len && !is_target[i + 1] && vex_op(prog->code[start + i + 1]) == OP_RET &&
                        vex_dst(prog->code[start + i + 1]) == dst) {
                        is_tail = true; tail_skip = 1;
                    } else if (i + 2 < len && !is_target[i + 1] && !is_target[i + 2] &&
                               vex_op(prog->code[start + i + 1]) == OP_MOV && vex_a(prog->code[start + i + 1]) == dst &&
                               vex_op(prog->code[start + i + 2]) == OP_RET &&
                               vex_dst(prog->code[start + i + 2]) == vex_dst(prog->code[start + i + 1])) {
                        is_tail = true; tail_skip = 2;
                    }
                    if (is_tail) {
                        if (!finfo->zero_frame) {
                            uint32_t first_callee = finfo->uses_spill ? 19u : 20u;
                            for (uint32_t pi = 0; pi < finfo->callee_pairs; pi++) {
                                uint32_t r1 = first_callee + pi * 2u;
                                emit_ldp_off(&jb, r1, r1 + 1u, 31, (int32_t)(16u + pi * 16u));
                            }
                            emit_ldp_off(&jb, 29, 30, 31, 0);
                            jemit(&jb, 0x910003FFu | ((frame_bytes & 0xFFFu) << 10));
                        }
                        call_fixups[num_call_fixups++] = (JitCallFixup){ jb.len, (uint32_t)target_fn };
                        jemit(&jb, 0x14000000u);
                        for (uint32_t k = 1; k <= tail_skip; k++) bc_to_jit[i + k] = jb.len;
                        i += tail_skip;
                        break;
                    }
                    call_fixups[num_call_fixups++] = (JitCallFixup){ jb.len, (uint32_t)target_fn };
                    jemit(&jb, 0x94000000u);
                    /* Fuse OP_CALL + OP_MOV dst2, dst if adjacent and not a jump target */
                    if (i + 1 < len && !is_target[i + 1] && vex_op(prog->code[start + i + 1]) == OP_MOV &&
                        vex_a(prog->code[start + i + 1]) == dst) {
                        uint8_t dst2 = vex_dst(prog->code[start + i + 1]);
                        commit_vreg(&jb, finfo, dst2, 0);
                        bc_to_jit[i + 1] = jb.len;
                        i++;
                    } else {
                        commit_vreg(&jb, finfo, dst, 0);
                    }
                    break;
                }
                case OP_RET: case OP_HALT: {
                    if (finfo->reg_type[dst] == 1) fn->returns_f64 = true;
                    uint32_t xd = load_vreg(&jb, finfo, dst, 9);
                    emit_mov_rr(&jb, 0, xd);
                    if (finfo->zero_frame) {
                        jemit(&jb, 0xD65F03C0u);
                    } else {
                        if (nepi < 256) epilogue_fixups[nepi++] = jb.len;
                        jemit(&jb, 0x14000000u);
                    }
                    break;
                }
                case OP_RET_NONE: {
                    emit_mov_imm64(&jb, 0, 0);
                    if (finfo->zero_frame) jemit(&jb, 0xD65F03C0u);
                    else {
                        if (nepi < 256) epilogue_fixups[nepi++] = jb.len;
                        jemit(&jb, 0x14000000u);
                    }
                    break;
                }
                default: break;
            }
        }
        bc_to_jit[len] = jb.len;

        if (!finfo->zero_frame) {
            uint32_t epi_idx = jb.len;
            uint32_t first_callee = finfo->uses_spill ? 19u : 20u;
            for (uint32_t pi = 0; pi < finfo->callee_pairs; pi++) {
                uint32_t r1 = first_callee + pi * 2u;
                uint32_t r2 = r1 + 1u;
                emit_ldp_off(&jb, r1, r2, 31, (int32_t)(16u + pi * 16u));
            }
            emit_ldp_off(&jb, 29, 30, 31, 0);
            jemit(&jb, 0x910003FFu | ((frame_bytes & 0xFFFu) << 10));
            jemit(&jb, 0xD65F03C0u);
            for (uint32_t ei = 0; ei < nepi; ei++) {
                uint32_t idx = epilogue_fixups[ei];
                int32_t off = (int32_t)epi_idx - (int32_t)idx;
                jb.buf[idx] = 0x14000000u | ((uint32_t)off & 0x03FFFFFFu);
            }
        } else {
            jemit(&jb, 0xD65F03C0u);
        }

        for (uint32_t bi = 0; bi < nbfix; bi++) {
            JitBranchFixup *fx = &bfix[bi];
            uint32_t t_bc = (fx->target_bc_ip <= len) ? fx->target_bc_ip : len;
            int32_t off = (int32_t)bc_to_jit[t_bc] - (int32_t)fx->insn_idx;
            if (fx->type == 0) jb.buf[fx->insn_idx] = 0x14000000u | ((uint32_t)off & 0x03FFFFFFu);
            else if (fx->type == 1) jb.buf[fx->insn_idx] = 0x54000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (fx->aux & 0xFu);
            else if (fx->type == 2) jb.buf[fx->insn_idx] = 0xB4000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (fx->aux & 0x1Fu);
            else jb.buf[fx->insn_idx] = 0xB5000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (fx->aux & 0x1Fu);
        }

        free(bc_to_jit);
        free(is_target);
        free(bfix);
    }

    if (jb.len == 0 || jb.oom) {
        free(jb.buf); free(jittable); free(finfos); free(func_start_idx); free(call_fixups);
        return false;
    }

    for (uint32_t ci = 0; ci < num_call_fixups; ci++) {
        uint32_t idx = call_fixups[ci].insn_idx;
        uint32_t tgt = func_start_idx[call_fixups[ci].target_func];
        int32_t off = (int32_t)tgt - (int32_t)idx;
        uint32_t base_op = jb.buf[idx] & 0xFC000000u; /* preserves B (0x14...) vs BL (0x94...) */
        jb.buf[idx] = base_op | ((uint32_t)off & 0x03FFFFFFu);
    }

    size_t code_bytes = (size_t)jb.len * sizeof(uint32_t);
    size_t map_bytes = (code_bytes + 4095u) & ~(size_t)4095u;
    void *exec_mem = mmap(NULL, map_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (exec_mem == MAP_FAILED) {
        free(jb.buf); free(jittable); free(finfos); free(func_start_idx); free(call_fixups);
        return false;
    }
    memcpy(exec_mem, jb.buf, code_bytes);
    __builtin___clear_cache((char *)exec_mem, (char *)exec_mem + code_bytes);
    if (mprotect(exec_mem, map_bytes, PROT_READ | PROT_EXEC) != 0) {
        munmap(exec_mem, map_bytes);
        free(jb.buf); free(jittable); free(finfos); free(func_start_idx); free(call_fixups);
        return false;
    }

    bool first = true;
    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        if (jittable[fi] && !prog->funcs[fi].jit_failed) {
            prog->funcs[fi].jit_ptr = (uint8_t *)exec_mem + (size_t)func_start_idx[fi] * 4u;
            prog->funcs[fi].jit_size = first ? map_bytes : 0;
            prog->funcs[fi].is_pure_numeric = !finfos[fi].has_f64;
            first = false;
        }
    }

    free(jb.buf);
    free(jittable);
    free(finfos);
    free(func_start_idx);
    free(call_fixups);
    return true;
}

bool vex_jit_compile_func(VexProgram *prog, uint32_t func_idx) {
    (void)func_idx;
    if (prog->func_len == 0) return false;
    if (prog->funcs[0].jit_ptr || prog->funcs[0].jit_failed) {
        return prog->funcs[0].jit_ptr != NULL;
    }
    return compile_all_jittable(prog);
}

bool vex_jit_run(VexVM *vm, VexProgram *prog, VexStatus *out_status) {
    if (!compile_all_jittable(prog)) return false;
    VexFunc *entry = &prog->funcs[prog->entry_func];
    if (!entry->jit_ptr || entry->arity != 0 || !entry->is_pure_numeric) return false;
    int64_t (*fn)(void) = (int64_t (*)(void))entry->jit_ptr;
    int64_t r = fn();
    vm->ret_val = (uint64_t)r;
    vm->ret_tag = VEX_TAG_INT;
    vm->status = VEX_OK;
    if (out_status) *out_status = VEX_OK;
    return true;
}

void vex_jit_free_program(VexProgram *prog) {
    if (!prog) return;
    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        if (prog->funcs[fi].jit_ptr && prog->funcs[fi].jit_size > 0) {
            munmap((void *)((uintptr_t)prog->funcs[fi].jit_ptr & ~(uintptr_t)4095u), prog->funcs[fi].jit_size);
        }
        prog->funcs[fi].jit_ptr = NULL;
        prog->funcs[fi].jit_size = 0;
    }
}
