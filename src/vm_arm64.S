/*
 * Vex v2.0 AArch64 Direct-Threaded Assembly Fast-Path VM Dispatch Kernel
 *
 * int32_t vex_asm_run(
 *     uint64_t *code,     // x0 -> x19
 *     uint32_t  ip,       // w1 -> w20
 *     uint32_t  code_len, // w2 -> w21
 *     uint64_t *vals,     // x3 -> x22
 *     uint8_t  *tags,     // x4 -> x23
 *     uint64_t *gas_rem,  // x5 -> x24 (val cached in x25)
 *     VexVM    *vm,       // x6 -> x26
 *     uint32_t *out_pair  // x7 -> x27 ([0]=ip, [1]=dst_reg)
 * );
 *
 * Return values:
 *   0 = HALT
 *   1 = Slow opcode (needs C handler at out_pair[0])
 *   2 = Gas / step limit exhausted
 */

.macro DISPATCH_NEXT
    cmp w20, w21
    b.hs .Ldone_halt
    cmn x25, #1
    b.eq 1f
    cbz x25, .Lgas_out
    sub x25, x25, #1
1:
    ldr x0, [x19, x20, lsl #3]
    and w1, w0, #0xff
    cmp w1, #50
    b.hi .Lslow_op_refund
    ubfx w2, w0, #8, #8
    ubfx w3, w0, #16, #8
    ubfx w4, w0, #24, #8
    asr x5, x0, #32
    ldrsw x6, [x28, x1, lsl #2]
    add x6, x28, x6
    br x6
.endm

.text
.align 4
.global vex_asm_run
.type vex_asm_run, %function

vex_asm_run:
    stp x29, x30, [sp, #-96]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]

    mov x19, x0          /* code */
    mov w20, w1          /* ip */
    mov w21, w2          /* code_len */
    mov x22, x3          /* vals */
    mov x23, x4          /* tags */
    mov x24, x5          /* &gas_rem */
    ldr x25, [x24]       /* gas_rem */
    mov x26, x6          /* vm */
    mov x27, x7          /* out_pair */
    adr x28, .Ljump_tbl  /* jump table base */

    DISPATCH_NEXT

.align 2
.Ljump_tbl:
    .word .Lop_nop - .Ljump_tbl          /* 0: OP_NOP */
    .word .Lop_loadi - .Ljump_tbl        /* 1: OP_LOADI */
    .word .Lslow_op_refund - .Ljump_tbl  /* 2: OP_LOADK */
    .word .Lop_load_bool - .Ljump_tbl    /* 3: OP_LOAD_BOOL */
    .word .Lop_load_none - .Ljump_tbl    /* 4: OP_LOAD_NONE */
    .word .Lop_mov - .Ljump_tbl          /* 5: OP_MOV */
    .word .Lop_add - .Ljump_tbl          /* 6: OP_ADD */
    .word .Lop_sub - .Ljump_tbl          /* 7: OP_SUB */
    .word .Lop_mul - .Ljump_tbl          /* 8: OP_MUL */
    .word .Lslow_op_refund - .Ljump_tbl  /* 9: OP_DIV */
    .word .Lop_idiv - .Ljump_tbl         /* 10: OP_IDIV */
    .word .Lop_mod - .Ljump_tbl          /* 11: OP_MOD */
    .word .Lslow_op_refund - .Ljump_tbl  /* 12: OP_POW */
    .word .Lop_addi - .Ljump_tbl         /* 13: OP_ADDI */
    .word .Lop_subi - .Ljump_tbl         /* 14: OP_SUBI */
    .word .Lop_neg - .Ljump_tbl          /* 15: OP_NEG */
    .word .Lop_not - .Ljump_tbl          /* 16: OP_NOT */
    .word .Lop_bit_not - .Ljump_tbl      /* 17: OP_BIT_NOT */
    .word .Lop_bit_and - .Ljump_tbl      /* 18: OP_BIT_AND */
    .word .Lop_bit_or - .Ljump_tbl       /* 19: OP_BIT_OR */
    .word .Lop_bit_xor - .Ljump_tbl      /* 20: OP_BIT_XOR */
    .word .Lop_shl - .Ljump_tbl          /* 21: OP_SHL */
    .word .Lop_shr - .Ljump_tbl          /* 22: OP_SHR */
    .word .Lop_eq - .Ljump_tbl           /* 23: OP_EQ */
    .word .Lop_ne - .Ljump_tbl           /* 24: OP_NE */
    .word .Lop_lt - .Ljump_tbl           /* 25: OP_LT */
    .word .Lop_le - .Ljump_tbl           /* 26: OP_LE */
    .word .Lop_gt - .Ljump_tbl           /* 27: OP_GT */
    .word .Lop_ge - .Ljump_tbl           /* 28: OP_GE */
    .word .Lop_lti - .Ljump_tbl          /* 29: OP_LTI */
    .word .Lop_jmp - .Ljump_tbl          /* 30: OP_JMP */
    .word .Lop_jmp_if_false - .Ljump_tbl /* 31: OP_JMP_IF_FALSE */
    .word .Lop_jmp_if_true - .Ljump_tbl  /* 32: OP_JMP_IF_TRUE */
    .word .Lop_jmp_lt - .Ljump_tbl       /* 33: OP_JMP_LT */
    .word .Lop_jmp_le - .Ljump_tbl       /* 34: OP_JMP_LE */
    .word .Lslow_op_refund - .Ljump_tbl  /* 35: OP_CALL */
    .word .Lslow_op_refund - .Ljump_tbl  /* 36: OP_CALL_BUILTIN */
    .word .Lslow_op_refund - .Ljump_tbl  /* 37: OP_RET */
    .word .Lslow_op_refund - .Ljump_tbl  /* 38: OP_RET_NONE */
    .word .Lslow_op_refund - .Ljump_tbl  /* 39: OP_GET_GLOBAL */
    .word .Lslow_op_refund - .Ljump_tbl  /* 40: OP_SET_GLOBAL */
    .word .Lslow_op_refund - .Ljump_tbl  /* 41: OP_NEW_ARR */
    .word .Lslow_op_refund - .Ljump_tbl  /* 42: OP_ARR_PUSH */
    .word .Lslow_op_refund - .Ljump_tbl  /* 43: OP_NEW_MAP */
    .word .Lslow_op_refund - .Ljump_tbl  /* 44: OP_GET_IDX */
    .word .Lslow_op_refund - .Ljump_tbl  /* 45: OP_SET_IDX */
    .word .Lslow_op_refund - .Ljump_tbl  /* 46: OP_LEN */
    .word .Lslow_op_refund - .Ljump_tbl  /* 47: OP_CONCAT */
    .word .Lslow_op_refund - .Ljump_tbl  /* 48: OP_PRINT */
    .word .Lslow_op_refund - .Ljump_tbl  /* 49: OP_ASSERT */
    .word .Lop_halt - .Ljump_tbl         /* 50: OP_HALT */

.Lop_nop:
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_loadi:
    str x5, [x22, x2, lsl #3]
    mov w9, #2
    strb w9, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_load_bool:
    cmp w3, #0
    cset x9, ne
    str x9, [x22, x2, lsl #3]
    mov w9, #1
    strb w9, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_load_none:
    str xzr, [x22, x2, lsl #3]
    strb wzr, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_mov:
    ldr x9, [x22, x3, lsl #3]
    ldrb w10, [x23, x3]
    str x9, [x22, x2, lsl #3]
    strb w10, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_add:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Ladd_try_f64
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    add x9, x9, x10
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT
.Ladd_try_f64:
    cmp w9, #3
    b.ne .Lslow_op_refund
    cmp w10, #3
    b.ne .Lslow_op_refund
    ldr d0, [x22, x3, lsl #3]
    ldr d1, [x22, x4, lsl #3]
    fadd d0, d0, d1
    str d0, [x22, x2, lsl #3]
    mov w11, #3
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_sub:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lsub_try_f64
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    sub x9, x9, x10
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT
.Lsub_try_f64:
    cmp w9, #3
    b.ne .Lslow_op_refund
    cmp w10, #3
    b.ne .Lslow_op_refund
    ldr d0, [x22, x3, lsl #3]
    ldr d1, [x22, x4, lsl #3]
    fsub d0, d0, d1
    str d0, [x22, x2, lsl #3]
    mov w11, #3
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_mul:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lmul_try_f64
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    mul x9, x9, x10
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT
.Lmul_try_f64:
    cmp w9, #3
    b.ne .Lslow_op_refund
    cmp w10, #3
    b.ne .Lslow_op_refund
    ldr d0, [x22, x3, lsl #3]
    ldr d1, [x22, x4, lsl #3]
    fmul d0, d0, d1
    str d0, [x22, x2, lsl #3]
    mov w11, #3
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_idiv:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cbz x10, .Lslow_op_refund
    orr x11, x9, x10
    tbnz x11, #63, .Lslow_op_refund
    udiv x9, x9, x10
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_mod:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cbz x10, .Lslow_op_refund
    orr x11, x9, x10
    tbnz x11, #63, .Lslow_op_refund
    udiv x11, x9, x10
    msub x9, x11, x10, x9
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_addi:
    ldrb w9, [x23, x3]
    cmp w9, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    add x9, x9, x5
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_subi:
    ldrb w9, [x23, x3]
    cmp w9, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    sub x9, x9, x5
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_neg:
    ldrb w9, [x23, x3]
    cmp w9, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    neg x9, x9
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_not:
    ldrb w9, [x23, x3]
    cbz w9, .Lnot_true
    cmp w9, #2
    b.hi .Lslow_op_refund
    ldr x10, [x22, x3, lsl #3]
    cmp x10, #0
    cset x9, eq
    b .Lnot_store
.Lnot_true:
    mov x9, #1
.Lnot_store:
    str x9, [x22, x2, lsl #3]
    mov w11, #1
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_bit_not:
    ldrb w9, [x23, x3]
    cmp w9, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    mvn x9, x9
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_bit_and:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    and x9, x9, x10
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_bit_or:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    orr x9, x9, x10
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_bit_xor:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    eor x9, x9, x10
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_shl:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cmp x10, #63
    b.hi .Lslow_op_refund
    lsl x9, x9, x10
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_shr:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cmp x10, #63
    b.hi .Lslow_op_refund
    asr x9, x9, x10
    str x9, [x22, x2, lsl #3]
    mov w11, #2
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_eq:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cmp x9, x10
    cset x9, eq
    str x9, [x22, x2, lsl #3]
    mov w11, #1
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_ne:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cmp x9, x10
    cset x9, ne
    str x9, [x22, x2, lsl #3]
    mov w11, #1
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_lt:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cmp x9, x10
    cset x9, lt
    str x9, [x22, x2, lsl #3]
    mov w11, #1
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_le:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cmp x9, x10
    cset x9, le
    str x9, [x22, x2, lsl #3]
    mov w11, #1
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_gt:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cmp x9, x10
    cset x9, gt
    str x9, [x22, x2, lsl #3]
    mov w11, #1
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_ge:
    ldrb w9, [x23, x3]
    ldrb w10, [x23, x4]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    ldr x10, [x22, x4, lsl #3]
    cmp x9, x10
    cset x9, ge
    str x9, [x22, x2, lsl #3]
    mov w11, #1
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_lti:
    ldrb w9, [x23, x3]
    cmp w9, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x3, lsl #3]
    cmp x9, x5
    cset x9, lt
    str x9, [x22, x2, lsl #3]
    mov w11, #1
    strb w11, [x23, x2]
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_jmp:
    add w20, w20, #1
    add w20, w20, w5
    DISPATCH_NEXT

.Lop_jmp_if_false:
    ldrb w9, [x23, x2]
    cbz w9, .Ljmp_taken
    cmp w9, #2
    b.hi .Lslow_op_refund
    ldr x10, [x22, x2, lsl #3]
    cbz x10, .Ljmp_taken
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_jmp_if_true:
    ldrb w9, [x23, x2]
    cbz w9, .Ljmp_not_taken
    cmp w9, #2
    b.hi .Lslow_op_refund
    ldr x10, [x22, x2, lsl #3]
    cbnz x10, .Ljmp_taken
.Ljmp_not_taken:
    add w20, w20, #1
    DISPATCH_NEXT

.Ljmp_taken:
    add w20, w20, #1
    add w20, w20, w5
    DISPATCH_NEXT

.Lop_jmp_lt:
    ldrb w9, [x23, x2]
    ldrb w10, [x23, x3]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x2, lsl #3]
    ldr x10, [x22, x3, lsl #3]
    cmp x9, x10
    b.lt .Ljmp_taken
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_jmp_le:
    ldrb w9, [x23, x2]
    ldrb w10, [x23, x3]
    cmp w9, #2
    b.ne .Lslow_op_refund
    cmp w10, #2
    b.ne .Lslow_op_refund
    ldr x9, [x22, x2, lsl #3]
    ldr x10, [x22, x3, lsl #3]
    cmp x9, x10
    b.le .Ljmp_taken
    add w20, w20, #1
    DISPATCH_NEXT

.Lop_halt:
    str x25, [x24]
    str w20, [x27]
    str w2, [x27, #4]
    mov w0, #0
    b .Lexit

.Ldone_halt:
    str x25, [x24]
    str w20, [x27]
    str wzr, [x27, #4]
    mov w0, #0
    b .Lexit

.Lslow_op_refund:
    cmn x25, #1
    b.eq .Lslow_no_refund
    add x25, x25, #1
.Lslow_no_refund:
    str x25, [x24]
    str w20, [x27]
    str w2, [x27, #4]
    mov w0, #1
    b .Lexit

.Lgas_out:
    str x25, [x24]
    str w20, [x27]
    str wzr, [x27, #4]
    mov w0, #2

.Lexit:
    ldp x19, x20, [sp, #16]
    ldp x21, x22, [sp, #32]
    ldp x23, x24, [sp, #48]
    ldp x25, x26, [sp, #64]
    ldp x27, x28, [sp, #80]
    ldp x29, x30, [sp], #96
    ret

.section .note.GNU-stack,"",%progbits
