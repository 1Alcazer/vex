# Vex — Ultra-Lightweight 2-in-1 AArch64 Compiler/Interpreter & RLVR Engine

**Vex** is a tiny (~194 KB), zero-dependency polyglot **2-in-1 compiler & interpreter** built in C and **hand-written AArch64 assembly** (`src/vm_arm64.S`), featuring:

- **AArch64 Assembly Fast-Path VM (`--mode=interp`)**: Keeps IP, register file, tag array, jump table, and deterministic gas/step counter pinned in ARM64 callee-saved hardware registers (`x19`–`x28`).
- **Single-Pass Native AArch64 JIT (`--mode=jit`)**: Emits raw ARM64 machine code in microseconds into W^X `mmap` pages (`PROT_WRITE` -> `__builtin___clear_cache` -> `PROT_EXEC`) with zero LLVM overhead.
- **Standalone Tiny ELF64 AOT Emitter (`vex build`)**: Compiles programs directly into standalone static Linux/Android AArch64 ELF64 binaries (from ~680 bytes) with raw `svc #0` syscalls and zero external linker.
- **Polyglot Built-in Frontends**: Compiles Python-subset (`py`), JavaScript/TypeScript-subset (`js`/`ts`), C-subset (`c`), Lua-subset (`lua`), Rust-subset (`rs`), and Math/LaTeX (`math`) into a unified 64-bit register bytecode.
- **High-Throughput RLVR Engine (Math & Code)**: Built specifically for post-training / GRPO / PPO verifiable rewards with sub-millisecond `mmap` arena resets, deterministic step/memory sandboxing, multi-threaded JSONL streaming (`vex rlvr`), and zero-copy Python `ctypes` bindings (`bindings/vex_rlvr.py`).

## Measured Benchmarks (ARM64 Android 14, single device)

- **Binary Footprint**: `vex` = `198,192 B` (`193.5 KB`), `libvex.so` = `195,792 B` (`191.2 KB`)
- **Peak Arena RAM (10M loop)**: `31,856 B` (`~31 KB`)
- **10M-iteration Python sum loop (wall-clock)**:
  - `vex --mode=jit`: **12.46 ms** (compile: `0.039 ms`, ~108x faster than `python3`)
  - `vex --mode=interp` (AArch64 asm VM): **135.68 ms** (~10x faster than `python3`)
  - `python3`: **1,353.22 ms**
- **RLVR Throughput**:
  - Core C Exact Math/LaTeX Verifier: **468,112 verifications/sec**
  - Python FFI (`vex_rlvr.verify_math`): **168,094 rollouts/sec**
  - Python FFI (`vex_rlvr.verify_code`, compile + execute + assert): **128,512 rollouts/sec**
  - 4-thread JSONL CLI (`vex rlvr --threads 4`, mixed math+code): **55,920 rollouts/sec**

## Build & Test

```bash
make
python3 tests/run_tests.py
python3 bench/compare.py
./build/vex bench
```

## Quick Usage

```bash
# Run any supported language (auto-detected)
./build/vex script.py
./build/vex eval "def fib(n): return n if n<=1 else fib(n-1)+fib(n-2)\nprint(fib(30))" --lang py --mode jit --stats

# Compile AOT to a tiny standalone ARM64 ELF64 executable
./build/vex build prog.c -o prog && ./prog

# RLVR Math / LaTeX equivalence verification (exact BigInt/BigRat + symbolic multi-point)
./build/vex verify-math '\boxed{\frac{6}{8} + \frac{1}{4}}' '1'
./build/vex verify-math '(x+1)^2' 'x^2 + 2x + 1'

# RLVR Multi-threaded JSONL rollout verifier
./build/vex rlvr --threads 4 --steps 1000000 < rollouts.jsonl
```

## Python RLVR Integration (GRPO / PPO / TRL)

```python
from bindings.vex_rlvr import verify_math, verify_code

r_math = verify_math(r"\boxed{\binom{50}{25}}", "126410606437752")
r_code = verify_code("def solve(n): return n*(n+1)//2", "assert solve(100) == 5050", lang="py")
```

## Architecture

- `include/vex_opcodes.h` — 64-bit fixed-width register bytecode (`op:8 | dst:8 | a:8 | b:8 | imm32:32`)
- `include/vex.h` — Split value+tag register file (`uint64_t[]` + `uint8_t[]`), Arena, BigInt/BigRat, VM, JIT, ELF, RLVR APIs
- `src/vm_arm64.S` — Hand-written AArch64 PIC assembly VM fast-path dispatch kernel
- `src/jit_arm64.c` — Direct AArch64 machine code JIT with W^X `mprotect` and callee-saved register pinning (`x20`–`x27`)
- `src/elf_arm64.c` — Standalone static AArch64 ELF64 binary emitter using Linux `svc #0` syscalls
- `src/arena.c`, `src/bigint.c`, `src/vm.c` — Arena allocator, arbitrary-precision BigInt/BigRat, VM slow-paths & builtins
- `src/lexer.c`, `src/compiler.c` — Single-pass polyglot lexer & register-allocating compiler (`py`, `js`/`ts`, `c`, `lua`, `rs`, `math`)
- `src/math_rlvr.c`, `src/rlvr.c`, `src/vex_exec.c` — Exact math/LaTeX verifier, multi-threaded JSONL RLVR runner, FFI exports
- `bindings/vex_rlvr.py` — Zero-dependency Python `ctypes` bindings
