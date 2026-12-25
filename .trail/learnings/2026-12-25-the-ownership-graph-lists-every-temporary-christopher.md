---
title: "The ownership graph lists every temporary that needs a drop, and lowering only emits the drops it lists"
author: Christopher
date: 2026-12-25
branch: plan2-temps
id: l-73296002
scope: repo
status: active
src: agent
touches:
  - spec/root-cause-plan-2.md
  - spec/specification/01-core/09-pattern-matching.md
  - spec/specification/02-intermediate/17-shared-ownership-and-drop.md
  - spec/specification/02-intermediate/27-async-await-and-generators.md
  - spec/specification/05-implementation/62-compiler-structure.md
  - spec/specification/05-implementation/70-the-typed-core.md
  - spec/todo.md
  - src/core/BUILD.bazel
  - src/core/buildable.cpp
  - src/core/buildable.h
---

## Decided
A value that needs a drop and that no binding takes is a local of the ownership graph, like a binding. The graph says where each one is made, moved and dropped, on every way out of its statement. Lowering names the value and emits the listed drops. No later stage finds temporaries again.

An operand that is finished while a later operand may leave the statement or wait is such a temporary until the call takes it.

Each core expression has a key of its own, because a temporary is named by its expression's key.

In the code: `hold_temporary` and `operand_done` in `src/core/ownership.cpp`, `complete_keys` in `src/core/keys.cpp`, `keep_temporary` and `end_statement` in `src/hir/lower_core_stmt.cpp`.

## Tried and ruled out
- Finding temporaries in the lowered tree by the shape of a block, with moves, flags and drops worked out there a second time. It disagreed with the ownership check whenever another value was alive at an exit, and needed a list of cases it could not do.
- Dropping an early exit's temporaries together with the scope each was made in. Chapter 17 says all temporaries of the statements left drop first, and then the scopes.
- Letting a borrow share the key of the value it is written around. The drop was then made on the reference.

## Watch out
- The core verifier runs only with `CINDER_CORE_VERIFY` set. The test targets set it; a compiler run by hand does not.
- Arrays of values that need a drop are not a case of this. Each of their unbuilt uses has its own cause.
