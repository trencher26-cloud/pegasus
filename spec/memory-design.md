# Memory design

Status: **direction accepted, details under review, nothing implemented.** It covers
destructors, allocation, `Box`, `Vec` and `String`. Each step of section 10 moves its
rules into purm.md, pir.md, native.md and semantics.md; then this file goes.

## 1. Goals

1. Safe code cannot use freed memory, free twice, or read uninitialized memory.
2. Destruction happens at a point that can be read off the source. There is no
   garbage collector.
3. No cost where nothing is owned: a type without a destructor compiles as today.
4. No lifetime names in source (Phase 0 §6). Borrows stay second-class.
5. The interpreter detects every violation, so the three-way tests can prove that
   the checker and the backends are right.

## 2. Rule E1: a borrow is protected until its call returns

### 2.1 What is wrong today

Measured on `main` (`39ca46d`), interpreter against native:

| Program | Checker | Interpreter | Native |
|---|---|---|---|
| `two(at(v, 0), eat(v))`: `v` moved while its element is borrowed | accepted | trap | 103 |
| `two(v.b, eatr(v.b))`: the same field, borrowed then moved | accepted | trap | 304 |
| `two(v.a[0], { v = mk(5); 2 })`: assigned while borrowed | accepted | sees the new value | the same |
| `v.b.plus(set(&v))`: a receiver changed by an argument | accepted | sees the new value | the same |
| `v.b == { v.b = …; … }`, `v.a[{ v = …; 1 }]` | accepted | bitwise copy of a non-Copy value | the same |
| `two(if c { v.b } else { v.a }, 1)`, `v` used afterwards | accepted | bitwise copy of a non-Copy value | the same |

The first two are wrong now. The others are harmless only while no type owns
memory: a "new value" is a dangling pointer once the old one is freed, and a
bitwise copy of an owner is a double free.

### 2.2 Places and overlap

A **place** is a local variable followed by steps: a field, a tuple position, or an
index. Two places **overlap** if they start at the same local and one path is a
prefix of the other, where any two index steps count as equal. So `v` overlaps
`v.a`, and `v.a[i]` overlaps `v.a[j]`, but `v.a` and `v.b` do not overlap. Equal
index steps are a deliberate first version: `v[0]` and `v[1]` can be told apart
later without breaking a program.

### 2.3 Loans

Evaluating an operand can create a **loan**: a place, and whether it is shared or
exclusive.

| Operand | Loan |
|---|---|
| a place passed to `in`, or a receiver taken by `self` | shared, on that place |
| a place passed to `inout` (`&p`), or a receiver taken by `inout self` | exclusive, on that place |
| passed to `own` | none: the value is moved or copied |
| a call that returns `-> in T` | the loans of all its borrowed arguments |
| a block, `if` or `match` whose result is a place or a borrowed result | the union of the loans of its possible results; nothing is copied or moved |
| any other expression (a temporary) | none: the temporary belongs to the call |
| the called closure in `f(x)` | shared, on `f` |
| an operand of an operator on a basic type (`x + y`), or on a Copy type | none: the value is read |
| an operand of `==`, `<` and so on, on a non-Copy type | shared, as for the `eq` or `cmp` it stands for |
| the base of an index with a non-Copy type, while the index is evaluated | shared, on the base |

### 2.4 The rule

Operands are evaluated left to right: the callee, the receiver, then the
arguments in parameter order. The loans of an operand are active from then until
the call returns, and so during every later operand, whatever it contains: blocks,
nested calls, loops, `defer`s that run in it.

While a loan is active, an overlapping place may not be

- moved, assigned, dropped or borrowed exclusively, if the loan is **shared**;
- used in any way, if the loan is **exclusive**.

O014 names the place, and points at both the borrow and the later use. O003 stays
for two uses that are both arguments of one call, and keeps its present, stricter
form (the whole variable, not the path).

- **Nested calls** add up: in `f(v.b, g(v.a, e))`, `e` is checked against both.
  The loans of `g` end when `g` returns, unless its result is `-> in`.
- **Leaving early** (`return`, `break`, `?` inside an operand) ends the loans of the
  calls that are abandoned.
- **`match` and `if let`** hold a shared loan on a non-Copy subject while patterns
  and guards are tried. It ends when an arm is chosen, since bindings copy or move.
- **`for x in a`** reads a Copy array once, before the loop. Over a `Span` or `Vec`
  it holds a shared loan for the whole loop.
- **Closures** capture by value, so they hold no loans.

### 2.5 Copy arguments

E1 applies to every `in` argument, whatever its type (D9). An argument that reads a
place reserves it until the call returns: `f(x, { x = 5; 1 })` is O014 for an `i32`
as for a large struct. It does not matter whether the type is Copy, how large it
is, or how the ABI passes it. To pass the old value, write `let old = x` first.

This is a deliberate restriction of the language, not a claim that a Copy value
needs borrowing. Before it, such a call passed the *new* value, because an `in`
argument is a reference that is read when the call starts (pir.md §2.1).

Operators are not calls for this purpose: `x + { x = 5; 1 }` on numbers, and
`==` or `<` on Copy types, read each operand's value in its turn.

### 2.6 Consequences for existing tests

Some test programs rely on what E1 forbids. Known so far: operand cases in
`tests/native/equality.peg`, `ordering.peg` (with `Ord`) and `args.peg`, and the
`--calls` generator. The forbidden cases move to `tests/sema/reject`, and the
generator checks that the compiler rejects exactly these. The pull request will
list every changed expectation.

### 2.7 Regression programs

Each line is one test, with the types of 2.1; `R` is not Copy.

| Accepted | Rejected (O014 unless noted) |
|---|---|
| `two(v.a[0], eatr(v.b))` | `two(at(v, 0), eat(v))` |
| `two(v.a[0], { v.b = r; 2 })` | `two(v.b, eatr(v.b))` |
| `f(v.b, v.b)`, `f(v.a[0], v.a[1])` | `two(v.a[0], { v = w; 2 })` |
| `two(pick(p, q), set(&s))` | `two(v.a[0], { v.a[1] = r; 2 })` |
| `two(v.b, two(v.b, 1))` | `two(pick(p, q), set(&q))`, also with `&p` |
| `x + { x = 5; 1 }` on numbers | `two(v.b, two(v.a[0], set(&v)))` |
| `set(&v)` after the call that borrowed `v` | `v.b.plus(set(&v))` |
| `two(v.b, { if c { return 7 }; 1 })` | `v.b.bump(v.b.n)`, `wr(&v.a[0], &v.a[1])` (O003) |
| `match v.b { R { n } => { v = w; n } }` | `match v.b { R { n } if { v = w; true } => n, … }` |
| `two(if c { v.b } else { v.a[0] }, 1)`, then `v` | `two(if c { v.b } else { v.a[0] }, set(&v))` |
| `r == mk(r.n)` | `v.b == { v.b = r; s }`, `v.a[{ v = w; 1 }].n` |
| `f(1)` on a closure | `f({ f = g; 1 })` |
| `let old = x`, then `f(old, { x = 5; 1 })` | `f(x, { x = 5; 1 })` for `i32`, a tuple, and Copy structs of 1, 2, 3 and 20 fields |
| `f(x, x)`, `own_i32(x, { x = 5; 1 })` | the same in generic code, with `T: Copy` |
| | `two(v.b, { defer { v = w }; 1 })` |

A generator adds random operand trees with its own model of 2.2 to 2.4: it
predicts whether each program is accepted, and its result if so.

## 3. Destructors

```
pub trait Drop {
    fn drop(inout self)
}
```

**The invariant.** Every value that is initialized is destroyed exactly once: by
its owner at the end of the owner's life, or by whoever it was moved to. Nothing
that is uninitialized or moved out is ever destroyed.

### 3.1 Order

- **Inside one value**, for every kind of type: first its own `drop`, if it has
  one; then its parts, in declaration order.

  | Type | Parts |
  |---|---|
  | struct | fields as declared, not as written in the literal |
  | enum | fields of the active variant, as declared |
  | tuple, array | from the first to the last |
  | closure | captures, in the order the body first uses them |

- **In one scope**: the `defer`s, last first; then the locals, last declared first.
  `own` parameters follow the body's locals, last first.
- **Temporaries**: at the end of the statement that creates them, last created
  first. In a condition, at the end of the condition. For the subject of a `match`,
  `if let` or `for`, at the end of the whole expression. For the result expression
  of a block, before the block's locals.

### 3.2 Partial moves

Ownership is tracked for each field path (purm.md §2). At the end of the owner's
scope the parts that are still initialized are destroyed in the order of 3.1,
skipping what was moved out, at any depth:

```
let s = S { a: r1, b: P { x: r2, y: r3 }, c: r4 }
eat(s.b.x)
// end of scope: s.a, s.b.y, s.c
```

- If a part is moved on only some paths, it gets a drop flag of its own.
- Assigning a moved part makes it initialized again.
- **A type with its own `drop` cannot be taken apart** (O015): not by a field move,
  a pattern that binds a non-Copy part, or `..base`. Its `drop` would see a hole.
- **Patterns**: a `match`, `if let` or `let` that moves parts out takes the whole
  subject, as today (PURM-8). What the pattern does not bind is destroyed at the
  end of the arm, after the bindings; for a `let`, at the end of the statement.
- **`S { a: e, ..base }`** moves the fields it needs; the rest of `base` stays with
  its owner.
- Array elements cannot be moved out (O004), so an array is whole or gone.

### 3.3 Leaving a scope early

| Exit | Destroyed, innermost scope first |
|---|---|
| `return v`, `e?` | `v` is evaluated first; then every scope up to the function, then the `own` parameters |
| `break v` | `v` is evaluated first; then every scope inside the loop |
| `continue`, end of an iteration | the scopes of this iteration |
| falling out of `while` or `for` | nothing more; a `for` subject after the loop |

Each scope runs its `defer`s, then destroys its locals. Only what is initialized
at that exit is destroyed.

**Unfinished expressions.** In `f(a(), b(), { return 1 })` or
`S { x: a(), y: { return 1 } }`, the values already made for the abandoned call or
aggregate are temporaries: they are destroyed, last created first, before the
locals of the enclosing scope.

### 3.4 Overwriting

`p = e` evaluates in this order, which is today's order with the destruction added:

1. the indexes in `p`, left to right, but not yet their bounds;
2. `e`;
3. the bounds of `p`, and traps;
4. if the old value of `p` is initialized, it is destroyed in place;
5. the new value is stored.

This holds for locals, fields, elements and `inout` parameters (PURM-3). By E1,
nothing else can see `p` between steps 4 and 5.

### 3.5 Restrictions

- `impl Drop` and `impl Copy` exclude each other (O010).
- `impl<T> Drop for W<T>` must cover every `W<T>`, with no bound that `W` does not
  have itself. Whether a value has a destructor never depends on its arguments.
- `x.drop()` is an error (O015). `core.mem.drop(x)` takes `x` and ends it.
- Inside `drop`, `self` is an `inout` borrow, so its fields cannot be moved out
  (O002). They are destroyed after `drop` returns.
- A constant is evaluated anew at each use, so each use of one is a temporary. A
  constant whose type has a destructor is refused at first.

### 3.6 Traps

A trap ends the process. No destructor and no `defer` runs, also for a trap inside
a `drop`. There is no unwinding. This is today's behaviour.

**Known limit.** Destroying a chain of a million boxes recurses a million times and
would hit the depth limit. Step 4 must solve this for recursive types before `Box`
is merged; it is an open question of that step, not a documented defect.

## 4. Raw memory

### 4.1 The operations

In `core.mem`, all under `unsafe(cap: RawMemory)`:

```
fn alloc<T>(n: usize) -> *var T
fn free<T>(p: *var T, n: usize)
fn offset<T>(p: *var T, i: usize) -> *var T
fn read<T>(p: *var T) -> T              // moves the value out
fn write<T>(p: *var T, v: own T)        // does not destroy what was there
fn copy<T>(to: *var T, from: *var T, n: usize)   // may overlap; moves n values
```

### 4.2 The contract

Safe code cannot break it. Code under `unsafe` must keep it. Where the last
column says "checked", breaking it traps on every path; elsewhere the interpreter
traps with a message of its own, and native behaviour is undefined.

| Topic | Rule | Native |
|---|---|---|
| Provenance | A pointer is an allocation and an element position in it. It comes only from `alloc`, `offset` or a copy of a pointer. No integer becomes a pointer, and no local or field has an address one can take. | |
| Element type | An allocation holds elements of the one type it was made for. No access at another type. | |
| Size | `n * size_of<T>` must not exceed 2^63 - 1. | checked: "allocation too large" |
| Failure | No memory: "out of memory". | checked |
| Alignment | `alloc` returns a pointer aligned for `T` (at most 16 in this version), and `offset` keeps it. | |
| Bounds | `offset(p, i)` must stay within 0 to `n`. Position `n` may be formed, but not read, written or freed. | |
| Overflow | Follows from size and bounds: a valid `offset` cannot overflow. | |
| Initialization | Per element. `alloc` gives uninitialized elements; `write` and `copy` initialize; `read` and `copy` leave a non-Copy source uninitialized. Reading an uninitialized element is an error. | |
| `free` | Only the pointer that `alloc` returned, position 0, with the same `T` and `n`, once. | |
| Contents | `free` destroys no elements. An allocation freed while a non-Copy element is still initialized is a leak: reported by the interpreter, not a trap. | |
| Zero size | For `n = 0` or a `T` of size 0, `alloc` returns an aligned non-null pointer without allocating, and `free` does nothing. The other rules hold unchanged, positions included. | |
| Null | A `*var T` from `alloc` is never null. | |
| Aliasing | A pointer may only be used while the borrow that led to it allows: read under a shared borrow of its owner, written under an exclusive one or by the owner. | |
| Threads | Not covered; part of the concurrency milestone. | |

Pointers from C (`extern`) are outside this model and get their rules with the C
interface.

### 4.3 The interpreter's heap

An allocation has an identity, an element type, a length, one state per element
(uninitialized or a value) and whether it is freed. Freed identities are never
reused, so a stale pointer is always recognized. A process that ends normally with
live allocations reports them, and the tests treat that as a failure.

### 4.4 PIR and runtime

PIR gains `alloc`, `free`, `ptr.offset`, `ptr.read`, `ptr.write` and `ptr.copy`
(PIRB 1.4) and a `drop` that runs destructors. The verifier checks their types.
Readers of older versions refuse the new tags, with the usual permanent tests. The
runtime has two functions, allocate (size, alignment) and free (pointer, size,
alignment), over `malloc`, replaceable without a change to the language.

**Injected failure.** The runtime and the interpreter can be told to fail the n-th
allocation. Tests run a program once for each n and expect the same output, the
same trap and the same exit status on every path.

## 5. Box, Vec, String and `Index`

- **`Box<T>`**: one owned heap value. It allows recursive types (T020 today), and
  later the closures of NATIVE-9.
- **`Vec<T>`**: pointer, length, capacity; growth doubles, with checked arithmetic.
  `v.len` is a property. An empty `Vec` allocates nothing. Its `drop` destroys the
  elements from first to last, then frees.
- **`String`**: a `Vec<u8>` that is always valid UTF-8. Interpolation builds one.

They are written in Pegasus on `core.mem`, so the compiler knows nothing about
`Vec` in particular.

### 5.1 The `Index` trait

`-> inout T` is not in the grammar, and this design does not need it:

```
pub trait Index<T> {
    fn place(self, i: usize) -> *var T
}
```

`v[i]` means "the element at `v.place(i)`", as a place `v` + index step.

| Use | Borrow of `v` |
|---|---|
| `v[i]` read, passed to `in`, receiver of `self` | shared |
| `v[i] = e`, `v[i] op= e`, `&v[i]`, receiver of `inout self` | exclusive; `v` must be a `var` or `inout` |
| `take` of `v[i]` | O004, as for arrays |

- **Order**: the base, then the index, then `place` is called, last of all: for an
  assignment at step 3 of 3.4. The pointer is used at once, or for the call it is
  borrowed for, and never kept.
- **Two elements of one vector** always overlap (2.2). `f(v[i], v[j])` is fine.
  `f(&v[i], &v[j])` and `f(&v[i], v[j])` are O003, even if `i != j`, so two
  conflicting mutable references cannot exist. `v.swap(i, j)` covers the common
  case. `v[i] = v[j]` is fine for a Copy element.
- **What an implementation promises** (it needs `unsafe(cap: RawMemory)`): `place`
  changes nothing; it traps if `i` is out of bounds; the pointer goes to memory
  that `self` owns through `alloc`, not into `self`; the same `i` gives the same
  element and different `i` different ones, until `self` is next changed.
- **Loans of `v[i]` are loans of `v`**, so nothing can push to, move or drop `v`
  while an element is borrowed.

## 6. Views: `str`, `Span`, `Text`

`str` keeps meaning text that lives forever: it is Copy and can be stored. Views of
owned data are the **view types** `Span<T>` (elements, read only) and `Text`
(UTF-8, read only).

### 6.1 Where a view comes from

In argument position `[T; N]` and `Vec<T>` convert to `Span<T>`, and `str` and
`String` to `Text`. The conversion is a shared loan on the argument, as for `in`. A
`str` is constant, so it lends nothing.

A function returns a view only as `-> in Span<T>` or `-> in Text`. As for every
borrowed result (purm.md §3):

- **In the function**, each returned view must derive from borrowed parameters, or
  from a `str` (O005). A view of a local or an `own` parameter does not.
- **For the caller**, the result lends from **every** borrowed argument, whichever
  one it really came from: `longest(a, b)` keeps both `a` and `b` protected. The
  signature alone decides, never the body. Naming the source more precisely can be
  added later (PURM-9), and will only accept more programs.

### 6.2 Where a view cannot go

A view type may be the type of an `in` parameter, of a borrowed result, and of a
temporary. Everything else is an error (O016) at the declaration or the use:

| Escape | Example |
|---|---|
| field, enum payload | `struct P { t: Text }` |
| tuple or array element | `(t, 1)`, `[t]` |
| generic argument, so any container | `Vec<Text>`, `Option<Text>`, `id<Text>(t)` |
| variable, assignment | `let t = s.trim()` |
| owned return, `own` or `inout` parameter | `-> Text`, `x: own Text` |
| closure capture or closure result | `\|\| t.len` |
| constant, associated type | `const T: Text = …` |

`let t = s.trim()` is the one that will be missed. Allowing it needs a loan that
lasts for a variable's life (PURM-10), and is better added once E1 has proven
itself. Until then, pass the view to a function, or make a `String`.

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

- **Destruction order**: a generator of programs whose types print when they are
  destroyed, with its own model of the exact sequence. It covers partial moves at
  any depth, conditional moves, nested structs, enums, tuples and arrays, empty
  arrays, early `return`, `break`, `continue` and `?`, abandoned calls and
  aggregates, overwrites, temporaries and closures. Three-way.
- **Borrows**: the table in 2.7, and a generator that predicts acceptance.
- **Heap**: every generated program must end with no live allocation. Collections
  include length zero, elements of size zero, and elements with destructors.
- **Allocation failure**: every allocation of a program is made to fail in turn.
- **Raw memory**: one interpreter test for each row of 4.2, with its message.
- **AddressSanitizer** on the native programs in Linux CI.
- **Planted mistakes** in each step must be caught: a drop missing, doubled, in the
  wrong order or of a moved part; a loan ended early or on the wrong path; a growth
  that forgets an element.
- `tests/sema/reject` cases for every restriction and every row of 6.2.

## 9. Decisions

D1 to D8 were accepted by the owner on 2026-12-30, on the condition that the
details above are settled before the step that needs them.

| # | Question | Decision |
|---|---|---|
| D1 | Reject programs that break E1, including the few accepted today? | Yes |
| D2 | Destruction order | Own `drop`, then parts in declaration order, the same for every kind of type (3.1) |
| D3 | Do traps run destructors? | No |
| D4 | Out of memory | Trap; `Result` variants later |
| D5 | What is a view of a `String`? | Second-class `Text`; `str` stays constant text |
| D6 | Mutable element access | The trait `Index`, under the rules of 5.1 |
| D7 | Shared ownership (reference counting) | Not in this milestone |
| D8 | `region` allocation | After `Vec`; its syntax stays reserved |
| D9 | Does E1 also cover Copy arguments, `f(x, { x = 5; 1 })`? | Yes, for every `in` argument, whatever its type, size or ABI (2.5). Accepted 2026-12-30 |

## 10. Order of work

Each step is its own pull request from a green `main`, reviewed and approved at its
exact commit. A step may refine its section here, in the same pull request.

1. E1 (section 2). No heap needed.
2. `Drop`, without a heap: destructors that print are enough to test section 3.
3. Raw memory, PIRB 1.4, the checked heap, AddressSanitizer in CI (section 4).
4. `Box` and recursive types.
5. `Vec`, `Index`, `Span` (sections 5 and 6).
6. `String`, `Text`, interpolation.
