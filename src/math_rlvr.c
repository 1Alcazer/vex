#include "vex.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_E
#define M_E 2.71828182845904523536
#endif

typedef struct {
    const char *name;
    double      fval;
    VexRat      rval;
    bool        is_exact;
} MathVar;

typedef struct {
    VexArena   *arena;
    const char *s;
    size_t      len;
    size_t      pos;
    MathVar    *vars;
    int         nvars;
    char       *err;
    size_t      err_cap;
    bool        had_err;
} MathParser;

typedef struct {
    VexRat rat;
    double fval;
    bool   is_exact;
} MathVal;

static void mp_skip_ws(MathParser *mp) {
    while (mp->pos < mp->len) {
        char c = mp->s[mp->pos];
        if (isspace((unsigned char)c)) { mp->pos++; continue; }
        /* Skip LaTeX spacing commands \, \; \: \! \quad \qquad */
        if (c == '\\' && mp->pos + 1 < mp->len) {
            char n = mp->s[mp->pos + 1];
            if (n == ',' || n == ';' || n == ':' || n == '!' || n == ' ') { mp->pos += 2; continue; }
            if (mp->pos + 5 <= mp->len && memcmp(mp->s + mp->pos, "\\quad", 5) == 0) { mp->pos += 5; continue; }
            if (mp->pos + 6 <= mp->len && memcmp(mp->s + mp->pos, "\\qquad", 6) == 0) { mp->pos += 6; continue; }
            if (mp->pos + 5 <= mp->len && memcmp(mp->s + mp->pos, "\\left", 5) == 0) { mp->pos += 5; continue; }
            if (mp->pos + 6 <= mp->len && memcmp(mp->s + mp->pos, "\\right", 6) == 0) { mp->pos += 6; continue; }
            if (mp->pos + 13 <= mp->len && memcmp(mp->s + mp->pos, "\\displaystyle", 13) == 0) { mp->pos += 13; continue; }
            if (mp->pos + 7 <= mp->len && memcmp(mp->s + mp->pos, "\\limits", 7) == 0) { mp->pos += 7; continue; }
        }
        break;
    }
}

static MathVal mv_from_rat(VexArena *a, VexRat r) {
    MathVal v;
    v.rat = r;
    /* Approximate double */
    char *ns = vex_bi_to_str(a, &r.num);
    char *ds = vex_bi_to_str(a, &r.den);
    double nd = strtod(ns, NULL);
    double dd = strtod(ds, NULL);
    v.fval = (dd != 0.0) ? (nd / dd) : 0.0;
    v.is_exact = true;
    return v;
}

static MathVal mv_from_f64(VexArena *a, double d) {
    MathVal v;
    vex_rat_from_i64(a, &v.rat, 0, 1);
    v.fval = d;
    v.is_exact = false;
    return v;
}

static MathVal mp_expr(MathParser *mp);

static bool mp_match_char(MathParser *mp, char c) {
    mp_skip_ws(mp);
    if (mp->pos < mp->len && mp->s[mp->pos] == c) { mp->pos++; return true; }
    return false;
}

static MathVal mp_braced_or_atom(MathParser *mp);

static bool mp_read_cmd(MathParser *mp, char *buf, size_t cap) {
    mp_skip_ws(mp);
    if (mp->pos >= mp->len || mp->s[mp->pos] != '\\') return false;
    size_t p = mp->pos + 1;
    size_t n = 0;
    while (p < mp->len && isalpha((unsigned char)mp->s[p])) {
        if (n + 1 < cap) buf[n++] = mp->s[p];
        p++;
    }
    buf[n] = '\0';
    if (n == 0) return false;
    mp->pos = p;
    return true;
}

static MathVal mp_eval_bin_add(VexArena *a, MathVal x, MathVal y, bool sub) {
    if (x.is_exact && y.is_exact) {
        VexRat r;
        if (sub) vex_rat_sub(a, &r, &x.rat, &y.rat);
        else vex_rat_add(a, &r, &x.rat, &y.rat);
        return mv_from_rat(a, r);
    }
    return mv_from_f64(a, sub ? (x.fval - y.fval) : (x.fval + y.fval));
}

static MathVal mp_eval_mul(VexArena *a, MathVal x, MathVal y) {
    if (x.is_exact && y.is_exact) {
        VexRat r;
        vex_rat_mul(a, &r, &x.rat, &y.rat);
        return mv_from_rat(a, r);
    }
    return mv_from_f64(a, x.fval * y.fval);
}

static MathVal mp_eval_div(MathParser *mp, MathVal x, MathVal y) {
    if (y.is_exact && y.rat.num.sign == 0) {
        mp->had_err = true;
        snprintf(mp->err, mp->err_cap, "division by zero");
        return mv_from_f64(mp->arena, 0.0);
    }
    if (!y.is_exact && y.fval == 0.0) {
        mp->had_err = true;
        snprintf(mp->err, mp->err_cap, "division by zero");
        return mv_from_f64(mp->arena, 0.0);
    }
    if (x.is_exact && y.is_exact) {
        VexRat r;
        vex_rat_div(mp->arena, &r, &x.rat, &y.rat);
        return mv_from_rat(mp->arena, r);
    }
    return mv_from_f64(mp->arena, x.fval / y.fval);
}

static MathVal mp_eval_pow(MathParser *mp, MathVal x, MathVal y) {
    if (x.is_exact && y.is_exact && y.rat.den.len == 1 && y.rat.den.limbs[0] == 1 && y.rat.num.len <= 1) {
        int64_t e = (y.rat.num.sign == 0) ? 0 : (int64_t)y.rat.num.limbs[0] * y.rat.num.sign;
        if (e >= -1000 && e <= 1000) {
            VexRat r;
            if (vex_rat_pow(mp->arena, &r, &x.rat, e)) {
                return mv_from_rat(mp->arena, r);
            }
        }
    }
    return mv_from_f64(mp->arena, pow(x.fval, y.fval));
}

static bool rat_to_i64(const VexRat *r, int64_t *out) {
    if (r->den.len != 1 || r->den.limbs[0] != 1) return false;
    if (r->num.sign == 0) { *out = 0; return true; }
    if (r->num.len > 2) return false;
    uint64_t mag = r->num.limbs[0];
    if (r->num.len == 2) mag |= ((uint64_t)r->num.limbs[1] << 32);
    if (mag > (uint64_t)INT64_MAX) return false;
    *out = (r->num.sign > 0) ? (int64_t)mag : -(int64_t)mag;
    return true;
}

static MathVal mp_primary(MathParser *mp) {
    mp_skip_ws(mp);
    if (mp->had_err || mp->pos >= mp->len) {
        mp->had_err = true;
        snprintf(mp->err, mp->err_cap, "unexpected end of math expression");
        return mv_from_f64(mp->arena, 0.0);
    }

    char c = mp->s[mp->pos];

    /* Group { ... } or ( ... ) or [ ... ] */
    if (c == '{') {
        mp->pos++;
        MathVal v = mp_expr(mp);
        mp_match_char(mp, '}');
        return v;
    }
    if (c == '(') {
        mp->pos++;
        MathVal v = mp_expr(mp);
        mp_match_char(mp, ')');
        return v;
    }
    if (c == '[') {
        mp->pos++;
        MathVal v = mp_expr(mp);
        mp_match_char(mp, ']');
        return v;
    }
    /* |x| absolute value */
    if (c == '|') {
        mp->pos++;
        MathVal v = mp_expr(mp);
        mp_match_char(mp, '|');
        if (v.is_exact) {
            if (v.rat.num.sign < 0) v.rat.num.sign = 1;
            return mv_from_rat(mp->arena, v.rat);
        }
        return mv_from_f64(mp->arena, fabs(v.fval));
    }

    /* LaTeX command \... */
    if (c == '\\') {
        char cmd[64];
        if (!mp_read_cmd(mp, cmd, sizeof(cmd))) {
            mp->had_err = true;
            snprintf(mp->err, mp->err_cap, "invalid backslash command");
            return mv_from_f64(mp->arena, 0.0);
        }
        if (strcmp(cmd, "frac") == 0 || strcmp(cmd, "dfrac") == 0 || strcmp(cmd, "tfrac") == 0 || strcmp(cmd, "cfrac") == 0) {
            MathVal num = mp_braced_or_atom(mp);
            MathVal den = mp_braced_or_atom(mp);
            return mp_eval_div(mp, num, den);
        }
        if (strcmp(cmd, "sqrt") == 0) {
            int64_t nth = 2;
            mp_skip_ws(mp);
            if (mp->pos < mp->len && mp->s[mp->pos] == '[') {
                mp->pos++;
                MathVal nv = mp_expr(mp);
                mp_match_char(mp, ']');
                nth = (int64_t)llround(nv.fval);
            }
            MathVal x = mp_braced_or_atom(mp);
            if (nth == 2 && x.is_exact && x.rat.num.sign >= 0 && x.rat.num.len <= 2 && x.rat.den.len <= 2) {
                int64_t n = 0, d = 0;
                VexRat rn = { x.rat.num, {1, 1, 1, (uint32_t[]){1}} };
                VexRat rd = { x.rat.den, {1, 1, 1, (uint32_t[]){1}} };
                if (rat_to_i64(&rn, &n) && rat_to_i64(&rd, &d) && n >= 0 && d > 0) {
                    int64_t sn = (int64_t)floor(sqrt((double)n) + 0.5);
                    int64_t sd = (int64_t)floor(sqrt((double)d) + 0.5);
                    if (sn * sn == n && sd * sd == d) {
                        VexRat r; vex_rat_from_i64(mp->arena, &r, sn, sd);
                        return mv_from_rat(mp->arena, r);
                    }
                }
            }
            return mv_from_f64(mp->arena, nth == 2 ? sqrt(x.fval) : pow(x.fval, 1.0 / (double)nth));
        }
        if (strcmp(cmd, "binom") == 0 || strcmp(cmd, "dbinom") == 0 || strcmp(cmd, "tbinom") == 0) {
            MathVal nv = mp_braced_or_atom(mp);
            MathVal kv = mp_braced_or_atom(mp);
            int64_t n = 0, k = 0;
            if (nv.is_exact && kv.is_exact && rat_to_i64(&nv.rat, &n) && rat_to_i64(&kv.rat, &k) && n >= 0 && k >= 0 && n <= 2000) {
                if (k > n) { VexRat z; vex_rat_from_i64(mp->arena, &z, 0, 1); return mv_from_rat(mp->arena, z); }
                if (k > n - k) k = n - k;
                VexBigInt num, den, t, q;
                vex_bi_from_i64(mp->arena, &num, 1);
                for (int64_t i = 1; i <= k; i++) {
                    vex_bi_from_i64(mp->arena, &t, n - k + i);
                    VexBigInt prod; vex_bi_mul(mp->arena, &prod, &num, &t);
                    vex_bi_from_i64(mp->arena, &den, i);
                    vex_bi_divmod(mp->arena, &q, NULL, &prod, &den);
                    num = q;
                }
                VexRat r; r.num = num; vex_bi_from_i64(mp->arena, &r.den, 1);
                return mv_from_rat(mp->arena, r);
            }
            return mv_from_f64(mp->arena, 0.0);
        }
        if (strcmp(cmd, "sum") == 0 || strcmp(cmd, "prod") == 0) {
            bool is_prod = (strcmp(cmd, "prod") == 0);
            char var[32] = "i";
            int64_t lo = 1, hi = 1;
            mp_skip_ws(mp);
            if (mp_match_char(mp, '_')) {
                mp_match_char(mp, '{');
                mp_skip_ws(mp);
                size_t vp = 0;
                while (mp->pos < mp->len && isalpha((unsigned char)mp->s[mp->pos]) && vp < 30) var[vp++] = mp->s[mp->pos++];
                var[vp] = '\0';
                mp_match_char(mp, '=');
                MathVal lv = mp_expr(mp);
                lo = (int64_t)llround(lv.fval);
                mp_match_char(mp, '}');
            }
            if (mp_match_char(mp, '^')) {
                MathVal hv = mp_braced_or_atom(mp);
                hi = (int64_t)llround(hv.fval);
            }
            /* Save body span */
            mp_skip_ws(mp);
            size_t body_pos = mp->pos;
            MathVal acc;
            VexRat init_r; vex_rat_from_i64(mp->arena, &init_r, is_prod ? 1 : 0, 1);
            acc = mv_from_rat(mp->arena, init_r);
            if (hi - lo > 10000) hi = lo + 10000;
            /* Add/update loop var in vars table */
            int vidx = -1;
            for (int vi = 0; vi < mp->nvars; vi++) {
                if (strcmp(mp->vars[vi].name, var) == 0) { vidx = vi; break; }
            }
            if (vidx < 0 && mp->nvars < 32) {
                vidx = mp->nvars++;
                mp->vars[vidx].name = vex_arena_strdup(mp->arena, var, strlen(var));
            }
            for (int64_t it = lo; it <= hi; it++) {
                if (vidx >= 0) {
                    vex_rat_from_i64(mp->arena, &mp->vars[vidx].rval, it, 1);
                    mp->vars[vidx].fval = (double)it;
                    mp->vars[vidx].is_exact = true;
                }
                mp->pos = body_pos;
                MathVal term = mp_expr(mp);
                acc = is_prod ? mp_eval_mul(mp->arena, acc, term) : mp_eval_bin_add(mp->arena, acc, term, false);
            }
            if (lo > hi) {
                /* Skip body once to advance pos */
                mp->pos = body_pos;
                mp_expr(mp);
            }
            return acc;
        }
        if (strcmp(cmd, "pi") == 0) return mv_from_f64(mp->arena, M_PI);
        if (strcmp(cmd, "cdot") == 0 || strcmp(cmd, "times") == 0) {
            mp->had_err = true;
            return mv_from_f64(mp->arena, 0.0);
        }
        if (strcmp(cmd, "lfloor") == 0) {
            MathVal v = mp_expr(mp);
            mp_read_cmd(mp, cmd, sizeof(cmd)); /* rfloor */
            if (v.is_exact) {
                VexBigInt q, rem;
                vex_bi_divmod(mp->arena, &q, &rem, &v.rat.num, &v.rat.den);
                if (rem.sign < 0) { VexBigInt one; vex_bi_from_i64(mp->arena, &one, 1); VexBigInt q2; vex_bi_sub(mp->arena, &q2, &q, &one); q = q2; }
                VexRat r; r.num = q; vex_bi_from_i64(mp->arena, &r.den, 1);
                return mv_from_rat(mp->arena, r);
            }
            return mv_from_f64(mp->arena, floor(v.fval));
        }
        if (strcmp(cmd, "lceil") == 0) {
            MathVal v = mp_expr(mp);
            mp_read_cmd(mp, cmd, sizeof(cmd));
            return mv_from_f64(mp->arena, ceil(v.fval));
        }
        if (strcmp(cmd, "sin") == 0 || strcmp(cmd, "cos") == 0 || strcmp(cmd, "tan") == 0 ||
            strcmp(cmd, "ln") == 0 || strcmp(cmd, "log") == 0 || strcmp(cmd, "exp") == 0) {
            MathVal v = mp_braced_or_atom(mp);
            double r = 0;
            if (strcmp(cmd, "sin") == 0) r = sin(v.fval);
            else if (strcmp(cmd, "cos") == 0) r = cos(v.fval);
            else if (strcmp(cmd, "tan") == 0) r = tan(v.fval);
            else if (strcmp(cmd, "ln") == 0) r = log(v.fval);
            else if (strcmp(cmd, "log") == 0) r = log10(v.fval);
            else r = exp(v.fval);
            return mv_from_f64(mp->arena, r);
        }
        if (strcmp(cmd, "gcd") == 0) {
            mp_match_char(mp, '(');
            MathVal a = mp_expr(mp);
            mp_match_char(mp, ',');
            MathVal b = mp_expr(mp);
            mp_match_char(mp, ')');
            if (a.is_exact && b.is_exact) {
                VexBigInt g; vex_bi_gcd(mp->arena, &g, &a.rat.num, &b.rat.num);
                VexRat r; r.num = g; vex_bi_from_i64(mp->arena, &r.den, 1);
                return mv_from_rat(mp->arena, r);
            }
            return mv_from_f64(mp->arena, 1.0);
        }
        if (strcmp(cmd, "text") == 0 || strcmp(cmd, "mathrm") == 0) {
            mp_match_char(mp, '{');
            size_t st = mp->pos;
            while (mp->pos < mp->len && mp->s[mp->pos] != '}') mp->pos++;
            size_t tl = mp->pos - st;
            mp_match_char(mp, '}');
            if (tl == 3 && memcmp(mp->s + st, "lcm", 3) == 0 && mp_match_char(mp, '(')) {
                MathVal a = mp_expr(mp); mp_match_char(mp, ','); MathVal b = mp_expr(mp); mp_match_char(mp, ')');
                if (a.is_exact && b.is_exact) {
                    VexBigInt g, p, q;
                    vex_bi_gcd(mp->arena, &g, &a.rat.num, &b.rat.num);
                    vex_bi_mul(mp->arena, &p, &a.rat.num, &b.rat.num);
                    vex_bi_divmod(mp->arena, &q, NULL, &p, &g);
                    if (q.sign < 0) q.sign = 1;
                    VexRat r; r.num = q; vex_bi_from_i64(mp->arena, &r.den, 1);
                    return mv_from_rat(mp->arena, r);
                }
            }
            return mv_from_f64(mp->arena, 0.0);
        }
        /* Treat unknown command as variable if bound */
        for (int vi = 0; vi < mp->nvars; vi++) {
            if (strcmp(mp->vars[vi].name, cmd) == 0) {
                if (mp->vars[vi].is_exact) return mv_from_rat(mp->arena, mp->vars[vi].rval);
                return mv_from_f64(mp->arena, mp->vars[vi].fval);
            }
        }
        mp->had_err = true;
        snprintf(mp->err, mp->err_cap, "unknown LaTeX command \\%s", cmd);
        return mv_from_f64(mp->arena, 0.0);
    }

    /* Numbers (integer, decimal, scientific) */
    if (isdigit((unsigned char)c) || (c == '.' && mp->pos + 1 < mp->len && isdigit((unsigned char)mp->s[mp->pos + 1]))) {
        size_t st = mp->pos;
        bool has_dot = false, has_exp = false;
        while (mp->pos < mp->len) {
            char ch = mp->s[mp->pos];
            if (isdigit((unsigned char)ch)) mp->pos++;
            else if (ch == '.' && !has_dot && !has_exp) { has_dot = true; mp->pos++; }
            else if ((ch == 'e' || ch == 'E') && !has_exp) {
                has_exp = true; mp->pos++;
                if (mp->pos < mp->len && (mp->s[mp->pos] == '+' || mp->s[mp->pos] == '-')) mp->pos++;
            } else break;
        }
        size_t nl = mp->pos - st;
        if (!has_dot && !has_exp) {
            VexBigInt bi;
            if (vex_bi_from_str(mp->arena, &bi, mp->s + st, nl)) {
                VexRat r; r.num = bi; vex_bi_from_i64(mp->arena, &r.den, 1);
                return mv_from_rat(mp->arena, r);
            }
        }
        /* Exact decimal to rational if short */
        if (has_dot && !has_exp && nl < 18) {
            const char *dot = (const char *)memchr(mp->s + st, '.', nl);
            size_t frac_digits = (size_t)((mp->s + mp->pos) - (dot + 1));
            char digits[32];
            size_t dp = 0;
            for (size_t k = st; k < mp->pos && dp < 30; k++) {
                if (mp->s[k] != '.') digits[dp++] = mp->s[k];
            }
            digits[dp] = '\0';
            VexBigInt num, den, ten;
            vex_bi_from_str(mp->arena, &num, digits, dp);
            vex_bi_from_i64(mp->arena, &ten, 10);
            vex_bi_pow(mp->arena, &den, &ten, (uint64_t)frac_digits);
            VexRat r = { num, den };
            vex_rat_norm(mp->arena, &r);
            return mv_from_rat(mp->arena, r);
        }
        char buf[64];
        size_t cl = nl < 63 ? nl : 63;
        memcpy(buf, mp->s + st, cl); buf[cl] = '\0';
        return mv_from_f64(mp->arena, strtod(buf, NULL));
    }

    /* Identifiers: functions, constants, or variables */
    if (isalpha((unsigned char)c)) {
        size_t st = mp->pos;
        while (mp->pos < mp->len && isalpha((unsigned char)mp->s[mp->pos])) mp->pos++;
        size_t ilen = mp->pos - st;
        char id[64];
        size_t cl = ilen < 63 ? ilen : 63;
        memcpy(id, mp->s + st, cl); id[cl] = '\0';

        mp_skip_ws(mp);
        if (mp->pos < mp->len && mp->s[mp->pos] == '(') {
            mp->pos++;
            MathVal a1 = mp_expr(mp);
            MathVal a2 = mv_from_f64(mp->arena, 0.0);
            bool has2 = false;
            if (mp_match_char(mp, ',')) { a2 = mp_expr(mp); has2 = true; }
            mp_match_char(mp, ')');
            if (strcmp(id, "sqrt") == 0) return mp_eval_pow(mp, a1, mv_from_f64(mp->arena, 0.5));
            if (strcmp(id, "abs") == 0) {
                if (a1.is_exact) { if (a1.rat.num.sign < 0) a1.rat.num.sign = 1; return mv_from_rat(mp->arena, a1.rat); }
                return mv_from_f64(mp->arena, fabs(a1.fval));
            }
            if (strcmp(id, "floor") == 0) return mv_from_f64(mp->arena, floor(a1.fval));
            if (strcmp(id, "ceil") == 0) return mv_from_f64(mp->arena, ceil(a1.fval));
            if (strcmp(id, "sin") == 0) return mv_from_f64(mp->arena, sin(a1.fval));
            if (strcmp(id, "cos") == 0) return mv_from_f64(mp->arena, cos(a1.fval));
            if (strcmp(id, "tan") == 0) return mv_from_f64(mp->arena, tan(a1.fval));
            if (strcmp(id, "ln") == 0 || strcmp(id, "log") == 0) return mv_from_f64(mp->arena, log(a1.fval));
            if (strcmp(id, "exp") == 0) return mv_from_f64(mp->arena, exp(a1.fval));
            if (has2 && (strcmp(id, "comb") == 0 || strcmp(id, "nCr") == 0)) {
                int64_t n = (int64_t)llround(a1.fval), k = (int64_t)llround(a2.fval);
                if (n >= 0 && k >= 0 && k <= n && n <= 2000) {
                    if (k > n - k) k = n - k;
                    VexBigInt num, den, t, q;
                    vex_bi_from_i64(mp->arena, &num, 1);
                    for (int64_t i = 1; i <= k; i++) {
                        vex_bi_from_i64(mp->arena, &t, n - k + i);
                        VexBigInt prod; vex_bi_mul(mp->arena, &prod, &num, &t);
                        vex_bi_from_i64(mp->arena, &den, i);
                        vex_bi_divmod(mp->arena, &q, NULL, &prod, &den);
                        num = q;
                    }
                    VexRat r; r.num = num; vex_bi_from_i64(mp->arena, &r.den, 1);
                    return mv_from_rat(mp->arena, r);
                }
            }
            if (has2 && strcmp(id, "gcd") == 0 && a1.is_exact && a2.is_exact) {
                VexBigInt g; vex_bi_gcd(mp->arena, &g, &a1.rat.num, &a2.rat.num);
                VexRat r; r.num = g; vex_bi_from_i64(mp->arena, &r.den, 1);
                return mv_from_rat(mp->arena, r);
            }
            if (has2 && strcmp(id, "min") == 0) return (a1.fval < a2.fval) ? a1 : a2;
            if (has2 && strcmp(id, "max") == 0) return (a1.fval > a2.fval) ? a1 : a2;
            if (has2 && strcmp(id, "pow") == 0) return mp_eval_pow(mp, a1, a2);
        }

        if (strcmp(id, "pi") == 0) return mv_from_f64(mp->arena, M_PI);
        if (strcmp(id, "e") == 0) {
            /* Check if 'e' is bound as a variable first */
            for (int vi = 0; vi < mp->nvars; vi++) {
                if (strcmp(mp->vars[vi].name, "e") == 0) {
                    return mp->vars[vi].is_exact ? mv_from_rat(mp->arena, mp->vars[vi].rval) : mv_from_f64(mp->arena, mp->vars[vi].fval);
                }
            }
            return mv_from_f64(mp->arena, M_E);
        }
        /* Multi-letter implicit multiplication like "2xy" -> split single-letter vars if whole id not bound */
        for (int vi = 0; vi < mp->nvars; vi++) {
            if (strcmp(mp->vars[vi].name, id) == 0) {
                return mp->vars[vi].is_exact ? mv_from_rat(mp->arena, mp->vars[vi].rval) : mv_from_f64(mp->arena, mp->vars[vi].fval);
            }
        }
        if (ilen > 1) {
            /* Rewind after first letter for implicit product like x y */
            mp->pos = st + 1;
            char ch1[2] = { id[0], '\0' };
            for (int vi = 0; vi < mp->nvars; vi++) {
                if (strcmp(mp->vars[vi].name, ch1) == 0) {
                    return mp->vars[vi].is_exact ? mv_from_rat(mp->arena, mp->vars[vi].rval) : mv_from_f64(mp->arena, mp->vars[vi].fval);
                }
            }
        }
        mp->had_err = true;
        snprintf(mp->err, mp->err_cap, "unbound symbol '%s'", id);
        return mv_from_f64(mp->arena, 0.0);
    }

    mp->had_err = true;
    snprintf(mp->err, mp->err_cap, "unexpected char '%c'", c);
    return mv_from_f64(mp->arena, 0.0);
}

static MathVal mp_braced_or_atom(MathParser *mp) {
    mp_skip_ws(mp);
    if (mp->pos < mp->len && mp->s[mp->pos] == '{') {
        mp->pos++;
        MathVal v = mp_expr(mp);
        mp_match_char(mp, '}');
        return v;
    }
    if (mp->pos < mp->len && mp->s[mp->pos] == '(') {
        mp->pos++;
        MathVal v = mp_expr(mp);
        mp_match_char(mp, ')');
        return v;
    }
    return mp_primary(mp);
}

static MathVal mp_postfix(MathParser *mp) {
    MathVal v = mp_primary(mp);
    while (!mp->had_err) {
        mp_skip_ws(mp);
        if (mp->pos < mp->len && mp->s[mp->pos] == '!') {
            mp->pos++;
            int64_t n = 0;
            if (v.is_exact && rat_to_i64(&v.rat, &n) && n >= 0 && n <= 1000) {
                VexBigInt f, t;
                vex_bi_from_i64(mp->arena, &f, 1);
                for (int64_t i = 2; i <= n; i++) {
                    vex_bi_from_i64(mp->arena, &t, i);
                    VexBigInt prod; vex_bi_mul(mp->arena, &prod, &f, &t);
                    f = prod;
                }
                VexRat r; r.num = f; vex_bi_from_i64(mp->arena, &r.den, 1);
                v = mv_from_rat(mp->arena, r);
            } else {
                v = mv_from_f64(mp->arena, tgamma(v.fval + 1.0));
            }
        } else if (mp->pos < mp->len && mp->s[mp->pos] == '%') {
            mp->pos++;
            VexRat h; vex_rat_from_i64(mp->arena, &h, 1, 100);
            v = mp_eval_mul(mp->arena, v, mv_from_rat(mp->arena, h));
        } else if (mp->pos + 1 < mp->len && mp->s[mp->pos] == '\\' && mp->s[mp->pos + 1] == '%') {
            mp->pos += 2;
            VexRat h; vex_rat_from_i64(mp->arena, &h, 1, 100);
            v = mp_eval_mul(mp->arena, v, mv_from_rat(mp->arena, h));
        } else {
            break;
        }
    }
    return v;
}

static MathVal mp_power(MathParser *mp) {
    MathVal base = mp_postfix(mp);
    mp_skip_ws(mp);
    if (mp->pos < mp->len && (mp->s[mp->pos] == '^' || (mp->pos + 1 < mp->len && mp->s[mp->pos] == '*' && mp->s[mp->pos + 1] == '*'))) {
        if (mp->s[mp->pos] == '^') mp->pos++;
        else mp->pos += 2;
        mp_skip_ws(mp);
        MathVal expv = (mp->pos < mp->len && (mp->s[mp->pos] == '+' || mp->s[mp->pos] == '-'))
                     ? (mp->s[mp->pos] == '-' ? (mp->pos++, mp_eval_mul(mp->arena, mv_from_rat(mp->arena, (VexRat){{ -1, 1, 1, (uint32_t[]){1}}, {1, 1, 1, (uint32_t[]){1}}}), mp_power(mp))) : (mp->pos++, mp_power(mp)))
                     : mp_power(mp);
        return mp_eval_pow(mp, base, expv);
    }
    return base;
}

static MathVal mp_unary(MathParser *mp) {
    mp_skip_ws(mp);
    if (mp->pos < mp->len && mp->s[mp->pos] == '-') {
        mp->pos++;
        MathVal v = mp_unary(mp);
        if (v.is_exact) {
            if (v.rat.num.sign != 0) v.rat.num.sign = -v.rat.num.sign;
            return mv_from_rat(mp->arena, v.rat);
        }
        return mv_from_f64(mp->arena, -v.fval);
    }
    if (mp->pos < mp->len && mp->s[mp->pos] == '+') {
        mp->pos++;
        return mp_unary(mp);
    }
    return mp_power(mp);
}

static bool starts_implicit_mul(MathParser *mp) {
    mp_skip_ws(mp);
    if (mp->pos >= mp->len) return false;
    char c = mp->s[mp->pos];
    if (c == '(' || c == '[' || isalpha((unsigned char)c)) return true;
    if (c == '\\') {
        /* Avoid treating \cdot, \times, \div, \rfloor, \rceil, \bmod, \pmod as implicit mul */
        if (mp->pos + 5 <= mp->len && memcmp(mp->s + mp->pos, "\\cdot", 5) == 0) return false;
        if (mp->pos + 6 <= mp->len && memcmp(mp->s + mp->pos, "\\times", 6) == 0) return false;
        if (mp->pos + 4 <= mp->len && memcmp(mp->s + mp->pos, "\\div", 4) == 0) return false;
        if (mp->pos + 7 <= mp->len && memcmp(mp->s + mp->pos, "\\rfloor", 7) == 0) return false;
        if (mp->pos + 6 <= mp->len && memcmp(mp->s + mp->pos, "\\rceil", 6) == 0) return false;
        if (mp->pos + 5 <= mp->len && memcmp(mp->s + mp->pos, "\\bmod", 5) == 0) return false;
        if (mp->pos + 5 <= mp->len && memcmp(mp->s + mp->pos, "\\pmod", 5) == 0) return false;
        return true;
    }
    return false;
}

static MathVal mp_mul(MathParser *mp) {
    MathVal v = mp_unary(mp);
    while (!mp->had_err) {
        mp_skip_ws(mp);
        if (mp->pos >= mp->len) break;
        if (mp->s[mp->pos] == '*' && !(mp->pos + 1 < mp->len && mp->s[mp->pos + 1] == '*')) {
            mp->pos++;
            v = mp_eval_mul(mp->arena, v, mp_unary(mp));
        } else if (mp->s[mp->pos] == '/') {
            mp->pos++;
            v = mp_eval_div(mp, v, mp_unary(mp));
        } else if (mp->pos + 5 <= mp->len && memcmp(mp->s + mp->pos, "\\cdot", 5) == 0) {
            mp->pos += 5;
            v = mp_eval_mul(mp->arena, v, mp_unary(mp));
        } else if (mp->pos + 6 <= mp->len && memcmp(mp->s + mp->pos, "\\times", 6) == 0) {
            mp->pos += 6;
            v = mp_eval_mul(mp->arena, v, mp_unary(mp));
        } else if (mp->pos + 4 <= mp->len && memcmp(mp->s + mp->pos, "\\div", 4) == 0) {
            mp->pos += 4;
            v = mp_eval_div(mp, v, mp_unary(mp));
        } else if (starts_implicit_mul(mp)) {
            v = mp_eval_mul(mp->arena, v, mp_unary(mp));
        } else {
            break;
        }
    }
    return v;
}

static MathVal mp_expr(MathParser *mp) {
    MathVal v = mp_mul(mp);
    while (!mp->had_err) {
        mp_skip_ws(mp);
        if (mp->pos >= mp->len) break;
        if (mp->s[mp->pos] == '+') {
            mp->pos++;
            v = mp_eval_bin_add(mp->arena, v, mp_mul(mp), false);
        } else if (mp->s[mp->pos] == '-') {
            mp->pos++;
            v = mp_eval_bin_add(mp->arena, v, mp_mul(mp), true);
        } else {
            break;
        }
    }
    return v;
}

static const char *extract_boxed_or_clean(VexArena *a, const char *raw) {
    if (!raw) return vex_arena_strdup(a, "", 0);
    size_t len = strlen(raw);
    /* Find last \boxed{...} */
    const char *last_box = NULL;
    for (size_t i = 0; i + 7 <= len; i++) {
        if (memcmp(raw + i, "\\boxed{", 7) == 0) last_box = raw + i + 7;
    }
    if (last_box) {
        int d = 1;
        size_t j = 0;
        while (last_box[j] && d > 0) {
            if (last_box[j] == '{') d++;
            else if (last_box[j] == '}') d--;
            if (d > 0) j++;
        }
        raw = vex_arena_strdup(a, last_box, j);
        len = strlen(raw);
    }

    /* Strip outer $$, $, \( \), \[ \], whitespace, and thousands commas like 1,000 */
    char *clean = (char *)vex_arena_alloc(a, len + 1, 1);
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        if (raw[i] == '$') continue;
        if (raw[i] == '\\' && i + 1 < len && (raw[i+1] == '(' || raw[i+1] == ')' || raw[i+1] == '[' || raw[i+1] == ']')) {
            i++; continue;
        }
        /* Strip thousands comma between digits if followed by 3 digits and not another digit */
        if (raw[i] == ',' && i > 0 && isdigit((unsigned char)raw[i - 1]) &&
            i + 3 < len && isdigit((unsigned char)raw[i + 1]) && isdigit((unsigned char)raw[i + 2]) &&
            isdigit((unsigned char)raw[i + 3]) && (i + 4 >= len || !isdigit((unsigned char)raw[i + 4]))) {
            continue;
        }
        clean[out++] = raw[i];
    }
    while (out > 0 && (isspace((unsigned char)clean[out - 1]) || clean[out - 1] == '.')) out--;
    size_t start = 0;
    while (start < out && isspace((unsigned char)clean[start])) start++;
    clean[out] = '\0';

    /* If "x = val" and only 1 '=' near start with simple lhs var, extract rhs */
    char *res = clean + start;
    char *eq = strchr(res, '=');
    if (eq && !strchr(eq + 1, '=')) {
        /* Check if LHS is just a short variable name (<= 16 chars, no operators) */
        bool simple_lhs = true;
        for (char *q = res; q < eq; q++) {
            if (!isalnum((unsigned char)*q) && !isspace((unsigned char)*q) && *q != '_') { simple_lhs = false; break; }
        }
        if (simple_lhs) {
            char *rhs = eq + 1;
            while (*rhs && isspace((unsigned char)*rhs)) rhs++;
            return rhs;
        }
    }
    return res;
}

static bool eval_with_vars(VexArena *a, const char *expr, MathVar *vars, int nvars, MathVal *out, char *err, size_t err_cap) {
    MathVar local_vars[32];
    int nloc = (nvars > 32) ? 32 : nvars;
    for (int i = 0; i < nloc; i++) local_vars[i] = vars[i];
    MathParser mp = {0};
    mp.arena = a;
    mp.s = expr;
    mp.len = strlen(expr);
    mp.pos = 0;
    mp.vars = local_vars;
    mp.nvars = nloc;
    mp.err = err;
    mp.err_cap = err_cap;
    *out = mp_expr(&mp);
    mp_skip_ws(&mp);
    if (!mp.had_err && mp.pos < mp.len) {
        mp.had_err = true;
        snprintf(err, err_cap, "unexpected trailing token '%s'", mp.s + mp.pos);
    }
    return !mp.had_err;
}

bool vex_math_eval_exact(VexArena *a, const char *expr, VexRat *out_rat, double *out_f64, bool *is_exact, char *err, size_t err_cap) {
    const char *clean = extract_boxed_or_clean(a, expr);
    MathVal mv;
    if (!eval_with_vars(a, clean, NULL, 0, &mv, err, err_cap)) return false;
    if (out_rat) *out_rat = mv.rat;
    if (out_f64) *out_f64 = mv.fval;
    if (is_exact) *is_exact = mv.is_exact;
    return true;
}

static bool approx_eq(double a, double b) {
    if (isnan(a) || isnan(b)) return false;
    if (isinf(a) && isinf(b)) return (a > 0) == (b > 0);
    double diff = fabs(a - b);
    double scale = fmax(1.0, fmax(fabs(a), fabs(b)));
    return diff <= 1e-9 * scale;
}

static bool check_single_math_equiv(VexArena *a, const char *p_str, const char *t_str, char *p_norm, char *t_norm, char *reason, size_t rcap) {
    char err1[128] = {0}, err2[128] = {0};
    MathVal pv, tv;
    bool ok1 = eval_with_vars(a, p_str, NULL, 0, &pv, err1, sizeof(err1));
    bool ok2 = eval_with_vars(a, t_str, NULL, 0, &tv, err2, sizeof(err2));

    if (ok1 && ok2) {
        if (pv.is_exact) snprintf(p_norm, 256, "%s", vex_rat_to_str(a, &pv.rat));
        else snprintf(p_norm, 256, "%.12g", pv.fval);
        if (tv.is_exact) snprintf(t_norm, 256, "%s", vex_rat_to_str(a, &tv.rat));
        else snprintf(t_norm, 256, "%.12g", tv.fval);

        if (pv.is_exact && tv.is_exact) {
            bool eq = (vex_rat_cmp(a, &pv.rat, &tv.rat) == 0);
            snprintf(reason, rcap, eq ? "exact_rational_match" : "exact_rational_mismatch");
            return eq;
        }
        bool eq = approx_eq(pv.fval, tv.fval);
        snprintf(reason, rcap, eq ? "numeric_match" : "numeric_mismatch");
        return eq;
    }

    /* Try symbolic multi-point evaluation for free variables (x, y, z, n, k, a, b, c, t) */
    const char *vnames[] = {"x", "y", "z", "n", "k", "a", "b", "c", "t", "m"};
    static const double pts[5][10] = {
        {2.17, 3.31, 1.73, 5.0, 2.0, 1.41, 2.71, 3.14, 0.61, 4.0},
        {-1.83, 2.47, 0.89, 7.0, 3.0, -2.11, 1.37, 0.53, 1.91, 6.0},
        {4.19, -0.77, 3.11, 11.0, 5.0, 3.73, -1.29, 2.23, -0.43, 8.0},
        {0.57, 1.93, -2.31, 13.0, 4.0, 0.83, 4.11, -1.67, 2.89, 5.0},
        {3.61, 4.09, 1.19, 9.0, 2.0, -0.97, 2.51, 1.77, 3.47, 7.0}
    };
    int valid_pts = 0;
    for (int p_idx = 0; p_idx < 5; p_idx++) {
        MathVar vars[10];
        for (int vi = 0; vi < 10; vi++) {
            vars[vi].name = vnames[vi];
            vars[vi].fval = pts[p_idx][vi];
            vars[vi].is_exact = false;
            vex_rat_from_i64(a, &vars[vi].rval, 0, 1);
        }
        MathVal v1, v2;
        if (eval_with_vars(a, p_str, vars, 10, &v1, err1, sizeof(err1)) &&
            eval_with_vars(a, t_str, vars, 10, &v2, err2, sizeof(err2))) {
            if (!approx_eq(v1.fval, v2.fval)) {
                snprintf(reason, rcap, "symbolic_probe_mismatch");
                snprintf(p_norm, 256, "%s", p_str);
                snprintf(t_norm, 256, "%s", t_str);
                return false;
            }
            valid_pts++;
        }
    }
    if (valid_pts >= 3) {
        snprintf(reason, rcap, "symbolic_multipoint_match");
        snprintf(p_norm, 256, "%s", p_str);
        snprintf(t_norm, 256, "%s", t_str);
        return true;
    }

    /* Fallback normalized string match */
    snprintf(p_norm, 256, "%s", p_str);
    snprintf(t_norm, 256, "%s", t_str);
    bool str_eq = (strcmp(p_str, t_str) == 0);
    snprintf(reason, rcap, str_eq ? "string_match" : "parse_failed");
    return str_eq;
}

static int split_top_commas(VexArena *a, const char *s, const char **parts, int max_parts) {
    int count = 0;
    size_t len = strlen(s);
    int d = 0;
    size_t st = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || (s[i] == ',' && d == 0)) {
            if (count < max_parts) {
                size_t ps = st, pe = i;
                while (ps < pe && isspace((unsigned char)s[ps])) ps++;
                while (pe > ps && isspace((unsigned char)s[pe - 1])) pe--;
                parts[count++] = vex_arena_strdup(a, s + ps, pe - ps);
            }
            st = i + 1;
        } else if (s[i] == '(' || s[i] == '[' || s[i] == '{') d++;
        else if (s[i] == ')' || s[i] == ']' || s[i] == '}') { if (d > 0) d--; }
    }
    return count;
}

void vex_rlvr_verify_math(VexArena *a, const char *pred, const char *truth, bool order_insensitive, VexMathVerifyResult *out) {
    memset(out, 0, sizeof(*out));
    const char *p_clean = extract_boxed_or_clean(a, pred);
    const char *t_clean = extract_boxed_or_clean(a, truth);

    const char *pp[32], *tp[32];
    int np = split_top_commas(a, p_clean, pp, 32);
    int nt = split_top_commas(a, t_clean, tp, 32);

    if (np > 1 || nt > 1) {
        snprintf(out->pred_norm, sizeof(out->pred_norm), "%s", p_clean);
        snprintf(out->truth_norm, sizeof(out->truth_norm), "%s", t_clean);
        if (np != nt) {
            out->equivalent = false; out->score = 0.0;
            snprintf(out->reason, sizeof(out->reason), "tuple_length_mismatch");
            return;
        }
        bool used[32] = {false};
        for (int i = 0; i < nt; i++) {
            bool matched = false;
            char pn[256], tn[256], rsn[128];
            if (!order_insensitive) {
                matched = check_single_math_equiv(a, pp[i], tp[i], pn, tn, rsn, sizeof(rsn));
            } else {
                for (int j = 0; j < np; j++) {
                    if (!used[j] && check_single_math_equiv(a, pp[j], tp[i], pn, tn, rsn, sizeof(rsn))) {
                        used[j] = true; matched = true; break;
                    }
                }
            }
            if (!matched) {
                out->equivalent = false; out->score = 0.0;
                snprintf(out->reason, sizeof(out->reason), "tuple_element_mismatch");
                return;
            }
        }
        out->equivalent = true; out->parsed_ok = true; out->score = 1.0;
        snprintf(out->reason, sizeof(out->reason), "tuple_match");
        return;
    }

    out->equivalent = check_single_math_equiv(a, p_clean, t_clean, out->pred_norm, out->truth_norm, out->reason, sizeof(out->reason));
    out->parsed_ok = (strcmp(out->reason, "parse_failed") != 0);
    out->score = out->equivalent ? 1.0 : 0.0;
}
