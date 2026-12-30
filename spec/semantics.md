# Pegasus — Semantic Frontend Specification (sema v0.1)

Status: implemented by `compiler/sema` (Phase 3, checkpoint S0.2). This
document states what the semantic frontend does, normatively for this
implementation. It refines the Phase 0 specification (sections 5–7) and
the grammar (v0.1.2-draft); where it interprets an open point, the
interpretation is marked **[interp]** and listed in `DEFERRED.md`.

Every construct the grammar accepts falls into one of three groups:

- **checked**: resolved and type-checked as described here;
- **rejected as not implemented**: a `U` diagnostic, never silent acceptance;
- **out of scope for sema**: ownership and borrow rules (PURM), effects
  inference, contract proving — recorded in typed HIR for later phases.

## 1. Packages and modules

A package is a root file plus the files that its `mod name` items load.
Module `m` with directory `D` loads `mod x` from `D/x.peg` or
`D/x/mod.peg`; both existing is R014, neither is R013. The root file's
directory is the package root; `mod x { ... }` (inline) has directory `D/x`.
A file is loaded at most once.

Two packages are built in. `core` (file `<core>`, `compiler/sema/prelude/core.peg`)
defines `Option<T>` and `Result<T, E>` and re-exports their variants. Its
public names form the **prelude**. `std` (file `<std>`,
`compiler/sema/prelude/std.peg`) is the standard library (§8); its names are
reached by path or `use`. An item of the program named `core` or `std` takes
priority.

## 2. Names, scopes and visibility

Two namespaces: **types** (modules, structs, enums, traits, aliases,
primitive types) and **values** (functions, extern functions, constants,
imported variants). One module may not define a name twice in one namespace
(R001).

`use` paths are package-absolute (grammar §9, open questions): the first
segment names a top-level item of the current package, `self` (the current
module), `core` or `std`. Forms: `use a.b`, `use a.b as c`, `use a.{b, c}`,
`use a.*`; an enum may be the container (`use Shape.*`, `use Shape.Circle`).
Imports are resolved to a fixed point, so their order does not matter.

Unqualified lookup in a module: its own items and explicit imports, then
glob imports (several distinct definitions under one name: R005 when used),
then the prelude, then primitive type names. Inline modules do **not** see
their parent's names **[interp]**.

An item is visible outside its module only if `pub`; a private item is
visible in its module and that module's descendants. The same rule applies
to struct fields (R011). `pub use` re-exports. Enum variants are as visible
as their enum; trait members as their trait.

Dotted expressions (`a.b.c`) are resolved left to right: a local variable
starts a value; otherwise a value-namespace name starts a value, and a
type-namespace name starts a path (module → member, enum → variant,
type → associated function).

**Patterns [interp]:** an unqualified name in a pattern first resolves among
the variants of the expected (scrutinee) enum type, as in the Phase 0
example `match self { Circle(r) => ... }` and rule F. Expressions are not
contextual: write `Shape.Circle(1.0)` or `use Shape.*`.

## 3. Items

- **Generics:** type and const parameters; bounds inline and in `where`
  clauses on parameters (U005 otherwise); defaults for trailing type
  parameters. Const parameters are integers or `bool` (T040).
- **Functions:** parameter modes `in` (default, shared), `inout`
  (exclusive), `own` (moves in). Missing return type means `()`.
  `async`, `comptime` and `kernel` functions: U004. Effect names must be
  among `alloc io block panic unsafe nondet` (T016); effect inference and
  checking are deferred. `requires`/`ensures` are type-checked as `bool`
  (`ensures` sees `result`); proving and runtime checks are later phases.
- **Structs/enums:** fields and variants are lowered with their generics.
  A type containing itself by value is T020.
- **Aliases** expand transparently; a cycle is T013; refinement aliases
  (`where self < N`) are U006.
- **Traits:** methods (with optional default bodies), associated types,
  constants, supertraits. Inside a trait, `Self` is a parameter bounded by
  the trait. An impl of a trait needs an impl of each supertrait that applies
  wherever it does itself (T068).
- **Impls:** inherent impls only for structs and enums of the same package
  (T030); every impl parameter must appear in the self type or trait
  arguments (T032). A trait impl must provide every member without a
  default (T034), only trait members (T033), with signatures equal to the
  trait's after substitution (T035). Two impls of a trait whose types unify
  conflict (T031); duplicate inherent names conflict (R001).
  `Self.X` resolves to the impl's associated type; projections elsewhere are U003.

### 3.1 Constant evaluation

Constants (`const` items), array lengths and const generic arguments are
evaluated at compile time. Evaluation is **typed**: an unsuffixed literal
takes the expected type (the constant's declared type; `usize` for array
lengths; the parameter's declared type for const arguments), every
intermediate result must fit its type (the full range of every integer type,
`i128::MIN` to `u128::MAX`, is representable), and the Phase 0 integer rules
apply: overflow, division by zero, `MIN / -1`, and a shift by at least the
operand's bit width are errors (T017); `<<` discards shifted-out bits; `>>`
is arithmetic for signed and logical for unsigned types; `MIN % -1` is 0;
shift amounts and exponents are unsigned. Supported: integer and boolean
literals (including `-literal`), constants, const generic parameters, and
the unary and binary operators. Other initializers (calls, floats, strings,
aggregates) are type-checked but evaluated only by the comptime interpreter
(not implemented yet); where a value is needed now (array length, const
argument), they are U007.

### 3.1 Attributes

The grammar allows an attribute with any name before an item, field, variant,
trait or impl member, `let` and `var`. No attribute has an effect yet, and each
one is an error, because an attribute that is accepted and ignored would seem
to work: U016 for the names that Phase 0 describes, R015 for any other. In
particular there is no `@derive`: a type asks for a trait with an impl
(`impl Copy for Point {}`).

## 4. Types

Primitive: `bool char str i8..i128 isize u8..u128 usize f16 bf16 f32 f64`.
Compound: tuples (`()` is unit), arrays `[T; N]` (N a constant), structs,
enums, `fn(A) -> R`, raw pointers `*const T` / `*var T`, `T?` = `Option<T>`.
`dyn` (U001) and units of measure (U002) are not implemented.
`isize`/`usize` are 64-bit: every v1 target is 64-bit **[interp]**.

### 4.1 Inference

Local, unification-based, one table per body; signatures are always
explicit. An unsuffixed integer literal has some integer type (default
`i32`), a float literal some float type (default `f64`); a shift amount or
integer exponent literal defaults to `u32`. A value whose type cannot be
determined is T050. There are **no implicit conversions** (T001/T002);
`never` (`return`, `break`, `continue`, a diverging block) flows into any type.

### 4.2 Operators (primitives only; operator traits come with the stdlib)

| Operators | Operands | Result |
|---|---|---|
| `+ - * / %` | same integer or float type | that type |
| `+% -% *%` `+\| -\| *\|` | same integer type | that type |
| `& \| ^` | same integer type, or `bool` | that type |
| `<< >>` | integer, unsigned integer amount | left type |
| `**` | integer with unsigned exponent; float with integer or same float | base type |
| `== !=` | same type, which implements `Eq` (§4.9) | bool |
| `< > <= >=` | same type, which is a float or implements `Ord` (§4.10) | bool |
| `&& \|\| !` | bool (`!` on an integer: T092, "use `~`") | bool |
| unary `-` / `+` / `~` | signed int or float / number / integer | operand type |

`x ** n` with a float `x` and an integer `n` is repeated squaring in the type
of `x`: with `acc = 1` and `e = |n|`, while bits of `e` remain, multiply `acc`
by `x` if the lowest bit is set, shift `e` right, and square `x` if bits
remain; the result is `acc`, or `1 / acc` when `n < 0`. This fixes the
rounding on every platform. An exponent outside `i32` traps. With a float
exponent the result is the platform's `pow`.

Violations are T003. Integer literals out of range for their final type
are T091.

### 4.3 Places and mutability

`let` bindings are immutable, `var` bindings mutable; parameters are
immutable unless `inout` or declared `var`. Assignment (`=`, `op=`) needs a
mutable place: a mutable local, or a field/element of one (T060, T061).

### 4.4 Casts

`as` performs **lossless** conversions only (Phase 0 §5): integer widening
(same signedness, or unsigned to strictly wider signed); integer to float
when exact (≤ 8 value bits → f16/bf16, ≤ 24 → f32, ≤ 53 → f64); float
widening; `bool` to any integer; `char` to an integer with ≥ 21 value bits;
`u8` to `char`. Anything else is T090; for other conversions between numbers
see §4.8.

### 4.5 Calls

Arguments are positional, then named (`f(1, b: 2)`; T056–T058). An `inout`
parameter requires `&` on the argument, which must be a mutable place
(T062, T060); `&` or `take` elsewhere is T063. A method's `inout self`
receiver must be a mutable place. Calling an `extern` function requires
`unsafe(cap: FFI)` (T100); capability names are fixed (T101).

Method lookup: inherent impls of the receiver's type, then trait impls
(including trait default methods); on a generic parameter, the traits of
its bounds and their supertraits. Ambiguity is T052. Generic calls record
their bounds as obligations, checked after inference (T064).

### 4.6 Control flow

`if` without `else` and loop bodies have type `()`; a block whose value is
not wanted evaluates its last expression for effect **[interp]**. `loop`
has the type of its `break` values (or `never`); `break` with a value
outside `loop` is T070. `for` iterates over integer ranges `a..b`, `a..=b`
and over arrays; other iterables need the stdlib Iterator (U015). `e?` on
`Option` needs an `Option` return type; on `Result<T, E>`, a
`Result<_, E>` return type (T080; no error conversion).

### 4.7 Lengths

`x.len` is a `usize`: the number of elements of an array, or the number of
**bytes** of a `str` in UTF-8 (`"é".len` is 2). It is a read-only property, as
in the Phase 0 examples (`a.len >= b.len`), not a method and not a place:
`x.len()` is T051 (with a hint) and assigning to it is T061. Reading it moves
nothing, so it is allowed on an array that is not Copy, but not on a value that
was moved away (O001). `x` is evaluated as usual: `grid[i].len` checks `i`.

A struct field named `len` and a trait method `len()` are unrelated and keep
their meaning, also when the trait is implemented for `str` or an array.

### 4.8 Checked conversions

On a value `x` of an integer type, `f32` or `f64`, `x.to_T()` converts to any
of these types `T` and gives an `Option<T>`: `Some` of the converted value, or
`None` if it does not fit. The names are `to_i8` … `to_i128`, `to_isize`,
`to_u8` … `to_u128`, `to_usize`, `to_f32` and `to_f64`.

| From | To | `Some` | `None` |
|---|---|---|---|
| integer | integer | the same number | outside the range of `T` |
| float | integer | the number without its fraction (toward zero): `(-0.9).to_u8()` is `Some(0)` | that integer is outside the range of `T`; NaN; infinities |
| integer | float | the nearest value of `T`, ties to even | rounding would give infinity (only `u128` to `f32`) |
| float | float | the nearest value of `T`, ties to even; NaN and infinities stay | a finite number that rounds to infinity |

So a conversion to a float can round: `9007199254740993u64.to_f64()` is
`Some(9007199254740992.0)`. A conversion that must be exact is written `as`,
which the compiler accepts only if it always is (§4.4).

The conversions are found before trait methods, like inherent methods (§4.5).
The type of `x` must be known (T050): `let x = 5` followed by `x.to_u8()` needs
`5i32` or an annotation.

### 4.9 Equality

`a == b` needs both operands to have one type that implements the core trait

```
pub trait Eq {
    fn eq(self, other: Self) -> bool = self == other
}
```

- **Built in** for integers, `f32`, `f64`, `f16`, `bf16`, `bool`, `char` and `str`,
  and for tuples and arrays whose elements implement it. `core` implements it for
  `Option<T>` and `Result<T, E>` if their arguments do.
- **An empty impl requests structural equality.** `impl Eq for Point {}` compares
  every field in declaration order; enums compare the variant first, then the fields of the
  variant both have. Every part must implement `Eq` (T066 names the one that
  does not). A generic type states the condition: `impl<T: Eq> Eq for Pair<T> {}`.
- **An impl that supplies `eq` defines custom equality.** The compiler uses that
  method wherever two values of the type are compared, also as parts of another
  type.
- **What `==` expands to** follows from this, and settles that the default body
  `self == other` does not call itself. For two operands of type `T`:
  1. if the impl of `T` supplies `eq`, `==` calls it;
  2. otherwise, if `T` is a struct, enum, tuple or array, `==` compares the
     parts, each by these rules. It does not call `T`'s `eq`, supplied or default;
  3. otherwise `T` is a basic type, and `==` is its built-in comparison.

  The default body is used only where a type with an empty impl is compared
  through the method (`a.eq(b)`), and is then rule 2. A type contains only
  smaller types, so the expansion ends.
- An `eq` that compares its own operands with `==` (`fn eq(self, other: Self) ->
  bool = self == other` written in an impl) calls itself by rule 1, without end:
  the program traps with a stack overflow. To compare every field, leave the
  impl empty.
- `a != b` is always `!(a == b)`; there is no method for it. Comparing stops at
  the first difference, reads its operands and moves nothing.
- Raw pointers, function values and regions have no equality.
- In generic code `==` on `T` needs the bound `T: Eq`.
- A constant in a pattern compares with `==`, so its type must implement `Eq`.

On floats `Eq` is the IEEE comparison: NaN differs from every value, itself
included, and `0.0 == -0.0`. So `Eq` means "what `==` says" and does not promise
that a value equals itself; a struct with a float field inherits this.

### 4.10 Ordering

`<`, `>`, `<=` and `>=` need both operands to have one type that is a float or
implements the core trait `Ord`

```
pub enum Ordering { Less, Equal, Greater }
pub trait Ord: Eq {
    fn cmp(self, other: Self) -> Ordering
}
```

- **All four operators follow `cmp`.** `a < b` is "`a.cmp(b)` is `Less`", `a > b`
  "is `Greater`", `a <= b` "is not `Greater`", `a >= b` "is not `Less`". One
  operator makes one comparison, and the four cannot contradict each other.
- **Built in** for integers, `char` and `str` (by code point), and for tuples and
  arrays whose elements implement it. `core` implements it for `Option<T>` and
  `Result<T, E>` if their arguments do.
- **An empty impl requests structural ordering.** `impl Ord for Version {}`
  compares the fields in declaration order and the first that differs decides;
  what follows it is not compared. Enums compare the position of the variant in
  the declaration first, then the fields of the variant both have. Tuples and
  arrays compare their elements in the same way. Every part must implement
  `Ord` (T066). By the same rule `Some(x) < None` and `Ok(x) < Err(e)`: that is
  the order in which `core` declares them.
- **An impl that supplies `cmp` defines a custom order.** The compiler uses that
  method wherever two values of the type are ordered, also as parts of another
  type. As with `eq`, a `cmp` that uses `<` on its own operands calls itself.
- `Ord` requires `Eq`, and `cmp` must agree with `==`: `Equal` exactly for equal
  values. A type with an `eq` of its own therefore cannot have an empty
  `impl Ord` (T067). That a supplied `cmp` agrees is the author's promise; the
  compiler does not check it.
- **Floats** have `<`, `>`, `<=` and `>=` themselves, by IEEE: every comparison
  with NaN is false. That is not a total order, so floats do not implement
  `Ord`; a type that contains one has no empty `impl Ord`, and must supply `cmp`.
- `bool` has no order.
- `x.cmp(y)` works on every type that implements `Ord`, the built-in ones
  included, unless a trait of the program gives the type a `cmp`.

## 5. Patterns

Wildcard, bindings (`var x` mutable), literals, ranges (integers and
chars; empty ranges T075), tuples, arrays with one `..`, variants, structs
(missing fields need `..`, T048), or-patterns (each alternative binds the
same names with the same types, T072). `match` must be exhaustive (T082);
`let`, `for` and closure parameters must be irrefutable (T081). Integers,
chars, strings and floats have no finite constructor set: matching them
needs a catch-all arm **[interp]**. Arms with guards do not count toward
exhaustiveness. Fixed-size arrays are analysed by the positions their
patterns constrain (longest prefix plus longest suffix), never element by
element. The analysis runs within fixed limits (depth 1024, one million
steps); if it cannot finish it reports T083 and asks for a catch-all arm —
an undecided match is never accepted.

## 6. Typed HIR

The output (`compiler/sema/src/hir.rs`): every name resolved, every
expression typed, methods as calls with the receiver first, arguments in
parameter order, struct fields in declaration order. It is the input to
PIR lowering.

## 7. Diagnostic catalogue

R — resolution

| Code | Meaning |
|---|---|
| R001 | name, field, variant or parameter defined twice |
| R002 | unresolved import |
| R003 | path segment is not a module |
| R004 | private item |
| R005 | ambiguous glob-imported name |
| R006 | cannot find type |
| R007 | `Self` outside impl/trait/struct/enum |
| R008 | `self` outside a method / not first |
| R009 | cannot find value |
| R010 | no such item in module |
| R011 | private field |
| R013 | module file or root file not found |
| R014 | module file ambiguous or loaded twice |
| R015 | unknown attribute |

T — types

| Code | Meaning |
|---|---|
| T001 | mismatched types |
| T002 | operands of different types |
| T003 | operator not applicable to type |
| T010 | not a type / not a trait |
| T011 | wrong number of generic arguments |
| T012 | generic argument of the wrong kind |
| T013 | recursive type alias |
| T014 | invalid array length |
| T015 | recursive constant |
| T016 | unknown effect |
| T017 | constant evaluation error (overflow, division by zero, shift ≥ width, type mismatch) |
| T020 | type contains itself by value |
| T030 | inherent impl not allowed here |
| T031 | conflicting trait impls |
| T032 | impl parameter unused by its type |
| T033 | impl member not in trait |
| T034 | missing trait member |
| T035 | method signature differs from trait (types, modes, `in` return, or stricter generic bounds) |
| T036 | associated constant type differs from trait |
| T037 | associated type does not satisfy the trait's bounds |
| T040 | invalid const parameter type |
| T041 | no such field |
| T042 | type cannot be indexed |
| T043 | invalid struct literal / variant construction form |
| T044 | field given twice |
| T045 | `..base` in a variant literal |
| T046 | missing fields in struct literal |
| T047 | unit or struct variant called with arguments |
| T048 | struct pattern omits fields without `..` |
| T050 | type annotations needed |
| T051 | no such method |
| T052 | ambiguous method |
| T053 | no such associated item |
| T054 | expected a value |
| T055 | associated function called as a method |
| T056 | argument order or form |
| T057 | unknown or repeated named argument |
| T058 | wrong number of arguments |
| T059 | value is not callable |
| T060 | not mutable |
| T061 | not a place |
| T062 | `inout` argument without `&` |
| T063 | misplaced `&` / `take` marker |
| T064 | trait bound not satisfied |
| T066 | `impl Eq` (`Ord`) for a type that is not a struct or enum, or without an `eq` (`cmp`) while a part does not implement `Eq` (`Ord`) |
| T067 | `impl Ord` without a `cmp` for a type with an `eq` of its own |
| T068 | impl of a trait for a type that does not implement one of its supertraits |
| T065 | function used as a value has `inout`/`own` parameters or a borrowed return (function types carry no modes) |
| T070 | `break`/`continue` misuse |
| T071 | invalid `for` range |
| T072 | or-pattern binding mismatch |
| T073 | misplaced `..` in pattern |
| T074 | range pattern on a non-integer, non-char type |
| T075 | empty range pattern |
| T076 | tuple/array pattern on a wrong type |
| T077 | pattern arity mismatch |
| T078 | variant/struct pattern form error |
| T079 | float literal in pattern |
| T080 | invalid `?` |
| T081 | refutable pattern where irrefutable required |
| T082 | non-exhaustive match |
| T083 | exhaustiveness could not be decided within limits; add a catch-all arm |
| T090 | `as` is not lossless |
| T091 | integer literal out of range |
| T092 | `!` on an integer |
| T100 | extern call outside `unsafe(cap: FFI)` |
| T101 | unknown capability |

U — valid syntax, not implemented yet

| Code | Construct | Needs |
|---|---|---|
| U001 | `dyn Trait` | vtables |
| U002 | units of measure | dimension checker |
| U003 | associated type projections | projection normalization |
| U004 | `async` / `comptime` / `kernel` fn | runtime / interpreter / GPU backend |
| U005 | `where` on non-parameter types | general predicate solving |
| U006 | refinement aliases | contract prover |
| U007 | non-trivial constant expressions in types | comptime interpreter |
| U008 | variant constructors as values | closure synthesis |
| U009 | slicing | stdlib `Span<T>` |
| U010 | string interpolation | stdlib `String` |
| U011 | `await`, async closures | runtime |
| U012 | `comptime` blocks | interpreter |
| U013 | range values outside `for` | stdlib `Range` |
| U014 | `for ... with` | parallel runtime |
| U015 | iteration beyond ranges and arrays | stdlib `Iterator` |
| U016 | `@budget`, `@inline`, `@layout`, `@parallel`, `@precision`, `@prefer`, `@simd`, `@target` | the feature each one controls |

## 8. The standard library

The package `std` holds one function so far.

### 8.1 `std.io.print`

`io.print(x)` writes `x` and a line break (one `\n` byte on every platform) to
standard output. `x` is a `str`, an integer, an `f32` or `f64`, a `bool` or a
`char`; anything else is T064. A `str` and a `char` are written as they are, in
UTF-8, without quotes or escapes; numbers and `bool` as in a program's result
(`1.0`, `1e300`, `NaN`, `true`).

- Printing happens in evaluation order: arguments and operands from left to
  right, and only on the path that is taken.
- What was printed before a trap is written before the trap's message.
- If standard output cannot be written to (a full device, a closed pipe), the
  program traps with `cannot write to standard output`. The output may be
  buffered, so this can happen at a later `print` or at the end.
- The initializer of a constant must not print, directly or through a call
  (L004, spec/pir.md): a constant is evaluated at every use.
- `io.print` can be used as a function value: `let f: fn(i32) -> () = io.print`.
