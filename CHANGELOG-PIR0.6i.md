# PIR0.6i — small parameters by value

Closes DEFERRED NATIVE-12: a call-heavy program (`bench/programs/calls`) runs
1.3 times faster in both native backends, `fib` 3 to 4 %. A change of the
frontend's lowering only: grammar, type rules, ownership rules, the PIR
instruction set and the PIRB format are untouched.

## Changed

- An `in` parameter whose type is Copy and has at most two scalars is passed by
  value instead of by reference (spec/pir.md §2.1). Functions that return a
  borrow keep references.
- What a program computes is unchanged. In particular an argument that names a
  place is still read when the call starts, after the later arguments:
  `f(x, { x = 5; 1 })` passes 5.
- **The depth limit, visible only within reach of it:** a function that now
  takes all its parameters by value needs no `.value` wrapper when used as a
  function value. The wrapper counted as a call, so recursion through such
  function values gets up to a third deeper before it traps. The interpreter
  and both backends still trap at the same call.

## Tests

- `native_diff.py --calls N` (100 and 20 in ctest): calls whose later arguments
  write what earlier ones name. The generator works out each answer itself, so
  it also catches mistakes of the frontend, which a comparison of backends
  cannot see. With the late read removed, 71 of 200 programs fail.
- `--depth` starts with a fixed grid: each of the seven kinds of recursion, on
  both sides of the limit. The random part is recalibrated: recursion through
  function values used to overshoot the limit nearly always.
- `tests/native/args.peg`: the order rule, with fixed answers.
- New benchmark `calls`.
