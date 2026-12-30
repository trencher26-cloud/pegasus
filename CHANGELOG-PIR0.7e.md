# PIR0.7e — ordering

Second step of PIR0.7, phase 2, which it completes.

## Added

- The core trait `Ord` and the enum `Ordering { Less, Equal, Greater }`
  (spec/semantics.md §4.10). `impl Ord for Version {}` orders by the fields in
  declaration order, enums by the position of the variant first; an impl with its
  own `cmp` decides for itself, also inside other types.
- `<`, `>`, `<=` and `>=` on every type that implements it, all four defined by
  `cmp`. `T: Ord` allows them in generic code, and `==` with them.
- `Option`, `Result`, tuples and arrays are ordered if their contents are.
- `x.cmp(y)` and `x.eq(y)` on built-in types.
- Floats keep their direct comparisons but do not implement `Ord`. `bool` still
  has no order.
- T067: an empty `impl Ord` for a type with an `eq` of its own.

PIR, PIRB and both backends are unchanged.

## Fixed

- An impl of a trait whose supertrait the type does not implement was accepted,
  and calling the missing method ended in an internal compiler error. It is now
  T068.

## Tests

- `native_diff.py --ordering N` (60 and 20 in ctest): random nested types, some
  with a `cmp` that prints when it runs, against an order computed by the
  generator itself.
- `tests/native/ordering.peg`; `tests/sema/accept/ordering.peg`,
  `reject/ordering.peg`, `reject/supertraits.peg`.
