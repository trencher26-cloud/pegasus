# PIR0.7c — `std.io.print`

Third step of PIR0.7; it completes phase 1 (`len`, checked conversions,
printing).

## Added

- The built-in package `std` with one function, `std.io.print`: a `str`, number,
  `bool` or `char` and a line break to standard output (spec/semantics.md §8).
  A program's own item named `std` takes priority.
- PIR instruction `print`, in the interpreter and both native backends; PIRB
  1.3, instruction tag 26. Older files are still read and cannot use it.
- L004: the initializer of a constant must not print, however indirectly.
  Constants are evaluated at every use.

## Behaviour of output

- Everything printed before a trap is written, before the trap's message.
- Output that cannot be written is a trap, `cannot write to standard output`, in
  the interpreter and native programs alike. Native programs ignore `SIGPIPE`.
- `pegasus run` writes output while the program runs.

## Not included

- Printing structs, enums, tuples, arrays and `Option`: it needs a design for
  formatting. The list of printable types is private to `std`, so nothing
  depends on it yet.
- Printing without a line break, standard error, input, string interpolation.

## Tests

- `native_diff.py --prints N` (80 and 10 in ctest): the generator predicts every
  line and the exit status, through calls, operands, short circuits, branches,
  loops, `match` and traps.
- `tools/output_test.py` (ctest `native_output`): 50 000 lines, `\n` on every
  platform, output before a trap in one stream, a full device, a closed pipe.
- `tests/native/print.peg` and `trap_print.peg` with `//@ output:` lines, which
  the corpus test now checks; type checker, verifier, bridge, dialect and writer
  tests; constants that print.
