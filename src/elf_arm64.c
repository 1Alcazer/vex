#include "vex.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Standalone AArch64 Static ELF64 Emitter (zero external linker needed) */

#pragma pack(push, 1)
typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} VexElf64Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} VexElf64Phdr;
#pragma pack(pop)

typedef struct {
    uint32_t *code;
    uint32_t  len;
    uint32_t  cap;
    uint8_t  *rodata;
    uint32_t  ro_len;
    uint32_t  ro_cap;
    bool      err;
} ElfBuf;

static void eemit(ElfBuf *eb, uint32_t insn) {
    if (eb->err) return;
    if (eb->len >= eb->cap) {
        uint32_t nc = eb->cap ? eb->cap * 2 : 512;
        uint32_t *nb = (uint32_t *)realloc(eb->code, nc * sizeof(uint32_t));
        if (!nb) { eb->err = true; return; }
        eb->code = nb; eb->cap = nc;
    }
    eb->code[eb->len++] = insn;
}

static uint32_t erodata_add(ElfBuf *eb, const void *data, uint32_t len) {
    uint32_t off = eb->ro_len;
    if (eb->ro_len + len > eb->ro_cap) {
        uint32_t nc = eb->ro_cap ? eb->ro_cap * 2 : 256;
        while (nc < eb->ro_len + len) nc *= 2;
        uint8_t *nb = (uint8_t *)realloc(eb->rodata, nc);
        if (!nb) { eb->err = true; return 0; }
        eb->rodata = nb; eb->ro_cap = nc;
    }
    memcpy(eb->rodata + off, data, len);
    eb->ro_len += len;
    return off;
}

static void emov_rr(ElfBuf *eb, uint32_t xd, uint32_t xm) {
    if (xd != xm) eemit(eb, 0xAA0003E0u | (xm << 16) | xd);
}

static void emov_imm64(ElfBuf *eb, uint32_t xd, int64_t val) {
    if (val >= 0 && val <= 0xFFFF) {
        eemit(eb, 0xD2800000u | ((uint32_t)val << 5) | xd);
        return;
    }
    if (val < 0 && val >= -0x10000) {
        uint32_t inv = (uint32_t)(~val) & 0xFFFFu;
        eemit(eb, 0x92800000u | (inv << 5) | xd);
        return;
    }
    uint64_t u = (uint64_t)val;
    eemit(eb, 0xD2800000u | ((uint32_t)(u & 0xFFFFu) << 5) | xd);
    for (uint32_t hw = 1; hw < 4; hw++) {
        uint16_t ch = (uint16_t)((u >> (hw * 16)) & 0xFFFFu);
        if (ch) eemit(eb, 0xF2800000u | (hw << 21) | ((uint32_t)ch << 5) | xd);
    }
}

static uint32_t eload_vreg(ElfBuf *eb, uint8_t vreg, uint32_t scratch) {
    if (vreg < 8) return 20u + vreg;
    eemit(eb, 0xF9400000u | (((uint32_t)vreg & 0xFFFu) << 10) | (19u << 5) | scratch);
    return scratch;
}

static uint32_t edst_vreg(uint8_t vreg, uint32_t scratch) {
    return (vreg < 8) ? (20u + vreg) : scratch;
}

static void ecommit_vreg(ElfBuf *eb, uint8_t vreg, uint32_t src_hw) {
    if (vreg < 8) emov_rr(eb, 20u + vreg, src_hw);
    else eemit(eb, 0xF9000000u | (((uint32_t)vreg & 0xFFFu) << 10) | (19u << 5) | src_hw);
}

static void estp_off(ElfBuf *eb, uint32_t xt1, uint32_t xt2, uint32_t xn, int32_t off) {
    eemit(eb, 0xA9000000u | (((uint32_t)(off >> 3) & 0x7Fu) << 15) | (xt2 << 10) | (xn << 5) | xt1);
}

static void eldp_off(ElfBuf *eb, uint32_t xt1, uint32_t xt2, uint32_t xn, int32_t off) {
    eemit(eb, 0xA9400000u | (((uint32_t)(off >> 3) & 0x7Fu) << 15) | (xt2 << 10) | (xn << 5) | xt1);
}

/* Emit a tiny AArch64 helper: _vex_print_i64(x0=val, x1=trail: 0=none, 1='\n', 2=' ')
 * Prints signed int64 to fd 1 using Linux write(64) syscall.
 */
static uint32_t emit_print_i64_helper(ElfBuf *eb) {
    uint32_t start = eb->len;
    /* sub sp, sp, #64 */
    eemit(eb, 0xD10103FFu);
    /* x9 = sp + 63 (write backwards), x10 = 10, x11 = x0, x12 = sign */
    eemit(eb, 0x9100FFE9u); /* add x9, sp, #63 */
    /* trailing char: 0=none, 1='\n', else ' ' */
    eemit(eb, 0xB40000C1u); /* cbz x1, +6 insns */
    eemit(eb, 0xF100043Fu); /* cmp x1, #1 */
    eemit(eb, 0x5280014Du); /* mov w13, #10 ('\n') */
    eemit(eb, 0x5280040Eu); /* mov w14, #32 (' ') */
    eemit(eb, 0x9A8E01ADu); /* csel x13, x13, x14, eq */
    eemit(eb, 0x381FF52Du); /* strb w13, [x9], #-1 */

    /* sign handling: x12 = (x0 < 0), x11 = abs(x0) */
    eemit(eb, 0xF100001Fu); /* cmp x0, #0 */
    eemit(eb, 0x9A9FA7ECu); /* cset x12, lt */
    eemit(eb, 0xCB0003EDu); /* neg x13, x0 */
    eemit(eb, 0x9A8D500Bu); /* csel x11, x0, x13, pl */

    eemit(eb, 0xD280014Au); /* mov x10, #10 */
    /* loop: udiv x13, x11, x10; msub x14, x13, x10, x11; add w14, w14, #'0'; strb w14, [x9], #-1; mov x11, x13; cbnz x11, loop */
    uint32_t loop_idx = eb->len;
    eemit(eb, 0x9ACA096Du); /* udiv x13, x11, x10 */
    eemit(eb, 0x9B008000u | (10u << 16) | (11u << 10) | (13u << 5) | 14u);
    eemit(eb, 0x1100C1CEu); /* add w14, w14, #'0' */
    eemit(eb, 0x381FF52Eu); /* strb w14, [x9], #-1 */
    emov_rr(eb, 11, 13);
    int32_t back = (int32_t)loop_idx - (int32_t)eb->len;
    eemit(eb, 0xB5000000u | (((uint32_t)back & 0x7FFFFu) << 5) | 11u); /* cbnz x11, loop */

    /* if x12 == 0 skip '-' */
    eemit(eb, 0xB400006Cu); /* cbz x12, +3 insns */
    eemit(eb, 0x528005ADu); /* mov w13, #'-' (45) */
    eemit(eb, 0x381FF52Du); /* strb w13, [x9], #-1 */

    /* buf = x9 + 1, len = (sp + 64) - buf */
    eemit(eb, 0x91000521u); /* add x1, x9, #1 */
    eemit(eb, 0x910103EAu); /* add x10, sp, #64 */
    eemit(eb, 0xCB010142u); /* sub x2, x10, x1 */
    eemit(eb, 0xD2800020u); /* mov x0, #1 (stdout) */
    eemit(eb, 0xD2800808u); /* mov x8, #64 (__NR_write) */
    eemit(eb, 0xD4000001u); /* svc #0 */
    eemit(eb, 0x910103FFu); /* add sp, sp, #64 */
    eemit(eb, 0xD65F03C0u); /* ret */
    return start;
}

typedef struct { uint32_t insn_idx, target_bc_ip, type, aux; } ElfBrFix;
typedef struct { uint32_t insn_idx, target_func; } ElfCallFix;
typedef struct { uint32_t insn_idx, ro_off; } ElfAdrFix;

bool vex_emit_elf64(VexProgram *prog, const char *out_path, char *err_buf, size_t err_cap) {
    ElfBuf eb = {0};

    /* Check AOT compatibility: integers, booleans, branches, calls, prints of ints/const strings */
    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        VexFunc *fn = &prog->funcs[fi];
        if (fn->arity > 8 || fn->num_regs > 240) {
            snprintf(err_buf, err_cap, "AOT ELF emitter supports up to 8 args and 240 regs per function");
            return false;
        }
        for (uint32_t ip = fn->code_offset; ip < fn->code_offset + fn->code_len; ip++) {
            uint8_t op = vex_op(prog->code[ip]);
            int32_t imm = vex_imm(prog->code[ip]);
            if (op == OP_NEW_ARR || op == OP_NEW_MAP || op == OP_GET_IDX || op == OP_SET_IDX ||
                op == OP_POW || op == OP_CONCAT || op == OP_ASSERT ||
                (op == OP_CALL_BUILTIN && imm != VEX_BI_PRINTF)) {
                snprintf(err_buf, err_cap, "AOT ELF emitter currently supports integer/control/call/print programs (got op %u)", op);
                return false;
            }
            if (op == OP_LOADK) {
                uint8_t t = prog->consts[imm].tag;
                if (t != VEX_TAG_INT && t != VEX_TAG_BOOL && t != VEX_TAG_STR && t != VEX_TAG_FUNC) {
                    snprintf(err_buf, err_cap, "AOT ELF emitter does not yet support float/container constants");
                    return false;
                }
            }
        }
    }

    /* Emit _start stub at index 0:
     *   bl entry_func
     *   mov x8, #94 (exit_group) -> exit with (x0 & 0x7f) or 0
     *   mov x0, #0 (if no explicit return, or keep x0? Keep 0 if entry returned 0/none)
     *   svc #0
     */
    uint32_t start_bl_idx = eb.len;
    eemit(&eb, 0x94000000u); /* BL entry_func */
    /* Exit code 0 for clean standalone scripts (or return val? In Unix main() returns exit status) */
    emov_imm64(&eb, 0, 0);
    emov_imm64(&eb, 8, 94); /* __NR_exit_group */
    eemit(&eb, 0xD4000001u); /* svc #0 */

    uint32_t print_i64_idx = emit_print_i64_helper(&eb);

    uint32_t *func_start = (uint32_t *)calloc(prog->func_len, sizeof(uint32_t));
    ElfCallFix *cfix = (ElfCallFix *)calloc(256, sizeof(ElfCallFix));
    uint32_t ncfix = 0, ccap = 256;
    ElfAdrFix *afix = (ElfAdrFix *)calloc(256, sizeof(ElfAdrFix));
    uint32_t nafix = 0, acap = 256;

    for (uint32_t fi = 0; fi < prog->func_len; fi++) {
        VexFunc *fn = &prog->funcs[fi];
        func_start[fi] = eb.len;

        uint32_t len = fn->code_len;
        uint32_t *bc_to_elf = (uint32_t *)calloc(len + 1, sizeof(uint32_t));
        ElfBrFix *bfix = (ElfBrFix *)calloc(len * 2 + 4, sizeof(ElfBrFix));
        uint32_t nbfix = 0;

        uint32_t spill_bytes = ((fn->num_regs > 8 ? fn->num_regs * 8u : 0u) + 15u) & ~15u;
        uint32_t frame_bytes = 96u + spill_bytes;

        eemit(&eb, 0xD10003FFu | ((frame_bytes & 0xFFFu) << 10));
        estp_off(&eb, 29, 30, 31, 0);
        eemit(&eb, 0x910003FDu);
        estp_off(&eb, 19, 20, 31, 16);
        estp_off(&eb, 21, 22, 31, 32);
        estp_off(&eb, 23, 24, 31, 48);
        estp_off(&eb, 25, 26, 31, 64);
        estp_off(&eb, 27, 28, 31, 80);
        if (spill_bytes > 0) eemit(&eb, 0x910003F3u | (96u << 10));
        for (uint32_t ai = 0; ai < fn->arity; ai++) emov_rr(&eb, 20u + ai, ai);

        int32_t reg_fn[256];
        int32_t reg_str_ro[256];
        int32_t reg_str_len[256];
        VexStr *reg_str_ptr[256];
        for (int r = 0; r < 256; r++) { reg_fn[r] = -1; reg_str_ro[r] = -1; reg_str_len[r] = 0; reg_str_ptr[r] = NULL; }

        uint32_t epi_fix[256];
        uint32_t nepi = 0;

        for (uint32_t i = 0; i < len; i++) {
            bc_to_elf[i] = eb.len;
            uint64_t ins = prog->code[fn->code_offset + i];
            uint8_t op = vex_op(ins), dst = vex_dst(ins), a = vex_a(ins), b = vex_b(ins);
            int32_t imm = vex_imm(ins);

            switch ((VexOp)op) {
                case OP_NOP: break;
                case OP_LOADI: {
                    uint32_t xd = edst_vreg(dst, 9);
                    emov_imm64(&eb, xd, (int64_t)imm);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    reg_fn[dst] = -1; reg_str_ro[dst] = -1;
                    break;
                }
                case OP_LOADK: {
                    VexConst *kc = &prog->consts[imm];
                    if (kc->tag == VEX_TAG_STR) {
                        VexStr *st = (VexStr *)(uintptr_t)kc->val;
                        reg_str_ro[dst] = (int32_t)erodata_add(&eb, st->data, st->len);
                        reg_str_len[dst] = (int32_t)st->len;
                        reg_str_ptr[dst] = st;
                        reg_fn[dst] = -1;
                    } else {
                        uint32_t xd = edst_vreg(dst, 9);
                        emov_imm64(&eb, xd, (int64_t)kc->val);
                        if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                        reg_fn[dst] = (kc->tag == VEX_TAG_FUNC) ? (int32_t)kc->val : -1;
                        reg_str_ro[dst] = -1;
                        reg_str_ptr[dst] = NULL;
                    }
                    break;
                }
                case OP_LOAD_BOOL: {
                    uint32_t xd = edst_vreg(dst, 9);
                    emov_imm64(&eb, xd, a ? 1 : 0);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    reg_fn[dst] = -1; reg_str_ro[dst] = -1;
                    break;
                }
                case OP_LOAD_NONE: {
                    uint32_t xd = edst_vreg(dst, 9);
                    emov_imm64(&eb, xd, 0);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    reg_fn[dst] = -1; reg_str_ro[dst] = -1;
                    break;
                }
                case OP_MOV: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    ecommit_vreg(&eb, dst, xa);
                    reg_fn[dst] = reg_fn[a];
                    reg_str_ro[dst] = reg_str_ro[a];
                    reg_str_len[dst] = reg_str_len[a];
                    reg_str_ptr[dst] = reg_str_ptr[a];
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
                case OP_ADD: case OP_SUB: case OP_MUL:
                case OP_BIT_AND: case OP_BIT_OR: case OP_BIT_XOR:
                case OP_SHL: case OP_SHR: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    uint32_t xb = eload_vreg(&eb, b, 10);
                    uint32_t xd = edst_vreg(dst, 11);
                    uint32_t enc = (op == OP_ADD) ? 0x8B000000u :
                                   (op == OP_SUB) ? 0xCB000000u :
                                   (op == OP_MUL) ? 0x9B007C00u :
                                   (op == OP_BIT_AND) ? 0x8A000000u :
                                   (op == OP_BIT_OR) ? 0xAA000000u :
                                   (op == OP_BIT_XOR) ? 0xCA000000u :
                                   (op == OP_SHL) ? 0x9AC02000u : 0x9AC02800u;
                    eemit(&eb, enc | (xb << 16) | (xa << 5) | xd);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    break;
                }
                case OP_DIV: case OP_IDIV: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    uint32_t xb = eload_vreg(&eb, b, 10);
                    uint32_t xd = edst_vreg(dst, 11);
                    eemit(&eb, 0x9AC00C00u | (xb << 16) | (xa << 5) | xd);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    break;
                }
                case OP_MOD: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    uint32_t xb = eload_vreg(&eb, b, 10);
                    uint32_t xd = edst_vreg(dst, 11);
                    eemit(&eb, 0x9AC00C00u | (xb << 16) | (xa << 5) | 12u);
                    eemit(&eb, 0x9B008000u | (xb << 16) | (xa << 10) | (12u << 5) | xd);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    break;
                }
                case OP_ADDI: case OP_SUBI: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    uint32_t xd = edst_vreg(dst, 11);
                    int32_t v = (op == OP_ADDI) ? imm : -imm;
                    if (v >= 0 && v <= 4095) eemit(&eb, 0x91000000u | ((uint32_t)v << 10) | (xa << 5) | xd);
                    else if (v < 0 && -v <= 4095) eemit(&eb, 0xD1000000u | ((uint32_t)(-v) << 10) | (xa << 5) | xd);
                    else { emov_imm64(&eb, 10, (int64_t)v); eemit(&eb, 0x8B000000u | (10u << 16) | (xa << 5) | xd); }
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    break;
                }
                case OP_NEG: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    uint32_t xd = edst_vreg(dst, 11);
                    eemit(&eb, 0xCB0003E0u | (xa << 16) | xd);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    break;
                }
                case OP_NOT: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    uint32_t xd = edst_vreg(dst, 11);
                    eemit(&eb, 0xF100001Fu | (xa << 5));
                    eemit(&eb, 0x9A9F07E0u | ((0x0u ^ 1u) << 12) | xd);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    break;
                }
                case OP_BIT_NOT: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    uint32_t xd = edst_vreg(dst, 11);
                    eemit(&eb, 0xAA2003E0u | (xa << 16) | xd);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    break;
                }
                case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    uint32_t xb = eload_vreg(&eb, b, 10);
                    uint32_t xd = edst_vreg(dst, 11);
                    eemit(&eb, 0xEB00001Fu | (xb << 16) | (xa << 5));
                    uint32_t cc = (op == OP_EQ) ? 0x0u : (op == OP_NE) ? 0x1u : (op == OP_LT) ? 0xBu :
                                  (op == OP_LE) ? 0xDu : (op == OP_GT) ? 0xCu : 0xAu;
                    eemit(&eb, 0x9A9F07E0u | (((cc ^ 1u) & 0xFu) << 12) | xd);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    break;
                }
                case OP_LTI: {
                    uint32_t xa = eload_vreg(&eb, a, 9);
                    uint32_t xd = edst_vreg(dst, 11);
                    if (imm >= 0 && imm <= 4095) eemit(&eb, 0xF100001Fu | ((uint32_t)imm << 10) | (xa << 5));
                    else { emov_imm64(&eb, 10, (int64_t)imm); eemit(&eb, 0xEB00001Fu | (10u << 16) | (xa << 5)); }
                    eemit(&eb, 0x9A9F07E0u | (((0xBu ^ 1u) & 0xFu) << 12) | xd);
                    if (dst >= 8) ecommit_vreg(&eb, dst, xd);
                    break;
                }
                case OP_JMP: {
                    bfix[nbfix++] = (ElfBrFix){ eb.len, (uint32_t)((int32_t)i + 1 + imm), 0, 0 };
                    eemit(&eb, 0x14000000u);
                    break;
                }
                case OP_JMP_IF_FALSE: case OP_JMP_IF_TRUE: {
                    uint32_t xd = eload_vreg(&eb, dst, 9);
                    bfix[nbfix++] = (ElfBrFix){ eb.len, (uint32_t)((int32_t)i + 1 + imm), (op == OP_JMP_IF_FALSE) ? 2u : 3u, xd };
                    eemit(&eb, 0xB4000000u);
                    break;
                }
                case OP_JMP_LT: case OP_JMP_LE: {
                    uint32_t xd = eload_vreg(&eb, dst, 9);
                    uint32_t xa = eload_vreg(&eb, a, 10);
                    eemit(&eb, 0xEB00001Fu | (xa << 16) | (xd << 5));
                    bfix[nbfix++] = (ElfBrFix){ eb.len, (uint32_t)((int32_t)i + 1 + imm), 1, (op == OP_JMP_LT) ? 0xBu : 0xDu };
                    eemit(&eb, 0x54000000u);
                    break;
                }
                case OP_CALL: {
                    int32_t target_fn = reg_fn[a];
                    if (target_fn < 0) {
                        snprintf(err_buf, err_cap, "AOT ELF emitter requires statically resolvable calls");
                        free(bc_to_elf); free(bfix); free(func_start); free(cfix); free(afix); free(eb.code); free(eb.rodata);
                        return false;
                    }
                    for (uint32_t ai = 0; ai < b; ai++) {
                        uint32_t xv = eload_vreg(&eb, (uint8_t)(dst + 1 + ai), 9);
                        emov_rr(&eb, ai, xv);
                    }
                    if (ncfix >= ccap) { ccap *= 2; cfix = (ElfCallFix *)realloc(cfix, ccap * sizeof(ElfCallFix)); }
                    cfix[ncfix++] = (ElfCallFix){ eb.len, (uint32_t)target_fn };
                    eemit(&eb, 0x94000000u);
                    ecommit_vreg(&eb, dst, 0);
                    reg_str_ro[dst] = -1;
                    break;
                }
                case OP_CALL_BUILTIN: {
                    if (imm == VEX_BI_PRINTF && b >= 1 && reg_str_ptr[a]) {
                        VexStr *fmt = reg_str_ptr[a];
                        uint32_t ai = 1;
                        const char *p = fmt->data;
                        while (*p) {
                            const char *lit_st = p;
                            while (*p && *p != '%') p++;
                            if (p > lit_st) {
                                uint32_t ro = erodata_add(&eb, lit_st, (uint32_t)(p - lit_st));
                                if (nafix >= acap) { acap *= 2; afix = (ElfAdrFix *)realloc(afix, acap * sizeof(ElfAdrFix)); }
                                afix[nafix++] = (ElfAdrFix){ eb.len, ro };
                                eemit(&eb, 0x10000001u);
                                emov_imm64(&eb, 2, (int64_t)(p - lit_st));
                                emov_imm64(&eb, 0, 1);
                                emov_imm64(&eb, 8, 64);
                                eemit(&eb, 0xD4000001u);
                            }
                            if (*p == '%') {
                                p++;
                                if (*p == '%') {
                                    uint8_t pct = '%';
                                    uint32_t ro = erodata_add(&eb, &pct, 1);
                                    if (nafix >= acap) { acap *= 2; afix = (ElfAdrFix *)realloc(afix, acap * sizeof(ElfAdrFix)); }
                                    afix[nafix++] = (ElfAdrFix){ eb.len, ro };
                                    eemit(&eb, 0x10000001u);
                                    emov_imm64(&eb, 2, 1);
                                    emov_imm64(&eb, 0, 1);
                                    emov_imm64(&eb, 8, 64);
                                    eemit(&eb, 0xD4000001u);
                                    p++;
                                    continue;
                                }
                                while (*p && strchr("-+ #0123456789.hlz", *p)) p++;
                                char conv = *p ? *p++ : '\0';
                                if (ai < b && (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'l')) {
                                    uint32_t xv = eload_vreg(&eb, (uint8_t)(a + ai), 9);
                                    ai++;
                                    emov_rr(&eb, 0, xv);
                                    emov_imm64(&eb, 1, 0);
                                    int32_t off = (int32_t)print_i64_idx - (int32_t)eb.len;
                                    eemit(&eb, 0x94000000u | ((uint32_t)off & 0x03FFFFFFu));
                                }
                            }
                        }
                    }
                    break;
                }
                case OP_PRINT: {
                    for (uint32_t pi = 0; pi < a; pi++) {
                        uint8_t vr = (uint8_t)(dst + pi);
                        bool is_last = (pi + 1 == a);
                        if (reg_str_ro[vr] >= 0) {
                            if (nafix >= acap) { acap *= 2; afix = (ElfAdrFix *)realloc(afix, acap * sizeof(ElfAdrFix)); }
                            afix[nafix++] = (ElfAdrFix){ eb.len, (uint32_t)reg_str_ro[vr] };
                            eemit(&eb, 0x10000001u); /* adr x1, ro_off */
                            emov_imm64(&eb, 2, reg_str_len[vr]);
                            emov_imm64(&eb, 0, 1);
                            emov_imm64(&eb, 8, 64);
                            eemit(&eb, 0xD4000001u);
                            if ((is_last && (b & 1)) || !is_last) {
                                uint8_t ch = is_last ? '\n' : ' ';
                                uint32_t ro = erodata_add(&eb, &ch, 1);
                                if (nafix >= acap) { acap *= 2; afix = (ElfAdrFix *)realloc(afix, acap * sizeof(ElfAdrFix)); }
                                afix[nafix++] = (ElfAdrFix){ eb.len, ro };
                                eemit(&eb, 0x10000001u);
                                emov_imm64(&eb, 2, 1);
                                emov_imm64(&eb, 0, 1);
                                emov_imm64(&eb, 8, 64);
                                eemit(&eb, 0xD4000001u);
                            }
                        } else {
                            uint32_t xv = eload_vreg(&eb, vr, 9);
                            emov_rr(&eb, 0, xv);
                            emov_imm64(&eb, 1, is_last ? ((b & 1) ? 1 : 0) : 2);
                            int32_t off = (int32_t)print_i64_idx - (int32_t)eb.len;
                            eemit(&eb, 0x94000000u | ((uint32_t)off & 0x03FFFFFFu));
                        }
                    }
                    break;
                }
                case OP_RET: case OP_HALT: {
                    uint32_t xd = eload_vreg(&eb, dst, 9);
                    emov_rr(&eb, 0, xd);
                    if (nepi < 256) epi_fix[nepi++] = eb.len;
                    eemit(&eb, 0x14000000u);
                    break;
                }
                case OP_RET_NONE: {
                    emov_imm64(&eb, 0, 0);
                    if (nepi < 256) epi_fix[nepi++] = eb.len;
                    eemit(&eb, 0x14000000u);
                    break;
                }
                default:
                    break;
            }
        }
        bc_to_elf[len] = eb.len;

        uint32_t epi_idx = eb.len;
        eldp_off(&eb, 19, 20, 31, 16);
        eldp_off(&eb, 21, 22, 31, 32);
        eldp_off(&eb, 23, 24, 31, 48);
        eldp_off(&eb, 25, 26, 31, 64);
        eldp_off(&eb, 27, 28, 31, 80);
        eldp_off(&eb, 29, 30, 31, 0);
        eemit(&eb, 0x910003FFu | ((frame_bytes & 0xFFFu) << 10));
        eemit(&eb, 0xD65F03C0u);

        for (uint32_t ei = 0; ei < nepi; ei++) {
            int32_t off = (int32_t)epi_idx - (int32_t)epi_fix[ei];
            eb.code[epi_fix[ei]] = 0x14000000u | ((uint32_t)off & 0x03FFFFFFu);
        }
        for (uint32_t bi = 0; bi < nbfix; bi++) {
            ElfBrFix *fx = &bfix[bi];
            uint32_t t_bc = (fx->target_bc_ip <= len) ? fx->target_bc_ip : len;
            int32_t off = (int32_t)bc_to_elf[t_bc] - (int32_t)fx->insn_idx;
            if (fx->type == 0) eb.code[fx->insn_idx] = 0x14000000u | ((uint32_t)off & 0x03FFFFFFu);
            else if (fx->type == 1) eb.code[fx->insn_idx] = 0x54000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (fx->aux & 0xFu);
            else if (fx->type == 2) eb.code[fx->insn_idx] = 0xB4000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (fx->aux & 0x1Fu);
            else eb.code[fx->insn_idx] = 0xB5000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (fx->aux & 0x1Fu);
        }
        free(bc_to_elf);
        free(bfix);
    }

    /* Patch _start BL to entry_func */
    {
        int32_t off = (int32_t)func_start[prog->entry_func] - (int32_t)start_bl_idx;
        eb.code[start_bl_idx] = 0x94000000u | ((uint32_t)off & 0x03FFFFFFu);
    }
    /* Patch inter-function BLs */
    for (uint32_t ci = 0; ci < ncfix; ci++) {
        int32_t off = (int32_t)func_start[cfix[ci].target_func] - (int32_t)cfix[ci].insn_idx;
        eb.code[cfix[ci].insn_idx] = 0x94000000u | ((uint32_t)off & 0x03FFFFFFu);
    }
    /* Patch ADR x1, rodata */
    uint32_t code_bytes = eb.len * 4u;
    for (uint32_t ai = 0; ai < nafix; ai++) {
        uint32_t pc_off = afix[ai].insn_idx * 4u;
        uint32_t tgt_off = code_bytes + afix[ai].ro_off;
        int32_t diff = (int32_t)tgt_off - (int32_t)pc_off;
        uint32_t immhi = ((uint32_t)diff >> 2) & 0x7FFFFu;
        uint32_t immlo = (uint32_t)diff & 0x3u;
        eb.code[afix[ai].insn_idx] = 0x10000001u | (immlo << 29) | (immhi << 5);
    }

    uint64_t hdr_size = sizeof(VexElf64Ehdr) + sizeof(VexElf64Phdr);
    uint64_t total_size = hdr_size + code_bytes + eb.ro_len;
    uint64_t vaddr_base = 0x400000ULL;

    VexElf64Ehdr eh = {0};
    eh.e_ident[0] = 0x7F; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
    eh.e_ident[4] = 2; /* ELFCLASS64 */
    eh.e_ident[5] = 1; /* ELFDATA2LSB */
    eh.e_ident[6] = 1; /* EV_CURRENT */
    eh.e_type = 2;     /* ET_EXEC */
    eh.e_machine = 183;/* EM_AARCH64 */
    eh.e_version = 1;
    eh.e_entry = vaddr_base + hdr_size;
    eh.e_phoff = sizeof(VexElf64Ehdr);
    eh.e_ehsize = sizeof(VexElf64Ehdr);
    eh.e_phentsize = sizeof(VexElf64Phdr);
    eh.e_phnum = 1;

    VexElf64Phdr ph = {0};
    ph.p_type = 1;     /* PT_LOAD */
    ph.p_flags = 5;    /* PF_R | PF_X */
    ph.p_offset = 0;
    ph.p_vaddr = vaddr_base;
    ph.p_paddr = vaddr_base;
    ph.p_filesz = total_size;
    ph.p_memsz = total_size;
    ph.p_align = 0x1000;

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        snprintf(err_buf, err_cap, "cannot open output file: %s", out_path);
        free(func_start); free(cfix); free(afix); free(eb.code); free(eb.rodata);
        return false;
    }
    fwrite(&eh, 1, sizeof(eh), fp);
    fwrite(&ph, 1, sizeof(ph), fp);
    fwrite(eb.code, 1, code_bytes, fp);
    if (eb.ro_len > 0) fwrite(eb.rodata, 1, eb.ro_len, fp);
    fclose(fp);
    chmod(out_path, 0755);

    free(func_start);
    free(cfix);
    free(afix);
    free(eb.code);
    free(eb.rodata);
    return true;
}
