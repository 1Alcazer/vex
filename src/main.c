#include "vex.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void print_help(void) {
    printf(
        "vex v%s - Ultra-lightweight 2-in-1 AArch64 Compiler/Interpreter & RLVR Verifier\n"
        "\n"
        "Usage:\n"
        "  vex <file> [options]                     Run file (auto-detects language & JIT/VM)\n"
        "  vex run <file> [options]                 Run file\n"
        "  vex eval <code_or_math> [options]        Evaluate inline snippet or math/LaTeX\n"
        "  vex build <file> -o <out> [options]      Compile AOT to tiny standalone ARM64 ELF64 binary\n"
        "  vex verify-math <pred> <truth> [opts]    Verify math/LaTeX equivalence (RLVR)\n"
        "  vex rlvr [options]                       Stream JSONL rollouts on stdin -> rewards on stdout\n"
        "  vex bench                                Run built-in speed & memory microbenchmarks\n"
        "\n"
        "Options:\n"
        "  --lang auto|py|js|ts|c|cpp|lua|rs|go|rb|java|kt|cs|zig|sh|math|vex\n"
        "  --mode auto|interp|jit                   Execution backend (default: auto)\n"
        "  --mem <size>                             Arena limit e.g. 64K, 1M, 8M (default: 1M)\n"
        "  --steps <N>                              Deterministic VM step/gas limit (0=unlimited)\n"
        "  --no-asm                                 Use C VM loop instead of AArch64 asm kernel\n"
        "  --fallback                               Fallback to system toolchain for external libs\n"
        "  --threads <N>                            Worker threads for 'vex rlvr' (default: 1)\n"
        "  --jit                                    Allow AArch64 JIT inside 'vex rlvr'\n"
        "  --order-insensitive                      Order-insensitive tuple check for verify-math\n"
        "  --stats                                  Print compile/exec time, memory, and backend\n"
        "  -o <path>                                Output path for 'vex build'\n"
        "  -h, --help                               Show help\n"
        "  -v, --version                            Show version\n",
        VEX_VERSION
    );
}

static VexLang parse_lang(const char *s) {
    if (!s) return VEX_LANG_AUTO;
    if (strcmp(s, "auto") == 0) return VEX_LANG_AUTO;
    if (strcmp(s, "py") == 0 || strcmp(s, "python") == 0) return VEX_LANG_PY;
    if (strcmp(s, "js") == 0 || strcmp(s, "ts") == 0 || strcmp(s, "javascript") == 0) return VEX_LANG_JS;
    if (strcmp(s, "c") == 0) return VEX_LANG_C;
    if (strcmp(s, "cpp") == 0 || strcmp(s, "c++") == 0 || strcmp(s, "cc") == 0) return VEX_LANG_CPP;
    if (strcmp(s, "lua") == 0) return VEX_LANG_LUA;
    if (strcmp(s, "rs") == 0 || strcmp(s, "rust") == 0) return VEX_LANG_RUST;
    if (strcmp(s, "go") == 0 || strcmp(s, "golang") == 0) return VEX_LANG_GO;
    if (strcmp(s, "rb") == 0 || strcmp(s, "ruby") == 0) return VEX_LANG_RUBY;
    if (strcmp(s, "java") == 0) return VEX_LANG_JAVA;
    if (strcmp(s, "kt") == 0 || strcmp(s, "kotlin") == 0) return VEX_LANG_KOTLIN;
    if (strcmp(s, "cs") == 0 || strcmp(s, "csharp") == 0) return VEX_LANG_CSHARP;
    if (strcmp(s, "zig") == 0) return VEX_LANG_ZIG;
    if (strcmp(s, "sh") == 0 || strcmp(s, "bash") == 0) return VEX_LANG_SH;
    if (strcmp(s, "math") == 0 || strcmp(s, "tex") == 0) return VEX_LANG_MATH;
    if (strcmp(s, "vex") == 0) return VEX_LANG_VEX;
    return VEX_LANG_AUTO;
}

static size_t parse_mem_size(const char *s) {
    char *end = NULL;
    double v = strtod(s, &end);
    if (*end == 'k' || *end == 'K') v *= 1024.0;
    else if (*end == 'm' || *end == 'M') v *= 1024.0 * 1024.0;
    else if (*end == 'g' || *end == 'G') v *= 1024.0 * 1024.0 * 1024.0;
    return (size_t)v;
}

static char *read_entire_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0) { fclose(fp); return NULL; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, fp);
    buf[n] = '\0';
    fclose(fp);
    if (out_len) *out_len = n;
    return buf;
}

static int run_builtin_bench(void) {
    printf("Vex v%s AArch64 Built-in Benchmark\n", VEX_VERSION);
    printf("------------------------------------------------------------\n");

    const char *loop_py =
        "def sum_loop(n):\n"
        "    s = 0\n"
        "    for i in range(n):\n"
        "        s += i\n"
        "    return s\n"
        "print(sum_loop(10000000))\n";

    VexOptions o_vm = { .lang = VEX_LANG_PY, .mode = VEX_MODE_INTERP, .mem_bytes = 256*1024, .use_asm_vm = true, .capture_stdout = true };
    VexExecResult r_vm;
    vex_exec(loop_py, strlen(loop_py), &o_vm, &r_vm);
    printf("[1] 10M loop (AArch64 Asm VM):   exec=%.2f ms  peak_mem=%zu B  out=%s",
           r_vm.exec_us / 1000.0, r_vm.peak_mem_bytes, r_vm.stdout_str ? r_vm.stdout_str : "");
    vex_exec_result_free(&r_vm);

    VexOptions o_jit = { .lang = VEX_LANG_PY, .mode = VEX_MODE_JIT, .mem_bytes = 256*1024, .use_asm_vm = true, .capture_stdout = true };
    VexExecResult r_jit;
    vex_exec(loop_py, strlen(loop_py), &o_jit, &r_jit);
    printf("[2] 10M loop (AArch64 JIT):      exec=%.3f ms  compile=%.3f ms  out=%s",
           r_jit.exec_us / 1000.0, r_jit.compile_us / 1000.0, r_jit.stdout_str ? r_jit.stdout_str : "");
    vex_exec_result_free(&r_jit);

    const char *fib_c =
        "int fib(int n) { if (n <= 1) return n; return fib(n-1) + fib(n-2); }\n"
        "int main() { return fib(32); }\n";
    VexOptions o_fib = { .lang = VEX_LANG_C, .mode = VEX_MODE_JIT, .mem_bytes = 256*1024, .use_asm_vm = true, .capture_stdout = true };
    VexExecResult r_fib;
    vex_exec(fib_c, strlen(fib_c), &o_fib, &r_fib);
    printf("[3] fib(32) C (AArch64 JIT):     exec=%.3f ms  ret=%lld  backend=%s\n",
           r_fib.exec_us / 1000.0, (long long)(int64_t)r_fib.ret_val, r_fib.backend_used);
    vex_exec_result_free(&r_fib);

    /* RLVR Math Throughput */
    VexArena a;
    vex_arena_init(&a, 256 * 1024);
    struct timespec ts0, ts1;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    int N = 10000;
    int ok = 0;
    for (int i = 0; i < N; i++) {
        vex_arena_reset(&a);
        VexMathVerifyResult mr;
        vex_rlvr_verify_math(&a, "\\boxed{\\frac{6}{8} + \\frac{1}{4}}", "1", false, &mr);
        if (mr.equivalent) ok++;
    }
    clock_gettime(CLOCK_MONOTONIC, &ts1);
    double dt = ((double)(ts1.tv_sec - ts0.tv_sec) + (double)(ts1.tv_nsec - ts0.tv_nsec) * 1e-9);
    printf("[4] RLVR Math (%d checks):     %.2f ms (%.0f verifications/sec, passed=%d/%d)\n",
           N, dt * 1000.0, (double)N / dt, ok, N);
    vex_arena_free(&a);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_help();
        return 0;
    }

    const char *cmd = argv[1];
    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
        print_help();
        return 0;
    }
    if (strcmp(cmd, "-v") == 0 || strcmp(cmd, "--version") == 0) {
        printf("vex %s (aarch64 asm+jit+aot)\n", VEX_VERSION);
        return 0;
    }
    if (strcmp(cmd, "bench") == 0) {
        return run_builtin_bench();
    }

    VexOptions opts = {
        .lang = VEX_LANG_AUTO,
        .mode = VEX_MODE_AUTO,
        .mem_bytes = 1024 * 1024,
        .step_limit = 0,
        .capture_stdout = false,
        .use_asm_vm = true,
        .emit_elf_path = NULL
    };
    bool show_stats = false;
    bool order_insensitive = false;
    int threads = 1;
    bool rlvr_jit = false;
    const char *out_path = "a.out";
    const char *pos_args[8] = {0};
    int npos = 0;

    int arg_start = 1;
    bool is_eval = false, is_build = false, is_verify_math = false, is_rlvr = false;
    if (strcmp(cmd, "run") == 0) { arg_start = 2; }
    else if (strcmp(cmd, "eval") == 0) { is_eval = true; arg_start = 2; }
    else if (strcmp(cmd, "build") == 0) { is_build = true; arg_start = 2; }
    else if (strcmp(cmd, "verify-math") == 0) { is_verify_math = true; arg_start = 2; }
    else if (strcmp(cmd, "rlvr") == 0) { is_rlvr = true; arg_start = 2; }
    else { arg_start = 1; }

    for (int i = arg_start; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--lang") == 0 && i + 1 < argc) opts.lang = parse_lang(argv[++i]);
        else if (strncmp(a, "--lang=", 7) == 0) opts.lang = parse_lang(a + 7);
        else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "interp") == 0) opts.mode = VEX_MODE_INTERP;
            else if (strcmp(m, "jit") == 0) opts.mode = VEX_MODE_JIT;
            else opts.mode = VEX_MODE_AUTO;
        } else if (strncmp(a, "--mode=", 7) == 0) {
            const char *m = a + 7;
            if (strcmp(m, "interp") == 0) opts.mode = VEX_MODE_INTERP;
            else if (strcmp(m, "jit") == 0) opts.mode = VEX_MODE_JIT;
            else opts.mode = VEX_MODE_AUTO;
        } else if (strcmp(a, "--mem") == 0 && i + 1 < argc) opts.mem_bytes = parse_mem_size(argv[++i]);
        else if (strncmp(a, "--mem=", 6) == 0) opts.mem_bytes = parse_mem_size(a + 6);
        else if (strcmp(a, "--steps") == 0 && i + 1 < argc) opts.step_limit = strtoull(argv[++i], NULL, 10);
        else if (strncmp(a, "--steps=", 8) == 0) opts.step_limit = strtoull(a + 8, NULL, 10);
        else if (strcmp(a, "--threads") == 0 && i + 1 < argc) threads = atoi(argv[++i]);
        else if (strncmp(a, "--threads=", 10) == 0) threads = atoi(a + 10);
        else if (strcmp(a, "--no-asm") == 0) opts.use_asm_vm = false;
        else if (strcmp(a, "--fallback") == 0) opts.allow_fallback = true;
        else if (strcmp(a, "--jit") == 0) rlvr_jit = true;
        else if (strcmp(a, "--stats") == 0) show_stats = true;
        else if (strcmp(a, "--order-insensitive") == 0) order_insensitive = true;
        else if (strcmp(a, "-o") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (npos < 8) pos_args[npos++] = a;
    }

    if (is_rlvr) {
        return vex_rlvr_run_jsonl(stdin, stdout, threads, opts.step_limit, opts.mem_bytes, rlvr_jit);
    }

    if (is_verify_math) {
        if (npos < 2) { fprintf(stderr, "Usage: vex verify-math <pred> <truth>\n"); return 1; }
        VexArena a; vex_arena_init(&a, opts.mem_bytes);
        VexMathVerifyResult mr;
        vex_rlvr_verify_math(&a, pos_args[0], pos_args[1], order_insensitive, &mr);
        printf("{\"equivalent\":%s,\"score\":%.1f,\"pred_norm\":\"%s\",\"truth_norm\":\"%s\",\"reason\":\"%s\"}\n",
               mr.equivalent ? "true" : "false", mr.score, mr.pred_norm, mr.truth_norm, mr.reason);
        vex_arena_free(&a);
        return mr.equivalent ? 0 : 1;
    }

    if (npos < 1) {
        fprintf(stderr, "vex: missing input file or expression\n");
        return 1;
    }

    char *src = NULL;
    size_t slen = 0;
    bool owned = false;
    if (is_eval) {
        src = (char *)pos_args[0];
        slen = strlen(src);
        if (opts.lang == VEX_LANG_AUTO && !strchr(src, '\n') && !strchr(src, ';') &&
            !strstr(src, "print") && !strstr(src, "console.log") && !strstr(src, "def ") &&
            !strstr(src, "for ") && !strstr(src, "while ") && !strstr(src, "assert")) {
            opts.lang = VEX_LANG_MATH;
        }
    } else {
        src = read_entire_file(pos_args[0], &slen);
        if (!src) {
            fprintf(stderr, "vex: cannot open '%s'\n", pos_args[0]);
            return 1;
        }
        owned = true;
        if (opts.lang == VEX_LANG_AUTO) opts.lang = vex_detect_lang(pos_args[0], src, slen);
    }

    if (is_build) opts.emit_elf_path = out_path;

    VexExecResult res;
    vex_exec(src, slen, &opts, &res);

    if (res.status != VEX_OK) {
        fprintf(stderr, "vex error (%d): %s\n", (int)res.status, res.error_msg);
        if (owned) free(src);
        vex_exec_result_free(&res);
        return (int)res.status;
    }

    if (is_eval && res.detected_lang != VEX_LANG_MATH && res.ret_tag == VEX_TAG_INT && !opts.capture_stdout) {
        /* If eval expression didn't print, show result if nonzero or math */
    }
    if (is_build) {
        printf("Built %s via %s (compile %.2f us, emit %.2f us)\n", out_path, res.backend_used, res.compile_us, res.exec_us);
    }

    if (show_stats) {
        fprintf(stderr, "[vex stats] lang=%s backend=%s compile=%.2fus exec=%.2fus peak_mem=%zuB steps=%llu\n",
                vex_lang_name(res.detected_lang),
                res.backend_used ? res.backend_used : "?",
                res.compile_us, res.exec_us, res.peak_mem_bytes,
                (unsigned long long)res.steps_executed);
    }

    if (owned) free(src);
    vex_exec_result_free(&res);
    return 0;
}
