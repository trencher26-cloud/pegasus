# PIR0.7a — `len`

First step of PIR0.7 (language completeness), phase 1.

## Added

- `x.len` on arrays (elements) and `str` (UTF-8 bytes), as `usize`
  (spec/semantics.md §4.7), in the interpreter and both native backends.
- PIR unary operation `len` for `str`. The length of an array is a constant.
- PIRB 1.1: tag 3 of the unary operations. All readers still read 1.0 files, and
  refuse the new tag in them. The C++ writer refuses to write it as 1.0.

## Decision

- `len` is a property, not a method: the Phase 0 examples write `a.len`. For
  `x.len()` the error says what to write. The grammar is unchanged, and so is
  every program with its own `len` field or `len()` method.

## Not included

- `x.len` as an array length in a type (`[0; a.len]`) needs compile-time
  evaluation (U007).

## Tests

- `tests/native/len.peg`, `trap_len_index.peg`; `tests/sema/accept/len.peg`,
  `reject/len.peg`, `reject/len_ownership.peg` (assignment, `inout`, method form, wrong types, moved values).
- Verifier, bridge (Rust and C++), dialect and writer tests for the new
  operation and the version rule.
- `native_diff.py --strs` now loops up to `xs.len` and sums the lengths of random
  texts.
