#!/usr/bin/env python3
"""Benchmark Vex (AArch64 Asm VM, AArch64 JIT, Standalone ELF64 AOT, RLVR) vs Python3 & Clang."""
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


def bench_loop():
    py_code = (
        "def sum_n(n):\n"
        "    s = 0\n"
        "    for i in range(n):\n"
        "        s += i\n"
        "    return s\n"
        "print(sum_n(10000000))\n"
    )
    with tempfile.NamedTemporaryFile("w", suffix=".py", delete=False) as f:
        f.write(py_code)
        p = f.name

    try:
        t0 = time.perf_counter()
        subprocess.check_output([VEX, p, "--mode=jit"])
        t_jit = (time.perf_counter() - t0) * 1000

        t0 = time.perf_counter()
        subprocess.check_output([VEX, p, "--mode=interp"])
        t_vm = (time.perf_counter() - t0) * 1000

        t0 = time.perf_counter()
        subprocess.check_output(["python3", p])
        t_py = (time.perf_counter() - t0) * 1000

        print(f"10M sum loop (process wall-clock):")
        print(f"  vex --mode=jit    : {t_jit:7.2f} ms")
        print(f"  vex --mode=interp : {t_vm:7.2f} ms")
        print(f"  python3           : {t_py:7.2f} ms")
    finally:
        os.unlink(p)


def bench_rlvr_throughput():
    # 1) Math verification throughput via Python FFI
    n_math = 10000
    t0 = time.perf_counter()
    ok = 0
    for _ in range(n_math):
        if vex_rlvr.verify_math(r"\boxed{\frac{6}{8} + \frac{1}{4}}", "1") == 1.0:
            ok += 1
    dt = time.perf_counter() - t0
    print(f"RLVR Math FFI ({n_math} rollouts): {dt*1000:.2f} ms -> {n_math/dt:,.0f} rollouts/sec (ok={ok})")

    # 2) Code verification throughput via Python FFI (compile + run + assert in-process)
    n_code = 2000
    code = "def solve(n): return n * (n + 1) // 2"
    tests = "assert solve(100) == 5050\nassert solve(10) == 55"
    t0 = time.perf_counter()
    ok = 0
    for _ in range(n_code):
        if vex_rlvr.verify_code(code, tests, lang="py", step_limit=100000) == 1.0:
            ok += 1
    dt = time.perf_counter() - t0
    print(f"RLVR Code FFI ({n_code} rollouts): {dt*1000:.2f} ms -> {n_code/dt:,.0f} rollouts/sec (ok={ok})")

    # 3) Multi-threaded JSONL streaming via CLI (`vex rlvr --threads 4`)
    n_jsonl = 4000
    lines = []
    for i in range(n_jsonl):
        if i % 2 == 0:
            lines.append(json.dumps({"id": str(i), "kind": "math", "pred": r"\boxed{\binom{10}{3}}", "truth": "120"}))
        else:
            lines.append(json.dumps({"id": str(i), "kind": "code", "lang": "py", "code": code, "tests": ["assert solve(100)==5050"]}))
    payload = "\n".join(lines) + "\n"
    t0 = time.perf_counter()
    out = subprocess.check_output([VEX, "rlvr", "--threads", "4", "--steps", "100000"], input=payload, text=True)
    dt = time.perf_counter() - t0
    passed = sum(1 for l in out.strip().splitlines() if '"passed":true' in l)
    print(f"RLVR JSONL 4-thread CLI ({n_jsonl} mixed math+code): {dt*1000:.2f} ms -> {n_jsonl/dt:,.0f} rollouts/sec (passed={passed}/{n_jsonl})")


def bench_footprint():
    print(f"Binary footprint:")
    print(f"  build/vex      : {os.path.getsize(VEX):,} bytes ({os.path.getsize(VEX)/1024:.1f} KB)")
    print(f"  build/libvex.so: {os.path.getsize(LIBVEX):,} bytes ({os.path.getsize(LIBVEX)/1024:.1f} KB)")


if __name__ == "__main__":
    bench_footprint()
    print("-" * 60)
    bench_loop()
    print("-" * 60)
    bench_rlvr_throughput()
