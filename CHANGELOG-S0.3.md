# S0.3 — attributes are no longer ignored

## Fixed

- An attribute with any name was accepted and had no effect, so `@derive(Eq)` or
  `@parallel(deterministic)` seemed to work. Now each one is an error
  (spec/semantics.md §3.1): U016 for the eight names that Phase 0 describes, R015
  for any other. The message for `@derive` shows what to write instead.

The grammar is unchanged: attributes still parse, and the grammar corpus is the
same. A program that used an attribute no longer compiles; its meaning without
the attribute is what it was with it.

## Tests

- `tests/sema/reject/attributes.peg`: an attribute in every place the grammar
  allows one.
- Parser test: every attribute is recorded once, in function bodies and
  interpolated expressions too.
