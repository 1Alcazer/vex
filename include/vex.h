#ifndef VEX_H
#define VEX_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include "vex_opcodes.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VEX_VERSION "3.0.0"

/* Execution & Language Modes */
typedef enum {
    VEX_LANG_AUTO = 0,
    VEX_LANG_PY,
    VEX_LANG_JS,
    VEX_LANG_C,
    VEX_LANG_CPP,
    VEX_LANG_LUA,
    VEX_LANG_RUST,
    VEX_LANG_GO,
    VEX_LANG_RUBY,
    VEX_LANG_JAVA,
    VEX_LANG_KOTLIN,
    VEX_LANG_CSHARP,
    VEX_LANG_ZIG,
    VEX_LANG_SH,
    VEX_LANG_MATH,
    VEX_LANG_VEX,
    VEX_LANG_COUNT
} VexLang;

typedef enum {
    VEX_MODE_AUTO = 0,
    VEX_MODE_INTERP,
    VEX_MODE_JIT,
    VEX_MODE_AOT
} VexMode;

typedef enum {
    VEX_OK = 0,
    VEX_ERR_COMPILE = 1,
    VEX_ERR_RUNTIME = 2,
    VEX_ERR_ASSERT = 3,
    VEX_ERR_STEP_LIMIT = 4,
    VEX_ERR_MEM_LIMIT = 5,
    VEX_ERR_DIV_ZERO = 6,
    VEX_ERR_TYPE = 7,
    VEX_ERR_JIT = 8
} VexStatus;

/* Value Tags (stored in parallel tag array for zero-overhead 64-bit unboxed regs) */
typedef enum {
    VEX_TAG_NONE = 0,
    VEX_TAG_BOOL = 1,
    VEX_TAG_INT  = 2,
    VEX_TAG_FLOAT = 3,
    VEX_TAG_STR  = 4,
    VEX_TAG_ARR  = 5,
    VEX_TAG_MAP  = 6,
    VEX_TAG_FUNC = 7,
    VEX_TAG_BIGINT = 8,
    VEX_TAG_RAT  = 9
} VexTag;

/* Arena Allocator */
typedef struct {
    uint8_t *base;
    size_t   cap;
    size_t   used;
    size_t   peak;
    bool     mmap_owned;
} VexArena;

void  vex_arena_init(VexArena *a, size_t cap_bytes);
void  vex_arena_reset(VexArena *a);
void  vex_arena_free(VexArena *a);
void *vex_arena_alloc(VexArena *a, size_t size, size_t align);
char *vex_arena_strdup(VexArena *a, const char *s, size_t len);

/* String object */
typedef struct {
    uint32_t len;
    uint32_t hash;
    char     data[];
} VexStr;

/* Dynamic Array */
typedef struct {
    uint32_t len;
    uint32_t cap;
    uint64_t *vals;
    uint8_t  *tags;
} VexArr;

/* Hash Map Entry & Map */
typedef struct {
    uint64_t key_val;
    uint8_t  key_tag;
    uint8_t  used; /* 0=empty, 1=occupied */
    uint64_t val;
    uint8_t  tag;
} VexMapEntry;

typedef struct {
    uint32_t len;
    uint32_t cap; /* power of 2 */
    VexMapEntry *entries;
} VexMap;

/* Arbitrary Precision Integer (sign-magnitude, base 2^32 limbs) */
typedef struct {
    int32_t  sign; /* 1, -1, or 0 */
    uint32_t len;
    uint32_t cap;
    uint32_t *limbs;
} VexBigInt;

/* Exact Rational Number */
typedef struct {
    VexBigInt num;
    VexBigInt den; /* always > 0 */
} VexRat;

/* Constant entry */
typedef struct {
    uint64_t val;
    uint8_t  tag;
} VexConst;

/* Compiled Function */
typedef struct {
    const char *name;
    uint32_t    arity;
    uint32_t    num_regs;
    uint32_t    code_offset;
    uint32_t    code_len;
    void       *jit_ptr;
    size_t      jit_size;
    bool        jit_failed;
    bool        is_pure_numeric;
    bool        returns_f64;
} VexFunc;

/* Program / Bytecode Module */
typedef struct {
    uint64_t *code;
    uint32_t  code_len;
    uint32_t  code_cap;

    VexConst *consts;
    uint32_t  const_len;
    uint32_t  const_cap;

    VexFunc  *funcs;
    uint32_t  func_len;
    uint32_t  func_cap;

    const char **global_names;
    uint32_t  global_len;
    uint32_t  global_cap;

    uint32_t  entry_func; /* index 0 = top-level script */
    VexLang   lang;
} VexProgram;

/* Call Frame */
typedef struct {
    uint32_t func_idx;
    uint32_t ip;
    uint32_t reg_base;
    uint32_t ret_reg;
} VexFrame;

#define VEX_MAX_STACK_REGS 8192
#define VEX_MAX_FRAMES     512
#define VEX_MAX_GLOBALS    1024

/* Builtin IDs */
typedef enum {
    VEX_BI_ABS = 0,
    VEX_BI_MIN,
    VEX_BI_MAX,
    VEX_BI_SQRT,
    VEX_BI_FLOOR,
    VEX_BI_CEIL,
    VEX_BI_ROUND,
    VEX_BI_POW,
    VEX_BI_GCD,
    VEX_BI_LCM,
    VEX_BI_MODPOW,
    VEX_BI_FACTORIAL,
    VEX_BI_COMB,
    VEX_BI_SIN,
    VEX_BI_COS,
    VEX_BI_TAN,
    VEX_BI_LOG,
    VEX_BI_EXP,
    VEX_BI_LEN,
    VEX_BI_PUSH,
    VEX_BI_POP,
    VEX_BI_SUM,
    VEX_BI_INT,
    VEX_BI_FLOAT,
    VEX_BI_STR,
    VEX_BI_BOOL,
    VEX_BI_RANGE,
    VEX_BI_ORD,
    VEX_BI_CHR,
    VEX_BI_SORT,
    VEX_BI_REVERSE,
    VEX_BI_PRINTF,
    VEX_BI_IS_PRIME,
    /* String & Array & Dict methods */
    VEX_BI_SPLIT,
    VEX_BI_JOIN,
    VEX_BI_STRIP,
    VEX_BI_UPPER,
    VEX_BI_LOWER,
    VEX_BI_FIND,
    VEX_BI_REPLACE,
    VEX_BI_STARTSWITH,
    VEX_BI_ENDSWITH,
    VEX_BI_SLICE,
    VEX_BI_CONTAINS,
    VEX_BI_SORTED,
    VEX_BI_REVERSED,
    VEX_BI_ENUMERATE,
    VEX_BI_ZIP,
    VEX_BI_ANY,
    VEX_BI_ALL,
    VEX_BI_KEYS,
    VEX_BI_VALUES,
    /* Higher-order functional */
    VEX_BI_MAP,
    VEX_BI_FILTER,
    VEX_BI_REDUCE,
    /* Built-in numpy-lite vector/matrix engine */
    VEX_BI_NP_ZEROS,
    VEX_BI_NP_ONES,
    VEX_BI_NP_ARANGE,
    VEX_BI_NP_LINSPACE,
    VEX_BI_NP_DOT,
    VEX_BI_NP_MEAN,
    VEX_BI_NP_STD,
    VEX_BI_NP_ARGMAX,
    VEX_BI_NP_ARGMIN,
    VEX_BI_NP_MATMUL,
    VEX_BI_COUNT
} VexBuiltinId;

/* VM Instance */
typedef struct VexVM {
    VexArena   arena;
    VexProgram *prog;

    uint64_t  *vals;
    uint8_t   *tags;

    uint64_t  *global_vals;
    uint8_t   *global_tags;

    VexFrame  *frames;
    uint32_t   frame_count;

    uint64_t   gas_limit;
    uint64_t   gas_remaining;
    uint64_t   steps_executed;

    VexStatus  status;
    char       error_msg[256];

    /* Captured stdout buffer (for RLVR / embedded API) or direct stdout */
    bool       capture_stdout;
    char      *out_buf;
    size_t     out_len;
    size_t     out_cap;

    /* Result of execution */
    uint64_t   ret_val;
    uint8_t    ret_tag;

    bool       allow_jit;
    bool       use_asm_vm;
} VexVM;

/* Execution Options & Result */
typedef struct {
    VexLang  lang;
    VexMode  mode;
    size_t   mem_bytes;      /* default 1MB */
    uint64_t step_limit;     /* default 50,000,000 (0 = unlimited) */
    bool     capture_stdout;
    bool     use_asm_vm;
    bool     allow_fallback; /* optional external toolchain fallback */
    const char *emit_elf_path;
} VexOptions;

typedef struct {
    VexStatus status;
    uint64_t  ret_val;
    uint8_t   ret_tag;
    char     *stdout_str;
    size_t    stdout_len;
    char      error_msg[256];
    uint64_t  steps_executed;
    double    compile_us;
    double    exec_us;
    size_t    peak_mem_bytes;
    const char *backend_used;
    VexLang   detected_lang;
} VexExecResult;

/* Core Helpers */
static inline double vex_u64_to_f64(uint64_t u) {
    double d;
    __builtin_memcpy(&d, &u, sizeof(d));
    return d;
}
static inline uint64_t vex_f64_to_u64(double d) {
    uint64_t u;
    __builtin_memcpy(&u, &d, sizeof(u));
    return u;
}

const char *vex_lang_name(VexLang lang);
VexLang     vex_detect_lang(const char *filename, const char *src, size_t len);

/* Value / Container Helpers */
VexStr *vex_str_new(VexVM *vm, const char *s, uint32_t len);
VexArr *vex_arr_new(VexVM *vm, uint32_t cap);
void    vex_arr_push(VexVM *vm, VexArr *arr, uint64_t val, uint8_t tag);
VexMap *vex_map_new(VexVM *vm, uint32_t cap);
void    vex_map_set(VexVM *vm, VexMap *m, uint64_t kv, uint8_t kt, uint64_t v, uint8_t t);
bool    vex_map_get(VexMap *m, uint64_t kv, uint8_t kt, uint64_t *out_v, uint8_t *out_t);
bool    vex_is_truthy(uint64_t val, uint8_t tag);
void    vex_val_to_str(VexVM *vm, uint64_t val, uint8_t tag, char *buf, size_t cap);

/* BigInt & Exact Rational Math */
void vex_bi_from_i64(VexArena *a, VexBigInt *out, int64_t v);
bool vex_bi_from_str(VexArena *a, VexBigInt *out, const char *s, size_t len);
int  vex_bi_cmp(const VexBigInt *a, const VexBigInt *b);
void vex_bi_add(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y);
void vex_bi_sub(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y);
void vex_bi_mul(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y);
bool vex_bi_divmod(VexArena *a, VexBigInt *q, VexBigInt *r, const VexBigInt *x, const VexBigInt *y);
void vex_bi_gcd(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y);
void vex_bi_pow(VexArena *a, VexBigInt *out, const VexBigInt *base, uint64_t exp);
char *vex_bi_to_str(VexArena *a, const VexBigInt *x);

void vex_rat_from_i64(VexArena *a, VexRat *out, int64_t num, int64_t den);
void vex_rat_norm(VexArena *a, VexRat *r);
void vex_rat_add(VexArena *a, VexRat *out, const VexRat *x, const VexRat *y);
void vex_rat_sub(VexArena *a, VexRat *out, const VexRat *x, const VexRat *y);
void vex_rat_mul(VexArena *a, VexRat *out, const VexRat *x, const VexRat *y);
bool vex_rat_div(VexArena *a, VexRat *out, const VexRat *x, const VexRat *y);
bool vex_rat_pow(VexArena *a, VexRat *out, const VexRat *x, int64_t exp);
int  vex_rat_cmp(VexArena *a, const VexRat *x, const VexRat *y);
char *vex_rat_to_str(VexArena *a, const VexRat *r);

/* Polyglot Compiler */
bool vex_compile(VexArena *a, const char *src, size_t len, VexLang lang, VexProgram **out_prog, char *err_buf, size_t err_cap);

/* VM & AArch64 Assembly Kernel */
void vex_vm_init(VexVM *vm, size_t mem_bytes);
void vex_vm_reset(VexVM *vm);
void vex_vm_destroy(VexVM *vm);
VexStatus vex_vm_run(VexVM *vm, VexProgram *prog, const VexOptions *opts);

/* Assembly kernel signature (src/vm_arm64.S) */
int32_t vex_asm_run(
    uint64_t *code,
    uint32_t  ip,
    uint32_t  code_len,
    uint64_t *vals,
    uint8_t  *tags,
    uint64_t *gas_rem,
    VexVM    *vm,
    uint32_t *out_pair
);

/* Slow opcode bridge called from assembly or C VM */
int32_t vex_vm_exec_op(VexVM *vm, VexFrame *frame, uint64_t insn, bool *out_done);

/* AArch64 Native JIT Compiler */
bool vex_jit_compile_func(VexProgram *prog, uint32_t func_idx);
bool vex_jit_run(VexVM *vm, VexProgram *prog, VexStatus *out_status);
void vex_jit_free_program(VexProgram *prog);

/* AOT Tiny ELF64 Emitter */
bool vex_emit_elf64(VexProgram *prog, const char *out_path, char *err_buf, size_t err_cap);

/* High-level single-call execution */
void vex_exec(const char *src, size_t len, const VexOptions *opts, VexExecResult *res);
void vex_exec_result_free(VexExecResult *res);

/* RLVR Math & Code Verifier */
typedef struct {
    bool   equivalent;
    bool   parsed_ok;
    double score; /* 1.0 or 0.0 */
    char   pred_norm[256];
    char   truth_norm[256];
    char   reason[128];
} VexMathVerifyResult;

bool vex_math_eval_exact(VexArena *a, const char *expr, VexRat *out_rat, double *out_f64, bool *is_exact, char *err, size_t err_cap);
void vex_rlvr_verify_math(VexArena *a, const char *pred, const char *truth, bool order_insensitive, VexMathVerifyResult *out);
int  vex_rlvr_run_jsonl(FILE *in_fp, FILE *out_fp, int num_threads, uint64_t step_limit, size_t mem_bytes, bool allow_jit);

/* C ABI exports for Python / FFI RLVR callers */
double vex_ffi_verify_math(const char *pred, const char *truth, int order_insensitive);
double vex_ffi_verify_code(const char *lang, const char *code, const char *tests, uint64_t step_limit, int use_jit);
int    vex_ffi_verify_math_batch(const char **preds, const char **truths, int n, int order_insensitive, double *out_scores);
int    vex_ffi_verify_code_batch(const char *lang, const char **codes, const char **tests, int n, uint64_t step_limit, int use_jit, double *out_scores);

#ifdef __cplusplus
}
#endif

#endif /* VEX_H */
