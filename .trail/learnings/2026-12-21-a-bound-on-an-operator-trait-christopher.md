---
title: "A bound on an operator trait requires the type's output to be the type itself, checked at the call"
author: Christopher
date: 2026-12-21
branch: master
cost: { minutes: 35, tokens: 337107 }
id: l-e8048afa
scope: repo
status: active
src: agent
touches:
  - spec/specification/01-core/09-pattern-matching.md
  - spec/specification/02-intermediate/19-generics-and-inference.md
  - spec/specification/02-intermediate/22-extension-methods.md
  - spec/specification/05-implementation/63-type-checking-and-inference.md
  - spec/specification/05-implementation/70-the-typed-core.md
  - spec/todo.md
  - src/core_corpus_test.cpp
  - src/hir/lower_core_module.cpp
  - src/semantic/check_bounds.cpp
  - src/semantic/check_calls.cpp
---

## Decided
A bound such as `T: neg` or `T: add` fixes the trait's defaulted associated type (`output`) to its default, `self`. A call therefore rejects a type whose impl sets `output` to something else, such as `str + str -> string` or a `money` whose `neg` gives `flipped`. This applies to inferred bounds on implicit generics and to written bounds alike. The user chose this (option A) over switching the function to per-instance checking when such a call appears. That alternative depended on the order calls are checked in, and it contradicted "bounds are part of the signature" (chapter 4). As a result, `def plus(a, b): a + b` called with two `str` values is now an error at the call. Before this change it crashed with an internal error.
`checker::finish` settles every interned type that still names an inference variable before `resolve_drop_plans`. Without it, a type whose solved form nothing interned during checking (`bag[list[?a]]` from `bag { v: [3] }`, a tuple `(1, [3])`) is first interned when the emitter settles it. That is after the drop plans are computed, so a local of that type is never dropped, and the storage verifier reports "still owes its drop at return".

## Tried and ruled out
Reading the impl's associated types from `session_.impl_assoc_types_` did not work. That map is filled only when the impl is checked, and the std `impl add for str` had not been checked yet when a user call's bounds were checked, so the lookup missed. The check now reads the impl declarations through the program index instead.
Computing drop plans for types interned during emission, the way `add_shapes` does for shapes, was ruled out. A new drop plan can need a drop function such as `list[X]::drop` that was cloned but never checked, and by then `flush_deferred` has already run.

## Watch out
`tools/docs/build_docs.py site <dir>` deletes `<dir>` and writes into `<dir>/site`. Build into a scratch directory and copy the changed pages into `website/spec`.

In the code: `checker::bound_assoc_override` and `assoc_override_help` in src/semantic/check_bounds.cpp, called from `satisfies_trait` before the builtin shortcut (numbers and bool skip it). Help text is used in `check_call_bounds` and `check_implicit_call_bounds`. Todo 117; fixtures reject_bound_assoc_output_override / accept_bound_assoc_output_self.
A verifier "still owes its drop" error on a local whose type looks right usually means that type has no entry in `drop_plans`. Compare its type id with the id the same type gets when it is written out explicitly.

In the code: `checker::settle_interned_types` in src/semantic/check_type_resolution.cpp, called from `checker::finish` in src/semantic/check.cpp. Corpus 326.
