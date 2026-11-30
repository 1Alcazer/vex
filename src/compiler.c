#include "compiler_internal.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    uint32_t    len;
    uint8_t     reg;
    int         depth;
} LocalVar;

typedef struct {
    uint32_t *breaks;
    uint32_t  nbreaks;
    uint32_t  cap_breaks;
    uint32_t *continues;
    uint32_t  nconts;
    uint32_t  cap_conts;
    int       depth;
} LoopCtx;

typedef struct {
    uint64_t *code;
    uint32_t  code_len;
    uint32_t  code_cap;
    LocalVar  locals[256];
    uint32_t  nlocals;
    uint8_t   reg_top;
    uint8_t   max_regs;
    int       depth;
    LoopCtx   loops[32];
    int       nloops;
    uint32_t  func_idx;
} FuncCtx;

typedef struct {
    VexArena   *arena;
    VexProgram *prog;
    VexTok     *toks;
    uint32_t    ntoks;
    uint32_t    pos;
    VexLang     lang;
    FuncCtx    *cur;
    FuncCtx    *fctx[256];
    uint32_t    nfctx;
    bool        had_error;
    char       *err_buf;
    size_t      err_cap;
    bool        has_main_func;
    uint32_t    main_func_idx;
} Parser;

static void c_err(Parser *p, const char *fmt, ...) {
    if (p->had_error) return;
    p->had_error = true;
    uint32_t line = (p->pos < p->ntoks) ? p->toks[p->pos].line : 0;
    int off = snprintf(p->err_buf, p->err_cap, "line %u: ", line);
    if (off < 0) off = 0;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->err_buf + off, (size_t)off < p->err_cap ? p->err_cap - (size_t)off : 0, fmt, ap);
    va_end(ap);
}

static VexTok *peek(Parser *p, int offset) {
    uint32_t idx = p->pos + (uint32_t)offset;
    if (idx >= p->ntoks) return &p->toks[p->ntoks - 1];
    return &p->toks[idx];
}

static VexTok *cur_tok(Parser *p) { return peek(p, 0); }

static bool check(Parser *p, VexTokKind k) { return cur_tok(p)->kind == k; }

static bool match(Parser *p, VexTokKind k) {
    if (check(p, k)) { p->pos++; return true; }
    return false;
}

static VexTok *advance_tok(Parser *p) {
    VexTok *t = cur_tok(p);
    if (p->pos + 1 < p->ntoks) p->pos++;
    return t;
}

static void skip_sep(Parser *p) {
    while (check(p, TOK_NEWLINE) || check(p, TOK_SEMI)) p->pos++;
}

static void expect_stmt_end(Parser *p) {
    if (p->lang == VEX_LANG_PY) {
        while (check(p, TOK_NEWLINE) || check(p, TOK_SEMI)) p->pos++;
    } else {
        while (check(p, TOK_SEMI) || check(p, TOK_NEWLINE)) p->pos++;
    }
}

static uint32_t add_const(Parser *p, uint64_t val, uint8_t tag) {
    VexProgram *prog = p->prog;
    for (uint32_t i = 0; i < prog->const_len; i++) {
        if (prog->consts[i].tag == tag && prog->consts[i].val == val) {
            if (tag != VEX_TAG_STR) return i;
        }
    }
    if (prog->const_len >= prog->const_cap) {
        uint32_t nc = prog->const_cap ? prog->const_cap * 2 : 64;
        VexConst *n = (VexConst *)vex_arena_alloc(p->arena, nc * sizeof(VexConst), 8);
        if (!n) { c_err(p, "OOM const pool"); return 0; }
        if (prog->const_len > 0) memcpy(n, prog->consts, prog->const_len * sizeof(VexConst));
        prog->consts = n;
        prog->const_cap = nc;
    }
    uint32_t idx = prog->const_len++;
    prog->consts[idx].val = val;
    prog->consts[idx].tag = tag;
    return idx;
}

static uint32_t add_str_const(Parser *p, const char *s, uint32_t len) {
    VexStr *st = (VexStr *)vex_arena_alloc(p->arena, sizeof(VexStr) + len + 1, 8);
    if (!st) { c_err(p, "OOM string const"); return 0; }
    st->len = len;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
    st->hash = h;
    if (len > 0 && s) memcpy(st->data, s, len);
    st->data[len] = '\0';
    return add_const(p, (uint64_t)(uintptr_t)st, VEX_TAG_STR);
}

static int32_t find_global(Parser *p, const char *name, uint32_t len) {
    VexProgram *prog = p->prog;
    for (uint32_t i = 0; i < prog->global_len; i++) {
        if (prog->global_names[i] && strlen(prog->global_names[i]) == len &&
            memcmp(prog->global_names[i], name, len) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

static uint32_t intern_global(Parser *p, const char *name, uint32_t len) {
    int32_t idx = find_global(p, name, len);
    if (idx >= 0) return (uint32_t)idx;
    VexProgram *prog = p->prog;
    if (prog->global_len >= prog->global_cap) {
        uint32_t nc = prog->global_cap ? prog->global_cap * 2 : 64;
        const char **nn = (const char **)vex_arena_alloc(p->arena, nc * sizeof(char *), 8);
        if (!nn) { c_err(p, "OOM globals"); return 0; }
        if (prog->global_len > 0) memcpy(nn, prog->global_names, prog->global_len * sizeof(char *));
        prog->global_names = nn;
        prog->global_cap = nc;
    }
    uint32_t gi = prog->global_len++;
    prog->global_names[gi] = vex_arena_strdup(p->arena, name, len);
    return gi;
}

static int32_t find_func(Parser *p, const char *name, uint32_t len) {
    VexProgram *prog = p->prog;
    for (uint32_t i = 0; i < prog->func_len; i++) {
        if (prog->funcs[i].name && strlen(prog->funcs[i].name) == len &&
            memcmp(prog->funcs[i].name, name, len) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

static uint32_t new_func(Parser *p, const char *name, uint32_t len, uint32_t arity) {
    VexProgram *prog = p->prog;
    if (prog->func_len >= prog->func_cap) {
        uint32_t nc = prog->func_cap ? prog->func_cap * 2 : 16;
        VexFunc *nf = (VexFunc *)vex_arena_alloc(p->arena, nc * sizeof(VexFunc), 8);
        if (!nf) { c_err(p, "OOM funcs"); return 0; }
        if (prog->func_len > 0) memcpy(nf, prog->funcs, prog->func_len * sizeof(VexFunc));
        prog->funcs = nf;
        prog->func_cap = nc;
    }
    uint32_t fi = prog->func_len++;
    memset(&prog->funcs[fi], 0, sizeof(VexFunc));
    prog->funcs[fi].name = name ? vex_arena_strdup(p->arena, name, len) : NULL;
    prog->funcs[fi].arity = arity;
    if (name && len > 0) intern_global(p, name, len);

    FuncCtx *fc = (FuncCtx *)vex_arena_alloc(p->arena, sizeof(FuncCtx), 8);
    fc->func_idx = fi;
    p->fctx[fi] = fc;
    if (fi >= p->nfctx) p->nfctx = fi + 1;
    return fi;
}

static uint32_t emit(Parser *p, uint8_t op, uint8_t dst, uint8_t a, uint8_t b, int32_t imm) {
    FuncCtx *f = p->cur;
    if (f->code_len >= f->code_cap) {
        uint32_t nc = f->code_cap ? f->code_cap * 2 : 128;
        uint64_t *ncode = (uint64_t *)vex_arena_alloc(p->arena, nc * sizeof(uint64_t), 8);
        if (!ncode) { c_err(p, "OOM code"); return 0; }
        if (f->code_len > 0) memcpy(ncode, f->code, f->code_len * sizeof(uint64_t));
        f->code = ncode;
        f->code_cap = nc;
    }
    uint32_t idx = f->code_len++;
    f->code[idx] = vex_insn(op, dst, a, b, imm);
    return idx;
}

static void patch_jmp(Parser *p, uint32_t insn_idx, uint32_t target_idx) {
    uint64_t ins = p->cur->code[insn_idx];
    int32_t rel = (int32_t)target_idx - (int32_t)insn_idx - 1;
    p->cur->code[insn_idx] = (ins & 0xFFFFFFFFULL) | ((uint64_t)(uint32_t)rel << 32);
}

static uint8_t alloc_reg(Parser *p) {
    FuncCtx *f = p->cur;
    if (f->reg_top >= 250) { c_err(p, "register limit exceeded in function"); return 249; }
    uint8_t r = f->reg_top++;
    if (f->reg_top > f->max_regs) f->max_regs = f->reg_top;
    return r;
}

static int32_t find_local(FuncCtx *f, const char *name, uint32_t len) {
    for (int32_t i = (int32_t)f->nlocals - 1; i >= 0; i--) {
        if (f->locals[i].len == len && memcmp(f->locals[i].name, name, len) == 0) {
            return f->locals[i].reg;
        }
    }
    return -1;
}

static uint8_t add_local(Parser *p, const char *name, uint32_t len) {
    FuncCtx *f = p->cur;
    for (int32_t i = (int32_t)f->nlocals - 1; i >= 0; i--) {
        if (f->locals[i].depth < f->depth) break;
        if (f->locals[i].len == len && memcmp(f->locals[i].name, name, len) == 0) {
            return f->locals[i].reg;
        }
    }
    if (f->nlocals >= 240) { c_err(p, "too many local variables"); return 0; }
    uint8_t r = alloc_reg(p);
    f->locals[f->nlocals++] = (LocalVar){ name, len, r, f->depth };
    return r;
}

static void enter_scope(FuncCtx *f) { f->depth++; }

static void leave_scope(FuncCtx *f) {
    while (f->nlocals > 0 && f->locals[f->nlocals - 1].depth == f->depth) {
        f->nlocals--;
    }
    f->depth--;
}

static void emit_load_int(Parser *p, uint8_t dst, int64_t v) {
    if (v >= INT32_MIN && v <= INT32_MAX) {
        emit(p, OP_LOADI, dst, 0, 0, (int32_t)v);
    } else {
        uint32_t ki = add_const(p, (uint64_t)v, VEX_TAG_INT);
        emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
    }
}

static int32_t lookup_builtin(const char *name, uint32_t len) {
    struct { const char *n; VexBuiltinId id; } tbl[] = {
        {"abs", VEX_BI_ABS}, {"min", VEX_BI_MIN}, {"max", VEX_BI_MAX},
        {"sqrt", VEX_BI_SQRT}, {"floor", VEX_BI_FLOOR}, {"ceil", VEX_BI_CEIL},
        {"round", VEX_BI_ROUND}, {"pow", VEX_BI_POW}, {"gcd", VEX_BI_GCD},
        {"lcm", VEX_BI_LCM}, {"modpow", VEX_BI_MODPOW}, {"factorial", VEX_BI_FACTORIAL},
        {"comb", VEX_BI_COMB}, {"sin", VEX_BI_SIN}, {"cos", VEX_BI_COS},
        {"tan", VEX_BI_TAN}, {"log", VEX_BI_LOG}, {"exp", VEX_BI_EXP},
        {"len", VEX_BI_LEN}, {"push", VEX_BI_PUSH}, {"append", VEX_BI_PUSH},
        {"pop", VEX_BI_POP}, {"sum", VEX_BI_SUM}, {"int", VEX_BI_INT},
        {"float", VEX_BI_FLOAT}, {"str", VEX_BI_STR}, {"bool", VEX_BI_BOOL},
        {"range", VEX_BI_RANGE}, {"ord", VEX_BI_ORD}, {"chr", VEX_BI_CHR},
        {"sort", VEX_BI_SORT}, {"reverse", VEX_BI_REVERSE}, {"printf", VEX_BI_PRINTF},
        {"is_prime", VEX_BI_IS_PRIME},
        {"split", VEX_BI_SPLIT}, {"join", VEX_BI_JOIN}, {"strip", VEX_BI_STRIP}, {"trim", VEX_BI_STRIP},
        {"upper", VEX_BI_UPPER}, {"toUpperCase", VEX_BI_UPPER}, {"lower", VEX_BI_LOWER}, {"toLowerCase", VEX_BI_LOWER},
        {"find", VEX_BI_FIND}, {"indexOf", VEX_BI_FIND}, {"replace", VEX_BI_REPLACE},
        {"startswith", VEX_BI_STARTSWITH}, {"startsWith", VEX_BI_STARTSWITH},
        {"endswith", VEX_BI_ENDSWITH}, {"endsWith", VEX_BI_ENDSWITH},
        {"slice", VEX_BI_SLICE}, {"contains", VEX_BI_CONTAINS}, {"includes", VEX_BI_CONTAINS},
        {"sorted", VEX_BI_SORTED}, {"reversed", VEX_BI_REVERSED}, {"enumerate", VEX_BI_ENUMERATE},
        {"zip", VEX_BI_ZIP}, {"any", VEX_BI_ANY}, {"all", VEX_BI_ALL},
        {"keys", VEX_BI_KEYS}, {"values", VEX_BI_VALUES},
        {"map", VEX_BI_MAP}, {"filter", VEX_BI_FILTER}, {"reduce", VEX_BI_REDUCE},
        {"zeros", VEX_BI_NP_ZEROS}, {"ones", VEX_BI_NP_ONES}, {"arange", VEX_BI_NP_ARANGE},
        {"linspace", VEX_BI_NP_LINSPACE}, {"dot", VEX_BI_NP_DOT}, {"mean", VEX_BI_NP_MEAN},
        {"std", VEX_BI_NP_STD}, {"argmax", VEX_BI_NP_ARGMAX}, {"argmin", VEX_BI_NP_ARGMIN},
        {"matmul", VEX_BI_NP_MATMUL}
    };
    for (size_t i = 0; i < sizeof(tbl)/sizeof(tbl[0]); i++) {
        if (strlen(tbl[i].n) == len && memcmp(tbl[i].n, name, len) == 0) return (int32_t)tbl[i].id;
    }
    return -1;
}

static bool tok_eq(VexTok *t, const char *s) {
    return t->start && strlen(s) == t->len && memcmp(t->start, s, t->len) == 0;
}

/* Forward declarations */
static void compile_expr(Parser *p, uint8_t dst);
static void compile_stmt(Parser *p);
static void compile_block(Parser *p, bool py_inline_ok);

static void emit_fstring(Parser *p, uint8_t dst, const char *s, uint32_t len) {
    /* Parse interpolated {expr} or ${expr} inside f-strings / template literals */
    uint32_t i = 0;
    bool has_part = false;
    uint8_t acc = dst;
    bool is_js_tpl = (p->lang == VEX_LANG_JS);

    while (i < len) {
        uint32_t start = i;
        while (i < len) {
            if (is_js_tpl && s[i] == '$' && i + 1 < len && s[i + 1] == '{') break;
            if (!is_js_tpl && s[i] == '{') break;
            i++;
        }
        if (i > start) {
            uint32_t ki = add_str_const(p, s + start, i - start);
            uint8_t tmp = has_part ? alloc_reg(p) : acc;
            emit(p, OP_LOADK, tmp, 0, 0, (int32_t)ki);
            if (has_part) {
                emit(p, OP_CONCAT, acc, acc, tmp, 0);
                p->cur->reg_top--;
            }
            has_part = true;
        }
        if (i < len) {
            i += is_js_tpl ? 2 : 1;
            uint32_t es = i;
            int depth = 1;
            while (i < len && depth > 0) {
                if (s[i] == '{') depth++;
                else if (s[i] == '}') depth--;
                if (depth > 0) i++;
            }
            uint32_t elen = i - es;
            if (i < len && s[i] == '}') i++;

            /* Sub-lex and compile interpolated expression */
            VexTokList sub_tl;
            if (vex_lex(p->arena, s + es, elen, p->lang == VEX_LANG_PY ? VEX_LANG_JS : p->lang, &sub_tl, p->err_buf, p->err_cap)) {
                VexTok *saved_toks = p->toks;
                uint32_t saved_n = p->ntoks, saved_pos = p->pos;
                p->toks = sub_tl.tokens; p->ntoks = sub_tl.count; p->pos = 0;
                uint8_t tmp = has_part ? alloc_reg(p) : acc;
                compile_expr(p, tmp);
                p->toks = saved_toks; p->ntoks = saved_n; p->pos = saved_pos;
                if (has_part) {
                    emit(p, OP_CONCAT, acc, acc, tmp, 0);
                    p->cur->reg_top--;
                } else {
                    uint8_t empty = alloc_reg(p);
                    uint32_t ek = add_str_const(p, "", 0);
                    emit(p, OP_LOADK, empty, 0, 0, (int32_t)ek);
                    emit(p, OP_CONCAT, acc, empty, acc, 0);
                    p->cur->reg_top--;
                }
                has_part = true;
            }
        }
    }
    if (!has_part) {
        uint32_t ki = add_str_const(p, "", 0);
        emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
    }
}

/* Compile arrow/lambda expression: (a, b) => expr  OR  lambda a, b: expr */
static bool try_compile_arrow_or_lambda(Parser *p, uint8_t dst) {
    /* Python: lambda a, b: expr */
    if (check(p, TOK_IDENT) && tok_eq(cur_tok(p), "lambda")) {
        p->pos++;
        const char *params[16]; uint32_t plens[16]; uint32_t arity = 0;
        while (!check(p, TOK_COLON) && !check(p, TOK_EOF) && arity < 16) {
            VexTok *pt = advance_tok(p);
            params[arity] = pt->start; plens[arity] = pt->len; arity++;
            if (!match(p, TOK_COMMA)) break;
        }
        match(p, TOK_COLON);
        uint32_t fi = new_func(p, NULL, 0, arity);
        FuncCtx *saved = p->cur;
        p->cur = p->fctx[fi];
        for (uint32_t i = 0; i < arity; i++) add_local(p, params[i], plens[i]);
        uint8_t r = alloc_reg(p);
        compile_expr(p, r);
        emit(p, OP_RET, r, 0, 0, 0);
        p->prog->funcs[fi].num_regs = p->cur->max_regs ? p->cur->max_regs : 4;
        p->cur = saved;
        uint32_t ki = add_const(p, fi, VEX_TAG_FUNC);
        emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
        return true;
    }
    /* JS arrow: x => ... or (a, b) => ... */
    if (p->lang == VEX_LANG_JS) {
        if (check(p, TOK_IDENT) && peek(p, 1)->kind == TOK_FATARROW) {
            VexTok *pt = advance_tok(p);
            p->pos++; /* => */
            uint32_t fi = new_func(p, NULL, 0, 1);
            FuncCtx *saved = p->cur;
            p->cur = p->fctx[fi];
            add_local(p, pt->start, pt->len);
            if (match(p, TOK_LBRACE)) {
                compile_block(p, false);
                emit(p, OP_RET_NONE, 0, 0, 0, 0);
            } else {
                uint8_t r = alloc_reg(p);
                compile_expr(p, r);
                emit(p, OP_RET, r, 0, 0, 0);
            }
            p->prog->funcs[fi].num_regs = p->cur->max_regs ? p->cur->max_regs : 4;
            p->cur = saved;
            uint32_t ki = add_const(p, fi, VEX_TAG_FUNC);
            emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
            return true;
        }
        if (check(p, TOK_LPAREN)) {
            /* Lookahead for (...) => */
            uint32_t scan = p->pos + 1;
            int depth = 1;
            while (scan < p->ntoks && depth > 0) {
                if (p->toks[scan].kind == TOK_LPAREN) depth++;
                else if (p->toks[scan].kind == TOK_RPAREN) depth--;
                scan++;
            }
            if (scan < p->ntoks && p->toks[scan].kind == TOK_COLON) {
                scan++;
                while (scan < p->ntoks && p->toks[scan].kind != TOK_FATARROW &&
                       p->toks[scan].kind != TOK_SEMI && p->toks[scan].kind != TOK_LBRACE &&
                       p->toks[scan].kind != TOK_EOF) scan++;
            }
            if (scan < p->ntoks && p->toks[scan].kind == TOK_FATARROW) {
                p->pos++; /* ( */
                const char *params[16]; uint32_t plens[16]; uint32_t arity = 0;
                while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && arity < 16) {
                    VexTok *pt = advance_tok(p);
                    params[arity] = pt->start; plens[arity] = pt->len; arity++;
                    if (match(p, TOK_COLON)) {
                        /* skip TS type */
                        while (!check(p, TOK_COMMA) && !check(p, TOK_RPAREN) && !check(p, TOK_EOF)) p->pos++;
                    }
                    if (!match(p, TOK_COMMA)) break;
                }
                match(p, TOK_RPAREN);
                if (match(p, TOK_COLON)) {
                    while (!check(p, TOK_FATARROW) && !check(p, TOK_EOF)) p->pos++;
                }
                match(p, TOK_FATARROW);
                uint32_t fi = new_func(p, NULL, 0, arity);
                FuncCtx *saved = p->cur;
                p->cur = p->fctx[fi];
                for (uint32_t i = 0; i < arity; i++) add_local(p, params[i], plens[i]);
                if (match(p, TOK_LBRACE)) {
                    compile_block(p, false);
                    emit(p, OP_RET_NONE, 0, 0, 0, 0);
                } else {
                    uint8_t r = alloc_reg(p);
                    compile_expr(p, r);
                    emit(p, OP_RET, r, 0, 0, 0);
                }
                p->prog->funcs[fi].num_regs = p->cur->max_regs ? p->cur->max_regs : 4;
                p->cur = saved;
                uint32_t ki = add_const(p, fi, VEX_TAG_FUNC);
                emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
                return true;
            }
        }
    }
    return false;
}

static void compile_primary(Parser *p, uint8_t dst) {
    if (p->had_error) return;
    if (try_compile_arrow_or_lambda(p, dst)) return;

    VexTok *t = cur_tok(p);
    if (t->kind == TOK_INT) {
        p->pos++;
        emit_load_int(p, dst, t->ival);
        return;
    }
    if (t->kind == TOK_FLOAT) {
        p->pos++;
        uint32_t ki = add_const(p, vex_f64_to_u64(t->fval), VEX_TAG_FLOAT);
        emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
        return;
    }
    if (t->kind == TOK_STR) {
        p->pos++;
        if (t->is_fstring) emit_fstring(p, dst, t->start, t->len);
        else {
            uint32_t ki = add_str_const(p, t->start, t->len);
            emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
        }
        return;
    }
    if (t->kind == TOK_KW_TRUE) { p->pos++; emit(p, OP_LOAD_BOOL, dst, 1, 0, 0); return; }
    if (t->kind == TOK_KW_FALSE) { p->pos++; emit(p, OP_LOAD_BOOL, dst, 0, 0, 0); return; }
    if (t->kind == TOK_KW_NONE) { p->pos++; emit(p, OP_LOAD_NONE, dst, 0, 0, 0); return; }

    /* Rust if-expression: let x = if cond { a } else { b }; */
    if (p->lang == VEX_LANG_RUST && t->kind == TOK_KW_IF) {
        p->pos++;
        uint8_t cond = alloc_reg(p);
        compile_expr(p, cond);
        uint32_t j_else = emit(p, OP_JMP_IF_FALSE, cond, 0, 0, 0);
        p->cur->reg_top--;
        match(p, TOK_LBRACE);
        enter_scope(p->cur);
        while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
            /* If last item without semicolon, evaluate into dst */
            uint32_t saved_pos = p->pos;
            (void)saved_pos;
            if (check(p, TOK_KW_RETURN) || check(p, TOK_KW_LET) || check(p, TOK_KW_IF) || check(p, TOK_KW_WHILE) || check(p, TOK_KW_FOR)) {
                compile_stmt(p);
            } else {
                compile_expr(p, dst);
                if (!match(p, TOK_SEMI)) break;
            }
        }
        match(p, TOK_RBRACE);
        leave_scope(p->cur);
        uint32_t j_end = emit(p, OP_JMP, 0, 0, 0, 0);
        patch_jmp(p, j_else, p->cur->code_len);
        if (match(p, TOK_KW_ELSE)) {
            match(p, TOK_LBRACE);
            enter_scope(p->cur);
            while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
                if (check(p, TOK_KW_RETURN) || check(p, TOK_KW_LET) || check(p, TOK_KW_IF) || check(p, TOK_KW_WHILE) || check(p, TOK_KW_FOR)) {
                    compile_stmt(p);
                } else {
                    compile_expr(p, dst);
                    if (!match(p, TOK_SEMI)) break;
                }
            }
            match(p, TOK_RBRACE);
            leave_scope(p->cur);
        } else {
            emit(p, OP_LOAD_NONE, dst, 0, 0, 0);
        }
        patch_jmp(p, j_end, p->cur->code_len);
        return;
    }

    /* Parenthesized expression or C-style cast (type)expr */
    if (match(p, TOK_LPAREN)) {
        if (p->lang == VEX_LANG_C && (check(p, TOK_KW_TYPE) || check(p, TOK_KW_VOID))) {
            bool to_float = tok_eq(cur_tok(p), "double") || tok_eq(cur_tok(p), "float");
            while (check(p, TOK_KW_TYPE) || check(p, TOK_KW_VOID) || check(p, TOK_STAR) || check(p, TOK_KW_CONST)) p->pos++;
            match(p, TOK_RPAREN);
            uint8_t base = p->cur->reg_top;
            uint8_t arg = alloc_reg(p);
            compile_primary(p, arg);
            emit(p, OP_CALL_BUILTIN, dst, arg, 1, to_float ? VEX_BI_FLOAT : VEX_BI_INT);
            p->cur->reg_top = base;
            return;
        }
        compile_expr(p, dst);
        match(p, TOK_RPAREN);
        return;
    }

    /* Array literal [ ... ] or Go slice []T{...} or Python list comprehension [ expr for x in ... ] */
    if (match(p, TOK_LBRACK)) {
        if (p->lang == VEX_LANG_GO && match(p, TOK_RBRACK)) {
            /* Go []int{1, 2, 3} */
            while (!check(p, TOK_LBRACE) && !check(p, TOK_EOF)) p->pos++;
            match(p, TOK_LBRACE);
            emit(p, OP_NEW_ARR, dst, 0, 0, 8);
            while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
                uint8_t elem = alloc_reg(p);
                compile_expr(p, elem);
                emit(p, OP_ARR_PUSH, dst, elem, 0, 0);
                p->cur->reg_top--;
                if (!match(p, TOK_COMMA)) break;
            }
            match(p, TOK_RBRACE);
            return;
        }
        if (p->lang == VEX_LANG_PY && !check(p, TOK_RBRACK)) {
            /* Scan ahead for 'for' at bracket depth 0 before ']' */
            uint32_t scan = p->pos;
            int bd = 0;
            bool is_comp = false;
            while (scan < p->ntoks) {
                VexTokKind k = p->toks[scan].kind;
                if (k == TOK_LPAREN || k == TOK_LBRACK || k == TOK_LBRACE) bd++;
                else if (k == TOK_RPAREN || k == TOK_RBRACE) { if (bd > 0) bd--; }
                else if (k == TOK_RBRACK) { if (bd == 0) break; bd--; }
                else if (k == TOK_KW_FOR && bd == 0) { is_comp = true; break; }
                scan++;
            }
            if (is_comp) {
                emit(p, OP_NEW_ARR, dst, 0, 0, 8);
                uint32_t expr_pos = p->pos;
                p->pos = scan + 1; /* skip 'for' */
                VexTok *var_t = advance_tok(p);
                match(p, TOK_KW_IN);
                enter_scope(p->cur);
                uint8_t vreg = add_local(p, var_t->start, var_t->len);
                if (check(p, TOK_IDENT) && tok_eq(cur_tok(p), "range") && peek(p, 1)->kind == TOK_LPAREN) {
                    p->pos += 2;
                    uint8_t r_start = alloc_reg(p), r_stop = alloc_reg(p), r_step = alloc_reg(p);
                    emit_load_int(p, r_start, 0);
                    emit_load_int(p, r_step, 1);
                    compile_expr(p, r_stop);
                    if (match(p, TOK_COMMA)) {
                        emit(p, OP_MOV, r_start, r_stop, 0, 0);
                        compile_expr(p, r_stop);
                        if (match(p, TOK_COMMA)) compile_expr(p, r_step);
                    }
                    match(p, TOK_RPAREN);
                    uint32_t cond_pos = 0;
                    if (check(p, TOK_KW_IF)) { p->pos++; cond_pos = p->pos; while (!check(p, TOK_RBRACK) && !check(p, TOK_EOF)) p->pos++; }
                    uint32_t end_pos = p->pos;
                    match(p, TOK_RBRACK);

                    emit(p, OP_MOV, vreg, r_start, 0, 0);
                    uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
                    uint32_t loop_top = p->cur->code_len;
                    uint32_t j_skip = 0; bool has_if = (cond_pos != 0);
                    if (has_if) {
                        p->pos = cond_pos;
                        uint8_t cr = alloc_reg(p);
                        compile_expr(p, cr);
                        j_skip = emit(p, OP_JMP_IF_FALSE, cr, 0, 0, 0);
                        p->cur->reg_top--;
                    }
                    p->pos = expr_pos;
                    uint8_t ev = alloc_reg(p);
                    compile_expr(p, ev);
                    emit(p, OP_ARR_PUSH, dst, ev, 0, 0);
                    p->cur->reg_top--;
                    if (has_if) patch_jmp(p, j_skip, p->cur->code_len);
                    emit(p, OP_ADD, vreg, vreg, r_step, 0);
                    patch_jmp(p, j_chk, p->cur->code_len);
                    uint32_t j_back = emit(p, OP_JMP_LT, vreg, r_stop, 0, 0);
                    patch_jmp(p, j_back, loop_top);
                    p->pos = end_pos;
                    match(p, TOK_RBRACK);
                    leave_scope(p->cur);
                    return;
                } else {
                    uint8_t arr_r = alloc_reg(p);
                    compile_expr(p, arr_r);
                    uint32_t cond_pos = 0;
                    if (check(p, TOK_KW_IF)) { p->pos++; cond_pos = p->pos; while (!check(p, TOK_RBRACK) && !check(p, TOK_EOF)) p->pos++; }
                    uint32_t end_pos = p->pos;
                    uint8_t idx_r = alloc_reg(p), len_r = alloc_reg(p);
                    emit_load_int(p, idx_r, 0);
                    emit(p, OP_LEN, len_r, arr_r, 0, 0);
                    uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
                    uint32_t loop_top = p->cur->code_len;
                    emit(p, OP_GET_IDX, vreg, arr_r, idx_r, 0);
                    uint32_t j_skip = 0; bool has_if = (cond_pos != 0);
                    if (has_if) {
                        p->pos = cond_pos;
                        uint8_t cr = alloc_reg(p);
                        compile_expr(p, cr);
                        j_skip = emit(p, OP_JMP_IF_FALSE, cr, 0, 0, 0);
                        p->cur->reg_top--;
                    }
                    p->pos = expr_pos;
                    uint8_t ev = alloc_reg(p);
                    compile_expr(p, ev);
                    emit(p, OP_ARR_PUSH, dst, ev, 0, 0);
                    p->cur->reg_top--;
                    if (has_if) patch_jmp(p, j_skip, p->cur->code_len);
                    emit(p, OP_ADDI, idx_r, idx_r, 0, 1);
                    patch_jmp(p, j_chk, p->cur->code_len);
                    uint32_t j_back = emit(p, OP_JMP_LT, idx_r, len_r, 0, 0);
                    patch_jmp(p, j_back, loop_top);
                    p->pos = end_pos;
                    match(p, TOK_RBRACK);
                    leave_scope(p->cur);
                    return;
                }
            }
        }
        emit(p, OP_NEW_ARR, dst, 0, 0, 8);
        while (!check(p, TOK_RBRACK) && !check(p, TOK_EOF) && !p->had_error) {
            uint8_t elem = alloc_reg(p);
            compile_expr(p, elem);
            emit(p, OP_ARR_PUSH, dst, elem, 0, 0);
            p->cur->reg_top--;
            if (!match(p, TOK_COMMA)) break;
        }
        match(p, TOK_RBRACK);
        return;
    }

    /* Brace literal: Lua table {1,2,3} or {k=v}, C array init {1,2,3}, Python/JS dict {k: v} */
    if (match(p, TOK_LBRACE)) {
        if (p->lang == VEX_LANG_C) {
            emit(p, OP_NEW_ARR, dst, 0, 0, 8);
            while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
                uint8_t elem = alloc_reg(p);
                compile_expr(p, elem);
                emit(p, OP_ARR_PUSH, dst, elem, 0, 0);
                p->cur->reg_top--;
                if (!match(p, TOK_COMMA)) break;
            }
            match(p, TOK_RBRACE);
            return;
        }
        if (p->lang == VEX_LANG_LUA && !check(p, TOK_RBRACE) && peek(p, 1)->kind != TOK_ASSIGN) {
            emit(p, OP_NEW_ARR, dst, 0, 0, 8);
            while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
                uint8_t elem = alloc_reg(p);
                compile_expr(p, elem);
                emit(p, OP_ARR_PUSH, dst, elem, 0, 0);
                p->cur->reg_top--;
                if (!match(p, TOK_COMMA) && !match(p, TOK_SEMI)) break;
            }
            match(p, TOK_RBRACE);
            return;
        }
        emit(p, OP_NEW_MAP, dst, 0, 0, 0);
        while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
            uint8_t kr = alloc_reg(p);
            if (check(p, TOK_IDENT) && (peek(p, 1)->kind == TOK_COLON || peek(p, 1)->kind == TOK_ASSIGN)) {
                VexTok *kt = advance_tok(p);
                uint32_t ki = add_str_const(p, kt->start, kt->len);
                emit(p, OP_LOADK, kr, 0, 0, (int32_t)ki);
            } else {
                compile_expr(p, kr);
            }
            if (!match(p, TOK_COLON)) match(p, TOK_ASSIGN);
            uint8_t vr = alloc_reg(p);
            compile_expr(p, vr);
            emit(p, OP_SET_IDX, dst, kr, vr, 0);
            p->cur->reg_top -= 2;
            if (!match(p, TOK_COMMA) && !match(p, TOK_SEMI)) break;
        }
        match(p, TOK_RBRACE);
        return;
    }

    /* Rust vec![...] and vec![val; count] */
    if (t->kind == TOK_IDENT && t->is_macro && tok_eq(t, "vec")) {
        p->pos++;
        match(p, TOK_LBRACK);
        emit(p, OP_NEW_ARR, dst, 0, 0, 8);
        if (!check(p, TOK_RBRACK)) {
            uint8_t elem = alloc_reg(p);
            compile_expr(p, elem);
            if (match(p, TOK_SEMI)) {
                uint8_t cnt = alloc_reg(p), idx = alloc_reg(p);
                compile_expr(p, cnt);
                emit_load_int(p, idx, 0);
                uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
                uint32_t ltop = p->cur->code_len;
                emit(p, OP_ARR_PUSH, dst, elem, 0, 0);
                emit(p, OP_ADDI, idx, idx, 0, 1);
                patch_jmp(p, j_chk, p->cur->code_len);
                uint32_t j_back = emit(p, OP_JMP_LT, idx, cnt, 0, 0);
                patch_jmp(p, j_back, ltop);
                p->cur->reg_top -= 3;
            } else {
                emit(p, OP_ARR_PUSH, dst, elem, 0, 0);
                p->cur->reg_top--;
                while (match(p, TOK_COMMA)) {
                    uint8_t el2 = alloc_reg(p);
                    compile_expr(p, el2);
                    emit(p, OP_ARR_PUSH, dst, el2, 0, 0);
                    p->cur->reg_top--;
                }
            }
        }
        match(p, TOK_RBRACK);
        return;
    }

    /* Math.pi / Math.e / Math.fn / console.log / table.insert */
    if (t->kind == TOK_IDENT || t->kind == TOK_KW_PRINT || t->kind == TOK_KW_PRINTLN) {
        VexTok *id = advance_tok(p);
        /* C++ std::min / std::max / std::abs / std::sort(v.begin(), v.end()) */
        if (p->lang == VEX_LANG_CPP && tok_eq(id, "std") && match(p, TOK_COLONCOLON)) {
            VexTok *mem = advance_tok(p);
            if (tok_eq(mem, "sort") && match(p, TOK_LPAREN)) {
                uint8_t base = p->cur->reg_top;
                uint8_t ar0 = alloc_reg(p);
                compile_primary(p, ar0);
                int d = 0;
                while (!check(p, TOK_EOF)) {
                    if (check(p, TOK_LPAREN)) d++;
                    else if (check(p, TOK_RPAREN)) { if (d == 0) break; d--; }
                    p->pos++;
                }
                match(p, TOK_RPAREN);
                emit(p, OP_CALL_BUILTIN, dst, base, 1, VEX_BI_SORT);
                p->cur->reg_top = base;
                return;
            }
            int32_t bid = lookup_builtin(mem->start, mem->len);
            if (bid >= 0 && match(p, TOK_LPAREN)) {
                uint8_t base = p->cur->reg_top;
                uint8_t argc = 0;
                while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF)) {
                    uint8_t ar = alloc_reg(p);
                    compile_expr(p, ar);
                    argc++;
                    if (!match(p, TOK_COMMA)) break;
                }
                match(p, TOK_RPAREN);
                emit(p, OP_CALL_BUILTIN, dst, base, argc, bid);
                p->cur->reg_top = base;
                return;
            }
        }
        /* Math.xxx, math.xxx, or np.xxx (numpy-lite) */
        if ((tok_eq(id, "Math") || tok_eq(id, "math") || tok_eq(id, "np") || tok_eq(id, "numpy")) && check(p, TOK_DOT)) {
            p->pos++;
            VexTok *mem = advance_tok(p);
            if (tok_eq(mem, "PI") || tok_eq(mem, "pi")) {
                uint32_t ki = add_const(p, vex_f64_to_u64(3.14159265358979323846), VEX_TAG_FLOAT);
                emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
                return;
            }
            if (tok_eq(mem, "E") || tok_eq(mem, "e")) {
                uint32_t ki = add_const(p, vex_f64_to_u64(2.71828182845904523536), VEX_TAG_FLOAT);
                emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
                return;
            }
            if (tok_eq(mem, "array") && match(p, TOK_LPAREN)) {
                compile_expr(p, dst);
                match(p, TOK_RPAREN);
                return;
            }
            int32_t bid = lookup_builtin(mem->start, mem->len);
            if (bid >= 0 && match(p, TOK_LPAREN)) {
                uint8_t base = p->cur->reg_top;
                uint8_t argc = 0;
                while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF)) {
                    uint8_t ar = alloc_reg(p);
                    compile_expr(p, ar);
                    argc++;
                    if (!match(p, TOK_COMMA)) break;
                }
                match(p, TOK_RPAREN);
                emit(p, OP_CALL_BUILTIN, dst, base, argc, bid);
                p->cur->reg_top = base;
                return;
            }
        }
        /* Lua table.insert(t, v) */
        if (tok_eq(id, "table") && check(p, TOK_DOT) && tok_eq(peek(p, 1), "insert")) {
            p->pos += 2;
            match(p, TOK_LPAREN);
            uint8_t base = p->cur->reg_top;
            uint8_t argc = 0;
            while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF)) {
                uint8_t ar = alloc_reg(p);
                compile_expr(p, ar);
                argc++;
                if (!match(p, TOK_COMMA)) break;
            }
            match(p, TOK_RPAREN);
            emit(p, OP_CALL_BUILTIN, dst, base, argc, VEX_BI_PUSH);
            p->cur->reg_top = base;
            return;
        }
        /* Direct builtin call */
        int32_t bid = lookup_builtin(id->start, id->len);
        if (bid >= 0 && check(p, TOK_LPAREN)) {
            p->pos++;
            uint8_t base = p->cur->reg_top;
            uint8_t argc = 0;
            while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && !p->had_error) {
                uint8_t ar = alloc_reg(p);
                compile_expr(p, ar);
                argc++;
                if (!match(p, TOK_COMMA)) break;
            }
            match(p, TOK_RPAREN);
            emit(p, OP_CALL_BUILTIN, dst, base, argc, bid);
            p->cur->reg_top = base;
            return;
        }
        /* Function / variable lookup */
        int32_t lr = find_local(p->cur, id->start, id->len);
        if (lr >= 0) {
            if (dst != (uint8_t)lr) emit(p, OP_MOV, dst, (uint8_t)lr, 0, 0);
            return;
        }
        int32_t fi = find_func(p, id->start, id->len);
        if (fi >= 0) {
            uint32_t ki = add_const(p, (uint64_t)fi, VEX_TAG_FUNC);
            emit(p, OP_LOADK, dst, 0, 0, (int32_t)ki);
            return;
        }
        uint32_t gi = intern_global(p, id->start, id->len);
        emit(p, OP_GET_GLOBAL, dst, 0, 0, (int32_t)gi);
        return;
    }

    c_err(p, "unexpected token in expression");
}

static void compile_postfix(Parser *p, uint8_t dst) {
    compile_primary(p, dst);
    while (!p->had_error) {
        if (match(p, TOK_LPAREN)) {
            /* Call dst(args...) -> dst must remain result reg; args in dst+1..dst+argc */
            uint8_t fn_reg = alloc_reg(p);
            emit(p, OP_MOV, fn_reg, dst, 0, 0);
            /* Reserve contiguous arg regs starting at dst+1? Wait: dst might be below reg_top!
             * Cleanest: put fn in fn_reg, args in base..base+argc-1, copy or allocate call_base!
             * Actually in VM OP_CALL: dst=result, a=func, args=dst+1..dst+b!
             * So allocate call_res = alloc_reg(), args at call_res+1..call_res+argc, then MOV dst, call_res! */
            uint8_t call_res = alloc_reg(p);
            uint8_t argc = 0;
            while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && !p->had_error) {
                uint8_t ar = alloc_reg(p);
                compile_expr(p, ar);
                argc++;
                if (!match(p, TOK_COMMA)) break;
            }
            match(p, TOK_RPAREN);
            emit(p, OP_CALL, call_res, fn_reg, argc, 0);
            if (dst != call_res) emit(p, OP_MOV, dst, call_res, 0, 0);
            p->cur->reg_top = fn_reg; /* free fn_reg + call_res + arg regs */
        } else if (match(p, TOK_LBRACK)) {
            /* Indexing arr[i] or slicing arr[a:b] */
            uint8_t base = p->cur->reg_top;
            if (check(p, TOK_COLON)) {
                p->pos++;
                uint8_t ar0 = alloc_reg(p), ar1 = alloc_reg(p), ar2 = alloc_reg(p);
                emit(p, OP_MOV, ar0, dst, 0, 0);
                emit(p, OP_LOAD_NONE, ar1, 0, 0, 0);
                if (check(p, TOK_RBRACK)) emit(p, OP_LOAD_NONE, ar2, 0, 0, 0);
                else compile_expr(p, ar2);
                match(p, TOK_RBRACK);
                emit(p, OP_CALL_BUILTIN, dst, ar0, 3, VEX_BI_SLICE);
                p->cur->reg_top = base;
                continue;
            }
            uint8_t idx_r = alloc_reg(p);
            compile_expr(p, idx_r);
            if (match(p, TOK_COLON)) {
                uint8_t ar0 = alloc_reg(p), ar1 = alloc_reg(p), ar2 = alloc_reg(p);
                emit(p, OP_MOV, ar0, dst, 0, 0);
                emit(p, OP_MOV, ar1, idx_r, 0, 0);
                if (check(p, TOK_RBRACK)) emit(p, OP_LOAD_NONE, ar2, 0, 0, 0);
                else compile_expr(p, ar2);
                match(p, TOK_RBRACK);
                emit(p, OP_CALL_BUILTIN, dst, ar0, 3, VEX_BI_SLICE);
                p->cur->reg_top = base;
            } else {
                match(p, TOK_RBRACK);
                emit(p, OP_GET_IDX, dst, dst, idx_r, 0);
                p->cur->reg_top = base;
            }
        } else if (match(p, TOK_DOT)) {
            VexTok *mem = advance_tok(p);
            if (tok_eq(mem, "length") && !check(p, TOK_LPAREN)) {
                emit(p, OP_LEN, dst, dst, 0, 0);
            } else if ((tok_eq(mem, "len") || tok_eq(mem, "size") || tok_eq(mem, "length")) && check(p, TOK_LPAREN)) {
                p->pos += 2; /* () */
                emit(p, OP_LEN, dst, dst, 0, 0);
            } else if ((tok_eq(mem, "push") || tok_eq(mem, "append") || tok_eq(mem, "push_back")) && match(p, TOK_LPAREN)) {
                uint8_t base = p->cur->reg_top;
                uint8_t ar0 = alloc_reg(p);
                emit(p, OP_MOV, ar0, dst, 0, 0);
                uint8_t ar1 = alloc_reg(p);
                compile_expr(p, ar1);
                match(p, TOK_RPAREN);
                emit(p, OP_CALL_BUILTIN, dst, base, 2, VEX_BI_PUSH);
                p->cur->reg_top = base;
            } else if (tok_eq(mem, "pop") && match(p, TOK_LPAREN)) {
                match(p, TOK_RPAREN);
                uint8_t base = p->cur->reg_top;
                uint8_t ar0 = alloc_reg(p);
                emit(p, OP_MOV, ar0, dst, 0, 0);
                emit(p, OP_CALL_BUILTIN, dst, base, 1, VEX_BI_POP);
                p->cur->reg_top = base;
            } else {
                int32_t mbid = lookup_builtin(mem->start, mem->len);
                if (mbid >= 0 && match(p, TOK_LPAREN)) {
                    uint8_t base = p->cur->reg_top;
                    uint8_t ar0 = alloc_reg(p);
                    emit(p, OP_MOV, ar0, dst, 0, 0);
                    uint8_t argc = 1;
                    while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && !p->had_error) {
                        uint8_t ar = alloc_reg(p);
                        compile_expr(p, ar);
                        argc++;
                        if (!match(p, TOK_COMMA)) break;
                    }
                    match(p, TOK_RPAREN);
                    emit(p, OP_CALL_BUILTIN, dst, base, argc, mbid);
                    p->cur->reg_top = base;
                } else {
                    uint8_t kr = alloc_reg(p);
                    uint32_t ki = add_str_const(p, mem->start, mem->len);
                    emit(p, OP_LOADK, kr, 0, 0, (int32_t)ki);
                    emit(p, OP_GET_IDX, dst, dst, kr, 0);
                    p->cur->reg_top--;
                }
            }
        } else {
            break;
        }
    }
}

static void compile_unary(Parser *p, uint8_t dst) {
    if (match(p, TOK_MINUS)) {
        compile_unary(p, dst);
        emit(p, OP_NEG, dst, dst, 0, 0);
        return;
    }
    if (match(p, TOK_PLUS)) {
        compile_unary(p, dst);
        return;
    }
    if (match(p, TOK_BANG) || match(p, TOK_KW_NOT)) {
        compile_unary(p, dst);
        emit(p, OP_NOT, dst, dst, 0, 0);
        return;
    }
    if (match(p, TOK_TILDE)) {
        compile_unary(p, dst);
        emit(p, OP_BIT_NOT, dst, dst, 0, 0);
        return;
    }
    if (p->lang == VEX_LANG_LUA && match(p, TOK_HASH)) {
        compile_unary(p, dst);
        emit(p, OP_LEN, dst, dst, 0, 0);
        return;
    }
    /* Prefix ++i / --i */
    if (check(p, TOK_PLUSPLUS) || check(p, TOK_MINUSMINUS)) {
        bool inc = (advance_tok(p)->kind == TOK_PLUSPLUS);
        VexTok *id = advance_tok(p);
        int32_t lr = find_local(p->cur, id->start, id->len);
        if (lr >= 0) {
            emit(p, inc ? OP_ADDI : OP_SUBI, (uint8_t)lr, (uint8_t)lr, 0, 1);
            if (dst != (uint8_t)lr) emit(p, OP_MOV, dst, (uint8_t)lr, 0, 0);
        } else {
            uint32_t gi = intern_global(p, id->start, id->len);
            emit(p, OP_GET_GLOBAL, dst, 0, 0, (int32_t)gi);
            emit(p, inc ? OP_ADDI : OP_SUBI, dst, dst, 0, 1);
            emit(p, OP_SET_GLOBAL, 0, dst, 0, (int32_t)gi);
        }
        return;
    }
    /* Postfix i++ / i-- when followed by ++ or -- */
    if (check(p, TOK_IDENT) && (peek(p, 1)->kind == TOK_PLUSPLUS || peek(p, 1)->kind == TOK_MINUSMINUS)) {
        VexTok *id = advance_tok(p);
        bool inc = (advance_tok(p)->kind == TOK_PLUSPLUS);
        int32_t lr = find_local(p->cur, id->start, id->len);
        if (lr >= 0) {
            if (dst != (uint8_t)lr) emit(p, OP_MOV, dst, (uint8_t)lr, 0, 0);
            emit(p, inc ? OP_ADDI : OP_SUBI, (uint8_t)lr, (uint8_t)lr, 0, 1);
        } else {
            uint32_t gi = intern_global(p, id->start, id->len);
            emit(p, OP_GET_GLOBAL, dst, 0, 0, (int32_t)gi);
            uint8_t tmp = alloc_reg(p);
            emit(p, inc ? OP_ADDI : OP_SUBI, tmp, dst, 0, 1);
            emit(p, OP_SET_GLOBAL, 0, tmp, 0, (int32_t)gi);
            p->cur->reg_top--;
        }
        return;
    }
    compile_postfix(p, dst);
}

static void compile_power(Parser *p, uint8_t dst) {
    compile_unary(p, dst);
    if (match(p, TOK_DSTAR) || (p->lang == VEX_LANG_LUA && match(p, TOK_CARET))) {
        uint8_t rhs = alloc_reg(p);
        compile_power(p, rhs);
        emit(p, OP_POW, dst, dst, rhs, 0);
        p->cur->reg_top--;
    }
}

static void compile_mul(Parser *p, uint8_t dst) {
    compile_power(p, dst);
    while (check(p, TOK_STAR) || check(p, TOK_SLASH) || check(p, TOK_DSLASH) || check(p, TOK_PERCENT)) {
        VexTokKind opk = advance_tok(p)->kind;
        uint8_t rhs = alloc_reg(p);
        compile_power(p, rhs);
        uint8_t op = (opk == TOK_STAR) ? OP_MUL : (opk == TOK_SLASH) ? OP_DIV : (opk == TOK_DSLASH) ? OP_IDIV : OP_MOD;
        emit(p, op, dst, dst, rhs, 0);
        p->cur->reg_top--;
    }
}

static void compile_add(Parser *p, uint8_t dst) {
    compile_mul(p, dst);
    while (check(p, TOK_PLUS) || check(p, TOK_MINUS) || check(p, TOK_CONCAT)) {
        VexTokKind opk = advance_tok(p)->kind;
        /* Peephole: x + imm32 or x - imm32 */
        if ((opk == TOK_PLUS || opk == TOK_MINUS) && check(p, TOK_INT) &&
            cur_tok(p)->ival >= INT32_MIN && cur_tok(p)->ival <= INT32_MAX &&
            peek(p, 1)->kind != TOK_DSTAR && peek(p, 1)->kind != TOK_STAR &&
            peek(p, 1)->kind != TOK_SLASH && peek(p, 1)->kind != TOK_DSLASH && peek(p, 1)->kind != TOK_PERCENT) {
            int32_t iv = (int32_t)advance_tok(p)->ival;
            emit(p, (opk == TOK_PLUS) ? OP_ADDI : OP_SUBI, dst, dst, 0, iv);
            continue;
        }
        uint8_t rhs = alloc_reg(p);
        compile_mul(p, rhs);
        emit(p, (opk == TOK_PLUS) ? OP_ADD : (opk == TOK_MINUS) ? OP_SUB : OP_CONCAT, dst, dst, rhs, 0);
        p->cur->reg_top--;
    }
}

static void compile_shift(Parser *p, uint8_t dst) {
    compile_add(p, dst);
    while (check(p, TOK_SHL) || check(p, TOK_SHR)) {
        VexTokKind opk = advance_tok(p)->kind;
        uint8_t rhs = alloc_reg(p);
        compile_add(p, rhs);
        emit(p, (opk == TOK_SHL) ? OP_SHL : OP_SHR, dst, dst, rhs, 0);
        p->cur->reg_top--;
    }
}

static void compile_bit_and(Parser *p, uint8_t dst) {
    compile_shift(p, dst);
    while (match(p, TOK_AMP)) {
        uint8_t rhs = alloc_reg(p);
        compile_shift(p, rhs);
        emit(p, OP_BIT_AND, dst, dst, rhs, 0);
        p->cur->reg_top--;
    }
}

static void compile_bit_xor(Parser *p, uint8_t dst) {
    compile_bit_and(p, dst);
    while (p->lang != VEX_LANG_LUA && match(p, TOK_CARET)) {
        uint8_t rhs = alloc_reg(p);
        compile_bit_and(p, rhs);
        emit(p, OP_BIT_XOR, dst, dst, rhs, 0);
        p->cur->reg_top--;
    }
}

static void compile_bit_or(Parser *p, uint8_t dst) {
    compile_bit_xor(p, dst);
    while (match(p, TOK_PIPE)) {
        uint8_t rhs = alloc_reg(p);
        compile_bit_xor(p, rhs);
        emit(p, OP_BIT_OR, dst, dst, rhs, 0);
        p->cur->reg_top--;
    }
}

static void compile_cmp(Parser *p, uint8_t dst) {
    compile_bit_or(p, dst);
    /* Python/Ruby/etc: x in container / x not in container */
    if (check(p, TOK_KW_IN) || (check(p, TOK_KW_NOT) && peek(p, 1)->kind == TOK_KW_IN)) {
        bool negate = match(p, TOK_KW_NOT);
        match(p, TOK_KW_IN);
        uint8_t base = p->cur->reg_top;
        uint8_t item = alloc_reg(p), cont = alloc_reg(p);
        emit(p, OP_MOV, item, dst, 0, 0);
        compile_bit_or(p, cont);
        /* VEX_BI_CONTAINS(container, item) */
        uint8_t args = alloc_reg(p);
        uint8_t arg2 = alloc_reg(p);
        emit(p, OP_MOV, args, cont, 0, 0);
        emit(p, OP_MOV, arg2, item, 0, 0);
        emit(p, OP_CALL_BUILTIN, dst, args, 2, VEX_BI_CONTAINS);
        if (negate) emit(p, OP_NOT, dst, dst, 0, 0);
        p->cur->reg_top = base;
        return;
    }
    if (check(p, TOK_EQ) || check(p, TOK_NE) || check(p, TOK_LT) || check(p, TOK_LE) || check(p, TOK_GT) || check(p, TOK_GE)) {
        /* Support Python chained comparisons like 0 <= x < 10 */
        uint8_t acc = dst;
        uint8_t prev = alloc_reg(p);
        emit(p, OP_MOV, prev, dst, 0, 0);
        bool first = true;
        while (check(p, TOK_EQ) || check(p, TOK_NE) || check(p, TOK_LT) || check(p, TOK_LE) || check(p, TOK_GT) || check(p, TOK_GE)) {
            VexTokKind k = advance_tok(p)->kind;
            uint8_t rhs = alloc_reg(p);
            compile_bit_or(p, rhs);
            uint8_t op = (k == TOK_EQ) ? OP_EQ : (k == TOK_NE) ? OP_NE : (k == TOK_LT) ? OP_LT :
                         (k == TOK_LE) ? OP_LE : (k == TOK_GT) ? OP_GT : OP_GE;
            if (first) {
                emit(p, op, acc, prev, rhs, 0);
                first = false;
            } else {
                uint8_t cr = alloc_reg(p);
                emit(p, op, cr, prev, rhs, 0);
                emit(p, OP_BIT_AND, acc, acc, cr, 0);
                p->cur->reg_top--;
            }
            emit(p, OP_MOV, prev, rhs, 0, 0);
            p->cur->reg_top--;
            if (p->lang != VEX_LANG_PY) break;
        }
        p->cur->reg_top--;
    }
}

static void compile_and(Parser *p, uint8_t dst) {
    compile_cmp(p, dst);
    while (match(p, TOK_ANDAND) || match(p, TOK_KW_AND)) {
        uint32_t j_false = emit(p, OP_JMP_IF_FALSE, dst, 0, 0, 0);
        compile_cmp(p, dst);
        patch_jmp(p, j_false, p->cur->code_len);
    }
}

static void compile_or(Parser *p, uint8_t dst) {
    compile_and(p, dst);
    while (match(p, TOK_OROR) || match(p, TOK_KW_OR)) {
        uint32_t j_true = emit(p, OP_JMP_IF_TRUE, dst, 0, 0, 0);
        compile_and(p, dst);
        patch_jmp(p, j_true, p->cur->code_len);
    }
}

static void compile_expr(Parser *p, uint8_t dst) {
    compile_or(p, dst);
    /* C/JS ternary: cond ? a : b */
    if (match(p, TOK_QUESTION)) {
        uint32_t j_false = emit(p, OP_JMP_IF_FALSE, dst, 0, 0, 0);
        compile_expr(p, dst);
        uint32_t j_end = emit(p, OP_JMP, 0, 0, 0, 0);
        match(p, TOK_COLON);
        patch_jmp(p, j_false, p->cur->code_len);
        compile_expr(p, dst);
        patch_jmp(p, j_end, p->cur->code_len);
        return;
    }
    /* Python ternary: a if cond else b */
    if (p->lang == VEX_LANG_PY && match(p, TOK_KW_IF)) {
        uint8_t tval = alloc_reg(p);
        emit(p, OP_MOV, tval, dst, 0, 0);
        uint8_t cond = alloc_reg(p);
        compile_or(p, cond);
        uint32_t j_false = emit(p, OP_JMP_IF_FALSE, cond, 0, 0, 0);
        emit(p, OP_MOV, dst, tval, 0, 0);
        uint32_t j_end = emit(p, OP_JMP, 0, 0, 0, 0);
        match(p, TOK_KW_ELSE);
        patch_jmp(p, j_false, p->cur->code_len);
        compile_expr(p, dst);
        patch_jmp(p, j_end, p->cur->code_len);
        p->cur->reg_top -= 2;
    }
}

static void push_loop(Parser *p) {
    FuncCtx *f = p->cur;
    if (f->nloops >= 32) { c_err(p, "loop nesting too deep"); return; }
    memset(&f->loops[f->nloops], 0, sizeof(LoopCtx));
    f->loops[f->nloops].depth = f->depth;
    f->nloops++;
}

static void add_break_jmp(Parser *p, uint32_t idx) {
    LoopCtx *l = &p->cur->loops[p->cur->nloops - 1];
    if (l->nbreaks >= l->cap_breaks) {
        uint32_t nc = l->cap_breaks ? l->cap_breaks * 2 : 8;
        uint32_t *nb = (uint32_t *)vex_arena_alloc(p->arena, nc * sizeof(uint32_t), 4);
        if (l->nbreaks) memcpy(nb, l->breaks, l->nbreaks * sizeof(uint32_t));
        l->breaks = nb; l->cap_breaks = nc;
    }
    l->breaks[l->nbreaks++] = idx;
}

static void add_cont_jmp(Parser *p, uint32_t idx) {
    LoopCtx *l = &p->cur->loops[p->cur->nloops - 1];
    if (l->nconts >= l->cap_conts) {
        uint32_t nc = l->cap_conts ? l->cap_conts * 2 : 8;
        uint32_t *nb = (uint32_t *)vex_arena_alloc(p->arena, nc * sizeof(uint32_t), 4);
        if (l->nconts) memcpy(nb, l->continues, l->nconts * sizeof(uint32_t));
        l->continues = nb; l->cap_conts = nc;
    }
    l->continues[l->nconts++] = idx;
}

static void pop_loop(Parser *p, uint32_t cont_target, uint32_t break_target) {
    LoopCtx *l = &p->cur->loops[--p->cur->nloops];
    for (uint32_t i = 0; i < l->nbreaks; i++) patch_jmp(p, l->breaks[i], break_target);
    for (uint32_t i = 0; i < l->nconts; i++) patch_jmp(p, l->continues[i], cont_target);
}

static void compile_block(Parser *p, bool py_inline_ok) {
    enter_scope(p->cur);
    if (p->lang == VEX_LANG_PY) {
        if (check(p, TOK_NEWLINE)) {
            while (check(p, TOK_NEWLINE)) p->pos++;
            if (!match(p, TOK_INDENT)) {
                leave_scope(p->cur);
                return;
            }
            while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF) && !p->had_error) {
                skip_sep(p);
                if (check(p, TOK_DEDENT) || check(p, TOK_EOF)) break;
                compile_stmt(p);
            }
            match(p, TOK_DEDENT);
        } else if (py_inline_ok) {
            compile_stmt(p);
        }
    } else if (p->lang == VEX_LANG_LUA || p->lang == VEX_LANG_RUBY) {
        while (!check(p, TOK_KW_END) && !check(p, TOK_KW_ELSEIF) && !check(p, TOK_KW_ELSIF) &&
               !check(p, TOK_KW_ELIF) && !check(p, TOK_KW_ELSE) &&
               !check(p, TOK_KW_UNTIL) && !check(p, TOK_EOF) && !p->had_error) {
            skip_sep(p);
            if (check(p, TOK_KW_END) || check(p, TOK_KW_ELSEIF) || check(p, TOK_KW_ELSIF) ||
                check(p, TOK_KW_ELIF) || check(p, TOK_KW_ELSE) || check(p, TOK_KW_UNTIL)) break;
            compile_stmt(p);
        }
    } else if (p->lang == VEX_LANG_SH) {
        while (!check(p, TOK_EOF) && !p->had_error) {
            skip_sep(p);
            VexTok *ct = cur_tok(p);
            if (ct->kind == TOK_KW_ELIF || ct->kind == TOK_KW_ELSE ||
                (ct->kind == TOK_IDENT && (tok_eq(ct, "fi") || tok_eq(ct, "done"))) ||
                ct->kind == TOK_RBRACE || ct->kind == TOK_EOF) break;
            compile_stmt(p);
        }
    } else {
        /* Brace block or single stmt in C/JS */
        if (match(p, TOK_LBRACE)) {
            while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF) && !p->had_error) {
                skip_sep(p);
                if (check(p, TOK_RBRACE) || check(p, TOK_EOF)) break;
                compile_stmt(p);
            }
            match(p, TOK_RBRACE);
        } else {
            compile_stmt(p);
        }
    }
    leave_scope(p->cur);
}

static void compile_func_def(Parser *p, const char *name, uint32_t nlen) {
    const char *params[16]; uint32_t plens[16]; uint32_t arity = 0;
    bool has_paren = match(p, TOK_LPAREN);
    if (has_paren) {
        while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF) && arity < 16) {
            if (p->lang == VEX_LANG_C || p->lang == VEX_LANG_CPP || p->lang == VEX_LANG_JAVA || p->lang == VEX_LANG_CSHARP) {
                if (check(p, TOK_KW_VOID) && peek(p, 1)->kind == TOK_RPAREN) { p->pos++; break; }
                while (check(p, TOK_KW_TYPE) || check(p, TOK_KW_CONST) || check(p, TOK_STAR) || check(p, TOK_KW_STRUCT) || check(p, TOK_AMP)) p->pos++;
                /* Java String[] args or C++ vector<int> v */
                if (check(p, TOK_LBRACK) && peek(p, 1)->kind == TOK_RBRACK) p->pos += 2;
                if (check(p, TOK_LT)) { while (!check(p, TOK_GT) && !check(p, TOK_EOF)) p->pos++; match(p, TOK_GT); }
            }
            if (check(p, TOK_KW_MUT)) p->pos++;
            if (check(p, TOK_IDENT) && tok_eq(cur_tok(p), "self")) {
                /* Skip self in Python/Rust methods if needed, or bind */
            }
            VexTok *pt = advance_tok(p);
            params[arity] = pt->start; plens[arity] = pt->len; arity++;
            if (p->lang == VEX_LANG_C || p->lang == VEX_LANG_CPP) {
                if (match(p, TOK_LBRACK)) { while (!check(p, TOK_RBRACK) && !check(p, TOK_EOF)) p->pos++; match(p, TOK_RBRACK); }
            }
            if (match(p, TOK_COLON)) {
                while (!check(p, TOK_COMMA) && !check(p, TOK_RPAREN) && !check(p, TOK_ASSIGN) && !check(p, TOK_EOF)) p->pos++;
            }
            /* Go parameter type: (a int, b int) or (a, b int) */
            if (p->lang == VEX_LANG_GO && !check(p, TOK_COMMA) && !check(p, TOK_RPAREN)) {
                while (!check(p, TOK_COMMA) && !check(p, TOK_RPAREN) && !check(p, TOK_EOF)) p->pos++;
            }
            if (match(p, TOK_ASSIGN)) {
                while (!check(p, TOK_COMMA) && !check(p, TOK_RPAREN) && !check(p, TOK_EOF)) p->pos++;
            }
            if (!match(p, TOK_COMMA)) break;
        }
        match(p, TOK_RPAREN);
    }

    /* Rust/C++ -> RetType, Go/Zig/TS return type before '{' */
    if (match(p, TOK_ARROW) || ((p->lang == VEX_LANG_JS || p->lang == VEX_LANG_KOTLIN) && match(p, TOK_COLON))) {
        while (!check(p, TOK_LBRACE) && !check(p, TOK_EOF)) p->pos++;
    }
    if ((p->lang == VEX_LANG_GO || p->lang == VEX_LANG_ZIG) && !check(p, TOK_LBRACE)) {
        while (!check(p, TOK_LBRACE) && !check(p, TOK_EOF)) p->pos++;
    }
    if ((p->lang == VEX_LANG_C || p->lang == VEX_LANG_CPP) && match(p, TOK_SEMI)) {
        return;
    }

    uint32_t fi = new_func(p, name, nlen, arity);
    if ((nlen == 4 && memcmp(name, "main", 4) == 0) || (nlen == 4 && memcmp(name, "Main", 4) == 0)) {
        p->has_main_func = true;
        p->main_func_idx = fi;
    }

    FuncCtx *saved = p->cur;
    p->cur = p->fctx[fi];
    for (uint32_t i = 0; i < arity; i++) add_local(p, params[i], plens[i]);

    if (p->lang == VEX_LANG_PY) {
        match(p, TOK_COLON);
        compile_block(p, true);
    } else if (p->lang == VEX_LANG_LUA || p->lang == VEX_LANG_RUBY) {
        compile_block(p, false);
        match(p, TOK_KW_END);
    } else {
        compile_block(p, false);
    }

    emit(p, OP_RET_NONE, 0, 0, 0, 0);
    p->prog->funcs[fi].num_regs = p->cur->max_regs ? p->cur->max_regs : 4;
    p->cur = saved;
}

static void compile_assignment_or_expr_stmt(Parser *p) {
    /* Multi-target tuple swap/unpack in Python: a, b = b, a */
    if (p->lang == VEX_LANG_PY && check(p, TOK_IDENT) && peek(p, 1)->kind == TOK_COMMA) {
        uint32_t scan = p->pos;
        while (scan + 1 < p->ntoks && p->toks[scan].kind == TOK_IDENT && p->toks[scan + 1].kind == TOK_COMMA) scan += 2;
        if (scan < p->ntoks && p->toks[scan].kind == TOK_IDENT && peek(p, (int)(scan - p->pos + 1))->kind == TOK_ASSIGN) {
            VexTok *lhs[16]; uint32_t nl = 0;
            while (nl < 16) {
                lhs[nl++] = advance_tok(p);
                if (!match(p, TOK_COMMA)) break;
            }
            match(p, TOK_ASSIGN);
            uint8_t lregs[16];
            for (uint32_t i = 0; i < nl; i++) {
                int32_t lr = find_local(p->cur, lhs[i]->start, lhs[i]->len);
                if (lr < 0) lr = (int32_t)add_local(p, lhs[i]->start, lhs[i]->len);
                lregs[i] = (uint8_t)lr;
            }
            uint8_t base = p->cur->reg_top;
            uint8_t vals[16];
            for (uint32_t i = 0; i < nl; i++) {
                vals[i] = alloc_reg(p);
                compile_expr(p, vals[i]);
                if (i + 1 < nl) match(p, TOK_COMMA);
            }
            for (uint32_t i = 0; i < nl; i++) {
                emit(p, OP_MOV, lregs[i], vals[i], 0, 0);
            }
            p->cur->reg_top = base;
            expect_stmt_end(p);
            return;
        }
    }

    /* Simple assignment: ident = expr or ident += expr */
    if (check(p, TOK_IDENT)) {
        VexTokKind nk = peek(p, 1)->kind;
        if (nk == TOK_ASSIGN || nk == TOK_COLONEQ || nk == TOK_PLUSEQ || nk == TOK_MINUSEQ || nk == TOK_STAREQ ||
            nk == TOK_SLASHEQ || nk == TOK_DSLASHEQ || nk == TOK_PERCENTEQ ||
            nk == TOK_AMPEQ || nk == TOK_PIPEEQ || nk == TOK_CARETEQ || nk == TOK_SHLEQ || nk == TOK_SHREQ) {
            VexTok *id = advance_tok(p);
            VexTokKind opk = advance_tok(p)->kind;
            if (opk == TOK_COLONEQ) opk = TOK_ASSIGN;
            int32_t lr = find_local(p->cur, id->start, id->len);
            bool is_global = false;
            uint32_t gi = 0;
            if (lr < 0) {
                if (p->cur->func_idx == 0) {
                    lr = (int32_t)add_local(p, id->start, id->len);
                } else {
                    int32_t eg = find_global(p, id->start, id->len);
                    if (eg >= 0 && opk != TOK_ASSIGN) {
                        is_global = true; gi = (uint32_t)eg;
                    } else if (eg >= 0 && p->lang == VEX_LANG_PY) {
                        /* Python assigns to local unless declared global; JS/Lua/C write global if exists */
                        lr = (int32_t)add_local(p, id->start, id->len);
                    } else if (eg >= 0) {
                        is_global = true; gi = (uint32_t)eg;
                    } else {
                        lr = (int32_t)add_local(p, id->start, id->len);
                    }
                }
            }
            uint8_t base = p->cur->reg_top;
            if (opk == TOK_ASSIGN) {
                if (is_global) {
                    uint8_t tmp = alloc_reg(p);
                    compile_expr(p, tmp);
                    emit(p, OP_SET_GLOBAL, 0, tmp, 0, (int32_t)gi);
                } else {
                    compile_expr(p, (uint8_t)lr);
                }
            } else {
                uint8_t cur_v = is_global ? alloc_reg(p) : (uint8_t)lr;
                if (is_global) emit(p, OP_GET_GLOBAL, cur_v, 0, 0, (int32_t)gi);
                if ((opk == TOK_PLUSEQ || opk == TOK_MINUSEQ) && check(p, TOK_INT) &&
                    cur_tok(p)->ival >= INT32_MIN && cur_tok(p)->ival <= INT32_MAX &&
                    peek(p, 1)->kind != TOK_STAR && peek(p, 1)->kind != TOK_SLASH && peek(p, 1)->kind != TOK_DSTAR) {
                    int32_t iv = (int32_t)advance_tok(p)->ival;
                    emit(p, (opk == TOK_PLUSEQ) ? OP_ADDI : OP_SUBI, cur_v, cur_v, 0, iv);
                } else {
                    uint8_t rhs = alloc_reg(p);
                    compile_expr(p, rhs);
                    uint8_t op = (opk == TOK_PLUSEQ) ? OP_ADD : (opk == TOK_MINUSEQ) ? OP_SUB :
                                 (opk == TOK_STAREQ) ? OP_MUL : (opk == TOK_SLASHEQ) ? OP_DIV :
                                 (opk == TOK_DSLASHEQ) ? OP_IDIV : (opk == TOK_PERCENTEQ) ? OP_MOD :
                                 (opk == TOK_AMPEQ) ? OP_BIT_AND : (opk == TOK_PIPEEQ) ? OP_BIT_OR :
                                 (opk == TOK_CARETEQ) ? OP_BIT_XOR : (opk == TOK_SHLEQ) ? OP_SHL : OP_SHR;
                    emit(p, op, cur_v, cur_v, rhs, 0);
                }
                if (is_global) emit(p, OP_SET_GLOBAL, 0, cur_v, 0, (int32_t)gi);
            }
            p->cur->reg_top = base;
            expect_stmt_end(p);
            return;
        }
        /* Field assignment: obj.field = val */
        if (nk == TOK_DOT && peek(p, 2)->kind == TOK_IDENT && peek(p, 3)->kind == TOK_ASSIGN) {
            uint8_t base = p->cur->reg_top;
            uint8_t obj = alloc_reg(p);
            compile_primary(p, obj);
            match(p, TOK_DOT);
            VexTok *ft = advance_tok(p);
            match(p, TOK_ASSIGN);
            uint8_t kr = alloc_reg(p), vr = alloc_reg(p);
            uint32_t ki = add_str_const(p, ft->start, ft->len);
            emit(p, OP_LOADK, kr, 0, 0, (int32_t)ki);
            compile_expr(p, vr);
            emit(p, OP_SET_IDX, obj, kr, vr, 0);
            p->cur->reg_top = base;
            expect_stmt_end(p);
            return;
        }
        /* Indexed assignment: arr[i] = val or arr[i] += val */
        if (nk == TOK_LBRACK) {
            uint32_t scan = p->pos + 2;
            int bd = 1;
            while (scan < p->ntoks && bd > 0) {
                if (p->toks[scan].kind == TOK_LBRACK) bd++;
                else if (p->toks[scan].kind == TOK_RBRACK) bd--;
                scan++;
            }
            if (scan < p->ntoks && (p->toks[scan].kind == TOK_ASSIGN || p->toks[scan].kind == TOK_PLUSEQ || p->toks[scan].kind == TOK_MINUSEQ)) {
                uint8_t base = p->cur->reg_top;
                uint8_t obj = alloc_reg(p);
                compile_primary(p, obj);
                match(p, TOK_LBRACK);
                uint8_t idx = alloc_reg(p);
                compile_expr(p, idx);
                match(p, TOK_RBRACK);
                VexTokKind opk = advance_tok(p)->kind;
                uint8_t val = alloc_reg(p);
                if (opk == TOK_ASSIGN) {
                    compile_expr(p, val);
                } else {
                    emit(p, OP_GET_IDX, val, obj, idx, 0);
                    uint8_t rhs = alloc_reg(p);
                    compile_expr(p, rhs);
                    emit(p, (opk == TOK_PLUSEQ) ? OP_ADD : OP_SUB, val, val, rhs, 0);
                }
                emit(p, OP_SET_IDX, obj, idx, val, 0);
                p->cur->reg_top = base;
                expect_stmt_end(p);
                return;
            }
        }
    }

    uint8_t base = p->cur->reg_top;
    uint8_t tmp = alloc_reg(p);
    compile_expr(p, tmp);
    /* In Rust, a trailing expression without semicolon inside a function before '}' returns it! */
    if (p->lang == VEX_LANG_RUST && p->cur->func_idx > 0 && check(p, TOK_RBRACE)) {
        emit(p, OP_RET, tmp, 0, 0, 0);
        p->cur->reg_top = base;
        return;
    }
    /* In Math/single-expr mode, remember last expression value in r0 */
    if (p->cur->func_idx == 0 && (p->lang == VEX_LANG_MATH || p->lang == VEX_LANG_VEX)) {
        emit(p, OP_MOV, 0, tmp, 0, 0);
    }
    p->cur->reg_top = base;
    expect_stmt_end(p);
}

static void compile_var_decl(Parser *p) {
    /* let / const / var / local / C types */
    if (check(p, TOK_KW_LOCAL) && peek(p, 1)->kind == TOK_KW_FUNCTION) {
        p->pos += 2;
        VexTok *nt = advance_tok(p);
        compile_func_def(p, nt->start, nt->len);
        return;
    }
    while (check(p, TOK_KW_LOCAL) || check(p, TOK_KW_LET) || check(p, TOK_KW_CONST) ||
           check(p, TOK_KW_VAR) || check(p, TOK_KW_VAL) || check(p, TOK_KW_MUT) || check(p, TOK_KW_TYPE) ||
           check(p, TOK_STAR) || check(p, TOK_KW_VOID)) {
        p->pos++;
    }
    while (!check(p, TOK_EOF) && !p->had_error) {
        if (check(p, TOK_KW_MUT)) p->pos++;
        VexTok *id = advance_tok(p);
        /* C array declaration: int a[10]; or int a[] = {1,2,3}; */
        if (p->lang == VEX_LANG_C && match(p, TOK_LBRACK)) {
            uint8_t lr = add_local(p, id->start, id->len);
            int64_t sz = 0;
            if (check(p, TOK_INT)) sz = advance_tok(p)->ival;
            match(p, TOK_RBRACK);
            if (match(p, TOK_ASSIGN)) {
                compile_expr(p, lr);
            } else {
                emit(p, OP_NEW_ARR, lr, 0, 0, (int32_t)(sz > 0 ? sz : 8));
                if (sz > 0) {
                    uint8_t z = alloc_reg(p);
                    emit_load_int(p, z, 0);
                    for (int64_t k = 0; k < sz; k++) emit(p, OP_ARR_PUSH, lr, z, 0, 0);
                    p->cur->reg_top--;
                }
            }
            if (!match(p, TOK_COMMA)) break;
            continue;
        }
        /* Optional TS/Rust type annotation: : Type */
        if (match(p, TOK_COLON)) {
            while (!check(p, TOK_ASSIGN) && !check(p, TOK_SEMI) && !check(p, TOK_NEWLINE) && !check(p, TOK_EOF)) p->pos++;
        }
        uint8_t lr = add_local(p, id->start, id->len);
        if (match(p, TOK_ASSIGN)) {
            compile_expr(p, lr);
        } else {
            emit(p, OP_LOAD_NONE, lr, 0, 0, 0);
        }
        if (!match(p, TOK_COMMA)) break;
    }
    expect_stmt_end(p);
}

static void compile_print(Parser *p, bool newline) {
    p->pos++; /* print / println / console.log */
    bool paren = match(p, TOK_LPAREN);
    uint8_t base = p->cur->reg_top;
    uint8_t argc = 0;

    /* Rust println!("x = {}, y = {}", x, y) formatting */
    if (p->lang == VEX_LANG_RUST && check(p, TOK_STR) && (peek(p, 1)->kind == TOK_COMMA || peek(p, 1)->kind == TOK_RPAREN)) {
        VexTok *fmt = advance_tok(p);
        const char *s = fmt->start;
        uint32_t slen = fmt->len;
        if (!match(p, TOK_COMMA)) {
            uint8_t r = alloc_reg(p);
            uint32_t ki = add_str_const(p, s, slen);
            emit(p, OP_LOADK, r, 0, 0, (int32_t)ki);
            match(p, TOK_RPAREN);
            emit(p, OP_PRINT, r, 1, 1, 0);
            p->cur->reg_top = base;
            expect_stmt_end(p);
            return;
        }
        /* Split fmt on {} placeholders */
        uint32_t i = 0;
        uint8_t out_r = alloc_reg(p);
        uint32_t ek = add_str_const(p, "", 0);
        emit(p, OP_LOADK, out_r, 0, 0, (int32_t)ek);
        while (i < slen) {
            uint32_t st = i;
            while (i + 1 < slen && !(s[i] == '{' && s[i + 1] == '}')) i++;
            if (i + 1 >= slen) i = slen;
            if (i > st) {
                uint8_t tr = alloc_reg(p);
                uint32_t tk = add_str_const(p, s + st, i - st);
                emit(p, OP_LOADK, tr, 0, 0, (int32_t)tk);
                emit(p, OP_CONCAT, out_r, out_r, tr, 0);
                p->cur->reg_top--;
            }
            if (i + 1 < slen && s[i] == '{' && s[i + 1] == '}') {
                i += 2;
                if (!check(p, TOK_RPAREN)) {
                    uint8_t ar = alloc_reg(p);
                    compile_expr(p, ar);
                    emit(p, OP_CONCAT, out_r, out_r, ar, 0);
                    p->cur->reg_top--;
                    match(p, TOK_COMMA);
                }
            }
        }
        if (paren) match(p, TOK_RPAREN);
        emit(p, OP_PRINT, out_r, 1, 1, 0);
        p->cur->reg_top = base;
        expect_stmt_end(p);
        return;
    }

    while (!check(p, TOK_RPAREN) && !check(p, TOK_NEWLINE) && !check(p, TOK_SEMI) && !check(p, TOK_EOF) && !p->had_error) {
        if (p->lang == VEX_LANG_PY && check(p, TOK_IDENT) && peek(p, 1)->kind == TOK_ASSIGN &&
            (tok_eq(cur_tok(p), "end") || tok_eq(cur_tok(p), "sep"))) {
            p->pos += 2;
            uint8_t dummy = alloc_reg(p);
            compile_expr(p, dummy);
            p->cur->reg_top--;
            if (!match(p, TOK_COMMA)) break;
            continue;
        }
        uint8_t ar = alloc_reg(p);
        compile_expr(p, ar);
        argc++;
        if (!match(p, TOK_COMMA)) break;
    }
    if (paren) match(p, TOK_RPAREN);
    uint8_t flags = (newline ? 1 : 0) | (p->lang == VEX_LANG_LUA ? 2 : 0);
    if (argc == 0) {
        uint8_t er = alloc_reg(p);
        uint32_t ek = add_str_const(p, "", 0);
        emit(p, OP_LOADK, er, 0, 0, (int32_t)ek);
        emit(p, OP_PRINT, er, 1, flags, 0);
    } else {
        emit(p, OP_PRINT, base, argc, flags, 0);
    }
    p->cur->reg_top = base;
    expect_stmt_end(p);
}

static void compile_if(Parser *p) {
    p->pos++; /* if */
    uint32_t end_jmps[64];
    uint32_t nend = 0;

    uint8_t base = p->cur->reg_top;
    uint8_t cond = alloc_reg(p);
    compile_expr(p, cond);
    p->cur->reg_top = base;

    if (p->lang == VEX_LANG_PY) match(p, TOK_COLON);
    else if (p->lang == VEX_LANG_LUA || p->lang == VEX_LANG_SH) match(p, TOK_KW_THEN);

    uint32_t j_false = emit(p, OP_JMP_IF_FALSE, cond, 0, 0, 0);
    compile_block(p, true);

    while (1) {
        if (p->lang == VEX_LANG_PY || p->lang == VEX_LANG_RUBY || p->lang == VEX_LANG_SH) {
            while (check(p, TOK_NEWLINE)) p->pos++;
        }
        bool is_elif = check(p, TOK_KW_ELIF) || check(p, TOK_KW_ELSEIF) || check(p, TOK_KW_ELSIF) ||
                       (check(p, TOK_KW_ELSE) && peek(p, 1)->kind == TOK_KW_IF);
        if (is_elif) {
            if (nend < 64) end_jmps[nend++] = emit(p, OP_JMP, 0, 0, 0, 0);
            patch_jmp(p, j_false, p->cur->code_len);
            if (check(p, TOK_KW_ELSE)) p->pos += 2;
            else p->pos++;
            uint8_t c2 = alloc_reg(p);
            compile_expr(p, c2);
            p->cur->reg_top = base;
            if (p->lang == VEX_LANG_PY) match(p, TOK_COLON);
            else if (p->lang == VEX_LANG_LUA || p->lang == VEX_LANG_SH) match(p, TOK_KW_THEN);
            j_false = emit(p, OP_JMP_IF_FALSE, c2, 0, 0, 0);
            compile_block(p, true);
        } else if (match(p, TOK_KW_ELSE)) {
            if (nend < 64) end_jmps[nend++] = emit(p, OP_JMP, 0, 0, 0, 0);
            patch_jmp(p, j_false, p->cur->code_len);
            if (p->lang == VEX_LANG_PY) match(p, TOK_COLON);
            compile_block(p, true);
            j_false = UINT32_MAX;
            break;
        } else {
            break;
        }
    }
    if (p->lang == VEX_LANG_LUA || p->lang == VEX_LANG_RUBY) match(p, TOK_KW_END);
    if (p->lang == VEX_LANG_SH && check(p, TOK_IDENT) && tok_eq(cur_tok(p), "fi")) p->pos++;
    if (j_false != UINT32_MAX) patch_jmp(p, j_false, p->cur->code_len);
    for (uint32_t i = 0; i < nend; i++) patch_jmp(p, end_jmps[i], p->cur->code_len);
}

static void compile_while(Parser *p) {
    p->pos++; /* while */
    uint32_t loop_top = p->cur->code_len;
    push_loop(p);
    uint8_t base = p->cur->reg_top;
    uint8_t cond = alloc_reg(p);
    compile_expr(p, cond);
    p->cur->reg_top = base;
    if (p->lang == VEX_LANG_PY) match(p, TOK_COLON);
    else if (p->lang == VEX_LANG_LUA || p->lang == VEX_LANG_SH) match(p, TOK_KW_DO);
    else if (p->lang == VEX_LANG_RUBY) match(p, TOK_KW_DO);
    uint32_t j_exit = emit(p, OP_JMP_IF_FALSE, cond, 0, 0, 0);
    compile_block(p, true);
    if (p->lang == VEX_LANG_LUA || p->lang == VEX_LANG_RUBY) match(p, TOK_KW_END);
    if (p->lang == VEX_LANG_SH && check(p, TOK_IDENT) && tok_eq(cur_tok(p), "done")) p->pos++;
    uint32_t j_back = emit(p, OP_JMP, 0, 0, 0, 0);
    patch_jmp(p, j_back, loop_top);
    uint32_t end_ip = p->cur->code_len;
    patch_jmp(p, j_exit, end_ip);
    pop_loop(p, loop_top, end_ip);
}

static void compile_for(Parser *p) {
    p->pos++; /* for */
    enter_scope(p->cur);

    /* Go: for { ... }, for cond { ... }, for i := 0; i < n; i++ { ... } */
    if (p->lang == VEX_LANG_GO) {
        if (check(p, TOK_LBRACE)) {
            push_loop(p);
            uint32_t ltop = p->cur->code_len;
            compile_block(p, false);
            uint32_t j_back = emit(p, OP_JMP, 0, 0, 0, 0);
            patch_jmp(p, j_back, ltop);
            pop_loop(p, ltop, p->cur->code_len);
            leave_scope(p->cur);
            return;
        }
        /* Check if 3-clause Go for (contains ';' before '{') */
        uint32_t scan = p->pos;
        bool has_semi = false;
        while (scan < p->ntoks && p->toks[scan].kind != TOK_LBRACE && p->toks[scan].kind != TOK_EOF) {
            if (p->toks[scan].kind == TOK_SEMI) { has_semi = true; break; }
            scan++;
        }
        if (has_semi) {
            if (!match(p, TOK_SEMI)) compile_assignment_or_expr_stmt(p);
            uint32_t cond_ip = p->cur->code_len;
            uint32_t j_exit = UINT32_MAX;
            uint8_t base = p->cur->reg_top;
            if (!check(p, TOK_SEMI)) {
                uint8_t cr = alloc_reg(p);
                compile_expr(p, cr);
                j_exit = emit(p, OP_JMP_IF_FALSE, cr, 0, 0, 0);
                p->cur->reg_top = base;
            }
            match(p, TOK_SEMI);
            uint32_t step_pos = p->pos;
            while (p->pos < p->ntoks && !check(p, TOK_LBRACE) && !check(p, TOK_EOF)) p->pos++;
            uint32_t step_end = p->pos;
            push_loop(p);
            compile_block(p, false);
            uint32_t cont_ip = p->cur->code_len;
            if (step_pos < step_end) {
                uint32_t after_body = p->pos;
                p->pos = step_pos;
                while (p->pos < step_end && !p->had_error) {
                    if (check(p, TOK_IDENT) && (peek(p, 1)->kind == TOK_ASSIGN || peek(p, 1)->kind == TOK_PLUSEQ || peek(p, 1)->kind == TOK_MINUSEQ)) {
    compile_assignment_or_expr_stmt(p);
                    } else {
                        uint8_t tr = alloc_reg(p);
                        compile_expr(p, tr);
                        p->cur->reg_top = base;
                        match(p, TOK_COMMA);
                    }
                }
                p->pos = after_body;
            }
            uint32_t j_back = emit(p, OP_JMP, 0, 0, 0, 0);
            patch_jmp(p, j_back, cond_ip);
            uint32_t end_ip = p->cur->code_len;
            if (j_exit != UINT32_MAX) patch_jmp(p, j_exit, end_ip);
            pop_loop(p, cont_ip, end_ip);
            leave_scope(p->cur);
            return;
        }
        /* Go: for cond { ... } */
        uint32_t loop_top = p->cur->code_len;
        push_loop(p);
        uint8_t base = p->cur->reg_top;
        uint8_t cond = alloc_reg(p);
        compile_expr(p, cond);
        p->cur->reg_top = base;
        uint32_t j_exit = emit(p, OP_JMP_IF_FALSE, cond, 0, 0, 0);
        compile_block(p, false);
        uint32_t j_back = emit(p, OP_JMP, 0, 0, 0, 0);
        patch_jmp(p, j_back, loop_top);
        uint32_t end_ip = p->cur->code_len;
        patch_jmp(p, j_exit, end_ip);
        pop_loop(p, loop_top, end_ip);
        leave_scope(p->cur);
        return;
    }

    /* Kotlin: for (i in a..b) { ... } */
    if (p->lang == VEX_LANG_KOTLIN && match(p, TOK_LPAREN)) {
        VexTok *vt = advance_tok(p);
        match(p, TOK_KW_IN);
        uint8_t vreg = add_local(p, vt->start, vt->len);
        uint8_t first_r = alloc_reg(p);
        compile_expr(p, first_r);
        bool incl = true;
        if (match(p, TOK_DOTDOT)) incl = true;
        uint8_t stop_r = alloc_reg(p);
        compile_expr(p, stop_r);
        match(p, TOK_RPAREN);
        emit(p, OP_MOV, vreg, first_r, 0, 0);
        push_loop(p);
        uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
        uint32_t ltop = p->cur->code_len;
        compile_block(p, false);
        uint32_t cont_ip = p->cur->code_len;
        emit(p, OP_ADDI, vreg, vreg, 0, 1);
        patch_jmp(p, j_chk, p->cur->code_len);
        uint32_t j_back = emit(p, incl ? OP_JMP_LE : OP_JMP_LT, vreg, stop_r, 0, 0);
        patch_jmp(p, j_back, ltop);
        if (p->lang == VEX_LANG_RUBY) match(p, TOK_KW_END);
        pop_loop(p, cont_ip, p->cur->code_len);
        leave_scope(p->cur);
        return;
    }

    /* C/C++/JS/Java/C# 3-clause for (init; cond; step) */
    if ((p->lang == VEX_LANG_C || p->lang == VEX_LANG_CPP || p->lang == VEX_LANG_JS ||
         p->lang == VEX_LANG_JAVA || p->lang == VEX_LANG_CSHARP) && match(p, TOK_LPAREN)) {
        /* Check JS for (const x of arr) */
        if (p->lang == VEX_LANG_JS) {
            uint32_t scan = p->pos;
            if (p->toks[scan].kind == TOK_KW_LET || p->toks[scan].kind == TOK_KW_CONST || p->toks[scan].kind == TOK_KW_VAR) scan++;
            if (scan + 1 < p->ntoks && p->toks[scan].kind == TOK_IDENT && p->toks[scan + 1].kind == TOK_KW_OF) {
                if (check(p, TOK_KW_LET) || check(p, TOK_KW_CONST) || check(p, TOK_KW_VAR)) p->pos++;
                VexTok *vt = advance_tok(p);
                p->pos++; /* of */
                uint8_t vreg = add_local(p, vt->start, vt->len);
                uint8_t arr_r = alloc_reg(p);
                compile_expr(p, arr_r);
                match(p, TOK_RPAREN);
                uint8_t idx_r = alloc_reg(p), len_r = alloc_reg(p);
                emit_load_int(p, idx_r, 0);
                emit(p, OP_LEN, len_r, arr_r, 0, 0);
                push_loop(p);
                uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
                uint32_t ltop = p->cur->code_len;
                emit(p, OP_GET_IDX, vreg, arr_r, idx_r, 0);
                compile_block(p, false);
                uint32_t c_tgt = p->cur->code_len;
                emit(p, OP_ADDI, idx_r, idx_r, 0, 1);
                patch_jmp(p, j_chk, p->cur->code_len);
                uint32_t j_back = emit(p, OP_JMP_LT, idx_r, len_r, 0, 0);
                patch_jmp(p, j_back, ltop);
                pop_loop(p, c_tgt, p->cur->code_len);
                leave_scope(p->cur);
                return;
            }
        }
        /* init */
        if (!match(p, TOK_SEMI)) {
            if (check(p, TOK_KW_LET) || check(p, TOK_KW_VAR) || check(p, TOK_KW_CONST) || check(p, TOK_KW_TYPE)) {
                compile_var_decl(p);
            } else {
    compile_assignment_or_expr_stmt(p);
            }
        }
        uint32_t cond_ip = p->cur->code_len;
        uint32_t j_exit = UINT32_MAX;
        uint8_t base = p->cur->reg_top;
        if (!check(p, TOK_SEMI)) {
            uint8_t cr = alloc_reg(p);
            compile_expr(p, cr);
            j_exit = emit(p, OP_JMP_IF_FALSE, cr, 0, 0, 0);
            p->cur->reg_top = base;
        }
        match(p, TOK_SEMI);
        /* Save step token span and skip it for now */
        uint32_t step_pos = p->pos;
        int depth = 0;
        while (p->pos < p->ntoks) {
            VexTokKind k = cur_tok(p)->kind;
            if (k == TOK_LPAREN) depth++;
            else if (k == TOK_RPAREN) { if (depth == 0) break; depth--; }
            p->pos++;
        }
        uint32_t step_end = p->pos;
        match(p, TOK_RPAREN);

        push_loop(p);
        compile_block(p, false);
        uint32_t cont_ip = p->cur->code_len;
        if (step_pos < step_end) {
            uint32_t after_body = p->pos;
            p->pos = step_pos;
            while (p->pos < step_end && !p->had_error) {
                if (check(p, TOK_IDENT) && (peek(p, 1)->kind == TOK_ASSIGN || peek(p, 1)->kind == TOK_PLUSEQ || peek(p, 1)->kind == TOK_MINUSEQ)) {
    compile_assignment_or_expr_stmt(p);
                } else {
                    uint8_t tr = alloc_reg(p);
                    compile_expr(p, tr);
                    p->cur->reg_top = base;
                    match(p, TOK_COMMA);
                }
            }
            p->pos = after_body;
        }
        uint32_t j_back = emit(p, OP_JMP, 0, 0, 0, 0);
        patch_jmp(p, j_back, cond_ip);
        uint32_t end_ip = p->cur->code_len;
        if (j_exit != UINT32_MAX) patch_jmp(p, j_exit, end_ip);
        pop_loop(p, cont_ip, end_ip);
        leave_scope(p->cur);
        return;
    }

    /* Lua numeric for: for i = a, b [, step] do ... end */
    if (p->lang == VEX_LANG_LUA && check(p, TOK_IDENT) && peek(p, 1)->kind == TOK_ASSIGN) {
        VexTok *vt = advance_tok(p);
        p->pos++; /* = */
        uint8_t vreg = add_local(p, vt->start, vt->len);
        uint8_t r_stop = alloc_reg(p), r_step = alloc_reg(p);
        compile_expr(p, vreg);
        match(p, TOK_COMMA);
        compile_expr(p, r_stop);
        bool has_step = match(p, TOK_COMMA);
        if (has_step) compile_expr(p, r_step);
        else emit_load_int(p, r_step, 1);
        match(p, TOK_KW_DO);
        push_loop(p);
        uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
        uint32_t ltop = p->cur->code_len;
        compile_block(p, false);
        match(p, TOK_KW_END);
        uint32_t cont_ip = p->cur->code_len;
        emit(p, OP_ADD, vreg, vreg, r_step, 0);
        patch_jmp(p, j_chk, p->cur->code_len);
        uint32_t j_back = emit(p, OP_JMP_LE, vreg, r_stop, 0, 0);
        patch_jmp(p, j_back, ltop);
        pop_loop(p, cont_ip, p->cur->code_len);
        leave_scope(p->cur);
        return;
    }

    /* Python / Rust: for i in range(...) / a..b / a..=b / iterable */
    VexTok *vt = advance_tok(p);
    match(p, TOK_KW_IN);
    uint8_t vreg = add_local(p, vt->start, vt->len);

    if (check(p, TOK_IDENT) && tok_eq(cur_tok(p), "range") && peek(p, 1)->kind == TOK_LPAREN) {
        p->pos += 2;
        uint8_t r_start = alloc_reg(p), r_stop = alloc_reg(p), r_step = alloc_reg(p);
        emit_load_int(p, r_start, 0);
        emit_load_int(p, r_step, 1);
        bool const_pos_step = true;
        compile_expr(p, r_stop);
        if (match(p, TOK_COMMA)) {
            emit(p, OP_MOV, r_start, r_stop, 0, 0);
            compile_expr(p, r_stop);
            if (match(p, TOK_COMMA)) {
                const_pos_step = false;
                compile_expr(p, r_step);
            }
        }
        match(p, TOK_RPAREN);
        if (p->lang == VEX_LANG_PY) match(p, TOK_COLON);
        emit(p, OP_MOV, vreg, r_start, 0, 0);
        push_loop(p);
        uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
        uint32_t ltop = p->cur->code_len;
        compile_block(p, true);
        uint32_t cont_ip = p->cur->code_len;
        if (const_pos_step) {
            emit(p, OP_ADDI, vreg, vreg, 0, 1);
            patch_jmp(p, j_chk, p->cur->code_len);
            uint32_t j_back = emit(p, OP_JMP_LT, vreg, r_stop, 0, 0);
            patch_jmp(p, j_back, ltop);
        } else {
            emit(p, OP_ADD, vreg, vreg, r_step, 0);
            patch_jmp(p, j_chk, p->cur->code_len);
            /* Support positive or negative step */
            uint8_t z = alloc_reg(p), cond = alloc_reg(p);
            emit_load_int(p, z, 0);
            uint8_t pos_step = alloc_reg(p);
            emit(p, OP_GT, pos_step, r_step, z, 0);
            uint32_t j_neg = emit(p, OP_JMP_IF_FALSE, pos_step, 0, 0, 0);
            emit(p, OP_LT, cond, vreg, r_stop, 0);
            uint32_t j_done = emit(p, OP_JMP, 0, 0, 0, 0);
            patch_jmp(p, j_neg, p->cur->code_len);
            emit(p, OP_GT, cond, vreg, r_stop, 0);
            patch_jmp(p, j_done, p->cur->code_len);
            uint32_t j_back = emit(p, OP_JMP_IF_TRUE, cond, 0, 0, 0);
            patch_jmp(p, j_back, ltop);
            p->cur->reg_top -= 3;
        }
        pop_loop(p, cont_ip, p->cur->code_len);
        leave_scope(p->cur);
        return;
    }

    /* Rust a..b or a..=b, or general iterable */
    uint8_t first_r = alloc_reg(p);
    compile_expr(p, first_r);
    if (check(p, TOK_DOTDOT) || check(p, TOK_DOTDOTEQ)) {
        bool incl = (advance_tok(p)->kind == TOK_DOTDOTEQ);
        uint8_t stop_r = alloc_reg(p);
        compile_expr(p, stop_r);
        emit(p, OP_MOV, vreg, first_r, 0, 0);
        push_loop(p);
        uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
        uint32_t ltop = p->cur->code_len;
        compile_block(p, false);
        uint32_t cont_ip = p->cur->code_len;
        emit(p, OP_ADDI, vreg, vreg, 0, 1);
        patch_jmp(p, j_chk, p->cur->code_len);
        uint32_t j_back = emit(p, incl ? OP_JMP_LE : OP_JMP_LT, vreg, stop_r, 0, 0);
        patch_jmp(p, j_back, ltop);
        if (p->lang == VEX_LANG_RUBY) match(p, TOK_KW_END);
        pop_loop(p, cont_ip, p->cur->code_len);
        leave_scope(p->cur);
        return;
    }

    if (p->lang == VEX_LANG_PY) match(p, TOK_COLON);
    uint8_t idx_r = alloc_reg(p), len_r = alloc_reg(p);
    emit_load_int(p, idx_r, 0);
    emit(p, OP_LEN, len_r, first_r, 0, 0);
    push_loop(p);
    uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
    uint32_t ltop = p->cur->code_len;
    emit(p, OP_GET_IDX, vreg, first_r, idx_r, 0);
    compile_block(p, true);
    uint32_t cont_ip = p->cur->code_len;
    emit(p, OP_ADDI, idx_r, idx_r, 0, 1);
    patch_jmp(p, j_chk, p->cur->code_len);
    uint32_t j_back = emit(p, OP_JMP_LT, idx_r, len_r, 0, 0);
    patch_jmp(p, j_back, ltop);
    pop_loop(p, cont_ip, p->cur->code_len);
    leave_scope(p->cur);
}

static void compile_stmt(Parser *p) {
    if (p->had_error) return;
    skip_sep(p);
    VexTok *t = cur_tok(p);
    if (t->kind == TOK_EOF || t->kind == TOK_DEDENT || t->kind == TOK_RBRACE) return;

    /* Imports / package / using namespace std / Zig const std = @import(...) */
    if (t->kind == TOK_KW_IMPORT || t->kind == TOK_KW_PACKAGE || t->kind == TOK_KW_USING) {
        while (!check(p, TOK_NEWLINE) && !check(p, TOK_SEMI) && !check(p, TOK_EOF)) p->pos++;
        expect_stmt_end(p);
        return;
    }
    if (p->lang == VEX_LANG_ZIG && check(p, TOK_KW_CONST) && peek(p, 1)->kind == TOK_IDENT && tok_eq(peek(p, 1), "std")) {
        while (!check(p, TOK_SEMI) && !check(p, TOK_EOF)) p->pos++;
        expect_stmt_end(p);
        return;
    }

    /* Java/C#/C++ class Main { ... } */
    if (t->kind == TOK_KW_CLASS || (p->lang == VEX_LANG_JAVA && check(p, TOK_KW_TYPE) && tok_eq(t, "public") && peek(p, 1)->kind == TOK_KW_CLASS)) {
        if (t->kind != TOK_KW_CLASS) p->pos++;
        p->pos++; /* class */
        if (check(p, TOK_IDENT)) p->pos++;
        if (p->lang != VEX_LANG_PY) {
            compile_block(p, false);
        } else {
            match(p, TOK_COLON);
            compile_block(p, false);
        }
        return;
    }

    /* C/TS struct/interface/typedef skip */
    if (t->kind == TOK_KW_STRUCT) {
        p->pos++;
        while (!check(p, TOK_LBRACE) && !check(p, TOK_SEMI) && !check(p, TOK_EOF)) p->pos++;
        if (match(p, TOK_LBRACE)) {
            int d = 1;
            while (p->pos < p->ntoks && d > 0) {
                if (check(p, TOK_LBRACE)) d++;
                else if (check(p, TOK_RBRACE)) d--;
                p->pos++;
            }
        }
        expect_stmt_end(p);
        return;
    }

    /* Zig pub fn */
    if (p->lang == VEX_LANG_ZIG && t->kind == TOK_IDENT && tok_eq(t, "pub") && peek(p, 1)->kind == TOK_KW_FN) {
        p->pos += 2;
        VexTok *nt = advance_tok(p);
        compile_func_def(p, nt->start, nt->len);
        return;
    }

    /* Function declarations */
    if (t->kind == TOK_KW_DEF || t->kind == TOK_KW_FUNCTION || t->kind == TOK_KW_FN ||
        t->kind == TOK_KW_FUNC || t->kind == TOK_KW_FUN) {
        p->pos++;
        VexTok *nt = advance_tok(p);
        compile_func_def(p, nt->start, nt->len);
        return;
    }

    /* C / C++ / Java / C# function definition: Type [Type...] [*] name ( ... ) { ... } */
    if ((p->lang == VEX_LANG_C || p->lang == VEX_LANG_CPP || p->lang == VEX_LANG_JAVA || p->lang == VEX_LANG_CSHARP) &&
        (t->kind == TOK_KW_TYPE || t->kind == TOK_KW_VOID || t->kind == TOK_KW_CONST)) {
        uint32_t scan = p->pos;
        while (scan < p->ntoks && (p->toks[scan].kind == TOK_KW_TYPE || p->toks[scan].kind == TOK_KW_VOID ||
               p->toks[scan].kind == TOK_KW_CONST || p->toks[scan].kind == TOK_STAR || p->toks[scan].kind == TOK_AMP)) scan++;
        if (scan + 1 < p->ntoks && p->toks[scan].kind == TOK_IDENT && p->toks[scan + 1].kind == TOK_LPAREN) {
            p->pos = scan;
            VexTok *nt = advance_tok(p);
            compile_func_def(p, nt->start, nt->len);
            return;
        }
        compile_var_decl(p);
        return;
    }

    if (t->kind == TOK_KW_LOCAL || t->kind == TOK_KW_LET || t->kind == TOK_KW_CONST ||
        t->kind == TOK_KW_VAR || t->kind == TOK_KW_VAL) {
        compile_var_decl(p);
        return;
    }

    if (t->kind == TOK_KW_IF) { compile_if(p); return; }
    if (t->kind == TOK_KW_WHILE) { compile_while(p); return; }
    if (t->kind == TOK_KW_FOR) { compile_for(p); return; }

    /* Rust loop { ... } */
    if (t->kind == TOK_KW_LOOP) {
        p->pos++;
        push_loop(p);
        uint32_t ltop = p->cur->code_len;
        compile_block(p, false);
        uint32_t j_back = emit(p, OP_JMP, 0, 0, 0, 0);
        patch_jmp(p, j_back, ltop);
        pop_loop(p, ltop, p->cur->code_len);
        return;
    }

    /* C do { ... } while (cond); */
    if (t->kind == TOK_KW_DO && p->lang == VEX_LANG_C) {
        p->pos++;
        push_loop(p);
        uint32_t ltop = p->cur->code_len;
        compile_block(p, false);
        match(p, TOK_KW_WHILE);
        uint32_t cont_ip = p->cur->code_len;
        uint8_t base = p->cur->reg_top;
        uint8_t cr = alloc_reg(p);
        compile_expr(p, cr);
        p->cur->reg_top = base;
        uint32_t j_back = emit(p, OP_JMP_IF_TRUE, cr, 0, 0, 0);
        patch_jmp(p, j_back, ltop);
        pop_loop(p, cont_ip, p->cur->code_len);
        expect_stmt_end(p);
        return;
    }

    /* Lua repeat ... until cond */
    if (t->kind == TOK_KW_REPEAT && p->lang == VEX_LANG_LUA) {
        p->pos++;
        push_loop(p);
        uint32_t ltop = p->cur->code_len;
        compile_block(p, false);
        match(p, TOK_KW_UNTIL);
        uint32_t cont_ip = p->cur->code_len;
        uint8_t base = p->cur->reg_top;
        uint8_t cr = alloc_reg(p);
        compile_expr(p, cr);
        p->cur->reg_top = base;
        uint32_t j_back = emit(p, OP_JMP_IF_FALSE, cr, 0, 0, 0);
        patch_jmp(p, j_back, ltop);
        pop_loop(p, cont_ip, p->cur->code_len);
        return;
    }

    if (t->kind == TOK_KW_RETURN) {
        p->pos++;
        if (check(p, TOK_NEWLINE) || check(p, TOK_SEMI) || check(p, TOK_DEDENT) ||
            check(p, TOK_RBRACE) || check(p, TOK_KW_END) || check(p, TOK_EOF)) {
            emit(p, OP_RET_NONE, 0, 0, 0, 0);
        } else {
            uint8_t base = p->cur->reg_top;
            uint8_t rv = alloc_reg(p);
            compile_expr(p, rv);
            emit(p, OP_RET, rv, 0, 0, 0);
            p->cur->reg_top = base;
        }
        expect_stmt_end(p);
        return;
    }

    if (t->kind == TOK_KW_BREAK) {
        p->pos++;
        if (p->cur->nloops > 0) add_break_jmp(p, emit(p, OP_JMP, 0, 0, 0, 0));
        expect_stmt_end(p);
        return;
    }
    if (t->kind == TOK_KW_CONTINUE) {
        p->pos++;
        if (p->cur->nloops > 0) add_cont_jmp(p, emit(p, OP_JMP, 0, 0, 0, 0));
        expect_stmt_end(p);
        return;
    }
    if (t->kind == TOK_KW_PASS) { p->pos++; expect_stmt_end(p); return; }

    /* Print / Console.log / Println! / puts / echo / fmt.Println / System.out.println / Console.WriteLine / std::cout */
    if (t->kind == TOK_KW_PRINT || t->kind == TOK_KW_PRINTLN || t->kind == TOK_KW_PUTS || t->kind == TOK_KW_ECHO) {
        compile_print(p, true);
        return;
    }
    if (t->kind == TOK_IDENT && tok_eq(t, "console") && peek(p, 1)->kind == TOK_DOT && tok_eq(peek(p, 2), "log")) {
        p->pos += 2;
        compile_print(p, true);
        return;
    }
    if (t->kind == TOK_IDENT && tok_eq(t, "fmt") && peek(p, 1)->kind == TOK_DOT &&
        (tok_eq(peek(p, 2), "Println") || tok_eq(peek(p, 2), "Print") || tok_eq(peek(p, 2), "Printf"))) {
        bool is_ln = tok_eq(peek(p, 2), "Println");
        bool is_pf = tok_eq(peek(p, 2), "Printf");
        p->pos += 2;
        if (is_pf) {
            uint8_t base = p->cur->reg_top;
            uint8_t tmp = alloc_reg(p);
            p->pos++; /* Printf */
            match(p, TOK_LPAREN);
            uint8_t ab = p->cur->reg_top;
            uint8_t argc = 0;
            while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF)) {
                uint8_t ar = alloc_reg(p);
                compile_expr(p, ar);
                argc++;
                if (!match(p, TOK_COMMA)) break;
            }
            match(p, TOK_RPAREN);
            emit(p, OP_CALL_BUILTIN, tmp, ab, argc, VEX_BI_PRINTF);
            p->cur->reg_top = base;
            expect_stmt_end(p);
        } else {
            compile_print(p, is_ln);
        }
        return;
    }
    if (t->kind == TOK_IDENT && tok_eq(t, "System") && peek(p, 1)->kind == TOK_DOT &&
        tok_eq(peek(p, 2), "out") && peek(p, 3)->kind == TOK_DOT &&
        (tok_eq(peek(p, 4), "println") || tok_eq(peek(p, 4), "print"))) {
        bool is_ln = tok_eq(peek(p, 4), "println");
        p->pos += 4;
        compile_print(p, is_ln);
        return;
    }
    if (t->kind == TOK_IDENT && tok_eq(t, "Console") && peek(p, 1)->kind == TOK_DOT &&
        (tok_eq(peek(p, 2), "WriteLine") || tok_eq(peek(p, 2), "Write"))) {
        bool is_ln = tok_eq(peek(p, 2), "WriteLine");
        p->pos += 2;
        compile_print(p, is_ln);
        return;
    }
    if (t->kind == TOK_IDENT && tok_eq(t, "std") && peek(p, 1)->kind == TOK_DOT &&
        tok_eq(peek(p, 2), "debug") && peek(p, 3)->kind == TOK_DOT && tok_eq(peek(p, 4), "print")) {
        p->pos += 4;
        compile_print(p, true);
        return;
    }
    if ((t->kind == TOK_IDENT && tok_eq(t, "std") && peek(p, 1)->kind == TOK_COLONCOLON && tok_eq(peek(p, 2), "cout")) ||
        (t->kind == TOK_IDENT && tok_eq(t, "cout") && peek(p, 1)->kind == TOK_SHL)) {
        if (tok_eq(t, "std")) p->pos += 3;
        else p->pos += 1;
        uint8_t base = p->cur->reg_top;
        while (match(p, TOK_SHL)) {
            if (check(p, TOK_IDENT) && ((tok_eq(cur_tok(p), "std") && peek(p, 1)->kind == TOK_COLONCOLON && tok_eq(peek(p, 2), "endl")) || tok_eq(cur_tok(p), "endl"))) {
                if (tok_eq(cur_tok(p), "std")) p->pos += 3;
                else p->pos += 1;
                uint8_t nl = alloc_reg(p);
                uint32_t nk = add_str_const(p, "\n", 1);
                emit(p, OP_LOADK, nl, 0, 0, (int32_t)nk);
                emit(p, OP_PRINT, nl, 1, 0, 0);
                p->cur->reg_top = base;
            } else {
                uint8_t vr = alloc_reg(p);
                compile_add(p, vr);
                emit(p, OP_PRINT, vr, 1, 0, 0);
                p->cur->reg_top = base;
            }
        }
        expect_stmt_end(p);
        return;
    }

    /* Assert / assert! / assert_eq! */
    if (t->kind == TOK_KW_ASSERT) {
        p->pos++;
        bool paren = match(p, TOK_LPAREN);
        uint8_t base = p->cur->reg_top;
        uint8_t cr = alloc_reg(p);
        compile_expr(p, cr);
        int32_t msg_ki = -1;
        if (match(p, TOK_COMMA) && check(p, TOK_STR)) {
            VexTok *mt = advance_tok(p);
            msg_ki = (int32_t)add_str_const(p, mt->start, mt->len);
        }
        if (paren) match(p, TOK_RPAREN);
        emit(p, OP_ASSERT, cr, 0, 0, msg_ki);
        p->cur->reg_top = base;
        expect_stmt_end(p);
        return;
    }
    if (t->kind == TOK_IDENT && t->is_macro && tok_eq(t, "assert_eq")) {
        p->pos++;
        match(p, TOK_LPAREN);
        uint8_t base = p->cur->reg_top;
        uint8_t r1 = alloc_reg(p), r2 = alloc_reg(p);
        compile_expr(p, r1);
        match(p, TOK_COMMA);
        compile_expr(p, r2);
        match(p, TOK_RPAREN);
        emit(p, OP_EQ, r1, r1, r2, 0);
        int32_t msg_ki = (int32_t)add_str_const(p, "assert_eq! failed", 17);
        emit(p, OP_ASSERT, r1, 0, 0, msg_ki);
        p->cur->reg_top = base;
        expect_stmt_end(p);
        return;
    }

    /* Standalone block { ... } */
    if (check(p, TOK_LBRACE) && p->lang != VEX_LANG_PY && p->lang != VEX_LANG_LUA) {
        compile_block(p, false);
        return;
    }

    /* C++ std::vector<T> v(n, val) or vector<T> v = {1,2,3} */
    if (p->lang == VEX_LANG_CPP && ((t->kind == TOK_IDENT && tok_eq(t, "std") && peek(p, 1)->kind == TOK_COLONCOLON && tok_eq(peek(p, 2), "vector")) ||
                                    (t->kind == TOK_IDENT && tok_eq(t, "vector")))) {
        if (tok_eq(t, "std")) p->pos += 2;
        p->pos++; /* vector */
        if (match(p, TOK_LT)) { while (!check(p, TOK_GT) && !check(p, TOK_EOF)) p->pos++; match(p, TOK_GT); }
        VexTok *vt = advance_tok(p);
        uint8_t vr = add_local(p, vt->start, vt->len);
        if (match(p, TOK_LPAREN)) {
            uint8_t cnt = alloc_reg(p), val = alloc_reg(p), idx = alloc_reg(p);
            compile_expr(p, cnt);
            if (match(p, TOK_COMMA)) compile_expr(p, val);
            else emit_load_int(p, val, 0);
            match(p, TOK_RPAREN);
            emit(p, OP_NEW_ARR, vr, 0, 0, 8);
            emit_load_int(p, idx, 0);
            uint32_t j_chk = emit(p, OP_JMP, 0, 0, 0, 0);
            uint32_t ltop = p->cur->code_len;
            emit(p, OP_ARR_PUSH, vr, val, 0, 0);
            emit(p, OP_ADDI, idx, idx, 0, 1);
            patch_jmp(p, j_chk, p->cur->code_len);
            uint32_t j_back = emit(p, OP_JMP_LT, idx, cnt, 0, 0);
            patch_jmp(p, j_back, ltop);
            p->cur->reg_top -= 3;
        } else if (match(p, TOK_ASSIGN)) {
            compile_expr(p, vr);
        } else {
            emit(p, OP_NEW_ARR, vr, 0, 0, 8);
        }
        expect_stmt_end(p);
        return;
    }

    compile_assignment_or_expr_stmt(p);
}

bool vex_compile(VexArena *a, const char *src, size_t len, VexLang lang, VexProgram **out_prog, char *err_buf, size_t err_cap) {
    if (lang == VEX_LANG_AUTO) lang = vex_detect_lang(NULL, src, len);

    VexTokList tl;
    if (!vex_lex(a, src, len, lang, &tl, err_buf, err_cap)) return false;

    VexProgram *prog = (VexProgram *)vex_arena_alloc(a, sizeof(VexProgram), 8);
    if (!prog) { snprintf(err_buf, err_cap, "OOM program"); return false; }
    prog->lang = lang;

    Parser p = {0};
    p.arena = a;
    p.prog = prog;
    p.toks = tl.tokens;
    p.ntoks = tl.count;
    p.pos = 0;
    p.lang = lang;
    p.err_buf = err_buf;
    p.err_cap = err_cap;

    /* Function 0 = top-level entry */
    uint32_t entry = new_func(&p, "__entry__", 9, 0);
    prog->entry_func = entry;
    p.cur = p.fctx[entry];
    /* Reserve r0 in entry for expression return value in math/expr mode */
    if (lang == VEX_LANG_MATH || lang == VEX_LANG_VEX) alloc_reg(&p);

    while (!check(&p, TOK_EOF) && !p.had_error) {
        skip_sep(&p);
        if (check(&p, TOK_EOF)) break;
        compile_stmt(&p);
    }

    if (p.had_error) return false;

    /* If C or Rust defined main() and top-level didn't return, call main() */
    if (p.has_main_func && (lang == VEX_LANG_C || lang == VEX_LANG_CPP || lang == VEX_LANG_RUST ||
                            lang == VEX_LANG_GO || lang == VEX_LANG_JAVA || lang == VEX_LANG_KOTLIN ||
                            lang == VEX_LANG_CSHARP || lang == VEX_LANG_ZIG)) {
        uint8_t fn_r = alloc_reg(&p);
        uint32_t ki = add_const(&p, p.main_func_idx, VEX_TAG_FUNC);
        emit(&p, OP_LOADK, fn_r, 0, 0, (int32_t)ki);
        uint8_t res_r = alloc_reg(&p);
        emit(&p, OP_CALL, res_r, fn_r, 0, 0);
        emit(&p, OP_HALT, res_r, 0, 0, 0);
    } else if (lang == VEX_LANG_MATH || lang == VEX_LANG_VEX) {
        emit(&p, OP_HALT, 0, 0, 0, 0);
    } else {
        emit(&p, OP_HALT, 0, 0, 0, 0);
    }
    prog->funcs[entry].num_regs = p.cur->max_regs ? p.cur->max_regs : 4;

    /* Flatten all function code arrays into prog->code */
    uint32_t total_code = 0;
    for (uint32_t i = 0; i < prog->func_len; i++) total_code += p.fctx[i]->code_len;
    prog->code = (uint64_t *)vex_arena_alloc(a, (total_code ? total_code : 1) * sizeof(uint64_t), 8);
    if (!prog->code) { snprintf(err_buf, err_cap, "OOM code flattening"); return false; }

    uint32_t off = 0;
    for (uint32_t i = 0; i < prog->func_len; i++) {
        prog->funcs[i].code_offset = off;
        prog->funcs[i].code_len = p.fctx[i]->code_len;
        if (p.fctx[i]->code_len > 0) {
            memcpy(prog->code + off, p.fctx[i]->code, p.fctx[i]->code_len * sizeof(uint64_t));
            off += p.fctx[i]->code_len;
        }
    }
    prog->code_len = total_code;
    prog->code_cap = total_code;

    *out_prog = prog;
    return true;
}
