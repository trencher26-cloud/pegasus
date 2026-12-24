# Native backend v0.1

Status: implemented by `backend/` (checkpoint PIR0.4.1). Toolchain: LLVM
`llvmorg-18.1.3` (commit `c13b7485b87909fcf739f62cfa382b55407433c0`),
pinned in `toolchain.lock` and enforced (§7).

## 1. Pipeline

```
file.peg --pegasus (Rust: sema, PURM, lowering, verifier)--> verified PIR
         --PIRB (spec/pir-bridge.md)--> pegasus-native (C++, C ABI)
         --> LLVM IR text --clang -O2 + runtime--> executable
```

`pegasus build file.peg out` runs all of it, finding `pegasus-native`
through `PEGASUS_NATIVE`, the runtime through `PEGASUS_RT` (the
`pegasus_rt` library or `backend/runtime/pegasus_rt.c`) and clang through
`PEGASUS_CLANG` (default `clang`). The CMake build produces
`pegasus-native`, `libpegasus_rt` and the tests.

`pegasus-native` emits textual LLVM IR directly. `pegasus build
--backend=mlir` instead gets the LLVM IR from `pegasus-mlir lower`
(found through `PEGASUS_MLIR`), which imports the same PIRB into the MLIR
dialect and lowers it through MLIR with exactly these semantics
(spec/mlir.md §5); the direct emitter stays the default.

## 2. The native subset

Only functions reachable from the entry are translated; anything outside
the subset is refused with `PEGASUS_ERR_UNSUPPORTED` ("not supported by the
native backend yet: …") — never translated approximately.

| Supported | Not yet (refused) |
|---|---|
| all integer types (`isize`/`usize` are 64-bit), `f32`, `f64`, `bool`, `char`, `str`, tuples (unit included), structs, enums, arrays, function values `fn(A) -> R`, references `&T` / `&var T` | `f16`, `bf16` (the interpreter does not implement them either), closures that capture function values of their own type (below), raw pointers, regions |
| constants, all binary and unary integer operations with trap / wrap / sat modes, `**`, shifts, comparisons (structural equality on tuples, structs, enums and arrays), `len` of a `str`, `conv` between number types, `print`, float arithmetic, comparisons and `**`, all lossless casts | `extern` calls |
| slots, `load`/`store`/`move`/`drop` with field and (bounds-checked) index paths; `borrow`, reborrow, `load`/`store` through references | |
| aggregates, `repeat`, `extract`, `extract_index`; `variant`, `tag`, `variant_field`; `closure`, `call_indirect`; direct calls; `br`, `cond_br`, `switch`, `ret`, `trap`, `unreachable` | |

## 3. Semantics

The native code reproduces the reference interpreter (spec/pir.md §5):

- **Integers** — Phase 0 §7 exactly: trapping `+ - *` via LLVM's
  overflow intrinsics; wrapping forms as plain arithmetic; saturating
  `+ -` via the saturation intrinsics and saturating `*` by the sign of the
  true product; division and remainder by zero trap; signed `MIN / -1`
  traps and `MIN % -1` is 0; a shift by at least the bit width traps; `**`
  traps unless the exact power fits (an exponent beyond `u32` traps unless
  the base is an unsigned 0 or 1); unsigned negation traps. 128-bit
  division does not use LLVM's `udiv i128`, which becomes compiler-rt calls
  that MSVC lacks: operands that fit 64 bits take one 64-bit division inline,
  others call the runtime's `pg_rt_udivmod128` (at most two 128-by-64
  divisions, in hardware on x86-64, with a portable version elsewhere), and an
  unsigned division by a constant power of two is a shift.
- **Floats** — IEEE 754 binary32 / binary64, never with fast-math flags.
  `+ - * /` are the LLVM operations; `%` (C `fmod`) and `**` with a float
  exponent (the C library's `pow`) are computed in `f64` and rounded, as in
  the interpreter. `**` with an integer exponent is repeated squaring in the
  base's own type (spec/semantics.md §4), by a runtime function that repeats
  the interpreter's operations one for one; an exponent outside `i32` traps.
  Comparisons with NaN are false, except `!=`.
- **`char`** — an `i32` holding a Unicode scalar value, compared unsigned.
- **`str`** — a view: the address of its UTF-8 bytes and their number, so
  text may contain NUL. Literals are constants in the executable, and every
  `str` value is a view of one, so a view cannot dangle. `==` compares
  lengths, then bytes; `<` and the others compare bytes, a prefix first.
  Both call the C library's `memcmp` in general. Against a short literal LLVM
  expands that call, so a `match` on short literals compiles to a length test
  and integer comparisons per arm. Strings that are built or changed at run
  time will need ownership and lifetime rules first (DEFERRED STR-1).
- **Places and references** — slots are stack allocations; a reference is
  the address of a place; `inout` writes reach the caller's storage. The
  verifier's provenance rule guarantees no reference outlives its frame, so
  the interpreter's dangling-reference trap is unreachable for verified
  PIR.
- **Large values** — a tuple, struct, enum, array or function value of more
  than 16 scalars (`backend/src/large.hpp`, one rule for both backends) lives
  in memory: its operand is the address of storage that is written once, where
  the value is defined, and only read afterwards. `load`, `store` and `move`
  copy with `memcpy`; taking a part out of a large value copies nothing.
  Functions receive large arguments by address (read-only, never aliased by
  anything written) and write a large result to storage of the caller's. A
  large block parameter is copied in two steps, edge to mailbox and mailbox to
  storage, so that a loop may permute its parameters. None of this is visible
  to the program, and trap order does not change. LLVM handles aggregate
  *values* one element at a time, at more than linear cost; the threshold was
  measured (bench/README.md); it counts scalars, not bytes, and is a heuristic
  for the x86-64 targets measured, not an optimum for every target. `PEGASUS_LARGE_LEAVES` overrides it for tests.
- **Enums** — a value is `{ i32 tag, payload 0, payload 1, … }`, with one
  payload struct per variant (empty for a variant without fields). `variant`
  zeroes the payloads of the other variants (in a large value they stay
  undefined and are never read); `tag` reads the tag; `variant_field` checks the tag and traps
  with the interpreter's `payload of the wrong variant (compiler bug)`
  otherwise (the frontend always tests the tag first, so LLVM removes the
  check). Equality compares the tags and the active payload only. The layout
  is internal: it is not an ABI, and overlapping the payloads is a later
  optimization (DEFERRED NATIVE-7).
- **Function values** — defunctionalized. The program is closed, so a value
  of type `fn(A) -> R` can only come from one of the reachable `closure`
  instructions of that type; it is an enum in disguise, with one variant per
  function and the captured values as its payload. Calling it is a `switch`
  over the variants and a direct call (`pg.call.fn<k>`), which LLVM can
  inline. There is no heap and no code address in a value, so nothing can
  leak or dangle: PIR does not drop temporary closures, and the language has
  no allocator yet. The price is a limit: a closure that captures function
  values of its own type (`compose(f, g)`) would contain itself and is
  refused (DEFERRED NATIVE-9). An indirect call counts one frame, as in the
  interpreter. Printing gives `<fn name>`.
- **Moves and drops** — `move` reads the place; `drop` has no observable
  effect, because no type in the subset has a destructor (the interpreter's
  drop trace is a test aid, not program output). PURM guarantees no use of a
  moved value. Destructors will make `drop` a call.
- **Traps** — the interpreter's messages, byte for byte, on standard error
  as `trap: <message>`, exit status 101. Native code prints no backtrace.
- **Result** — `main`'s value is printed in the interpreter's format
  (`interp::show`), followed by a newline; `()` prints nothing.

## 4. Runtime (`backend/runtime/pegasus_rt.c`)

`pg_rt_trap`, `pg_rt_trap_shift`, `pg_rt_trap_index` (messages with
run-time values), `pg_rt_print_int` (128-bit decimal), `pg_rt_udivmod128`, `pg_rt_int128_to_float` and
`pg_rt_float_to_int128` (128-bit integers and floats: the Windows link has no compiler-rt), `pg_rt_print_str`,
`pg_rt_print_float` (the shortest decimal that reads back, as Rust's `{:?}`;
it rounds the exact expansion itself, because C libraries round ties
differently), `pg_rt_print_char` and `pg_rt_print_text` (escapes from a table generated from Rust's,
kept in sync by `compiler/pir/tests/unicode_table.rs`), `pg_rt_pow`,
`pg_rt_powi`, `pg_rt_powif`,
and `pg_rt_run`, which runs the program on a thread with a 4 GiB reserved
stack.

**Output.** `print` calls `pg_rt_write_str` or `pg_rt_write_char` (the bytes as
they are) or the printing functions above, then `pg_rt_end_line`, which traps if
standard output has failed. The end of the program flushes and checks once more.
A trap flushes first. `SIGPIPE` is ignored, so that a closed pipe is the same
trap as in the interpreter instead of a silent end.

**Call depth.** A call deeper than **100 000 frames**, the interpreter's limit,
traps with the same `stack overflow (call depth limit reached)`, at exactly the
same call. Every function receives its depth as its last argument (the entry's
is 1) and passes one more to each function it calls, directly or through a
function value. It compares the depth with the limit only if the limit can be
reached there: a function that is neither on a cycle of the call graph nor
called from one has a greatest depth known at compile time
(`backend/src/call_depth.hpp`, one rule for both backends).

## 5. Differences from the interpreter

- `**` with a **float exponent** calls the platform's `pow` on both sides.
  Its last digit may differ between platforms; the interpreter and native
  code agree on one machine.
- The interpreter's **step limit** guards tests against runaway loops; it
  is not language semantics. Native code has none: a program the
  interpreter stops at the step limit runs on natively.
- A program whose frames are so large that 100 000 of them exceed the
  4 GiB stack would fault before reaching the depth limit (not observed;
  frames of a few kilobytes fit).
- No backtrace on a trap.

## 6. Verification (differential)

`tools/native_diff.py` (ctest `native_differential`) compares, for every
program, the interpreter and the native executable: stdout, exit status
and the trap message must be identical. Sources: `tests/native/*.peg`
(must all build), `tests/run/*.peg` (build or be refused as unsupported),
random single integer operations over all types and operators, random `f32` /
`f64` / `char` programs, random texts, nested
element reads and writes whose traps depend on their order, generated
programs (functions, `inout` parameters, borrowed returns, structs, enums, closures, arrays,
loops, branches, mixed overflow modes) and, with `--mutated`, fuzzing
corpora.

## 7. Toolchain pin

`toolchain.lock` pins one llvm-project commit for LLVM, clang and MLIR.

- **Provisioning** (`tools/provision_llvm.py`, both CI jobs): fetch the
  commit by its full id, require `HEAD` to equal it and the release tag to
  peel to it, build clang + MLIR from that checkout with
  `LLVM_APPEND_VC_REV=ON`, require the installed clang to report the
  version and commit, and write `pegasus-toolchain.json` with the SHA-256 of
  the clang binary. CI caches the install by the lock's hash.
- **Enforcement** (`tools/check_toolchain.py`, run at configure time and by
  the `toolchain_pinned` test): the clang must report the pinned version
  and commit; a different commit always fails. With `PEGASUS_LLVM_ROOT`
  (CI) the stamp must match the commit and the clang binary's hash. A
  distribution clang reports no commit and is refused unless
  `PEGASUS_ALLOW_UNPINNED_LLVM=ON`, which checks the version only and says
  that the commit is not enforced.

### 7.1 Prebuilt toolchain packages

Ordinary CI does not build LLVM. The toolchain builder
(`.github/workflows/toolchain.yml`) has two jobs. `build` (read-only
token; on a pull request with the `build-toolchain` label, or on a manual
run) builds the source pin with `tools/provision_llvm.py` on pinned images
(Linux: `ubuntu-24.04`, GCC 13.3, since `llvmorg-18.1.3` does not compile
with GCC 15; Windows: `windows-2025`, Server 2025 with Visual Studio 2026,
MSVC 19.52, which a consumer linking the package's C++ libraries must
match or exceed), runs the package-consumer smoke test on the install
prefix, packages it
(`tools/package_llvm.py pack`: a deterministic `tar.xz` of the whole
prefix, split into parts under GitHub's 2 GiB asset limit, plus a manifest
recording the source pin, the hashes, the stamp's clang hash and the build
host), and hands it over as a run artifact. `publish`, the only job with
write, OIDC and attestation permissions, runs only for a manual run on
`main`: it attests the build provenance of every part and publishes the
parts to the release `toolchain-llvm-<version>-<commit12>`. Published parts are
immutable: an existing asset with a different digest fails the builder.

`toolchain-packages.lock.json` pins each platform's package: release,
archive, SHA-256 and size of the archive and of every part, the source pin
it was built from (which must equal `toolchain.lock`), and the builder
workflow and ref whose attestation must verify. It changes only by a reviewed
commit (`tools/package_llvm.py record`).

CI runs `tools/fetch_llvm_package.py`: download the parts, check every
part's size and SHA-256 and the archive's SHA-256 against the lock, verify
every part's provenance attestation (`gh attestation verify
--signer-workflow --source-ref`), unpack with Python's `data` filter (nothing outside the
destination), and run `check_toolchain.py --require-stamp`. Then
`tools/package_llvm.py smoke` checks that the unpacked package is complete:
its clang compiles and runs a C program; `mlir-opt`, `mlir-translate` and
`mlir-tblgen` run; and `tools/llvm_smoke` configures through the installed
MLIR CMake package, builds against the installed headers and libraries, and
lowers a func/arith module to LLVM IR. A missing package, a hash mismatch or
a failed attestation fails CI; there is no fallback to an unverified
toolchain.
