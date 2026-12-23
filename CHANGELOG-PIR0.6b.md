# PIR0.6b — floats and `char` in both native backends

`f32`, `f64` and `char` compile natively through the direct emitter and the
MLIR lowering alike. `f16` and `bf16` stay refused (the interpreter does not
implement their arithmetic either). No change to the grammar or the PIRB
format.

## Added

- Arithmetic, `%`, `**`, negation, comparisons (NaN included), every
  lossless cast, constants, equality inside aggregates and enums, and result
  printing. Never with fast-math flags. Semantics: spec/native.md §3.
- Runtime: `pg_rt_print_float`, `pg_rt_print_char`, `pg_rt_pow`,
  `pg_rt_powi`, `pg_rt_powif`. `pegasus build` links `-lm` on Unix.

## Changed (interpreter)

- `float ** integer` is now defined, as repeated squaring
  (spec/semantics.md §4). The interpreter used Rust's `powi`, whose algorithm
  is unspecified and may differ between platforms, so the reference could
  have disagreed with itself across operating systems.

## Tests

- `tests/native/floats.peg`; `native_diff.py --floats N` (150 in ctest):
  random `f32` / `f64` / `char` programs with special values.
- `compiler/pir/tests/unicode_table.rs` keeps the runtime's table of escaped
  characters equal to Rust's.
- Checked once, locally: the runtime prints 9 017 646 floats (every binade
  boundary, subnormals, random bit patterns) and all 1 112 064 `char`s
  byte for byte as Rust does. This found two bugs before they were
  committed: C libraries round decimal ties differently from Rust, and the
  scientific-notation threshold must be compared in the float's own type.

## Known limitation

`**` with a float exponent is the platform's `pow`; its last digit may differ
between operating systems (DEFERRED NATIVE-8).
