# PIR0.6e — benchmarks, and element reads in place

## Added

- `bench/programs` (nine programs, each with a C twin) and `tools/bench.py`:
  compile time per stage, executable size, median run time, and a check that
  all outputs agree. Results and conclusions: bench/README.md.

## Changed (frontend)

- **Reading `xs[i]` loaded the whole array**, then picked the element. Reads
  now use a path, as writes always did (spec/pir.md). `for x in xs` copied
  the array on every iteration and now copies it once. `sieve` and `matmul`
  went from more than 60 s to C-level run times; `enum_small` is about three
  times faster. Meaning and trap order are unchanged, and the interpreter
  benefits as well.

## Tests

- `index_order.peg`, `trap_index_order.peg`; `native_diff.py --places N` (80
  in ctest): nested element reads and writes with failing indexes.
- `compiler/pir/tests/run.rs`: the PIR of element reads contains no
  whole-array load.
- Checked once, locally: 5 000 generated programs, 2 754 of which trap,
  behave identically under the previous frontend and this one. (The three-way
  test cannot see a frontend mistake, since all three share the PIR.)

## Found, not fixed here

- DEFERRED NATIVE-10 (large values cost LLVM minutes), NATIVE-11 (call-depth
  check); MLIR-3 and NATIVE-7 now carry measurements.
