# PIR0.6g — fast 128-bit division

`/` and `%` on `u128` and `i128` are about 35 to 65 times faster on the `div128` benchmark in both native
backends, level with C. Closes DEFERRED MLIR-3. No change to the frontend, PIR,
the PIRB format or the meaning of any program.

## Changed

- `pg.udivmod128` no longer loops over 128 bits. Operands that fit 64 bits take
  one 64-bit division inline; others call the new runtime function
  `pg_rt_udivmod128`, which needs at most two 128-by-64 divisions: the `div`
  instruction on x86-64 (`_udiv128` under MSVC), Knuth's algorithm D elsewhere.
- An unsigned division or remainder by a constant power of two is a shift or a
  mask.

## Tests

- ctest `runtime_div128`: edge values and 3 million random cases, each with the
  hardware and the portable division, checked against the definition
  (`n = q * d + r`, `r < d`).
- `native_diff.py --div128 N` (40 in ctest): operands of every size, constant
  divisors, signs, MIN and -1, division by zero.
- Checked once, locally: 60 million random cases, and 286 generated programs
  whose unsigned results equal Python's.

## Notes from the review of PR #10

- bench/README.md and spec/native.md now say that local stress runs are not
  repeated by CI, and that the large-value threshold counts scalars and is a
  heuristic for the targets measured.
