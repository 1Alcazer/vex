#!/usr/bin/env python3
"""
Detailed Head-to-Head Benchmark:
  Vex v2.0 (ARM64 JIT, ARM64 Assembly VM, Standalone ELF64 AOT, RLVR Engine)
  vs Clang 21 (C), Rustc 1.100 (Rust), Zig 0.17, Python 3.14, and GNU Bash 5.3
All timings, peak RSS memory, and binary sizes are measured live on this device.
"""
import json
import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VEX = os.path.join(ROOT, "build", "vex")
LIBVEX = os.path.join(ROOT, "build", "libvex.so")
sys.path.insert(0, os.path.join(ROOT, "bindings"))
import vex_rlvr


def build_rss_helper(tmpdir):
    """Build a tiny (<20KB) C wrapper so wait4() ru_maxrss measures true child RSS, not Python's."""
    src = os.path.join(tmpdir, "rss_wrap.c")
    bin_p = os.path.join(tmpdir, "rss_wrap")
    open(src, "w").write(
        "#include <stdio.h>\n#include <sys/wait.h>\n#include <sys/resource.h>\n"
        "#include <unistd.h>\n#include <time.h>\n"
        "int main(int argc, char **argv) {\n"
        "  struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);\n"
        "  pid_t pid = fork();\n"
        "  if (pid == 0) { execvp(argv[1], &argv[1]); _exit(127); }\n"
        "  int st = 0; struct rusage ru;\n"
        "  wait4(pid, &st, 0, &ru);\n"
        "  clock_gettime(CLOCK_MONOTONIC, &t1);\n"
        "  double ms = (t1.tv_sec - t0.tv_sec)*1e3 + (t1.tv_nsec - t0.tv_nsec)*1e-6;\n"
        "  fprintf(stderr, \"__RSS__=%ld __MS__=%.3f\\n\", ru.ru_maxrss, ms);\n"
        "  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;\n"
        "}\n"
    )
    subprocess.check_call(["clang", "-O2", src, "-o", bin_p])
    return bin_p


def run_measured(rss_wrap, cmd, stdin_text=None):
    p = subprocess.run([rss_wrap] + cmd, input=stdin_text, text=True, capture_output=True, check=False)
    rss_kb = 0
    dt_ms = 0.0
    err_lines = []
    for line in p.stderr.splitlines():
        if line.startswith("__RSS__="):
            parts = line.split()
            rss_kb = int(parts[0].split("=")[1])
            dt_ms = float(parts[1].split("=")[1])
        else:
            err_lines.append(line)
    return p.returncode, p.stdout, "\n".join(err_lines), dt_ms, rss_kb


def bench_all():
    with tempfile.TemporaryDirectory() as d:
        rss_wrap = build_rss_helper(d)

        print("=== 1. Compiler / Runtime Footprint & Standalone Binary Size ===")
        print(f"  vex binary (2-in-1 compiler+VM+JIT+RLVR): {os.path.getsize(VEX):,} B ({os.path.getsize(VEX)/1024:.1f} KB)")
        print(f"  libvex.so  (embeddable RLVR FFI library): {os.path.getsize(LIBVEX):,} B ({os.path.getsize(LIBVEX)/1024:.1f} KB)")

        c_src = "int fib(int n){ if(n<=1) return n; return fib(n-1)+fib(n-2); } int main(){ printf(\"%d\\n\", fib(20)); return 0; }\n"
        c_real = "#include <stdio.h>\nint fib(int n){ if(n<=1) return n; return fib(n-1)+fib(n-2); }\nint main(){ printf(\"%d\\n\", fib(20)); return 0; }\n"
        rs_src = "fn fib(n: i64) -> i64 { if n <= 1 { return n; } fib(n-1)+fib(n-2) }\nfn main() { println!(\"{}\", fib(20)); }\n"
        zig_src = "const std = @import(\"std\");\nfn fib(n: i64) i64 { if (n <= 1) return n; return fib(n-1)+fib(n-2); }\npub fn main() void { std.debug.print(\"{d}\\n\", .{fib(20)}); }\n"

        fc = os.path.join(d, "t.c")
        fcr = os.path.join(d, "tr.c")
        frs = os.path.join(d, "t.rs")
        fzig = os.path.join(d, "t.zig")
        open(fc, "w").write(c_src)
        open(fcr, "w").write(c_real)
        open(frs, "w").write(rs_src)
        open(fzig, "w").write(zig_src)

        bv, bc, brs, bzig = [os.path.join(d, x) for x in ("b_vex", "b_clang", "b_rust", "b_zig")]
        _, _, _, dt_v, rss_cv = run_measured(rss_wrap, [VEX, "build", fc, "-o", bv])
        _, _, _, dt_c, rss_cc = run_measured(rss_wrap, ["clang", "-O2", "-s", fcr, "-o", bc])
        _, _, _, dt_r, rss_cr = run_measured(rss_wrap, ["rustc", "-O", "-C", "strip=symbols", frs, "-o", brs])
        _, _, _, dt_z, rss_cz = run_measured(rss_wrap, ["zig", "build-exe", "-O", "ReleaseFast", "-fstrip", f"-femit-bin={bzig}", fzig])

        print(f"  AOT Executable Size & Compiler Peak RSS (fib(20) w/ print):")
        print(f"    vex build   : {os.path.getsize(bv):>10,} B   (compile: {dt_v:7.2f} ms, compiler RSS: {rss_cv:,} KB)")
        print(f"    clang -O2 -s: {os.path.getsize(bc):>10,} B   (compile: {dt_c:7.2f} ms, compiler RSS: {rss_cc:,} KB)")
        print(f"    rustc -O    : {os.path.getsize(brs):>10,} B   (compile: {dt_r:7.2f} ms, compiler RSS: {rss_cr:,} KB)")
        print(f"    zig Fast    : {os.path.getsize(bzig):>10,} B   (compile: {dt_z:7.2f} ms, compiler RSS: {rss_cz:,} KB)")

        print("\n=== 2. Head-to-Head: Cold Compile+Run Latency, Compute Speed & Peak RSS ===")
        py_loop = "def sum_n(n):\n    s = 0\n    for i in range(n):\n        s += i\n    return s\nprint(sum_n(10000000))\n"
        c_loop = "#include <stdio.h>\nint main(){ long long s=0; for(long long i=0;i<10000000;i++) s+=i; printf(\"%lld\\n\", s); return 0; }\n"
        rs_loop = "fn main(){ let mut s: i64 = 0; for i in 0..10000000 { s += i; } println!(\"{}\", s); }\n"
        sh_loop = "s=0; for ((i=0;i<50000;i++)); do ((s+=i)); done; echo $s\n"

        fp = os.path.join(d, "l.py")
        flc = os.path.join(d, "l.c")
        flrs = os.path.join(d, "l.rs")
        fsh = os.path.join(d, "l.sh")
        open(fp, "w").write(py_loop)
        open(flc, "w").write(c_loop)
        open(flrs, "w").write(rs_loop)
        open(fsh, "w").write(sh_loop)
        blc = os.path.join(d, "l_c")
        blrs = os.path.join(d, "l_rs")

        _, _, _, dt_vj, rss_vj = run_measured(rss_wrap, [VEX, fp, "--mode=jit"])
        _, _, _, dt_vi, rss_vi = run_measured(rss_wrap, [VEX, fp, "--mode=interp"])
        _, _, _, dt_py, rss_py = run_measured(rss_wrap, ["python3", fp])
        _, _, _, cc_l, _ = run_measured(rss_wrap, ["clang", "-O2", flc, "-o", blc])
        _, _, _, rc_l, rss_lc = run_measured(rss_wrap, [blc])
        _, _, _, crs_l, _ = run_measured(rss_wrap, ["rustc", "-O", flrs, "-o", blrs])
        _, _, _, rrs_l, rss_lrs = run_measured(rss_wrap, [blrs])

        print("  [A] 10,000,000-iteration sum loop (total cold compile+run latency):")
        print(f"    vex --mode=jit    : {dt_vj:8.2f} ms  (RSS: {rss_vj:,} KB)")
        print(f"    vex --mode=interp : {dt_vi:8.2f} ms  (RSS: {rss_vi:,} KB)")
        print(f"    python3 (3.14)    : {dt_py:8.2f} ms  (RSS: {rss_py:,} KB)")
        print(f"    clang -O2         : {cc_l + rc_l:8.2f} ms  (compile {cc_l:.1f} ms + run {rc_l:.2f} ms, RSS: {rss_lc:,} KB)")
        print(f"    rustc -O          : {crs_l + rrs_l:8.2f} ms  (compile {crs_l:.1f} ms + run {rrs_l:.2f} ms, RSS: {rss_lrs:,} KB)")

        c_fib = "int fib(int n){ if(n<=1) return n; return fib(n-1)+fib(n-2); } int main(){ printf(\"%d\\n\", fib(34)); return 0; }\n"
        c_fib_std = "#include <stdio.h>\n" + c_fib
        py_fib = "def fib(n):\n    if n<=1: return n\n    return fib(n-1)+fib(n-2)\nprint(fib(34))\n"
        open(os.path.join(d, "f_vex.c"), "w").write(c_fib)
        open(os.path.join(d, "f_c.c"), "w").write(c_fib_std)
        open(os.path.join(d, "f_py.py"), "w").write(py_fib)
        bf_c = os.path.join(d, "f_c")
        bf_v = os.path.join(d, "f_v")

        _, _, err_v, dt_vf, rss_vf = run_measured(rss_wrap, [VEX, os.path.join(d, "f_vex.c"), "--mode=jit", "--stats"])
        _, _, _, dt_pf, rss_pf = run_measured(rss_wrap, ["python3", os.path.join(d, "f_py.py")])
        _, _, _, cc_f, _ = run_measured(rss_wrap, ["clang", "-O2", os.path.join(d, "f_c.c"), "-o", bf_c])
        _, _, _, run_cf, rss_cf = run_measured(rss_wrap, [bf_c])
        subprocess.check_call([VEX, "build", os.path.join(d, "f_vex.c"), "-o", bf_v], stdout=subprocess.DEVNULL)
        _, _, _, run_vf_elf, rss_vf_elf = run_measured(rss_wrap, [bf_v])

        print("  [B] Recursive fib(34) (~11.4M calls):")
        print(f"    vex --mode=jit    : {dt_vf:8.2f} ms total  (RSS: {rss_vf:,} KB, {err_v.strip()})")
        print(f"    vex AOT ELF64     : {run_vf_elf:8.2f} ms exec   (RSS: {rss_vf_elf:,} KB)")
        print(f"    clang -O2         : {cc_f + run_cf:8.2f} ms total  (compile {cc_f:.1f} ms + exec {run_cf:.2f} ms, RSS: {rss_cf:,} KB)")
        print(f"    python3 (3.14)    : {dt_pf:8.2f} ms total  (RSS: {rss_pf:,} KB)")

        _, _, _, dt_vsh, rss_vsh = run_measured(rss_wrap, [VEX, fsh, "--lang=sh", "--mode=jit"])
        _, _, _, dt_bsh, rss_bsh = run_measured(rss_wrap, ["bash", fsh])
        print("  [C] Shell 50,000-iter arithmetic loop:")
        print(f"    vex --lang=sh     : {dt_vsh:8.2f} ms  (RSS: {rss_vsh:,} KB)")
        print(f"    bash 5.3          : {dt_bsh:8.2f} ms  (RSS: {rss_bsh:,} KB)")

        print("\n=== 3. RLVR Post-Training Verifier Throughput ===")
        n_m = 20000
        preds = [r"\boxed{\frac{6}{8} + \frac{1}{4}}"] * n_m
        truths = ["1"] * n_m
        t0 = time.perf_counter()
        res = vex_rlvr.verify_math_batch(preds, truths)
        dt = time.perf_counter() - t0
        print(f"  Python Batch FFI Math ({n_m:,} rollouts)    : {dt*1000:7.2f} ms -> {n_m/dt:>10,.0f} rollouts/sec (ok={int(sum(res))})")

        n_c = 5000
        codes = ["def solve(n): return n * (n + 1) // 2"] * n_c
        tests = ["assert solve(100) == 5050"] * n_c
        t0 = time.perf_counter()
        res = vex_rlvr.verify_code_batch(codes, tests, lang="py", step_limit=100000)
        dt = time.perf_counter() - t0
        print(f"  Python Batch FFI Code ({n_c:,} rollouts)    : {dt*1000:7.2f} ms -> {n_c/dt:>10,.0f} rollouts/sec (ok={int(sum(res))})")

        n_j = 8000
        lines = []
        for i in range(n_j):
            if i % 2 == 0:
                lines.append(json.dumps({"id": str(i), "kind": "math", "pred": r"\boxed{\binom{10}{3}}", "truth": "120"}))
            else:
                lines.append(json.dumps({"id": str(i), "kind": "code", "lang": "py", "code": codes[0], "tests": ["assert solve(100)==5050"]}))
        payload = "\n".join(lines) + "\n"
        _, out, _, dt_ms, rss_j = run_measured(rss_wrap, [VEX, "rlvr", "--threads", "4", "--steps", "100000"], stdin_text=payload)
        passed = sum(1 for l in out.strip().splitlines() if '"passed":true' in l)
        print(f"  4-Thread JSONL CLI ({n_j:,} mixed math+code) : {dt_ms:7.2f} ms -> {n_j/(dt_ms/1000.0):>10,.0f} rollouts/sec (passed={passed}/{n_j}, RSS={rss_j:,} KB)")

        n_sub = 20
        t0 = time.perf_counter()
        for _ in range(n_sub):
            subprocess.run(["python3", "-c", "def solve(n): return n*(n+1)//2\nassert solve(100)==5050"], check=True)
        dt_sub = time.perf_counter() - t0
        print(f"  Baseline python3 subprocess ({n_sub} rollouts): {dt_sub*1000:7.2f} ms -> {n_sub/dt_sub:>10,.0f} rollouts/sec")


if __name__ == "__main__":
    bench_all()
