---
title: "A type parameter with one possible type left is that type, only where expressions are read"
author: Christopher
date: 2026-12-26
branch: wassoc
id: l-d218eb58
scope: repo
status: active
src: agent
touches:
  - src/semantic/check_bounds.cpp
  - src/semantic/check_type_size.cpp
  - src/semantic/type_table.cpp
  - src/core/verify.cpp
---

## Decided
- In a `static if` branch that leaves a type parameter (or `T.item`) one possible type, an expression of type `T` is given that type. The emitter and the core verifier then compare types under the facts of the branch, since the source still says `T` in declared types.
- `is_same` narrows only to builtin scalar types and `str`. It compares names without arguments, so it is true for `list[int32]` and `list[str]`, and treating those as equal would be unsound.
- Only the `is_same` and the category predicates of the standard library narrow. A program may declare its own function of the same name.
- A type that names itself through `T.item` is accepted where it is declared. The error is given for an argument in use whose chain does not end. Impls decide the chain, so the declaration alone cannot say.

In the code: `as_known_here`, `same_type_when`, `predicate_narrowing`, `resolve_members_from`, `member_type`.

## Tried and ruled out
- Replacing `T` by the known type wherever types are settled. Callee signatures go through the same function, so a recursive call was then checked against the wrong parameter types.
- Only a nesting limit for chains of types. A chain through a value parameter (`counter[n + 1]`) never nests deeper, so it ran without end. Chains have a length limit too.

## Watch out
- The compiler run from the command line does not run the core verifier. A type comparison missed there shows only in the test grids.
- Asking for a member's type through an impl with a value parameter makes new inference variables each time, so the answers must be kept or the type table never stops growing.
