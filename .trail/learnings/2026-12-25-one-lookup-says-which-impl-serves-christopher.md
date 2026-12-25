---
title: "One lookup says which impl serves a type, and several matches with different trait arguments are no answer"
author: Christopher
date: 2026-12-25
branch: plan2-impls
id: l-44a21d74
scope: repo
status: active
src: agent
touches:
  - src/semantic/check_impls.cpp
  - spec/root-cause-plan-2.md
  - spec/specification/01-core/11-error-handling.md
  - spec/specification/02-intermediate/18-traits.md
  - spec/specification/02-intermediate/21-coherence-and-orphan-rule.md
  - spec/specification/03-advanced/37-higher-kinded-traits.md
  - spec/specification/05-implementation/63-type-checking-and-inference.md
  - spec/todo.md
  - src/core/bounds.h
  - src/core/nodes.h
---

## Decided
The checker asks one operation which impl serves a type, a trait and the trait's arguments. A trait is its declaration, never its name. When several impls with different arguments fit, the operation gives no answer, and the call is reported or decided by its arguments and the type wanted. The first impl in the source is never taken, because then the order of the source decides what a program means.

A module's own trait that shares a name with a standard one is an ordinary trait. This holds for drop, loops, indexing, deref and the `?` operator, and also in the ownership check.

In the code: `find_impl`, `impls_for` and `choose_impl_method` in `src/semantic/check_impls.cpp`; `standard_trait` gives the declaration to compare with.

## Tried and ruled out
- Reading an impl's associated types from a table filled while impls are checked. The answer then depends on what was checked before, so the impl's declaration is read each time.
- Comparing impls by a text key made of the trait's name and first argument. It missed the second argument and confused traits of two modules.
- Putting a trait default's trait arguments into the bindings an instance is named by, for an impl over type parameters. They are written in the impl's own parameters and would hide the instance's answers.

## Watch out
- An impl that matched a type with an open number literal may not match the type the literal settles to. A use that records a method earlier has to ask again at the settled type, or lowering ends in an internal error.
- Once an impl is chosen, look its method up in that impl. Matching the target a second time fails on open literals.
- An impl's own bounds have to hold at the call too. A lookup that only compares the target accepts a wrapper of a type without the trait.
