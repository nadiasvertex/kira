---
title: "A program may override what the standard library calls by name, and an error that follows is laid at the program's block"
author: Christopher
date: 2026-12-26
branch: worph
cost: { minutes: 60 }
id: l-9c41fb28
scope: repo
status: active
replaces: l-769312b7
src: agent
touches:
  - src/semantic/check_methods.cpp
  - src/semantic/check_diagnostics.cpp
  - src/semantic/check_decls.cpp
  - src/semantic/method_resolution.cpp
  - src/semantic/check_impls.cpp
  - src/semantic/check_bounds.cpp
  - src/core/ownership.cpp
---

## Decided
- Name lookup has no special case for the standard library. The user ruled that a programmer may override things, and that one who breaks something is informed but responsible. So a dot call in the library can reach a method the program gives a type.
- When the library then fails to check, the error is reported once at the program's impl or `extend` block, because the user can change that and not the library. The library's call and its error are notes. This also holds for the ownership check.
- When the method fits, nothing is reported and the library uses it.
- An impl needs its trait or its type in its own package, for every impl and not only one for every type. The arguments of the trait or the type do not count. The standard library is one package and the program another.
- `extend` for every type is an error, since a trait implemented for every type does the same and is visible as a claim.

Still as before:
- Two impls that any type could match are an error, with no specialization. The overlap test does not read bounds: a type without the bound can be given the trait in a module neither impl knows, and that must not break two impls that were accepted.
- A call by name finds the method of an impl for every type last: after a bound, the type's own methods, an impl that names the type, and an extend block. Loops follow this too: an iterator's own `iterator` impl comes before an `into_iter` from an impl for every type.
- A bound that needs its own answer counts as not met for an impl for every type. For other impls it counts as met, which recursive types need.

In the code: `note_program_override`, `find_override`, `explain_override`, `report_orphan_impl`, `is_blanket_target`, `unmet_impl_bound`.

## Tried and ruled out
- Hiding a program's methods from the library's calls by name. It made the library a special case that no other package would have.
- Treating a bound cycle as met for every impl. Two impls that each need the other's trait then give both traits to all types.

## Watch out
- An error inside an instance of a library function can be the caller's mistake. There only an override in the same function is blamed. Elsewhere any override is, because the library has no errors of its own, and a private function whose result changed fails in its caller.
- A constructor parameter applied to a type (`F[A]`) counts as an unknown type in several checks, so an impl for it is skipped silently unless the code asks whether the target is for every type.
