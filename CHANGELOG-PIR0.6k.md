# PIR0.6k — the end of PIR0.6

## Changed

- MLIR pass: a condition counts as a test of one bit only if the constant it
  compares with is a result the operation can have. `x % 2 == 7` is never true
  and is left to LLVM (review of PR #14). A matter of speed, not of correctness.

## Added

- `tools/build_time.py`: the cost of each build stage for both backends, also for
  generated programs of 10, 100 and 400 functions.
- `mlir_unit`: comparisons with possible and impossible constants. Three of the
  new checks fail with the previous matcher.

## Decision

- The direct emitter stays the default backend (DEFERRED MLIR-6). Building
  through MLIR costs 5 to 10 ms for a small program and nothing measurable for a
  large one, but it needs the pinned LLVM/MLIR package.

## PIR0.6 as a whole

| Planned | Done in |
|---|---|
| Enums | PIR0.6a |
| Floats and `char` | PIR0.6b |
| Closures and function values | PIR0.6c |
| `str` | PIR0.6d |
| Benchmarks | PIR0.6e |
| Optimization by measured cost | PIR0.6e to PIR0.6i: element access, large values, 128-bit division, call depth, small parameters |
| MLIR optimization passes | PIR0.6j, PIR0.6k |

Further optimization is not a goal by itself: a new pass needs a program that
shows a concrete cost.
