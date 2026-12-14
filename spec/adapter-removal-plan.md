# Adapter removal plan (phase 13)

Status: done, 2026-12-14. S0 to S6 done (S1 and S2 on 2026-12-02, S3a on 2026-12-03, S3b on 2026-12-03, S4 on 2026-12-04, S5 and S6 on 2026-12-06). S7 done on 2026-12-06 except for one class of implicit generics, which S10 closes. S8 done on 2026-12-07. S9 done on 2026-12-09. S10 done on 2026-12-14, which builds the implicit generics S7 left open. Follows phase 12 of [unified-checker-plan.md](unified-checker-plan.md), which records the phase's results under "Phase 13 results".

Phase 13 removes the adapter, `checked_types` and the lowering view. The checker will settle
each function and emit its core itself, inside its own lifetime, so compile-time code and the
final program read core built by one path. The core keeps no holes. The checker's per-node
decision maps stay as its private working state, and no later stage reads them. The work is
eleven stages. S0 adds a core printer and snapshot to show that each later stage leaves the core
as it was. S1 moves every reader after the checker onto a small facts struct and the core.
S2 gives the core its own drop keys. S3 moves emission into the checker and deletes
`checked_types` and the lowering view. S4 records conversions where they are decided. S5
makes one place function. S6 records task types and format helpers. S7 builds the generic
templates. S8 adds bounds and exhaustiveness to the verifier. S9 cleans up. S10 infers bounds for implicit generics, so their templates build. Each stage leaves
the tree green and deletes what it replaces. Together they close every Remaining-table debt
that depends on the redesign. Five debts that do not depend on it stay open. The recommended
first stage is S0. The main risks are drift between compile-time and run-time emission,
stale references while the emitter reads live checker state, and library code that the
newly built templates reject.

## Current state

The checker hands a session-wide bundle of AST-keyed tables to an adapter, and compile-time
code reads a second copy of them. Three facts shape this phase.

- **Size.** The adapter (`src/semantic/emit_*.cpp` since S3a) is about 9,700 lines. The lowering view
  (`src/semantic/check_lowering_view.cpp`) is about 1,500. Outside the checker and the
  adapter, about 35 source files and 15 tests take `checked_types`. Most of them read only the
  type table, shapes, drop plans and the ownership type classes.
- **Two settle paths.** `take_checked_types` settles every recorded type once, at the end of
  the session. The lowering view settles the records of one function at a time
  (`prepare_for_lowering`, `project_subtree`) for compile-time code, and it refuses a function
  whose types are still open. Both do the same job. `CINDER_COMPTIME_VERIFY` exists to catch
  the two disagreeing.
- **When a function's records are final.** A function's leaves can be pinned by another
  function in the same file, so the per-file `flush_deferred` is the earliest normal point at
  which they are final. Compile-time code finalizes a function earlier, on demand, by
  defaulting its leaves (`default_leaves_of`). Templates are final once checked. An instance
  is made by copying its template's records onto an AST clone and replaying the decisions
  that depended on a type parameter (`instance_substitution.cpp`). Some of those decisions
  have no template form: the formatting of an unbounded `T`, a `static if` or `static for` on
  `T`, an implicit generic's parameters, and `deref` steps through `T`.

`core_corpus_test` builds 2,601 of 2,707 functions. Every concrete function builds. 333 of 439
templates build. The 106 that do not are listed by cause under S7.

## Design

### Options

The checker can produce settled types for the core in two ways.

- **A core with holes, filled later.** The checker builds core nodes while it infers. A node
  may hold an inference variable or a pending decision. A pass after checking fills them.
- **Settle each function, then emit.** The checker records its decisions as it does now. When
  a function's records are final, it settles them and builds that function's core in one
  step. The core never holds a hole.

### Chosen design: settle each function, then emit

The checker settles each function and then emits its core. The reasons follow.

- **Compile-time code needs a settled function in the middle of checking.** The holes design
  would still need a per-function settle for that, and the later fill pass would come on top
  of it. Settle-then-emit has one path for both.
- **Deferred decisions are tied to the checker.** A replayed call reruns the callee finders on
  the instance's types, with the AST arguments in hand. A hole that stands for such a
  decision would carry the same AST context into the core, which is what this phase removes.
- **Instances need the checker.** Several per-instance decisions have no template form (see
  above), so building an instance by substituting the template's core would still need the
  checker's replay. That would be a second substitution engine beside
  `instance_substitution.cpp`.
- **The verifier stays strict.** Rule T1 (every type is settled) holds for every emitted
  function. A holes design needs a hole-tolerant mode during the transition.
- **It can be staged.** The emitter is the adapter's construct code, moved and pointed at live
  checker state. Each step can be checked against the core snapshot. Rewriting inference to
  return core nodes would mean rewriting the checker, which was just unified in phases 5 and
  6, and it cannot be done in green steps of a reasonable size.

The holes design would remove the decision maps entirely. That benefit is real, but it is not
needed to meet this phase's goal, and it can be revisited later (see Open questions).

### How emission works

The checker owns the core program it is building, and each function is emitted at a defined
point.

- **Run-time code.** At the end of the session, after the last `flush_deferred`,
  `finish_open_results(last)` and `check_replayed_template_args`, the checker emits every
  function not yet emitted, in today's module order: ordinary functions, templates, instances,
  trait-default copies, item-splice and `deriving` impls, functor members and statics.
- **Compile-time code.** `comptime_program` asks the checker for a function. The checker
  prepares it as `prepare_for_lowering` does today (checks it early if needed and defaults
  its leaves) and emits it in compile-time mode. Each function is emitted once per mode and
  cached. A compile-time expression is emitted for its run and not cached.
- **Settling.** The emitter settles each type as it reads it (`settle`, then
  `erase_refinements`) and refuses an open type with the reasons `view_type` gives today. The
  global sweep in `take_checked_types` and the per-function projection both go away.
- **Output.** `check_program` returns the core program, the facts later stages read (S1), and
  the emission gaps. The driver no longer calls an adapter.
- **Modes.** Run-time and compile-time emission differ only where compile-time code may build
  syntax (`host_call`). A function used in both modes is emitted twice from the same records.
  S3 checks that the two agree everywhere else.

### What stays

The decision maps stay inside the checker as its working state. These include `node_types`,
`resolved_callees`, the dispatch tables and the static values. Instances by substitution stay
too. No code outside the checker reads either one. S4, S5 and S6 replace the maps whose
content the adapter guessed or derived (conversions, places, task types and format helpers)
with records the checker writes where it decides. The other maps keep their shape.

## Stages

Each stage passes the full suite, warning-free, with `CINDER_CORE_VERIFY` set, and deletes
the code it replaces. Each new test is first seen to fail with its fix disabled. A stage that
changes how values are represented or addressed adds corpus programs checked with `# expect:`,
and, where it touches drops or storage, `# max-live-blocks:` or `# max-allocations:`. Each
stage updates implementation chapter 70, and chapters 62, 63 and 65 where it changes them.

| Stage | Work | Depends on |
|---|---|---|
| S0 | Core printer and core snapshot | — |
| S1 | Readers after the checker use facts and the core | S0 |
| S2 | Drop and ownership keys owned by the core | S1 |
| S3a | Library split | S1 |
| S3b | The checker emits the core; delete `checked_types` and the lowering view | S2, S3a |
| S4 | Conversions recorded where decided | S3b |
| S5 | One place function in the checker | S3b, S4 |
| S6 | Task types and format helpers recorded | S3b |
| S7 | Templates build | S3b (S4 to S6 reduce its gaps) |
| S8 | Verifier bounds and exhaustiveness | S7 |
| S9 | Cleanup and documentation | all |
| S10 | Inferred bounds for implicit generics | S7, S8 |

S4 and S6 are independent of each other. S2 and S3a can run in parallel, but both touch the
ownership check, so doing them one after the other avoids merge work.

### S0. Core printer and core snapshot

S0 adds the instrument the next three stages are judged by: a stable text form of the core.

- **Scope.** A printer for core modules: functions in order, each node with its type's
  display spelling, callees with their generic arguments, places as a root and steps, and
  conversions as the nodes they are. A snapshot test prints the core of the inference
  snapshot programs and the standard library into a golden file. It runs beside the
  existing `checked_types` snapshot.
- **Files.** `src/core/print.{h,cpp}`, `src/core/BUILD.bazel`, a test beside
  `src/semantic/snapshot_test.cpp`, and a golden under `src/testdata/`.
- **Done when.** The golden is the same across two runs. Removing one mapping in the adapter
  (for example, the `inserted` flag on a borrow) changes the golden and fails the test. The
  mapping is then restored.
- **Risks.** The golden is large. Output is sorted by module and function so a diff stays
  next to its cause.
- **Models.** Sonnet: printer and test. Opus/high: review.
- **Closes.** No debt. S1, S2 and S3 must leave this golden unchanged except where a stage
  says otherwise.

### S1. Readers after the checker use facts and the core

S1 makes every stage after the checker independent of `checked_types`.

**Status: done, 2026-12-02.** Every stage after the checker reads `core::program_facts` and
the core; the core golden and the inference snapshot are unchanged. Notes from the work:

- Bazel visibility is per package. `//src/semantic:checker_results` holds `checker_results.h`
  and the checker headers that include it (`check.h`, `snapshot.h`, `instance_substitution.h`),
  and is visible to `//src/semantic` and `//src/core`, so every core target can see it, not
  only the adapter. With `layering_check` off, a target that depends on `:checker_results`
  through another can still include its headers. S3a's library split narrows both.
- Immutable pattern bindings needed no move: the adapter already records them as
  `pattern_binding::writable`, and the ownership check read no AST table for them.
- Other stages run the checker through `core::validate_program` and `core::check_program`,
  which return a `core::checked_program` that owns the records and hands out the facts.
- `semantic::ownership::check_graph` takes the type table and `type_classes`, since
  `//src/semantic` cannot name `core::program_facts`.

- **Scope.** Define `core::program_facts`: the type table (mutable, since lowering and the
  storage form intern types), shapes and open shapes, drop plans, trait method signatures,
  the impl-to-trait-method map, the ownership type classes (borrow-bearing, own and mutable
  sets, the classified count, pointee types, owned components), copy facts with `is_copy`,
  reified static globals, and the `std.fmt` type ids. Move the per-function facts the
  ownership check reads from AST-keyed tables onto the core: an instance's template
  (`instance_templates`), implicit signatures, inferred return types, generic lambda copies
  and their uses, immutable pattern bindings, and the `deriving` span of a generated impl.
  Ownership, the verifier, the intrinsic table, HIR lowering, the drop schedule and drop
  emission, the reference pass, the storage form, compile-time value conversion, the driver
  stages, the codegen corpus and the test fixtures take `program_facts` instead.
- **Files.** New `src/core/facts.h`. `src/core/{ownership,verify,intrinsics}.*`,
  `src/hir/{lower_core*,drop_*,reference_check,storage*,nodes.h}`, `src/comptime_vm/*`,
  `src/driver/*`, `src/codegen_corpus.cpp`, `src/testing/{stdlib_fixtures,storage_fixture}.h`,
  `src/semantic/ownership_check.cpp`.
- **Done when.** Outside `src/semantic` and the adapter, no file includes `checker_results.h`
  or names `checked_types`. Bazel visibility enforces it: `checker_results.h` moves to a target
  that only the checker and the adapter can see. The core golden is unchanged.
- **Deletes.** The `checked_types` parameters of every later stage, and the ownership check's
  reads of AST-keyed tables.
- **Risks.** The adapter interns some types after the checker classified the table, such as
  `&fn(T) -> U`. The facts keep the classified count, so the ownership check still reads
  those types from their structure.
- **Models.** Opus/high: define the facts, and move the per-function facts onto the core
  (`ownership.cpp` first, as the pattern). Haiku: signature and include edits. Sonnet:
  fixture and test updates. Opus/high: review.
- **Closes.** The reader half of the first Remaining row.

### S2. Drop and ownership keys owned by the core

S2 removes the AST from the drop schedule and the ownership graph.

**Status: done, 2026-12-02.** Core nodes carry `semantic::node_key` keys, given by the
adapter as it builds them, and the ownership graph, the drop schedule, HIR lowering and
`hir_node::key` use them. `src/hir` and `src/core/ownership.cpp` include no `parser/ast.h`
directly; they still reach it through `type_table.h` and `adapter.h` until S3a splits the
libraries. Todo item 85 is resolved. Notes from the work:

- Each unrolled `static for` iteration is built in a key frame of its own
  (`body_builder::key_of`), which replaces rekeying a finished iteration.
- The facts the ownership check read from AST patterns and lambdas are core fields:
  `match_arm::disjoint`, `pattern_test::disjoint`, `pattern_test::leaves` and
  `named_fields`, `capture::escape_rule`, and `function::machine`. A task block's owned
  capture has `capture::key`. The parameters' scope is `function::key`, not the declaration.
  The printer prints all of them, and `lambda::copy_of`, so a later stage that changes them
  changes the golden. Adding them only added lines: `parameters_scope=` is printed after the
  body, and the one function with a `copy_of` line had its later keys renumbered. The golden's
  programs have no task block, no capture list with `&`, no `as` alias and no struct `..`
  pattern, so those fields print only their defaults there; `adapter_test` checks them.
- `hir_call::self_receiver` replaces reading the callee declaration's first parameter in
  `make_references_explicit`. The storage form names a type's own `drop` without reading
  its declaration.
- `host_call::subject` stays a pointer to the quoted syntax. It is a handle the
  compile-time host reads, not a key.
- The core golden changed in three ways and no key identity changed: the `written=` field
  and the `unrolled_key` lines are gone, an unrolled function's later keys are renumbered
  because a lambda's `written=` key used to take a number, and the two quote `host_call`s
  in `std.derive` print their subject with a number of its own, where it used to share the
  number of the node's key.
- Todo items 86 and 87 record two gaps found while writing corpus 293: a `static if` on
  a part of an aggregate loop variable, and every iteration building every copy of a
  generic lambda.

- **Scope.** Each core node that the drop schedule or the ownership graph names gets a dense
  per-function key, assigned when the node is built: blocks, bindings, parameters, jumps,
  assignments, match arms and pattern tests, loop states, suspensions and closure captures.
  The graph's locals, scope exits, move clears, binding flags and arm keys use it, and so does
  the bookkeeping for copies of a generic lambda (`generic_loans_`). `origin` becomes a source
  span for diagnostics only.
- **Files.** `src/core/nodes.h`, `src/core/ownership.cpp`, `src/semantic/ownership_cfg.h`,
  `src/semantic/ownership_check.cpp`, `src/hir/drop_schedule.*`, `src/hir/drop_emission.*`,
  `src/hir/lower_core*.cpp`, and the adapter's key assignment (`adapter_static.cpp`,
  `adapter_lambda.cpp`, `adapter_pattern.cpp`).
- **Done when.** `src/hir` and `src/core/ownership.cpp` do not include `parser/ast.h`.
  `function::unrolled_keys`, `body_builder::rekey_iteration`, `lambda::written` and
  `match_expr::subject_origin` are deleted. Corpus 278, 279, 281 and 282 pass. A new corpus
  program uses one generic lambda in two iterations of an unrolled block `static for`, each
  copy moving an owned value in. It checks the result with `# expect:` and the drops with
  `# max-live-blocks: 0`, and it fails when the copies share keys.
- **Risks.** The arm and pattern-test keys are read back as AST patterns today. Each fact read
  that way has to move onto the core binding or test first. The core golden changes only if
  the printer prints keys.
- **Models.** Opus/high: implementation. Sonnet: corpus program and test updates. Opus/high:
  review.
- **Closes.** The drop schedule keyed by AST origins, and copies of a generic lambda sharing
  AST keys in an unrolled `static for`.

### S3a. Library split

S3a lets the checker call the emitter without a dependency cycle.

**Status: done, 2026-12-03.** `//src/semantic:base` holds the type table, the ids, aggregate
shapes, linear polynomials and `checker_facts.h`. `//src/core:core`, `:verify` and `:print`
depend on it and not on the checker. The adapter's sources are in `//src/semantic:semantic` as
`emit.h`, `emit_builder.h` and `emit_*.cpp` (`adapter.cpp` is `emit_program.cpp`), with the
same namespace and functions, and `adapter_test` is `//src/semantic:emit_test`. Both goldens
are unchanged. Notes from the work:

- `layering_check` is on for every target in the repository (`REPO.bazel`). Enabling it
  needed about 35 direct dependencies that were missing, all in BUILD files. With it, and
  `:checker_results` visible only to `src/semantic`, no target outside the checker can
  include `checker_results.h`, even through a dependency on `//src/semantic`.
  `just compile-commands` runs its query with `--features=-layering_check`: the check's
  module maps name the toolchain's libc++ by path, and clang-tidy, which reads the SDK's,
  would otherwise fail on every system include.
- `//src/core:core_layering_test` reads `genquery` lists of the transitive dependencies of
  `:core`, `:verify` and `:print`, and fails if one reaches `//src/semantic:semantic` or
  `:checker_results`. It was seen to fail with `//src/semantic:semantic` added to `:core`.
- `type_table.h` no longer includes `analysis.h`, and `type_table.cpp` no longer includes
  `module_index.h`; neither used them.
- `type_table.h`, `checker_facts.h` and `core/nodes.h` still include `parser/ast.h`, for the
  declaration pointers they hold, so `src/hir` and `src/core/ownership.cpp` still reach the AST
  through `:base`.
- The compile-time VM, the driver, the HIR and test targets that used `//src/core:adapter`
  depend on `//src/semantic` instead.

- **Scope.** Split `//src/semantic` into a base target (type table, ids, aggregate shapes,
  reified values) and the checker. `//src/core:core` depends on the base only. The adapter's
  sources move into the checker's library under `src/semantic/emit_*.cpp` with no change in
  behavior. `core::function::decl` stays an AST pointer for now.
- **Done when.** `//src/core:core` does not depend on the checker target. The build is
  warning-free. The core golden is unchanged.
- **Risks.** Include cycles that the single library hid.
- **Models.** Haiku: moves and BUILD edits. Opus/high: review.
- **Closes.** No debt.

### S3b. The checker emits the core

S3b is the stage that removes the adapter as a separate step, the lowering view and
`checked_types`. It is the largest stage.

**Status: done, 2026-12-04.** The checker emits all of the core from its live tables, and
`checked_types`, `take_checked_types`, the end-of-session sweep, the lowering view,
`adapt_program` and the transition switch are gone. The core golden is unchanged, the
`core_corpus_test` counts are unchanged, and the full suite passes with
`CINDER_CORE_VERIFY=1`. Notes from the work:

- The lowering view is gone. `check_lowering_view.cpp` is `check_comptime_vm.cpp`, and the
  checker emits compile-time code itself: `checker::emit_for_comptime`,
  `emit_expression_for_comptime`, `emit_static_for_comptime` and
  `emit_intrinsic_for_comptime`. Each reads the live tables through `core::emit_source`, whose
  `settle_type` hook settles every type the emitter reads. An open type (an unsolved leaf, or
  a type parameter outside a callee's signature) makes the function not ready, with the
  message the view gave. Functions and statics are kept in a compile-time cache, once each;
  an expression is emitted for its run and not kept.
- `comptime_program` has `facts`, `refresh_shapes`, `emit`, `emit_expression`, `emit_static`,
  `emit_intrinsic` and `compile_time_modules` in place of `view()` and `records()`. The VM
  lowers what it is given. Its memo, fingerprints and `lower_again` are deleted. With
  `CINDER_CORE_VERIFY` it verifies the whole cache with each program it assembles and reports
  violations in the functions that program uses.
- Run-time code is emitted by `checker::finish`, the checker's last step, from the live
  tables (`core::emit_program` over `checker::live_source`). The records are no longer settled
  in place. Two hooks on `emit_source` replace what the sweep provided: `copy_type` answers
  whether a type is `copy` for types interned after the classes were computed, and
  `add_shapes` adds the shapes of types interned during emission. The type classes are
  computed after emission, over every type interned by then. Compile-time emission has the
  same two hooks over its own tables, and refreshes the compile-time facts after each
  emission, so the VM lowers with the drop plans and classes of the types emission interned.
  Without them a function run at compile time that first interns a sum instance by settling
  a literal leaf (`let a = @yes(7)`) was refused with "no shape for `opt[int32]`" (before
  S3b the copies were compiled as moves and the storage verifier rejected it). Corpus 294
  and 295 cover both paths.
- Run-time code is always emitted again at the end. Only the module-level `static def`s the
  VM ran are taken from the compile-time cache, for the ownership check. A review re-ran the
  transition comparison (each cached function emitted again from the final records and the
  printed core compared) over the full suite: about 2,400 functions, no difference.
- `finish` returns a `checker_output`: the emitted core and the facts tables, which it owns,
  plus the synthesized syntax the core points into. `core::checked_program` holds it.
  `semantic::check_program` and `validate_semantics` return it.
- Tests that read the checker's records (`check_test`) read them through
  `semantic_options::inspect`, which is called with the live tables at the end of checking
  and copies out settled records. The test that every recorded expression type of a program
  is settled now checks what the emitter reads.
- Feature gaps are reported by the checker at the construct, with the driver's text
  (`checker::report_feature_gaps`). They are reported only when code is wanted
  (`semantic_options::report_feature_gaps`, set by the driver for `--run` and `--build`),
  as the driver did. Reporting them in every mode was tried: it fails `check_test`, `cli_test`,
  `semantic_stress_test`, `lower_test` and `snapshot_test`, whose check-only programs use
  constructs that check but do not build yet (a nested `def` used as
  a value, a call through a functor alias, a function with no declared return type, the
  phantom state parameter in `027_dependent_and_refinement_types.cn`; todo items 43, 51, 88
  and 89). Those are real gaps;
  reporting them in check-only runs is a separate decision.
- The transition switch `CINDER_COMPTIME_REEMIT` reported no difference over the full suite
  with run-time emission on the live tables, and is removed. It replaced
  `CINDER_COMPTIME_VERIFY`, which is also gone.
- `adapt_program`, `adapt_function`, `adapt_expression`, `adapt_static`, `adapt_intrinsic` and
  `core::facts_of` are gone. `contract_checks` reaches the checker through
  `semantic_options`.
- The compile-time `static def`s the ownership check reads are taken from the compile-time
  cache; one the VM did not run is emitted at the end. `adapted_program::compile_time_modules`
  still holds them for the ownership check.
- The `checked_types` snapshot (`snapshot.cpp`, `session.snapshot`) is deleted.
  `snapshot_test` checks the core golden only.

- **Scope.** The checker holds the core program it is building and emits functions as
  described under "How emission works". The emitter reads the live session tables and the
  checker's queries. `comptime_program` returns emitted functions and the facts instead of
  `view()` and `records()`. The compile-time VM lowers what it is given. Run-time emission
  takes the `contract_checks` option through `semantic_options`. The ownership check reads the
  compile-time `static def`s from the compile-time cache, which replaces
  `adapted_program::compile_time_modules`. Feature gaps found during emission are reported as
  checker diagnostics at the construct, with the same text.
- **Transition check.** Until this stage ends, a test-build switch emits every
  compile-time-cached function again at the end of the session and compares the printed
  core. It replaces `CINDER_COMPTIME_VERIFY`. Each difference is explained and fixed before
  the switch is removed (see Open questions).
- **Files.** `src/semantic/check.cpp`, `check_lowering_view.cpp` (mostly deleted),
  `comptime_backend.h`, `checker.h`, the `emit_*.cpp` files, `src/comptime_vm/program.*` and
  `backend.*`, `src/driver/driver.cpp`, `src/codegen_corpus.cpp`, the fixtures,
  `src/semantic/snapshot*`, and the tests that read tables (`check_test`, `cli_test`,
  `storage_test`, `emit_test`).
- **Done when.** `checked_types`, `take_checked_types`, the lowering view, `adapt_program`,
  `adapt_function`, `adapt_expression`, `adapt_static`, `CINDER_COMPTIME_VERIFY` and the
  `checked_types` snapshot are gone. The core golden is unchanged, apart from differences
  that are listed in the stage's results with their cause. `core_corpus_test` counts are
  unchanged. The compile-time corpus programs (237, 273 to 279, 292) pass on both tiers.
- **Risks.** See "Emission drift" and "Stale references" under Risks. Feature gaps now
  appear in checking order, which can reorder the inference diagnostics golden. The checker
  keeps its tables until the session ends, as it does today.
- **Models.** Opus/high: implementation, compile-time path first, since it replaces the
  view. Sonnet: test ports and the snapshot change. Opus/high: review.
- **Closes.** The structural half of the first Remaining row. Also closes the phase 3 debt
  that the elaboration snapshot depended on which path built compile-time code.

### S4. Conversions recorded where decided

S4 makes the checker record each implicit conversion where it accepts one, so the emitter
writes it out instead of guessing it.

- **Scope.** One checker function, `accept(have, need, site)`, is used at every value
  boundary: arguments, returns, annotated `let` and `var`, field initializers, assignments,
  branches joined to an expected type, and receivers and operands that lend. It decides with
  one equality that holds the enclosing declaration's value parameters rigid, which replaces
  `value_slots_hold` on top of `type_table::compatible`. It records the conversion it applied:
  `string` lent as `str`, `T` borrowed as `&T`, `&mut T` weakened to `&T`, a reference read
  through to a `copy` value, `*mut T` weakened to `*T` (item 38), or `never`. A recursive
  generic call's value parameters are renamed apart before the check, as the value solver
  does. `compatible` stays only as the structural query used where no value crosses (type
  arguments, impl matching). The emitter applies the recorded conversion. A boundary where the
  types differ and nothing was recorded is an internal error at emission.
- **Files.** `src/semantic/check_diagnostics.cpp` (`agrees`, `type_mismatch`),
  `check_calls.cpp`, `check_expr.cpp`, `check_stmt.cpp`, `check_patterns.cpp`,
  `check_instances.cpp`, `type_table.cpp`, `emit_expr.cpp` (`coerce`).
- **Done when.** `body_builder::coerce`'s guessing cases are deleted. New corpus programs,
  each checked with `# expect:`, cover a `list.as_ptr()` read through a `*T` parameter
  (item 38), a `&&int32` argument (item 81), a `&mut T` passed where `&T` is expected inside a
  loop, and a `string` lent to a `str` parameter with `# max-live-blocks: 0`. Each fails when
  its record is removed. `check_test` keeps its rigid-value tests and adds one for a recursive
  call. The inference diagnostics golden is unchanged.
- **Risks.** A boundary the checker does not route through `accept` fails closed at emission.
  The corpus and the standard library will show which ones. A `compatible` call that compares
  types with no value must not record anything.
- **Models.** Opus/high: implementation. Sonnet: corpus, `check_test`, chapter text.
  Opus/high: review.
- **Closes.** The conversion part of the first Remaining row, including item 38's pointer
  weakening, and item 81. From the phase 6 row: the rigid check on top of `compatible`, and
  the recursive call that skips it.
- **Results (2026-12-04).** Done, with one part moved to S5. `checker::accept` records a
  `conversion` (`src/semantic/conversion.h`) at arguments, returns, annotated bindings, field
  initializers, assignments, default values, constructor values, yields, `or else`
  fallbacks, interpolation segments, `slice_from_raw_parts` pointers, and the tails of
  functions, lambdas, `if` and `match`. The one equality is `checker::fits`
  (`type_table::compatible_under` with rigid value slots); `agrees` and `value_slots_hold`
  are deleted, and a recursive call renames the callee's value parameters apart. Instances
  copy the records with their types substituted. `coerce` is deleted: `convert` applies the
  record and fails without one, `exactly` covers values the emitter places itself, and
  `text_piece` lends owned interpolation pieces. A primitive operator reads its operands
  through references explicitly. `&r` of a reference is emitted as the reborrow the checker
  types (item 81). Moved to S5: the receiver and operands of an operator, index or `for`
  dispatch (`argument_origin::dispatch_operand`) and a method receiver
  (`receiver_argument`) still take their conversion from the two types, because the
  checker's dispatch records do not carry the callee's parameter types; S5's
  `receiver_place` replaces both. Corpus 296 to 299 and `check_test`'s
  `test_rigid_value_renamed_apart_for_recursive_call` are new. Both goldens are unchanged.
  The review found four boundaries left unrecorded, each an internal error at emission
  that the adapter's `coerce` had handled: a shorthand struct field `{x}` (now recorded in
  `shorthand_conversions`), a later `return` of a function whose result is inferred (now
  recorded at the value), a return point of an existential result (recorded once every
  return point is joined), and the operand of a negation, cast, range bound, index key or
  `await` read through a reference (now read through by `operand_value`, the rule the
  binary operators already used). It also fixed todo item 90 in HIR lowering. Corpus 300
  to 302 and `ownership_check_test`'s
  `test_existential_return_read_through_is_checked` cover them.

### S5. One place function in the checker

S5 gives places one implementation, in the checker, that both its mutability checks and the
emitter use.

- **Scope.** `checker::place_of(expr, access)` classifies a place expression once: its root
  (local, parameter, static global, temporary), its steps (field, tuple element, reference
  dereference, `deref` or `deref_mut` through a handle, builtin element, and a user index
  through `at`, `at_ref`, `at_mut` or `set_at`), its access, and whether it is writable.
  Assignment, compound assignment, `&`, `&mut`, receivers, pattern subjects and `for`
  iterables use it, and the checker's mutability diagnostics read its answer. The emitter maps
  the record to a core place. A compound assignment on a type with an operator impl records
  its dispatch, so `s += t` on a `string` is `add` followed by an assignment. A read that only
  borrows a part of a static global is a projection of the global place, so it is neither
  rebuilt nor a temporary. A pattern test can look through a reference, so a destructuring
  `for` head over a borrowed collection of `copy` elements builds.
  Taken over from S4: the receiver and operands of an operator, index or `for` dispatch,
  and a method call's receiver, record how they are lent (`accept` at the dispatch), so
  the emitter's `argument_origin::dispatch_operand` and the depth search in
  `receiver_argument` are deleted.
- **Files.** `src/semantic/check_stmt.cpp`, `check_ufcs.cpp` (`receiver_is_mutable_lvalue`),
  `check_methods.cpp` (`place_through_deref`), `check_patterns.cpp`, `check_operators.cpp`,
  `check_scopes.cpp` (static reads), `emit_expr.cpp` (`place_of`, `receiver_place`,
  `place_from_value`), `emit_pattern.cpp`, `emit_loop.cpp`, `src/core/nodes.h`.
- **Done when.** The four `deref` adjustment tables and the four index dispatch tables are
  replaced by the place record. New corpus programs, each with `# expect:`, cover `s += t` on
  a `string` in a loop with `# max-live-blocks: 0`; `for x in &t.xs` over a list static with
  a `# max-allocations:` bound that shows no allocation per read; `let r = &p` for a struct
  static; and `for (a, b) in &pairs` over `copy` tuples. Corpus 229 to 234 pass. The
  mutability tests for items 12, 21 and 37 in `check_test` are unchanged.
- **Risks.** The wording of mutability errors, two-phase borrows, and the `at_mut` dispatch
  the checker records beside each read (phase 4). A static read that becomes a place must
  still be rejected when written or moved.
- **Models.** Opus/high: implementation. Sonnet: corpus and tests. Opus/high: review.
- **Closes.** The place part of the first Remaining row. `+=` on a `string`. From the
  `static` row: the list part rebuilt at each read, and the rejected borrow of a static read.
  The destructuring `for` head over a borrowed collection of `copy` elements.
- **Results (2026-12-05, completed 2026-12-06).** Done. Every done-when criterion is met.
  The behavior changes landed on 2026-12-05 and the place record on 2026-12-06:
  - **Lending records.** The receiver and operands of an operator, index, interpolation,
    compound-assignment or `for` dispatch, and a method call's receiver, carry a `lending`
    record (`conversion.h`): the number of references the place is read through, and
    whether a `string` lends a `str`. The parameter's mutability decides the final borrow,
    so one record serves `at`, `at_ref`, `at_mut` and `set_at`. An auto-deref chain records
    each step's receiver depth (`deref_step::receiver_derefs`). Instances copy the records
    and classify them again. `argument_origin` and `receiver_argument` are deleted; a
    dispatch operand with no record is an internal error.
  - **Compound assignment.** `x op= y` on a non-numeric target calls the operator trait's
    method when the target's type has one and assigns the result
    (`compound_dispatches`). A `string` target takes a `str` or `string` operand. A type
    with no impl gets "compound assignment requires a numeric target, or one whose type
    implements the operator". The result must be the target's type with no conversion, so
    `+=` on a `str` target is an error that says to declare it `string`. In a generic body,
    a target typed by a parameter whose bound is all numeric types is arithmetic, and any
    other parameter needs a bound on the operator trait whose `output` is the parameter.
  - **Statics.** A read that only borrows a part of a reified static global (`&t.xs`), or
    a whole struct or tuple static (`&p`), is a place rooted at the global
    (`static_part_paths`). A read that takes a value still builds it where it is read.
    A static that holds a `string` is not stored this way, since a global's value cannot
    hold one (todo item 92).
    Writes, `&mut` and `mut self` calls through such a place are rejected as before.
  - **Patterns.** The core has a `deref` pattern test. The emitter makes one for a
    destructuring pattern the checker matched through a reference, and for a pattern over
    the `&T` a copied-element loop gets from `iter`, at any depth of a `match` pattern. A
    literal or range test under it compares the referenced value, and a name or `_` takes
    the reference. The verifier and HIR lowering read it.
  - **Place record.** One `place_record` per place expression (`checker_results.h`,
    `checker::places_`) replaces the four `deref` adjustment tables and the four index
    dispatch tables. It holds the index impl methods (`at`, `at_ref`, `at_mut`,
    `set_at`), and for the place as a base, and for each dotted-path segment, a
    `place_reach`: the `deref` and `deref_mut` steps and `through`, a `lending` that says
    how many references the user reads through after the steps. The checker records
    `through` where it types the use: a field's receiver and a path segment
    (`field_access_type`, and after `deref` steps from the last step's result), a builtin
    element or range index (`infer_index`), a builtin or task method's receiver, a
    function value's callee (`check_call`), a `match`, `if let`, `while let`, `let`
    pattern, `or else` or `?` subject, and a counted `for` loop's iterable. The emitter
    reads it (`read_through`, `member_place`) at each of those places in place of following
    references by type, and a missing or pending record, a place with fewer references than
    recorded, or a reference left after it, is an internal error. Review made the shortfall
    an error (it had been skipped silently); the only shortfall in the corpus and the
    standard library is a consuming receiver's `self`, which is allowed for that symbol alone
    (todo item 94). Instances copy the index methods and `through`, the latter
    classified again from the substituted type; they resolve their own `deref` steps and
    record `through` after them.
  - **`checker::place_of`.** The record also has a `place_origin`, set as each place
    expression is typed (`record_place_origin`, from `record_expr_type`) from its base's
    origin: the root binding's name (through fields, elements, groups and dotted paths;
    none through `*`), the nearest handle with `deref` steps, and the nearest one whose
    steps are recorded. The mutability checks read it: the binding check on assignment,
    the `deref_mut` write through a handle and the shared-handle error (items 12 and 37),
    the fact invalidation of an assignment and of `&mut`, and `receiver_is_mutable_lvalue`.
    `deref_handle_node` and `assignment_root_ident` are deleted, and `place_through_deref`
    reads the record. An assignment now drops the facts about its target's root once the
    target is typed and before the value is checked. Since a dotted path has a root, an
    assignment to `s.a`, a `&mut s.a` and a UFCS call on `s.xs` with a `&mut` first
    parameter now see `s`: the first two forget what was known about `s` (before, a narrowed
    `s.a > 0` survived `s.a = 0` and discharged a refinement), and the third is accepted
    on a `var s` (before, it was rejected as an immutable receiver). Invalidation is by
    root, so writing `s.a` also forgets a fact about `s.b`, as a field expression already
    did. One walk stays: the emitter's `&r` of a reference reborrows through the layers the
    checker collapsed (`&&T` is `&T`), which its result type states.
  - **Invariant `self`.** Lending a type invariant's `self` to a function or method failed
    to build after a field write: the checker typed `self` as `T` while the emitter bound
    it to `&T`, and only the type-driven reads hid the difference. An invariant's `self`
    is now `&T` in both, after construction (the value is held and lent) and after a
    field write. Corpus 309. `lower_test`'s invariant test now expects the construction
    block to hold the value, lend `self`, check and yield.
  - **Tests.** Corpus 303 (`+=` on a `string` in a loop, `# max-live-blocks: 0`), 304
    (`for x in &t.xs` over a list static, `# max-allocations: 0`), 305 (`let r = &p`) and
    306 (destructuring `for` heads over `&pairs` and over a borrowed list of a `copy`
    sum), each with `# expect:`, and `check_test`'s
    `test_compound_assign_needs_operator_impl`. Review added corpus 307 (compound
    assignment in generic bodies) and 308 (nested `match` patterns through references),
    `check_test`'s `test_compound_assign_checks_result_and_bounds`, and `verify_test` cases
    for the `deref` test. Each failed with its fix disabled. The
    plan named `for (a, b) in &pairs` over `copy` tuples, but tuples are not `copy`, so
    that loop takes the borrowing route; 306 covers the copied route with a one-variant
    sum. The place record added corpus 309 (an invariant that lends `self`) and
    `check_test`'s `test_place_records_reach_through_references`, which fails when either
    the `through` records or the place origins are not recorded; disabling the origins
    also fails the existing mutability tests. Review added corpus 310 (UFCS calls with a
    `&mut` first parameter on fields of a `var` struct named by dotted paths) and
    `check_test`'s `test_reports_refinement_after_dotted_path_write`; both fail on the
    walks they replace. Corpus 229 to 234 and the mutability tests for items 12, 21 and 37
    are unchanged.
    Both goldens are unchanged.

### S6. Task types and format helpers recorded

S6 removes the two remaining things the adapter derives on its own.

- **Scope.** The core function of an `async def`, and each task block, carry the task type
  the checker computed (`task_of_declared_result`), and the emitter's `task_of` is deleted.
  Interpolation records each segment's helper as a resolved callee (`fmt_show_i64` and the
  others), with the `format_spec` it builds, when the segment is checked. `core::function_lookup`
  and the lookup of `std.fmt` helpers by name are deleted.
- **Files.** `src/semantic/check_expr.cpp` (`finish_interp_segment`),
  `checker_results.h` (`interp_dispatch`), `emit_interp.cpp`, `emit_task.cpp`,
  `emit_expr.cpp`, `src/comptime_vm/program.cpp`.
- **Done when.** A new corpus program formats each builtin kind with a spec (`{x:x}`,
  `{f:e}`, `{c:c}`, `{b}`), compares each result to a literal, and returns the count of
  matches with `# expect:` and `# max-live-blocks: 0`, on both tiers and in a `static let`.
  A second program awaits an `async def` that returns a `result` and one that does not, with
  `# expect:`. `function_lookup` no longer exists.
- **Risks.** A `std.fmt` helper the checker names must be checked before it is emitted, which
  it is today only when the lookup prepares it.
- **Models.** Opus/high: implementation. Sonnet: corpus. Opus/high: review.
- **Closes.** The task-type and format-helper parts of the first Remaining row.
- **Results (2026-12-06).** Done. Every done-when criterion is met.
  - **Format helpers.** Where the checker decides a segment's dispatch
    (`finish_interp_segment`), it names the `std.fmt` helper too
    (`checker::name_interp_helper`) and records it in the segment's
    `interp_dispatch` as a resolved callee, `helper`, with `helper_args`: each
    argument in order (`interp_argument`), that is the value and the type it is
    widened to, the string a trait method returned, an integer such as the
    radix, a flag, a prefix, the written or default precision, and the
    `format_spec`. The emitter builds what the record lists and calls the
    helper (`body_builder::fmt_call`). `core::function_lookup`, the emitter's
    `functions_`, `program_adapter::functions_of` and its program index, and the
    two lookups in `check_comptime_vm.cpp` are deleted. A helper first called
    by compile-time code is checked by the `need_signature` hook before its
    signature is read, as any callee is. A segment typed by a template's
    parameter has no helper in the template, so the template does not build
    there; each instance names its own when it replays the segment, and an
    instance copies the other segments' helpers.
  - **Task types.** A `task_record` (`checker_results.h`) holds the body type
    and the task type. The checker records one per `async def` in
    `check_function` (not for the entry `main`) and one per `async:` and
    `on(ctx):` block where it types the block (`task_types_`). An instance
    copies its template's with the other records (`copy_template_records`),
    with the types substituted. The emitter's `task_of` and
    `task_result_type` are deleted: an `async def`'s result, a task block's
    lambda type and its `task_block` call, and the `on_cpu`/`on_io` call under
    an `await` read the record. A missing record is an internal error.
  - **Behavior.** No program changed in the default mode. Both goldens and
    the `core_corpus_test` counts and gap histogram are unchanged. Under core
    verification, a template that formats its `T: integer` in a radix
    (`{x:x}`, `{x:o}`, `{x:b}`) stopped before S6 with an internal error,
    since the emitter built the template's segment with a cast from `T` to
    `uint64` (rule E3); the checker now names no helper for `T`, so the
    template is not built and its instances are (corpus 313, review). The emitter's inverse,
    `task_result_type`, read a block whose body is `result[T, never]` as
    returning `T`, since its task is `task[T, never, io]`, and stopped with
    "missing record: conversions". The block now gets past the emitter and
    stops in HIR lowering, which makes the same inference from the task type,
    or under core verification at rule C5, whose `task_awaits` makes it too;
    an `async def` with that result stopped in lowering before and still does
    (todo item 95).
  - **Tests.** Corpus 311 formats thirteen segments (`{x:x}`, `{x:#X}`,
    `{f:e}`, `{f:.2f}`, `{c:c}`, `{b}`, `{n:>5}`, `{u:08b}`, an `int128` in
    hex and decimal, a `char`, `{s:?}` and a default float), compares each to
    a literal and counts the matches, at run time and in a `static let`, with
    `# expect: 1313` and `# max-live-blocks: 0`. Corpus 312 awaits an
    `async def` that returns a `result`, one that does not, one that
    propagates an awaited error with `?`, an `async:` block of each kind and a
    named `on(cpu):` block, with `# expect: 163`. Each was seen failing with
    its record disabled: 311 does not check without the helper records (the
    `static let` cannot run), and gives 1010 when the checker records radix
    10 for `x` (each of the three hex segments fails at run time and at
    compile time); 312 stops with "missing record: task_types" without the
    block records or the `async def` records.
  - **Review (2026-12-06).** The review compared every interpolation segment
    kind and spec, and every task form, against HEAD on both tiers with core
    verification, in templates and instances, lambdas, generic lambdas,
    `static for`, compile-time code, default parameters and functor bodies;
    the output was the same except for the template radix case above. It
    removed a second copy of the `async def` record in `substitute_instance`,
    which `copy_template_records` already makes (corpus 173 fails without
    that one). It added corpus 313, which fails with the old cast restored
    and gives 4 when the checker records radix 10 for `x`. It found three
    older gaps, todo items 96 to 98, with `known_gaps` programs, and added a
    `known_gaps` program for item 95.

### S7. Templates build

S7 gives the core a form for each construct that stops a template from building, so
templates are ownership-checked once and have summaries of their own.

- **Scope.** Each cause in today's gap histogram gets a form, emitted from the template's own
  records.
  - Operators on a type parameter through a bound (28 templates): a `trait_method` call. The
    checker records the bound dispatch where it defers the operator to instances.
  - Implicit generic templates (18): the parameters the probe left open become the function's
    generic parameters.
  - Value parameter reads (17): a `value_param` expression of the parameter's type.
  - Calls deferred without a record (10): a template callee record wherever the arguments
    settle after the call is named, or a bound record.
  - Casts and literals typed by a type parameter (8 and 2): `cast` and `literal` nodes whose
    type is a type parameter with a category bound. Rules E1 and E3 accept them under that
    bound.
  - `static if` on a type parameter (3): a core `static_if` with both arms, each carrying the
    bounds and `copy` facts its condition adds. An instance still emits only its taken arm.
    The ownership check treats `static_if` as a two-way branch and reads `copy` from the arm,
    so `static if implements[T, copy]()` narrows.
  - The rest (unary, array, `crew_errors` and comprehension records, and interpolation of an
    unbounded `T`): one slice each. Interpolation of an unbounded `T` is a `format_any`
    intrinsic over `&T` that returns `string`.
  - A block `static for` whose loop variable has no run-time form folds reads of its parts
    per iteration, as the inline form does.
  - A `static for` whose iterable depends on a type parameter (8) stays elaborated per
    instance. Such a template is ownership-checked through its instances, as today, and
    `core_corpus_test` lists it as an allowed class with the reason.
- **Files.** `src/semantic/check_operators.cpp`, `check_generic_calls.cpp`,
  `check_instances.cpp`, `check_comptime.cpp`, `check_expr.cpp`, the `emit_*.cpp` files,
  `src/core/{nodes.h,verify.cpp,intrinsics.cpp,ownership.cpp}`, `src/codegen_corpus.cpp`.
- **Done when.** Each construct lands as its own slice. `core_corpus_test` builds every
  template except the allowed class, and its floor is raised to match. The gap histogram
  shows only that class. `ownership_check_test` gains a rejection reported once at the
  template for each construct that can carry an ownership error (for example, a move out of a
  borrowed operand of `x + y` with `T: add`). Each new rejection test fails with the template
  build disabled. `core_corpus_test` prints how many functions use a signature summary, and
  the count falls to the allowed class. A block `static for` over `T.fields()` that reads
  `f.name` runs with `# expect:`.
- **Risks.** Checking template bodies will reject some standard library code that its
  instances accepted, as phases 7 and 8 did. Time is needed to fix it. Checking both arms of
  a `static_if` can reject a correct program unless each arm carries its narrowing, which is
  why the arm holds it.
- **Models.** Opus/high: one slice per construct, operators through bounds first as the
  pattern. Sonnet: tests and corpus. Haiku: floors and allow-list updates. Opus/high: review
  of each slice.
- **Closes.** The unbuilt templates row. From the phase 8 row: the signature summary for an
  unbuilt function, reduced to the allowed class. From the phase 6 row: `static if
  implements[T, copy]()` narrowing nothing. From the `static` row: the block `static for`
  with no run-time form.
- **Results (2026-12-06).** Done except for one part. The done-when is not fully met:
  11 implicit generic templates still do not build, and 4 of them are met by their
  signature summary. Chapter 4 of the specification says no bounds are inferred for an
  implicit generic, so a body like `def twice(x): x + x` has no bound for the template to
  call through, and it is checked per instance only (todo items 99 to 101).
  `core_corpus_test` lists that class next to the `static for` class, each with its reason,
  and fails on any other template gap.
  - **Counts.** Before: 2708 of 2820 functions built, 333 of 445 templates. After: 2820 of
    2839 functions, 427 of 446 templates, with a floor of 2820. The gap histogram before was
    operators through bounds 28, implicit generic templates 18, value parameter reads 17,
    deferred calls 10, open casts 8, `static for` over a type parameter 8, unsettled types 5,
    interpolation 5, `static if` on a type parameter 3, unary 2, open literals 2, compound
    assignment 2, arrays 2, `crew_errors` 1, comprehension 1. After it is `static for` over
    a type parameter 8 (allowed), and implicit generics 11: an operator on an unannotated
    parameter 7, a parameter a literal default settled 2, a conversion 1, an empty list
    literal 1. The ownership check meets five functions by signature only: `static_names`,
    a `static def` whose body is a `static for` over `T.fields()` (the allowed class), and
    the implicit generics `plus`, `scaled`, `tag` and `twice`.
  - **Forms.** Operators, compound assignment, interpolation and `*h` through a bound are
    `trait_method` calls (`checker::bound_method_call`). Domain literals, operators and
    casts are accepted under a category bound (E1 to E3). A value parameter read is a
    `value_param` (E13), `[v; n]` is an `array_init` with a `count` (E4), and
    `index[n].try_from(raw)` builds its check against the template's `n`. `static if` on a
    type parameter is a two-armed `static_if` whose arms carry their domains and `copy`
    facts, and the ownership check reads them, so `static if implements[T, copy]()`
    narrows. Interpolation of an unbounded `T` in a radix is the `format_any` intrinsic.
    Comprehensions, run-time fills and `crew.errors()` record their `new` and `push` at
    `[T]`. Calls whose arguments settle after the call is named record their template
    arguments when they settle. Calls to and from implicit generics record their
    arguments, and the emitter reads an implicit callee's signature under its own leaves.
    Type queries on a type parameter are intrinsics. Chapter 70, "Template forms", has the
    details.
  - **Block `static for`.** A loop variable with no run-time form (quoted syntax) is
    unrolled, and reads of its parts are folded per iteration as in the inline form
    (corpus 315). The program in the done-when, a block `static for` over `T.fields()` that
    reads `f.name`, is `static_for_block_unrolls` (`# expect: 671`).
  - **Behavior.** Checking template bodies rejected one corpus program and one ownership
    fixture that only their instances had accepted: `twice[T](x: T) where T: add` returns
    `x + x`, which moves `x` while it is lent. Both now bound `T: add + copy` (corpus 120,
    `accept_generic_method_result_not_tied_to_receiver`). No standard library code was
    rejected. The core golden changed in three legitimate ways: the templates that now
    build are added and their gaps removed, each instance names its built template in
    `instance_of`, and `ska_sort` lists its domain. The `#proof` temporaries are numbered
    one higher, since the template of `checked_get` builds its own. The inference
    diagnostics golden is unchanged.
  - **Tests.** `ownership_check_test` rejects, once and at the template, a move of a
    borrowed operand of `x + y` with `T: add`, a compound assignment that moves its value,
    a write through a `deref_mut` handle that moves its value, interpolation through
    `T: show` while `&mut y` is live, and a read after a move in the `else` arm of
    `static if implements[T, copy]()` (with an accepting twin for the `copy` arm). With the
    template build disabled, the first four report nothing and the interpolation fixture
    reports a different error from its instances. `verify_test` gains the S7 checks for
    E1, E4, E6 and E13; it fails with E13 or the counted-array check disabled. Corpus 314
    (`# expect: 48`) narrows by `static if implements[T, copy]()`, and corpus 315
    (`# expect: 7003`) fails with "this `static for` was not unrolled" when a binding with
    no run-time form is refused. `core_corpus_test` fails with the implicit-generic entry
    removed from its allowed list.
  - **Review.** Building the implicit generic templates made the ownership check report on
    them, which chapter 4 rules out: `def dup(x): return (x, x)` called with an `int64`,
    and an implicit generic that is never called, were rejected. An implicit generic's
    template is now marked `checked_per_instance`. Its summary is still inferred for the
    calls that name it, but it is not reported, and each instance is checked as an
    ordinary function (`accept_implicit_generic_checked_per_instance`,
    `reject_implicit_generic_instance_moves_twice`). `static if implements[T, copy]()`
    also satisfies a `copy` bound in its arm, which chapter 19 now says (corpus 316). The
    ownership check no longer counts a type parameter bounded by `copy`, or narrowed to
    it, as able to hold a `&mut`: a call through a bound (`*g += step` through a lock
    guard) was taken to store a borrow of `g` in `step`, which rejected a valid template
    that S7 newly built (`accept_template_copy_param_holds_no_mut_borrow`). The
    "cannot move while it is borrowed" diagnostic names the missing `copy` bound when the
    value is of a type parameter. The accept twin of the `static if` copy test now also
    fills an array from `x` in the copy arm, which fails without the ownership check's
    arm facts; before, it passed without them. `core_corpus_test` fails when a function met by its
    signature only is not a template in an allowed class. With corpus 316 the counts are
    2826 of 2845 functions and 429 of 448 templates, and the floor is 2826. Todo items 102
    to 105 record older gaps found on the way.

### S8. Verifier bounds and exhaustiveness

S8 lets the verifier check the two things it cannot check today.

- **Scope.** Each core function carries the bounds of its generic parameters as satisfaction
  terms (`copy`, a trait with arguments, a concept or category). The core program carries the
  impl table (trait, target pattern, impl parameters and bounds) and the concept definitions.
  New rules:
  - **B1.** A call's generic arguments meet the callee's bounds, after substitution.
  - **B2.** A `trait_method` callee's `self_type` is bound by that trait in the enclosing
    function.
  - **B3.** `send` and `share` are met by a type's parts, as the carrier check decides.
  - **M1.** A `match` is exhaustive over its subject's type: variants, `bool`, products of
    tuples and structs, and wildcards. A literal or range test needs a wildcard arm.

  The satisfaction and coverage checks are small and written for the verifier, not shared
  with `checker::satisfies` or the checker's exhaustiveness check, so the verifier stays an
  independent second check.
- **Files.** `src/core/{nodes.h,verify.h,verify.cpp,verify_test.cpp}`, the emitter,
  `src/testdata/core_known_violations.txt`.
- **Done when.** `verify_test` has a passing and a failing case for each new rule.
  `core_corpus_test` reports no violation that is not on the known list, and each entry on
  the list names a todo item. Chapter 70 no longer says the verifier skips bounds and
  exhaustiveness.
- **Risks.** The rules may find real disagreements, such as an instance whose arguments fail
  an impl's bounds. Each one becomes a todo item and a list entry until fixed.
- **Models.** Opus/high: rules. Sonnet: `verify_test` cases. Opus/high: review.
- **Closes.** The verifier row.
- **Results (2026-12-07).** Done. The done-when is met: `verify_test` has passing and
  failing cases for B1, B2, B3 and M1, `core_corpus_test` reports two violations and both
  are on the known list under todo item 106, and chapter 70 describes the new rules.
  - **Core.** Each template carries its parameters' bounds (`function::bounds`, terms
    defined in `src/core/bounds.h`), its block's first. An arm of
    `static if implements[T, Tr]()` carries `T: Tr` (`arm_facts::bounds`). The program
    facts carry a `bound_table`: an entry per trait impl (target and trait arguments as
    patterns over the impl's parameters, and their bounds), per `deriving` clause, and for
    `str`'s builtin traits, plus the traits' `requires` clauses and the concepts' trait and
    `copy` constraints. The checker records the bounds where it reads them
    (`record_declared_facts`) and builds the table at the end of checking
    (`build_bound_table`); compile-time code reads one rebuilt when an impl is added. The
    core print does not show bounds, so both goldens are unchanged.
  - **Rules.** B1 and B3 check a call's generic arguments against the bounds of the
    callee's template when the template is in the program. B2 checks a `trait_method`
    callee's `self_type` in the calling function. M1 is a usefulness check over the arms'
    test trees that names an uncovered value. No bound rule is checked in a function
    marked `checked_per_instance`. Not checked: a concept's value constraints, which need
    compile-time evaluation.
  - **Findings.** B1 found three real disagreements in the corpus. A static call through a
    bound (`C.from_iter(it)`) reached a method of the same name from another trait in each
    instance, so corpus 055 ran `std.iter`'s collector instead of its own; the replay now
    keeps to the bound's trait (todo item 107, resolved, corpus 317). An `extend` block's
    bounds are not checked at a call of its method (todo item 106), which corpus 104 and
    110 rely on; both are on the known lists. M1 found that the checker's exhaustiveness
    check does not look inside tuple, struct or payload patterns (todo item 108); no
    corpus program hits it.
  - **Tests.** `verify_test`'s B1, B2 and B3 cases fail with each part of the satisfaction
    check disabled in turn: the call check, impl bounds, `requires` closure, domains,
    trait arguments, `deriving`, references to scalars, concept constraints, categories,
    the parts walk, impls of `send`, `share` giving `send`, the per-instance exemption, and
    arm bounds (assumed, and dropped after the arm). The M1 cases fail with the check
    disabled or a wrong witness. `core_corpus_test` counts templates that carry bounds
    (191) and fails below that floor; with the emitter's bounds disabled it fails, and
    with `implements` arm bounds disabled corpus 253 reports B2.

### S9. Cleanup and documentation

S9 removes what is left of the old names and records the results.

- **Scope.** Delete the remaining adapter names and includes, and rename `core::gap` to an
  emission gap. Bring implementation chapters 62, 63, 65 and 70, and the
  `05-implementation` README, in line with the result. Add "Phase 13 results" to
  `unified-checker-plan.md`, mark phase 12 done, and update `todo.md` for items 38 and 81.
- **Done when.** `checked_types`, `lowering_view` and `adapt_program` appear nowhere in
  `src/` or `spec/specification/`. The full suite passes.
- **Models.** Haiku: deletions. Sonnet: documentation. Opus/high: review.
- **Closes.** No new debt.
- **Results (2026-12-09).** Done. The done-when is met: `checked_types`, `lowering_view`
  and `adapt_program` appear nowhere in `src/` or `spec/specification/`, and the full suite
  passes with `CINDER_CORE_VERIFY=1`. Both goldens are unchanged.
  - **Names.** `core::gap` is `core::emission_gap`, `core::adapted_program` is
    `core::emitted_program`, `core::adapt_options` is `core::emit_options`,
    `hir::lower_adapted_program` is `hir::lower_emitted_program`, and the emitter's
    `program_adapter` class is `program_emitter`. `emit_test`'s program is the module
    `emit_test`. Comments that described the adapter as a stage of its own now name the
    emitter. No include of an adapter header was left. The `adapter` names that remain in
    `src/` are a `for` loop's iterator adapter (`iterator_loop_dispatch::adapter_decl` and
    its neighbours) and references to this plan by name.
  - **Documentation.** Chapter 62 describes the core as the representation between the
    checker and HIR, with the checker's tables private to it, and names
    `lower_emitted_program`. Chapter 63 describes value slots through `checker::accept` and
    `checker::fits` in place of the deleted `value_slots_hold`. Chapter 65 says what
    `comptime_program` emits. Chapter 70 says no stage after the checker reads its tables,
    and uses the new names. The `05-implementation` README needed no change.
    `unified-checker-plan.md` marks phase 12 done, adds phase 13 to its table, gives each
    Remaining row the stage that closed it, and has "Phase 13 results". Todo items 38 and 81
    were already resolved by S4; item 62 now says the emitter, not the adapter, refuses
    `await yield` outside a task.
  - **Review fixes.** Todo item 106 and corpus 250 still named the adapter; chapter 66 said
    lowering reads the checker's results, and now says the program facts. Chapter 70 says
    that later stages use AST declarations as identities and read a few declared facts from
    them, and lists the bound table among the facts. The Phase 13 results in
    `unified-checker-plan.md` say that S2 also changed the core golden, and give the
    function counts (2832 of 2851).
  - **Not met.** Nothing in S9. From S7, 11 implicit generic templates still do not build
    (todo items 99 to 101).

### S10. Inferred bounds for implicit generics

S10 makes an implicit generic's template a checked template with bounds, so the 11
implicit-generic templates that S7 left open build and the verifier checks their calls. It
implements the rule drafted in chapter 4, "Bounds of implicit generics". Status: done, 2026-12-14.

- **Rule.** An unannotated parameter gets a bound from each use in the body that names a trait
  or category operation: operators, literals, numeric casts, interpolation, iteration,
  indexing, a method call that exactly one trait in scope declares when no inherent method has
  that name, and a call to another implicit generic (that function's bounds on the argument). A use that implies no bound (a
  field read, a method no trait declares, `static for` over `T`'s members) leaves the
  function checked per instance, and only that class keeps `checked_per_instance`. A call is
  checked against the inferred bounds at the call site, so a missing operation is reported
  there with the use that implied it.
- **Scope.**
  - The probe that checks an implicit generic once for its template records each bounded use
    as the checker already does for an explicit `where` bound (`bound_method_call`, category
    bounds), and collects them into the function's bound list. The list is part of the
    implicit signature, so a caller reads it without the callee's body.
  - A call to an implicit generic is checked against its list in the same pass that checks
    an explicit bound (`check_bounds.cpp`). The diagnostic names the use that implied the
    bound. The note that points into the instance stays for the per-instance class.
  - A literal combined with an unannotated parameter keeps the parameter's leaf open and is
    typed by it under a category bound. This closes todo 100. The default to `int32` applies
    only when no bound fixes the leaf.
  - An empty list literal in a template records its `from_array` conversion with the
    element leaf left open, and an element type that no use fixes is reported at the
    declaration. This closes todo 101.
  - Recursion and mutual recursion contribute no bounds from the recursive call, so the list
    needs no fixpoint. A body that needs more is reported at a call to the recursive function.
  - The emitter builds the template with the bound list in `function::bounds`. The verifier's
    B1 to B3 check the template's calls and the calls to it. `checked_per_instance` is set
    only for a function with a use that implies no bound.
  - Instances are unchanged: each is still checked again with the argument types, as today.
- **Done when.** The corpus programs 096, 097, 118, 121, 122 and 128 build as templates
  under `CINDER_CORE_VERIFY=1`, and `k_allowed_template_gaps` lists no implicit generic whose
  uses all imply bounds. `core_corpus_test` builds every template except the `static for`
  class and the per-instance class, which are listed by cause. The full suite passes. Neither
  golden changes unless the difference is a diagnostic that moves from the instance to the
  call, which is reviewed.
- **Tests.** Each new test is first seen to fail with its fix disabled. Semantic-check
  fixtures cover: each use that implies a bound; a call with a type that lacks the operation,
  checked at the call with the use named; an implicit generic that is never called and is now
  checked; a use that implies no bound and stays per instance; a call through another
  implicit generic; recursion. Verifier tests cover B1 on a call to an implicit generic. A
  codegen corpus program with `# expect:` runs an implicit generic at two types.
- **Risks.**
  - A body the old per-instance check accepted can be rejected, where the checker reads a
    use as a bound the argument cannot meet but the instance never reached it (for example a
    branch that is dead at that type). The standard library and the corpus are the check, and
    a rejected program gets a `where` bound or an annotation.
  - Diagnostics move from the instance to the call. The inference diagnostics golden may
    change for those programs. Each change is reviewed.
  - A method call that more than one trait declares, or whose name an inherent method shares,
    implies nothing, so the function falls back to per-instance checking. That keeps valid
    programs working and is stated in the chapter. A common name such as `len` or `next` has
    an inherent method somewhere in most programs, so a function that calls it is usually
    checked per instance.
- **Models.** Opus/high: implementation and review. Sonnet: chapter 4, chapter 63 and chapter
  70 text.
- **Closes.** Todo items 99, 100 and 101, and the S7 results line "11 implicit generic
  templates do not build".
- **Results (2026-12-14).** Done, with the differences below. Corpus 096, 097, 118, 121, 122
  and 128 build as templates under `CINDER_CORE_VERIFY=1`, and `k_allowed_template_gaps` lists
  only the `static for` class and the per-instance class. `core_corpus_test` builds 451 of
  461 templates and 2881 of 2891 functions; before S10 it built 431 of 450 and 2832 of 2851,
  and on that same corpus S10 builds 442 of 450. The 10 that do not build are the 8 of the
  `static for` class and 2 of the per-instance class (`dup` and `measure` in corpus 319, which
  reach `extend` methods). Templates with bounds went from 191 to 209. Both floors are raised. Neither golden changed. The full suite
  passes.
  - **Rule.** The probe notes each use of a parameter's leaf (`checker::note_probe_use`):
    operators, comparisons, `~`, literals, numeric casts, interpolation, a method call that
    one trait with no type parameters declares and no inherent method shares the name of, and a
    callee's bounds. A numeric conversion implies `numeric_convertible`, a category concept in
    `std.traits` whose members are the `numeric` types and `bool`. A use no bound
    describes is noted too (`note_probe_unbounded`), and so is a deferred decision on a leaf
    that none of these account for. `checker::infer_implicit_bounds`
    (`check_implicit_bounds.cpp`) builds the bound list; an operator trait is dropped when the
    parameter has a category that answers it, and `numeric_convertible` is dropped beside a
    number category. The leaves are unified with the synthetic parameters, which
    keeps a literal from defaulting them (todo 100) and lets the template name the deferred
    `from_array` (todo 101). The body is checked again under the bounds after the module's
    implicit signatures exist (`checker::run_implicit_rechecks`). A call checks its argument
    types against the list before naming the instance (`checker::check_implicit_call_bounds`),
    and the diagnostic names the use. The emitter appends the bounds to `function::bounds`.
  - **Flags.** `checked_per_instance` is set only for the per-instance class. Every implicit
    generic gets the new `function::ownership_per_instance`, because no `copy` bound is
    inferred and `def dup(x): (x, x)` must stay valid for a `copy` argument. The verifier's
    bound rules check a bounded implicit generic's template; ownership is checked on its
    instances.
  - **Differences from the rule.** Unary `-` and `not` imply no bound, since the core has no
    bound dispatch record for a unary operator (todo 109). Iteration and indexing imply no
    bound, since the checker resolves them through the receiver's shape (todo 110).
    Interpolation with a format specifier implies no bound. An implicit generic declared
    inside another function, or first checked on demand for a call, is checked per instance.
    If the second check fails where the probe found no error, the function falls back to
    per-instance checking, so a program valid before stays valid in that case. The bitwise
    and shift operators, compound assignment, an `as` cast and calling a parameter as a
    function reach per-instance checking this way, since the probe notes no bound for them.
    Chapter 4 states these.
  - **Conversions and inherent methods.** The first version of S10 rejected two kinds of
    valid program at the call. A numeric cast implied `numeric`, so `def to_int(b) -> int64:
    int64(b)` called with `true` was rejected, though `int64(true)` is valid. A method that one
    trait declares implied that trait, so `def dup(x): x.clone()` called with a type that has
    an inherent `clone` and no impl of the trait was rejected. Two rule changes fix both. A
    numeric conversion implies `numeric_convertible` (the `numeric` types and `bool`), which the
    template check's conversion test already accepts. A method name implies its trait only when
    no inherent method of that name is in scope: an `extend` method anywhere in the program,
    since an `extend` method needs no import, or one of the compiler's own
    (`checker::has_inherent_method_named`). Otherwise the function is checked per instance, so
    duck-typed code such as a user iterator's `next` stays valid. Chapter 4 states both rules.
  - **Diagnostics.** `double(true)` with `def double(x): x + x` is reported at the call
    ("`bool` does not satisfy `add`, which `double` needs for `+`") instead of inside the
    instance; `check_test`'s expectation for `report_bool_arithmetic_deferred.cn` changed.
  - **Review fix.** A call from a generic body checks the caller's type parameter against
    the callee's inferred bounds after the body's check is over, so the facts a `static if`
    around the call added were lost, and `static if implements[T, add](): twice(v)` was
    rejected. The call now keeps the `static if` facts and domains it was made under. The
    help on a failed call no longer suggests `impl add for bool` for a builtin type, and for
    a caller's type parameter it suggests the `where` bound. The review also found todo 111:
    an inferred bound is a trait name resolved in the function's module, so a module's own
    `show` or `add` takes the standard trait's place, as it already did for interpolation.
  - **Tests.** `check_test` has seven fixtures (`accept_implicit_generic_bounds`,
    `reject_implicit_generic_bound_at_call`, `reject_implicit_generic_bound_through_call`,
    `reject_implicit_generic_uncalled_body`, `accept_implicit_generic_per_instance`,
    `accept_implicit_generic_bool_conversion` and `accept_implicit_generic_inherent_method`); the
    first covers recursion and a call under `static if`, and also checks that each of its
    functions is emitted as a template checked against the bounds its uses imply, since a
    clean check alone also passes when every function falls back to per-instance checking. `verify_test` checks B1 on calls to and
    from a bounded implicit generic. Corpus 318 (`# expect:`) runs implicit generics at two
    types each, and corpus 319 (`# expect:`) runs a conversion of a `bool` and two `extend`
    methods reached through implicit generics. The two rule changes were each seen to fail
    their fixture and corpus 319 with the change disabled. Corpus 122's `use_it` now shows a B1 violation, listed under todo 106.

## Debts by stage

Every Remaining-table row from phase 12 is either closed by a stage or kept out of the phase.

| Remaining row | Stage |
|---|---|
| `checked_types`, the adapter and the lowering view exist | S1 (readers), S3b (structure) (done) |
| The place function decided by the adapter | S5 (done) |
| The task type of an `async def` | S6 (done) |
| The `std.fmt` helpers interpolation calls | S6 (done) |
| Conversions `compatible` accepts (item 38, `T` as `&T`, `&mut T` as `&T`, `string` as `str`) | S4 (done) |
| About 100 templates do not build | S7 (done except 11 implicit generics), S10 (done) |
| The verifier does not check bounds or exhaustiveness | S8 (done) |
| The drop schedule is keyed by AST origins | S2 (done) |
| `+=` on a `string`; compound assignment to an operator-impl type has no record | S5 (done) |
| Block `static for` with no run-time form | S7 (done) |
| A part of a list static rebuilt at each read; borrow of a static read rejected | S5 (done) |
| Copies of a generic lambda share AST keys in an unrolled `static for` | S2 (done) |
| Destructuring `for` head over a borrowed collection of `copy` elements | S5 (done) |
| Rigid check on top of `compatible`; recursive generic call skips it | S4 (done) |
| `static if implements[T, copy]()` narrows nothing | S7 (done) |
| A function the adapter cannot build uses its signature's summary | S7 (reduced to the allowed class) |

## Debts not in this phase

These rows do not depend on the redesign and stay open.

- A borrow through a reference held in a local's field is treated as a borrow of the local.
  This is a question of ownership-check precision.
- `await` of a task whose error `errors()` lent panics at run time. The fix needs the error
  list to record which task each borrow came from.
- A task result that is an array of droppable elements, `?` on a reference (item 52, which
  needs a specification decision), `c.errors()` as a receiver in a task (item 82), and the
  task-borrow diagnostic notes.
- `resolve_value_arg` leaves an integer outside the polynomial fragment unknown (chapter 33's
  conformance gap).
- Summaries record no moves of parameters. A by-value argument is moved at the call, which is
  what the caller needs.

## Risks

- **Emission drift.** A function emitted for compile-time code could differ from its run-time
  emission if its records change between the two. Today `CINDER_COMPTIME_VERIFY` covers the
  same risk. S3b compares the printed core of both emissions in test builds until it has no
  differences. A function whose leaves compile-time code defaulted early keeps those
  defaults. That is today's behavior, and this phase does not change it.
- **Stale references.** The emitter reads live checker tables and calls checker queries that
  can insert into them or intern types. It must copy a record out before calling a query,
  which is the same rule as for the VM's `locals_`. `type_table` stays a deque.
- **Templates newly checked.** S7 checks bodies that only their instances were checked
  through before. Some standard library code will be rejected and need changes.
- **Snapshot change.** The decision snapshot is replaced by the core snapshot in S3b. A
  decision that the core does not show, such as the type of a subexpression folded into a
  conversion, is no longer pinned. The S0 golden should be reviewed against the old one once,
  for coverage.
- **Diagnostics.** Feature gaps become checker diagnostics, and conversions move into
  `accept`. Both can change the order or text of messages. The inference diagnostics golden
  must not change without a reviewed reason.
- **Size of S3b.** It touches the checker, the VM interface, the driver and the tests at once.
  The S0 golden and the transition check are what keep it reviewable. If it cannot land green
  in one step, the compile-time path can move first and the run-time path second.
- **Verifier findings.** S8 may report real violations in the corpus or the standard library.
  They go to the known list with a todo item, so the phase is not blocked on them.

## Open questions

- **Decision maps.** This plan keeps the checker's per-node maps as private working state. A
  later phase could have inference build core directly, which removes them. Doing that is
  worthwhile only if the record-then-emit step keeps causing defects.
- **Instances from the template's core.** Building an instance by substituting its template's
  core would remove the AST clones. Per-instance decisions with no template form block this
  today. The question can be revisited after S7 shows how many remain.
- **The transition check after S3b.** One option deletes it once it reports nothing. The
  other replaces it with a debug assertion that no record of an emitted function is written
  again. The assertion is stricter but needs a map from node to function.
- **Where the emitter lives.** `src/semantic/emit_*.cpp` is proposed. A separate
  `src/elaborate/` target would keep the checker's library smaller and needs the same split
  as S3a.
- **The allowed class in S7.** A `static for` over a type-parameter-dependent iterable is left
  elaborated per instance. If it should be checked in the template too, the core needs a form
  for a loop body typed per iteration, which this plan does not design.
- **Verifier independence.** S8 writes its own satisfaction and coverage checks. Sharing a pure
  function with the checker would mean one implementation, at the cost of the verifier's
  independence. This plan prefers independence.
