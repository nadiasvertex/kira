# Root causes of the newer open items

Status: approved, 2026-12-24. Step 1 is done, 2026-12-24: the grids cover the missing axes, 239 has its narrow fix, and types and functions that never end are reported. What the grids found is in items 260 to 271 and in the longer texts of 77 and 190. Step 2 is done, 2026-12-24: every `use` is resolved and checked in one place, repeated names are reported in every kind of list, and items 217, 234, 254, 255, 262, 263 and 264 are closed. Step 3 is done, 2026-12-25: one lookup answers which impl serves a type, a trait declaration and its arguments, no lookup compares trait names, and items 112, 232, 250, 265 and 272 are closed. Step 4 is done, 2026-12-25: a method's receiver mode is read from its declaration in one place, a `self` taken by value is an ordinary parameter, and items 83, 94, 219 and 269 are closed. Cause 4 is done, 2026-12-25: a trait default is registered as a method of each impl that uses it, one operation gives an inferred result type, and items 77 and 190 are closed. Each impl keeps its own copy of a default, a template over the impl's parameters, and not one template over `self` as the fix below says. Cause 2 is done, 2026-12-25: float literals stay open like integer literals, a bound's answer is unified with an argument's open type, an array literal in a generic call is typed after the other arguments, and items 237, 251, 260 and 261 are closed. By decision, a name bound to an array literal with no type is a `list`, and a later use does not change that. There is no sequence-literal sort, for that reason: an array literal is typed where it is written. Cause 6 is done, 2026-12-25: the ownership graph lists every temporary that needs a drop, and lowering emits the drops it lists. Items 209, 213, 270, 271 and 277 are closed, and 210 is closed as a rule of the language. Item 208 has other causes and stays open. The analysis was made of commit 82e0963; the change for todo 236 and 238 (commit 9dafe37) came after it.

Of the 36 open items numbered 170 and up, about half are features the checker now reports as not supported yet. They were found by step 3 and are a work list, not faults with a common cause. The remaining bugs, with some older items, come mostly from six causes: impls are chosen by trait name without the trait's arguments; float and array literals fix their type too early; imports and repeated names are checked only in some forms; trait defaults and inferred result types are missing from some kinds of method call; a consuming `self` has two types; and the drops of temporaries are worked out a second time after the core. Parser context, already step 6, is a seventh and also has more cases than its items say. Each earlier step closed what its grid measured, and new items came from combinations the grids do not cross. No new hole was found in the ownership rules. The recommendation is to extend the grids first, then fix imports and names, impl selection, consuming `self`, method instances, literals and temporaries, with step 6 done at any time.

## Method and limits

About 700 small programs were run on the VM tier with the built compiler; the LLVM tier was not run. "Reproduced" below means a program showed the behaviour. "Read" means it comes from the code. "Inferred" means it is the likely explanation and was not confirmed by a change. The programs were temporary and are not in the repository. Some of them test details the specification may not settle, and those are marked.

## Summary of causes

| Cause | Items | Size | Risk |
| --- | --- | --- | --- |
| 1. Impl selection by name | 112, 232, part of 250 | medium to large | medium |
| 2. Literals typed too early | 237, 250, 251 | medium | medium to high |
| 3. Imports and repeated names | 217, 234 | small | low |
| 4. Methods as templates | 77, 190 | medium | medium |
| 5. Consuming `self` | 83, 94, 219 | medium | medium |
| 6. Drops of temporaries | 239, probably 209, 210, 213, part of 208 | large | medium to high |
| 7. Parser context (step 6) | 140, 141, 143, 182, 230 | small to medium | low |

## Cause 1: impls are chosen by the trait's name

Items 112 and 232. The checker has no single operation that answers "which impl serves this type, this trait and these trait arguments".

Read: there are two functions named `type_has_trait`. One compares trait names and has about 20 callers; the other compares declarations and has six. Neither looks at trait arguments, nor at which instance of a generic type the impl is for. `trait_args_of_impl_for` returns the arguments of the first impl with a matching trait name. Associated types are read in one place from the impl declarations and in three others from the table `impl_assoc_types_`. The fix of todo 111 added the lookup by declaration but moved only some callers to it.

Reproduced, beyond the two items:

- With `impl tr for box[int32]` only, `box[str]` is accepted for a bound `X: tr`, and the call ends in an internal compiler error.
- A module's own trait named `drop` or `deref` leads to an internal compiler error. One named `into_iterator` makes its method consume the receiver.
- A module's own trait named `index` or `from` is used for `x[0]` or for `?`.
- Two traits named `tr` in two modules cannot both be implemented for one type: "duplicate implementation".
- With two impls of `conv[T]` for one type, only the first is found by a bound, a direct call or `from` in `?`. The result depends on their order in the source.

**Fix.** One lookup, `find_impl(type, trait declaration, arguments)`, that returns the impl and its solved parameters. Bounds, operators, `?`, indexing, drop, `deriving`, associated types and coherence all use it, and the lookup by name is removed. A standard trait is recognised by its declaration.

**Closed when** no function takes a trait name to ask about an impl, and a grid of trait identity (standard, a module's own with the same name, two modules) by number of impls and by use passes in both source orders.

**Note.** The work on todo 236 and 238 edits the indexing callers, so this should follow it.

## Cause 2: some literals fix their type before the facts are in

Items 237, 250 and 251. Step 2 gave integer literals a type that stays open until it is settled. Float and array literals did not get one, and one path replaces the open type of an integer in place of solving it.

Read: a float literal is `float64` unless its immediate context says otherwise (`check_operators.cpp`, `float_lit`), although chapters 2 and 63 describe it as open. An array literal is a list unless the expected type at that point is an array. `expected_index_key` always answers `usize`. When a bound answers a type parameter, `solve_from_bounds` can replace what an argument gave.

Reproduced:

- `let a = 6.0` followed by a call that takes a `float32` is rejected; the same program with `6` and `int64` works. `same(6.0)` as a `float32`, `pick(a, 6.0)` with a `float32` `a`, and a comparison of the two are rejected as well.
- `same([5, 6])` as an `array[int32, 2]`, `pick(a, [6])` with an array `a`, and `let a = [5, 6]` followed by a use as an array are rejected.
- Item 237 is wider than filed. It also fails with the arguments in the other order, in a method, and with `let z = 0` passed in place of the literal.

Decided, 2026-12-25: `let a = [5, 6]` is a `list` unless its type is written. A later use as an array is an error that asks for the type (chapter 6).

**Fix.** Add a float sort to the unifier, beside `number_sort`. A bound's answer is unified with the argument's open type and never replaces it. An array literal given to a generic call is checked after the other arguments, with what they, the bounds, the brackets and the expected type say of its parameter. An index literal is settled by the impl that is chosen, which cause 1 did.

Done, 2026-12-25. `literals_test` holds the cases. Places outside a call where an array literal stands beside an array are in item 285.

**Closed when** the `constructs` and `projections` grids pass with float and array subjects in every type state. The default to `float64` or to a list should then happen in one place, at the end of inference. Diagnostics may change, as in step 2.

## Cause 3: imports and repeated names are checked only in some forms

Items 217 and 234. A name that does not resolve, or that is declared twice, is reported for some forms and passes silently for others.

Read: import validation skips every path whose first part is not a root module of the session. `super` is such a part, so no relative import is resolved or checked. A misspelled root is skipped too, on the assumption that it is an external module. The check for repeated names covers types, traits, concepts, signatures and submodules, and leaves out functions and static bindings.

Reproduced:

- All forms of `use super.` tried fail: a type, a function, a module, a module with `as`, a selector list and a trait. A misspelled one gives no message.
- `use bogus.thing` compiles. With `use bogus.*`, a misspelled type in the same file is accepted too.
- Accepted without a message: two functions, two `static let`s, a function beside a type or a `static let` of its name, a function beside an import of its name, two methods in one block or in two `extend` blocks, two methods in one trait or impl, two associated types in one impl, and two type parameters of one name on a type.

**Fix.** Turn `super` into an absolute path where imports are collected, so every later stage sees one form. Report any import whose root is unknown. Send every kind of declaration list through one function that reports repeats. Item 217 has been decided; the methods and members above should follow the same rule.

**Closed when** a grid of import forms by kind of member by absolute, `super` or misspelled path passes, and one of declaration kinds by the place they repeat. If external modules are planned, they need a declared list.

## Cause 4: methods are not always treated as templates

Items 77 and 190. A generic method call works for most kinds of method and most kinds of caller, and fails for two groups.

Reproduced with a grid of owner, parameter kind and caller. Of 147 cells, 29 fail:

- **A trait default for a type that is not generic.** Every form with its own parameters fails: a type parameter, a parameter without a type, a compile-time number, and a function argument. The number gives an internal compiler error. The same defaults work when the type is generic, apart from a parameter without a type.
- **An inferred result type.** A method with an unannotated parameter has no type when called from a template through a generic block (item 190), as a static method from anywhere, or from compile-time code. One such call, a static method in a generic block called from a template, stops the compiler with a failed assertion.

Read: defaults of non-generic impls take a path of their own, `monomorphize_trait_defaults`. A default static method called as `w.make()` also ends in an internal compiler error, seen in one program.

**Fix.** Register a trait default as an ordinary method template whose block parameter is `self`, for every impl, and let the ordinary instance path name and check it. The inferred result type should come from one operation that checks the body on demand, used by all callers.

**Closed when** this grid is part of `copies_test` and passes.

## Cause 5: a consuming `self` has two types

Items 83, 94 and 219. The checker types `self` as a reference, and the core holds it by value when the method is `into_iter` of a trait spelled `into_iterator`. One allowance in the emitter covers the difference.

Reproduced: item 83 is rejected while moving `self` whole is accepted, and `self: r` is reported as not supported yet. The link between the three is read from `self_param_type`, `consuming_receivers_` and `consumed_self_`.

**Fix.** Decide the receiver mode once, from the declaration, and give `self` the matching type in the checker, core and calls. The decision on 219 supplies the rule: `self` by value takes ownership. `into_iter` becomes an ordinary case of it, and the special set and the allowance are removed.

**Closed when** `consuming_receivers_` and `consumed_self_` are gone, and the grid has a by-value receiver as a type state.

## Cause 6: the drops of temporaries are worked out after the core

Item 239, and probably 209, 210, 213 and part of 208. The typed core knows which places are temporaries. Lowering to HIR writes the plain value, and `make_references_explicit` in `src/hir/reference_check.cpp` then finds the temporaries again and tracks their moves, flags and drops itself. Storage lowering recognises the result by the shape of a block. `core/buildable.cpp` separately predicts which cases these passes cannot do.

Reproduced: item 239 is not about function values. `return tup(x).0`, where `tup` is an ordinary function, gives the same internal compiler error whenever another value that needs a drop is alive at the `return`. It fails for a tuple element or struct field of a function call, method call, `if` or `or else`. Of the 10 other positions tried, only a call argument inside a `return` fails. It works when nothing else is alive, which is why the item saw a named function work.

Read: a `return` with drops to run is given a `<return value>` local that a `let` does not have. That this is where the move is lost is inferred. That the four unsupported features share the cause is also inferred, from where they are refused.

**Fix.** Keep temporaries explicit from the core to storage, with a node that owns the value and a scope, and let the ownership graph schedule their drops as it does for locals. The second analysis and its predictions then go. This is the largest of the fixes. A narrow fix of 239 is reasonable first, since it affects ordinary programs.

**Closed when** no pass after the core decides whether a temporary is dropped, the matching entries of `core::unbuilt` are gone, and every grid also runs with a second droppable value alive.

Done, 2026-12-25. The graph names each temporary by its expression's key and not by a new node, so the core has the same nodes as before. Each item's cause was confirmed by building it without its check:

- 209, 213, 270 and 271 came from temporaries, as inferred, and are fixed.
- 277 did not. The end of a one-line body had no key, so the drops of its parameters were not found. It is fixed.
- 210 was not a gap. Taking a part out of a captured value is a move out of the closure, which the ownership checker rejects. That message now shows.
- 208 has three causes of its own, in the item. None is about temporaries.

Every grid runs its valid cells a second time beside another value that needs a drop. A value whose `drop` reads something already dropped was found on the way and is item 286.

## Cause 7: parser context

Items 140, 141, 143, 182 and 230, already in step 6. Restrictions meant for the head of a statement stay on inside brackets, and compile-time arguments are told from an index by looking at the tokens.

Reproduced: 143 also affects untyped lambdas, struct fields in the head, comprehensions and match guards. `if`, `while` and `match` heads work.

**Fix.** Any opening bracket resets the head restrictions, in one place. The parser keeps brackets after a member as neutral arguments and the checker decides. A one-line `async:` takes one statement, as other blocks do. Patterns get their own expression entry, which covers 182 and the decided 183. Item 75 is a separate matter of error recovery.

**Closed when** a grid of lambda, conditional and literal by bracket by statement head passes.

## Items that are not systemic

These have causes of their own and can be fixed singly.

- **79**: an impl method's bounds are not compared with its trait's. Wrong types and a wrong `self` are already reported, so this is one missing check.
- **177**: a function is taken for the entry point by the name `main`, without asking whether its module is the program's. A submodule's `main` is also run when the file has none.
- **218**: a missing message for a cycle.
- **130, 231, 240**: single gaps in loop heads, generic lambdas under `static if`, and narrowing.
- **92, 95, 207, 211, 212, 215**: single limits, each with a clear place.
- **Not filed yet, self-containing types**: `type a = { b: a }` passes the checker, and using it ends in an internal compiler error whose text is in fact a message for the user. This is a case step 3 missed.
- **Not filed yet, endless expansion**: `type g[T] = { v: list[g[g[T]]], n: int32 }` makes the compiler run past 100 seconds. A generic function that calls itself with `(x, 1)` ends in an internal compiler error.

Items 42 to 46, 48, 175, 200 to 206, 214 and 216 are features to build or forbid, and most are decided. Item 110 needs a larger design, and 233 has been decided.

## Why the earlier steps kept producing items

Most new items were older faults that better reporting and wider testing exposed. Few appear to be caused by the steps themselves.

**Step 3 changed how gaps are counted.** Eighteen of the 36 items are features that used to fail in a later stage and now have a message.

**The fixes were partly in one place.** Pattern lowering and the naming of copies are. Open types wait through one function, but the numeric sort covers integers only, and `is_unknown` still has about 190 uses outside tests that treat open, absent and reported types alike. No wrong program was found that is accepted because of one of these uses. A review should go by cause and not call by call. Legality has one list, but self-containing types were missed, and `core/buildable.cpp` must be kept in step with lowering by hand.

**The grids leave out some axes.** The crossings they lack match the bugs found here:

- The varying type is always an integer. Floats and array literals are absent as open values.
- Nothing else that needs a drop is alive around the construct in the position grid.
- Methods are crossed with types, but not with who owns the method or who calls it.
- No grid covers modules, imports, repeated names, or a module's own trait with a standard name.
- Only two axes vary at a time, by design, so faults that need three are not seen.

**Parallel paths remain** in impl lookup, trait defaults, `self` and temporaries. These are causes 1, 4, 5 and 6.

**Ownership rules are not one of them.** 121 invalid programs, made from 26 ways to move and 19 ways to borrow with five kinds of change, were all rejected. The rules are applied on one graph built from the core. Its one dependence on spelling is that it recognises `index` traits and `at` methods by name, which cause 1 would settle.

## Recommended order

1. **Grids and small fixes** (done). Add the missing axes, with failures listed. Fix 239 narrowly, and report self-containing types and endless expansion.
2. **Cause 3, imports and names** (done). Small and low risk. It implements the decision on 217 and prepares the one on 43 (`use` in a function).
3. **Cause 1, impl selection** (done). The decided `contains` trait for `in` (200) and bounds on associated types should come after it, so they do not add more lookups by name.
4. **Cause 5, consuming `self`** (done), together with the decision on 219.
5. **Cause 4, methods as templates.** The decision on 216, generic functions as values, should follow, since it needs the same instances.
6. **Cause 2, literals** (done). After cause 1, because an index literal depends on the chosen impl.
7. **Cause 6, temporaries** (done). Last, because it was the largest.

Step 6 of the earlier plan (cause 7, with 183) touches only the parser and a little of the checker, and can be done at any point. The other decided items (44, 45, 46, 48, 52, 115, 201, 203, 205, 214 and 233) do not depend on these causes and can be done between them.
