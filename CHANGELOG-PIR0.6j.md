# PIR0.6j — the first MLIR optimization pass

On the MLIR path, `collatz` runs 2.3 times faster than before and a little
faster than its C twin, with every overflow check in place; `bits`, a new
benchmark, 1.9 times faster. The frontend, PIR, PIRB, the direct emitter and the
meaning of any program are unchanged.

## Added (spec/mlir.md §6)

- **Both arms ahead:** a branch on a bit of data, whose arms only compute and
  check, computes both arms and selects. If a check fails, the original code
  runs, so the same trap fires, or none.
- **Constant operands:** the overflow of `x * c`, and of unsigned `x + c` and
  `x - c`, is a comparison. Divisions by a constant are checked only if the
  constant is 0 or -1.
- `PEGASUS_MLIR_OPT=0` leaves the pass out.

## Benchmarks

- `bench/baseline.json`: the numbers of `main` at `3242211`.
  `bench.py --baseline` compares with it. The executables now run in turns.

## Tests

- `native_diff.py --branches N` (100 in ctest): arithmetic with constants at the
  exact edge of its range, and branches where a check fails in the arm taken, or
  only in the other one. Three deliberately broken versions of the pass each
  fail 11 to 18 of 100 programs.
- `mlir_unit`: the pass leaves alone counters, comparisons, calls, writes,
  divisions that could trap and shifts that could be undefined.

## Ledger

- MLIR-5 closed for the first pass; new MLIR-6 (the direct emitter does not have
  these optimizations).
- PIR-DEPTH-1 is now a language-semantics decision (review of PR #13).
- New GRAMMAR-B, found by the new generator: a long loop body after
  `while n < 6` is a syntax error. Not changed: it touches the grammar.
