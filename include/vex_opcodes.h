#ifndef VEX_OPCODES_H
#define VEX_OPCODES_H

#include <stdint.h>

typedef enum {
    OP_NOP = 0,
    OP_LOADI,        /* dst = (int64_t)imm32 */
    OP_LOADK,        /* dst = constants[imm32] */
    OP_LOAD_BOOL,    /* dst = (bool)a */
    OP_LOAD_NONE,    /* dst = none */
    OP_MOV,          /* dst = a */

    /* Arithmetic & Bitwise */
    OP_ADD,          /* dst = a + b */
    OP_SUB,          /* dst = a - b */
    OP_MUL,          /* dst = a * b */
    OP_DIV,          /* dst = a / b (float if non-int or C/JS semantics via flag? No, '/' float in py/js/lua, int in c/rs; we separate OP_DIV and OP_IDIV!) */
    OP_IDIV,         /* dst = a // b (integer floor/trunc div) */
    OP_MOD,          /* dst = a % b */
    OP_POW,          /* dst = a ** b */
    OP_ADDI,         /* dst = a + imm32 */
    OP_SUBI,         /* dst = a - imm32 */
    OP_NEG,          /* dst = -a */
    OP_NOT,          /* dst = !truthy(a) */
    OP_BIT_NOT,      /* dst = ~a */
    OP_BIT_AND,      /* dst = a & b */
    OP_BIT_OR,       /* dst = a | b */
    OP_BIT_XOR,      /* dst = a ^ b */
    OP_SHL,          /* dst = a << b */
    OP_SHR,          /* dst = a >> b */

    /* Comparisons */
    OP_EQ,           /* dst = (a == b) */
    OP_NE,           /* dst = (a != b) */
    OP_LT,           /* dst = (a < b) */
    OP_LE,           /* dst = (a <= b) */
    OP_GT,           /* dst = (a > b) */
    OP_GE,           /* dst = (a >= b) */
    OP_LTI,          /* dst = (a < imm32) */

    /* Control Flow */
    OP_JMP,          /* ip += imm32 */
    OP_JMP_IF_FALSE, /* if (!truthy(dst)) ip += imm32 */
    OP_JMP_IF_TRUE,  /* if (truthy(dst)) ip += imm32 */
    OP_JMP_LT,       /* if (dst < a) ip += imm32 (fast loop branch) */
    OP_JMP_LE,       /* if (dst <= a) ip += imm32 (fast loop branch) */

    /* Calls & Returns */
    OP_CALL,         /* dst = call func=a, args=dst+1..dst+b */
    OP_CALL_BUILTIN, /* dst = builtin[imm32](args=a..a+b-1) */
    OP_RET,          /* return dst */
    OP_RET_NONE,     /* return none */

    /* Globals */
    OP_GET_GLOBAL,   /* dst = globals[imm32] */
    OP_SET_GLOBAL,   /* globals[imm32] = a */

    /* Containers & Strings */
    OP_NEW_ARR,      /* dst = new_array(cap=imm32) */
    OP_ARR_PUSH,     /* arr[dst].push(a) */
    OP_NEW_MAP,      /* dst = new_map() */
    OP_GET_IDX,      /* dst = a[b] */
    OP_SET_IDX,      /* dst[a] = b */
    OP_LEN,          /* dst = len(a) */
    OP_CONCAT,       /* dst = concat(a, b) */

    /* I/O & Assertions */
    OP_PRINT,        /* print regs[dst..dst+a-1], b=flags (1=newline, 2=space-sep) */
    OP_ASSERT,       /* assert truthy(dst), msg_const=imm32 */
    OP_HALT,         /* stop VM, result in dst */

    OP_COUNT
} VexOp;

/* 64-bit fixed instruction format:
 * bits  0..7 : op
 * bits  8..15: dst
 * bits 16..23: a
 * bits 24..31: b
 * bits 32..63: imm32 (signed)
 */
static inline uint64_t vex_insn(uint8_t op, uint8_t dst, uint8_t a, uint8_t b, int32_t imm32) {
    return (uint64_t)op
         | ((uint64_t)dst << 8)
         | ((uint64_t)a << 16)
         | ((uint64_t)b << 24)
         | ((uint64_t)(uint32_t)imm32 << 32);
}

static inline uint8_t  vex_op(uint64_t ins)    { return (uint8_t)(ins & 0xFFu); }
static inline uint8_t  vex_dst(uint64_t ins)   { return (uint8_t)((ins >> 8) & 0xFFu); }
static inline uint8_t  vex_a(uint64_t ins)     { return (uint8_t)((ins >> 16) & 0xFFu); }
static inline uint8_t  vex_b(uint64_t ins)     { return (uint8_t)((ins >> 24) & 0xFFu); }
static inline int32_t  vex_imm(uint64_t ins)   { return (int32_t)(uint32_t)(ins >> 32); }

#endif /* VEX_OPCODES_H */
