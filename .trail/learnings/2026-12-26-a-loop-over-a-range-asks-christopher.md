---
title: "A loop over a range asks the step trait for the next value, so one rule covers integers and characters"
author: Christopher
date: 2026-12-26
branch: wflow
id: l-4d36c62f
scope: repo
status: active
src: agent
touches:
  - spec/cinder-grammar.ebnf
  - spec/specification/01-core/02-built-in-types.md
  - spec/specification/01-core/04-functions.md
  - spec/specification/01-core/08-control-flow.md
  - spec/specification/02-intermediate/20-operator-overloading.md
  - spec/specification/02-intermediate/27-async-await-and-generators.md
  - spec/specification/03-advanced/40-execution-graphs.md
  - spec/specification/04-stdlib/42-prelude.md
  - spec/specification/04-stdlib/collections/43-list.md
  - spec/specification/05-implementation/62-compiler-structure.md
---

## Decided
A range that is held, borrowed or made of characters is looped over through a trait that says what the value after this one is. The integers and characters have it. Floats do not, so a loop over floats and a stored closed range of floats are errors. A range with no end is a type of its own.
A loop over a shared borrow of a generator is an error, because taking a value changes the generator.
In the code: `step` in `src/std/traits.index.cn`, `range_from`, `checker::require_next_value`.

## Tried and ruled out
Two loop impls, one for ranges of integers and one for ranges of characters. Two impls that some type could match are an error whatever their bounds say, so the second is refused.
Adding one to a character. The value after U+D7FF would be a surrogate, which is not a character.

## Watch out
An iterator over a range with no end must step when the next value is asked for, not when one is given. Otherwise reaching the largest value of the type panics before the program can stop.
