---
title: "A self taken by value is an ordinary owned parameter, and how self is written is the only thing that says so"
author: Christopher
date: 2026-12-25
branch: plan2-self
id: l-b196b404
scope: repo
status: active
src: agent
touches:
  - spec/root-cause-plan-2.md
  - spec/specification/02-intermediate/14-ownership-and-borrowing.md
  - spec/specification/02-intermediate/18-traits.md
  - spec/specification/04-stdlib/algorithms/48-iterator-protocol.md
  - spec/specification/05-implementation/62-compiler-structure.md
  - spec/specification/05-implementation/65-compile-time-execution-in-the-compiler.md
  - spec/specification/05-implementation/70-the-typed-core.md
  - spec/todo.md
  - src/core/bounds.h
---

## Decided
How a method takes its receiver follows from how it writes `self`, and from nothing else: `self` or `self: &t` reads it, `mut self` or `self: &mut t` changes it, `self: t` or `self: self` takes ownership. The user chose ownership for the last form. After the checker such a `self` is a parameter like any other, so its moves, partial moves and drops need no rules of their own.

An impl has to take the receiver as its trait does. `into_iter` of the iterator protocol is written `self: self` in the trait and in every impl, so no stage knows it by name.

A `self` whose type is an alias of a reference is an error, because the declaration would hide that it borrows.

In the code: `declared_receiver` in `src/semantic/receiver.h` is the one place; `check_self_annotation` in `src/semantic/check_bounds.cpp` reports a wrong type.

## Tried and ruled out
- Typing `self` by value in the checker alone. Call sites then still lend the receiver, and the body and the call disagree.
- A separate calling convention for a consuming receiver in the lower stages. It needed its own drop frame and flags, and it was the cause of the failures of loops over a part of a temporary.

## Watch out
- A scalar lent as `self` is a copy that belongs to the method, so a returned borrow of it dangles. The ownership check has to treat it like any other owned local and must not exempt the name `self`.
