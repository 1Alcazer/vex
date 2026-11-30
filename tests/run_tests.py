#!/usr/bin/env python3
import json
import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VEX = os.path.join(ROOT, "build", "vex")
sys.path.insert(0, os.path.join(ROOT, "bindings"))


def run_vex(args, stdin_text=None):
    p = subprocess.run([VEX] + args, input=stdin_text, text=True, capture_output=True, check=False)
    return p.returncode, p.stdout, p.stderr


def test_polyglot():
    cases = [
        ("py", "def fib(n):\n    if n <= 1: return n\n    return fib(n-1) + fib(n-2)\na, b = 10, 20\na, b = b, a\nsq = [x*x for x in range(5)]\nassert a == 20 and b == 10\nassert sum(sq) == 30\nprint(f'fib10={fib(10)} modpow={modpow(2,10,1000)} comb={comb(10,3)}')\n", "fib10=55 modpow=24 comb=120\n"),
        ("js", "const add = (a: number, b: number): number => a + b;\nlet arr = [1, 2, 3];\narr.push(4);\nlet s = 0;\nfor (let i = 0; i < arr.length; i++) { s += arr[i]; }\nfor (const x of arr) { s += x; }\nconsole.log(`sum=${s} add=${add(5,7)} sqrt=${Math.floor(Math.sqrt(50))}`);\n", "sum=20 add=12 sqrt=7\n"),
        ("c", "#include <stdio.h>\n#include <assert.h>\n#define MOD 1000\nint fact(int n) { int r = 1; for (int i = 2; i <= n; i++) r *= i; return r; }\nint main() {\n    int a[] = {10, 20, 30};\n    int b[3]; b[0] = 1; b[1] = 2; b[2] = 3;\n    int s = 0; int i = 0;\n    do { s += a[i] + b[i]; i++; } while (i < 3);\n    assert(s == 66);\n    printf(\"fact6=%d mod=%d\\n\", fact(6), (fact(6) % MOD));\n    return 0;\n}\n", "fact6=720 mod=720\n"),
        ("lua", "local function sum_range(a, b)\n    local s = 0\n    for i = a, b do\n        s = s + i\n    end\n    return s\nend\nlocal t = {10, 20, 30}\nassert(#t == 3 and t[1] == 10 and t[3] ~= 99)\nprint(\"lua=\" .. sum_range(1, 10) .. \" elem=\" .. t[2])\n", "lua=55 elem=20\n"),
        ("rs", "fn sq(x: i64) -> i64 { x * x }\nfn main() {\n    let mut s: i64 = 0;\n    for i in 1..=5 {\n        s += sq(i);\n    }\n    let v = vec![1, 2, 3];\n    assert_eq!(v.len(), 3);\n    assert_eq!(s, 55);\n    println!(\"rs={} len={}\", s, v.len());\n}\n", "rs=55 len=3\n"),
    ]
    for lang, code, expected in cases:
        for mode in ["interp", "jit", "auto"]:
            rc, out, err = run_vex(["eval", code, "--lang", lang, "--mode", mode])
            assert rc == 0, f"{lang} ({mode}) failed rc={rc}: {err}"
            assert out == expected, f"{lang} ({mode}) mismatch: got {out!r}, expected {expected!r}"
        rc, out, err = run_vex(["eval", code, "--lang", lang, "--mode", "interp", "--no-asm"])
        assert rc == 0 and out == expected, f"{lang} (c-vm) mismatch: {out!r} {err}"
    print("[PASS] Polyglot tests across py/js/c/lua/rs in asm-vm, c-vm, jit, auto modes")


def test_aot_elf():
    c_code = (
        "int fib(int n) { if (n <= 1) return n; return fib(n-1) + fib(n-2); }\n"
        "int main() { printf(\"%d\\n\", fib(20)); return 0; }\n"
    )
    with tempfile.TemporaryDirectory() as d:
        src_p = os.path.join(d, "prog.c")
        bin_p = os.path.join(d, "prog_elf")
        open(src_p, "w").write(c_code)
        rc, out, err = run_vex(["build", src_p, "-o", bin_p])
        assert rc == 0, f"vex build failed: {err}"
        sz = os.path.getsize(bin_p)
        p = subprocess.run([bin_p], text=True, capture_output=True, check=False)
        assert p.returncode == 0, f"ELF exit {p.returncode}"
        assert p.stdout == "6765\n", f"ELF output mismatch: {p.stdout!r}"
        print(f"[PASS] Standalone AOT ARM64 ELF64 binary ({sz} bytes) -> {p.stdout.strip()}")


def test_math_rlvr():
    math_cases = [
        (r"\boxed{\frac{6}{8} + \frac{1}{4}}", "1", False, True),
        (r"\binom{10}{3}", "120", False, True),
        (r"2^{100} / 2^{99}", "2", False, True),
        (r"\sum_{i=1}^{5} i^2", "55", False, True),
        (r"(x+1)^2", r"x^2 + 2x + 1", False, True),
        (r"3, 1, 2", r"1, 2, 3", True, True),
        (r"\frac{1}{3} + \frac{1}{6}", r"\frac{1}{3}", False, False),
        (r"50\%", "0.5", False, True),
    ]
    for pred, truth, oi, exp in math_cases:
        args = ["verify-math", pred, truth]
        if oi:
            args.append("--order-insensitive")
        rc, out, err = run_vex(args)
        data = json.loads(out)
        assert data["equivalent"] is exp, f"math {pred!r} vs {truth!r}: {data}"
    print("[PASS] Exact BigInt/BigRat + LaTeX + symbolic multi-point RLVR math tests")


def test_rlvr_jsonl_and_safety():
    rollouts = [
        {"id": "m1", "kind": "math", "pred": r"\boxed{\frac{15}{20}}", "truth": "3/4"},
        {"id": "m2", "kind": "math", "pred": "41", "truth": "42"},
        {"id": "c1", "kind": "code", "lang": "py", "code": "def solve(n): return n*(n+1)//2", "tests": ["assert solve(100) == 5050"]},
        {"id": "c2", "kind": "code", "lang": "py", "code": "while True: pass", "tests": []},
        {"id": "c3", "kind": "code", "lang": "c", "code": "int add(int a, int b) { return a + b; }", "tests": ["assert(add(19, 23) == 42);"]},
        {"id": "c4", "kind": "code", "lang": "js", "code": "const f = (x) => x * x;", "tests": ["console.log(f(9));"], "expected_stdout": "81"},
    ]
    stdin_data = "\n".join(json.dumps(r) for r in rollouts) + "\n"
    rc, out, err = run_vex(["rlvr", "--threads", "2", "--steps", "50000"], stdin_text=stdin_data)
    assert rc == 0, f"rlvr failed: {err}"
    res = [json.loads(line) for line in out.strip().splitlines()]
    by_id = {r["id"]: r for r in res}
    assert by_id["m1"]["reward"] == 1.0
    assert by_id["m2"]["reward"] == 0.0
    assert by_id["c1"]["reward"] == 1.0
    assert by_id["c2"]["reward"] == 0.0 and "step limit" in by_id["c2"]["reason"]
    assert by_id["c3"]["reward"] == 1.0
    assert by_id["c4"]["reward"] == 1.0
    print("[PASS] Multi-threaded RLVR JSONL batch verifier & deterministic gas-limit trap")


def test_python_ffi():
    import vex_rlvr
    assert vex_rlvr.verify_math(r"\boxed{\binom{50}{25}}", "126410606437752") == 1.0
    assert vex_rlvr.verify_code("def f(x): return x*x", "assert f(12) == 144", lang="py") == 1.0
    assert vex_rlvr.verify_code("while True: pass", "", lang="py", step_limit=10000) == 0.0
    print("[PASS] Python ctypes FFI bindings (bindings/vex_rlvr.py)")


if __name__ == "__main__":
    test_polyglot()
    test_aot_elf()
    test_math_rlvr()
    test_rlvr_jsonl_and_safety()
    test_python_ffi()
    print("ALL TESTS PASSED!")
