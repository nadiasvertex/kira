---
title: "An array literal is typed where it is written, and a number literal by any later use"
author: Christopher
date: 2026-12-25
branch: plan2-literals
id: l-ecfd153d
scope: repo
status: active
src: agent
touches:
  - spec/root-cause-plan-2.md
  - spec/specification/01-core/02-built-in-types.md
  - spec/specification/01-core/06-collections-list-array.md
  - spec/specification/05-implementation/62-compiler-structure.md
  - spec/specification/05-implementation/63-type-checking-and-inference.md
  - spec/todo.md
  - src/semantic/check.cpp
  - src/semantic/check_bounds.cpp
  - src/semantic/check_calls.cpp
---

## Decided
A name bound to an array literal with no type is a `list`. A later use as an array is an error that asks for the type. This is a language ruling of 2026-12-25. A number literal stays open until something says its type, and that covers float literals too.

An array literal given to a generic call is checked after the other arguments, and it takes the type they, the bounds, the brackets or the expected type give its parameter.

## Tried and ruled out
- An open "sequence literal" type in the unifier, as the plan first proposed. It would let a later use turn a name into an array, which the ruling forbids, and the literal's conversion would have to wait as well.
- Replacing an argument's open type with a bound's answer. The literal then kept its default, and the program failed in lowering. The open type has to be unified with the answer.

## Watch out
- A literal's open type can settle to a type parameter of the template it stands in. It then has to fit every type the parameter can be, and a generic call that waited for it has to be left to the instances. Both were silent before, or an internal compiler error.
- A bare open type counts as unknown, so a check that skips unknown types skips the literal.

In the code: `check_call_args_against`, `literal_takes_type`, `match_params`, `name_call_in_template`, `flush_leaf_values`, `meta_sort::float_sort`.
