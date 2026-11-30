#include "vex.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec * 1e-3;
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
        res->status = VEX_ERR_COMPILE;
        res->peak_mem_bytes = vm.arena.peak;
        res->backend_used = "compiler";
        vex_vm_destroy(&vm);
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
