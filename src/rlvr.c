#include "vex.h"
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double rlvr_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec * 1e-3;
}

/* Lightweight zero-dependency JSON field extractor */
static const char *skip_ws(const char *p) {
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

static char *parse_json_str(VexArena *a, const char **pp, size_t *out_len) {
    const char *p = skip_ws(*pp);
    if (*p != '"') return NULL;
    p++;
    const char *scan = p;
    size_t max_len = 0;
    while (*scan && *scan != '"') {
        if (*scan == '\\' && scan[1]) { scan += 2; max_len++; }
        else { scan++; max_len++; }
    }
    char *buf = (char *)vex_arena_alloc(a, max_len + 1, 1);
    if (!buf) return NULL;
    size_t len = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            char e = *p++;
            if (e == 'n') buf[len++] = '\n';
            else if (e == 't') buf[len++] = '\t';
            else if (e == 'r') buf[len++] = '\r';
            else if (e == '\\') buf[len++] = '\\';
            else if (e == '"') buf[len++] = '"';
            else if (e == '/') buf[len++] = '/';
            else buf[len++] = e;
        } else {
            buf[len++] = *p++;
        }
    }
    if (*p == '"') p++;
    buf[len] = '\0';
    *pp = p;
    if (out_len) *out_len = len;
    return buf;
}

static const char *skip_json_val(const char *p) {
    p = skip_ws(p);
    if (*p == '"') {
        p++;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) p += 2;
            else p++;
        }
        if (*p == '"') p++;
        return p;
    }
    if (*p == '{' || *p == '[') {
        char open = *p, close = (open == '{') ? '}' : ']';
        int d = 1;
        p++;
        while (*p && d > 0) {
            if (*p == '"') { p = skip_json_val(p); continue; }
            if (*p == open) d++;
            else if (*p == close) d--;
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) p++;
    return p;
}

typedef struct {
    const char *id;
    const char *kind; /* "math" or "code" */
    const char *lang;
    const char *pred;
    const char *truth;
    const char *code;
    const char *tests_joined;
    const char *expected_stdout;
    bool        order_insensitive;
} RlvrTask;

typedef struct {
    char   id[128];
    double reward;
    bool   passed;
    double us;
    char   backend[32];
    char   reason[128];
} RlvrOut;

static void parse_rlvr_line(VexArena *a, const char *line, RlvrTask *task) {
    memset(task, 0, sizeof(*task));
    const char *p = skip_ws(line);
    if (*p != '{') return;
    p++;
    while (*p) {
        p = skip_ws(p);
        if (*p == '}' || *p == '\0') break;
        if (*p == ',') { p++; continue; }
        size_t klen = 0;
        char *key = parse_json_str(a, &p, &klen);
        if (!key) break;
        p = skip_ws(p);
        if (*p == ':') p++;
        p = skip_ws(p);

        if (strcmp(key, "id") == 0) {
            if (*p == '"') task->id = parse_json_str(a, &p, NULL);
            else {
                const char *st = p;
                while (*p && *p != ',' && *p != '}' && !isspace((unsigned char)*p)) p++;
                task->id = vex_arena_strdup(a, st, (size_t)(p - st));
            }
        } else if (strcmp(key, "kind") == 0 && *p == '"') {
            task->kind = parse_json_str(a, &p, NULL);
        } else if (strcmp(key, "lang") == 0 && *p == '"') {
            task->lang = parse_json_str(a, &p, NULL);
        } else if ((strcmp(key, "pred") == 0 || strcmp(key, "answer") == 0 || strcmp(key, "response") == 0) && *p == '"') {
            task->pred = parse_json_str(a, &p, NULL);
        } else if ((strcmp(key, "truth") == 0 || strcmp(key, "ground_truth") == 0 || strcmp(key, "target") == 0) && *p == '"') {
            task->truth = parse_json_str(a, &p, NULL);
        } else if (strcmp(key, "code") == 0 && *p == '"') {
            task->code = parse_json_str(a, &p, NULL);
        } else if (strcmp(key, "expected_stdout") == 0 && *p == '"') {
            task->expected_stdout = parse_json_str(a, &p, NULL);
        } else if (strcmp(key, "order_insensitive") == 0) {
            task->order_insensitive = (strncmp(p, "true", 4) == 0);
            p = skip_json_val(p);
        } else if (strcmp(key, "tests") == 0) {
            if (*p == '"') {
                task->tests_joined = parse_json_str(a, &p, NULL);
            } else if (*p == '[') {
                p++;
                size_t cap = 512, len = 0;
                char *joined = (char *)vex_arena_alloc(a, cap, 1);
                while (*p) {
                    p = skip_ws(p);
                    if (*p == ']') { p++; break; }
                    if (*p == ',') { p++; continue; }
                    size_t tl = 0;
                    char *ts = parse_json_str(a, &p, &tl);
                    if (!ts) { p = skip_json_val(p); continue; }
                    if (len + tl + 2 > cap) {
                        size_t nc = cap * 2 + tl + 2;
                        char *nb = (char *)vex_arena_alloc(a, nc, 1);
                        if (!nb) break;
                        memcpy(nb, joined, len);
                        joined = nb; cap = nc;
                    }
                    memcpy(joined + len, ts, tl);
                    len += tl;
                    joined[len++] = '\n';
                }
                if (joined) joined[len] = '\0';
                task->tests_joined = joined;
            } else {
                p = skip_json_val(p);
            }
        } else {
            p = skip_json_val(p);
        }
    }
}

static VexLang parse_lang_str(const char *s, const char *code) {
    if (s) {
        if (strcmp(s, "py") == 0 || strcmp(s, "python") == 0) return VEX_LANG_PY;
        if (strcmp(s, "js") == 0 || strcmp(s, "ts") == 0 || strcmp(s, "javascript") == 0) return VEX_LANG_JS;
        if (strcmp(s, "c") == 0) return VEX_LANG_C;
        if (strcmp(s, "cpp") == 0 || strcmp(s, "c++") == 0) return VEX_LANG_CPP;
        if (strcmp(s, "lua") == 0) return VEX_LANG_LUA;
        if (strcmp(s, "rs") == 0 || strcmp(s, "rust") == 0) return VEX_LANG_RUST;
        if (strcmp(s, "go") == 0) return VEX_LANG_GO;
        if (strcmp(s, "rb") == 0 || strcmp(s, "ruby") == 0) return VEX_LANG_RUBY;
        if (strcmp(s, "java") == 0) return VEX_LANG_JAVA;
        if (strcmp(s, "kt") == 0 || strcmp(s, "kotlin") == 0) return VEX_LANG_KOTLIN;
        if (strcmp(s, "cs") == 0 || strcmp(s, "csharp") == 0) return VEX_LANG_CSHARP;
        if (strcmp(s, "zig") == 0) return VEX_LANG_ZIG;
        if (strcmp(s, "sh") == 0 || strcmp(s, "bash") == 0) return VEX_LANG_SH;
        if (strcmp(s, "math") == 0) return VEX_LANG_MATH;
    }
    return vex_detect_lang(NULL, code, code ? strlen(code) : 0);
}

static void eval_rlvr_line(VexVM *vm, const char *line, uint64_t step_limit, bool allow_jit, RlvrOut *out) {
    double t0 = rlvr_now_us();
    memset(out, 0, sizeof(*out));
    vex_vm_reset(vm);

    RlvrTask task;
    parse_rlvr_line(&vm->arena, line, &task);
    snprintf(out->id, sizeof(out->id), "%s", task.id ? task.id : "");

    bool is_math = (task.kind && strcmp(task.kind, "math") == 0) || (!task.code && task.pred && task.truth);
    if (is_math) {
        if (!task.pred || !task.truth) {
            out->reward = 0.0; out->passed = false;
            snprintf(out->backend, sizeof(out->backend), "math-rat");
            snprintf(out->reason, sizeof(out->reason), "missing_pred_or_truth");
            out->us = rlvr_now_us() - t0;
            return;
        }
        VexMathVerifyResult mr;
        vex_rlvr_verify_math(&vm->arena, task.pred, task.truth, task.order_insensitive, &mr);
        out->reward = mr.score;
        out->passed = mr.equivalent;
        snprintf(out->backend, sizeof(out->backend), "math-rat");
        snprintf(out->reason, sizeof(out->reason), "%s", mr.reason);
        out->us = rlvr_now_us() - t0;
        return;
    }

    /* Code verification */
    if (!task.code) {
        out->reward = 0.0; out->passed = false;
        snprintf(out->backend, sizeof(out->backend), "vm");
        snprintf(out->reason, sizeof(out->reason), "missing_code");
        out->us = rlvr_now_us() - t0;
        return;
    }
    size_t clen = strlen(task.code);
    size_t tlen = task.tests_joined ? strlen(task.tests_joined) : 0;
    size_t total = clen + (tlen ? tlen + 1 : 0);
    char *full = (char *)vex_arena_alloc(&vm->arena, total + 1, 1);
    memcpy(full, task.code, clen);
    if (tlen) {
        full[clen] = '\n';
        memcpy(full + clen + 1, task.tests_joined, tlen);
    }
    full[total] = '\0';

    VexLang lang = parse_lang_str(task.lang, full);
    char err[256] = {0};
    VexProgram *prog = NULL;
    if (!vex_compile(&vm->arena, full, total, lang, &prog, err, sizeof(err))) {
        out->reward = 0.0; out->passed = false;
        snprintf(out->backend, sizeof(out->backend), "compiler");
        snprintf(out->reason, sizeof(out->reason), "compile_error: %.96s", err);
        out->us = rlvr_now_us() - t0;
        return;
    }

    VexOptions opts = {
        .lang = lang,
        .mode = allow_jit ? VEX_MODE_JIT : VEX_MODE_INTERP,
        .mem_bytes = vm->arena.cap,
        .step_limit = step_limit,
        .capture_stdout = true,
        .use_asm_vm = true,
        .emit_elf_path = NULL
    };

    VexStatus st = vex_vm_run(vm, prog, &opts);
    vex_jit_free_program(prog);

    if (st != VEX_OK) {
        out->reward = 0.0; out->passed = false;
        snprintf(out->backend, sizeof(out->backend), "arm64-asm-vm");
        snprintf(out->reason, sizeof(out->reason), "%s", vm->error_msg[0] ? vm->error_msg : "runtime_error");
        out->us = rlvr_now_us() - t0;
        return;
    }

    if (task.expected_stdout) {
        const char *got = vm->out_buf ? vm->out_buf : "";
        size_t gl = strlen(got), el = strlen(task.expected_stdout);
        while (gl > 0 && (got[gl - 1] == '\n' || got[gl - 1] == '\r' || got[gl - 1] == ' ')) gl--;
        while (el > 0 && (task.expected_stdout[el - 1] == '\n' || task.expected_stdout[el - 1] == '\r' || task.expected_stdout[el - 1] == ' ')) el--;
        bool match = (gl == el && memcmp(got, task.expected_stdout, gl) == 0);
        out->reward = match ? 1.0 : 0.0;
        out->passed = match;
        snprintf(out->backend, sizeof(out->backend), allow_jit ? "arm64-jit" : "arm64-asm-vm");
        snprintf(out->reason, sizeof(out->reason), match ? "stdout_match" : "stdout_mismatch");
    } else {
        out->reward = 1.0;
        out->passed = true;
        snprintf(out->backend, sizeof(out->backend), allow_jit ? "arm64-jit" : "arm64-asm-vm");
        snprintf(out->reason, sizeof(out->reason), "tests_passed");
    }
    out->us = rlvr_now_us() - t0;
}

static void print_json_escaped(FILE *fp, const char *s) {
    fputc('"', fp);
    for (; *s; s++) {
        if (*s == '"') fputs("\\\"", fp);
        else if (*s == '\\') fputs("\\\\", fp);
        else if (*s == '\n') fputs("\\n", fp);
        else if (*s == '\r') fputs("\\r", fp);
        else if ((unsigned char)*s >= 0x20) fputc(*s, fp);
    }
    fputc('"', fp);
}

typedef struct {
    char     **lines;
    RlvrOut   *outs;
    int        count;
    int        tid;
    int        nthreads;
    uint64_t   step_limit;
    size_t     mem_bytes;
    bool       allow_jit;
} WorkerArgs;

static void *rlvr_worker(void *arg) {
    WorkerArgs *wa = (WorkerArgs *)arg;
    VexVM vm;
    vex_vm_init(&vm, wa->mem_bytes);
    for (int i = wa->tid; i < wa->count; i += wa->nthreads) {
        eval_rlvr_line(&vm, wa->lines[i], wa->step_limit, wa->allow_jit, &wa->outs[i]);
    }
    vex_vm_destroy(&vm);
    return NULL;
}

int vex_rlvr_run_jsonl(FILE *in_fp, FILE *out_fp, int num_threads, uint64_t step_limit, size_t mem_bytes, bool allow_jit) {
    if (mem_bytes == 0) mem_bytes = 1024 * 1024;
    if (step_limit == 0) step_limit = 10000000ULL;
    if (num_threads < 1) num_threads = 1;

    char *line = NULL;
    size_t lcap = 0;

    if (num_threads == 1) {
        VexVM vm;
        vex_vm_init(&vm, mem_bytes);
        RlvrOut out;
        ssize_t nread;
        while ((nread = getline(&line, &lcap, in_fp)) != -1) {
            const char *p = skip_ws(line);
            if (*p == '\0') continue;
            eval_rlvr_line(&vm, p, step_limit, allow_jit, &out);
            fprintf(out_fp, "{\"id\":");
            print_json_escaped(out_fp, out.id);
            fprintf(out_fp, ",\"reward\":%.1f,\"passed\":%s,\"us\":%.2f,\"backend\":",
                    out.reward, out.passed ? "true" : "false", out.us);
            print_json_escaped(out_fp, out.backend);
            fprintf(out_fp, ",\"reason\":");
            print_json_escaped(out_fp, out.reason);
            fprintf(out_fp, "}\n");
            fflush(out_fp);
        }
        free(line);
        vex_vm_destroy(&vm);
        return 0;
    }

    /* Multi-threaded chunked processing */
    enum { CHUNK = 512 };
    char **lines = (char **)calloc(CHUNK, sizeof(char *));
    RlvrOut *outs = (RlvrOut *)calloc(CHUNK, sizeof(RlvrOut));
    int count = 0;
    ssize_t nread;

    while (1) {
        count = 0;
        while (count < CHUNK && (nread = getline(&line, &lcap, in_fp)) != -1) {
            const char *p = skip_ws(line);
            if (*p == '\0') continue;
            lines[count++] = strdup(p);
        }
        if (count == 0) break;

        int nt = (count < num_threads) ? count : num_threads;
        pthread_t *tids = (pthread_t *)calloc((size_t)nt, sizeof(pthread_t));
        WorkerArgs *was = (WorkerArgs *)calloc((size_t)nt, sizeof(WorkerArgs));
        for (int t = 0; t < nt; t++) {
            was[t] = (WorkerArgs){ lines, outs, count, t, nt, step_limit, mem_bytes, allow_jit };
            pthread_create(&tids[t], NULL, rlvr_worker, &was[t]);
        }
        for (int t = 0; t < nt; t++) pthread_join(tids[t], NULL);
        for (int i = 0; i < count; i++) {
            fprintf(out_fp, "{\"id\":");
            print_json_escaped(out_fp, outs[i].id);
            fprintf(out_fp, ",\"reward\":%.1f,\"passed\":%s,\"us\":%.2f,\"backend\":",
                    outs[i].reward, outs[i].passed ? "true" : "false", outs[i].us);
            print_json_escaped(out_fp, outs[i].backend);
            fprintf(out_fp, ",\"reason\":");
            print_json_escaped(out_fp, outs[i].reason);
            fprintf(out_fp, "}\n");
            free(lines[i]);
        }
        fflush(out_fp);
        free(tids);
        free(was);
    }
    free(line);
    free(lines);
    free(outs);
    return 0;
}
