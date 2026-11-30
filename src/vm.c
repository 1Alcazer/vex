#include "vex.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t hash_bytes(const char *s, uint32_t len) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619u;
    }
    return h;
}

static void vm_err(VexVM *vm, VexStatus st, const char *fmt, ...) {
    vm->status = st;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(vm->error_msg, sizeof(vm->error_msg), fmt, ap);
    va_end(ap);
}

static void vm_emit_bytes(VexVM *vm, const char *s, size_t len) {
    if (!vm->capture_stdout) {
        fwrite(s, 1, len, stdout);
        return;
    }
    if (vm->out_len + len + 1 > vm->out_cap) {
        size_t ncap = vm->out_cap ? vm->out_cap * 2 : 1024;
        while (ncap < vm->out_len + len + 1) ncap *= 2;
        char *nb = (char *)realloc(vm->out_buf, ncap);
        if (!nb) return;
        vm->out_buf = nb;
        vm->out_cap = ncap;
    }
    memcpy(vm->out_buf + vm->out_len, s, len);
    vm->out_len += len;
    vm->out_buf[vm->out_len] = '\0';
}

VexStr *vex_str_new(VexVM *vm, const char *s, uint32_t len) {
    VexStr *st = (VexStr *)vex_arena_alloc(&vm->arena, sizeof(VexStr) + len + 1, 8);
    if (!st) {
        vm_err(vm, VEX_ERR_MEM_LIMIT, "memory limit exceeded allocating string");
        return NULL;
    }
    st->len = len;
    st->hash = hash_bytes(s ? s : "", len);
    if (len > 0 && s) memcpy(st->data, s, len);
    st->data[len] = '\0';
    return st;
}

VexArr *vex_arr_new(VexVM *vm, uint32_t cap) {
    if (cap < 4) cap = 4;
    VexArr *arr = (VexArr *)vex_arena_alloc(&vm->arena, sizeof(VexArr), 8);
    if (!arr) {
        vm_err(vm, VEX_ERR_MEM_LIMIT, "memory limit exceeded allocating array");
        return NULL;
    }
    arr->vals = (uint64_t *)vex_arena_alloc(&vm->arena, cap * sizeof(uint64_t), 8);
    arr->tags = (uint8_t *)vex_arena_alloc(&vm->arena, cap * sizeof(uint8_t), 1);
    if (!arr->vals || !arr->tags) {
        vm_err(vm, VEX_ERR_MEM_LIMIT, "memory limit exceeded allocating array storage");
        return NULL;
    }
    arr->len = 0;
    arr->cap = cap;
    return arr;
}

void vex_arr_push(VexVM *vm, VexArr *arr, uint64_t val, uint8_t tag) {
    if (!arr) return;
    if (arr->len >= arr->cap) {
        uint32_t ncap = arr->cap ? arr->cap * 2 : 8;
        uint64_t *nv = (uint64_t *)vex_arena_alloc(&vm->arena, ncap * sizeof(uint64_t), 8);
        uint8_t *nt = (uint8_t *)vex_arena_alloc(&vm->arena, ncap * sizeof(uint8_t), 1);
        if (!nv || !nt) {
            vm_err(vm, VEX_ERR_MEM_LIMIT, "memory limit exceeded growing array");
            return;
        }
        if (arr->len > 0) {
            memcpy(nv, arr->vals, arr->len * sizeof(uint64_t));
            memcpy(nt, arr->tags, arr->len * sizeof(uint8_t));
        }
        arr->vals = nv;
        arr->tags = nt;
        arr->cap = ncap;
    }
    arr->vals[arr->len] = val;
    arr->tags[arr->len] = tag;
    arr->len++;
}

VexMap *vex_map_new(VexVM *vm, uint32_t cap) {
    uint32_t p2 = 8;
    while (p2 < cap) p2 *= 2;
    VexMap *m = (VexMap *)vex_arena_alloc(&vm->arena, sizeof(VexMap), 8);
    if (!m) {
        vm_err(vm, VEX_ERR_MEM_LIMIT, "memory limit exceeded allocating map");
        return NULL;
    }
    m->entries = (VexMapEntry *)vex_arena_alloc(&vm->arena, p2 * sizeof(VexMapEntry), 8);
    if (!m->entries) {
        vm_err(vm, VEX_ERR_MEM_LIMIT, "memory limit exceeded allocating map entries");
        return NULL;
    }
    m->cap = p2;
    m->len = 0;
    return m;
}

static uint32_t key_hash(uint64_t kv, uint8_t kt) {
    if (kt == VEX_TAG_STR && kv) {
        return ((VexStr *)(uintptr_t)kv)->hash;
    }
    uint64_t x = kv ^ ((uint64_t)kt << 56);
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return (uint32_t)(x ^ (x >> 31));
}

static bool key_eq(uint64_t av, uint8_t at, uint64_t bv, uint8_t bt) {
    if (at != bt) return false;
    if (at == VEX_TAG_STR) {
        VexStr *sa = (VexStr *)(uintptr_t)av;
        VexStr *sb = (VexStr *)(uintptr_t)bv;
        if (!sa || !sb) return sa == sb;
        return sa->len == sb->len && sa->hash == sb->hash && memcmp(sa->data, sb->data, sa->len) == 0;
    }
    return av == bv;
}

void vex_map_set(VexVM *vm, VexMap *m, uint64_t kv, uint8_t kt, uint64_t v, uint8_t t) {
    if (!m) return;
    if ((m->len + 1) * 2 > m->cap) {
        uint32_t ncap = m->cap * 2;
        VexMapEntry *ne = (VexMapEntry *)vex_arena_alloc(&vm->arena, ncap * sizeof(VexMapEntry), 8);
        if (!ne) {
            vm_err(vm, VEX_ERR_MEM_LIMIT, "memory limit exceeded growing map");
            return;
        }
        uint32_t mask = ncap - 1;
        for (uint32_t i = 0; i < m->cap; i++) {
            if (m->entries[i].used) {
                uint32_t idx = key_hash(m->entries[i].key_val, m->entries[i].key_tag) & mask;
                while (ne[idx].used) idx = (idx + 1) & mask;
                ne[idx] = m->entries[i];
            }
        }
        m->entries = ne;
        m->cap = ncap;
    }
    uint32_t mask = m->cap - 1;
    uint32_t idx = key_hash(kv, kt) & mask;
    while (m->entries[idx].used) {
        if (key_eq(m->entries[idx].key_val, m->entries[idx].key_tag, kv, kt)) {
            m->entries[idx].val = v;
            m->entries[idx].tag = t;
            return;
        }
        idx = (idx + 1) & mask;
    }
    m->entries[idx].used = 1;
    m->entries[idx].key_val = kv;
    m->entries[idx].key_tag = kt;
    m->entries[idx].val = v;
    m->entries[idx].tag = t;
    m->len++;
}

bool vex_map_get(VexMap *m, uint64_t kv, uint8_t kt, uint64_t *out_v, uint8_t *out_t) {
    if (!m || m->len == 0) return false;
    uint32_t mask = m->cap - 1;
    uint32_t idx = key_hash(kv, kt) & mask;
    while (m->entries[idx].used) {
        if (key_eq(m->entries[idx].key_val, m->entries[idx].key_tag, kv, kt)) {
            *out_v = m->entries[idx].val;
            *out_t = m->entries[idx].tag;
            return true;
        }
        idx = (idx + 1) & mask;
    }
    return false;
}

bool vex_is_truthy(uint64_t val, uint8_t tag) {
    switch (tag) {
        case VEX_TAG_NONE:  return false;
        case VEX_TAG_BOOL:
        case VEX_TAG_INT:   return val != 0;
        case VEX_TAG_FLOAT: return vex_u64_to_f64(val) != 0.0;
        case VEX_TAG_STR:   return val && ((VexStr *)(uintptr_t)val)->len > 0;
        case VEX_TAG_ARR:   return val && ((VexArr *)(uintptr_t)val)->len > 0;
        case VEX_TAG_MAP:   return val && ((VexMap *)(uintptr_t)val)->len > 0;
        default:            return val != 0;
    }
}

void vex_val_to_str(VexVM *vm, uint64_t val, uint8_t tag, char *buf, size_t cap) {
    (void)vm;
    if (cap == 0) return;
    switch (tag) {
        case VEX_TAG_NONE:  snprintf(buf, cap, "None"); break;
        case VEX_TAG_BOOL:  snprintf(buf, cap, "%s", val ? "true" : "false"); break;
        case VEX_TAG_INT:   snprintf(buf, cap, "%lld", (long long)(int64_t)val); break;
        case VEX_TAG_FLOAT: snprintf(buf, cap, "%.15g", vex_u64_to_f64(val)); break;
        case VEX_TAG_STR: {
            VexStr *st = (VexStr *)(uintptr_t)val;
            snprintf(buf, cap, "%s", st ? st->data : "");
            break;
        }
        case VEX_TAG_ARR: {
            VexArr *arr = (VexArr *)(uintptr_t)val;
            size_t pos = 0;
            pos += (size_t)snprintf(buf + pos, cap - pos, "[");
            for (uint32_t i = 0; arr && i < arr->len && pos + 8 < cap; i++) {
                if (i > 0) pos += (size_t)snprintf(buf + pos, cap - pos, ", ");
                char elem[64];
                vex_val_to_str(vm, arr->vals[i], arr->tags[i], elem, sizeof(elem));
                pos += (size_t)snprintf(buf + pos, cap - pos, "%s", elem);
            }
            snprintf(buf + pos, cap - pos, "]");
            break;
        }
        case VEX_TAG_MAP: {
            VexMap *m = (VexMap *)(uintptr_t)val;
            snprintf(buf, cap, "<map len=%u>", m ? m->len : 0);
            break;
        }
        case VEX_TAG_FUNC:
            snprintf(buf, cap, "<fn#%llu>", (unsigned long long)val);
            break;
        default:
            snprintf(buf, cap, "<val>");
            break;
    }
}

static bool as_f64(uint64_t val, uint8_t tag, double *out) {
    if (tag == VEX_TAG_FLOAT) { *out = vex_u64_to_f64(val); return true; }
    if (tag == VEX_TAG_INT || tag == VEX_TAG_BOOL) { *out = (double)(int64_t)val; return true; }
    return false;
}

static bool as_i64(uint64_t val, uint8_t tag, int64_t *out) {
    if (tag == VEX_TAG_INT || tag == VEX_TAG_BOOL) { *out = (int64_t)val; return true; }
    if (tag == VEX_TAG_FLOAT) { *out = (int64_t)vex_u64_to_f64(val); return true; }
    return false;
}

static int64_t i64_gcd(int64_t a, int64_t b) {
    if (a < 0) a = -a;
    if (b < 0) b = -b;
    while (b != 0) {
        int64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

static int64_t i64_modpow(int64_t base, int64_t exp, int64_t mod) {
    if (mod <= 1) return 0;
    uint64_t m = (uint64_t)mod;
    uint64_t b = (uint64_t)(((base % mod) + mod) % mod);
    uint64_t res = 1;
    uint64_t e = (uint64_t)exp;
    while (e > 0) {
        if (e & 1) res = (uint64_t)((__uint128_t)res * b % m);
        b = (uint64_t)((__uint128_t)b * b % m);
        e >>= 1;
    }
    return (int64_t)res;
}

static bool i64_is_prime(int64_t n) {
    if (n < 2) return false;
    if (n == 2 || n == 3) return true;
    if (n % 2 == 0 || n % 3 == 0) return false;
    for (int64_t i = 5; i * i <= n; i += 6) {
        if (n % i == 0 || n % (i + 2) == 0) return false;
    }
    return true;
}

static int cmp_vals_for_sort(const void *pa, const void *pb) {
    (void)pa; (void)pb;
    return 0;
}

static void arr_sort_inplace(VexArr *arr) {
    if (!arr || arr->len <= 1) return;
    /* Simple fast insertion/quicksort for numeric/string arrays */
    for (uint32_t i = 1; i < arr->len; i++) {
        uint64_t kv = arr->vals[i];
        uint8_t kt = arr->tags[i];
        int32_t j = (int32_t)i - 1;
        while (j >= 0) {
            bool gt = false;
            if (arr->tags[j] == VEX_TAG_INT && kt == VEX_TAG_INT) {
                gt = (int64_t)arr->vals[j] > (int64_t)kv;
            } else {
                double da = 0, db = 0;
                if (as_f64(arr->vals[j], arr->tags[j], &da) && as_f64(kv, kt, &db)) {
                    gt = da > db;
                } else if (arr->tags[j] == VEX_TAG_STR && kt == VEX_TAG_STR) {
                    VexStr *sa = (VexStr *)(uintptr_t)arr->vals[j];
                    VexStr *sb = (VexStr *)(uintptr_t)kv;
                    gt = strcmp(sa->data, sb->data) > 0;
                }
            }
            if (!gt) break;
            arr->vals[j + 1] = arr->vals[j];
            arr->tags[j + 1] = arr->tags[j];
            j--;
        }
        arr->vals[j + 1] = kv;
        arr->tags[j + 1] = kt;
    }
    (void)cmp_vals_for_sort;
}

static void exec_builtin(VexVM *vm, VexFrame *fr, uint32_t dst, uint32_t bid, uint32_t arg_base, uint32_t argc) {
    uint64_t *rv = &vm->vals[fr->reg_base];
    uint8_t  *rt = &vm->tags[fr->reg_base];

    switch ((VexBuiltinId)bid) {
        case VEX_BI_ABS: {
            if (argc < 1) { vm_err(vm, VEX_ERR_RUNTIME, "abs() needs 1 arg"); return; }
            if (rt[arg_base] == VEX_TAG_INT) {
                int64_t v = (int64_t)rv[arg_base];
                rv[dst] = (uint64_t)(v < 0 ? -v : v);
                rt[dst] = VEX_TAG_INT;
            } else {
                double d = 0;
                if (!as_f64(rv[arg_base], rt[arg_base], &d)) { vm_err(vm, VEX_ERR_TYPE, "abs() bad type"); return; }
                rv[dst] = vex_f64_to_u64(fabs(d));
                rt[dst] = VEX_TAG_FLOAT;
            }
            return;
        }
        case VEX_BI_MIN:
        case VEX_BI_MAX: {
            bool is_max = ((VexBuiltinId)bid == VEX_BI_MAX);
            if (argc == 1 && rt[arg_base] == VEX_TAG_ARR) {
                VexArr *arr = (VexArr *)(uintptr_t)rv[arg_base];
                if (!arr || arr->len == 0) { vm_err(vm, VEX_ERR_RUNTIME, "empty array"); return; }
                uint64_t bv = arr->vals[0]; uint8_t bt = arr->tags[0];
                for (uint32_t i = 1; i < arr->len; i++) {
                    double d1 = 0, d2 = 0;
                    as_f64(bv, bt, &d1); as_f64(arr->vals[i], arr->tags[i], &d2);
                    if (is_max ? (d2 > d1) : (d2 < d1)) { bv = arr->vals[i]; bt = arr->tags[i]; }
                }
                rv[dst] = bv; rt[dst] = bt;
                return;
            }
            if (argc < 1) { vm_err(vm, VEX_ERR_RUNTIME, "min/max needs args"); return; }
            uint64_t bv = rv[arg_base]; uint8_t bt = rt[arg_base];
            for (uint32_t i = 1; i < argc; i++) {
                if (bt == VEX_TAG_INT && rt[arg_base + i] == VEX_TAG_INT) {
                    int64_t a = (int64_t)bv, b = (int64_t)rv[arg_base + i];
                    if (is_max ? (b > a) : (b < a)) bv = (uint64_t)b;
                } else {
                    double d1 = 0, d2 = 0;
                    as_f64(bv, bt, &d1); as_f64(rv[arg_base + i], rt[arg_base + i], &d2);
                    if (is_max ? (d2 > d1) : (d2 < d1)) { bv = rv[arg_base + i]; bt = rt[arg_base + i]; }
                }
            }
            rv[dst] = bv; rt[dst] = bt;
            return;
        }
        case VEX_BI_SQRT: {
            double d = 0;
            if (argc < 1 || !as_f64(rv[arg_base], rt[arg_base], &d)) { vm_err(vm, VEX_ERR_TYPE, "sqrt() bad arg"); return; }
            rv[dst] = vex_f64_to_u64(sqrt(d)); rt[dst] = VEX_TAG_FLOAT;
            return;
        }
        case VEX_BI_FLOOR:
        case VEX_BI_CEIL:
        case VEX_BI_ROUND: {
            double d = 0;
            if (argc < 1 || !as_f64(rv[arg_base], rt[arg_base], &d)) { vm_err(vm, VEX_ERR_TYPE, "round/floor/ceil bad arg"); return; }
            double r = ((VexBuiltinId)bid == VEX_BI_FLOOR) ? floor(d) :
                       ((VexBuiltinId)bid == VEX_BI_CEIL)  ? ceil(d) : round(d);
            rv[dst] = (uint64_t)(int64_t)r; rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_POW: {
            if (argc == 3) {
                int64_t b = 0, e = 0, m = 0;
                if (as_i64(rv[arg_base], rt[arg_base], &b) && as_i64(rv[arg_base+1], rt[arg_base+1], &e) && as_i64(rv[arg_base+2], rt[arg_base+2], &m)) {
                    rv[dst] = (uint64_t)i64_modpow(b, e, m); rt[dst] = VEX_TAG_INT;
                    return;
                }
            }
            if (argc >= 2) {
                if (rt[arg_base] == VEX_TAG_INT && rt[arg_base+1] == VEX_TAG_INT && (int64_t)rv[arg_base+1] >= 0) {
                    int64_t b = (int64_t)rv[arg_base], e = (int64_t)rv[arg_base+1], r = 1;
                    while (e > 0) { if (e & 1) r *= b; b *= b; e >>= 1; }
                    rv[dst] = (uint64_t)r; rt[dst] = VEX_TAG_INT;
                    return;
                }
                double d1 = 0, d2 = 0;
                as_f64(rv[arg_base], rt[arg_base], &d1);
                as_f64(rv[arg_base+1], rt[arg_base+1], &d2);
                rv[dst] = vex_f64_to_u64(pow(d1, d2)); rt[dst] = VEX_TAG_FLOAT;
                return;
            }
            return;
        }
        case VEX_BI_GCD: {
            int64_t a = 0, b = 0;
            if (argc < 2 || !as_i64(rv[arg_base], rt[arg_base], &a) || !as_i64(rv[arg_base+1], rt[arg_base+1], &b)) {
                vm_err(vm, VEX_ERR_TYPE, "gcd() needs 2 ints"); return;
            }
            rv[dst] = (uint64_t)i64_gcd(a, b); rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_LCM: {
            int64_t a = 0, b = 0;
            if (argc < 2 || !as_i64(rv[arg_base], rt[arg_base], &a) || !as_i64(rv[arg_base+1], rt[arg_base+1], &b)) {
                vm_err(vm, VEX_ERR_TYPE, "lcm() needs 2 ints"); return;
            }
            int64_t g = i64_gcd(a, b);
            rv[dst] = (g == 0) ? 0 : (uint64_t)((a / g) * b);
            rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_MODPOW: {
            int64_t b = 0, e = 0, m = 0;
            if (argc < 3 || !as_i64(rv[arg_base], rt[arg_base], &b) || !as_i64(rv[arg_base+1], rt[arg_base+1], &e) || !as_i64(rv[arg_base+2], rt[arg_base+2], &m)) {
                vm_err(vm, VEX_ERR_TYPE, "modpow() needs 3 ints"); return;
            }
            rv[dst] = (uint64_t)i64_modpow(b, e, m); rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_FACTORIAL: {
            int64_t n = 0;
            if (argc < 1 || !as_i64(rv[arg_base], rt[arg_base], &n) || n < 0) {
                vm_err(vm, VEX_ERR_RUNTIME, "factorial() needs non-negative int"); return;
            }
            int64_t r = 1;
            for (int64_t i = 2; i <= n && i <= 20; i++) r *= i;
            rv[dst] = (uint64_t)r; rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_COMB: {
            int64_t n = 0, k = 0;
            if (argc < 2 || !as_i64(rv[arg_base], rt[arg_base], &n) || !as_i64(rv[arg_base+1], rt[arg_base+1], &k)) {
                vm_err(vm, VEX_ERR_TYPE, "comb() needs 2 ints"); return;
            }
            if (k < 0 || k > n) { rv[dst] = 0; rt[dst] = VEX_TAG_INT; return; }
            if (k > n - k) k = n - k;
            __int128 r = 1;
            for (int64_t i = 1; i <= k; i++) r = r * (n - k + i) / i;
            rv[dst] = (uint64_t)(int64_t)r; rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_SIN:
        case VEX_BI_COS:
        case VEX_BI_TAN:
        case VEX_BI_LOG:
        case VEX_BI_EXP: {
            double d = 0;
            if (argc < 1 || !as_f64(rv[arg_base], rt[arg_base], &d)) { vm_err(vm, VEX_ERR_TYPE, "math fn bad arg"); return; }
            double res = 0;
            if ((VexBuiltinId)bid == VEX_BI_SIN) res = sin(d);
            else if ((VexBuiltinId)bid == VEX_BI_COS) res = cos(d);
            else if ((VexBuiltinId)bid == VEX_BI_TAN) res = tan(d);
            else if ((VexBuiltinId)bid == VEX_BI_LOG) res = log(d);
            else res = exp(d);
            rv[dst] = vex_f64_to_u64(res); rt[dst] = VEX_TAG_FLOAT;
            return;
        }
        case VEX_BI_LEN: {
            if (argc < 1) { vm_err(vm, VEX_ERR_RUNTIME, "len() needs 1 arg"); return; }
            if (rt[arg_base] == VEX_TAG_ARR) {
                VexArr *a = (VexArr *)(uintptr_t)rv[arg_base];
                rv[dst] = a ? a->len : 0;
            } else if (rt[arg_base] == VEX_TAG_STR) {
                VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
                rv[dst] = s ? s->len : 0;
            } else if (rt[arg_base] == VEX_TAG_MAP) {
                VexMap *m = (VexMap *)(uintptr_t)rv[arg_base];
                rv[dst] = m ? m->len : 0;
            } else {
                vm_err(vm, VEX_ERR_TYPE, "len() unsupported type");
                return;
            }
            rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_PUSH: {
            if (argc < 2 || rt[arg_base] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "push(arr, val) bad args"); return; }
            VexArr *a = (VexArr *)(uintptr_t)rv[arg_base];
            vex_arr_push(vm, a, rv[arg_base + 1], rt[arg_base + 1]);
            rv[dst] = a ? a->len : 0; rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_POP: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "pop(arr) bad arg"); return; }
            VexArr *a = (VexArr *)(uintptr_t)rv[arg_base];
            if (!a || a->len == 0) { vm_err(vm, VEX_ERR_RUNTIME, "pop from empty array"); return; }
            a->len--;
            rv[dst] = a->vals[a->len]; rt[dst] = a->tags[a->len];
            return;
        }
        case VEX_BI_SUM: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "sum(arr) bad arg"); return; }
            VexArr *a = (VexArr *)(uintptr_t)rv[arg_base];
            bool any_float = false;
            for (uint32_t i = 0; a && i < a->len; i++) if (a->tags[i] == VEX_TAG_FLOAT) any_float = true;
            if (!any_float) {
                int64_t s = 0;
                for (uint32_t i = 0; a && i < a->len; i++) s += (int64_t)a->vals[i];
                rv[dst] = (uint64_t)s; rt[dst] = VEX_TAG_INT;
            } else {
                double s = 0;
                for (uint32_t i = 0; a && i < a->len; i++) {
                    double d = 0; as_f64(a->vals[i], a->tags[i], &d); s += d;
                }
                rv[dst] = vex_f64_to_u64(s); rt[dst] = VEX_TAG_FLOAT;
            }
            return;
        }
        case VEX_BI_INT: {
            if (argc < 1) { rv[dst] = 0; rt[dst] = VEX_TAG_INT; return; }
            if (rt[arg_base] == VEX_TAG_STR) {
                VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
                rv[dst] = (uint64_t)strtoll(s ? s->data : "0", NULL, 10);
                rt[dst] = VEX_TAG_INT;
                return;
            }
            int64_t v = 0; as_i64(rv[arg_base], rt[arg_base], &v);
            rv[dst] = (uint64_t)v; rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_FLOAT: {
            if (argc < 1) { rv[dst] = 0; rt[dst] = VEX_TAG_FLOAT; return; }
            if (rt[arg_base] == VEX_TAG_STR) {
                VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
                rv[dst] = vex_f64_to_u64(strtod(s ? s->data : "0", NULL));
                rt[dst] = VEX_TAG_FLOAT;
                return;
            }
            double d = 0; as_f64(rv[arg_base], rt[arg_base], &d);
            rv[dst] = vex_f64_to_u64(d); rt[dst] = VEX_TAG_FLOAT;
            return;
        }
        case VEX_BI_STR: {
            if (argc < 1) {
                VexStr *s = vex_str_new(vm, "", 0);
                rv[dst] = (uint64_t)(uintptr_t)s; rt[dst] = VEX_TAG_STR;
                return;
            }
            char buf[256];
            vex_val_to_str(vm, rv[arg_base], rt[arg_base], buf, sizeof(buf));
            VexStr *s = vex_str_new(vm, buf, (uint32_t)strlen(buf));
            rv[dst] = (uint64_t)(uintptr_t)s; rt[dst] = VEX_TAG_STR;
            return;
        }
        case VEX_BI_BOOL: {
            rv[dst] = (argc >= 1 && vex_is_truthy(rv[arg_base], rt[arg_base])) ? 1 : 0;
            rt[dst] = VEX_TAG_BOOL;
            return;
        }
        case VEX_BI_RANGE: {
            int64_t start = 0, stop = 0, step = 1;
            if (argc == 1) {
                as_i64(rv[arg_base], rt[arg_base], &stop);
            } else if (argc >= 2) {
                as_i64(rv[arg_base], rt[arg_base], &start);
                as_i64(rv[arg_base + 1], rt[arg_base + 1], &stop);
                if (argc >= 3) as_i64(rv[arg_base + 2], rt[arg_base + 2], &step);
            }
            if (step == 0) { vm_err(vm, VEX_ERR_RUNTIME, "range() step 0"); return; }
            VexArr *arr = vex_arr_new(vm, 16);
            if (!arr) return;
            for (int64_t i = start; (step > 0) ? (i < stop) : (i > stop); i += step) {
                vex_arr_push(vm, arr, (uint64_t)i, VEX_TAG_INT);
                if (vm->status != VEX_OK) return;
            }
            rv[dst] = (uint64_t)(uintptr_t)arr; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_ORD: {
            if (argc >= 1 && rt[arg_base] == VEX_TAG_STR) {
                VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
                rv[dst] = (s && s->len > 0) ? (uint64_t)(uint8_t)s->data[0] : 0;
                rt[dst] = VEX_TAG_INT;
            }
            return;
        }
        case VEX_BI_CHR: {
            int64_t c = 0;
            if (argc >= 1) as_i64(rv[arg_base], rt[arg_base], &c);
            char ch = (char)c;
            VexStr *s = vex_str_new(vm, &ch, 1);
            rv[dst] = (uint64_t)(uintptr_t)s; rt[dst] = VEX_TAG_STR;
            return;
        }
        case VEX_BI_SORT: {
            if (argc >= 1 && rt[arg_base] == VEX_TAG_ARR) {
                VexArr *a = (VexArr *)(uintptr_t)rv[arg_base];
                arr_sort_inplace(a);
                rv[dst] = rv[arg_base]; rt[dst] = VEX_TAG_ARR;
            }
            return;
        }
        case VEX_BI_REVERSE: {
            if (argc >= 1 && rt[arg_base] == VEX_TAG_ARR) {
                VexArr *a = (VexArr *)(uintptr_t)rv[arg_base];
                for (uint32_t i = 0; a && i < a->len / 2; i++) {
                    uint32_t j = a->len - 1 - i;
                    uint64_t tv = a->vals[i]; uint8_t tt = a->tags[i];
                    a->vals[i] = a->vals[j]; a->tags[i] = a->tags[j];
                    a->vals[j] = tv; a->tags[j] = tt;
                }
                rv[dst] = rv[arg_base]; rt[dst] = VEX_TAG_ARR;
            }
            return;
        }
        case VEX_BI_PRINTF: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_STR) {
                for (uint32_t i = 0; i < argc; i++) {
                    char buf[256];
                    vex_val_to_str(vm, rv[arg_base + i], rt[arg_base + i], buf, sizeof(buf));
                    vm_emit_bytes(vm, buf, strlen(buf));
                }
                rv[dst] = 0; rt[dst] = VEX_TAG_INT;
                return;
            }
            VexStr *fmt = (VexStr *)(uintptr_t)rv[arg_base];
            uint32_t ai = 1;
            const char *p = fmt->data;
            while (*p) {
                if (*p == '%' && p[1] != '\0') {
                    p++;
                    if (*p == '%') { vm_emit_bytes(vm, "%", 1); p++; continue; }
                    /* Parse flags/width/precision */
                    char spec[32];
                    int sp = 0;
                    spec[sp++] = '%';
                    while (*p && (strchr("-+ #0123456789.hlz", *p) != NULL) && sp < 28) {
                        spec[sp++] = *p++;
                    }
                    char conv = *p ? *p++ : '\0';
                    spec[sp++] = conv;
                    spec[sp] = '\0';
                    char out[512];
                    if (ai < argc) {
                        uint64_t av = rv[arg_base + ai];
                        uint8_t  at = rt[arg_base + ai];
                        ai++;
                        if (conv == 'f' || conv == 'g' || conv == 'e') {
                            double d = 0; as_f64(av, at, &d);
                            snprintf(out, sizeof(out), spec, d);
                        } else if (conv == 's') {
                            char tmp[256];
                            vex_val_to_str(vm, av, at, tmp, sizeof(tmp));
                            snprintf(out, sizeof(out), "%s", tmp);
                        } else if (conv == 'c') {
                            int64_t v = 0; as_i64(av, at, &v);
                            snprintf(out, sizeof(out), "%c", (char)v);
                        } else if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X') {
                            int64_t v = 0; as_i64(av, at, &v);
                            /* Normalize to ll */
                            char nspec[32];
                            int np = 0; nspec[np++] = '%';
                            for (int k = 1; k < sp - 1 && np < 26; k++) {
                                if (spec[k] != 'l' && spec[k] != 'h') nspec[np++] = spec[k];
                            }
                            nspec[np++] = 'l'; nspec[np++] = 'l'; nspec[np++] = conv; nspec[np] = '\0';
                            snprintf(out, sizeof(out), nspec, (long long)v);
                        } else {
                            vex_val_to_str(vm, av, at, out, sizeof(out));
                        }
                        vm_emit_bytes(vm, out, strlen(out));
                    }
                } else {
                    vm_emit_bytes(vm, p, 1);
                    p++;
                }
            }
            rv[dst] = 0; rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_IS_PRIME: {
            int64_t n = 0;
            if (argc < 1 || !as_i64(rv[arg_base], rt[arg_base], &n)) { rv[dst] = 0; rt[dst] = VEX_TAG_BOOL; return; }
            rv[dst] = i64_is_prime(n) ? 1 : 0; rt[dst] = VEX_TAG_BOOL;
            return;
        }
        case VEX_BI_SPLIT: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_STR) { vm_err(vm, VEX_ERR_TYPE, "split() needs string"); return; }
            VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
            const char *sep = (argc >= 2 && rt[arg_base + 1] == VEX_TAG_STR) ? ((VexStr *)(uintptr_t)rv[arg_base + 1])->data : NULL;
            uint32_t sep_len = (argc >= 2 && rt[arg_base + 1] == VEX_TAG_STR) ? ((VexStr *)(uintptr_t)rv[arg_base + 1])->len : 0;
            VexArr *arr = vex_arr_new(vm, 8);
            if (!arr || !s) return;
            if (!sep) {
                uint32_t i = 0;
                while (i < s->len) {
                    while (i < s->len && (s->data[i] == ' ' || s->data[i] == '\t' || s->data[i] == '\n' || s->data[i] == '\r')) i++;
                    if (i >= s->len) break;
                    uint32_t st = i;
                    while (i < s->len && s->data[i] != ' ' && s->data[i] != '\t' && s->data[i] != '\n' && s->data[i] != '\r') i++;
                    VexStr *part = vex_str_new(vm, s->data + st, i - st);
                    vex_arr_push(vm, arr, (uint64_t)(uintptr_t)part, VEX_TAG_STR);
                }
            } else if (sep_len == 0) {
                for (uint32_t i = 0; i < s->len; i++) {
                    VexStr *part = vex_str_new(vm, s->data + i, 1);
                    vex_arr_push(vm, arr, (uint64_t)(uintptr_t)part, VEX_TAG_STR);
                }
            } else {
                uint32_t i = 0, st = 0;
                while (i + sep_len <= s->len) {
                    if (memcmp(s->data + i, sep, sep_len) == 0) {
                        VexStr *part = vex_str_new(vm, s->data + st, i - st);
                        vex_arr_push(vm, arr, (uint64_t)(uintptr_t)part, VEX_TAG_STR);
                        i += sep_len; st = i;
                    } else i++;
                }
                VexStr *part = vex_str_new(vm, s->data + st, s->len - st);
                vex_arr_push(vm, arr, (uint64_t)(uintptr_t)part, VEX_TAG_STR);
            }
            rv[dst] = (uint64_t)(uintptr_t)arr; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_JOIN: {
            if (argc < 2 || rt[arg_base] != VEX_TAG_STR || rt[arg_base + 1] != VEX_TAG_ARR) {
                vm_err(vm, VEX_ERR_TYPE, "join(sep, arr) bad args"); return;
            }
            VexStr *sep = (VexStr *)(uintptr_t)rv[arg_base];
            VexArr *arr = (VexArr *)(uintptr_t)rv[arg_base + 1];
            size_t cap = 64, len = 0;
            char *buf = (char *)vex_arena_alloc(&vm->arena, cap, 1);
            for (uint32_t i = 0; arr && i < arr->len; i++) {
                if (i > 0 && sep && sep->len > 0) {
                    if (len + sep->len + 1 > cap) {
                        size_t nc = (cap + sep->len) * 2;
                        char *nb = (char *)vex_arena_alloc(&vm->arena, nc, 1);
                        memcpy(nb, buf, len); buf = nb; cap = nc;
                    }
                    memcpy(buf + len, sep->data, sep->len); len += sep->len;
                }
                char tmp[256];
                vex_val_to_str(vm, arr->vals[i], arr->tags[i], tmp, sizeof(tmp));
                size_t tl = strlen(tmp);
                if (len + tl + 1 > cap) {
                    size_t nc = (cap + tl) * 2;
                    char *nb = (char *)vex_arena_alloc(&vm->arena, nc, 1);
                    memcpy(nb, buf, len); buf = nb; cap = nc;
                }
                memcpy(buf + len, tmp, tl); len += tl;
            }
            VexStr *res = vex_str_new(vm, buf, (uint32_t)len);
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_STR;
            return;
        }
        case VEX_BI_STRIP: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_STR) { vm_err(vm, VEX_ERR_TYPE, "strip() needs string"); return; }
            VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
            uint32_t a = 0, b = s ? s->len : 0;
            while (a < b && (s->data[a] == ' ' || s->data[a] == '\t' || s->data[a] == '\n' || s->data[a] == '\r')) a++;
            while (b > a && (s->data[b - 1] == ' ' || s->data[b - 1] == '\t' || s->data[b - 1] == '\n' || s->data[b - 1] == '\r')) b--;
            VexStr *res = vex_str_new(vm, s->data + a, b - a);
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_STR;
            return;
        }
        case VEX_BI_UPPER:
        case VEX_BI_LOWER: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_STR) { vm_err(vm, VEX_ERR_TYPE, "upper/lower needs string"); return; }
            VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
            VexStr *res = vex_str_new(vm, s->data, s->len);
            bool up = ((VexBuiltinId)bid == VEX_BI_UPPER);
            for (uint32_t i = 0; res && i < res->len; i++) {
                char c = res->data[i];
                if (up && c >= 'a' && c <= 'z') res->data[i] = (char)(c - 'a' + 'A');
                else if (!up && c >= 'A' && c <= 'Z') res->data[i] = (char)(c - 'A' + 'a');
            }
            if (res) res->hash = hash_bytes(res->data, res->len);
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_STR;
            return;
        }
        case VEX_BI_FIND: {
            if (argc < 2 || rt[arg_base] != VEX_TAG_STR || rt[arg_base + 1] != VEX_TAG_STR) {
                rv[dst] = (uint64_t)-1LL; rt[dst] = VEX_TAG_INT; return;
            }
            VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
            VexStr *sub = (VexStr *)(uintptr_t)rv[arg_base + 1];
            const char *f = (s && sub) ? strstr(s->data, sub->data) : NULL;
            rv[dst] = f ? (uint64_t)(int64_t)(f - s->data) : (uint64_t)-1LL;
            rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_REPLACE: {
            if (argc < 3 || rt[arg_base] != VEX_TAG_STR || rt[arg_base + 1] != VEX_TAG_STR || rt[arg_base + 2] != VEX_TAG_STR) {
                vm_err(vm, VEX_ERR_TYPE, "replace(s, old, new) bad args"); return;
            }
            VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
            VexStr *o = (VexStr *)(uintptr_t)rv[arg_base + 1];
            VexStr *n = (VexStr *)(uintptr_t)rv[arg_base + 2];
            if (!o || o->len == 0) { rv[dst] = rv[arg_base]; rt[dst] = VEX_TAG_STR; return; }
            size_t cap = (s->len + 16) * 2, len = 0;
            char *buf = (char *)vex_arena_alloc(&vm->arena, cap, 1);
            uint32_t i = 0;
            while (i < s->len) {
                if (i + o->len <= s->len && memcmp(s->data + i, o->data, o->len) == 0) {
                    if (len + n->len + 1 > cap) {
                        size_t nc = (cap + n->len) * 2;
                        char *nb = (char *)vex_arena_alloc(&vm->arena, nc, 1);
                        memcpy(nb, buf, len); buf = nb; cap = nc;
                    }
                    memcpy(buf + len, n->data, n->len); len += n->len; i += o->len;
                } else {
                    if (len + 2 > cap) {
                        size_t nc = cap * 2;
                        char *nb = (char *)vex_arena_alloc(&vm->arena, nc, 1);
                        memcpy(nb, buf, len); buf = nb; cap = nc;
                    }
                    buf[len++] = s->data[i++];
                }
            }
            VexStr *res = vex_str_new(vm, buf, (uint32_t)len);
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_STR;
            return;
        }
        case VEX_BI_STARTSWITH:
        case VEX_BI_ENDSWITH: {
            if (argc < 2 || rt[arg_base] != VEX_TAG_STR || rt[arg_base + 1] != VEX_TAG_STR) {
                rv[dst] = 0; rt[dst] = VEX_TAG_BOOL; return;
            }
            VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
            VexStr *p = (VexStr *)(uintptr_t)rv[arg_base + 1];
            bool ok = false;
            if (s && p && p->len <= s->len) {
                if ((VexBuiltinId)bid == VEX_BI_STARTSWITH) ok = (memcmp(s->data, p->data, p->len) == 0);
                else ok = (memcmp(s->data + s->len - p->len, p->data, p->len) == 0);
            }
            rv[dst] = ok ? 1 : 0; rt[dst] = VEX_TAG_BOOL;
            return;
        }
        case VEX_BI_SLICE: {
            if (argc < 1) { rv[dst] = 0; rt[dst] = VEX_TAG_NONE; return; }
            int64_t n = 0;
            if (rt[arg_base] == VEX_TAG_ARR) n = ((VexArr *)(uintptr_t)rv[arg_base])->len;
            else if (rt[arg_base] == VEX_TAG_STR) n = ((VexStr *)(uintptr_t)rv[arg_base])->len;
            else { vm_err(vm, VEX_ERR_TYPE, "slice unsupported type"); return; }
            int64_t a = 0, b = n;
            if (argc >= 2 && rt[arg_base + 1] != VEX_TAG_NONE) as_i64(rv[arg_base + 1], rt[arg_base + 1], &a);
            if (argc >= 3 && rt[arg_base + 2] != VEX_TAG_NONE) as_i64(rv[arg_base + 2], rt[arg_base + 2], &b);
            if (a < 0) a += n;
            if (b < 0) b += n;
            if (a < 0) a = 0;
            if (b > n) b = n;
            if (b < a) b = a;
            if (rt[arg_base] == VEX_TAG_STR) {
                VexStr *s = (VexStr *)(uintptr_t)rv[arg_base];
                VexStr *res = vex_str_new(vm, s->data + a, (uint32_t)(b - a));
                rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_STR;
            } else {
                VexArr *src = (VexArr *)(uintptr_t)rv[arg_base];
                VexArr *res = vex_arr_new(vm, (uint32_t)(b - a));
                for (int64_t i = a; i < b; i++) vex_arr_push(vm, res, src->vals[i], src->tags[i]);
                rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_ARR;
            }
            return;
        }
        case VEX_BI_CONTAINS: {
            if (argc < 2) { rv[dst] = 0; rt[dst] = VEX_TAG_BOOL; return; }
            bool found = false;
            if (rt[arg_base] == VEX_TAG_ARR) {
                VexArr *arr = (VexArr *)(uintptr_t)rv[arg_base];
                for (uint32_t i = 0; arr && i < arr->len; i++) {
                    if (arr->tags[i] == rt[arg_base + 1] && arr->vals[i] == rv[arg_base + 1]) { found = true; break; }
                    if (arr->tags[i] == VEX_TAG_STR && rt[arg_base + 1] == VEX_TAG_STR) {
                        VexStr *sa = (VexStr *)(uintptr_t)arr->vals[i], *sb = (VexStr *)(uintptr_t)rv[arg_base + 1];
                        if (sa && sb && sa->len == sb->len && memcmp(sa->data, sb->data, sa->len) == 0) { found = true; break; }
                    }
                }
            } else if (rt[arg_base] == VEX_TAG_STR && rt[arg_base + 1] == VEX_TAG_STR) {
                VexStr *s = (VexStr *)(uintptr_t)rv[arg_base], *sub = (VexStr *)(uintptr_t)rv[arg_base + 1];
                found = (s && sub && strstr(s->data, sub->data) != NULL);
            } else if (rt[arg_base] == VEX_TAG_MAP) {
                uint64_t ov = 0; uint8_t ot = 0;
                found = vex_map_get((VexMap *)(uintptr_t)rv[arg_base], rv[arg_base + 1], rt[arg_base + 1], &ov, &ot);
            }
            rv[dst] = found ? 1 : 0; rt[dst] = VEX_TAG_BOOL;
            return;
        }
        case VEX_BI_SORTED: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "sorted() needs array"); return; }
            VexArr *src = (VexArr *)(uintptr_t)rv[arg_base];
            VexArr *res = vex_arr_new(vm, src->len);
            for (uint32_t i = 0; i < src->len; i++) vex_arr_push(vm, res, src->vals[i], src->tags[i]);
            arr_sort_inplace(res);
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_REVERSED: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "reversed() needs array"); return; }
            VexArr *src = (VexArr *)(uintptr_t)rv[arg_base];
            VexArr *res = vex_arr_new(vm, src->len);
            for (uint32_t i = src->len; i > 0; i--) vex_arr_push(vm, res, src->vals[i - 1], src->tags[i - 1]);
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_ENUMERATE: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "enumerate() needs array"); return; }
            VexArr *src = (VexArr *)(uintptr_t)rv[arg_base];
            VexArr *res = vex_arr_new(vm, src->len);
            for (uint32_t i = 0; i < src->len; i++) {
                VexArr *pair = vex_arr_new(vm, 2);
                vex_arr_push(vm, pair, i, VEX_TAG_INT);
                vex_arr_push(vm, pair, src->vals[i], src->tags[i]);
                vex_arr_push(vm, res, (uint64_t)(uintptr_t)pair, VEX_TAG_ARR);
            }
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_ZIP: {
            if (argc < 2 || rt[arg_base] != VEX_TAG_ARR || rt[arg_base + 1] != VEX_TAG_ARR) {
                vm_err(vm, VEX_ERR_TYPE, "zip() needs 2 arrays"); return;
            }
            VexArr *a1 = (VexArr *)(uintptr_t)rv[arg_base], *a2 = (VexArr *)(uintptr_t)rv[arg_base + 1];
            uint32_t n = a1->len < a2->len ? a1->len : a2->len;
            VexArr *res = vex_arr_new(vm, n);
            for (uint32_t i = 0; i < n; i++) {
                VexArr *pair = vex_arr_new(vm, 2);
                vex_arr_push(vm, pair, a1->vals[i], a1->tags[i]);
                vex_arr_push(vm, pair, a2->vals[i], a2->tags[i]);
                vex_arr_push(vm, res, (uint64_t)(uintptr_t)pair, VEX_TAG_ARR);
            }
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_ANY:
        case VEX_BI_ALL: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "any/all needs array"); return; }
            VexArr *a = (VexArr *)(uintptr_t)rv[arg_base];
            bool is_all = ((VexBuiltinId)bid == VEX_BI_ALL);
            bool res = is_all;
            for (uint32_t i = 0; a && i < a->len; i++) {
                bool t = vex_is_truthy(a->vals[i], a->tags[i]);
                if (is_all && !t) { res = false; break; }
                if (!is_all && t) { res = true; break; }
            }
            rv[dst] = res ? 1 : 0; rt[dst] = VEX_TAG_BOOL;
            return;
        }
        case VEX_BI_KEYS:
        case VEX_BI_VALUES: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_MAP) { vm_err(vm, VEX_ERR_TYPE, "keys/values needs map"); return; }
            VexMap *m = (VexMap *)(uintptr_t)rv[arg_base];
            VexArr *res = vex_arr_new(vm, m->len);
            bool want_keys = ((VexBuiltinId)bid == VEX_BI_KEYS);
            for (uint32_t i = 0; i < m->cap; i++) {
                if (m->entries[i].used) {
                    if (want_keys) vex_arr_push(vm, res, m->entries[i].key_val, m->entries[i].key_tag);
                    else vex_arr_push(vm, res, m->entries[i].val, m->entries[i].tag);
                }
            }
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_MAP:
        case VEX_BI_FILTER:
        case VEX_BI_REDUCE: {
            /* Support both Python map(fn, arr) and JS arr.map(fn) arg order */
            uint32_t fn_i = arg_base, arr_i = arg_base + 1;
            if (argc >= 2 && rt[arg_base] == VEX_TAG_ARR && rt[arg_base + 1] == VEX_TAG_FUNC) {
                arr_i = arg_base; fn_i = arg_base + 1;
            }
            if (argc < 2 || rt[fn_i] != VEX_TAG_FUNC || rt[arr_i] != VEX_TAG_ARR) {
                vm_err(vm, VEX_ERR_TYPE, "map/filter/reduce(fn, arr) bad args"); return;
            }
            uint32_t fidx = (uint32_t)rv[fn_i];
            VexArr *arr = (VexArr *)(uintptr_t)rv[arr_i];
            if (fidx >= vm->prog->func_len) { vm_err(vm, VEX_ERR_RUNTIME, "bad func"); return; }
            VexFunc *fn = &vm->prog->funcs[fidx];
            uint32_t target_depth = vm->frame_count;
            uint32_t new_base = fr->reg_base + vm->prog->funcs[fr->func_idx].num_regs;
            if (new_base + fn->num_regs >= VEX_MAX_STACK_REGS) { vm_err(vm, VEX_ERR_RUNTIME, "stack overflow"); return; }

            if ((VexBuiltinId)bid == VEX_BI_REDUCE) {
                if (!arr || (arr->len == 0 && argc < 3)) { vm_err(vm, VEX_ERR_RUNTIME, "reduce empty array"); return; }
                uint64_t acc_v = (argc >= 3) ? rv[arg_base + 2] : arr->vals[0];
                uint8_t  acc_t = (argc >= 3) ? rt[arg_base + 2] : arr->tags[0];
                uint32_t start_i = (argc >= 3) ? 0 : 1;
                for (uint32_t i = start_i; i < arr->len && vm->status == VEX_OK; i++) {
                    for (uint32_t r = 0; r < fn->num_regs; r++) { vm->vals[new_base + r] = 0; vm->tags[new_base + r] = VEX_TAG_NONE; }
                    vm->vals[new_base] = acc_v; vm->tags[new_base] = acc_t;
                    if (fn->arity >= 2) { vm->vals[new_base + 1] = arr->vals[i]; vm->tags[new_base + 1] = arr->tags[i]; }
                    VexFrame *nf = &vm->frames[vm->frame_count++];
                    nf->func_idx = fidx; nf->ip = fn->code_offset; nf->reg_base = new_base; nf->ret_reg = dst;
                    while (vm->status == VEX_OK && vm->frame_count > target_depth) {
                        VexFrame *cf = &vm->frames[vm->frame_count - 1];
                        VexFunc *cfn = &vm->prog->funcs[cf->func_idx];
                        if (cf->ip >= cfn->code_offset + cfn->code_len) { vm->frame_count--; continue; }
                        bool done = false;
                        if (vex_vm_exec_op(vm, cf, vm->prog->code[cf->ip], &done) != 0) break;
                        if (done) break;
                    }
                    acc_v = rv[dst]; acc_t = rt[dst];
                }
                rv[dst] = acc_v; rt[dst] = acc_t;
                return;
            }

            VexArr *res = vex_arr_new(vm, arr ? arr->len : 4);
            bool is_map = ((VexBuiltinId)bid == VEX_BI_MAP);
            for (uint32_t i = 0; arr && i < arr->len && vm->status == VEX_OK; i++) {
                for (uint32_t r = 0; r < fn->num_regs; r++) { vm->vals[new_base + r] = 0; vm->tags[new_base + r] = VEX_TAG_NONE; }
                vm->vals[new_base] = arr->vals[i]; vm->tags[new_base] = arr->tags[i];
                VexFrame *nf = &vm->frames[vm->frame_count++];
                nf->func_idx = fidx; nf->ip = fn->code_offset; nf->reg_base = new_base; nf->ret_reg = dst;
                while (vm->status == VEX_OK && vm->frame_count > target_depth) {
                    VexFrame *cf = &vm->frames[vm->frame_count - 1];
                    VexFunc *cfn = &vm->prog->funcs[cf->func_idx];
                    if (cf->ip >= cfn->code_offset + cfn->code_len) { vm->frame_count--; continue; }
                    bool done = false;
                    if (vex_vm_exec_op(vm, cf, vm->prog->code[cf->ip], &done) != 0) break;
                    if (done) break;
                }
                if (is_map) vex_arr_push(vm, res, rv[dst], rt[dst]);
                else if (vex_is_truthy(rv[dst], rt[dst])) vex_arr_push(vm, res, arr->vals[i], arr->tags[i]);
            }
            rv[dst] = (uint64_t)(uintptr_t)res; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_NP_ZEROS:
        case VEX_BI_NP_ONES: {
            int64_t n = 0;
            if (argc >= 1) as_i64(rv[arg_base], rt[arg_base], &n);
            if (n < 0) n = 0;
            VexArr *arr = vex_arr_new(vm, (uint32_t)n);
            double fill = ((VexBuiltinId)bid == VEX_BI_NP_ONES) ? 1.0 : 0.0;
            uint64_t fv = vex_f64_to_u64(fill);
            for (int64_t i = 0; i < n; i++) vex_arr_push(vm, arr, fv, VEX_TAG_FLOAT);
            rv[dst] = (uint64_t)(uintptr_t)arr; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_NP_ARANGE: {
            double start = 0.0, stop = 0.0, step = 1.0;
            if (argc == 1) as_f64(rv[arg_base], rt[arg_base], &stop);
            else if (argc >= 2) {
                as_f64(rv[arg_base], rt[arg_base], &start);
                as_f64(rv[arg_base + 1], rt[arg_base + 1], &stop);
                if (argc >= 3) as_f64(rv[arg_base + 2], rt[arg_base + 2], &step);
            }
            if (step == 0.0) { vm_err(vm, VEX_ERR_RUNTIME, "arange step 0"); return; }
            VexArr *arr = vex_arr_new(vm, 16);
            for (double x = start; (step > 0) ? (x < stop - 1e-12) : (x > stop + 1e-12); x += step) {
                vex_arr_push(vm, arr, vex_f64_to_u64(x), VEX_TAG_FLOAT);
            }
            rv[dst] = (uint64_t)(uintptr_t)arr; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_NP_LINSPACE: {
            double start = 0.0, stop = 1.0; int64_t num = 50;
            if (argc >= 2) {
                as_f64(rv[arg_base], rt[arg_base], &start);
                as_f64(rv[arg_base + 1], rt[arg_base + 1], &stop);
                if (argc >= 3) as_i64(rv[arg_base + 2], rt[arg_base + 2], &num);
            }
            VexArr *arr = vex_arr_new(vm, num > 0 ? (uint32_t)num : 4);
            if (num == 1) vex_arr_push(vm, arr, vex_f64_to_u64(start), VEX_TAG_FLOAT);
            else if (num > 1) {
                for (int64_t i = 0; i < num; i++) {
                    double v = start + (stop - start) * (double)i / (double)(num - 1);
                    vex_arr_push(vm, arr, vex_f64_to_u64(v), VEX_TAG_FLOAT);
                }
            }
            rv[dst] = (uint64_t)(uintptr_t)arr; rt[dst] = VEX_TAG_ARR;
            return;
        }
        case VEX_BI_NP_DOT: {
            if (argc < 2 || rt[arg_base] != VEX_TAG_ARR || rt[arg_base + 1] != VEX_TAG_ARR) {
                vm_err(vm, VEX_ERR_TYPE, "dot() needs 2 arrays"); return;
            }
            VexArr *a1 = (VexArr *)(uintptr_t)rv[arg_base], *a2 = (VexArr *)(uintptr_t)rv[arg_base + 1];
            uint32_t n = a1->len < a2->len ? a1->len : a2->len;
            double acc = 0.0;
            for (uint32_t i = 0; i < n; i++) {
                double x = 0, y = 0;
                as_f64(a1->vals[i], a1->tags[i], &x);
                as_f64(a2->vals[i], a2->tags[i], &y);
                acc += x * y;
            }
            rv[dst] = vex_f64_to_u64(acc); rt[dst] = VEX_TAG_FLOAT;
            return;
        }
        case VEX_BI_NP_MEAN:
        case VEX_BI_NP_STD: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "mean/std needs array"); return; }
            VexArr *a = (VexArr *)(uintptr_t)rv[arg_base];
            if (!a || a->len == 0) { rv[dst] = 0; rt[dst] = VEX_TAG_FLOAT; return; }
            double sum = 0.0;
            for (uint32_t i = 0; i < a->len; i++) { double d = 0; as_f64(a->vals[i], a->tags[i], &d); sum += d; }
            double mean = sum / (double)a->len;
            if ((VexBuiltinId)bid == VEX_BI_NP_MEAN) {
                rv[dst] = vex_f64_to_u64(mean); rt[dst] = VEX_TAG_FLOAT; return;
            }
            double sq = 0.0;
            for (uint32_t i = 0; i < a->len; i++) {
                double d = 0; as_f64(a->vals[i], a->tags[i], &d);
                double diff = d - mean; sq += diff * diff;
            }
            rv[dst] = vex_f64_to_u64(sqrt(sq / (double)a->len)); rt[dst] = VEX_TAG_FLOAT;
            return;
        }
        case VEX_BI_NP_ARGMAX:
        case VEX_BI_NP_ARGMIN: {
            if (argc < 1 || rt[arg_base] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "argmax/argmin needs array"); return; }
            VexArr *a = (VexArr *)(uintptr_t)rv[arg_base];
            if (!a || a->len == 0) { rv[dst] = 0; rt[dst] = VEX_TAG_INT; return; }
            bool is_max = ((VexBuiltinId)bid == VEX_BI_NP_ARGMAX);
            uint32_t best_i = 0; double best_v = 0;
            as_f64(a->vals[0], a->tags[0], &best_v);
            for (uint32_t i = 1; i < a->len; i++) {
                double v = 0; as_f64(a->vals[i], a->tags[i], &v);
                if (is_max ? (v > best_v) : (v < best_v)) { best_v = v; best_i = i; }
            }
            rv[dst] = best_i; rt[dst] = VEX_TAG_INT;
            return;
        }
        case VEX_BI_NP_MATMUL: {
            if (argc < 2 || rt[arg_base] != VEX_TAG_ARR || rt[arg_base + 1] != VEX_TAG_ARR) {
                vm_err(vm, VEX_ERR_TYPE, "matmul() needs 2 2D arrays"); return;
            }
            VexArr *A = (VexArr *)(uintptr_t)rv[arg_base], *B = (VexArr *)(uintptr_t)rv[arg_base + 1];
            uint32_t M = A->len, K = (M > 0 && A->tags[0] == VEX_TAG_ARR) ? ((VexArr *)(uintptr_t)A->vals[0])->len : 0;
            uint32_t N = (B->len > 0 && B->tags[0] == VEX_TAG_ARR) ? ((VexArr *)(uintptr_t)B->vals[0])->len : 0;
            VexArr *C = vex_arr_new(vm, M);
            for (uint32_t i = 0; i < M; i++) {
                VexArr *Ai = (VexArr *)(uintptr_t)A->vals[i];
                VexArr *Ci = vex_arr_new(vm, N);
                for (uint32_t j = 0; j < N; j++) {
                    double s = 0.0;
                    for (uint32_t k = 0; k < K && k < B->len; k++) {
                        VexArr *Bk = (VexArr *)(uintptr_t)B->vals[k];
                        double x = 0, y = 0;
                        as_f64(Ai->vals[k], Ai->tags[k], &x);
                        as_f64(Bk->vals[j], Bk->tags[j], &y);
                        s += x * y;
                    }
                    vex_arr_push(vm, Ci, vex_f64_to_u64(s), VEX_TAG_FLOAT);
                }
                vex_arr_push(vm, C, (uint64_t)(uintptr_t)Ci, VEX_TAG_ARR);
            }
            rv[dst] = (uint64_t)(uintptr_t)C; rt[dst] = VEX_TAG_ARR;
            return;
        }
        default:
            vm_err(vm, VEX_ERR_RUNTIME, "unknown builtin %u", bid);
            return;
    }
}

void vex_vm_init(VexVM *vm, size_t mem_bytes) {
    memset(vm, 0, sizeof(*vm));
    if (mem_bytes == 0) mem_bytes = 1024 * 1024;
    vex_arena_init(&vm->arena, mem_bytes);
    vm->vals = (uint64_t *)malloc(VEX_MAX_STACK_REGS * sizeof(uint64_t));
    vm->tags = (uint8_t *)malloc(VEX_MAX_STACK_REGS * sizeof(uint8_t));
    vm->global_vals = (uint64_t *)malloc(VEX_MAX_GLOBALS * sizeof(uint64_t));
    vm->global_tags = (uint8_t *)calloc(VEX_MAX_GLOBALS, sizeof(uint8_t));
    vm->frames = (VexFrame *)malloc(VEX_MAX_FRAMES * sizeof(VexFrame));
    vm->use_asm_vm = true;
}

void vex_vm_reset(VexVM *vm) {
    vex_arena_reset(&vm->arena);
    vm->prog = NULL;
    vm->frame_count = 0;
    vm->status = VEX_OK;
    vm->error_msg[0] = '\0';
    vm->out_len = 0;
    if (vm->out_buf) vm->out_buf[0] = '\0';
    vm->ret_val = 0;
    vm->ret_tag = VEX_TAG_NONE;
    vm->steps_executed = 0;
    memset(vm->global_tags, 0, VEX_MAX_GLOBALS);
}

void vex_vm_destroy(VexVM *vm) {
    vex_arena_free(&vm->arena);
    free(vm->vals);
    free(vm->tags);
    free(vm->global_vals);
    free(vm->global_tags);
    free(vm->frames);
    free(vm->out_buf);
    memset(vm, 0, sizeof(*vm));
}

static bool values_equal(uint64_t av, uint8_t at, uint64_t bv, uint8_t bt) {
    if (at == VEX_TAG_NONE && bt == VEX_TAG_NONE) return true;
    if ((at == VEX_TAG_INT || at == VEX_TAG_BOOL) && (bt == VEX_TAG_INT || bt == VEX_TAG_BOOL)) {
        return (int64_t)av == (int64_t)bv;
    }
    if ((at == VEX_TAG_INT || at == VEX_TAG_FLOAT) && (bt == VEX_TAG_INT || bt == VEX_TAG_FLOAT)) {
        double da = 0, db = 0;
        as_f64(av, at, &da);
        as_f64(bv, bt, &db);
        return da == db;
    }
    if (at == VEX_TAG_STR && bt == VEX_TAG_STR) {
        VexStr *sa = (VexStr *)(uintptr_t)av;
        VexStr *sb = (VexStr *)(uintptr_t)bv;
        if (!sa || !sb) return sa == sb;
        return sa->len == sb->len && sa->hash == sb->hash && memcmp(sa->data, sb->data, sa->len) == 0;
    }
    if (at == VEX_TAG_ARR && bt == VEX_TAG_ARR) {
        VexArr *aa = (VexArr *)(uintptr_t)av;
        VexArr *ab = (VexArr *)(uintptr_t)bv;
        if (!aa || !ab) return aa == ab;
        if (aa->len != ab->len) return false;
        for (uint32_t i = 0; i < aa->len; i++) {
            if (!values_equal(aa->vals[i], aa->tags[i], ab->vals[i], ab->tags[i])) return false;
        }
        return true;
    }
    return at == bt && av == bv;
}

int32_t vex_vm_exec_op(VexVM *vm, VexFrame *fr, uint64_t insn, bool *out_done) {
    *out_done = false;
    uint8_t  op  = vex_op(insn);
    uint8_t  dst = vex_dst(insn);
    uint8_t  a   = vex_a(insn);
    uint8_t  b   = vex_b(insn);
    int32_t  imm = vex_imm(insn);

    uint64_t *rv = &vm->vals[fr->reg_base];
    uint8_t  *rt = &vm->tags[fr->reg_base];
    VexProgram *prog = vm->prog;
    bool floor_semantics = (prog->lang == VEX_LANG_PY || prog->lang == VEX_LANG_LUA);

    switch ((VexOp)op) {
        case OP_NOP:
            fr->ip++;
            return 0;
        case OP_LOADI:
            rv[dst] = (uint64_t)(int64_t)imm;
            rt[dst] = VEX_TAG_INT;
            fr->ip++;
            return 0;
        case OP_LOADK:
            if ((uint32_t)imm >= prog->const_len) { vm_err(vm, VEX_ERR_RUNTIME, "bad const idx"); return -1; }
            rv[dst] = prog->consts[imm].val;
            rt[dst] = prog->consts[imm].tag;
            fr->ip++;
            return 0;
        case OP_LOAD_BOOL:
            rv[dst] = a ? 1 : 0;
            rt[dst] = VEX_TAG_BOOL;
            fr->ip++;
            return 0;
        case OP_LOAD_NONE:
            rv[dst] = 0;
            rt[dst] = VEX_TAG_NONE;
            fr->ip++;
            return 0;
        case OP_MOV:
            rv[dst] = rv[a];
            rt[dst] = rt[a];
            fr->ip++;
            return 0;

        case OP_ADD: {
            if (rt[a] == VEX_TAG_INT && rt[b] == VEX_TAG_INT) {
                rv[dst] = (uint64_t)((int64_t)rv[a] + (int64_t)rv[b]);
                rt[dst] = VEX_TAG_INT;
            } else if (rt[a] == VEX_TAG_STR && rt[b] == VEX_TAG_STR) {
                VexStr *sa = (VexStr *)(uintptr_t)rv[a];
                VexStr *sb = (VexStr *)(uintptr_t)rv[b];
                uint32_t al = sa ? sa->len : 0, bl = sb ? sb->len : 0;
                VexStr *ns = (VexStr *)vex_arena_alloc(&vm->arena, sizeof(VexStr) + al + bl + 1, 8);
                if (!ns) { vm_err(vm, VEX_ERR_MEM_LIMIT, "OOM string concat"); return -1; }
                ns->len = al + bl;
                if (al) memcpy(ns->data, sa->data, al);
                if (bl) memcpy(ns->data + al, sb->data, bl);
                ns->data[al + bl] = '\0';
                ns->hash = hash_bytes(ns->data, ns->len);
                rv[dst] = (uint64_t)(uintptr_t)ns;
                rt[dst] = VEX_TAG_STR;
            } else if (rt[a] == VEX_TAG_ARR && rt[b] == VEX_TAG_ARR) {
                VexArr *aa = (VexArr *)(uintptr_t)rv[a];
                VexArr *ab = (VexArr *)(uintptr_t)rv[b];
                uint32_t al = aa ? aa->len : 0, bl = ab ? ab->len : 0;
                VexArr *na = vex_arr_new(vm, al + bl);
                if (!na) return -1;
                for (uint32_t i = 0; i < al; i++) vex_arr_push(vm, na, aa->vals[i], aa->tags[i]);
                for (uint32_t i = 0; i < bl; i++) vex_arr_push(vm, na, ab->vals[i], ab->tags[i]);
                rv[dst] = (uint64_t)(uintptr_t)na;
                rt[dst] = VEX_TAG_ARR;
            } else {
                double da = 0, db = 0;
                if (!as_f64(rv[a], rt[a], &da) || !as_f64(rv[b], rt[b], &db)) {
                    vm_err(vm, VEX_ERR_TYPE, "invalid operand types for +"); return -1;
                }
                rv[dst] = vex_f64_to_u64(da + db);
                rt[dst] = VEX_TAG_FLOAT;
            }
            fr->ip++;
            return 0;
        }
        case OP_SUB: {
            if (rt[a] == VEX_TAG_INT && rt[b] == VEX_TAG_INT) {
                rv[dst] = (uint64_t)((int64_t)rv[a] - (int64_t)rv[b]);
                rt[dst] = VEX_TAG_INT;
            } else {
                double da = 0, db = 0;
                if (!as_f64(rv[a], rt[a], &da) || !as_f64(rv[b], rt[b], &db)) {
                    vm_err(vm, VEX_ERR_TYPE, "invalid operand types for -"); return -1;
                }
                rv[dst] = vex_f64_to_u64(da - db);
                rt[dst] = VEX_TAG_FLOAT;
            }
            fr->ip++;
            return 0;
        }
        case OP_MUL: {
            if (rt[a] == VEX_TAG_INT && rt[b] == VEX_TAG_INT) {
                rv[dst] = (uint64_t)((int64_t)rv[a] * (int64_t)rv[b]);
                rt[dst] = VEX_TAG_INT;
            } else if (rt[a] == VEX_TAG_STR && rt[b] == VEX_TAG_INT) {
                VexStr *sa = (VexStr *)(uintptr_t)rv[a];
                int64_t rep = (int64_t)rv[b];
                if (rep < 0) rep = 0;
                uint32_t sl = sa ? sa->len : 0;
                uint64_t total = (uint64_t)sl * (uint64_t)rep;
                if (total > (1u << 24)) { vm_err(vm, VEX_ERR_MEM_LIMIT, "string repeat too large"); return -1; }
                VexStr *ns = (VexStr *)vex_arena_alloc(&vm->arena, sizeof(VexStr) + (size_t)total + 1, 8);
                if (!ns) { vm_err(vm, VEX_ERR_MEM_LIMIT, "OOM string repeat"); return -1; }
                ns->len = (uint32_t)total;
                for (int64_t i = 0; i < rep; i++) memcpy(ns->data + i * sl, sa->data, sl);
                ns->data[total] = '\0';
                ns->hash = hash_bytes(ns->data, ns->len);
                rv[dst] = (uint64_t)(uintptr_t)ns; rt[dst] = VEX_TAG_STR;
            } else {
                double da = 0, db = 0;
                if (!as_f64(rv[a], rt[a], &da) || !as_f64(rv[b], rt[b], &db)) {
                    vm_err(vm, VEX_ERR_TYPE, "invalid operand types for *"); return -1;
                }
                rv[dst] = vex_f64_to_u64(da * db);
                rt[dst] = VEX_TAG_FLOAT;
            }
            fr->ip++;
            return 0;
        }
        case OP_DIV: {
            if (prog->lang == VEX_LANG_C || prog->lang == VEX_LANG_RUST) {
                if (rt[a] == VEX_TAG_INT && rt[b] == VEX_TAG_INT) {
                    int64_t ia = (int64_t)rv[a], ib = (int64_t)rv[b];
                    if (ib == 0) { vm_err(vm, VEX_ERR_DIV_ZERO, "division by zero"); return -1; }
                    rv[dst] = (uint64_t)((ia == INT64_MIN && ib == -1) ? INT64_MIN : (ia / ib));
                    rt[dst] = VEX_TAG_INT;
                    fr->ip++;
                    return 0;
                }
            }
            double da = 0, db = 0;
            if (!as_f64(rv[a], rt[a], &da) || !as_f64(rv[b], rt[b], &db)) {
                vm_err(vm, VEX_ERR_TYPE, "invalid operand types for /"); return -1;
            }
            if (db == 0.0) { vm_err(vm, VEX_ERR_DIV_ZERO, "division by zero"); return -1; }
            rv[dst] = vex_f64_to_u64(da / db);
            rt[dst] = VEX_TAG_FLOAT;
            fr->ip++;
            return 0;
        }
        case OP_IDIV: {
            if (rt[a] == VEX_TAG_INT && rt[b] == VEX_TAG_INT) {
                int64_t ia = (int64_t)rv[a], ib = (int64_t)rv[b];
                if (ib == 0) { vm_err(vm, VEX_ERR_DIV_ZERO, "integer division by zero"); return -1; }
                if (ia == INT64_MIN && ib == -1) { rv[dst] = (uint64_t)INT64_MIN; rt[dst] = VEX_TAG_INT; fr->ip++; return 0; }
                int64_t q = ia / ib;
                if (floor_semantics && (ia % ib != 0) && ((ia < 0) != (ib < 0))) q--;
                rv[dst] = (uint64_t)q; rt[dst] = VEX_TAG_INT;
            } else {
                double da = 0, db = 0;
                if (!as_f64(rv[a], rt[a], &da) || !as_f64(rv[b], rt[b], &db)) {
                    vm_err(vm, VEX_ERR_TYPE, "invalid operand types for //"); return -1;
                }
                if (db == 0.0) { vm_err(vm, VEX_ERR_DIV_ZERO, "division by zero"); return -1; }
                rv[dst] = vex_f64_to_u64(floor(da / db));
                rt[dst] = VEX_TAG_FLOAT;
            }
            fr->ip++;
            return 0;
        }
        case OP_MOD: {
            if (rt[a] == VEX_TAG_INT && rt[b] == VEX_TAG_INT) {
                int64_t ia = (int64_t)rv[a], ib = (int64_t)rv[b];
                if (ib == 0) { vm_err(vm, VEX_ERR_DIV_ZERO, "modulo by zero"); return -1; }
                if (ia == INT64_MIN && ib == -1) { rv[dst] = 0; rt[dst] = VEX_TAG_INT; fr->ip++; return 0; }
                int64_t r = ia % ib;
                if (floor_semantics && r != 0 && ((r < 0) != (ib < 0))) r += ib;
                rv[dst] = (uint64_t)r; rt[dst] = VEX_TAG_INT;
            } else {
                double da = 0, db = 0;
                if (!as_f64(rv[a], rt[a], &da) || !as_f64(rv[b], rt[b], &db)) {
                    vm_err(vm, VEX_ERR_TYPE, "invalid operand types for %%"); return -1;
                }
                if (db == 0.0) { vm_err(vm, VEX_ERR_DIV_ZERO, "modulo by zero"); return -1; }
                rv[dst] = vex_f64_to_u64(fmod(da, db));
                rt[dst] = VEX_TAG_FLOAT;
            }
            fr->ip++;
            return 0;
        }
        case OP_POW: {
            if (rt[a] == VEX_TAG_INT && rt[b] == VEX_TAG_INT && (int64_t)rv[b] >= 0) {
                int64_t base = (int64_t)rv[a], exp = (int64_t)rv[b], r = 1;
                while (exp > 0) { if (exp & 1) r *= base; base *= base; exp >>= 1; }
                rv[dst] = (uint64_t)r; rt[dst] = VEX_TAG_INT;
            } else {
                double da = 0, db = 0;
                if (!as_f64(rv[a], rt[a], &da) || !as_f64(rv[b], rt[b], &db)) {
                    vm_err(vm, VEX_ERR_TYPE, "invalid operand types for **"); return -1;
                }
                rv[dst] = vex_f64_to_u64(pow(da, db)); rt[dst] = VEX_TAG_FLOAT;
            }
            fr->ip++;
            return 0;
        }
        case OP_ADDI: {
            if (rt[a] == VEX_TAG_INT) {
                rv[dst] = (uint64_t)((int64_t)rv[a] + (int64_t)imm);
                rt[dst] = VEX_TAG_INT;
            } else {
                double da = 0;
                if (!as_f64(rv[a], rt[a], &da)) { vm_err(vm, VEX_ERR_TYPE, "bad type for addi"); return -1; }
                rv[dst] = vex_f64_to_u64(da + (double)imm);
                rt[dst] = VEX_TAG_FLOAT;
            }
            fr->ip++;
            return 0;
        }
        case OP_SUBI: {
            if (rt[a] == VEX_TAG_INT) {
                rv[dst] = (uint64_t)((int64_t)rv[a] - (int64_t)imm);
                rt[dst] = VEX_TAG_INT;
            } else {
                double da = 0;
                if (!as_f64(rv[a], rt[a], &da)) { vm_err(vm, VEX_ERR_TYPE, "bad type for subi"); return -1; }
                rv[dst] = vex_f64_to_u64(da - (double)imm);
                rt[dst] = VEX_TAG_FLOAT;
            }
            fr->ip++;
            return 0;
        }
        case OP_NEG: {
            if (rt[a] == VEX_TAG_INT) {
                rv[dst] = (uint64_t)(-(int64_t)rv[a]);
                rt[dst] = VEX_TAG_INT;
            } else {
                double da = 0;
                if (!as_f64(rv[a], rt[a], &da)) { vm_err(vm, VEX_ERR_TYPE, "bad type for neg"); return -1; }
                rv[dst] = vex_f64_to_u64(-da);
                rt[dst] = VEX_TAG_FLOAT;
            }
            fr->ip++;
            return 0;
        }
        case OP_NOT:
            rv[dst] = vex_is_truthy(rv[a], rt[a]) ? 0 : 1;
            rt[dst] = VEX_TAG_BOOL;
            fr->ip++;
            return 0;
        case OP_BIT_NOT: {
            int64_t ia = 0;
            if (!as_i64(rv[a], rt[a], &ia)) { vm_err(vm, VEX_ERR_TYPE, "bad type for ~"); return -1; }
            rv[dst] = (uint64_t)(~ia); rt[dst] = VEX_TAG_INT;
            fr->ip++;
            return 0;
        }
        case OP_BIT_AND:
        case OP_BIT_OR:
        case OP_BIT_XOR:
        case OP_SHL:
        case OP_SHR: {
            int64_t ia = 0, ib = 0;
            if (!as_i64(rv[a], rt[a], &ia) || !as_i64(rv[b], rt[b], &ib)) {
                vm_err(vm, VEX_ERR_TYPE, "bitwise op requires integers"); return -1;
            }
            int64_t r = 0;
            if (op == OP_BIT_AND) r = ia & ib;
            else if (op == OP_BIT_OR) r = ia | ib;
            else if (op == OP_BIT_XOR) r = ia ^ ib;
            else if (op == OP_SHL) r = (ib >= 0 && ib < 64) ? (int64_t)((uint64_t)ia << ib) : 0;
            else r = (ib >= 0 && ib < 64) ? (ia >> ib) : (ia < 0 ? -1 : 0);
            rv[dst] = (uint64_t)r; rt[dst] = VEX_TAG_INT;
            fr->ip++;
            return 0;
        }
        case OP_EQ:
            rv[dst] = values_equal(rv[a], rt[a], rv[b], rt[b]) ? 1 : 0;
            rt[dst] = VEX_TAG_BOOL;
            fr->ip++;
            return 0;
        case OP_NE:
            rv[dst] = values_equal(rv[a], rt[a], rv[b], rt[b]) ? 0 : 1;
            rt[dst] = VEX_TAG_BOOL;
            fr->ip++;
            return 0;
        case OP_LT:
        case OP_LE:
        case OP_GT:
        case OP_GE: {
            bool res = false;
            if (rt[a] == VEX_TAG_INT && rt[b] == VEX_TAG_INT) {
                int64_t ia = (int64_t)rv[a], ib = (int64_t)rv[b];
                if (op == OP_LT) res = ia < ib;
                else if (op == OP_LE) res = ia <= ib;
                else if (op == OP_GT) res = ia > ib;
                else res = ia >= ib;
            } else if (rt[a] == VEX_TAG_STR && rt[b] == VEX_TAG_STR) {
                VexStr *sa = (VexStr *)(uintptr_t)rv[a];
                VexStr *sb = (VexStr *)(uintptr_t)rv[b];
                int c = strcmp(sa ? sa->data : "", sb ? sb->data : "");
                if (op == OP_LT) res = c < 0;
                else if (op == OP_LE) res = c <= 0;
                else if (op == OP_GT) res = c > 0;
                else res = c >= 0;
            } else {
                double da = 0, db = 0;
                if (!as_f64(rv[a], rt[a], &da) || !as_f64(rv[b], rt[b], &db)) {
                    vm_err(vm, VEX_ERR_TYPE, "incomparable types"); return -1;
                }
                if (op == OP_LT) res = da < db;
                else if (op == OP_LE) res = da <= db;
                else if (op == OP_GT) res = da > db;
                else res = da >= db;
            }
            rv[dst] = res ? 1 : 0; rt[dst] = VEX_TAG_BOOL;
            fr->ip++;
            return 0;
        }
        case OP_LTI: {
            double da = 0;
            if (rt[a] == VEX_TAG_INT) {
                rv[dst] = ((int64_t)rv[a] < (int64_t)imm) ? 1 : 0;
            } else if (as_f64(rv[a], rt[a], &da)) {
                rv[dst] = (da < (double)imm) ? 1 : 0;
            } else {
                vm_err(vm, VEX_ERR_TYPE, "incomparable type for < imm"); return -1;
            }
            rt[dst] = VEX_TAG_BOOL;
            fr->ip++;
            return 0;
        }
        case OP_JMP:
            fr->ip = (uint32_t)((int32_t)fr->ip + 1 + imm);
            return 0;
        case OP_JMP_IF_FALSE:
            fr->ip = !vex_is_truthy(rv[dst], rt[dst])
                   ? (uint32_t)((int32_t)fr->ip + 1 + imm)
                   : fr->ip + 1;
            return 0;
        case OP_JMP_IF_TRUE:
            fr->ip = vex_is_truthy(rv[dst], rt[dst])
                   ? (uint32_t)((int32_t)fr->ip + 1 + imm)
                   : fr->ip + 1;
            return 0;
        case OP_JMP_LT:
        case OP_JMP_LE: {
            bool cond = false;
            if (rt[dst] == VEX_TAG_INT && rt[a] == VEX_TAG_INT) {
                cond = (op == OP_JMP_LT) ? ((int64_t)rv[dst] < (int64_t)rv[a]) : ((int64_t)rv[dst] <= (int64_t)rv[a]);
            } else {
                double d1 = 0, d2 = 0;
                if (!as_f64(rv[dst], rt[dst], &d1) || !as_f64(rv[a], rt[a], &d2)) {
                    vm_err(vm, VEX_ERR_TYPE, "incomparable loop bounds"); return -1;
                }
                cond = (op == OP_JMP_LT) ? (d1 < d2) : (d1 <= d2);
            }
            fr->ip = cond ? (uint32_t)((int32_t)fr->ip + 1 + imm) : fr->ip + 1;
            return 0;
        }
        case OP_CALL: {
            if (rt[a] != VEX_TAG_FUNC) { vm_err(vm, VEX_ERR_TYPE, "attempt to call non-function"); return -1; }
            uint32_t fidx = (uint32_t)rv[a];
            if (fidx >= prog->func_len) { vm_err(vm, VEX_ERR_RUNTIME, "bad func index"); return -1; }
            VexFunc *fn = &prog->funcs[fidx];
            if (vm->allow_jit && fn->jit_ptr && fn->arity <= 8) {
                bool all_int = true;
                int64_t args[8] = {0};
                for (uint32_t i = 0; i < fn->arity; i++) {
                    if (i < b) {
                        if (rt[dst + 1 + i] != VEX_TAG_INT && rt[dst + 1 + i] != VEX_TAG_BOOL) {
                            all_int = false;
                            break;
                        }
                        args[i] = (int64_t)rv[dst + 1 + i];
                    }
                }
                if (all_int) {
                    typedef int64_t (*JitFn8)(int64_t,int64_t,int64_t,int64_t,int64_t,int64_t,int64_t,int64_t);
                    JitFn8 jfn = (JitFn8)fn->jit_ptr;
                    int64_t res = jfn(args[0], args[1], args[2], args[3], args[4], args[5], args[6], args[7]);
                    rv[dst] = (uint64_t)res;
                    rt[dst] = fn->returns_f64 ? VEX_TAG_FLOAT : VEX_TAG_INT;
                    fr->ip++;
                    return 0;
                }
            }
            if (vm->frame_count >= VEX_MAX_FRAMES) { vm_err(vm, VEX_ERR_RUNTIME, "call stack overflow"); return -1; }
            uint32_t new_base = fr->reg_base + prog->funcs[fr->func_idx].num_regs;
            if (new_base + fn->num_regs >= VEX_MAX_STACK_REGS) {
                vm_err(vm, VEX_ERR_RUNTIME, "register stack overflow"); return -1;
            }
            /* Copy args from dst+1 .. dst+b into new frame's r0..r(arity-1) */
            for (uint32_t i = 0; i < fn->arity; i++) {
                if (i < b) {
                    vm->vals[new_base + i] = rv[dst + 1 + i];
                    vm->tags[new_base + i] = rt[dst + 1 + i];
                } else {
                    vm->vals[new_base + i] = 0;
                    vm->tags[new_base + i] = VEX_TAG_NONE;
                }
            }
            for (uint32_t i = fn->arity; i < fn->num_regs; i++) {
                vm->vals[new_base + i] = 0;
                vm->tags[new_base + i] = VEX_TAG_NONE;
            }
            fr->ip++;
            VexFrame *nf = &vm->frames[vm->frame_count++];
            nf->func_idx = fidx;
            nf->ip = fn->code_offset;
            nf->reg_base = new_base;
            nf->ret_reg = dst;
            return 0;
        }
        case OP_CALL_BUILTIN:
            exec_builtin(vm, fr, dst, (uint32_t)imm, a, b);
            if (vm->status != VEX_OK) return -1;
            fr->ip++;
            return 0;
        case OP_RET:
        case OP_RET_NONE: {
            uint64_t rval = (op == OP_RET) ? rv[dst] : 0;
            uint8_t  rtag = (op == OP_RET) ? rt[dst] : VEX_TAG_NONE;
            if (vm->frame_count <= 1) {
                vm->ret_val = rval;
                vm->ret_tag = rtag;
                *out_done = true;
                return 0;
            }
            uint32_t target_reg = fr->ret_reg;
            vm->frame_count--;
            VexFrame *caller = &vm->frames[vm->frame_count - 1];
            vm->vals[caller->reg_base + target_reg] = rval;
            vm->tags[caller->reg_base + target_reg] = rtag;
            return 0;
        }
        case OP_GET_GLOBAL:
            if ((uint32_t)imm >= VEX_MAX_GLOBALS) { vm_err(vm, VEX_ERR_RUNTIME, "bad global idx"); return -1; }
            rv[dst] = vm->global_vals[imm];
            rt[dst] = vm->global_tags[imm];
            fr->ip++;
            return 0;
        case OP_SET_GLOBAL:
            if ((uint32_t)imm >= VEX_MAX_GLOBALS) { vm_err(vm, VEX_ERR_RUNTIME, "bad global idx"); return -1; }
            vm->global_vals[imm] = rv[a];
            vm->global_tags[imm] = rt[a];
            fr->ip++;
            return 0;
        case OP_NEW_ARR: {
            VexArr *arr = vex_arr_new(vm, imm > 0 ? (uint32_t)imm : 4);
            if (!arr) return -1;
            rv[dst] = (uint64_t)(uintptr_t)arr;
            rt[dst] = VEX_TAG_ARR;
            fr->ip++;
            return 0;
        }
        case OP_ARR_PUSH: {
            if (rt[dst] != VEX_TAG_ARR) { vm_err(vm, VEX_ERR_TYPE, "arr_push on non-array"); return -1; }
            vex_arr_push(vm, (VexArr *)(uintptr_t)rv[dst], rv[a], rt[a]);
            if (vm->status != VEX_OK) return -1;
            fr->ip++;
            return 0;
        }
        case OP_NEW_MAP: {
            VexMap *m = vex_map_new(vm, 8);
            if (!m) return -1;
            rv[dst] = (uint64_t)(uintptr_t)m;
            rt[dst] = VEX_TAG_MAP;
            fr->ip++;
            return 0;
        }
        case OP_GET_IDX: {
            if (rt[a] == VEX_TAG_ARR) {
                VexArr *arr = (VexArr *)(uintptr_t)rv[a];
                int64_t idx = 0;
                if (!as_i64(rv[b], rt[b], &idx)) { vm_err(vm, VEX_ERR_TYPE, "array index must be int"); return -1; }
                if (prog->lang == VEX_LANG_LUA && idx >= 1) idx -= 1;
                else if (idx < 0 && arr) idx += (int64_t)arr->len;
                if (!arr || idx < 0 || (uint32_t)idx >= arr->len) {
                    if (prog->lang == VEX_LANG_LUA) { rv[dst] = 0; rt[dst] = VEX_TAG_NONE; fr->ip++; return 0; }
                    vm_err(vm, VEX_ERR_RUNTIME, "array index out of bounds: %lld", (long long)idx); return -1;
                }
                rv[dst] = arr->vals[idx];
                rt[dst] = arr->tags[idx];
            } else if (rt[a] == VEX_TAG_STR) {
                VexStr *st = (VexStr *)(uintptr_t)rv[a];
                int64_t idx = 0;
                if (!as_i64(rv[b], rt[b], &idx)) { vm_err(vm, VEX_ERR_TYPE, "str index must be int"); return -1; }
                if (idx < 0 && st) idx += (int64_t)st->len;
                if (!st || idx < 0 || (uint32_t)idx >= st->len) {
                    vm_err(vm, VEX_ERR_RUNTIME, "string index out of bounds"); return -1;
                }
                VexStr *ch = vex_str_new(vm, &st->data[idx], 1);
                rv[dst] = (uint64_t)(uintptr_t)ch; rt[dst] = VEX_TAG_STR;
            } else if (rt[a] == VEX_TAG_MAP) {
                VexMap *m = (VexMap *)(uintptr_t)rv[a];
                uint64_t ov = 0; uint8_t ot = VEX_TAG_NONE;
                if (vex_map_get(m, rv[b], rt[b], &ov, &ot)) {
                    rv[dst] = ov; rt[dst] = ot;
                } else {
                    rv[dst] = 0; rt[dst] = VEX_TAG_NONE;
                }
            } else {
                vm_err(vm, VEX_ERR_TYPE, "indexing unsupported type"); return -1;
            }
            fr->ip++;
            return 0;
        }
        case OP_SET_IDX: {
            if (rt[dst] == VEX_TAG_ARR) {
                VexArr *arr = (VexArr *)(uintptr_t)rv[dst];
                int64_t idx = 0;
                if (!as_i64(rv[a], rt[a], &idx)) { vm_err(vm, VEX_ERR_TYPE, "array index must be int"); return -1; }
                if (prog->lang == VEX_LANG_LUA && idx >= 1) idx -= 1;
                else if (idx < 0 && arr) idx += (int64_t)arr->len;
                if (!arr || idx < 0) { vm_err(vm, VEX_ERR_RUNTIME, "array set out of bounds"); return -1; }
                if (prog->lang == VEX_LANG_LUA && (uint32_t)idx == arr->len) {
                    vex_arr_push(vm, arr, rv[b], rt[b]);
                    fr->ip++;
                    return 0;
                }
                if ((uint32_t)idx >= arr->len) { vm_err(vm, VEX_ERR_RUNTIME, "array set out of bounds"); return -1; }
                arr->vals[idx] = rv[b];
                arr->tags[idx] = rt[b];
            } else if (rt[dst] == VEX_TAG_MAP) {
                VexMap *m = (VexMap *)(uintptr_t)rv[dst];
                vex_map_set(vm, m, rv[a], rt[a], rv[b], rt[b]);
            } else {
                vm_err(vm, VEX_ERR_TYPE, "index assignment unsupported type"); return -1;
            }
            fr->ip++;
            return 0;
        }
        case OP_LEN: {
            if (rt[a] == VEX_TAG_ARR) rv[dst] = ((VexArr *)(uintptr_t)rv[a])->len;
            else if (rt[a] == VEX_TAG_STR) rv[dst] = ((VexStr *)(uintptr_t)rv[a])->len;
            else if (rt[a] == VEX_TAG_MAP) rv[dst] = ((VexMap *)(uintptr_t)rv[a])->len;
            else { vm_err(vm, VEX_ERR_TYPE, "len on unsupported type"); return -1; }
            rt[dst] = VEX_TAG_INT;
            fr->ip++;
            return 0;
        }
        case OP_CONCAT: {
            char ba[256], bb[256];
            vex_val_to_str(vm, rv[a], rt[a], ba, sizeof(ba));
            vex_val_to_str(vm, rv[b], rt[b], bb, sizeof(bb));
            size_t la = strlen(ba), lb = strlen(bb);
            VexStr *ns = (VexStr *)vex_arena_alloc(&vm->arena, sizeof(VexStr) + la + lb + 1, 8);
            if (!ns) { vm_err(vm, VEX_ERR_MEM_LIMIT, "OOM concat"); return -1; }
            ns->len = (uint32_t)(la + lb);
            memcpy(ns->data, ba, la);
            memcpy(ns->data + la, bb, lb);
            ns->data[la + lb] = '\0';
            ns->hash = hash_bytes(ns->data, ns->len);
            rv[dst] = (uint64_t)(uintptr_t)ns; rt[dst] = VEX_TAG_STR;
            fr->ip++;
            return 0;
        }
        case OP_PRINT: {
            for (uint32_t i = 0; i < a; i++) {
                if (i > 0) vm_emit_bytes(vm, (b & 2) ? "\t" : " ", 1);
                char buf[512];
                vex_val_to_str(vm, rv[dst + i], rt[dst + i], buf, sizeof(buf));
                vm_emit_bytes(vm, buf, strlen(buf));
            }
            if (b & 1) vm_emit_bytes(vm, "\n", 1);
            fr->ip++;
            return 0;
        }
        case OP_ASSERT: {
            if (!vex_is_truthy(rv[dst], rt[dst])) {
                const char *msg = "assertion failed";
                if (imm >= 0 && (uint32_t)imm < prog->const_len && prog->consts[imm].tag == VEX_TAG_STR) {
                    VexStr *ms = (VexStr *)(uintptr_t)prog->consts[imm].val;
                    if (ms) msg = ms->data;
                }
                vm_err(vm, VEX_ERR_ASSERT, "%s", msg);
                return -1;
            }
            fr->ip++;
            return 0;
        }
        case OP_HALT:
            vm->ret_val = rv[dst];
            vm->ret_tag = rt[dst];
            *out_done = true;
            return 0;
        default:
            vm_err(vm, VEX_ERR_RUNTIME, "unknown opcode %u", op);
            return -1;
    }
}

VexStatus vex_vm_run(VexVM *vm, VexProgram *prog, const VexOptions *opts) {
    vm->prog = prog;
    vm->status = VEX_OK;
    vm->frame_count = 0;
    vm->gas_limit = opts ? opts->step_limit : 50000000ULL;
    vm->gas_remaining = (vm->gas_limit == 0) ? UINT64_MAX : vm->gas_limit;
    vm->capture_stdout = opts ? opts->capture_stdout : false;
    vm->use_asm_vm = opts ? opts->use_asm_vm : true;
    vm->allow_jit = opts ? (opts->mode == VEX_MODE_JIT || (opts->mode == VEX_MODE_AUTO && opts->step_limit == 0)) : false;
    if (vm->allow_jit) {
        vex_jit_compile_func(prog, 0);
    }

    /* Pre-populate function globals if any */
    for (uint32_t i = 0; i < prog->func_len; i++) {
        if (prog->funcs[i].name) {
            for (uint32_t g = 0; g < prog->global_len && g < VEX_MAX_GLOBALS; g++) {
                if (prog->global_names[g] && strcmp(prog->global_names[g], prog->funcs[i].name) == 0) {
                    vm->global_vals[g] = i;
                    vm->global_tags[g] = VEX_TAG_FUNC;
                }
            }
        }
    }

    VexFunc *entry = &prog->funcs[prog->entry_func];
    VexFrame *f0 = &vm->frames[vm->frame_count++];
    f0->func_idx = prog->entry_func;
    f0->ip = entry->code_offset;
    f0->reg_base = 0;
    f0->ret_reg = 0;
    for (uint32_t i = 0; i < entry->num_regs; i++) {
        vm->vals[i] = 0;
        vm->tags[i] = VEX_TAG_NONE;
    }

    while (vm->status == VEX_OK && vm->frame_count > 0) {
        VexFrame *fr = &vm->frames[vm->frame_count - 1];
        VexFunc *fn = &prog->funcs[fr->func_idx];
        uint32_t fn_end = fn->code_offset + fn->code_len;

        if (vm->use_asm_vm) {
            uint32_t out_pair[2] = { fr->ip, 0 };
            int32_t rc = vex_asm_run(
                prog->code,
                fr->ip,
                fn_end,
                &vm->vals[fr->reg_base],
                &vm->tags[fr->reg_base],
                &vm->gas_remaining,
                vm,
                out_pair
            );
            fr->ip = out_pair[0];
            if (rc == 0) {
                /* OP_HALT or end of function */
                uint32_t dst_reg = out_pair[1];
                vm->ret_val = vm->vals[fr->reg_base + dst_reg];
                vm->ret_tag = vm->tags[fr->reg_base + dst_reg];
                if (vm->frame_count <= 1) break;
                vm->frame_count--;
                continue;
            }
            if (rc == 2) {
                vm_err(vm, VEX_ERR_STEP_LIMIT, "execution step limit (%llu) exceeded", (unsigned long long)vm->gas_limit);
                break;
            }
            /* rc == 1: execute the slow opcode at fr->ip */
            if (fr->ip >= fn_end) {
                if (vm->frame_count <= 1) break;
                vm->frame_count--;
                continue;
            }
            if (vm->gas_remaining != UINT64_MAX) {
                if (vm->gas_remaining == 0) {
                    vm_err(vm, VEX_ERR_STEP_LIMIT, "execution step limit exceeded");
                    break;
                }
                vm->gas_remaining--;
            }
            bool done = false;
            if (vex_vm_exec_op(vm, fr, prog->code[fr->ip], &done) != 0) break;
            if (done) break;
        } else {
            if (fr->ip >= fn_end) {
                if (vm->frame_count <= 1) break;
                vm->frame_count--;
                continue;
            }
            if (vm->gas_remaining != UINT64_MAX) {
                if (vm->gas_remaining == 0) {
                    vm_err(vm, VEX_ERR_STEP_LIMIT, "execution step limit exceeded");
                    break;
                }
                vm->gas_remaining--;
            }
            bool done = false;
            if (vex_vm_exec_op(vm, fr, prog->code[fr->ip], &done) != 0) break;
            if (done) break;
        }
    }

    if (vm->gas_limit != 0) {
        vm->steps_executed = vm->gas_limit - vm->gas_remaining;
    }
    return vm->status;
}
