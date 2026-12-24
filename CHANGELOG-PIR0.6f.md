# PIR0.6f — large values in memory

Both native backends keep a tuple, struct, enum, array or function value of
more than 16 scalars in memory instead of in an LLVM aggregate value
(spec/native.md §3). Closes DEFERRED NATIVE-10. No change to the frontend, PIR,
the PIRB format, the runtime or the meaning of any program.

## Why

LLVM processes an aggregate value one element at a time, at more than linear
cost. Passing a 4 096-element array by value took 84–94 s to compile and now
takes 64 ms; `sieve` went from 23 s to 0.1 s. `enum_large` runs twice as fast.

## Changed

- Operands of large type are addresses of storage that is written once and
  then only read. Large arguments and results travel by address. One rule and
  one threshold for both backends: `backend/src/large.hpp`.
- Equality and printing of large values loop, so the limits of 1 024 elements
  (equality) and 4 096 elements (printing) are gone.
- Array fills are out-of-line helpers. Inlined, nested fills were unrolled and
  split into thousands of variables: a random test program compiled for more
  than 300 s, and now takes 0.4 s.

## Tests

- `large_values.peg`, `large_arrays.peg`; `mlir_run`: a loop that permutes
  large block parameters, and a conditional branch to one block with a
  different large argument on each side.
- `native_diff.py --large N` (60 in ctest): random nested types around the
  threshold, built, edited, selected, swapped, captured, passed, returned,
  compared and printed.
- New ctest `native_differential_in_memory`: everything again with
  `PEGASUS_LARGE_LEAVES=0`, which keeps every aggregate in memory.
- A build that takes more than 90 s is now a test failure, not a hang.
- Checked once, locally: 1 500 random programs, 3 000 builds, the slowest
  1.2 s.
