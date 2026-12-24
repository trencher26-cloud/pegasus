# PIR0.7b — checked conversions between numbers

Second step of PIR0.7, phase 1.

## Added

- `x.to_T()` between all integer types, `f32` and `f64`, giving an `Option<T>`:
  `None` if the value does not fit (spec/semantics.md §4.8). Floats lose their
  fraction on the way to an integer. `as` stays lossless only; its error now
  names the conversion to use.
- PIR instruction `conv`, defined for every value (integers wrap, floats are
  clamped or rounded), in the interpreter and both native backends. Lowering
  puts comparisons around it.
- PIRB 1.2: instruction tag 25. Readers still read 1.0 and 1.1 files, and refuse
  the tag in them; the C++ writer refuses to write it as an older version.
- Runtime: `pg_rt_int128_to_float`, `pg_rt_float_to_int128`.

## Notes

- A conversion to a float rounds to nearest and is `None` only if the result
  would be infinite. Requiring an exact result would make `0.1f64.to_f32()` None.
- The conversions count as inherent methods, so they are found before a trait
  method with the same name on a number type. Through a generic bound the trait
  method is still reached.
- `f16`, `bf16`, `bool` and `char` have no conversions yet.

## Tests

- `native_diff.py --conversions N` (80 and 10 in ctest): 48 conversions per
  program between random types, at the edges of both. The generator works out
  every answer with exact arithmetic. Six deliberate mistakes in the bounds were
  all caught in 300 programs.
- `tests/native/conversions.peg`, `tests/sema/accept` and `reject`; verifier,
  bridge, dialect and writer tests; `conv_total.mlir` for values out of range,
  which no source program passes to `conv`.
