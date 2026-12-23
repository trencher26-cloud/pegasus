# PIR0.6c — closures and function values in both native backends

Function values compile natively through the direct emitter and the MLIR
lowering alike. No change to the frontend, PIR semantics, the PIRB format or
the runtime.

## Design

Function values are defunctionalized (spec/native.md §3): a value of type
`fn(A) -> R` is a tagged value saying which function it is, with its captures
beside the tag, and an indirect call switches over the possible functions.
No heap allocation. A heap-allocated environment was rejected for now: PIR
does not drop temporary closures (`adder(1)(2)`), so it would leak, and the
language has no allocator or capture modes yet.

## Added

- `closure` and `call_indirect`; function types inside structs, enums,
  tuples and arrays; equality inside aggregates; printing (`<fn name>`).
- Enums and function values share one implementation ("sums") per backend.

## Refused

- A closure that captures function values of its own type, e.g.
  `compose(f, g)` (DEFERRED NATIVE-9). Both backends refuse it with the same
  message.

## Tests

- `tests/native/closures.peg`, `closures_unused.peg` (function types no
  closure has), `trap_closure.peg` (depth limit through a function value);
  `tests/run/compose.peg` (refused by both backends).
- `native_diff.py`: random programs now use closures with captures, named
  functions, returned closures and closures in structs.
