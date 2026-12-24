# P1.5 — long blocks after a comparison

A change of the grammar specification (v0.1.2, item 35) and the parser. Closes
DEFERRED S4.

## The problem

`while n < 6 { … }` was a syntax error (P009) when the loop body had more than
about 256 tokens. After `<`, rule B looks ahead for a generic argument list. It
took `6 { … }` for a possible argument and counted the whole body against its
limit. The same happened after `if` and `match`, and with a long call,
parenthesis or index after `<`, in any expression.

## The rule (spec/grammar.md §7)

- In a generic argument list a `{` only occurs as the first token of a constant
  argument, which ends at its `}`. A `{` anywhere else, or a `{ … }` not followed
  by `,` or `>`, means that `<` is a comparison.
- A bracketed group counts as one token of the 256, however long it is. The
  parser steps over it with one lookup, so the scan stays bounded.

The productions are unchanged; `spec/pegasus.ebnf` is still in sync.

## Tests

- Corpus cases S-018 to S-025 (v0.1.7, 188 cases): long and short bodies with
  `n < 6` and `n < m`, `if`/`else`, `match`, generic calls inside conditions, the
  parenthesized workaround, a long group. Their token snapshots are new and
  unreviewed; no existing snapshot changed, and nothing was frozen.
- Parser test: ten conditions, each before blocks of 0 to 5000 statements, and
  the limit itself (P009 for 200 names outside a group; R-006 is unchanged).
- `native_diff.py --branches` no longer parenthesizes its loop condition.
