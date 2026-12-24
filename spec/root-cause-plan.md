# Root causes of the open items

Status: steps 1 to 5 done, 2026-12-23; step 6 open. Newer items are analysed in [root-cause-plan-2.md](root-cause-plan-2.md).

Most open items in [todo.md](todo.md) come from six causes. The first is that a type which is unknown or not yet settled passes checks silently. The second is that stages after the checker can still refuse a program. The third is that pattern lowering handles particular cases. The other three are associated types of type parameters, the identity of generated copies, and parser context inside brackets. Fixes made one item at a time generalize one construct and leave its siblings as they were, so each fix tends to uncover more items. The proposal is to add a test grid that measures these classes, then to fix each cause in one place.

## Evidence

The analysis ran about 500 generated programs on the VM tier and read the checker, emitter and lowering. Constructs whose types were annotated or came from a literal mostly behaved well. About half of the sampled constructs failed when a later statement settled the type, and about a fifth of pattern and context combinations failed in the compiler. The grids sample the language and do not cover it. Item numbers below are as of the date above.

## Test grid

A generated test comes first. It crosses constructs with positions and type states, checks computed values, and keeps a list of known failures that may only shrink. Invalid programs in the grid must get a checker diagnostic. It changes no compiler code and gives each later step a measure of when its class is closed.

Done 2026-12-22, as `//src/test_grid:constructs_test`, `patterns_test` and `mistakes_test`. Of 2041 cells, 244 fail and are listed in `src/testdata/test_grid/known_failures.txt`, each with its todo item. The grid also found items 170 to 183. Items 170, 171, 173 and 174 belong to the open types class, 172 and 175 to the legality class, and 178 to 181 to pattern lowering. Items 176, 177, 182 and 183 are isolated. A step is complete when none of its items is left in the list.

## Open and unknown types

Items 53, 61, 68, 89, 97, 98, 102, 103, 104, 131, 142, 145, 146 and 147, and possibly 105 and 113.

`type_table::is_unknown` is true for an unknown type, a type already reported and a type still open, and `compatible_impl` accepts all three. Waiting for an open type is opt-in: patterns and method calls defer, while field access, indexing and some `for` loops do not. The unifier has no sort for numeric literals; that fact is kept in a side set.

The fix separates "already reported" from "still open", gives every construct that needs a type's shape one operation that waits and then checks or reports, and adds a numeric literal sort to the unifier. It is large and has the highest risk, because inference order affects diagnostics. The class is closed when every expression ends checking with a settled type or a reported diagnostic, enforced in one place.

Done 2026-12-22. An operation on an open type waits through one function (`checker::check_when_known`), a numeric literal has its own sort in the unifier, and a value boundary refuses a pair that no solution makes agree. An expression that ends without a type is reported by the checker as "cannot tell the type of this expression". Items 170, 171, 173 and 174 are fixed as well. The known-failure list went from 244 cells to 138, and none of the rest belongs to this step; five cells once listed under 170 fail for the reasons in items 132, 176 and 180, and fail the same way when the types are written out. `type_table::is_unknown` still answers for open and absent types together, and most of its callers were not reviewed one by one. Items 190 and 191 were found on the way.

## Legality decided after the checker

Items 42 to 51, 60, 62, 95 and 149.

The unified checker plan intended lowering to be total once the core verifies. The emitter, HIR lowering and storage lowering still have many refusal sites, and an emitter gap is reported as "the program is valid" even when it is not.

The fix classifies each site. An illegal program is reported by the checker. An unbuilt feature is reported by the checker from one list. An impossible case becomes an assertion. Items 43 to 46 and 48 also need a decision to build or forbid the feature. The work is medium sized, mostly mechanical and low risk. The class is closed when no error text comes from a stage after the checker.

Done 2026-12-23. The emitter, HIR lowering, storage lowering, the verifier and the backends no longer report anything about the user's program; what they refuse is an internal compiler error. Illegal programs have checker diagnostics, and the features that are not built are in one list, `core::unbuilt`, reported at the construct as not supported yet. The `mistakes` grid covers both kinds in every form of function, and an internal compiler error fails any cell. Items 47, 49, 50, 51, 60, 62, 149 and 172 are fixed, as are 64, 78, 82, 86, 93, 96, 116, 128, 133 and 176, found to have simple causes on the way. Items 42 to 46, 48, 95 and 175 are reported by the checker and stay open, as does pattern lowering, whose cases are now all reported as not supported yet. Two size limits are still found after the checker (item 207). Random edits of the corpus programs were used to look for remaining internal errors.

## Pattern lowering

Items 59, 124, 125, 129, 132, 133 and 148.

The emitter expands `|` into a flat list of alternatives, `let` and `while let` accept only one alternative, and storage lowering refuses tests on most values that need a drop.

The fix is one pattern compiler that turns arms into a decision tree of place tests and then binds or drops the parts, used by every position that takes a pattern. It is medium to large, with moderate risk around drops. The class is closed when the pattern grid passes on both tiers with no live blocks.

Done 2026-12-23. One set of functions builds the test, the bindings and the drops of a pattern for every position that takes one. A test that fails goes on to the next one, so each arm is compiled once, and compile time grows with the size of the source: a test program with 64 alternatives builds in about five seconds, where one with six took 36 seconds before. Items 59, 124, 125, 129, 132, 148 and 178 to 181 are fixed. An arm takes parts from its subject only after its guard holds. Item 220, found on the way, is about names for parts behind a reference; it belongs to the ownership check and needs a decision. Items 182 and 183 concern how patterns are parsed and stay open, as do items 210 and 211.

## Smaller causes

Items 76 and 110 needed a type for an associated type of a type parameter, such as `T.item`, that stays abstract in a template. It is built, and items 76, 114 and 235 are fixed. Indexing and loops work through written bounds. What is left of item 110 is to infer those bounds for a parameter with no type.

Items 84, 86, 87 and 96 keyed generated copies by source position or by the spelling of a type. They are fixed: a copy is keyed by its instance or iteration, and no two functions of a module share a name (rule F5 of the core verifier). Item 88 was not a projection problem. A signature was read in the caller's module instead of its own.

Items 140, 141 and 143 come from parser context inside brackets. The lambda flag for a `for` head can be reset inside any bracket. Telling an index from compile-time arguments should move to the checker.

## Order

1. Test grid.
2. Open and unknown types.
3. Legality decided after the checker.
4. Pattern lowering.
5. Generated copies and associated types.
6. Parser context and the isolated items, as convenient.

Items 125, 132 and 133 should wait for step 4. A further checker rewrite is not proposed.
