# PIR0.6h — a cheaper call-depth check

Closes DEFERRED NATIVE-11: `fib` runs 1.6 times faster in both native backends.
No change to the frontend, PIR, the PIRB format or the meaning of any program;
the stack-overflow trap fires at exactly the same call as before.

## Changed

- The call depth is an argument instead of a global counter: no memory access,
  and nothing to undo on return. `pg_rt_depth` is gone from the runtime.
- A function checks its depth only if recursion can reach the limit there
  (`backend/src/call_depth.hpp`, shared by both backends).
- The runtime's trap functions are marked `cold`.

## Fixed

- MLIR path: stack slots came after the call-depth check. Once the check was
  inlined, they were no longer in the entry block, and LLVM allocated them
  dynamically on every call. They now come first; `sieve` runs 1.3 times
  faster on that path.

## Tests

- `native_diff.py --depth N` (40 in ctest): recursion that ends within a few
  frames of the limit, about half on each side of it: direct, tail, mutual,
  through function values and closures, with large values, below plain functions
  and with plain functions below it.
- `abi_test`: the rule for which functions check their depth.
- `mlir_roundtrip.py`: in every lowered corpus program, on both paths, stack
  slots lead their function.
