---
title: A range that includes its end is a type of its own that keeps its last value
author: christopher
date: 2026-12-26
branch: wrange
id: l-d52431bc
scope: repo
status: active
replaces: l-4d36c62f
src: agent
touches:
  - src/std/traits.index.cn
  - src/std/iter.cn
  - src/semantic/check_operators.cpp
  - src/semantic/emit_loop.cpp
  - src/semantic/check_bounds.cpp
  - src/semantic/check_methods.cpp
  - src/semantic/method_resolution.cpp
  - src/semantic/check_impls.cpp
  - spec/specification/02-intermediate/22-extension-methods.md
---

## Decided
- `a..=b` is a `closed_range` that keeps `b`. The user chose this over storing the value after `b`, because floats have no such value and the largest integer of a type has none either. `a..b` is a `range`, and a range with no end is a `range_from`. The three are not converted into each other.
- A range is `copy` when its element is. The user ruled this, so a loop over a range leaves it usable.
- A range that is held, borrowed or made of characters is looped over through a trait that says what the value after this one is. The integers and characters have it. A loop over a range of floats is an error.
- A loop over a shared borrow of a generator is an error that asks for a mutable one, because taking a value changes the generator. The user confirmed it.

In the code: `closed_range` and `step` in `src/std/traits.index.cn`, `checker::resolve_range_type`, `checker::require_next_value`, `copies_with_parts`, `body_builder::closed_counting_loop`.
- The user ruled that an `extend` method needs an import, as the specification said. It is seen in its own module and the modules inside that one, and where a `use` names the module or something in it. This holds for types of the program too, even when the block is beside the type.
- The prelude imports the modules whose methods programs always had: the ones of lists, strings, options, results, shared values and iterators. Others need their own `use`.
- A program's `extend` therefore no longer changes what the standard library's code calls. A program can still do that with an impl of a trait of its own.
- The nearest block is meant: the module's own, then an imported one, then the prelude's. Two that are as near are an error at the call.
- `==` and `<` on `str` always use the library's comparison, so a program's own `eq` on `str` does not change them.

In the code: `checker::extension_distance`, `checker::used_modules`, `method_resolver::resolve_extension`, `checker::hidden_extension_help`, `checker::report_rival_extension`.

## Tried and ruled out
- Two loop impls, one for ranges of integers and one for ranges of characters. Two impls that some type could match are an error whatever their bounds say, so the second is refused.
- Adding one to a character. The value after U+D7FF would be a surrogate, which is not a character.

## Watch out
- An iterator must step only when a next value is wanted. An iterator over a range with no end, or a loop up to the largest value of a type, otherwise panics before the program can stop.
- An instance of a generic function is checked again, and must see the imports of the place it is written in, not those of its caller.
- Test programs that put many modules in one file used to see each other's `extend` blocks. One such test passed only because the blocks clashed, and hid that a name a pattern gives to a whole borrowed value could be moved.
