#include "vex.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* AArch64 Machine Code Emitter */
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

/* Register helpers:
 * Hardware registers:
 *   x0..x7   : ABI args / return (x0)
 *   x9..x15  : scratch temporaries (x9, x10, x11, x12 used in ops)
 *   x19      : spill base pointer on stack
 *   x20..x27 : cached virtual registers r0..r7
 *   x28      : scratch/reserved
 *   x29, x30 : FP, LR
 */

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

/* Load virtual register into target scratch hw reg (or return existing x20..x27) */
static uint32_t load_vreg(JitBuf *jb, uint8_t vreg, uint32_t scratch) {
    if (vreg < 8) return (uint32_t)(20 + vreg);
    emit_ldr_uoff(jb, scratch, 19, (uint32_t)vreg * 8u);
    return scratch;
}

/* Get destination hw register: if vreg < 8, directly x20+vreg; else scratch */
static uint32_t dst_vreg(uint8_t vreg, uint32_t scratch) {
    return (vreg < 8) ? (uint32_t)(20 + vreg) : scratch;
}

/* Store back if vreg >= 8 */
static void commit_vreg(JitBuf *jb, uint8_t vreg, uint32_t src_hw) {
    if (vreg < 8) {
        emit_mov_rr(jb, (uint32_t)(20 + vreg), src_hw);
    } else {
        emit_str_uoff(jb, src_hw, 19, (uint32_t)vreg * 8u);
    }
}

/* Condition codes */
enum {
    CC_EQ = 0x0, CC_NE = 0x1,
    CC_GE = 0xA, CC_LT = 0xB,
    CC_GT = 0xC, CC_LE = 0xD
};

static bool check_func_jittable(VexProgram *prog, uint32_t fidx) {
    VexFunc *fn = &prog->funcs[fidx];
    if (fn->arity > 8 || fn->num_regs > 240) return false;
    uint32_t start = fn->code_offset;
    uint32_t end = start + fn->code_len;
    for (uint32_t ip = start; ip < end; ip++) {
        uint64_t ins = prog->code[ip];
        uint8_t op = vex_op(ins);
        int32_t imm = vex_imm(ins);
        switch ((VexOp)op) {
            case OP_NOP:
            case OP_LOADI:
            case OP_LOAD_BOOL:
            case OP_LOAD_NONE:
            case OP_MOV:
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_IDIV:
            case OP_MOD:
            case OP_ADDI:
            case OP_SUBI:
            case OP_NEG:
            case OP_NOT:
            case OP_BIT_NOT:
            case OP_BIT_AND:
            case OP_BIT_OR:
            case OP_BIT_XOR:
            case OP_SHL:
            case OP_SHR:
            case OP_EQ:
            case OP_NE:
            case OP_LT:
            case OP_LE:
            case OP_GT:
            case OP_GE:
            case OP_LTI:
            case OP_JMP:
            case OP_JMP_IF_FALSE:
            case OP_JMP_IF_TRUE:
            case OP_JMP_LT:
            case OP_JMP_LE:
            case OP_RET:
            case OP_RET_NONE:
            case OP_HALT:
                break;
            case OP_DIV:
                if (prog->lang != VEX_LANG_C && prog->lang != VEX_LANG_RUST) return false;
                break;
            case OP_LOADK:
                if ((uint32_t)imm >= prog->const_len) return false;
                if (prog->consts[imm].tag != VEX_TAG_INT &&
                    prog->consts[imm].tag != VEX_TAG_BOOL &&
                    prog->consts[imm].tag != VEX_TAG_FUNC) return false;
                break;
            case OP_GET_GLOBAL:
                /* Allow loading function references for direct calls */
                if ((uint32_t)imm >= prog->global_len) return false;
                {
                    bool found_fn = false;
                    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
                        if (prog->funcs[fi].name && prog->global_names[imm] &&
                            strcmp(prog->funcs[fi].name, prog->global_names[imm]) == 0) {
                            found_fn = true;
                            break;
                        }
                    }
                    if (!found_fn) return false;
                }
                break;
            case OP_CALL:
                if (vex_b(ins) > 8) return false;
                break;
            default:
                return false;
        }
    }
    return true;
}

typedef struct {
    uint32_t insn_idx; /* index in JitBuf */
    uint32_t target_bc_ip;
    uint32_t type;     /* 0=B, 1=B.cond, 2=CBZ, 3=CBNZ */
    uint32_t aux;      /* cond or reg */
} JitBranchFixup;

typedef struct {
    uint32_t insn_idx;
    uint32_t target_func;
} JitCallFixup;

static bool compile_all_jittable(VexProgram *prog) {
    /* First identify which functions are pure-numeric & jittable */
    bool *jittable = (bool *)calloc(prog->func_len ? prog->func_len : 1, sizeof(bool));
    bool any = false;
    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        jittable[fi] = check_func_jittable(prog, fi);
        if (jittable[fi]) any = true;
    }
    if (!any) { free(jittable); return false; }

    /* Verify OP_CALL targets inside jittable functions are known statically */
    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        if (!jittable[fi]) continue;
        VexFunc *fn = &prog->funcs[fi];
        uint32_t start = fn->code_offset, end = start + fn->code_len;
        /* Track simple constant/global function indices per register */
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
                        found = (int32_t)fj;
                        break;
                    }
                }
                reg_fn[dst] = found;
            } else if (op == OP_LOADK && prog->consts[imm].tag == VEX_TAG_FUNC) {
                reg_fn[dst] = (int32_t)prog->consts[imm].val;
            } else if (op == OP_MOV) {
                reg_fn[dst] = reg_fn[a];
            } else if (op == OP_CALL) {
                if (reg_fn[a] < 0 || !jittable[reg_fn[a]]) {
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
        func_start_idx[fi] = jb.len;

        uint32_t start = fn->code_offset;
        uint32_t len = fn->code_len;
        uint32_t *bc_to_jit = (uint32_t *)calloc(len + 1, sizeof(uint32_t));
        JitBranchFixup *bfix = (JitBranchFixup *)calloc(len * 2 + 4, sizeof(JitBranchFixup));
        uint32_t nbfix = 0;

        /* Spill area for regs >= 8: size = align16(num_regs * 8), plus 96 bytes saved callee regs */
        uint32_t spill_bytes = ((fn->num_regs > 8 ? fn->num_regs * 8u : 0u) + 15u) & ~15u;
        uint32_t frame_bytes = 96u + spill_bytes;
        if (frame_bytes > 4080u) { free(bc_to_jit); free(bfix); prog->funcs[fi].jit_failed = true; continue; }

        /* Prologue:
         * sub sp, sp, #frame_bytes
         * stp x29, x30, [sp, #0]
         * mov x29, sp
         * stp x19..x28 at [sp, #16..#80]
         */
        jemit(&jb, 0xD10003FFu | ((frame_bytes & 0xFFFu) << 10)); /* sub sp, sp, #frame_bytes */
        emit_stp_off(&jb, 29, 30, 31, 0);
        jemit(&jb, 0x910003FDu); /* mov x29, sp */
        emit_stp_off(&jb, 19, 20, 31, 16);
        emit_stp_off(&jb, 21, 22, 31, 32);
        emit_stp_off(&jb, 23, 24, 31, 48);
        emit_stp_off(&jb, 25, 26, 31, 64);
        emit_stp_off(&jb, 27, 28, 31, 80);

        if (spill_bytes > 0) {
            jemit(&jb, 0x910003F3u | (96u << 10)); /* add x19, sp, #96 */
        }

        /* Move ABI args x0..x(arity-1) into x20..x(20+arity-1) */
        for (uint32_t ai = 0; ai < fn->arity; ai++) {
            emit_mov_rr(&jb, 20u + ai, ai);
        }

        /* Track function pointers in virtual regs for direct BL */
        int32_t reg_fn[256];
        for (int r = 0; r < 256; r++) reg_fn[r] = -1;

        uint32_t epilogue_fixups[256];
        uint32_t nepi = 0;

        for (uint32_t i = 0; i < len; i++) {
            bc_to_jit[i] = jb.len;
            uint64_t ins = prog->code[start + i];
            uint8_t op = vex_op(ins), dst = vex_dst(ins), a = vex_a(ins), b = vex_b(ins);
            int32_t imm = vex_imm(ins);

            switch ((VexOp)op) {
                case OP_NOP:
                    break;
                case OP_LOADI: {
                    uint32_t xd = dst_vreg(dst, 9);
                    emit_mov_imm64(&jb, xd, (int64_t)imm);
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    reg_fn[dst] = -1;
                    break;
                }
                case OP_LOADK: {
                    uint32_t xd = dst_vreg(dst, 9);
                    int64_t kv = (int64_t)prog->consts[imm].val;
                    emit_mov_imm64(&jb, xd, kv);
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    reg_fn[dst] = (prog->consts[imm].tag == VEX_TAG_FUNC) ? (int32_t)kv : -1;
                    break;
                }
                case OP_LOAD_BOOL: {
                    uint32_t xd = dst_vreg(dst, 9);
                    emit_mov_imm64(&jb, xd, a ? 1 : 0);
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    reg_fn[dst] = -1;
                    break;
                }
                case OP_LOAD_NONE: {
                    uint32_t xd = dst_vreg(dst, 9);
                    emit_mov_imm64(&jb, xd, 0);
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    reg_fn[dst] = -1;
                    break;
                }
                case OP_MOV: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    commit_vreg(&jb, dst, xa);
                    reg_fn[dst] = reg_fn[a];
                    break;
                }
                case OP_GET_GLOBAL: {
                    int32_t found = -1;
                    for (uint32_t fj = 0; fj < prog->func_len; fj++) {
                        if (prog->funcs[fj].name && prog->global_names[imm] &&
                            strcmp(prog->funcs[fj].name, prog->global_names[imm]) == 0) {
                            found = (int32_t)fj;
                            break;
                        }
                    }
                    reg_fn[dst] = found;
                    break;
                }
                case OP_ADD:
                case OP_SUB:
                case OP_MUL:
                case OP_BIT_AND:
                case OP_BIT_OR:
                case OP_BIT_XOR:
                case OP_SHL:
                case OP_SHR: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    uint32_t xb = load_vreg(&jb, b, 10);
                    uint32_t xd = dst_vreg(dst, 11);
                    uint32_t base_enc = 0;
                    if (op == OP_ADD) base_enc = 0x8B000000u;
                    else if (op == OP_SUB) base_enc = 0xCB000000u;
                    else if (op == OP_MUL) base_enc = 0x9B007C00u;
                    else if (op == OP_BIT_AND) base_enc = 0x8A000000u;
                    else if (op == OP_BIT_OR) base_enc = 0xAA000000u;
                    else if (op == OP_BIT_XOR) base_enc = 0xCA000000u;
                    else if (op == OP_SHL) base_enc = 0x9AC02000u;
                    else base_enc = 0x9AC02800u;
                    jemit(&jb, base_enc | (xb << 16) | (xa << 5) | xd);
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    break;
                }
                case OP_DIV:
                case OP_IDIV: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    uint32_t xb = load_vreg(&jb, b, 10);
                    uint32_t xd = dst_vreg(dst, 11);
                    jemit(&jb, 0x9AC00C00u | (xb << 16) | (xa << 5) | xd); /* sdiv */
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    break;
                }
                case OP_MOD: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    uint32_t xb = load_vreg(&jb, b, 10);
                    uint32_t xd = dst_vreg(dst, 11);
                    jemit(&jb, 0x9AC00C00u | (xb << 16) | (xa << 5) | 12u); /* sdiv x12, xa, xb */
                    jemit(&jb, 0x9B008000u | (xb << 16) | (xa << 10) | (12u << 5) | xd); /* msub xd, x12, xb, xa */
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    break;
                }
                case OP_ADDI:
                case OP_SUBI: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    uint32_t xd = dst_vreg(dst, 11);
                    int32_t v = (op == OP_ADDI) ? imm : -imm;
                    if (v >= 0 && v <= 4095) {
                        jemit(&jb, 0x91000000u | ((uint32_t)v << 10) | (xa << 5) | xd);
                    } else if (v < 0 && -v <= 4095) {
                        jemit(&jb, 0xD1000000u | ((uint32_t)(-v) << 10) | (xa << 5) | xd);
                    } else {
                        emit_mov_imm64(&jb, 10, (int64_t)v);
                        jemit(&jb, 0x8B000000u | (10u << 16) | (xa << 5) | xd);
                    }
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    break;
                }
                case OP_NEG: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    uint32_t xd = dst_vreg(dst, 11);
                    jemit(&jb, 0xCB0003E0u | (xa << 16) | xd); /* sub xd, xzr, xa */
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    break;
                }
                case OP_NOT: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    uint32_t xd = dst_vreg(dst, 11);
                    jemit(&jb, 0xF100001Fu | (xa << 5)); /* cmp xa, #0 */
                    jemit(&jb, 0x9A9F07E0u | ((CC_EQ ^ 1u) << 12) | xd); /* cset xd, eq */
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    break;
                }
                case OP_BIT_NOT: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    uint32_t xd = dst_vreg(dst, 11);
                    jemit(&jb, 0xAA2003E0u | (xa << 16) | xd); /* mvn xd, xa */
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    break;
                }
                case OP_EQ:
                case OP_NE:
                case OP_LT:
                case OP_LE:
                case OP_GT:
                case OP_GE: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    uint32_t xb = load_vreg(&jb, b, 10);
                    uint32_t xd = dst_vreg(dst, 11);
                    jemit(&jb, 0xEB00001Fu | (xb << 16) | (xa << 5)); /* cmp xa, xb */
                    uint32_t cc = CC_EQ;
                    if (op == OP_NE) cc = CC_NE;
                    else if (op == OP_LT) cc = CC_LT;
                    else if (op == OP_LE) cc = CC_LE;
                    else if (op == OP_GT) cc = CC_GT;
                    else if (op == OP_GE) cc = CC_GE;
                    jemit(&jb, 0x9A9F07E0u | (((cc ^ 1u) & 0xFu) << 12) | xd);
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    break;
                }
                case OP_LTI: {
                    uint32_t xa = load_vreg(&jb, a, 9);
                    uint32_t xd = dst_vreg(dst, 11);
                    if (imm >= 0 && imm <= 4095) {
                        jemit(&jb, 0xF100001Fu | ((uint32_t)imm << 10) | (xa << 5));
                    } else {
                        emit_mov_imm64(&jb, 10, (int64_t)imm);
                        jemit(&jb, 0xEB00001Fu | (10u << 16) | (xa << 5));
                    }
                    jemit(&jb, 0x9A9F07E0u | (((CC_LT ^ 1u) & 0xFu) << 12) | xd);
                    if (dst >= 8) commit_vreg(&jb, dst, xd);
                    break;
                }
                case OP_JMP: {
                    uint32_t target = (uint32_t)((int32_t)i + 1 + imm);
                    bfix[nbfix++] = (JitBranchFixup){ jb.len, target, 0, 0 };
                    jemit(&jb, 0x14000000u);
                    break;
                }
                case OP_JMP_IF_FALSE:
                case OP_JMP_IF_TRUE: {
                    uint32_t xd = load_vreg(&jb, dst, 9);
                    uint32_t target = (uint32_t)((int32_t)i + 1 + imm);
                    bfix[nbfix++] = (JitBranchFixup){ jb.len, target, (op == OP_JMP_IF_FALSE) ? 2u : 3u, xd };
                    jemit(&jb, 0xB4000000u);
                    break;
                }
                case OP_JMP_LT:
                case OP_JMP_LE: {
                    uint32_t xd = load_vreg(&jb, dst, 9);
                    uint32_t xa = load_vreg(&jb, a, 10);
                    jemit(&jb, 0xEB00001Fu | (xa << 16) | (xd << 5)); /* cmp xd, xa */
                    uint32_t target = (uint32_t)((int32_t)i + 1 + imm);
                    bfix[nbfix++] = (JitBranchFixup){ jb.len, target, 1, (op == OP_JMP_LT) ? CC_LT : CC_LE };
                    jemit(&jb, 0x54000000u);
                    break;
                }
                case OP_CALL: {
                    int32_t target_fn = reg_fn[a];
                    if (target_fn < 0) target_fn = 0; /* should not happen */
                    for (uint32_t ai = 0; ai < b; ai++) {
                        uint32_t xv = load_vreg(&jb, (uint8_t)(dst + 1 + ai), 9);
                        emit_mov_rr(&jb, ai, xv);
                    }
                    if (num_call_fixups >= cap_call_fixups) {
                        cap_call_fixups = cap_call_fixups ? cap_call_fixups * 2 : 32;
                        call_fixups = (JitCallFixup *)realloc(call_fixups, cap_call_fixups * sizeof(JitCallFixup));
                    }
                    call_fixups[num_call_fixups++] = (JitCallFixup){ jb.len, (uint32_t)target_fn };
                    jemit(&jb, 0x94000000u); /* BL placeholder */
                    commit_vreg(&jb, dst, 0); /* return value in x0 */
                    break;
                }
                case OP_RET:
                case OP_HALT: {
                    uint32_t xd = load_vreg(&jb, dst, 9);
                    emit_mov_rr(&jb, 0, xd);
                    if (nepi < 256) epilogue_fixups[nepi++] = jb.len;
                    jemit(&jb, 0x14000000u); /* B epilogue */
                    break;
                }
                case OP_RET_NONE: {
                    emit_mov_imm64(&jb, 0, 0);
                    if (nepi < 256) epilogue_fixups[nepi++] = jb.len;
                    jemit(&jb, 0x14000000u);
                    break;
                }
                default:
                    break;
            }
        }
        bc_to_jit[len] = jb.len;

        /* Epilogue */
        uint32_t epi_idx = jb.len;
        emit_ldp_off(&jb, 19, 20, 31, 16);
        emit_ldp_off(&jb, 21, 22, 31, 32);
        emit_ldp_off(&jb, 23, 24, 31, 48);
        emit_ldp_off(&jb, 25, 26, 31, 64);
        emit_ldp_off(&jb, 27, 28, 31, 80);
        emit_ldp_off(&jb, 29, 30, 31, 0);
        jemit(&jb, 0x910003FFu | ((frame_bytes & 0xFFFu) << 10)); /* add sp, sp, #frame_bytes */
        jemit(&jb, 0xD65F03C0u); /* ret */

        /* Patch epilogue jumps */
        for (uint32_t ei = 0; ei < nepi; ei++) {
            uint32_t idx = epilogue_fixups[ei];
            int32_t off = (int32_t)epi_idx - (int32_t)idx;
            jb.buf[idx] = 0x14000000u | ((uint32_t)off & 0x03FFFFFFu);
        }

        /* Patch intra-function branches */
        for (uint32_t bi = 0; bi < nbfix; bi++) {
            JitBranchFixup *fx = &bfix[bi];
            uint32_t t_bc = (fx->target_bc_ip <= len) ? fx->target_bc_ip : len;
            int32_t off = (int32_t)bc_to_jit[t_bc] - (int32_t)fx->insn_idx;
            if (fx->type == 0) {
                jb.buf[fx->insn_idx] = 0x14000000u | ((uint32_t)off & 0x03FFFFFFu);
            } else if (fx->type == 1) {
                jb.buf[fx->insn_idx] = 0x54000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (fx->aux & 0xFu);
            } else if (fx->type == 2) {
                jb.buf[fx->insn_idx] = 0xB4000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (fx->aux & 0x1Fu);
            } else {
                jb.buf[fx->insn_idx] = 0xB5000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (fx->aux & 0x1Fu);
            }
        }

        free(bc_to_jit);
        free(bfix);
    }

    if (jb.len == 0 || jb.oom) {
        free(jb.buf);
        free(jittable);
        free(func_start_idx);
        free(call_fixups);
        return false;
    }

    /* Patch inter-function BL calls */
    for (uint32_t ci = 0; ci < num_call_fixups; ci++) {
        uint32_t idx = call_fixups[ci].insn_idx;
        uint32_t tgt = func_start_idx[call_fixups[ci].target_func];
        int32_t off = (int32_t)tgt - (int32_t)idx;
        jb.buf[idx] = 0x94000000u | ((uint32_t)off & 0x03FFFFFFu);
    }

    /* Allocate W^X mmap page(s) */
    size_t code_bytes = (size_t)jb.len * sizeof(uint32_t);
    size_t map_bytes = (code_bytes + 4095u) & ~(size_t)4095u;
    void *exec_mem = mmap(NULL, map_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (exec_mem == MAP_FAILED) {
        free(jb.buf);
        free(jittable);
        free(func_start_idx);
        free(call_fixups);
        return false;
    }
    memcpy(exec_mem, jb.buf, code_bytes);
    __builtin___clear_cache((char *)exec_mem, (char *)exec_mem + code_bytes);
    if (mprotect(exec_mem, map_bytes, PROT_READ | PROT_EXEC) != 0) {
        munmap(exec_mem, map_bytes);
        free(jb.buf);
        free(jittable);
        free(func_start_idx);
        free(call_fixups);
        return false;
    }

    /* Assign jit_ptr to every compiled function; store map_bytes on first compiled function for cleanup */
    bool first = true;
    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        if (jittable[fi] && !prog->funcs[fi].jit_failed) {
            prog->funcs[fi].jit_ptr = (uint8_t *)exec_mem + (size_t)func_start_idx[fi] * 4u;
            prog->funcs[fi].jit_size = first ? map_bytes : 0;
            prog->funcs[fi].is_pure_numeric = true;
            first = false;
        }
    }

    free(jb.buf);
    free(jittable);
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
    if (!entry->jit_ptr || entry->arity != 0) return false;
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
            /* Base of mmap region is only stored on the first compiled function */
            munmap((void *)((uintptr_t)prog->funcs[fi].jit_ptr & ~(uintptr_t)4095u), prog->funcs[fi].jit_size);
        }
        prog->funcs[fi].jit_ptr = NULL;
        prog->funcs[fi].jit_size = 0;
    }
}
