# Benchmarks

`tools/bench.py` builds every `programs/NAME.peg` with both native backends and
its twin `NAME.c` with the same clang at `-O2`, checks that all outputs agree,
and reports compile and run times. It is a tool to run by hand: timings on
shared CI machines are too noisy to gate on.

C is the yardstick, not an equal: Pegasus also checks overflow, bounds, shift
amounts and call depth.

## PIR0.6e, 2026-12-23

Linux x86-64, 2 virtual CPUs (Intel Xeon 2.60 GHz), clang 18.1.3 (pinned),
median of 7 runs. A shared virtual machine: treat differences below about 30 %
as noise, in particular those between the two backends.

| Program | Measures | C | direct | MLIR | build |
|---|---|---|---|---|---|
| closures | run-time chosen function values | 1.11 s | 1.14 s | 1.22 s | 0.1 s |
| collatz | checked integers, branches | 0.32 s | 0.61 s | 0.68 s | 0.1 s |
| div128 | 128-bit `/` and `%` | 0.10 s | **3.27 s** | **3.19 s** | 0.1 s |
| enum_large | eight variants of eight words | 0.17 s | 0.36 s | 0.35 s | 0.4–0.7 s |
| enum_small | bytecode loop over small enums | 0.53 s | 0.48 s | 0.43 s | 0.1 s |
| fib | calls | 0.12 s | 0.54 s | 0.66 s | 0.1 s |
| matmul | floats in nested arrays | 0.26 s | 0.24 s | 0.33 s | 1.5–2.5 s |
| sieve | array elements, bounds checks | 0.16 s | 0.18 s | 0.15 s | **23 s** |
| strings | `match` on text | 1.11 s | 0.25 s | 0.25 s | 0.1 s |

Before this version `matmul` and `sieve` did not finish within 60 s, and
`enum_small` took 1.3–1.8 s: reading one element copied the whole array.

What the numbers say, in order of weight:

1. **Large values** (DEFERRED NATIVE-10). LLVM handles a large array *value* one
   element at a time. `[false; 8192]` alone costs 23 s of compile time, and
   passing or returning a 4 096-element array by value was measured at 84–94 s.
2. **128-bit division** (MLIR-3): about 32 times slower than compiler-rt.
3. **Calls** (NATIVE-11): the call-depth counter, a load, a store and a check
   on entry and another update on return, makes `fib` 4.6–5.5 times slower
   than C.
4. **Enum layout** (NATIVE-7): about twice C with overlapped payloads in the
   worst case, nothing measurable for small enums.
5. `strings` is faster than C because the C twin calls `strcmp`, while
   Pegasus knows every length.
