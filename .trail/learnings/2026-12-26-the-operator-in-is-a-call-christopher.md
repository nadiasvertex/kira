---
title: "The operator 'in' is a call to a library trait, and a range written after it is never built"
author: Christopher
date: 2026-12-26
branch: wops
id: l-2c2fcad8
scope: repo
status: active
src: agent
touches:
  - spec/cinder-grammar.ebnf
  - spec/specification/01-core/02-built-in-types.md
  - spec/specification/01-core/11-error-handling.md
  - spec/specification/02-intermediate/20-operator-overloading.md
  - spec/specification/03-advanced/40-execution-graphs.md
  - spec/specification/04-stdlib/42-prelude.md
  - spec/specification/04-stdlib/collections/43-list.md
  - spec/specification/04-stdlib/collections/45-ordered-map-and-set.md
  - spec/specification/04-stdlib/strings-and-formatting/52-std-string.md
  - spec/specification/05-implementation/63-type-checking-and-inference.md
---

## Decided
- `x in c` is written by the parser as a call that lends both operands in the order they are written. The callee is a small library function bounded by the `contains` trait. The checker, ownership check and both backends then treat it as any generic call, so they need no case of their own.
- The trait's method is `contains_item`, not `contains`, as `index` has `index_at` and `ord` has `cmp`.
- A range written directly after `in` is compared with its two ends. No range value is made.
- `|` is bitwise or only. The pipe is `|>`, and has no meaning yet.

## Tried and ruled out
- Naming the trait method `contains`. `str` already has a method of that name for a substring, the trait's method took its place inside its own impl, and the call recursed until the stack ran out.
- Making a range value for `x in a..=b`. A range stores the value after its last one, so a range that ends at the largest value of its type panics.

## Watch out
- Errors must speak of the operator. The library function's name and type parameters reach a diagnostic unless the call's form is tested first.
- The proofs of refinement types read a range after `in` as two comparisons. A new form of the operator needs the same there, or a contract that uses it cannot be proved.

In the code: `call_form` in the AST, `infer_membership` in the checker, `std.membership`, `goal_from` in the predicates.
