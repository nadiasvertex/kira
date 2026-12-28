# Root causes of the remaining open items

Status: proposal, 2026-12-27. Follows [root-cause-plan-2.md](root-cause-plan-2.md).

23 of the 56 open items fall into six batches, each with a cause found in the code. The largest are the reading of arguments in brackets, bounds that count only for a type parameter, and values whose type is decided before the code beside them is looked at. The other three are smaller: places that must be used twice, static values, and parser context at the head of a statement. The remaining items are single faults or features that are not built. Two causes from the earlier plans recur: parser context, which was never done, and types decided too early, which is done for most constructs but not all. One item, 503, describes the behaviour chapter 14 specifies and can be closed. The recommended order is the small batches first, then brackets, then bounds, then late types. Seven language decisions are listed near the end.

## Method and limits

About 160 small programs and the 25 programs in `src/testdata/known_gaps/` were run on the VM tier with `./bazel-bin/src/cinder`. Every known-gap program still fails with the message it records. The binary was rebuilt by another session during the work, and commit 146c077 landed near the end, so a line number may be off by a few. The LLVM tier, the core verifier and the test grids were not run.

"Reproduced" means a program showed the behaviour. "Read" means it comes from the code. "Inferred" means it is likely and was not confirmed by a change. No fix was tried, so all sizes are estimates: small is a day or less of ordinary work, medium a few days, large a week or more. 

## Summary of batches

| Batch | Items | Size | Risk |
| --- | --- | --- | --- |
| A. Arguments in brackets | 140, 141, 268, 293, 501 | medium | low to medium |
| B. Bounds on types that are not parameters | 275, 281, 282, 324 | medium to large | medium |
| C. Types decided before what is beside them | 256, 257, 285, 294 | medium | medium to high |
| D. Places used twice | 212, part of 208 | small to medium | low to medium |
| E. Static values | 92, 461, 462; and 204, 215, 218 | medium, in two halves | low to medium |
| F. Statement heads | 130, 143, 230 | small | low |

## Causes from the earlier plans

- **Parser context** (plan 1 step 6, plan 2 cause 7) recurs because it was not done. It is batches A and F.
- **Open and unknown types** (plan 1) and **literals typed too early** (plan 2 cause 2) recur in batch C. The waiting operation exists; some callers do not use it.
- **Impl selection by name** (plan 2 cause 1) does not recur. Batch B is a neighbour of it: impls now have one lookup, and what a bound promises is read by separate paths.
- **Legality after the checker** (plan 1) is closed as intended. Many of the remaining items are entries of its list, `core::unbuilt`. One internal compiler error was found, described under item 278.
- **Pattern lowering, trait defaults, consuming `self` and drops of temporaries** do not recur. Item 208 has other causes, as plan 2 says.

## Batch A: arguments in brackets

Built 2026-12-27, all five items. The text below describes the state before.

Items 140, 141, 268, 293 and 501. The parser decides whether brackets hold types or values, and it cannot know.

**Cause.** Read: there are two forms, chosen by what stands before the bracket.

- After a member name and before a call, the parser reads only types into `field_expr::generic_args` (`src/parser/parser.cpp:4190`), unless the first token is a number.
- After any other name it reads only expressions into an `index_expr` or a bracketed `call_expr` (`parser.cpp:4221`). The checker turns an expression back into a type in `checker::expr_as_named_type` (`src/semantic/check_instances.cpp:268`), which knows names and names with brackets, and nothing else.
- `checker::explicit_type_argument` (`check_instances.cpp:221`) resolves the result without the parameter it is for, so a constructor parameter has no expected arity.

Reproduced: each form accepts what the other refuses. `p.take[(int32, int32)](...)`, `p.take[&int32](...)` and `p.take[fn(int32) -> int32](...)` work on a method. The same types on a function fail, two of them with parse errors. `h.fs[i + 0](1)` is a parse error, and `p.take[8]()` is refused.

Also reproduced and not in the list: `f[array[int32, 2]](...)` is a parse error, and `g[option](3)` for `g[F[_]: mk]` gives a result of type `option` in place of `option[int32]`. The second is likely the missing arity of item 501.

**Fix.** Use one neutral node for bracket arguments, produced the same way after every name. Each argument keeps what was written: a type form if only a type can be spelled that way, otherwise an expression. The checker decides once, from what the name before the bracket means: an index for a value or a field, and compile-time arguments for a function, method, type or trait. Each argument is then read against its declared parameter, which says type, value or constructor, through the function that already does this for types (`checker::resolve_type_args`). `expr_as_named_type`, the message about fields and the message about methods go away.

**Size and risk.** Medium. The parser, the tree copier and about 40 uses of the explicit-argument functions in the checker change. Risk is mostly in diagnostics. A bracket grid of argument form by kind of name would show when it is done.

**Related.** Item 253 has the same origin but its own fix. The parser marks `[T: measured]` as a value parameter, and `settle_bounded_params` (`src/semantic/check.cpp:817`) clears the mark once names are known. Reproduced: `where T: measured` works in the same program and `[T: measured]` does not, for a function and for a type. That the pass misses the bodies of parameterized modules is inferred.

## Batch B: bounds on types that are not parameters

Built 2026-12-28, all four items. The text below describes the state before. Follow-ups are items 512 to 518.

Items 275, 281, 282 and 324. What a bound promises is stored as facts about a type parameter. Other types that have a promise are dropped, or handled by code of their own.

**Cause.** Read, with one place for each item:

- **275.** `record_declared_facts` keeps a `where` bound only if its subject is a type parameter (the `rigid` test, `src/semantic/check_bounds.cpp:297` and `:340`). A bound on `g`, `b[T]` or `(T, T)` is dropped without a message.
- **282.** `check_trait_decl` records the trait's own promise about `self` (`src/semantic/check_decls.cpp:2023`). A higher-kinded trait is about its parameter `F`, which gets no fact.
- **324.** `satisfies_trait` reads facts only for a type parameter (`check_bounds.cpp:2139`). An existential has a separate path for method calls (`src/semantic/check_ufcs.cpp:808`) and none for bounds.
- **281.** `find_bound_callee` skips a method without `self` when it is called on a value (`check_bounds.cpp:3223`). The lookup on a known type does not skip it.

Reproduced, beyond the items:

- `where b[T]: tr`, `where (T, T): eq` and `where option[T]: eq` do not help the body.
- On a `some sb` where `sb requires sa`, a method of `sa` is not found.
- `m.eq(&m)` on a `some eq` expects a `&int64`, which names the hidden type. A `some show` cannot be interpolated.
- A method of a `some show1` that returns `int32` gives `some show1` when the hidden type is also `int32`. The check at `check_ufcs.cpp:672` compares types and cannot tell the two apart.
- `x.zzz()` with `T: zeroed` fails and works on a known type, so item 281 is not limited to a trait's own bodies.

**Fix.** One operation, `facts_of(type)`, answers for every type: facts recorded for a parameter, a projection, a constructor parameter, a known type with a `where` bound, and an existential, whose facts are its bound and what that requires. Bound checks, method calls, operators and formatting ask it before they ask for an impl. A call on an existential then becomes an ordinary call through a bound, with `self` standing for the existential, and its separate path is removed. Each instance names the impl as it does now.

A bound on a known type needs one rule: the bound comes first in the body, and the call site checks it. The specification should say so.

**Size and risk.** Medium to large. The existential part touches emission, because an existential has a hidden type that instances of a parameter do not. It can be done after the other three. Some programs that were wrongly accepted or refused will change.

**Later work it helps.** Item 110 needs bounds on projections and on elements, which this makes regular, but it also needs a larger signature. Item 380 is related and separate: `predicate_narrowing` (`check_bounds.cpp:1466`) accepts only a builtin scalar as the other type.

## Batch C: types decided before what is beside them

Built 2026-12-28: items 256, 257, 285 and 294, and item 522, which had the cause of 285. The text below describes the state before. Follow-ups are items 523 and 524. Three findings differ from the text:

- **256.** Waiting was not enough. Open arguments were also matched against types that held a hole or the callee's own value parameter, and a parameter that only a bound reads off an argument did not wait.
- **285.** Call arguments keep an order of their own, because a lambda argument has to come after the others. `or else` was left as it is (item 524). An array literal for an unannotated parameter needed a wait with `list` as its default. The wait ends with the statement, so a later use still never makes a literal an array.
- **294.** The receiver did wait. The call's result and arguments were not tied to it, so the default applied when they were compared.

Items 256, 285 and 294. The checker has an operation that waits for a type, `check_when_known`. Three kinds of construct do not use it, or fix a literal's type before they reach the part that would settle it.

**Cause.**

- **256.** Read: `solve_from_argument_types` asks for the shape of an argument whose parameter has structure (`check_instances.cpp:727`). If the shape is still open, the parameter is reported as unsolved (`:664`). Method calls, `?`, `for`, `as` and indexing wait instead. Reproduced: the item is wider than filed. It is not about slices. `take(&p)` for `def take[T](x: &bx[T])` fails when `p` comes from a pattern on a value settled later.
- **285.** Read: call arguments that hold an array literal are checked after the others (`src/semantic/check_calls.cpp:331`). Comparisons (`check_operators.cpp:840`), branches (`join_branch_type`, `check_expr.cpp:976`) and elements are checked in source order, and the first one decides. Reproduced: `if c: a else: [1, 2]` fails in both orders, and so does `a in [[5, 6]]`. `o or else [1, 2]` works.
- **294.** Reproduced: a literal receiver becomes `int32` as soon as a method is called on it. `let e: int64 = 3.add(4)`, `3.add(b)` with an `int64` `b`, and `let a = 3` followed by `a.add(4)` all fail. The cause is inferred: finding the method asks for the receiver's type, which applies the default.

**Fix.** Two general changes.

1. A call to a generic function waits, through the operation the other constructs use, when an argument's shape is open. Its result is a variable until then.
2. One function types a group of expressions that must have one type: operands of a comparison, branches, elements, and the fallback of `or else`. It checks the parts with a type of their own first and gives that type to the literals. Call arguments already follow this order and would share it.

For item 294, a method call on an open number waits like a call on any other open type, and offers the wanted result and the other arguments to the solver before the default applies.

**Size and risk.** Medium in code, medium to high in risk. Order of inference affects messages, as in the two earlier steps on literals. The six grid cells of item 256 and the `literals_test` grid measure it.

**Not in this batch.** Item 257 looks similar and has a small cause of its own. A function with unannotated parameters is first checked as a trial. When the trial ends, `flush_leaf_values` (`src/semantic/check_generic_calls.cpp:2237`) checks integer literals against the default type. It skips a trial's literals when they are a type parameter and not when they are an integer. Reproduced: a function that is never called gets the error, and `y == (3000000000, 1)` fails in the same way. The fix is to leave such literals to the instances.

## Batch D: places used twice

Built 2026-12-27: item 212, the element write of item 208, and the compound write through `index_set`. The other two parts of 208 stay open. Follow-ups are items 504, 505, 507 and 508. The check where a borrow of a part ends was built the same day; 507 lists the borrows it leaves out.

Item 212, the element write of item 208, and an entry of the unbuilt list with no todo item. Some writes need to name the target more than once: to check an invariant after the write, to drop the old value, or to read before writing.

**Cause.** Read:

- **212.** `clone_place` refuses any place with an element or a temporary root (`src/semantic/emit_contract.cpp:208`).
- **208, element write.** `visit_assign` refuses an element that needs a drop (`src/core/buildable.cpp:468`), because its index may be computed.
- **`compound_index_set`.** `v[i] op= x` through an `index_set` impl is refused (`src/semantic/emit_stmt.cpp:369`).

A function that solves this exists. `bind_impure_parts` (`emit_stmt.cpp:304`) gives the root and each computed index a name, so the place can be copied. Only compound assignment uses it.

Reproduced: `ys[1].x = [4, 5]` is refused as well, so 208 covers fields of elements. `*r = [7]` with `let r = &mut ys[1]` works, which shows that the drop itself can be built.

**Fix.** Every write that names its target twice first makes the place stable with that function. The ownership graph then lists the drop of an old element as it does for a field.

**Size and risk.** Small for 212 and the compound write. Medium for 208, because the ownership graph changes. The live-block checks in the corpus cover the risk.

The other two parts of 208, loops over such arrays and task results that hold one, have separate causes and stay open.

## Batch E: static values

Built 2026-12-28, all six items. The text below describes the state before. Follow-ups are items 519 to 522.

Items 92, 461 and 462 concern what a global can hold. Items 204, 215 and 218 concern where a static's value can be asked for. The halves are independent.

**What a global can hold.** Read: a compile-time value becomes a tree (`reified_value`), and a second test decides whether that tree may be stored as a global (`plain`, in `checker::record_static_read`, `src/semantic/check_scopes.cpp:1229`). An owned `string` is refused there because it is made by a call. A lambda is refused because a global has no place for its body, and a reference because the tree has no form for it. A static that is refused is built again at each read, so a borrow of it is a borrow of a temporary.

The fix is to let the tree hold every kind of part: text owned by the global, a named function made from a lambda without captures, and a reference to a second global. All reads by borrow then use the global. Reproduced: a struct with a reference field fails like item 462. Medium size, low to medium risk. A global's `string` must never be freed, and the existing rule that an owned read builds a new value still holds.

**Where a value can be asked for.** Read: `value_poly` and `value_arg_problem_of` (`src/semantic/check_type_resolution.cpp:321`) read names and arithmetic in a type and never ask for a static's value. A `static` expression is typed (`check_expr.cpp:3156`) and has no emission (`src/semantic/emit_expr.cpp:2208`). Reproduced: `array[int32, k]`, `f[k]()` and `b[k + 1]` fail with one message.

The fix is one request, "evaluate this now", used by types, brackets and `static` expressions. It keeps a list of the statics being evaluated, so a cycle can be reported with the names in it, which is item 218. This matters more once types can depend on statics. Medium size, low to medium risk.

## Batch F: statement heads

Items 130, 143 and 230, all from plan 2 cause 7 or next to it.

- **143.** The flag that forbids lambdas in a head stays set inside brackets. It is saved and restored by hand in seven places (`parser.cpp:3029`, `:3039`, `:3328`, `:5374`, `:5591`, `:5612`, `:5618`) and no bracket resets it. Reproduced for a match guard as well. The fix is to reset it at every opening bracket, in one place.
- **230.** `parse_async_expr` (`parser.cpp:5696`) reads statements until a closing token. It should take one statement, as other one-line blocks do.
- **130.** `parse_for_vars` (`parser.cpp:6760`) returns a list, and `check_loop_head_patterns` splits an element with code of its own (`src/semantic/check_patterns.cpp:27`). If the parser made one tuple pattern from several names, the ordinary pattern code would handle references.

Small size, low risk. The causes are three, but they are in one file and one grid can cover them.

## Isolated items

These have causes of their own. Where two looked alike and were not, that is noted.

- **95**: a task's type keeps only `T` and `never`, so `task_result_of` (`src/hir/lower_core_task.cpp:91`) cannot tell the two bodies apart. Small to medium.
- **202**: a missing form of indexing in lowering. Small to medium.
- **207**: one location for the bytecode limits, and the frame limit for functions that are not reached. Small.
- **211**: statements spliced from a `static if` are added one at a time, so a pattern has no rest of the block to cover. Small to medium.
- **231**: the ownership graph counts a generic lambda's copies across both arms. Small. Reproduced.
- **267**: the call in the arm not taken still gets a copy, for a `static def` only. The cause was not found. Items 211, 231, 267 and 380 all mention `static if` and share no mechanism.
- **257**: see batch C. Small.
- **278**: an impl for a function type is looked up only if it comes from the standard library (`src/semantic/check_methods.cpp:1473` and `:2554`). Reproduced: calling the method through a bound, `x.eat(6)` with `T: eats`, ends in an internal compiler error. Small, and worth doing early.
- **284, 290, 500**: templates that are not built in the core. 290 is a missing record for a dotted call in a loop head. 284 and 500 both leave an inferred result type unknown and may share a cause, which was not confirmed. The generic example in 500 now runs. The failing case is a pair with written parameter types, where one function has no base case.
- **296**: naming a private function as a value is now an error, since commit 146c077. `use lib.f` still gives no error, and a private trait's method can still be called with a dot. Small.
- **298**: a wrong message. Small.
- **302**: `check_assignment` looks only at the root's type (`src/semantic/check_stmt.cpp:223`). The ownership check decides the same question correctly for every other write (`src/core/ownership.cpp:2345`) and leaves assignments out. Moving assignments there removes a duplicate rule. Reproduced: `h.p.n = 5` through a `&mut` field fails too, so the item is wider than an index. Small to medium, and worth doing early.
- **303**: a large literal goes through a frame-sized array. Filling the list in place also removes the limit. Medium.
- **305**: a function summary has two parts for an argument and cannot say which level a borrow is stored at (`src/semantic/ownership_cfg.h:439`). The present rule is safe and refuses some valid programs. Medium to large for a small gain.
- **363**: no `contains` impl accepts the other text type. Small in the library, after a decision.
- **421**: a verifier rule for a view behind `&mut`. The program runs correctly. The verifier was not run. Small.
- **460**: a default that depends on `self` has to be given in each instance. Medium.
- **502**: the wanted type of a lambda's result is known only after another argument. Reproduced only for `bind`; simpler nested calls work. Medium.
- **253**: see batch A. Small.

## Items to close or correct

- **503** can be closed. Chapter 14 says that every tuple moves, whatever it contains, and `(int32, int32)` does not satisfy `copy` either. It stays open only if the rule is to change.
- **13** was not reproduced earlier, and it refers to an item 36 that no longer exists.
- **110** is a design task and not a fault.

## Features that are not built

- Language: 2 (`with` blocks), 42 (waiting in a part that may not run), 48 (async generators, contracts on `async def`), 206 (inline assembly), 323 (an impl for every constructor), the two remaining parts of 208.
- Numbers and platform: 5 (`float128`), 10 (a check on Linux x86-64, untested).
- Library and tools: 1 (locale casing, normalization, graphemes), 3 and 4 (stored syntax trees and bytecode).

Item 42 is the one an ordinary program meets most. The checker names each case in one place (`src/core/buildable.cpp:290`), and the fix is to rewrite `and`, `or`, `elif` and guards into nested branches before lowering when a part waits. Medium.

## Decisions needed

All seven were decided on 2026-12-27 as recommended. The decisions are recorded on the items in `spec/todo.md`.

1. **281**: may a method without `self` be called on a value? It works for a known type and not for a parameter. The recommendation is to allow it for both, as the known-gap program expects.
2. **275**: does a `where` bound on a known type win over the impls in the body? Recommended: yes, with the check at the call.
3. **324**: does `some A` promise the traits that `A` requires? Recommended: yes, and nothing about the hidden type.
4. **285**: does an array literal take its type from another branch, operand or element, in either order? Recommended: yes. It does not affect the decision that `let a = [5, 6]` is a `list`.
5. **215**: which values may stand in a type: names of statics only, or any call that can run at compile time? Recommended: both, since one request serves them.
6. **363**: may `in` look for a `str` among `string` values and the reverse? Recommended: yes, as `==` does.
7. **503**: keep the rule that tuples always move? Recommended: yes.

## Recommended order

1. **Small faults**: 278 (it can stop the compiler), 302, 257, 298, 296, 253. Close 503 and correct 13 and 500.
2. **Batch F**, with a grid of heads by bracket contents.
3. **Batch D**, first 212 and the compound write, then the element write.
4. **Batch A**, after F, since both change the parser. It should come before B and before the first use of statics in types, because both read brackets.
5. **Batch B**: 275, 281 and 282 first, then existentials.
6. **Batch E**: values in types (204, 215, 218), then what a global can hold.
7. **Batch C**, last of the batches because its risk is highest and it gains from settled brackets and bounds. If the text of item 256 is met often in practice, its half can be done earlier.
8. **Item 42**, then the other features as wanted.

The grids need three new axes, matching what this analysis found: the form of a bracket argument, the kind of type a bound is on (parameter, known type, constructor, existential), and the order of a literal and the value beside it.
