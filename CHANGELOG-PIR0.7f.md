# PIR0.7f — a borrow is protected until its call returns

First step of the memory milestone (E1). It closes a hole that would become a use
after free once values own heap memory.

## Changed: programs that are now rejected (O014)

An operand of a call reserves the place it names until the call returns
(spec/purm.md §3.1). A later operand may not move, assign or exclusively borrow a
place that overlaps it. This holds for every type, Copy or not, and every size.

- `two(at(v, 0), eat(v))` was accepted; the interpreter trapped, native code went on
  with a moved value.
- `f(x, { x = 5; 1 })` passed 5. Write `let old = x` to pass the old value.
- `a == { a = b; c }` for a type that is not Copy compared a bitwise copy.

The same rule covers receivers, called closures, index bases, `match` guards and
`for` loops over arrays.

## Fixed

- `?` did not check what the function's `defer`s read, so a `defer` could read a
  moved value and trap. It is now O001, as it was for `return`.

## Simplified

- Lowering no longer delays the reading of `in` arguments: nothing can change them.
  PIR, PIRB and both backends are unchanged.

## Tests

- `native_diff.py --borrows N` (100 and 20 in ctest): operands of every kind over
  values that are not Copy. The generator predicts whether the program is legal, for
  which places it must be refused, and its output. `--calls` does the same for Copy
  arguments. A predicted refusal must happen on all three paths with the same errors.
- New: `tests/sema/reject/call_borrows.peg`, `call_borrows_copy.peg` (`i32`, `str`,
  tuple, array, `Option`, structs of 1, 2, 3 and 20 fields, generics, function
  values), `try_defer.peg`; `tests/sema/accept/call_borrows.peg`.
- Existing tests that relied on what is now rejected:

  | Test | Case | Now |
  |---|---|---|
  | `tests/native/args.peg` | `f(x, { x = 5; 1 })`, `f(x, bump(&x))`, `f(a[i], { …; a[0] = 9; 1 })`, `f(at(a, 1), { a[1] = 5; 1 })` | rejected in `call_borrows_copy.peg`; the file now covers what stays legal |
  | `tests/native/equality.peg` | `u == { u = …; … }`, not Copy | rejected in `call_borrows.peg`; kept here for a Copy type |
  | `tests/native/ordering.peg` | `v < { v = …; … }`, not Copy | the same |
  | `native_diff.py --calls` | about half of its programs | predicted refusals |
