---
title: "An impl for every type never shares its trait with another impl, and a call by name finds its method last"
author: Christopher
date: 2026-12-26
branch: wtraits
id: l-769312b7
scope: repo
status: active
src: agent
touches:
  - src/semantic/check_methods.cpp
  - src/semantic/check_impls.cpp
  - src/semantic/check_bounds.cpp
  - src/semantic/check_decls.cpp
  - src/semantic/method_resolution.cpp
---

## Decided
- Two impls that any type could match are an error, with no specialization. The overlap test does not read bounds: a type without the bound can be given the trait in a module neither impl knows, and that must not break two impls that were accepted.
- An impl for every type must be in the package of its trait. The standard library is one package and the program another.
- A call by name finds the method of an impl for every type last: after a bound, the type's own methods, an impl that names the type, and an extend block. Without this order, a program that gives every type a `zero` made the library's `sum` ambiguous.
- Library code does not see such methods of a program at all in calls by name, since a dot call that means a free function or a method reached through `deref` would otherwise go to the program's method.
- A bound that needs its own answer counts as not met for an impl for every type. For other impls it counts as met, which recursive types need.

In the code: `is_blanket_target`, `impl_headers_overlap`, `method_lookup`, `unmet_impl_bound`, `lent_self_type`.

## Tried and ruled out
- Treating a bound cycle as met for every impl. Two impls that each need the other's trait then give both traits to all types.
- Listing the core verifier's complaint about `F[_]` arguments as a known violation. A constructor is the right argument for a higher-kinded parameter, so the rule accepts it there and nowhere else.

## Watch out
- A constructor parameter applied to a type (`F[A]`) counts as an unknown type in several checks, so an impl for it is skipped silently unless the code asks whether the target is for every type.
- Such an impl lends `self` as a reference for scalars too, unlike an impl that names the scalar.
