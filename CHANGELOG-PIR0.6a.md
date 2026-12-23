# PIR0.6a — enums in both native backends

First step of PIR0.6 (native subset expansion). Enums and pattern matching
compile natively, through the direct emitter and the MLIR lowering alike. No
change to the grammar, PIR semantics, the PIRB format or the runtime.

## Added

- Direct emitter (`backend/src/emit_llvm.cpp`) and MLIR lowering
  (`backend/mlir/lib/Lowering.cpp`): `variant`, `tag`, `variant_field`,
  enum types anywhere in the subset (nested, in structs, tuples, arrays,
  `Option` / `Result`), equality, and printing a result in the interpreter's
  format. Semantics and layout: spec/native.md §3.
- Equality and printing go through one internal helper per enum type
  (`pg.eq.enum<id>`, `pg.show.enum<id>`), so code size does not multiply
  with nesting.
- Reading the payload of an inactive variant traps with the interpreter's
  message on both paths.

## Tests

- `tests/native/enums.peg`: payload bindings, guards, wildcards, nested
  enums and options, `?`, reassignment, 128-bit payloads, result format.
- `tools/native_diff.py`: every generated random program now builds and
  matches enums (unit, tuple, record, nested, struct and array payloads).
- `tools/mlir_run.py` (ctest `mlir_run`), new: hand-written PIR certified by
  `pirb-verify`, compiled by both backends and run. Covers what the source
  language cannot express yet: `==` / `!=` on enums (PIR defines it; sema
  reserves it for the comparison traits) and an inactive variant's payload.

## Known limitation

Enum payloads do not overlap yet, so large enums use more memory than
necessary (DEFERRED NATIVE-7).
