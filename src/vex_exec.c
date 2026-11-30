#include "vex.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec * 1e-3;
}

static bool try_toolchain_fallback(const char *src, size_t len, VexLang lang, VexExecResult *res, bool capture) {
    const char *tbase = getenv("TMPDIR");
    if (!tbase || !tbase[0]) tbase = "/data/user/0/com.agy/files/usr/tmp";
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/vex_fb_XXXXXX", tbase);
    if (!mkdtemp(tmp_dir)) {
        snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/vex_fb_XXXXXX");
        if (!mkdtemp(tmp_dir)) return false;
    }
    char src_path[256], bin_path[256], cmd[640];
    const char *ext = (lang == VEX_LANG_PY) ? "py" : (lang == VEX_LANG_C) ? "c" :
                      (lang == VEX_LANG_CPP) ? "cpp" : (lang == VEX_LANG_RUST) ? "rs" :
                      (lang == VEX_LANG_ZIG) ? "zig" : (lang == VEX_LANG_SH) ? "sh" : NULL;
    if (!ext) { rmdir(tmp_dir); return false; }
    snprintf(src_path, sizeof(src_path), "%s/prog.%s", tmp_dir, ext);
    snprintf(bin_path, sizeof(bin_path), "%s/prog.bin", tmp_dir);
    FILE *fp = fopen(src_path, "wb");
    if (!fp) { rmdir(tmp_dir); return false; }
    fwrite(src, 1, len, fp);
    fclose(fp);

    const char *tool = NULL;
    if (lang == VEX_LANG_PY) {
        snprintf(cmd, sizeof(cmd), "python3 \"%s\"", src_path); tool = "toolchain:python3";
    } else if (lang == VEX_LANG_SH) {
        snprintf(cmd, sizeof(cmd), "bash \"%s\"", src_path); tool = "toolchain:bash";
    } else if (lang == VEX_LANG_C) {
        snprintf(cmd, sizeof(cmd), "clang -O2 \"%s\" -lm -o \"%s\" && \"%s\"", src_path, bin_path, bin_path); tool = "toolchain:clang";
    } else if (lang == VEX_LANG_CPP) {
        snprintf(cmd, sizeof(cmd), "clang++ -O2 \"%s\" -lm -o \"%s\" && \"%s\"", src_path, bin_path, bin_path); tool = "toolchain:clang++";
    } else if (lang == VEX_LANG_RUST) {
        snprintf(cmd, sizeof(cmd), "rustc -O \"%s\" -o \"%s\" && \"%s\"", src_path, bin_path, bin_path); tool = "toolchain:rustc";
    } else if (lang == VEX_LANG_ZIG) {
        snprintf(cmd, sizeof(cmd), "zig run \"%s\"", src_path); tool = "toolchain:zig";
    }
    double t0 = now_us();
    FILE *pp = popen(cmd, "r");
    bool ok = false;
    if (pp) {
        size_t cap = 1024, olen = 0;
        char *obuf = capture ? (char *)malloc(cap) : NULL;
        char chunk[512];
        size_t nr;
        while ((nr = fread(chunk, 1, sizeof(chunk), pp)) > 0) {
            if (capture && obuf) {
                if (olen + nr + 1 > cap) { cap = (cap + nr) * 2; obuf = (char *)realloc(obuf, cap); }
                memcpy(obuf + olen, chunk, nr); olen += nr;
            } else {
                fwrite(chunk, 1, nr, stdout);
            }
        }
        int st = pclose(pp);
        if (st == 0) {
            ok = true;
            res->status = VEX_OK;
            res->backend_used = tool;
            res->exec_us = now_us() - t0;
            if (capture && obuf) { obuf[olen] = '\0'; res->stdout_str = obuf; res->stdout_len = olen; }
        } else {
            free(obuf);
        }
    }
    unlink(src_path); unlink(bin_path); rmdir(tmp_dir);
    return ok;
}

void vex_exec(const char *src, size_t len, const VexOptions *opts_in, VexExecResult *res) {
    memset(res, 0, sizeof(*res));
    VexOptions opts = {
        .lang = VEX_LANG_AUTO,
        .mode = VEX_MODE_AUTO,
        .mem_bytes = 1024 * 1024,
        .step_limit = 0,
        .capture_stdout = false,
        .use_asm_vm = true,
        .emit_elf_path = NULL
    };
    if (opts_in) opts = *opts_in;
    if (opts.mem_bytes == 0) opts.mem_bytes = 1024 * 1024;

    VexLang lang = (opts.lang == VEX_LANG_AUTO) ? vex_detect_lang(NULL, src, len) : opts.lang;
    res->detected_lang = lang;

    /* Special fast path: pure MATH mode evaluation if no statements/print/def */
    if (lang == VEX_LANG_MATH && !opts.emit_elf_path &&
        !strstr(src, "print") && !strstr(src, "def ") && !strstr(src, "assert")) {
        VexArena a;
        vex_arena_init(&a, opts.mem_bytes);
        double t0 = now_us();
        VexRat rat;
        double f64 = 0;
        bool is_exact = false;
        char err[256] = {0};
        bool ok = vex_math_eval_exact(&a, src, &rat, &f64, &is_exact, err, sizeof(err));
        double t1 = now_us();
        res->compile_us = (t1 - t0) * 0.5;
        res->exec_us = (t1 - t0) * 0.5;
        res->peak_mem_bytes = a.peak;
        res->backend_used = "exact-math-rat";
        if (ok) {
            res->status = VEX_OK;
            char *s = is_exact ? vex_rat_to_str(&a, &rat) : NULL;
            if (opts.capture_stdout) {
                if (is_exact && s) {
                    res->stdout_len = strlen(s);
                    res->stdout_str = (char *)malloc(res->stdout_len + 2);
                    memcpy(res->stdout_str, s, res->stdout_len);
                    res->stdout_str[res->stdout_len++] = '\n';
                    res->stdout_str[res->stdout_len] = '\0';
                } else {
                    res->stdout_str = (char *)malloc(64);
                    res->stdout_len = (size_t)snprintf(res->stdout_str, 64, "%.15g\n", f64);
                }
            } else {
                if (is_exact && s) printf("%s\n", s);
                else printf("%.15g\n", f64);
            }
            res->ret_tag = VEX_TAG_FLOAT;
            res->ret_val = vex_f64_to_u64(f64);
            vex_arena_free(&a);
            return;
        }
        vex_arena_free(&a);
        /* Fall through to general compiler if expression has statements */
    }

    VexVM vm;
    vex_vm_init(&vm, opts.mem_bytes);
    vm.capture_stdout = opts.capture_stdout;
    vm.use_asm_vm = opts.use_asm_vm;

    double tc0 = now_us();
    VexProgram *prog = NULL;
    if (!vex_compile(&vm.arena, src, len, lang, &prog, res->error_msg, sizeof(res->error_msg))) {
        res->compile_us = now_us() - tc0;
        vex_vm_destroy(&vm);
        if (opts.allow_fallback && !opts.emit_elf_path &&
            try_toolchain_fallback(src, len, lang, res, opts.capture_stdout)) {
            return;
        }
        res->status = VEX_ERR_COMPILE;
        res->backend_used = "compiler";
        return;
    }
    res->compile_us = now_us() - tc0;

    if (opts.emit_elf_path) {
        double te0 = now_us();
        if (!vex_emit_elf64(prog, opts.emit_elf_path, res->error_msg, sizeof(res->error_msg))) {
            res->status = VEX_ERR_COMPILE;
        } else {
            res->status = VEX_OK;
        }
        res->exec_us = now_us() - te0;
        res->peak_mem_bytes = vm.arena.peak;
        res->backend_used = "arm64-elf64-aot";
        vex_vm_destroy(&vm);
        return;
    }

    double te0 = now_us();
    bool ran_jit = false;
    if (opts.mode == VEX_MODE_JIT || (opts.mode == VEX_MODE_AUTO && opts.step_limit == 0)) {
        VexStatus jst = VEX_OK;
        if (vex_jit_run(&vm, prog, &jst)) {
            ran_jit = true;
            res->status = jst;
            res->backend_used = "arm64-jit";
        }
    }

    if (!ran_jit) {
        res->status = vex_vm_run(&vm, prog, &opts);
        bool any_jit = false;
        for (uint32_t i = 0; i < prog->func_len; i++) {
            if (prog->funcs[i].jit_ptr && i != prog->entry_func) any_jit = true;
        }
        if (any_jit && vm.allow_jit) res->backend_used = opts.use_asm_vm ? "arm64-asm+jit" : "c-vm+jit";
        else res->backend_used = opts.use_asm_vm ? "arm64-asm-vm" : "c-vm";
    }
    res->exec_us = now_us() - te0;

    vex_jit_free_program(prog);

    res->ret_val = vm.ret_val;
    res->ret_tag = vm.ret_tag;
    res->steps_executed = vm.steps_executed;
    res->peak_mem_bytes = vm.arena.peak;
    if (res->status != VEX_OK && vm.error_msg[0]) {
        snprintf(res->error_msg, sizeof(res->error_msg), "%s", vm.error_msg);
    }
    if (opts.capture_stdout && vm.out_buf) {
        res->stdout_str = vm.out_buf;
        res->stdout_len = vm.out_len;
        vm.out_buf = NULL;
    }
    vex_vm_destroy(&vm);
}

void vex_exec_result_free(VexExecResult *res) {
    if (res && res->stdout_str) {
        free(res->stdout_str);
        res->stdout_str = NULL;
        res->stdout_len = 0;
    }
}

/* Thread-local reusable VM + Arena for ultra-fast RLVR FFI */
static _Thread_local VexVM tl_vm;
static _Thread_local bool  tl_vm_init = false;

static VexVM *get_tl_vm(void) {
    if (!tl_vm_init) {
        vex_vm_init(&tl_vm, 1024 * 1024);
        tl_vm_init = true;
    } else {
        vex_vm_reset(&tl_vm);
    }
    return &tl_vm;
}

double vex_ffi_verify_math(const char *pred, const char *truth, int order_insensitive) {
    if (!pred || !truth) return 0.0;
    VexVM *vm = get_tl_vm();
    VexMathVerifyResult r;
    vex_rlvr_verify_math(&vm->arena, pred, truth, order_insensitive != 0, &r);
    return r.score;
}

double vex_ffi_verify_code(const char *lang_str, const char *code, const char *tests, uint64_t step_limit, int use_jit) {
    if (!code) return 0.0;
    VexLang lang = VEX_LANG_AUTO;
    if (lang_str) {
        if (strcmp(lang_str, "py") == 0 || strcmp(lang_str, "python") == 0) lang = VEX_LANG_PY;
        else if (strcmp(lang_str, "js") == 0 || strcmp(lang_str, "ts") == 0) lang = VEX_LANG_JS;
        else if (strcmp(lang_str, "c") == 0) lang = VEX_LANG_C;
        else if (strcmp(lang_str, "lua") == 0) lang = VEX_LANG_LUA;
        else if (strcmp(lang_str, "rs") == 0 || strcmp(lang_str, "rust") == 0) lang = VEX_LANG_RUST;
    }
    size_t clen = strlen(code);
    size_t tlen = tests ? strlen(tests) : 0;
    size_t total = clen + (tlen ? tlen + 1 : 0);

    VexVM *vm = get_tl_vm();
    char *full = (char *)vex_arena_alloc(&vm->arena, total + 1, 1);
    if (!full) return 0.0;
    memcpy(full, code, clen);
    if (tlen) {
        full[clen] = '\n';
        memcpy(full + clen + 1, tests, tlen);
    }
    full[total] = '\0';

    if (lang == VEX_LANG_AUTO) lang = vex_detect_lang(NULL, full, total);
    char err[256] = {0};
    VexProgram *prog = NULL;
    if (!vex_compile(&vm->arena, full, total, lang, &prog, err, sizeof(err))) {
        return 0.0;
    }
    VexOptions opts = {
        .lang = lang,
        .mode = use_jit ? VEX_MODE_JIT : VEX_MODE_INTERP,
        .mem_bytes = 1024 * 1024,
        .step_limit = step_limit ? step_limit : 10000000ULL,
        .capture_stdout = true,
        .use_asm_vm = true,
        .emit_elf_path = NULL
    };
    VexStatus st = vex_vm_run(vm, prog, &opts);
    vex_jit_free_program(prog);
    return (st == VEX_OK) ? 1.0 : 0.0;
}

int vex_ffi_verify_math_batch(const char **preds, const char **truths, int n, int order_insensitive, double *out_scores) {
    if (!preds || !truths || !out_scores || n <= 0) return 0;
    VexVM *vm = get_tl_vm();
    int passed = 0;
    for (int i = 0; i < n; i++) {
        vex_vm_reset(vm);
        VexMathVerifyResult r;
        vex_rlvr_verify_math(&vm->arena, preds[i] ? preds[i] : "", truths[i] ? truths[i] : "", order_insensitive != 0, &r);
        out_scores[i] = r.score;
        if (r.equivalent) passed++;
    }
    return passed;
}

int vex_ffi_verify_code_batch(const char *lang_str, const char **codes, const char **tests, int n, uint64_t step_limit, int use_jit, double *out_scores) {
    if (!codes || !out_scores || n <= 0) return 0;
    int passed = 0;
    for (int i = 0; i < n; i++) {
        double s = vex_ffi_verify_code(lang_str, codes[i], tests ? tests[i] : "", step_limit, use_jit);
        out_scores[i] = s;
        if (s > 0.5) passed++;
    }
    return passed;
}
