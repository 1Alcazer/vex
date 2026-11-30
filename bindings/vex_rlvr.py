"""
Vex RLVR Python Bindings (zero external dependencies, ctypes -> libvex.so)
Designed for ultra-fast GRPO / PPO / RLVR reward computation in math & code post-training.
"""
import ctypes
import os
from typing import Iterable, List, Optional


def _load_lib() -> ctypes.CDLL:
    here = os.path.dirname(os.path.abspath(__file__))
    candidates = [
        os.path.join(here, "..", "build", "libvex.so"),
        os.path.join(here, "libvex.so"),
        "libvex.so",
    ]
    for path in candidates:
        if os.path.exists(path):
            lib = ctypes.CDLL(path)
            break
    else:
        lib = ctypes.CDLL("libvex.so")

    lib.vex_ffi_verify_math.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
    lib.vex_ffi_verify_math.restype = ctypes.c_double

    lib.vex_ffi_verify_code.argtypes = [
        ctypes.c_char_p,
        ctypes.c_char_p,
        ctypes.c_char_p,
        ctypes.c_uint64,
        ctypes.c_int,
    ]
    lib.vex_ffi_verify_code.restype = ctypes.c_double

    lib.vex_ffi_verify_math_batch.argtypes = [
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.c_int,
        ctypes.c_int,
        ctypes.POINTER(ctypes.c_double),
    ]
    lib.vex_ffi_verify_math_batch.restype = ctypes.c_int

    lib.vex_ffi_verify_code_batch.argtypes = [
        ctypes.c_char_p,
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.c_int,
        ctypes.c_uint64,
        ctypes.c_int,
        ctypes.POINTER(ctypes.c_double),
    ]
    lib.vex_ffi_verify_code_batch.restype = ctypes.c_int
    return lib


_LIB: Optional[ctypes.CDLL] = None


def _get_lib() -> ctypes.CDLL:
    global _LIB
    if _LIB is None:
        _LIB = _load_lib()
    return _LIB


def verify_math(pred: str, truth: str, order_insensitive: bool = False) -> float:
    """Verify mathematical / LaTeX equivalence (returns 1.0 or 0.0)."""
    lib = _get_lib()
    return float(
        lib.vex_ffi_verify_math(
            pred.encode("utf-8"),
            truth.encode("utf-8"),
            1 if order_insensitive else 0,
        )
    )


def verify_code(
    code: str,
    tests: str = "",
    lang: str = "auto",
    step_limit: int = 10_000_000,
    use_jit: bool = False,
) -> float:
    """Verify code rollout against assertions/tests in sandboxed VM or JIT (returns 1.0 or 0.0)."""
    lib = _get_lib()
    return float(
        lib.vex_ffi_verify_code(
            lang.encode("utf-8"),
            code.encode("utf-8"),
            tests.encode("utf-8"),
            ctypes.c_uint64(step_limit),
            1 if use_jit else 0,
        )
    )


def verify_math_batch(
    preds: Iterable[str], truths: Iterable[str], order_insensitive: bool = False
) -> List[float]:
    """Verify a batch of (pred, truth) math pairs in a single C FFI call."""
    lib = _get_lib()
    p_list = [p.encode("utf-8") for p in preds]
    t_list = [t.encode("utf-8") for t in truths]
    n = min(len(p_list), len(t_list))
    if n == 0:
        return []
    p_arr = (ctypes.c_char_p * n)(*p_list[:n])
    t_arr = (ctypes.c_char_p * n)(*t_list[:n])
    out = (ctypes.c_double * n)()
    lib.vex_ffi_verify_math_batch(p_arr, t_arr, n, 1 if order_insensitive else 0, out)
    return [out[i] for i in range(n)]


def verify_code_batch(
    codes: Iterable[str],
    tests_list: Iterable[str],
    lang: str = "auto",
    step_limit: int = 10_000_000,
    use_jit: bool = False,
) -> List[float]:
    """Verify a batch of (code, tests) pairs in a single C FFI call."""
    lib = _get_lib()
    c_list = [c.encode("utf-8") for c in codes]
    t_list = [t.encode("utf-8") for t in tests_list]
    n = min(len(c_list), len(t_list))
    if n == 0:
        return []
    c_arr = (ctypes.c_char_p * n)(*c_list[:n])
    t_arr = (ctypes.c_char_p * n)(*t_list[:n])
    out = (ctypes.c_double * n)()
    lib.vex_ffi_verify_code_batch(
        lang.encode("utf-8"),
        c_arr,
        t_arr,
        n,
        ctypes.c_uint64(step_limit),
        1 if use_jit else 0,
        out,
    )
    return [out[i] for i in range(n)]


if __name__ == "__main__":
    print("math test:", verify_math(r"\boxed{\frac{6}{8} + \frac{1}{4}}", "1"))
    print("code test:", verify_code("def add(a, b): return a + b", "assert add(2, 3) == 5", lang="py"))
