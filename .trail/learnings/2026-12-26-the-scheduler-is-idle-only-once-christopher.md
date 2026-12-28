---
title: "The scheduler is idle only once the reactor has let go of every task, not just when all tasks have finished"
author: Christopher
date: 2026-12-26
branch: master
id: l-14f68f8e
scope: repo
status: active
src: agent
touches:
  - spec/specification/04-stdlib/type-traits/58-std-traits.md
  - spec/specification/04-stdlib/type-traits/60-meta-queries.md
  - spec/todo.md
  - src/core/intrinsics.cpp
  - src/core/ownership.cpp
  - src/hir/storage_lower.cpp
  - src/hir/storage_test.cpp
  - src/runtime/scheduler.cpp
  - src/runtime/scheduler.h
  - src/semantic/check_reflection.cpp
---

## Decided
Waiting for the scheduler to go idle also waits for every hold taken from outside it to end. A finished task's memory is freed by whoever lets go of it last, and the reactor can do that after the last task has finished.

In the code: `scheduler::wait_idle` in `src/runtime/scheduler.cpp` checks `outside_holds`; `reactor.cpp` is the only user of `hold`/`unhold`.
A refined type meets a bound its base meets, and has the methods of the base's impls, unless it has its own. A trait with a method returning `self`, or an associated type with a default (`type output = self`), is not inherited: the base's impl would make a value nothing has checked against the predicate.
Each trait default is also built once as a template over `self`, read only by the ownership check, so a double move is reported even in a trait with no impl. In these bodies a call through a bound is taken to store nothing, and to borrow nothing when the impl picks the result type. Every impl's copy still gets the full check.
Every static that run-time code borrows is stored once and never dropped, so a borrow of it can outlive its statement and its text is never freed. A read that takes an owned value builds a new one from the recorded compile-time value.

A request for a static's value, from another static, a type, or a function run while compiling, goes through one stack of values being worked out. A request for one already on it is a cycle, and the stack is the message.

A temporary that a static's initializer borrows (`&7`, `&make()`) lives as long as the program and is never dropped.

In the code: `checker::record_static_read`, `checker::evaluate_static_binding`, `checker::constant_in_type`, `cache_state::evaluating_`, `core::static_global::init`.

## Tried and ruled out
Looking for a late free among kept results, and reading the code for it. Neither found it. A real leak was ruled out by recounting 200 ms after the failure: the count was back to zero.
Inheriting every base trait. `T: add` with `T` a `digit` would return a `digit` outside its range.
The usual conservative assumptions about calls through a bound: they reject the standard reader's read-to-end default and several corpus programs.
Dropping the temporaries of such an initializer at the end of the compile-time run. The value still points at them, and a user's `drop` changed what the static read.

Reporting every read of a static that is still being evaluated as a cycle. A run-time read in a method that is only checked along the way needs no value yet, so it is recorded when the static is ready.

## Watch out
A rare "left 1 heap blocks allocated" in the corpus failed about once in 1500 runs, so a few repeats prove nothing. Run the one program thousands of times with more jobs than cores (`--test_env=CINDER_CORPUS_FILTER=... --test_sharding_strategy=disabled --runs_per_test=3000 --local_test_jobs=48`), and print a backtrace from the free that runs after idle.
This also refuses `clone` for a refined type, although cloning could not break the predicate. A signature cannot tell that apart.

In the code: `checker::makes_self` and `satisfies_trait` in `src/semantic/check_bounds.cpp`; the method fallback is in `checker::resolve_method`.
A default that cannot be built as a template (for example one using `self + self`) is skipped without a message.

In the code: `plan_scope::trait_defaults` in `src/semantic/emit_program.cpp`, `graph_context::trait_default` in `src/core/ownership.cpp`.
The first line of an `impl` or `extend` is read before functions have signatures, so a call there cannot run and is reported as not supported yet.
