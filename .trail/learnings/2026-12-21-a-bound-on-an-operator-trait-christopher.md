---
title: "A bound on an operator trait requires the type's output to be the type itself, checked at the call"
author: Christopher
date: 2026-12-21
branch: master
cost: { minutes: 18, tokens: 249183 }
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

## Tried and ruled out
Reading the impl's associated types from `session_.impl_assoc_types_` did not work. That map is filled only when the impl is checked, and the std `impl add for str` had not been checked yet when a user call's bounds were checked, so the lookup missed. The check now reads the impl declarations through the program index instead.

## Watch out
`tools/docs/build_docs.py site <dir>` deletes `<dir>` and writes into `<dir>/site`. Build into a scratch directory and copy the changed pages into `website/spec`.

In the code: `checker::bound_assoc_override` and `assoc_override_help` in src/semantic/check_bounds.cpp, called from `satisfies_trait` before the builtin shortcut (numbers and bool skip it). Help text is used in `check_call_bounds` and `check_implicit_call_bounds`. Todo 117; fixtures reject_bound_assoc_output_override / accept_bound_assoc_output_self.
