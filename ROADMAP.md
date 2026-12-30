# Roadmap

What is left until Pegasus has everything its grammar promises, in the order the
parts depend on each other. `DEFERRED.md` has the individual items. A milestone is
done when it is specified, implemented on all three paths (interpreter, direct,
MLIR), covered by tests that catch planted mistakes, and green on `main`.

| Milestone | Contents | Needs | Closes |
|---|---|---|---|
| Done | Grammar, checker, ownership, PIR, interpreter, two native backends, `len`, conversions, `print`, `Eq` | | |
| In review | `Ord` | | SEMA-EQ |
| M1 Memory | Borrow rule E1, `Drop`, allocation, `Box`, `Vec`, `String`, interpolation, `Span` (spec/memory-design.md) | The design settled | U009, U010, PURM-3, STR-1, NATIVE-6 |
| M2 Everyday language | Iterators, ranges as values, associated type projections, variant constructors as values, capture modes, `Map`, `Set`, `Hash` | M1 | U003, U008, U013, U015, PURM-2, NATIVE-9 |
| M3 Programs | Packages and modules across files, files, arguments, environment, errors, `extern` calls to C, test runner | M1 | PURM-5, SEM-1, SEM-10, NATIVE-2 (part) |
| M4 Compile time | `comptime`, constant expressions in types, `dyn Trait` | M2 | U001, U005, U007, U012, SEM-13 |
| M5 Checking | Effects, contracts, refinement types, units of measure | M4 | U002, U006, SEM-8 |
| M6 Concurrency | Threads, task scopes, `async`, parallel `for` | M1, M3 | U004 (part), U011, U014, PURM-6 |
| M7 Hardware | `@simd`, `@layout`, `f16`/`bf16`, precision, `kernel` functions on GPUs | M4, M6 | U004, U016, PIR-4 |
| M8 Tools | Formatter, language server, package manager, debug info, installers | M3 | PC-4, NATIVE-3 |
| 1.0 | Independent review, conformance suite, fuzzing, stability promise | all | PC-1, PC-2, PC-3 |

Speed is measured in every milestone (bench/README.md), and work on it follows
the measurements.

## How progress is protected

- `main` only changes through reviewed pull requests with green CI on Linux and
  Windows, merged as merge commits. Any milestone can be undone with one
  `git revert -m 1`.
- One milestone at a time, each from a green `main`.
- Tests are never removed or loosened to make a change pass; frozen golden files
  and file-format compatibility tests are permanent.
- Everything postponed is in `DEFERRED.md`, everything changed in a `CHANGELOG`.
