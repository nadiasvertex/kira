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

## Tried and ruled out
Looking for a late free among kept results, and reading the code for it. Neither found it. A real leak was ruled out by recounting 200 ms after the failure: the count was back to zero.
Inheriting every base trait. `T: add` with `T` a `digit` would return a `digit` outside its range.

## Watch out
A rare "left 1 heap blocks allocated" in the corpus failed about once in 1500 runs, so a few repeats prove nothing. Run the one program thousands of times with more jobs than cores (`--test_env=CINDER_CORPUS_FILTER=... --test_sharding_strategy=disabled --runs_per_test=3000 --local_test_jobs=48`), and print a backtrace from the free that runs after idle.
This also refuses `clone` for a refined type, although cloning could not break the predicate. A signature cannot tell that apart.

In the code: `checker::makes_self` and `satisfies_trait` in `src/semantic/check_bounds.cpp`; the method fallback is in `checker::resolve_method`.
