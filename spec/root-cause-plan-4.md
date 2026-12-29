# Root causes of the remaining open items, fourth pass

Status: 2026-12-29. The decisions are made and batches G, H, I, J, K and L are built. Follows `spec/root-cause-plan-3.md`.

When this was written, `spec/todo.md` had 52 open items. Four are batch C of plan 3, which was built after this analysis in commit `d23bd09f`, together with item 522. Of the other 48, 19 fall into eight batches, one (522) belongs with batch C, and 28 stand alone or are features. The batches are small: most hold two to four items, and most fixes are a few days or less. Three findings change priorities. A `never` value used as an operand is an internal compiler error in ordinary code, so item 504 is much wider than filed. A `mut self` method on any builtin scalar loses its writes without a message. A generic function whose template cannot be built is not checked for ownership at all, so invalid generic code is accepted. The recommended order is `never` values, patterns on borrowed values, receivers, `copy` bounds, unbuilt templates, then mutable ranges. Eight decisions are listed near the end; the one on 519 is made.

## Method and limits

About 150 small programs were run on the VM tier with a copy of the built compiler from commit 94179910. Line numbers are for that commit, so they will drift as batch C lands. The LLVM tier, the grids and the test suites were not run.

"Reproduced" means a program showed the behaviour. "Read" means it comes from the code. "Inferred" means it is likely and was not confirmed. No fix was tried, so sizes are estimates: small is a day or less, medium a few days, large a week or more.

## Summary of batches

| Batch | Items | Worst effect today | Size | Risk |
| --- | --- | --- | --- | --- |
| G. `never` as an operand | 504 | compiler error | small to medium | low |
| H. Patterns on borrowed values | 509, 510 | compiler error, lost write | small | low to medium |
| I. Receivers | 512, 517 | wrong result | medium | medium |
| J. `copy` kept apart from other bounds | 513, 514, 515 | compiler error | medium | medium |
| K. Templates that are not built | 284, 290, 500 | invalid code accepted | medium | medium |
| L. Mutable ranges and elements | 508, 421, 505, 202 | compiler error | medium | low to medium |
| M. What a bound leaves to the impl | 460, 518 | valid code refused | medium to large | medium |
| N. Code run before it is checked | 520, 519 | compiler error | small | low |

## What plan 3 left, and causes that recur

Batches A, B, D, E and F of plan 3 are built, and C was built after this analysis. Plan 3 has no batch after F. Its remaining work is its list of isolated items and features.

- **Bounds read by separate paths** (plan 3 batch B) recurs in batch J. `facts_of` answers for every bound except `copy`.
- **Places used twice** (plan 3 batch D) recurs in batch L, for targets reached through `at_mut`.
- **Receiver mode** (plan 2 cause 5) recurs in batch I. The mode is read from the declaration, and then changed for scalars.
- **Parser context** (plan 3 batches A and F) recurs in item 511.
- **Pattern lowering** (plan 1) recurs in batch H, for subjects that hold references.
- **Legality after the checker** (plan 1) has several new internal errors, in items 504, 508, 509, 510, 513 and 520. Three have the same outer form: the storage verifier rejects code that an earlier stage should have reported or built.

## Batch G: `never` as an operand

Built 2026-12-28. The text below describes the state before. Four findings differ from it:

- The fault was in four stages, not only in storage lowering. The checker refused `1 + panic("x")`, an array index and a range bound with an ordinary error. The emitter had no conversion record for many operands. The core verifier compared their types. Storage lowering then built the rest of the operation.
- Storage lowering now has one rule. An operand that does not return ends the operation around it, in the way an error does, up to the end of the statement or branch.
- A `never` operand is checked at the type its place asks for. Where nothing says a type, as for a unary operator, a cast or two `never` operands, it stays an error.
- The ownership check counted a value as moved after a call that does not return, as in `if c: take(q, stop())` followed by a use of `q`. It now ends the path there.

The grid `operands` crosses the operand positions with the kinds of `never` operand, in a function and in a task.

Item 504. Lowering has no general rule for an expression whose operand does not return.

**Cause.** Read: a `never` value passes every type boundary unchanged in the core (`conversion_kind::never`, `src/semantic/emit_expr.cpp:1172`). Storage lowering then handles it in particular places: `lower_into` (`src/hir/storage_lower.cpp:1275`), a discarded expression (`:3294`) and a returned one (`:4762`). Other operations go on as if the operand had a value. `lower_assign` (`:4526`) writes the target, which is the filed case. `emit` (`:346`) also accepts operations after the path has ended.

Reproduced, all internal compiler errors:

- `f(1, panic("x"))`, and the same with a function of the user's own that returns `never`.
- `1 + panic("x")`, `[1, panic("x")]`, `@some(panic("x"))`, a struct field, `c += panic("x")`, `*p = panic("x")`.
- Assignment to a local, a field, a list element and a `string`. The list element is refused earlier, in the emitter, with another message.

A program fails even when the function that contains the call is never called. A stub such as `def todo() -> never` used as an argument therefore stops the build. `(1, panic("x"))`, `o or else panic("e")` and `if` branches work.

**Fix.** When an operand is `never`, evaluate the operands before it, evaluate it, and end the path. The rest of the operation is not built. This belongs in one function that all operand lists, assignments and compound assignments use, not in each operation.

**Size and risk.** Small to medium, low risk. A grid of operand position by `never` source would show when it is done.

## Batch H: patterns on borrowed values

Built 2026-12-28. The text below describes the state before. These findings differ from it or add to it:

- The cause of 509 was as described. Building a sum now starts with a storage operation of its own (`begin_variant`), so the verifier no longer has to guess from a write whether a sum is being built or changed.
- The lost write to a name of a `copy` part had another cause. The ownership check already reported it for a reference held in a name. It missed `match &mut h`, because the place `*&mut h` is reduced to `h` and the reference is gone. Chapters 3 and 9 already made the write an error, so no rule was chosen.
- A name in a pattern whose own value is a reference could be given another reference without `mut`. It cannot any more.
- `match &make()` was an internal compiler error when the value needs a drop. Neither the match nor the statement owned the temporary.
- After `let ({ s, .. }, w) = x`, with `x.0` a reference, any use of `s` was rejected as a use of the moved `x`.
- `r.x = 5` through a name `r` that holds a `&mut` to a lock guard was refused unless `r` was a `var`.

The grid `subjects` crosses what holds the matched part, how the subject is reached and what the arm does with the part, for parts that need a drop and parts that do not. It checks that each part is dropped once.

Items 509 and 510. These have two causes, but both concern patterns and references, and one grid covers them: subject (owned, `&`, `&mut`, an owned value that holds a reference) by payload (plain, needs a drop) by use (read, write, skip).

**Item 509.** The item says a `return` arm and a `match` on a `&mut` local are needed. Neither is. Reproduced: `if let @some(o) = &mut h` with `o.v = 5` fails when `h` is a local and the payload has any field that needs a drop. It fails with a tuple payload, a nested `@some(@some(o))`, a field `&mut w.h`, and `+=`. Replacing the owned field, `o.s = "b".to_string()`, fails with another message. A subject held in `let r = &mut h`, or reached through `self` or a parameter, works.

Cause: `forget_replaced_sum` (`src/hir/storage_verify.cpp:798`) takes any write under a payload as the start of a new value in the sum, and marks the whole sum as empty. Its comment assumes that the sum owes no drops at that point. `require_writable` (`:758`) only checks that of the written field. That this rule is the cause is inferred: it matches every program that failed and every one that worked, but the verifier was not changed to confirm it. The generated code may already be correct.

Fix: apply the rule only when the sum itself owes nothing. For the replaced owned field, lowering should say whether a write builds a new sum or updates one, since the verifier cannot tell after the old field is dropped.

**Item 510.** `record_leftovers` (`src/core/ownership.cpp:3893`) lists the parts of an owned value that a pattern skips, so they are dropped. It goes on through a `deref` test into a value that someone else owns. Read, and it agrees with the programs. It is not limited to `for`. Reproduced: `for (a, _) in &os`, `for (_, b) in os.iter()`, and `let ({ a, .. }, s) = x` with `x: (&outer, string)`. The fix is to stop at a `deref` test.

**Found on the way, not filed.** Through a `&mut` subject, a name for a `copy` part can be assigned without `mut`, and the write is lost. Reproduced: `match &mut h: { s, n } =>:` with `n = 3` compiles and leaves `h.n` as it was. Chapter 9 says such a name is a copy and chapter 3 says it cannot change. `pattern_binding_origin` (`src/semantic/check_patterns.cpp:169`) asks whether the type is `copy` only below a `&` pattern. For a tuple pattern on an owned value, the message for the same mistake speaks of a shared `&` reference that is not there.

**Size and risk.** Small for each. Low risk for 510 and the binding rule, medium for 509 because it relaxes a verifier rule.

## Batch I: receivers

Built 2026-12-29. Three more causes were found on the way:

- A `mut self` method called through a handle, `m.lock().up()`, was not switched to `deref_mut` when the target was a builtin type or a type parameter. It was not needed while the receiver was a copy.
- A method of a tuple was not found through a handle at all.
- `make().len()` on an array never called `make`, for the same reason as item 512.

The grid `lent_receivers` crosses every scalar type with where the value is, and the methods without `self` with the ways to write the value before them.

Items 512 and 517. The call decides what to do with a receiver from its type or from the method's parameters, and drops part of what was written.

**Item 517** is wider than filed. Reproduced: in a `mut self` method on `int32`, `bool`, `char` and `float64`, both `self = n` and `self += 1` are lost, in a direct call and through a bound. `v.up()` is also accepted on a `let`. `str`, tuples, structs and sums work, and there `self = x` has to be written `*self = x`.

Cause: `lent_self_type` (`src/semantic/check_bounds.cpp:795`) gives a scalar `self` the type itself, whatever the mode, and `signature_of` then records it as `by_value` (`src/semantic/emit_expr.cpp:455`). Chapter 14 describes this: "a scalar receiver written `self` or `mut self` is passed as a copy, which reads the same". For `mut self` it does not read the same, and it contradicts the table in the same chapter.

Fix: pass a scalar by value only for `self`. A `mut self` scalar becomes `&mut`, as for other types.

**Item 512.** Reproduced: `make().z()` with `def z() -> int32` never calls `make`. The callee has no parameter for the receiver, so the value is left out. The fix is to evaluate the receiver as a statement of its own before the call. This follows from allowing such calls (item 281).

**Size and risk.** Medium together, mostly for 517, which changes a calling convention on both tiers. No trait in the standard library's scalar files was seen to use `mut self` on a scalar, but that search was brief.

## Batch J: `copy` kept apart from other bounds

Items 513, 514 and 515. Whether a type copies is stored in one set for the whole program, while every other bound is a fact with a scope.

**Cause.** Read: `add_bound_facts` puts a `copy` bound in `copy_type_params_` and returns before it reaches the scoped facts (`src/semantic/check_bounds.cpp:182`). `add_concept_facts` does the same for a category such as `numeric` (`:232`). `value_is_copy` (`:910`) reads that set, and the core receives it as a whole (`src/semantic/check.cpp:251`).

- **513.** A parameter of a block is shared by its methods, so one method's bound holds in all of them. Reproduced, and simpler than filed: `def two(self) -> T where T: copy: self.v` beside `def three(self) -> T: self.v` ends in "cannot move `string` out of a reference" when `three` is called on a `string`.
- **514.** A `copy` bound on anything but a parameter is dropped. Reproduced. With `T: copy` the same body works.
- **515.** The core holds the hidden type of a `some A`, so the ownership check sees `int32`. Reproduced, and a hidden `string` is refused in the same program.

**Fix.** Make `copy` an ordinary fact with the reach of its declaration, and record it with each core function's bounds, which already exist (`core::bound::form::copy`). The ownership check then asks per function. For 515, the core marks a local declared as `some A` as moved, unless the bound promises `copy`.

**Size and risk.** Medium. Emission, ownership and compile-time code all read the set. Some programs that relied on a neighbour's bound will be refused.

**Built 2026-12-29.** The cause was wider than read in two ways. A category's domain (`numeric`) leaked between the methods of a block in the same way, so it became a scoped fact as well. A tuple of a `some A` hiding a `string` had no drop plan unless the program named the plain tuple type, which was an internal compiler error; it is fixed here because item 515 needed it. For 515 the mark is on each value, capture and pattern name rather than on the local, since a field, an element or a payload can hold a `some A` too. `some A + copy` had to be added, as `copy` was refused there.

## Batch K: templates that are not built

Items 284, 290 and 500, with a consequence that the items do not state in full.

**The consequence.** The items say that ownership is checked in each instance and not once in the template. In fact, a template that is not built and has no instance is not checked at all, and one with only `copy` instances passes. Reproduced:

- `def leak[T](xs: &list[T]) -> &int32` with `for x in xs.iter()` in the body and `&z` of a local as its result compiles without a message. Without the loop it is rejected.
- `let a = v` and `let b = v` with `v: T` compile beside the same loop, and are accepted when the caller passes an `int32`.
- A `static n * 2` in the body has the same effect. This is a known exception in `src/core_corpus_test.cpp:70`, as is `static for` over `T.fields()`.

`checker::report_gaps` (`src/semantic/check.cpp:120`) skips a gap in a template without a message. A library author would not learn of the error until a user makes an instance with an owned type.

**Causes of the gaps.** 290 is a missing record: a free function called with a dot in a loop head records no shape for the call in the template. 284 and 500 both end with an inferred result that stays unknown. For 500, `inferred_return_of` (`src/semantic/check_type_resolution.cpp:2118`) starts one body from inside the other and gives an open result for a body in progress. `ping(n - 1)` gets that open result, and nothing joins the two. Reproduced for 500, and read. Whether 284 shares this is not confirmed.

**Fix.** Two parts:

1. Close the three gaps. For 500, functions that call each other need their results solved as one group.
2. Turn a gap in a template of the user's into an internal error, except for the listed exceptions, once the corpus has none left. Until then a note to the user would be misleading. The two `static` exceptions could be checked with the value left as a symbol, since ownership does not depend on it. That is a separate step.

Implicit generics (item 110) are checked per instance by a rule in chapter 4 and are not part of this.

**Size and risk.** 290 is small. 284 and 500 are medium. Valid programs should not change. Some invalid ones will be reported.

**Built 2026-12-29.** Some causes differed from the reading. For 290, a free function called with a dot recorded no callee anywhere in a generic body, not only in a loop head. For 284, the result was known but was not given to a body whose own parameters were still open, so it does not share the cause of 500. For 500, the results of a group are solved together, which also settles calls at other type arguments and a function that ends in a call of itself without a value.

The check for gaps is on: a template that cannot be built is an internal compiler error, or a report of the user's mistake where a type is missing, whether or not the program makes an instance of it. Turning it on showed more gaps, which are closed: `implements[T, Trait]()`, a `static` expression on a parameter, a loop over an array of symbolic length, and the result of a trait's method in an implicit generic. The `static` expression is no longer an exception. Building these templates also made the ownership check refuse valid adapters (`xs.iter().map(f)` in a generic function), because it did not tell what a value holds from what can be written through it; it now does.

Two exceptions remain beside implicit generics (todo 539): `static for` over `T.fields()`, and a generic function that uses one checked per instance, which the plan did not list. `?` between an `option` and a `result` was also an internal error, and is now reported where the return type is written.

## Batch L: mutable ranges and elements

Built 2026-12-29, with these differences. The range in a variable is not split into its two ends in the core: `range_view_by` takes the range, and lowering reads its fields. A loop over owned elements names each element in place and does not bind a borrow, so the loop variable has the element's type. Loops over arrays also had a wrong result that was not filed: `for mut y in &mut ys` wrote to a copy when the element was a struct that is not `copy`.

Items 508, 421, 505 and 202. A range index gives a view, which is a value, and an element gives a place. The write paths treat both as places reached through a `&mut`.

- **508.** `place_of` requires the result of `at_mut` to be a `&mut` (`src/semantic/emit_expr.cpp:1066`). For a range, `at_mut` holds the `view_mut` of `index_view_mut`, which returns a `slice_mut` by value. `&mut xs[a..b]` has a case for this (`:1700`) and other writes do not. Reproduced also for `&mut xs[0..2][0]`, `xs[0..2][0].n = 4` and `+=`.
- **508, arrays.** The checker types a range of an array as a `slice` without asking how it is used (`src/semantic/check_reasoning.cpp:2302`), so a write is refused. Reproduced, with `&mut ys[0..2]` alone working.
- **421.** `&mut xs[1..3]` builds the view, borrows it as a temporary, and reads it back through the borrow. Reproduced with `CINDER_CORE_VERIFY=1`: rule A2.
- **505.** `fix_target` (`src/semantic/emit_stmt.cpp:434`) evaluates the right side first and holds it while `at_mut` is called. Reproduced for `ps[0] += ps[1]` on a `list[string]`. Arrays and tuples work.
- **202.** A different cause in the same code: lowering takes the two ends of a range from its written form (`check_reasoning.cpp:2301`). `"hello"[(1..3)]`, with only parentheses added, is refused too.

**Fix.** One function answers what an index gives for a use: an element place, or a view of the right mutability as a temporary. Reads, writes, `&mut` and arguments all use it. A `&mut` of a fresh view, passed where the view is wanted, passes the view. For 505, a compound operator that is a method becomes a read through `at_ref`, the call, and then an ordinary store through `at_mut`, with the index evaluated once. For 202, the range is held in a local and its ends are read as fields.

**Size and risk.** Medium in all. Low to medium risk.

## Batch M: what a call through a bound leaves to the impl

Items 460 and 518. Both need an answer that exists only in each instance, and the record of a call through a bound has no place for it. Both are refused with clear messages, so this is missing function and not a fault.

- **460.** Reported by `reject_open_trait_defaults` (`src/semantic/check_decls.cpp:320`). The call could record "the trait's default for parameter i", and each instance would fill it in when it names its impl.
- **518.** Reported in `src/semantic/check_calls.cpp:1610`. The result would act as an unnamed associated type of the trait. Reproduced beyond the item: a trait cannot declare such a method without a default. `def n(self) -> some show` in a trait gives "could not infer a concrete return type for `n`" even when nothing calls it.

**Size and risk.** 460 is medium and can use the existing deferral to instances. 518 is medium to large. They share a mechanism in part and can be done separately.

## Batch N: code run before it is checked

Items 520 and 519. Compile-time code runs while the checker is still working, so it can meet code or signatures that no pass has read.

- **520.** Reproduced, and not limited to a lambda in a static: `static let n = ap(s => eat(s) + eat(s))` fails in the same way. A function with this mistake is reported correctly. In `check_comptime_vm.cpp:204` an internal failure is held until later checks have run, and a closure in the initializer does not get this treatment. The fix is to hold it too, or to run the ownership check on a function's core before the VM runs it. The second is cleaner, and would cover any later case. Small for the first.
- **519.** Impl headers are read before functions have signatures. Reproduced: a static whose value comes from a call, `extend b[k]` with `static let k = n()`, is refused as well. Decision 7 settles that such a header is allowed, which makes this medium in size.

## Item given to batch C

**522** has the cause of item 285. An array literal behind `&` is typed without the type wanted through the reference. Reproduced: `f(&[9, 1])` with `row: &array[int32, 2]`. It was fixed with batch C.

## Isolated items

These have causes of their own.

**Worth doing early, small:**

- **516**: the item is out of date for signatures and `let`, which now give "cannot tell the type of this expression". That message blames the compiler. `type q = { a: option[some show] }` is still accepted. `resolve_existential_type` (`src/semantic/check_bounds.cpp:1945`) reports only when the context is not quiet. See decision 5.
- **511**: a quote is given the kind of the statement the parser reads from it (`src/parser/parser.cpp:5944`), and `~` begins a splice statement (`:3077`). Reproduced: `` `~e` `` and `` `(~e)` `` are statements too, so no quote may begin with a splice. The fix is to try an expression first, and use a statement only when tokens are left.
- **211**: `static if` and splices add statements one at a time (`src/semantic/emit_static.cpp:309`, `emit_stmt.cpp:943`), and a pattern `let` needs the rest of the block. It fails only when more statements follow the `static if`. As the last statement it works. Reproduced. Both should call the function that builds a block's list.
- **267**: a `static def`'s instance is checked by walking a copy (`walks_instance`, `src/semantic/check_generic_calls.cpp:2278`), and an ordinary function's is substituted from its template. Reproduced: an ordinary `def` with the same body works at compile time, and in a `static def` even a type in the arm not taken is checked. Why the condition is not decided in the walk was not found.
- **231**: reproduced. The ownership graph joins the copies of both arms.
- **363**: an impl in the library. Already decided.
- **380**: `predicate_narrowing` (`check_bounds.cpp:1496`) accepts only a builtin scalar. Reproduced for a struct, `string` and `list[int32]`.
- **521**: `src/comptime_vm/values.cpp:382` has no form for a view. Reproduced. A view passed inside compile-time code works, so only the final value needs a form. It extends the reference form built for 462.

**Larger or less urgent:**

- **507**: the invariant check misses five kinds of borrow, all listed in chapter 34. One of the five could not be made in a program: a `&mut` of a part of a temporary, kept in a name, is refused by the ownership check. Medium.
- **303**: reproduced. Filling the list in place removes the limit. Medium.
- **296**: reproduced for a private trait's method. Medium, because standard library calls and replayed calls need to be told apart.
- **502**: reproduced for `bind`. The result type of the lambda is known only after another argument. It is close to batch C and should be tried again when that lands.
- **207, 305**: as in plan 3. Not run again.
- **110**: a design task.
- **13**: can be closed. It was never reproduced, and it refers to an item that no longer exists.

## Features that are not built

- **Tasks**: 42 (waiting in a part that may not run), 95 (`result[T, never]`), 48 (async generators and contracts), and the second part of 208 (a task result that holds an owned array). All are reported clearly. 42 and 95 were run. 42 is the one that ordinary programs meet, and plan 3's fix stands.
- **Loops over owned elements**: the first part of 208. Reproduced for an array, a borrowed array and a slice of a `list[string]`. The last is common, so this part is worth raising in priority. The loop should bind a borrow of each element, as a loop over a `list` does. Built with batch L.
- **Other language features**: 2, 206, 323.
- **Numbers and platform**: 5, 10.
- **Library and tools**: 1, 3, 4.

## Decisions needed

1. **517**: is a scalar `mut self` a borrow, as for other types? Decided 2026-12-28: a `mut self` of a scalar type is a borrow, as for other types. The sentence in chapter 14 is removed, the method writes `*self = n`, and the call on a `let` is refused.
2. **512**: is the value before a method without `self` evaluated? Decided 2026-12-28: the value before a method without `self` is evaluated and then dropped.
3. **514**: what does `where option[T]: copy` mean? Decided 2026-12-28: `where option[T]: copy` on a sum or a range means that the parts it depends on are `copy`. For a type that never copies, such as a tuple, it is an error at the bound.
4. **515**: does a `some A` value move when the hidden type is `copy`? Decided 2026-12-28: a `some A` value moves, unless the bound promises `copy`.
5. **516**: may `some` stand inside brackets? Decided 2026-12-28: `some` may not stand inside brackets. It is reported everywhere with the message that `(some show, int32)` gets.
6. **518**: may a trait's method return `some`? Decided 2026-12-28: a trait's method may not return `some` for now. It is reported at the declaration, and the message names an associated type as the alternative.
7. **519**: may a header call a function? Decided 2026-12-28: a header may call a function, so that types may use compile-time calls everywhere. Headers that need no call are read first, then the others. A call that needs an impl from a header not yet read is an error, so the order in a file does not change the result.
8. **504**: is a `never` value accepted wherever a value is? `if panic("x"):` and `c and panic("x")` are refused today with "expected `bool`". Decided 2026-12-28: `never` is accepted as a condition and as an operand. A unary operator on it stays an error. Built with batch G.

## Recommended order

Compiler errors in ordinary code and wrong results come first. Batches G and H are mostly in `src/hir` and `src/core`, away from the checker.

1. **Batch G** (504). Built 2026-12-28.
2. **Batch H** (509, 510), then the rule for names of `copy` parts. Built 2026-12-28.
3. **Batch I** (517, 512). Built 2026-12-29.
4. **Batch J** (513, 514, 515). Built 2026-12-29.
5. **Batch K** (290, then 500 and 284, then the check for gaps). It accepts invalid code, and its last step guards against later gaps. Built 2026-12-29.
6. **Batch L** (508 and 421, then 505, then 202), together with loops over owned elements from 208. Built 2026-12-29.
7. **Small items**: 520 from batch N, then 516, 511, 211, 267, 231, 363, 380, 521. Close 13. Item 519 is now to be built, as decision 7 describes.
8. **Item 42**, then 303, 296 and 507.
9. **Batch M**: 460, and 518 if it is to be built.
10. Other features as wanted.

The grids need four new axes, matching what was found: a `never` operand in every operand position (added with batch G); a pattern subject that is `&mut` or holds a reference, with a write (added with batch H); a scalar as the owner of a `mut self` method (added with batch I); and an invalid body beside each construct that can leave a template unbuilt.
