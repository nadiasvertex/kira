---
title: "The ownership graph lists every temporary that needs a drop, and an early exit drops from the inside out"
author: Christopher
date: 2026-12-26
branch: master
id: l-6ac27d93
scope: repo
status: active
replaces: l-73296002
src: agent
touches:
  - src/core/ownership.cpp
  - src/core/keys.cpp
  - src/hir/lower_core_stmt.cpp
---

## Decided
A value that needs a drop and that no binding takes is a local of the ownership graph, like a binding. The graph says where each one is made, moved and dropped, on every way out of its statement. Lowering names the value and emits the listed drops. No later stage finds temporaries again.

An operand that is finished while a later operand may leave the statement or wait is such a temporary until the call takes it. Each core expression has a key of its own, because a temporary is named by its expression's key.

return, break, continue and ? drop what they leave from the inside out: the temporaries of the innermost statement, then the names of the scope around it, then the temporaries of the statement that scope is part of, and so on. A name bound out of a temporary's borrow must drop before that temporary.

In the code: `hold_temporary` and `operand_done` in `src/core/ownership.cpp`, `complete_keys` in `src/core/keys.cpp`, `keep_temporary` and `end_statement` in `src/hir/lower_core_stmt.cpp`; chapter 17 states the order.

## Tried and ruled out
- Finding temporaries in the lowered tree by the shape of a block, with moves, flags and drops worked out there a second time. It disagreed with the ownership check whenever another value was alive at an exit.
- Dropping the temporaries of all statements left before the names of any scope. Chapter 17 once said this; a name could then outlive the temporary it borrows from.
- Letting a borrow share the key of the value it is written around. The drop was then made on the reference.

## Watch out
- The core verifier runs only with `CINDER_CORE_VERIFY` set. The test targets set it; a compiler run by hand does not.
- Arrays of values that need a drop are not a case of this. Each of their unbuilt uses has its own cause.
