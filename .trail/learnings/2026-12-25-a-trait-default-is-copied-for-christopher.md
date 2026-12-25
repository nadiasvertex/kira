---
title: "A trait default is copied for each impl, not kept as one template over self"
author: Christopher
date: 2026-12-25
branch: plan2-methods
id: l-f2698656
scope: repo
status: active
src: agent
touches:
  - spec/root-cause-plan-2.md
  - spec/specification/01-core/04-functions.md
  - spec/specification/02-intermediate/18-traits.md
  - spec/specification/05-implementation/63-type-checking-and-inference.md
  - spec/specification/05-implementation/70-the-typed-core.md
  - spec/todo.md
  - src/bytecode_compiler/compile_test.cpp
  - src/llvm_codegen/codegen_test.cpp
  - src/semantic/check_calls.cpp
  - src/semantic/check_comptime_vm.cpp
---

## Decided
An impl's copy of a trait default is registered as a method the impl writes, a template over the impl's parameters. One rule then names and checks both kinds.

Functions with unannotated parameters that call each other are checked per instance. Their parameters share one unknown, so naming it as a parameter of the first function names it in the others too.

## Tried and ruled out
- One template whose parameter is `self`. A default reads the trait's arguments and associated types of its own impl, which a template over `self` does not have for a type with two impls of the trait.
- Checking each default as its impl is registered. A default can call a later one whose result is inferred.
- Checking a function's body again from a call in that body. The second check runs outside the probe, and its calls are then held to bounds nothing has declared.

## Watch out
- A body checked on demand must start with no scoped facts, or `self` has a trait's facts twice and a method becomes ambiguous.
- `core_corpus_test` fails when a template records no arguments for a call. A program that runs correctly can still fail there.
