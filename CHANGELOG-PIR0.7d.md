# PIR0.7d — equality on user types

First step of PIR0.7, phase 2. Closes DEFERRED SEMA-EQ.

## Added

- The core trait `Eq` (spec/semantics.md §4.9). `impl Eq for Point {}` compares
  every field in declaration order; an impl with its own `eq` decides for itself,
  also inside other types. `!=` is always the opposite of `==`.
- `Option`, `Result`, tuples and arrays compare if their contents do; `Option` and
  `Result` through ordinary conditional impls in `core`.
- `T: Eq` allows `==` and `!=` in generic code.
- T066, and messages that name the innermost type without `Eq` and what to add.

PIR, PIRB and both backends are unchanged. A type without a rule of its own uses
the structural comparison PIR already had; otherwise lowering generates a
function that compares part by part.

## Changed

- A constant used as a pattern is compared with `==`, so its type must implement
  `Eq`. Before, a struct constant was compared field by field although `==` on it
  was an error.

## Tests

- `native_diff.py --equality N` (60 and 20 in ctest): random nested types, some
  with an `eq` that prints when it runs. The generator predicts every result and
  every printed line, so it sees the order of comparison and where it stops.
- `tests/native/equality.peg` (also: the left operand is its value when it was
  evaluated), `tests/sema/accept` and `reject`.
