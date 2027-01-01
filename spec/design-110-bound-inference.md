# Inferred bounds for elements and projections (todo 110)

## Status

Phases 1, 2 and 3 are built. Phases 4 to 6 are not approved, and nothing of them is built. The rest of this document is the proposal of 2026-12-30, written before phases 1 and 2. Where it says "today" or "now", it describes the compiler before them. These parts are no longer current:

- Written bounds now check `copy` for a loop over a borrowed collection, and a result of type `C.output` is judged by the type the call solves it to. The internal compiler error and the false borrow error in the text are gone.
- `+=` implies the bound of its operator.
- A generic caller can use the result of a per-instance function, and its ownership is checked once. This closes 537 and the second half of 539 for every kind of use. A callee that cannot be checked at the caller's type parameters still leaves the caller checked per instance.
- A sum over elements that are not `int32` works, without inferred bounds.
- Arithmetic borrows both operands.
- An array taken by value gives its elements away in a loop, and arrays meet `into_iterator`.
- Arrays, slices and `str` meet the indexing traits. Slices, `str`, `option`, generators and every iterator meet `into_iterator`. Chapter 19 lists them. "Phase 3 as built" below says where this differs from the proposal.
- `impl` for a reference is an error with a message, and chapter 4 no longer describes unannotated functions declared inside another function. A written parameter beside an unannotated one works as well.

## Summary

This proposal lets the compiler infer bounds for loops and indexing on an unannotated parameter. `def first_of(xs): xs[0]` gets the bound `index[usize]`, and `for v in xs` gets the bound `into_iterator[E]`, where `E` is a new inferred parameter for the element. Uses of the element then imply bounds on `E` or on the index `output`. The type check of such a function happens once, and a wrong argument is reported at the call.

The work has a prerequisite. Arrays, slices, `str` and iterators do not implement the traits these bounds would name, so inferring the bounds today would refuse calls that work. They need standard impls first.

Bounds do not cover every use. A function that calls `xs.len()`, reads a field, calls a parameter or borrows in the loop (`for v in &xs`) stays per instance. Items 537 and 539 therefore close only for loops and indexing. Closing them fully needs a second mechanism: checking the callee at the caller's own type parameters. I recommend building that one too, and building it first. Ownership also stays per instance, because chapter 4 infers no `copy` bound.

The plan has six phases. The largest risks are the standard impls and a false borrow error that written bounds already have. Nine language decisions are listed with recommendations.

## Current behaviour

An unannotated parameter is checked in two steps. A probe checks the body with an unknown type for the parameter and notes the bound each use implies. If every use implies a bound, the body is checked again as a template over those bounds. Otherwise it is checked once per argument type.

A loop or an index on the parameter counts as a use that implies no bound. This has five visible effects:

- A mistake in an uncalled function is not reported. `let s: int32 = "no"` inside a `for v in xs` is accepted when nothing calls the function.
- A wrong argument is reported inside the function, with a note that names the call.
- A generic caller cannot use the result: `let r = first_of(xs)` and `"{first_of(xs)}"` fail with "cannot tell the type of this expression" (537).
- An uncalled generic caller is not checked for ownership. A function that moves `s` twice and then calls `first_of(xs)` is accepted (539).
- A number accumulator is typed too early. With `var t = 0`, `for v in xs: t += v`, a call with a `list[int64]` is refused because the result was already taken to be `int32`. The function works only for `int32` elements.

The last effect is a strong argument for this work, since `total` is a natural first program. The equivalent function with written bounds works for each number type.

Most of what a template needs exists. With written bounds, loops, indexing, tuple patterns over the element and bounds on `C.output` are checked once. The solver finds `E` from the argument's impl. An associated type of a still unknown type already gets a placeholder that is solved later (`checker::project`).

## The inferred signature

An inferred signature gains three things.

- **Element parameters.** Each distinct element type that a loop introduces is a parameter of the signature. It is solved at the call from the argument's `into_iterator` impl, never given by the caller.
- **Trait arguments.** A bound can have arguments: `index[usize]`, `into_iterator[E]`.
- **Projections.** The type of `xs[0]` is the `output` of the parameter's `index` bound. It is a projection and needs no parameter of its own. It can have bounds, as in `C.output: ord`.

For example:

| Body | Inferred signature, as a user would write it |
|---|---|
| `def first_of(xs): xs[0]` | `[C](xs: C) -> C.output where C: index[usize]` |
| `for v in xs: t += v`, `t` from `0` | `[C, E](xs: C) -> E where C: into_iterator[E], E: numeric` |
| `for (a, b) in xs: println("{a} {b}")` | `[C, A, B](xs: C) where C: into_iterator[(A, B)], A: show, B: show` |
| `def keyed(m, k): m[k]` | `[M, K](m: M, k: K) -> M.output where M: index[K]` |
| `if v > xs[0]` in a loop over `xs` | `C: index[usize] + into_iterator[C.output], C.output: ord` |

The last row shows the general rule. The probe solves types as it does now. When two placeholders turn out to be the same type, the signature names it once. A placeholder that was solved to a known type appears as that type, as in `into_iterator[int32]`.

A known `output` is a new kind of requirement. In `def head(xs) -> int32: xs[0]`, the signature must say that `output` is `int32`, and a written bound has no form for that. The compiler already treats a type parameter as a known scalar inside a `static if is_same[T.item, int64]()`, so the scalar case has machinery to build on. Other types do not (todo 380).

## Which uses imply which bounds

| Use of `xs`, or of an element `v` | Bound |
|---|---|
| `for v in xs`, and a comprehension clause | `into_iterator[E]` |
| `xs[i]` read | `index[I]` |
| `&xs[i]` | `index_ref[I]` |
| `xs[i] = value` | `index_set[I]`, with its `output` the type of `value` |
| `&mut xs[i]`, `xs[i] += value` | `index_mut[I]`, and the operator on `output` |
| `&mut xs[a..b]` | `index_view_mut[range[usize]]` |
| Operator, comparison, conversion, interpolation or trait method on `v` or `xs[i]` | The same bound that a parameter gets today, on `E` or on `output` |
| Passing `v` to another inferred function | That function's bounds, with its element parameters copied |

The index type `I` comes from the key. A literal or an integer that nothing else types gives `usize`. A range gives `range[usize]` or its relatives. A key that is a parameter gives that parameter's type.

A use of a projection of a projection, such as `xs[0][1]` or a loop in a loop, follows the same rules on the inner type. The `+=` operator on two parameters implies no bound today and must imply the operator's trait, since loops use it often.

## Calls

A call is solved in this order:

1. Match the arguments with the parameters.
2. Find the impl each bound with arguments asks for, and solve the element parameters from it. The solver for written bounds does this now. It reads the written syntax, so it must also accept inferred terms.
3. Replace projections by what the impl sets.
4. Check the remaining bounds, and report the first one that fails for each parameter.

When the argument's type is not known yet, the call waits, as calls do today. The result type is stated in terms of the placeholders at once, so later code can say what the elements are.

A generic caller is answered from its own bounds. `first_of(xs)` with `xs: &list[T]` has the type `T`, because the impl for `list[T]` says so. With `xs: &C` and `C: index[usize]` it has the type `C.output`.

A reference to a collection needs one more rule. A loop over a `&list[T]` copies each element out, so it needs `T: copy`. The call must check this. Written bounds do not check it today: `grab(&a)` with `C: into_iterator[E]` and a `list[string]` ends in an internal compiler error. Phase 1 fixes that.

## Several possible traits

**Loops.** `for` accepts a type with `into_iterator`, a type with `iterator`, a type whose own `next` is in an `extend` block, and several built-in types. A signature can name only one of these. I recommend `into_iterator[E]`, with every `iterator[E]` meeting it too. A `where C: into_iterator[int32]` refuses a `range_iter[int32]` today, so this helps written bounds as well. A type that only has a `next` in an `extend` block would be refused, with help to write `impl iterator[...]`.

**Indexing.** The trait depends on what is done with the element: read, borrowed, set or changed. The probe knows this from the expression around the index. Several uses give several bounds, and the traits already require `index` where they need it.

**Several impls for one argument.** A type can implement `into_iterator[int32]` and `into_iterator[int64]`. Uses in the body may settle it, since `into_iterator[int32]` can be the inferred bound. If they do not, the call reports both impls. The same error exists today inside the instance.

**`*v`.** A reference and a handle with `deref` both allow it. It implies no bound, and the function stays per instance.

## Interaction with other features

- **Recursion.** A function that calls itself uses its own placeholders, so its element parameters need nothing special. Functions that call each other share placeholders and stay per instance at first. They can move over later as one group with a joint signature.
- **Lambdas.** A lambda in the body shares the body's placeholders, so `() => xs[0]` implies the same bound. Calling a parameter, as in `f(v)`, implies no bound today. `apply_all(xs, f)` therefore stays per instance. Inferring `f: fn(E) -> R` is a useful separate item.
- **`static if`.** An unannotated parameter's type has no name, so a condition cannot ask about it. In a function that also has a written `[T]`, uses in a branch about `T` keep implying their bounds for the whole function. This may ask for more than one instance needs, and is the simple rule.
- **`static for`.** A loop over `T.fields()` stays per instance. This is the first half of 539 and is not changed here.
- **Operators.** Arithmetic will borrow both operands. The inferred bounds do not change. Fewer elements are moved, so `xs[0] + xs[1]` and a second use of `v` after `t += v` become valid for types that are not `copy`. An operator bound still fixes `output` to the type itself, so a loop that adds `str` values is refused at the call, as `twice("a")` is now. This work should follow the operator change, so that signatures and ownership results are not redone.
- **References as elements.** `&int32` does not meet `add` or `numeric`. `total(a.iter())` is refused inside the instance today and would be refused at the call.
- **Methods, generic blocks and trait defaults.** They use the same signature and follow the same rules. `b.sum_with(&a)` is per instance today and would be checked once.

## Ownership

The ownership of an inferred function stays per instance. Chapter 4 infers no `copy` bound, so a parameter is copied or moved as each argument type allows. Every inferred function works this way now, including those with bounds. The template still gives its callers a summary of what it does with its arguments.

Inferring `copy` for an element read looks attractive but would refuse valid programs. A type whose `index_at` makes a new `string` for each read works with `first_of` today, and its `output` is not `copy`. I recommend keeping the current rule and adding a note that names the call to the instance's ownership error, which has none now.

There is one obstacle. A summary says that `C.output` may borrow from `xs`. With written bounds, `let r = fo(&xs)`, then `eat(xs)`, then `r` is refused in a caller with `T: copy`, although `r` is a `T` and holds nothing of `xs`. The same caller is accepted today with `first_of`, when the type of `r` is written. The caller must judge the borrow by the solved result type, as it does for `def get[T: copy](xs: &list[T]) -> T`. Without this fix, phase 4 would break programs.

## Diagnostics

Messages use the parameter names in the source and never show an invented type name. The element is called "each element of `xs`", and the output is "what `xs[...]` gives".

```
error: `show_all` cannot take a `list[pt]`: each element is a `pt`, which does not satisfy `numeric`
  --> main.cn:7:5
    7 |     show_all([pt { n: 1 }])
      |     ^^^^^^^^^^^^^^^^^^^^^^^ each element of `xs` is a `pt`
  note: `xs` has no annotation, so its bounds come from how the body uses it
  --> main.cn:5:23
    5 |         println("{v + 1}")
      |                       ^ this needs each element to be `numeric`
```

When a user has to see the whole signature, it is printed as code that could be written in its place, with fresh names: `def total[C, E](xs: C) -> E where C: into_iterator[E], E: numeric`. The help for "annotate this parameter" can offer it. The same printer would serve a hover message. The compiler has no language server that I found, so this is only a function that returns text. A signature that needs a known `output` of a type with no written form is described in words.

For a borrowed list whose elements are not `copy`, the call says that the loop takes each element out of `xs`, that `xs` is only borrowed here, and that the list itself can be passed.

## Related todo items

- **537** (a generic caller cannot type the result). Closed where loops, indexing and element uses were the only reason. It remains for `xs.len()`, fields, called parameters and groups of functions. The accumulator case with `list[int64]` is closed as well.
- **539, second half** (an uncalled caller is not checked for ownership). The same split applies. A caller of a bounded function is a normal template: a double move beside a call of `twice` is already reported when nothing calls the function.
- **539, first half** (`static for`). Unchanged.
- **523** (`len_of(xs) == 3`). Unchanged by a bound, since `len` is not a trait method. Fixed since: a call of a per-instance function is asked for its result before a number takes its default.

The remaining cases need the callee to be checked at the caller's own type parameters. For `first_of(xs)` with `xs: &list[T]`, the compiler would check the body of `first_of` once with `&list[T]` and the caller's facts about `T`. The result type and the ownership summary would then be known in the template. This is what 539 suggests. It covers every kind of use and needs no bound, but it does not check a function that nothing calls, and it reports mistakes in the callee's body.

## Programs that change

These work today and would be refused, unless the decisions say otherwise:

- A type that implements only `index[int32]`, passed to a function that indexes with a literal.
- A type with `next` in an `extend` block and no `iterator` impl, passed to a function that loops.
- A type with several `into_iterator` impls is refused in both, but at the call instead of in the body.
- An uncalled function with a type error in its body is reported. This is intended.

These are refused today and would be accepted:

- A sum or a maximum over elements that are not `int32`.
- A generic caller that uses the result without writing its type.

Bounds are also checked for functions that stay per instance, so the first two refusals apply there too. If a body fails the check against its inferred bounds although the probe found no error, it still falls back to per-instance checking. Until phase 1 is done, arrays, slices, `str` and iterators would be refused too, so inference must not be switched on before that.

## What stays per instance

- A field read, and a method that no single trait in scope declares or that some type has as its own (`len`, `push`, `iter`, `clone`).
- `for v in &xs`, because no trait describes a borrowing loop.
- `*v`, patterns other than tuples on an element, bitwise operators, `as`, `?`, and a format specifier.
- Calling a parameter.
- Functions that call each other, until phase 6.
- `static for` over a type parameter's fields.
- Ownership of all inferred functions.

## Phases

| Phase | Status | Content | Size | Risk |
|---|---|---|---|---|
| 1 | Built | Correct written bounds: the `copy` check for a borrowed collection, and borrows judged by the solved result type. Let `+=` imply its operator's bound. | Medium | Medium. The borrow rule must stay sound for an `output` that is a view. |
| 2 | Built | Check a per-instance callee at the caller's type parameters. Closes 537 and the second half of 539 for every kind of use. | Medium to large | Medium. Recursion must end, and instances with parameters in them are new to the instance queue. |
| 3 | Built | Standard impls of `index` and its relatives and of `into_iterator` for arrays, slices, `str`, `option` and generators. Iterators meet `into_iterator`. | Medium to large | Medium to high. It touches coherence, and native loops must keep their speed. Item 540 overlaps for arrays taken by value. |
| 4 | Not approved | Inferred signatures with element parameters, trait arguments and projections. Loops, tuple patterns and element uses. | Large | High. It changes the signature that calls, templates, the core and compile-time code all read. |
| 5 | Not approved | Indexing: read first, then borrow, set and change. Known `output` types. | Medium | Medium |
| 6 | Not approved | Groups of functions that call each other, the signature printer, chapters 4, 19, 63 and 70, and removal of unused fallback paths. | Medium | Low to medium |

Each phase can land alone. Phases 1 and 3 also improve written bounds. In phases 4 and 5, tests should check each function's inferred bounds by name, as the present tests do, because a clean check also passes when a function falls back to per-instance checking. Programs with an expected result should run each function at two element types in both back ends. A trace of all test programs before and after each phase shows which functions changed class.

### Phase 3 as built

The impls are written in Cinder, in `std.traits`, `std.iter`, `std.option` and `std.list`. Those for iterators are made by the compiler. Direct loops and indexing keep their own code.

- **Every iterator meets `into_iterator` by a rule of the language.** One impl for all iterators would overlap every impl of `into_iterator`, in the library and in programs, because chapter 21 leaves bounds out of the overlap test. The compiler gives each iterator the impl instead, unless the program has one. A type parameter bounded by `iterator[E]` meets `into_iterator[E]` too, so phase 4 can infer that bound for a loop over a program's iterator. A borrow of such a parameter does not meet it.
- **Slices need `copy` elements.** A slice lends its elements, so it has `into_iterator[T]` only when `T` is `copy`. Phase 4 would refuse a function that loops over a slice of other elements, which works per instance today.
- **The new methods come last by name.** Without this rule, a program with its own trait that has an `into_iter` or `index_at` for a built-in type would have become ambiguous.
- **A range of a `slice_mut` read through a bound is a `slice`.** Direct indexing gives a `slice_mut`.
- **A generator is an `iterator`.** It was not before, although chapter 27 says so.

## Decisions

1. **What should a `for` loop imply?** Recommended: `into_iterator[E]`, which every iterator meets. The alternative is a compiler-only "can be looped over" relation. It would accept everything `for` accepts, but users could not write it.
2. **Should a type with only its own `next` be accepted?** Recommended: no, with help to add the impl. Written bounds already refuse it, and a direct `for` over it keeps working.
3. **What does a literal index imply?** Recommended: `index[usize]`. A type with another key works when the key's type is written.
4. **Should `copy` be inferred?** Recommended: no. Ownership stays per instance. Inferring it would make "checked once" complete, but would refuse fresh values from `index_at` and change functions that work now.
5. **What if several impls fit?** Recommended: report at the call, and name them.
6. **Can a signature require a known `output`?** Recommended: yes for inferred signatures, starting with scalars and `str`. Written syntax for it can be a separate item. Until then, other known types stay per instance.
7. **How is the element named to the user?** Recommended: "each element of `xs`" in messages, and fresh names in a printed signature.
8. **Should the remaining functions be checked at the caller's parameters (phase 2)?** Recommended: yes, and before inference.
9. **Should `len` become a trait method?** Recommended: decide separately, but soon. Many index loops use `xs.len()`, and they stay per instance without it. The rule about a type's own methods would also need an exception.

## Points to reconsider

The choice of inference still looks right for diagnostics and for checking uncalled functions. Two facts may change its priority.

- **Its reach is limited.** I traced the test programs, demos and benchmarks. About a third of the distinct results were not bounded, 72 of 212, and a loop or an index was the reported cause in 8 of them. The trace names one cause per function, and most of these programs are tests, so this is only an indication. Field reads, patterns, methods and called parameters together were far more common.
- **Phase 2 closes 537 and 539 with less work.** If those items are the main motive, phases 1 and 2 may be enough for now, and 110 can follow when the operator change is done.

"Checked once" will also mean the type check only. If ownership was meant to be included, decision 4 is the one to reconsider.

## What was verified

**By running `./bazel-bin/src/cinder` on small programs** (the build from the morning of 2026-12-30):

- The classification and the messages described under "Current behaviour", 523, 537 and 539.
- Written bounds: loops, tuple patterns, `C.output` with operators, a generic caller, and the refusal of arrays, slices, `str` and iterators.
- The internal compiler error for a borrowed `list[string]`, and the false borrow error for `C.output`.
- Per-instance results for fresh `index_at` values, `index[int32]`, an own `next`, several impls, recursion, lambdas, methods and trait defaults.
- `&int32` does not meet `add`, `numeric` or `show`.

**By reading:** chapters 4, 19, 43, 48, 63 and 70 in the relevant parts, `check_implicit_bounds.cpp`, and the parts of the checker and the ownership check that classify functions, route loops, dispatch indexing and solve calls.

**Inferred, not tested:** everything about the new signature and its cost, the effect of new standard impls on speed and coherence, checking a callee at the caller's parameters, and the phase sizes and risks. The effect of borrowing operands follows from the decision, which is not in the build I ran.

**Other problems found, which a search of `spec/todo.md` did not show:**

- `impl into_iterator[&int32] for &bag` is accepted, and a loop that uses it is an internal compiler error.
- `def mixed[T: copy](x: T, ys)` that returns `(x, ys[0])` is refused with "cannot tell the type of this expression", in the function and at the call.
- Chapter 4 describes inferred functions declared inside another function, but the compiler refuses any function declared inside another.
