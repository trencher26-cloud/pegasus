# Memory design (draft for review)

Status: **proposal, nothing here is implemented.** It covers destructors,
allocation, `Box`, `Vec` and `String`. Once the decisions in section 9 are made,
the settled rules move into purm.md, pir.md and native.md and this file goes.

## 1. Goals

1. Safe code cannot use freed memory, free twice, or read uninitialized memory.
2. Destruction happens at a point that can be read off the source. There is no
   garbage collector.
3. No cost where nothing is owned: a type without a destructor compiles as today.
4. No lifetime names in source (Phase 0 §6). Borrows stay second-class.
5. The interpreter detects every violation, so the three-way tests can prove that
   the checker and the backends are right.

## 2. First, close a hole that exists today

A borrow passed to a call must stay valid until the call returns. The checker
enforces this only for `&` arguments. This program is accepted:

```
fn at(v: V, i: usize) -> in R = v.a[i]
fn eat(v: own V) -> i32 = 3
two(at(v, 0), eat(v))        // `v` is moved while its element is borrowed
```

The interpreter traps ("invalid reference path"); both native backends print
103. On the stack that is a wrong acceptance. With a heap it is a use after free.

**Rule E1.** While a call, method call or operator evaluates its operands, a place
that an earlier operand borrows may not be moved, assigned, or passed as `&` by a
later one, directly or inside a block. A new error code, O014, reports it.

- Only non-Copy operands are borrowed. A Copy operand counts as copied when it is
  evaluated, so `f(x, { x = 2; 3 })` stays legal for every Copy `x`, whatever its
  size. The rule goes by the type, not by how the ABI passes it.
- This rejects some programs that are accepted today, for example
  `two(v.a[0], { v = other; 2 })` with a non-Copy element.
- `match` on a borrowed value and `for` over a place follow the same rule for as
  long as they hold the borrow.

## 3. Destructors

```
pub trait Drop {
    fn drop(inout self)
}
```

- **When.** At the end of the owner's scope, in reverse order of declaration,
  after the scope's `defer`s (purm.md §5, unchanged). A moved value is destroyed
  by its new owner. Each value is destroyed exactly once.
- **Order inside a value.** Its own `drop` first, then its fields in declaration
  order. Tuples and arrays go from first to last, enums through the active variant.
- **Assignment.** `x = e` evaluates `e`, destroys the old value, then stores. This
  now also holds for fields and elements (PURM-3).
- **Temporaries** are destroyed at the end of the statement that creates them, in
  reverse order. In a condition that is the end of the condition; for a `match` or
  `for` subject, the end of the `match` or loop.
- **Closures** destroy what they captured.
- **Restrictions**, each a compile error:
  - a type with `Drop` cannot be `Copy`;
  - a field cannot be moved out of a type that has its own `drop`;
  - `x.drop()` cannot be called. `core.mem.drop(x)` takes ownership and ends it.
- **Traps do not run destructors.** A trap ends the process, as today, and the
  operating system reclaims the memory. So there is no unwinding, and no cost for it.
- **Leaks are safe but not silent.** Safe code cannot leak by accident, since there
  is no reference counting yet. The interpreter reports what is left at exit.

## 4. Allocation

- **One global allocator** in the runtime (`malloc`/`free` at first), behind three
  functions, so it can be replaced without touching the language.
- **Failure traps** ("out of memory"). Variants that return a `Result` can be added
  later without changing these.
- **Raw operations** live in `core.mem`: allocate, free, read, write and offset,
  on `*var T`. They need `unsafe(cap: RawMemory)`, which already parses and
  resolves. No new syntax.
- Only `std` uses them at first. `Box`, `Vec` and `String` are written in Pegasus
  on top of them, so the compiler gets no built-in knowledge of `Vec`, and the
  same tests cover library and user code.
- **PIR** gains `alloc`, `free`, `ptr.offset`, `ptr.load`, `ptr.store` (PIRB 1.4)
  and a real `drop`. Older readers refuse them, as for every minor version so far.
- **The interpreter's heap is a checker.** Each allocation has an identity, a size
  and a map of what is initialized. Use after free, double free, out of bounds,
  uninitialized reads and leaks each have their own message.

## 5. Box, Vec, String

- **`Box<T>`**: one owned heap value. It allows recursive types (T020 today), and
  later the closures of NATIVE-9.
- **`Vec<T>`**: pointer, length, capacity; growth doubles. `v[i]` is bounds-checked
  like an array. `v.len` is a property, like that of arrays and `str`.
- **`String`**: a `Vec<u8>` that is always valid UTF-8. Interpolation builds one.

**Element access.** `-> inout T` is not in the grammar, and this design does not
need it. A core trait gives the address of an element, and the compiler turns
`v[i]` into a place that borrows `v`:

```
pub trait Index<T> {
    fn place(self, i: usize) -> *var T
}
```

`v[i]`, `v[i] = x` and `f(&v[i])` (the last two only if `v` may be changed) then
follow the existing rules for places,
plus E1. Implementing it needs `unsafe(cap: RawMemory)`.

## 6. Views: `str`, `Span`

`str` is Copy and can be stored anywhere, which is safe only because every `str`
views a constant. If a `String` could hand out a `str`, that view could outlive it.

**Proposal.** `str` keeps meaning "text that lives forever". Views of owned data
are separate, second-class types: `Span<T>` for elements and `Text` for UTF-8.
They may be parameters, borrowed results and temporaries, but not fields,
elements, captures or owned results. `[T; N]` and `Vec<T>` convert to `Span<T>` in
argument position, `str` and `String` to `Text`. So a function that takes `Text`
accepts both, copies nothing, and needs no lifetimes.

## 7. Speed

- A drop flag exists only where a move is conditional; elsewhere the drop is
  placed or removed at compile time.
- Types without a destructor get no drop code.
- A move is a copy of the handle (24 bytes for a `Vec`), never of the contents.
- `inout` is exclusive under E1, so LLVM may be told `noalias`. Measured before it
  is switched on, as every optimization so far.
- New benchmarks against C and Rust: push and read a `Vec`, build a `String`,
  walk a tree of `Box`es.

## 8. How it will be proven

- A generator of programs whose types print when they are destroyed, with its own
  model of the exact sequence: moves, conditional moves, early `return`, `break`,
  overwrites, temporaries, closures. Three-way, as for `==` and `<`.
- Every generated program must end with zero live allocations in the interpreter.
- Native runs under AddressSanitizer in Linux CI.
- Planted mistakes (a drop missing, doubled, or in the wrong order) must be caught.
- `tests/sema/reject` cases for E1 and each restriction of section 3.

## 9. Decisions

| # | Question | Proposal |
|---|---|---|
| D1 | Reject programs that break E1, including the few accepted today? | Yes: they are wrong already |
| D2 | Destruction order of fields | Own `drop`, then fields in declaration order |
| D3 | Do traps run destructors? | No: a trap ends the process |
| D4 | Out of memory | Trap; `Result` variants later |
| D5 | What is a view of a `String`? | Second-class `Text`; `str` stays constant text |
| D6 | Mutable element access | The trait `Index`, no grammar change |
| D7 | Shared ownership (reference counting) | Not now: it brings cycles and leaks, and deserves its own design |
| D8 | `region` allocation | After `Vec`; its syntax stays reserved |

## 10. Order of work

Each step is its own pull request, starting from a green `main`.

1. E1, the borrow rule of section 2. No heap needed.
2. `Drop`, without a heap: destructors that print are enough to test all of section 3.
3. Raw memory, PIRB 1.4, the checked heap, AddressSanitizer in CI.
4. `Box` and recursive types.
5. `Vec`, `Index`, `Span`.
6. `String`, `Text`, interpolation.
