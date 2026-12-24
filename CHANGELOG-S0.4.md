# S0.4 — what an empty `impl Eq` means

A clarification from the review of PIR0.7d. No behaviour changes.

- spec/semantics.md §4.9 and the documentation of `Eq` in `core` say it
  explicitly: an empty impl requests structural equality; an impl that supplies
  `eq` defines custom equality.
- The spec lists what `==` expands to. The default body `self == other` does not
  call itself, because for a type with an empty impl `==` compares the parts and
  never calls `eq`.
- It also says what does recurse: writing `self == other` in an impl's own `eq`.

## Tests

- `tests/native/eq_default.peg`: the default through the operator, the method,
  generic code and nested types, with a custom `eq` inside.
- `tests/native/trap_eq_recursion.peg`: the supplied `eq` that calls itself traps
  with a stack overflow in the interpreter and both backends.
