#!/usr/bin/env python3
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VEX = os.path.join(ROOT, "build", "vex")
sys.path.insert(0, os.path.join(ROOT, "bindings"))


def run_vex(args, stdin_text=None):
    p = subprocess.run([VEX] + args, input=stdin_text, text=True, capture_output=True, check=False)
    return p.returncode, p.stdout, p.stderr


def test_polyglot_core():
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
    print("[PASS] Core polyglot tests (py/js/c/lua/rs) across asm-vm, c-vm, jit, auto")


def test_polyglot_expanded():
    extra = [
        ("go", "package main\nimport \"fmt\"\nfunc add(a int, b int) int { return a + b }\nfunc main() {\n    s := 0\n    for i := 1; i <= 5; i++ { s += i }\n    arr := []int{10, 20, 30}\n    fmt.Println(s, add(3, 4), len(arr))\n}\n", "15 7 3\n"),
        ("rb", "def fact(n)\n  if n <= 1\n    return 1\n  elsif n == 2\n    return 2\n  else\n    return n * fact(n - 1)\n  end\nend\nputs fact(5)\n", "120\n"),
        ("cpp", "#include <iostream>\n#include <vector>\nusing namespace std;\nint sq(int x) { return x * x; }\nint main() {\n    std::vector<int> v(3, 9);\n    v.push_back(2);\n    std::sort(v.begin(), v.end());\n    int s = 0;\n    for (int i = 1; i <= 4; i++) s += sq(i);\n    std::cout << \"cpp=\" << s << \" v0=\" << v[0] << \" sz=\" << v.size() << std::endl;\n    return 0;\n}\n", "cpp=30 v0=2 sz=4\n"),
        ("java", "public class Main {\n    static int mul(int a, int b) { return a * b; }\n    public static void main(String[] args) {\n        System.out.println(mul(6, 7));\n    }\n}\n", "42\n"),
        ("kt", "fun sq(x: Int): Int { return x * x }\nfun main() {\n    var s = 0\n    for (i in 1..4) { s += sq(i) }\n    println(s)\n}\n", "30\n"),
        ("cs", "class Program {\n    static int Main() {\n        int s = 0;\n        for (int i = 1; i <= 5; i++) s += i;\n        Console.WriteLine(s);\n        return 0;\n    }\n}\n", "15\n"),
        ("zig", "const std = @import(\"std\");\nfn add(a: i64, b: i64) i64 { return a + b; }\npub fn main() void {\n    std.debug.print(add(19, 23));\n}\n", "42\n"),
        ("sh", "x=10\ny=32\nz=$((x + y))\necho $z\n", "42\n"),
    ]
    for lang, code, expected in extra:
        rc, out, err = run_vex(["eval", code, "--lang", lang])
        assert rc == 0, f"{lang} failed rc={rc}: {err}"
        assert out == expected, f"{lang} mismatch: got {out!r}, expected {expected!r}"
    print("[PASS] Expanded universal polyglot frontends (go/rb/cpp/java/kt/cs/zig/sh)")


def test_stdlib_hof_numpy_f64jit():
    # String/array methods, slicing, in, HOFs, numpy-lite
    py_rich = """
import math
import numpy as np

s = "  Hello, Vex World!  ".strip()
parts = s.replace(",", "").lower().split(" ")
assert "vex" in parts and "rust" not in parts
assert s.startswith("Hello") and s.endswith("!")
assert "-".join(["a", "b", "c"]) == "a-b-c"

arr = [5, 2, 9, 1, 7]
assert arr[1:4] == [2, 9, 1]
assert sorted(arr) == [1, 2, 5, 7, 9]
assert reversed(arr[:2]) == [2, 5]
sq = map(lambda x: x * x, [1, 2, 3, 4])
ev = filter(lambda x: x % 2 == 0, sq)
tot = reduce(lambda a, b: a + b, ev, 0)
assert tot == 20
assert any([0, 0, 1]) and all([1, 2, 3])
d = {"k1": 10, "k2": 20}
assert len(d.keys()) == 2 and "k1" in d

v1 = np.array([1.0, 2.0, 3.0])
v2 = np.ones(3)
assert np.dot(v1, v2) == 6.0
assert np.mean(v1) == 2.0
assert np.argmax(v1) == 2
M = np.matmul([[1, 2], [3, 4]], [[5, 6], [7, 8]])
assert M[0][0] == 19.0 and M[1][1] == 50.0
print("rich_ok")
"""
    rc, out, err = run_vex(["eval", py_rich, "--lang", "py"])
    assert rc == 0 and out == "rich_ok\n", f"rich stdlib failed: rc={rc} out={out!r} err={err}"

    # Float64 Native ARM64 JIT test
    f64_code = """
def sum_recip(n):
    s = 0.0
    i = 1
    while i <= n:
        s += 1.0 / i
        i += 1
    return s
print(round(sum_recip(100) * 1000))
"""
    rc, out, err = run_vex(["eval", f64_code, "--lang", "py", "--mode", "jit"])
    assert rc == 0 and out.strip() == "5187", f"f64 JIT failed: rc={rc} out={out!r} err={err}"

    # Tail-Call Optimization (1,000,000 recursive calls in ~5ms, zero stack overflow)
    tco_code = "int sum_tail(int n, int acc){ if(n<=0) return acc; return sum_tail(n-1, acc+n); }\nint main(){ printf(\"%d\\n\", sum_tail(1000000, 0)); return 0; }\n"
    rc, out, err = run_vex(["eval", tco_code, "--lang", "c", "--mode", "jit"])
    assert rc == 0 and out.strip() == "500000500000", f"TCO JIT failed: rc={rc} out={out!r} err={err}"
    print("[PASS] Rich stdlib, slicing, 'in', HOFs, numpy-lite, Float64 JIT & Tail-Call Opt")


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
        assert p.returncode == 0 and p.stdout == "6765\n"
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


def test_rlvr_jsonl_and_ffi():
    rollouts = [
        {"id": "m1", "kind": "math", "pred": r"\boxed{\frac{15}{20}}", "truth": "3/4"},
        {"id": "m2", "kind": "math", "pred": "41", "truth": "42"},
        {"id": "c1", "kind": "code", "lang": "py", "code": "def solve(n): return n*(n+1)//2", "tests": ["assert solve(100) == 5050"]},
        {"id": "c2", "kind": "code", "lang": "py", "code": "while True: pass", "tests": []},
        {"id": "c3", "kind": "code", "lang": "go", "code": "func add(a int, b int) int { return a + b }", "tests": ["assert(add(19, 23) == 42)"]},
    ]
    stdin_data = "\n".join(json.dumps(r) for r in rollouts) + "\n"
    rc, out, err = run_vex(["rlvr", "--threads", "2", "--steps", "50000"], stdin_text=stdin_data)
    assert rc == 0, f"rlvr failed: {err}"
    res = [json.loads(line) for line in out.strip().splitlines()]
    by_id = {r["id"]: r for r in res}
    assert by_id["m1"]["reward"] == 1.0
    assert by_id["m2"]["reward"] == 0.0
    assert by_id["c1"]["reward"] == 1.0
    assert by_id["c2"]["reward"] == 0.0
    assert by_id["c3"]["reward"] == 1.0

    import vex_rlvr
    assert vex_rlvr.verify_math_batch([r"\boxed{2+2}", "5"], ["4", "4"]) == [1.0, 0.0]
    assert vex_rlvr.verify_code_batch(["def f(x): return x+1", "def f(x): return x"], ["assert f(2)==3", "assert f(2)==3"], lang="py") == [1.0, 0.0]
    print("[PASS] Multi-threaded RLVR JSONL + Batch C FFI bindings")


def test_fallback():
    # Uses Python's hashlib module which is outside built-in native subset -> --fallback invokes python3
    rc, out, err = run_vex(["eval", "import hashlib; print(hashlib.md5(b'vex').hexdigest()[:8])", "--lang", "py", "--fallback"])
    assert rc == 0 and len(out.strip()) == 8, f"fallback failed: rc={rc} out={out!r} err={err}"
    print(f"[PASS] Optional external toolchain fallback (--fallback) -> {out.strip()}")


if __name__ == "__main__":
    test_polyglot_core()
    test_polyglot_expanded()
    test_stdlib_hof_numpy_f64jit()
    test_aot_elf()
    test_math_rlvr()
    test_rlvr_jsonl_and_ffi()
    test_fallback()
    print("ALL VEX v2.0 TESTS PASSED!")
