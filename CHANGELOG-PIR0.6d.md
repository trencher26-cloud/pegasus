# PIR0.6d — `str` in both native backends

`str` compiles natively through the direct emitter and the MLIR lowering
alike. With it, every `tests/run` program compiles natively except
`compose.peg`, refused by design (DEFERRED NATIVE-9). No change to the
grammar, sema, PIR semantics or the PIRB format.

## Added

- `str` values as `{ ptr, i64 }` views of constants; `==`, `!=`, byte
  ordering, `match` on text, `str` inside structs, enums, tuples, arrays and
  closures; printing identical to Rust's `{:?}` (`pg_rt_print_text`).
- String `match` arms compile to a length test and integer comparisons: at
  `-O2` no `memcmp` call remains (checked on both paths).

## Fixed

- The C++ PIRB reader accepted text that is not UTF-8; the Rust reader always
  refused it. Both refuse it now (`abi_test`: six malformed forms).

## Tests

- `tests/native/strings.peg`; `native_diff.py --strs N` (100 in ctest):
  random texts with shared prefixes, NUL, escapes and any script.
- `native_diff.py` is stricter: a `tests/run` program may be outside the
  native subset only if it is listed (`RUN_UNSUPPORTED`), so coverage cannot
  shrink. The self-test covers both cases (12 scenarios).
- Fixtures that used `str` as the example of an unsupported type now use
  `compose.peg` and `f16`.
- Checked once, locally: 2 724 129 texts (every `char` alone and between
  others, and random ones) print byte for byte as Rust prints them, under
  the address and undefined-behaviour sanitizers.
