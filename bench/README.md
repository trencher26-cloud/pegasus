# Benchmarks

`tools/bench.py` builds every `programs/NAME.peg` with both native backends and
its twin `NAME.c` with the same clang at `-O2`, checks that all outputs agree,
and reports compile and run times. It is a tool to run by hand: timings on
shared CI machines are too noisy to gate on.

C is the yardstick, not an equal: Pegasus also checks overflow, bounds, shift
amounts and call depth.

## Reading these results

- Timings and one-off stress runs named "checked locally" in the changelogs
  come from the author's machine. CI repeats the fixed tests and a smaller
  random set, not those runs.
- The large-value threshold counts scalars, not bytes. It is a measured
  heuristic for x86-64, to be measured again for another target.

## Build time, 2026-12-24

`tools/build_time.py`, best of 7 runs, in ms. The frontend is the same for both
backends; clang includes the link. The generated programs have the given number
of functions, each with a loop, branches, checks, a struct and calls.

| Program | frontend | emit: direct / MLIR | clang: direct / MLIR | total: direct / MLIR | change | size: direct / MLIR |
|---|---|---|---|---|---|---|
| smallest benchmark (fib) | 3 | 3 / 7 | 44 / 44 | 50 / 55 | +10 % | 29 / 29 KiB |
| largest benchmark (enum_large) | 5 | 4 / 13 | 84 / 85 | 92 / 102 | +11 % | 29 / 29 KiB |
| 10 functions | 5 | 4 / 15 | 114 / 113 | 123 / 133 | +8 % | 34 / 33 KiB |
| 100 functions | 21 | 14 / 93 | 791 / 771 | 826 / 885 | +7 % | 56 / 56 KiB |
| 400 functions | 71 | 41 / 325 | 3100 / 2830 | 3211 / 3226 | 0 % | 140 / 139 KiB |

MLIR lowering takes about eight times as long as the direct emitter on the large
programs, but clang dominates, and has slightly less to do afterwards.
Executables have the same size.

Availability: `pegasus-mlir` is built only with the pinned LLVM/MLIR package (a
download of 751 MB on Linux, 614 MB on Windows) and is a 28 MB executable. The
direct emitter needs a C++17 compiler and is 0.5 MB. So it stays the default;
`--backend=mlir` selects the optimized path, and `--backend=direct` always works.

## PIR0.6j, 2026-12-24 (both arms ahead)

`baseline.json` holds the numbers of `main` before this change (`3242211`);
`bench.py --baseline bench/baseline.json` compares with it, as times divided by
the C twin's. The executables of a program now run in turns; two runs of
unchanged code agreed within 2 %.

| Program | C | direct | MLIR before | MLIR |
|---|---|---|---|---|
| collatz | 306 ms | 544 ms | 608 ms | 265 ms |
| bits (new) | 230 ms | 526 ms | 526 ms | 281 ms |

The other programs did not change measurably on the MLIR path. `collatz` first
seemed limited by its overflow checks: without them it ran in 300 ms. The checks
themselves are cheap; what cost time was the unpredictable branch they keep LLVM
from removing.

**Why the pass is narrow.** Applied to every condition, with a limit of eight
operations, it made programs with predictable branches slower (ms, MLIR path):

| Condition | Before | Both arms ahead |
|---|---|---|
| `if acc > r { acc - r } else { 0 }` | 255 | 752 |
| `if i & 1023 == 0 { … }`, rarely true | 192 | 515 |
| `if i & 1 == 0 { … }`, `i` a counter | 340 | 553 |

Seven operations, a signed `collatz`, already lost a little (242 to 257 ms),
hence the limit of six.

## PIR0.6i, 2026-12-24 (small parameters by value)

Same machine and method; the frontend before and after, with the same
backends, in ms:

| Program | C | before (direct) | before (MLIR) | direct | MLIR |
|---|---|---|---|---|---|
| calls (new) | 211 | 347 | 345 | 263 | 261 |
| fib | 112 | 236 | 234 | 227 | 227 |

The other eight changed by less than 3 %. Limits of 1, 2 and 4 scalars gave the
same times for `calls` and `fib`: the gain comes from single integers.

Where the rest goes, measured by changing one thing at a time:

- **fib:** 227 ms, or 180 ms without the depth check. Most of the rest is
  presumably the overflow checks; they also rule out the rewriting that C allows.
- **collatz:** C computes both arms and selects one without a branch. Pegasus
  cannot, because `3 * n + 1` may trap.
- **enum_small:** the two backends emit the same loop with its blocks in
  another order. Alignment flags alone move it between 305 and 511 ms, so the
  13 % "regression" of PIR0.6h was code placement, not generated code.

## PIR0.6h, 2026-12-24 (call depth)

Same machine; C, the previous direct emitter and the new code run in turns,
best of 13 runs each, in ms:

| Program | C | before (direct) | direct | MLIR |
|---|---|---|---|---|
| closures | 1004 | 983 | 925 | 921 |
| collatz | 305 | 546 | 542 | 605 |
| div128 | 35 | 49 | 48 | 48 |
| enum_large | 139 | 190 | 185 | 186 |
| enum_small | 284 | 449 | 509 | 304 |
| fib | 112 | 374 | 237 | 235 |
| matmul | 188 | 195 | 191 | 191 |
| sieve | 103 | 155 | 154 | 113 |
| strings | 1059 | 243 | 243 | 243 |

Largest costs left: `fib` (2.1 times C; see PIR0.6i for where it goes) and `collatz` (1.8 times: overflow checks that C does not make).

## PIR0.6g, 2026-12-24 (128-bit division)

Same machine and method. `div128` runs in 0.05 s (direct) and 0.08 s (MLIR)
instead of 2.8–2.9 s; C takes 0.06 s. The other programs do not divide 128-bit
numbers. The largest measured cost left is the call-depth check (NATIVE-11):
`fib` takes about three times as long as C.

## PIR0.6f, 2026-12-24 (large values in memory)

Linux x86-64, 2 virtual CPUs (Intel Xeon 2.60 GHz), clang 18.1.3 (pinned),
median of 9 runs. A shared virtual machine: treat differences below about 30 %
as noise, in particular those between the two backends.

| Program | Measures | C | direct | MLIR | build |
|---|---|---|---|---|---|
| closures | run-time chosen function values | 1.01 s | 0.98 s | 1.01 s | 0.1 s |
| collatz | checked integers, branches | 0.31 s | 0.59 s | 0.70 s | 0.1 s |
| div128 | 128-bit `/` and `%` | 0.06 s | **2.95 s** | **2.77 s** | 0.1 s |
| enum_large | eight variants of eight words | 0.14 s | 0.19 s | 0.20 s | 0.1–0.2 s |
| enum_small | bytecode loop over small enums | 0.30 s | 0.45 s | 0.39 s | 0.1 s |
| fib | calls | 0.11 s | 0.38 s | 0.40 s | 0.1 s |
| matmul | floats in nested arrays | 0.22 s | 0.24 s | 0.28 s | 0.1 s |
| sieve | array elements, bounds checks | 0.11 s | 0.16 s | 0.17 s | 0.1 s |
| strings | `match` on text | 1.09 s | 0.25 s | 0.24 s | 0.1 s |

Compared with PIR0.6e, `sieve` builds in 0.1 s instead of 23 s, `matmul` in 0.1 s
instead of 1.5–2.5 s, and `enum_large` runs about twice as fast. A program that
passes a 4 096-element array by value compiled in 84–94 s and now takes 64 ms.

**The threshold.** Values of more than 16 scalars live in memory. With the
direct emitter, clang took at most 0.2 s for every program at every threshold
tried from 0 to 128, so run time decides. Best of 3 runs, in ms:

| Value passed around | 0 | 4 | 8 | 16 | 32 | 64 | 128 |
|---|---|---|---|---|---|---|---|
| enum of a struct of 4 words (9 scalars) | 21 | 22 | 21 | 42 | 39 | 31 | 27 |
| enum of a struct of 8 words (17) | 18 | 14 | 15 | 20 | 33 | 70 | 52 |
| enum of a struct of 16 words (33) | 19 | 17 | 15 | 18 | 15 | 145 | 73 |

Values of 17 and more scalars are clearly faster in memory, smaller ones differ
by less than the noise in most programs.

What to do next, by measured cost: 128-bit division (MLIR-3, done in PIR0.6g),
30 to 50 times slower than compiler-rt; the call-depth check (NATIVE-11), three to five times on
`fib`; the enum layout (NATIVE-7), about 1.4 times for large enums.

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

What these numbers said, in order of weight (1 is fixed in PIR0.6f):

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
