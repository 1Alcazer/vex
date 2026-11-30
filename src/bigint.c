#include "vex.h"
#include <string.h>
#include <stdio.h>

static void bi_alloc_limbs(VexArena *a, VexBigInt *x, uint32_t cap) {
    if (cap == 0) cap = 4;
    x->limbs = (uint32_t *)vex_arena_alloc(a, (size_t)cap * sizeof(uint32_t), 4);
    x->cap = x->limbs ? cap : 0;
    x->len = 0;
}

static void bi_ensure(VexArena *a, VexBigInt *x, uint32_t cap) {
    if (cap <= x->cap) return;
    uint32_t ncap = x->cap ? x->cap * 2 : 8;
    while (ncap < cap) ncap *= 2;
    uint32_t *nl = (uint32_t *)vex_arena_alloc(a, (size_t)ncap * sizeof(uint32_t), 4);
    if (nl && x->limbs && x->len > 0) {
        memcpy(nl, x->limbs, x->len * sizeof(uint32_t));
    }
    x->limbs = nl;
    x->cap = nl ? ncap : 0;
}

static void bi_trim(VexBigInt *x) {
    while (x->len > 0 && x->limbs[x->len - 1] == 0) {
        x->len--;
    }
    if (x->len == 0) x->sign = 0;
}

static void bi_copy(VexArena *a, VexBigInt *dst, const VexBigInt *src) {
    dst->sign = src->sign;
    bi_alloc_limbs(a, dst, src->len ? src->len : 4);
    dst->len = src->len;
    if (src->len > 0 && dst->limbs) {
        memcpy(dst->limbs, src->limbs, src->len * sizeof(uint32_t));
    }
}

void vex_bi_from_i64(VexArena *a, VexBigInt *out, int64_t v) {
    bi_alloc_limbs(a, out, 4);
    if (v == 0) {
        out->sign = 0;
        out->len = 0;
        return;
    }
    uint64_t mag;
    if (v < 0) {
        out->sign = -1;
        mag = (uint64_t)(-(v + 1)) + 1ULL;
    } else {
        out->sign = 1;
        mag = (uint64_t)v;
    }
    out->limbs[0] = (uint32_t)(mag & 0xFFFFFFFFULL);
    uint32_t hi = (uint32_t)(mag >> 32);
    if (hi) {
        out->limbs[1] = hi;
        out->len = 2;
    } else {
        out->len = 1;
    }
}

static int bi_cmp_abs(const VexBigInt *a, const VexBigInt *b) {
    if (a->len != b->len) return (a->len < b->len) ? -1 : 1;
    for (uint32_t i = a->len; i > 0; i--) {
        uint32_t av = a->limbs[i - 1], bv = b->limbs[i - 1];
        if (av != bv) return (av < bv) ? -1 : 1;
    }
    return 0;
}

int vex_bi_cmp(const VexBigInt *a, const VexBigInt *b) {
    if (a->sign != b->sign) return (a->sign < b->sign) ? -1 : 1;
    if (a->sign == 0) return 0;
    int c = bi_cmp_abs(a, b);
    return (a->sign > 0) ? c : -c;
}

static void bi_add_abs(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y) {
    uint32_t n = (x->len > y->len) ? x->len : y->len;
    bi_alloc_limbs(a, out, n + 1);
    uint64_t carry = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t sum = carry;
        if (i < x->len) sum += x->limbs[i];
        if (i < y->len) sum += y->limbs[i];
        out->limbs[i] = (uint32_t)(sum & 0xFFFFFFFFULL);
        carry = sum >> 32;
    }
    out->len = n;
    if (carry) {
        out->limbs[n] = (uint32_t)carry;
        out->len = n + 1;
    }
    bi_trim(out);
}

/* Assumes |x| >= |y| */
static void bi_sub_abs(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y) {
    bi_alloc_limbs(a, out, x->len ? x->len : 4);
    int64_t borrow = 0;
    for (uint32_t i = 0; i < x->len; i++) {
        int64_t diff = (int64_t)x->limbs[i] - borrow - (i < y->len ? (int64_t)y->limbs[i] : 0);
        if (diff < 0) {
            diff += (1LL << 32);
            borrow = 1;
        } else {
            borrow = 0;
        }
        out->limbs[i] = (uint32_t)diff;
    }
    out->len = x->len;
    bi_trim(out);
}

void vex_bi_add(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y) {
    if (x->sign == 0) { bi_copy(a, out, y); return; }
    if (y->sign == 0) { bi_copy(a, out, x); return; }
    if (x->sign == y->sign) {
        bi_add_abs(a, out, x, y);
        if (out->len > 0) out->sign = x->sign;
        return;
    }
    int c = bi_cmp_abs(x, y);
    if (c == 0) {
        vex_bi_from_i64(a, out, 0);
    } else if (c > 0) {
        bi_sub_abs(a, out, x, y);
        out->sign = x->sign;
    } else {
        bi_sub_abs(a, out, y, x);
        out->sign = y->sign;
    }
    bi_trim(out);
}

void vex_bi_sub(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y) {
    VexBigInt ny = *y;
    ny.sign = -y->sign;
    vex_bi_add(a, out, x, &ny);
}

void vex_bi_mul(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y) {
    if (x->sign == 0 || y->sign == 0) {
        vex_bi_from_i64(a, out, 0);
        return;
    }
    uint32_t n = x->len + y->len;
    bi_alloc_limbs(a, out, n);
    out->len = n;
    for (uint32_t i = 0; i < x->len; i++) {
        uint64_t carry = 0;
        uint64_t xi = x->limbs[i];
        for (uint32_t j = 0; j < y->len; j++) {
            uint64_t cur = (uint64_t)out->limbs[i + j] + xi * (uint64_t)y->limbs[j] + carry;
            out->limbs[i + j] = (uint32_t)(cur & 0xFFFFFFFFULL);
            carry = cur >> 32;
        }
        out->limbs[i + y->len] += (uint32_t)carry;
    }
    out->sign = x->sign * y->sign;
    bi_trim(out);
}

static void bi_mul_u32_add(VexArena *a, VexBigInt *x, uint32_t m, uint32_t add_val) {
    if (x->sign == 0) {
        vex_bi_from_i64(a, x, (int64_t)add_val);
        return;
    }
    bi_ensure(a, x, x->len + 1);
    uint64_t carry = add_val;
    for (uint32_t i = 0; i < x->len; i++) {
        uint64_t v = (uint64_t)x->limbs[i] * m + carry;
        x->limbs[i] = (uint32_t)(v & 0xFFFFFFFFULL);
        carry = v >> 32;
    }
    if (carry) {
        x->limbs[x->len++] = (uint32_t)carry;
    }
    bi_trim(x);
}

bool vex_bi_from_str(VexArena *a, VexBigInt *out, const char *s, size_t len) {
    if (!s || len == 0) return false;
    size_t i = 0;
    int sign = 1;
    if (s[i] == '-') { sign = -1; i++; }
    else if (s[i] == '+') { i++; }
    if (i >= len) return false;

    vex_bi_from_i64(a, out, 0);
    bool any = false;
    for (; i < len; i++) {
        char c = s[i];
        if (c == '_') continue;
        if (c < '0' || c > '9') return false;
        any = true;
        if (out->sign == 0) {
            if (c != '0') vex_bi_from_i64(a, out, c - '0');
        } else {
            bi_mul_u32_add(a, out, 10u, (uint32_t)(c - '0'));
        }
    }
    if (!any) return false;
    if (out->sign != 0) out->sign = sign;
    return true;
}

static void bi_shl1_add_bit(VexArena *a, VexBigInt *x, uint32_t bit) {
    if (x->sign == 0) {
        if (bit) vex_bi_from_i64(a, x, 1);
        return;
    }
    bi_ensure(a, x, x->len + 1);
    uint32_t carry = bit;
    for (uint32_t i = 0; i < x->len; i++) {
        uint32_t nc = (x->limbs[i] >> 31) & 1u;
        x->limbs[i] = (x->limbs[i] << 1) | carry;
        carry = nc;
    }
    if (carry) x->limbs[x->len++] = carry;
}

static void bi_set_bit(VexArena *a, VexBigInt *x, uint32_t bit_idx) {
    uint32_t word = bit_idx >> 5;
    uint32_t off = bit_idx & 31u;
    bi_ensure(a, x, word + 1);
    while (x->len <= word) x->limbs[x->len++] = 0;
    x->limbs[word] |= (1u << off);
    x->sign = 1;
}

bool vex_bi_divmod(VexArena *a, VexBigInt *q_out, VexBigInt *r_out, const VexBigInt *x, const VexBigInt *y) {
    if (y->sign == 0) return false;
    if (x->sign == 0) {
        if (q_out) vex_bi_from_i64(a, q_out, 0);
        if (r_out) vex_bi_from_i64(a, r_out, 0);
        return true;
    }
    int c = bi_cmp_abs(x, y);
    if (c < 0) {
        if (q_out) vex_bi_from_i64(a, q_out, 0);
        if (r_out) bi_copy(a, r_out, x);
        return true;
    }
    /* Fast path for single-limb divisor */
    if (y->len == 1) {
        uint32_t d = y->limbs[0];
        VexBigInt q;
        bi_alloc_limbs(a, &q, x->len);
        q.len = x->len;
        uint64_t rem = 0;
        for (uint32_t i = x->len; i > 0; i--) {
            uint64_t cur = (rem << 32) | x->limbs[i - 1];
            q.limbs[i - 1] = (uint32_t)(cur / d);
            rem = cur % d;
        }
        q.sign = x->sign * y->sign;
        bi_trim(&q);
        if (q_out) *q_out = q;
        if (r_out) {
            vex_bi_from_i64(a, r_out, (int64_t)rem);
            if (r_out->sign != 0) r_out->sign = x->sign;
        }
        return true;
    }

    /* Binary long division on magnitudes */
    VexBigInt q, r, abs_y;
    vex_bi_from_i64(a, &q, 0);
    vex_bi_from_i64(a, &r, 0);
    bi_copy(a, &abs_y, y);
    abs_y.sign = 1;

    uint32_t total_bits = x->len * 32;
    for (uint32_t bi = total_bits; bi > 0; bi--) {
        uint32_t idx = bi - 1;
        uint32_t bit = (x->limbs[idx >> 5] >> (idx & 31u)) & 1u;
        bi_shl1_add_bit(a, &r, bit);
        if (r.sign != 0 && bi_cmp_abs(&r, &abs_y) >= 0) {
            VexBigInt nr;
            bi_sub_abs(a, &nr, &r, &abs_y);
            nr.sign = (nr.len > 0) ? 1 : 0;
            r = nr;
            bi_set_bit(a, &q, idx);
        }
    }
    if (q.len > 0) q.sign = x->sign * y->sign;
    if (r.len > 0) r.sign = x->sign;
    bi_trim(&q);
    bi_trim(&r);
    if (q_out) *q_out = q;
    if (r_out) *r_out = r;
    return true;
}

void vex_bi_gcd(VexArena *a, VexBigInt *out, const VexBigInt *x, const VexBigInt *y) {
    VexBigInt u, v;
    bi_copy(a, &u, x); u.sign = (u.len > 0) ? 1 : 0;
    bi_copy(a, &v, y); v.sign = (v.len > 0) ? 1 : 0;
    while (v.sign != 0) {
        VexBigInt r;
        vex_bi_divmod(a, NULL, &r, &u, &v);
        r.sign = (r.len > 0) ? 1 : 0;
        u = v;
        v = r;
    }
    *out = u;
}

void vex_bi_pow(VexArena *a, VexBigInt *out, const VexBigInt *base, uint64_t exp) {
    VexBigInt res, b;
    vex_bi_from_i64(a, &res, 1);
    bi_copy(a, &b, base);
    while (exp > 0) {
        if (exp & 1ULL) {
            VexBigInt tmp;
            vex_bi_mul(a, &tmp, &res, &b);
            res = tmp;
        }
        exp >>= 1;
        if (exp > 0) {
            VexBigInt tmp;
            vex_bi_mul(a, &tmp, &b, &b);
            b = tmp;
        }
    }
    *out = res;
}

char *vex_bi_to_str(VexArena *a, const VexBigInt *x) {
    if (x->sign == 0 || x->len == 0) return vex_arena_strdup(a, "0", 1);
    /* Fast path for small <= 64 bit */
    if (x->len <= 2) {
        uint64_t mag = x->limbs[0];
        if (x->len == 2) mag |= ((uint64_t)x->limbs[1] << 32);
        char buf[32];
        int pos = 0;
        if (x->sign < 0) buf[pos++] = '-';
        char rev[24];
        int rlen = 0;
        while (mag > 0) { rev[rlen++] = (char)('0' + (mag % 10)); mag /= 10; }
        for (int i = rlen - 1; i >= 0; i--) buf[pos++] = rev[i];
        return vex_arena_strdup(a, buf, (size_t)pos);
    }

    /* Repeated division by 10^9 */
    VexBigInt tmp;
    bi_copy(a, &tmp, x);
    tmp.sign = 1;

    uint32_t max_chunks = tmp.len * 2 + 4;
    uint32_t *chunks = (uint32_t *)vex_arena_alloc(a, max_chunks * sizeof(uint32_t), 4);
    uint32_t nchunks = 0;

    while (tmp.sign != 0) {
        uint64_t rem = 0;
        for (uint32_t i = tmp.len; i > 0; i--) {
            uint64_t cur = (rem << 32) | tmp.limbs[i - 1];
            tmp.limbs[i - 1] = (uint32_t)(cur / 1000000000ULL);
            rem = cur % 1000000000ULL;
        }
        bi_trim(&tmp);
        chunks[nchunks++] = (uint32_t)rem;
    }

    size_t max_len = (size_t)nchunks * 9 + 4;
    char *str = (char *)vex_arena_alloc(a, max_len, 1);
    size_t pos = 0;
    if (x->sign < 0) str[pos++] = '-';
    pos += (size_t)snprintf(str + pos, max_len - pos, "%u", chunks[nchunks - 1]);
    for (uint32_t i = nchunks - 1; i > 0; i--) {
        pos += (size_t)snprintf(str + pos, max_len - pos, "%09u", chunks[i - 1]);
    }
    str[pos] = '\0';
    return str;
}

/* Exact Rational */
void vex_rat_from_i64(VexArena *a, VexRat *out, int64_t num, int64_t den) {
    vex_bi_from_i64(a, &out->num, num);
    vex_bi_from_i64(a, &out->den, den);
    vex_rat_norm(a, out);
}

void vex_rat_norm(VexArena *a, VexRat *r) {
    if (r->den.sign == 0) {
        vex_bi_from_i64(a, &r->den, 1);
        return;
    }
    if (r->num.sign == 0) {
        vex_bi_from_i64(a, &r->den, 1);
        return;
    }
    if (r->den.sign < 0) {
        r->den.sign = 1;
        r->num.sign = -r->num.sign;
    }
    if (r->den.len == 1 && r->den.limbs[0] == 1) return;
    VexBigInt g;
    vex_bi_gcd(a, &g, &r->num, &r->den);
    if (!(g.len == 1 && g.limbs[0] == 1)) {
        VexBigInt nq, dq;
        vex_bi_divmod(a, &nq, NULL, &r->num, &g);
        vex_bi_divmod(a, &dq, NULL, &r->den, &g);
        r->num = nq;
        r->den = dq;
    }
}

void vex_rat_add(VexArena *a, VexRat *out, const VexRat *x, const VexRat *y) {
    VexBigInt ad, bc, num, den;
    vex_bi_mul(a, &ad, &x->num, &y->den);
    vex_bi_mul(a, &bc, &y->num, &x->den);
    vex_bi_add(a, &num, &ad, &bc);
    vex_bi_mul(a, &den, &x->den, &y->den);
    out->num = num;
    out->den = den;
    vex_rat_norm(a, out);
}

void vex_rat_sub(VexArena *a, VexRat *out, const VexRat *x, const VexRat *y) {
    VexBigInt ad, bc, num, den;
    vex_bi_mul(a, &ad, &x->num, &y->den);
    vex_bi_mul(a, &bc, &y->num, &x->den);
    vex_bi_sub(a, &num, &ad, &bc);
    vex_bi_mul(a, &den, &x->den, &y->den);
    out->num = num;
    out->den = den;
    vex_rat_norm(a, out);
}

void vex_rat_mul(VexArena *a, VexRat *out, const VexRat *x, const VexRat *y) {
    vex_bi_mul(a, &out->num, &x->num, &y->num);
    vex_bi_mul(a, &out->den, &x->den, &y->den);
    vex_rat_norm(a, out);
}

bool vex_rat_div(VexArena *a, VexRat *out, const VexRat *x, const VexRat *y) {
    if (y->num.sign == 0) return false;
    vex_bi_mul(a, &out->num, &x->num, &y->den);
    vex_bi_mul(a, &out->den, &x->den, &y->num);
    vex_rat_norm(a, out);
    return true;
}

bool vex_rat_pow(VexArena *a, VexRat *out, const VexRat *x, int64_t exp) {
    if (exp == 0) {
        vex_rat_from_i64(a, out, 1, 1);
        return true;
    }
    if (exp < 0) {
        if (x->num.sign == 0) return false;
        VexRat inv = { x->den, x->num };
        vex_rat_norm(a, &inv);
        vex_bi_pow(a, &out->num, &inv.num, (uint64_t)(-exp));
        vex_bi_pow(a, &out->den, &inv.den, (uint64_t)(-exp));
        vex_rat_norm(a, out);
        return true;
    }
    vex_bi_pow(a, &out->num, &x->num, (uint64_t)exp);
    vex_bi_pow(a, &out->den, &x->den, (uint64_t)exp);
    vex_rat_norm(a, out);
    return true;
}

int vex_rat_cmp(VexArena *a, const VexRat *x, const VexRat *y) {
    VexBigInt ad, bc;
    vex_bi_mul(a, &ad, &x->num, &y->den);
    vex_bi_mul(a, &bc, &y->num, &x->den);
    return vex_bi_cmp(&ad, &bc);
}

char *vex_rat_to_str(VexArena *a, const VexRat *r) {
    char *ns = vex_bi_to_str(a, &r->num);
    if (r->den.len == 1 && r->den.limbs[0] == 1) return ns;
    char *ds = vex_bi_to_str(a, &r->den);
    size_t nl = strlen(ns), dl = strlen(ds);
    char *out = (char *)vex_arena_alloc(a, nl + dl + 2, 1);
    memcpy(out, ns, nl);
    out[nl] = '/';
    memcpy(out + nl + 1, ds, dl);
    out[nl + 1 + dl] = '\0';
    return out;
}
