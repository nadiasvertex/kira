# 62. Compiler Structure

**Status:** Implemented

The layers of the reference compiler, in the order a compilation passes through them, and the data each layer hands to the next.

## Overview

The compiler is a single process that takes a set of source files and either runs a program on the bytecode VM or builds a native executable through LLVM. Between the source and either backend there are three representations: the AST, the typed core the checker emits, and HIR, a typed tree that both backends consume. The checker's own records, tables keyed by AST node, stay inside the checker; the stages after it read the core and a small set of whole-program facts.

```
source files
   │  parse (per file)
   ▼
AST ──► static-if import folding ──► module graph + name resolution
   │
   ▼
type checker ◄──► compile-time execution (core ──► HIR on the bytecode VM)
   │  emits the typed core, plus facts: types, shapes, drop plans, classes
   ▼
typed core
   │
   ▼
ownership check (on the core)
   │
   ▼
HIR lowering ──► HIR passes (references, tail calls, inlining, ...)
   │
   ├──► bytecode compiler ──► bytecode VM            (cinder FILE)
   └──► LLVM codegen ──► object file ──► link        (cinder --compile FILE)
```

## Layers

### 1. Driver (`src/driver/`)

- Reads the command line, adds the standard library's `.cn` sources to the session, and runs each stage below. The standard library is compiled from source in every session, under the same rules as user code.

### 2. Parser (`src/parser/`)

- A hand-written lexer and recursive-descent parser produce one AST per file.
- The lexer synthesizes `INDENT`/`DEDENT`/`NEWLINE` tokens from indentation.
- The parser never stops at the first error; it inserts error nodes and resynchronizes, so later stages see a structurally valid tree.

### 3. Import folding

- `static if` blocks that guard `use` declarations are evaluated before the module graph is built, so the selected imports become ordinary top-level items.

### 4. Module graph and resolution (`src/semantic/analysis.cpp`, `resolution.cpp`, `scopes.cpp`)

- Files are grouped into modules, module boundaries and imports are validated, and a scope tree and symbol table are built.
- `build_program_index` (`program_index.cpp`) lists each module's declarations and each file's imports. An import is stored as the absolute path of the declaration it stands for, with `super` and every `pub use` already followed, so later stages see one form. The index is built once: the validation passes read it (`module_graph`), and the checker takes it over.
- Types, values, type parameters and associated types live in separate namespaces.
- A `use` inside a function is not part of the scope tree: the checker brings its names in when it reaches the statement (step 5).

### 5. Type checker (`src/semantic/check*.cpp`, `src/semantic/infer/`)

- Resolves every name, infers and checks every expression's type, resolves every call to a specific function or instance, checks trait coherence and bounds, and discharges proof obligations.
- It records each implicit conversion where it accepts a value, so the core it emits states every conversion.
- It runs compile-time code as it goes, emitting the core of each function it runs, and emits the core of the whole program once checking has found no error ([The Typed Core](70-the-typed-core.md)).
- See [Type Checking and Inference](63-type-checking-and-inference.md), [Proof Solving](64-proof-solving.md), and [Compile-Time Execution in the Compiler](65-compile-time-execution-in-the-compiler.md).

### 6. Ownership check (`src/core/ownership.cpp`, `src/semantic/ownership_check.cpp`)

#### How it works

- `core::check_ownership` builds a small control-flow graph of ownership events from the core for each function, lambda body and task body, and `semantic::ownership::check_graph` enforces use-after-move, borrow exclusivity, and loan lifetimes on it without annotations ([Ownership and Borrowing](../02-intermediate/14-ownership-and-borrowing.md)).
- Every function in the core is checked once: user code, the standard library, generic templates, and impls made by a `deriving` clause or an item splice.
- A diagnostic in a derived impl is placed at the `deriving` clause, with a note that says so.
- Its maybe-moved facts also decide where drops and drop flags are needed: `hir::compute_drop_schedule` reads the same graphs (`core::ownership_graphs`).
- A function the emitter cannot build yet (an unbuilt template, or an emitter gap) is not ownership-checked; an unbuilt template's instances are built and checked, and only instances run.
- The test fixtures that lower programs (`src/testing/stdlib_fixtures.h`, which the storage, HIR and LLVM tests use) run the same check before lowering.

#### Loans and writes

- Places are the core's places, so a loan is rooted at the deepest field path it borrows (`p.a.b`, stopping at a dereference, an element or a variant payload), and borrows of different fields of one local do not conflict.
- A lent `self` is a reference: a method that moves a part that is not `copy` out of it is rejected in every body, including a generic body over `T`.
- A `crew` body holds the borrows of every task spawned into it until the crew ends.
- The check also rejects a write, `&mut`, `mut self` call, or move through a `static`, and a `&mut` or `mut self` call on a `let` binding or on a name a pattern binds to a value it owns.
- Any write, `&mut`, or `mut self` call that reaches its target through a `&T`, a `*T`, or a shared view is rejected too; a `*mut` along the way makes what it points at writable again, and a raw pointer carries no borrow.
- Each loan records what carries it, so a conflict names the closure that holds a capture's borrow even when a call result keeps it alive.

#### Captures and operators

- A lambda that is not `move` borrows each captured value that is not `copy`, mutably when its body changes it; its body may not move a capture out.
- A task block moves in a capture its body consumes or writes through as a `&mut`, and borrows any other.
- The emitter decides these capture modes from the built body (`body_builder::settle_captures`).
- A binary operator that dispatches to a user impl borrows its left operand and moves its right one when the impl's `other` parameter takes it by value ([Operator Overloading](../02-intermediate/20-operator-overloading.md)).

### 7. HIR lowering (`src/hir/lower_core*.cpp`)

- Lowering turns each core module into HIR, through `hir::lower_emitted_program` (the driver, which runs the ownership check over the core first) or `hir::lower_program`: a tree in which every node carries a concrete type, every call names its target, and generics, operators, method calls, `for` loops, contracts, and drops have been made explicit.
- Lowering reads the core, and from the program facts only the type table, the aggregate shapes and the drop plans, plus the drop schedule built from the ownership graphs.
- Lowering fails closed: a construct it cannot lower is reported, never skipped. A construct the compiler does not build yet is reported as such; any other refusal is reported as an internal compiler error.

### 8. HIR passes (`src/hir/`)

- Make every borrow and dereference explicit, mark tail calls, compute lambda captures and generator state, check per-frame stack budgets, find the modules a program reaches, and inline small functions.
- These run once, before either backend, so both backends see the same program.

### 9. Backends

- The bytecode compiler and VM ([HIR and the Bytecode VM](66-hir-and-bytecode-vm.md)) and LLVM code generation ([LLVM and Ahead-of-Time Compilation](67-llvm-and-aot.md)).
- Both compile the HIR storage form and read every layout from `src/runtime/value_layout.h`.

## Type layouts

- The checker also records the concrete fields of every struct instance and the concrete payloads of every sum instance (`shapes`, `src/semantic/aggregate_shape.h`, which later stages read through `core::program_facts`), with generic arguments substituted.
- `src/runtime/value_layout.h` computes byte layouts from them: inline members with offsets and padding, array strides, sum tag and payload offsets, and a diagnostic naming the field path of any type that contains itself by value.
- These are the only layouts: both backends, compile-time value conversion, `size_of`/`align_of`, and the frame budget all read them.
- Every value is inline bytes; only a type's own heap owner (a `list`'s buffer, a `shared` block, a closure environment, a coroutine object) allocates.

## The storage form

The storage form is what both backends read. HIR is lowered to it and verified before either backend sees it.

### Parts

- `src/hir/` also holds a storage form that states where each value lives: `storage.{h,cpp}` defines slots, places (a slot plus member, element, payload, dereference, or descriptor `length`/`data` projections), and the operations that build, copy, move, call into, and end them; `abi.{h,cpp}` classifies each type as zero-sized, scalar, address, handle, descriptor, or aggregate and derives internal signatures in which an aggregate result is written through a caller-supplied address; `storage_lower.{h,cpp}` lowers straight-line HIR into the form, forwarding destinations into constructors and calls; and `storage_verify.{h,cpp}` checks initialization, projections, transfers, storage lifetime, signature agreement, result completeness, and ownership.
- `storage_program.{h,cpp}` prepares a whole program in the form (layouts, lowering, verification); the driver and compile-time execution both call it.
- The bytecode compiler's `storage_compile.{h,cpp}` (chapter 66) and the LLVM compiler's `storage_codegen.{h,cpp}` (chapter 67) read the form.
- They are the only backends; `hir::prepare_storage_program` (`storage_program.{h,cpp}`) lowers and verifies the whole program for the driver and for compile-time execution (`CINDER_STORAGE_DUMP=1` prints a function the verifier rejects, and `=all` every function).

### Control flow

- The form expresses `if`, `while`, `break`, `continue`, and early `return` as structured markers in a flat operation list (`if`/`else`/`end_if`, `loop`, `block`, `exit N`); the verifier joins initialization and drop state where paths meet and requires a loop body to end in the state it began with.
- `never` has a zero-sized layout, and a call that returns it (`panic`) is followed by `unreachable`, which ends the path: the verifier accepts it only after such a call, or marked `covered` after the last test of patterns that cover every value (rule M1 of the core verifier), and checks nothing on the path past it, the bytecode compiler emits a panic there as a backstop, and LLVM emits `unreachable`.
- A branch whose value is `never` writes nothing to the destination the other branches write.
- The body's trailing expression statement is the value the function returns (HIR types a trailing `match` or `if` with the result type), lowered as a `return` of that expression, unless every path through it already leaves, in which case it stays the statement it is.
- `and` and `or` lower to a conditional, so the right side runs only when the left does not decide the result.
- A contract the checker could not discharge (`hir_contract_check`) is a `check` operation on its `bool` condition, naming which promise it tests (`check_kind`); both backends panic with that promise's reason when the condition is false. HIR binds an invariant's `self` after a field write as a shared borrow of the written object, so the check reads the object where it is.

### Drop flags and joins

- A value moved on only some paths is governed by a drop flag (a `bool` frame local named `<drop flag>` that HIR writes): where one path holds the value and the other does not, the verifier keeps the value as maybe-held together with the flags whose constant values tell the paths apart, and an `if` on such a flag restores the held state on its `then` side and the empty state on the other. Writing a flag forgets what it told, a maybe-held value may not be overwritten or ended, and a return while one is still maybe-held is a leak.
- Where one path still holds a value and the other dropped it in place (a `while let` whose body breaks after dropping its subject's temporary, and whose failed pattern leaves the loop with it held), the join keeps it maybe-held under the flags that tell the paths apart.
- Where paths meet, a structure or tuple that owes drops settles member by member, so a struct whose optional fields are each dropped under their own `if` joins cleanly, and a part whose variants a test narrowed is not folded back into a whole value.
- A tuple's drop plan lists its droppable members by position (`"0"`, `"1"`, as ownership paths name `t.0`), and HIR, the verifier, and the task-result drop match them by position rather than by name. An array of length zero owes nothing.

### Drop calls

- The drop calls HIR synthesizes (`hir_call::is_drop`) stay calls on the address of a place, typed with the `drop`'s declared return type, or the one the checker inferred when it declares none; the verifier reads them against the checker's drop plans, so that each value's own drop and each droppable field's drop runs once, nothing is used after its drop, a replacement is written only after the old value's drops, and nothing droppable leaves its slot still owing a drop.
- A result that is a sum with droppable payloads is dropped by a tag test per variant that owns drops, each directly in its `if`; a fallible task holds its outcome as `result[T, E]`, dropped the same way, and a sum inside a larger result first moves to a slot of its own.
- A result that is an array of droppable elements is refused by name in the task's step.

### Raw memory and `uninit`

- Raw memory is expressed with a `pointer_offset` computation (`p + i * stride`, the stride being the element's size under the concrete layouts) followed by a dereference, so `p[i]` is a slot of inline bytes whatever the element type, and an array at a constant index is an `element` projection.
- Behind a raw pointer the verifier follows chapter 38 rather than the reference rules: a read moves or copies the value out and leaves the slot untracked, a write never drops the old value, and a drop call on a value there is accepted without tracking.
- An array whose elements need a drop is dropped by a loop HIR writes over a raw pointer to its first element (`container_data` with `takes_elements`), after which the array is given up by a `forget` operation, which the verifier treats like `drop_in_place` and the backends emit nothing for.
- `uninit` storage is zeroed by a `zero_fill` operation when it is made; the verifier allows it only on `uninit` and counts it as a write.
- An `uninit[T, N]` buffer is indexed like an array, but every index, constant or not, is checked against `N` and reaches its slot through the buffer's address, so the slot is raw memory under the chapter 38 rules.
- Moving a value out through a raw pointer leaves the pointer itself as it was.
- `ptr_cast` of a reference copies its address into a raw pointer, which the verifier accepts when the pointer is writable only if the reference is.
- A variable read through `ptr_cast`, which has no HIR node, is copied into a temporary of the cast pointer type.

### Value construction

- A value is built where it ends up: constructors, tuple and array literals, sum payloads, `if` and `match` branches, blocks, calls (direct, indirect, and generic instances), `?`, and `or else` all receive the destination place, so none of them builds a temporary and moves it. An assignment is the exception: the replacement is built apart, the old value dropped, and the replacement moved in.
- The failure arm of `x?` returns the operand itself in HIR; when the operand type is not the function's result type (the success types differ), the lowering rebuilds the failing variant in the result from the operand's payload (`err`, or `none`).
- A part of a value under construction that needs a drop is noted once it is built (`partials_`), and a `return` inside the construction (the failure arm of a later `?`) drops those parts first, newest first; `break` and `continue` inside such a construction are refused. When a variant is published over leftovers of another variant (the parts a failed construction wrote before the failure arm wrote its own payload), the verifier drops those leftovers from its state if none of them owes a drop, and reports a leak otherwise.
- An array literal whose elements are all one literal (a reified `[v; n]` static is spelled out this way) is built like a fill: the first element, then `replicate`. Any other literal writes each element, and the verifier tracks every element written, however long the array; an array with fewer elements written than it holds is incomplete without a scan.
- An array fill `[v; n]` builds `v` into element 0 and then a `replicate` operation copies element 0 over the rest; the verifier requires the source to be element 0 of the destination, written, and `copy`.
- A field, element, or constant index of a value that is not a place is read from a temporary built for the statement, and so is a called function value that is not a place, which drops at the end of the statement.

### References and temporaries

- A binding that a pattern reaches through a reference (an arm of a `match` on a `&mut option[list[T]]`) is not a copy: the lowerer records it as a name for the payload's place (`subjects_`), so a write through it changes the referenced value (chapter 3) and nothing moves out from behind the reference. A subject reached through a reference (`match &h.hook`, whose place folds to `h.hook`) is recorded as borrowed (`borrowed_subjects_`), and so is a binding read from one, so its bindings name places even when the folded place has no dereference step; a call through such a binding reads the `fn` value at that place.
- `*r = v` drops the old value through the `&mut` and then moves the replacement in; the verifier accepts a drop through a `&mut` only when the next operation, past `storage_dead` and drops of the target's parts, writes the same place.
- A drop through a `&mut` is accepted when the next write is to the target or a place that contains it (`self.cur = @none` after HIR drops `self.cur`'s payload), and the search for that write steps out of an `if` it was found in (past the `else` side to the `end_if`).
- The temporaries a destructuring `let` reads its subject through (`runs[i]` is `*at_ref(...)`) last as long as a named local would, since the bindings read through them.
- A dereference of a borrowed temporary (`*{ let <borrowed> = e; &<borrowed> }`, which HIR writes for a field of a computed value such as `mk_pair(5, 6).left`) names the temporary itself, so moving the field out moves it out of a slot that owns it rather than from behind a reference; the block's `let`s run in their own region so the enclosing expression's temporaries outlive them.
- The temporaries of an enclosing expression that were made inside that loop also end there (an inlined call's argument `let`s in `f(x) or else break`); a jump past one that still needs a drop is refused.
- A computed `match` subject ends before a `break` or `continue` leaves the loop it was made in, and a `while let` subject ends after its loop.
- The storage of a `while let` head lasts until the enclosing loop's scope ends, or until the function returns when no loop encloses it, so the drops HIR writes after the loop still find it.
- A `while let` whose subject needs a drop (a `for` over values that need a drop arrives as one) tests the variants as a `let else` does and leaves the loop where the pattern fails.

### Closures and function values

- A lambda lowers to a `make_closure` operation that builds the `fn` value `{entry, env, glue}` in its destination, plus two more functions in the module: the body, which takes the environment as a hidden first operand and reads each capture from an environment slot at its byte offset (`env_indirect` when the capture is a reference), and, when the environment is not empty, drop glue that drops the owned captures in reverse capture order and then runs `release_environment` to free the block.
- A named function used as a value lowers the same way, with an empty environment and no glue: its entry is a forwarding function (`<enclosing>$fn<N>`, made once per function per module) whose body calls the named function with its own parameters and returns the result.
- A capture is a copy, a move, or a reference (`capture_kind`).
- A zero-sized capture takes no bytes and is not copied, so a closure whose captures are all zero-sized has an empty environment. A zero-sized value that needs a drop is still owned: a `move` capture of one gives the closure drop glue even when the environment has no bytes, and the glue runs the value's drop.
- The same holds for a generator or task parameter, an `async:` block capture, and a by-value call argument: the value moves into the callee (`move_into` in the storage form, with no bytes copied), which drops it once. A lent zero-sized capture passes nothing.
- The verifier refuses to move a value out of an environment slot, and checks capture offsets, alignment, and the signatures of the entry and the glue.
- A call through a `fn` value reads its entry and environment from the value's bytes, and `drop_in_place` of a `fn` value runs its glue.

### Patterns

- `match`, `while let`, and `let ... else` lower to `test_variant` operations (`dest <- source is @variant`, a `bool` read from a sum's tag) and ordinary comparisons, nested so that a payload or a literal is read only inside the branch that confirmed its variant.
- The arms of a `match` are one chain inside a `block`. A test that fails falls through to the next test, and an arm that ends leaves the block, so each arm body, guard and failure path is emitted once and the operations grow with the size of the source.
- Every position that takes a pattern is lowered by the same functions (`select`, `require`). Where the checker showed that the patterns cover every value, the last test is left out when nothing has to learn from it; otherwise the path after it ends in `unreachable covered`.
- A subject that is a local is used where it stands, a computed subject is built in its own slot, a destructuring `let` reads its parts from its subject in place when the subject is a place (so binding `copy` parts of `*r` does not move out of the reference), and a `while let` rebuilds its subject on every iteration and leaves the loop when the pattern fails.
- A binding is the `let` that HIR already placed in the arm, so it copies or moves the payload out of the sum's bytes; the verifier lets a payload leave a sum, and then the sum can no longer be read whole. A sum that needs a drop may lose a payload only where an `if` on its `test_variant` flag showed the variant (see below).
- Constructor, literal, tuple, struct, wildcard, and or-patterns are lowered.
- A sum that owes drops can be matched with any of these; each tag test is the `if` itself, not a flag set in nested branches, so the verifier can narrow the sum to the variant on each side. The sum tested may be a payload or member of another sum whose variant is already known, so the verifier narrows along a path: it splits each whole value on the way into its parts, narrows the inner sum, and still accepts a tag test of a sum so split.
- A match on a part of a value (HIR's drop glue for a sum nested in a sum) names that part through the subject's symbol. At a join, sums that differ only in the variants they may hold merge at any depth, and a sum that one path split and the other did not merges as a whole sum when the split one still has all its payloads; what the nested tests learned is forgotten and the tests after the join learn it again.
- HIR already writes the drops of a sum as a `match` over its variants with `drop` calls on the payload places, and an arm that binds a payload moves it out and drops the rest, so no operation is added. Where two paths of a sum that owes drops meet, the variants it can still hold are merged, and a path that owes nothing on both sides leaves the slot empty.
- An arm may have a guard: the pattern is tested, the names the guard reads are bound, and the guard decides between the body and the next test. HIR places the moves and the drops of an arm after its guard, so a failed guard leaves the subject whole.
- An or-pattern whose alternatives bind names binds them into the same slots at each alternative; a name for a part that is not copied holds its address there. With a guard, each alternative that matches runs the guard, and the next alternative is tested when it fails.
- A tuple pattern or an array pattern on a fixed array tests the array's elements, and a pattern can move an element out of an array: the verifier splits the array into its elements, as it does a tuple. An array pattern on a list or a slice tests the length first and reads the elements through the data pointer.
- A `str` literal pattern copies the subject's descriptor and the literal's into two outgoing slots and calls `rt_str_eq`, whose `bool` is the test.
- A range pattern (`lo..hi`, `lo..=hi`, `lo..`, `..hi`) on a scalar is one comparison per bound, the lower first, each nested in the one before.

### Strings, slices and indexing

- A `str` literal is a `string_literal` operation: its decoded bytes are static data for the program's lifetime, and the operation writes the `{len, data}` descriptor into its destination, so no literal is ever allocated.
- A `str` or `slice` descriptor's two words are places of their own: `s.len` (a `usize`) and `s.data` (a raw pointer to the elements, `*byte` for a `str`), each projection carrying the type it is read as. `xs.len()` reads the length word (an array's count is a constant), `xs.as_ptr()` reads the data word or takes the address of an array, which the verifier accepts as a pointer to its elements, and `slice_from_raw_parts(p, n)` writes both words; the verifier counts a descriptor complete once both words are written.
- Indexing at a run-time index is a `checked_index` compute (the index against the length, both `usize`), a `pointer_offset` from the data word (or an array's address), and a place through the result; a constant index into an array stays an element projection. A range index checks `end <= len` and then `start <= end` with `checked_end` (an inclusive end is widened by one first) and writes the view's data and length words.
- `&mut xs[a..b]` is typed `&mut slice_mut[T]`, and on a type with its own `index_mut` (a `list`) it calls that method instead of slicing the value's bytes.
- The verifier requires an offset's stride to be the size of what its result points at. An element that needs a drop is refused at a run-time index, since reading it would move it out of the container.
- Indexing other than the two above is refused by name.
- Decoding the scalars of a `str` (`for c in s`) calls the runtime intrinsics `rt_str_scalar_at` and `rt_str_scalar_width` with the descriptor's data, its length, and the byte cursor.
- An intrinsic whose parameter is declared `&T` receives the address of the `T`.
- A `size_of` or `align_of` literal carries its question (`hir_literal::question`), and the storage lowerer asks it again of the concrete layouts, because HIR is lowered before compile-time code has settled every shape.

### Statics

- A reified static (an array, tuple, or `str`; HIR folds a struct static into its value) is a `global` slot. A module lists its statics in `storage_module::globals`.
- A static made only of literals, arrays, tuples, structs and variants is constant: `static_data.{h,cpp}` turns it into pieces, each a literal at a byte offset, and the backends store its bytes as data. Each backend decodes the literals itself.
- A static that owns memory (a collection), or that has a `str` in a packed struct, is not constant. A module with such statics gets a function named `static init` (`k_static_init_name`, which no source function can be named) that builds them; a program runs each module's static init once, in module order, before anything else.
- The verifier lets only the static init write a `global` slot, which starts unwritten there and must be complete at its return; elsewhere it starts written and nothing moves out of it. It also checks that the pieces of a constant static stay inside its layout and do not overlap.

### Return value optimization (NRVO)

- NRVO is a pass over each lowered function (`storage_nrvo.{h,cpp}`, on by default, off with `storage_lower_options{.nrvo = false}`). When every `return` of a function whose result is written through an address moves the same whole local into the result, the local's places become the result's, the moves and the local's `storage_dead` are removed, and its slot is deleted. The local qualifies when it is a `frame_local` of exactly the result type, holds no value on entry, is first written outside every `if` and loop, is moved only at the returns, has no address taken (a synthesized `drop` call excepted), and is not captured.
- A return that builds its value some other way, two different returned locals, a parameter, and a borrowed or captured local all keep the ordinary move.
- `storage_lowering::nrvo` records one decision per function with a returned local, with the reason when it was declined.
- The verifier's `normalize` drops stale member records under a whole value, so a loop that mutates a local built in the result compares equal at its ends.

### Frame size check

- The frame check (`storage_frame.{h,cpp}`) runs last in `lower_to_storage`, after NRVO. `plan_frame` adds up the `frame_local` and `outgoing_argument` slots of nonzero size, each at its layout's alignment and in slot order; parameters, the caller's result, globals, owner fields, closure environments, and coroutine frames belong to other storage and add nothing.
- No two slots share bytes, so a loop cannot grow its frame.
- A function over `storage_lower_options::max_frame_bytes` (the 1 MiB `k_max_frame_stack_bytes` by default) is refused with `frame_too_large`; the message gives the total, the limit, and the three largest contributors, and the span is the largest one's. The arithmetic is checked and reports overflow rather than wrapping.
- `storage_lowering::frames` holds the plan of each function that lowered. The bytecode compiler keeps its own 32-bit frame-offset check as a second line of defense.

### Tail calls

- A call HIR marks as a tail call (`hir_call::is_tail_call`) is a candidate in the storage form, and after NRVO `lower_to_storage` keeps the mark (`storage_op::tail_call`, dumped as `call.tail`) only where `is_safe_tail_call` admits it: a direct call whose operands and result are scalars or nothing, in a function that is not a step, a closure body, or the static initializer and does not return through an address, followed only by `storage_dead` ops and the return of the call's whole result. A scalar cannot hold an address into the frame, and nothing runs in the frame after the call, so reusing it is safe; a call that passes or returns bytes of the frame keeps the frame.
- The verifier applies the same rule to every marked call.
- The bytecode compiler emits `op_tail_call`, which reuses the VM frame; LLVM emits `musttail` when the callee's return type, calling convention, and parameter types match the caller's, and the `tail` hint otherwise.

### Generators

- A `generator def` lowers to two functions. The constructor is an ordinary function: a `make_generator` operation allocates the state block, copies or moves the parameters into it at the offsets the step assigned, builds the coroutine object (`runtime/coroutine.h`), and returns the handle.
- The step function `<name>$step` (`coroutine_step`) takes the state block as its environment and the resume index and coroutine as parameters. Every one of its slots, parameters and temporaries included, is a `coroutine_frame` slot at a fixed offset in the block, so a suspension saves and restores nothing and a borrow of a local stays valid.
- The step begins with `dispatch`, which jumps to the point after the suspension the resume index names (zero starts the body).
- `yield` becomes `suspend #k`, which consumes the item, stores its address in the object's value word, stores the resume index, and returns; each suspension is followed by `cancelled`, which tests for a cancel request and, if set, runs the body's unwinding to a `finish` and `return`.
- `finish` marks the coroutine done. `.next()` becomes `resume` (the step's status), a comparison with the suspended status, and then either `take` into the `@some` payload or a published `@none`.
- Dropping a generator is `drop_in_place` of the handle, which unwinds a suspended one and releases the object.
- The verifier requires each suspension point to be placed once, the dispatch to come first, step-only operations to appear only in a step, and the item type to match the generator's.
- A generator whose items need a drop can be defined but not read through `.next()`.

### Tasks

- An `async def` lowers the same way, as a task whose body is `yield result; return`; the scheduler treats a `suspended` status from a task as "result handed back" and finishes it.
- Inside a task, `await task` becomes `await #k`, a resume point that polls the awaited task (`rt_task_await_poll`) and, when it has not finished, stores the resume index and returns `pending`; the step resumes at the same `await` when the scheduler wakes it. The awaited task is a `coroutine_frame` slot, so it survives the suspension, and the step's cancel exit drops it before the other drops. After the wait the result is moved out with `take` and the task dropped.
- In an ordinary function, including the entry `async def main`, `await task` and `task.get()` call `rt_task_block_on` (on the io pool) and then `take`; `await` also drops the task.
- A `copy` result is read in place instead (`take` with `storage_op::shallow`, dumped as `read`): the item stays in the task, so `t.get()` can be called again. The verifier refuses a shallow read of anything that is not `copy`, which would give the item a second owner.
- Calls to `rt_task_*` and `rt_crew_*` borrow their handle arguments.
- A `yield` in a task builds its item at the task's item type (`T`, or `result[T, E]` when `E` is not `never`), so the failure arm of `?` rebuilds its operand at that type.
- The verifier requires an `await` to be in a step, to be placed once, to name a task as both awaiter and awaited, and to agree with the task's result type (`result[T, E]` when the error type is not `never`).
- `await par` and `await race` start each branch task, move the handles into one tuple local, and wait on the tuple as a whole: in a step, `await all #k` or `await any #k` (`wait_mode`) polls the tuple with `rt_task_await_all_poll` or `rt_task_await_any_poll`, which read its handles in place; in a plain function, `block_on_group all|any` blocks the thread (`rt_task_block_on_all` and `rt_task_block_on_any` calls are lowered to it). After the wait, each result is taken out through the tuple and each member dropped; a `race` also cancels the members first. The cancel exit of a group wait drops the members one by one, because HIR names each awaited task.
- An `on(pool)` block is a task of its own and lowers as any other task.
- A task keeps its result until it is freed. `t.get()` is `item d = &t`, a `&` of the kept result (`coroutine_item`, which loads the object's value word), so it can be read any number of times; `await t` moves the result out with `take`, after `rt_task_take`, which clears the record's keep mark and panics if `c.errors()` lent the task's error.
- A task whose result needs a drop owns that drop. Its step calls `rt_task_keep_result` before the handover, and past the handover it `take`s the item back into a temporary and drops it with synthesized calls (the type's own `drop`, then each droppable field in declaration order, or each droppable tuple member; a closure or a coroutine by `drop_in_place`). The runtime resumes the step there only when it frees a task that still has the mark ([Task Scheduler](69-task-scheduler.md)).
- A handle owes nothing for its result.
- A task block's capture that the task only borrows (`hir_param::lent`, listed in `hir_call::lent_args`) and that is not `copy` is passed as a shallow copy, and the constructor's parameter and the state-block slot that hold it own nothing (`storage_slot::owns_nothing`), so the owner keeps the value and the task never drops it.

### Crews

- A `crew` block is a `rt_crew_new` handle, a `rt_crew_spawn` per task, and a wait before `rt_crew_free`. `rt_crew_spawn(crew, task)` takes the task (the argument is moved) and returns the same handle, so only the crew itself is borrowed; a handle that is dropped while the crew runs leaves the task to the crew, since `drop_in_place` of a task uses `cancel_on_drop`. The wait is `await crew #k` in a step (`wait_mode::crew`, which polls `rt_crew_join_poll`) and `rt_crew_join` in a plain function.
- `await yield` is `await reschedule #k` (`wait_mode::reschedule`): it names no task, and polls `rt_task_yield_poll` with the task's own object, so the step returns `pending` once and the scheduler queues the task again.
- When the block's value is a task or a tuple of tasks, the cancel check after the wait releases those tasks, because no name owns them yet.
- A borrowed handle argument is read in place even when a later argument has effects.
- `c.errors()` reads each task the crew still owns: `rt_crew_task` names it in a local that owns nothing (`owns_nothing`), `item` borrows its outcome, and the `err` arm calls `rt_task_lend` and pushes a `&` of the payload, so the crew keeps the task and `get()` still works on it afterwards.
- When the cancel check after a `crew` wait fires, the parts of the block's value that are not tasks (the error list, when the block ends in `c.errors()`) are dropped by their drop plans, since no name owns them yet. The ownership graph has a cancel point after a `crew` wait, after `t.get()` and after `c.errors()` in a task, so the cancel exits HIR writes there drop what the task owns; `t.get()` on a local waits on the local itself rather than on a second name for it, and an `on(pool, task)` wrapper dropped before it runs releases the task it carries.

### Calls between modules

- Each takes a program of several storage modules, the entry module first, and compiles them into one unit with one function table: an entry-module function is named plainly and any other module's function `module::name` (`program_function_name`), so modules may share a function's name.
- A call names its callee's owner module (`call_target::owner_module`, from `hir_local_ref::owner_module`), or none for a function of its own module, and `program_callee_name` turns that into the table key; the drop calls HIR synthesizes carry the owner of the type's `impl drop`. The verifier checks a call into another module against that module's function when `verify_options::program` lists it, and takes it on trust otherwise.
- `hir/intrinsic_abi.{h,cpp}` holds the check that a call to a runtime intrinsic agrees with the runtime symbol (`src/intrinsics.h` marks which symbols build their result in caller storage; `src/runtime/result_out.h` has the layout constants those `_into` functions write).

### Tests

- The tests of both share `src/testing/storage_fixture.h` (a program lowered and verified; a fixture names companion modules with `# with: <file>` lines) and `storage_cases.h`, `storage_intrinsic_cases.h`, `storage_memory_cases.h`, and `storage_module_cases.h` (value, intrinsic, raw-memory, and cross-module cases with hand-computed expectations).

## Cross-cutting rules

- **Errors stop execution, not analysis.** A file with a parse error is skipped by later semantic stages so one mistake does not produce a cascade. A program with any error is never run or linked.
- **Diagnostics are part of the output.** Every stage reports what it expected, what it found, and how to fix it. Inference failures are explained from a retained record of constraints, not from whichever constraint failed last.
- **Whole-module compilation.** A module the program reaches is compiled in full, not only the functions it calls.
- **Module metadata.** After checking, the driver writes protobuf metadata for each module (`src/module_metadata.proto`) under `cinder-out/module-metadata/`, or the directory given by `--metadata-dir`.
- **Long tests are sharded.** `codegen_stress_test`, `cli_test`, `check_test` and `storage_codegen_test` honour Bazel's `TEST_TOTAL_SHARDS`, `TEST_SHARD_INDEX` and `TEST_SHARD_STATUS_FILE` through `src/testing/shard.h`: each shard runs the cases whose position modulo the shard count is its index, and without the variables every case runs. A case of the corpus is one program.
- **The compiler is built at `-O1`.** `.bazelrc` sets the level for every build that does not name another, with asserts on, because the tests spend most of their time in the compiler's own code. `--config=debug` builds at `-O0` and `--config=release` at `-O3` without asserts.
- **One semantics, two executors.** Run-time and compile-time code both execute as HIR. The language's behavior is implemented once in lowering and twice in the backends, and the test suite cross-checks the two backends against each other and against expected values.

## The test grid

`src/test_grid/` tries each rule of the language in every place it applies. Its tables hold short pieces of Cinder text, and crossing them generates about six thousand small programs. There are ten tests:

- `constructs_test` crosses uses of a value `p` with type states and with positions. A type state is a way for `p` to get its type: an annotation, a literal, a reference parameter, a template, or a statement after the use, among others. A position is a place an expression can stand. Each cell varies two of the three and keeps the third plain. Every use is also tried in every position beside another value that needs a drop.
- `patterns_test` crosses patterns with the contexts that take one. A pattern that can fail must be rejected where the pattern must always match.
- `borrows_test` tries names for parts behind a reference. It crosses patterns that copy or borrow a part with the ways to change the matched value while the name is used, and adds elements of a list reached by name, with `at` (a reference) and `index_at` (a copy).
- `copies_test` tries what the compiler makes copies of. It crosses pairs of types whose names are spelled alike with the kinds of function that are copied for each type, and bodies of an unrolled `static for` with the kinds of function that can hold one. It also crosses who declares a function (a free function, the blocks of a plain or a generic type, a trait's default) with the kind of its parameter and with the kind of its caller.
- `projections_test` tries associated types of type parameters. It crosses what an impl sets as its associated type with the ways generic code comes by a `T.item`, and adds what a bound allows and mistakes with both.
- `temporaries_test` crosses the ways to make a value that owns memory with the places that take one, alone and beside another value that needs a drop.
- `names_test` tries names between modules. It crosses the forms of `use` with the kinds of declaration, and adds repeated names, traits that share a name with another trait, and pairs of impls in both orders. A cell with a `use` is compiled alone, since an import holds for its whole file.
- `literals_test` tries literals whose type something else in the statement says. It crosses number and array literals with the expressions they can be part of and with the places that state a type, and adds number literals typed by the bound on another argument.
- `receivers_test` tries methods that take `self` by value: what they do with it, who declares them, and where the receiver comes from.
- `mistakes_test` crosses wrong uses of `p` with the type states.

Every grid but `temporaries_test`, which has its own cells for it, also runs each valid cell with a second value that needs a drop alive in each of its functions (`beside_owned` in `states.cpp`). Such a cell has `+owned` after its name.

A valid program must give the expected value on the VM and on the LLVM JIT, pass the core and storage verifiers, and free every heap block. An invalid one must get an error from the checker, on the line of the mistake or on the line that settles the type it conflicts with. A refusal by a later stage is a failure.

`src/testdata/test_grid/known_failures.txt` lists the cells that fail, with the todo item and the kind of failure. The list may only shrink: a listed cell that passes fails the test, as does a failing cell that is not listed. To add a case, add an entry to a table: `states.cpp`, `constructs.cpp`, `patterns.cpp`, `copies.cpp`, `literals.cpp`, `projections.cpp`, `temporaries.cpp`, `names.cpp` or `mistakes.cpp`. Cells that should pass are compiled in batches, each cell in its own submodule, and a batch that fails is split to find the cell. `CINDER_GRID_FILTER=<text>` runs only the cells whose name contains the text and prints their programs.

## See also

- [Compile-Time Semantics](../03-advanced/32-compile-time-semantics.md) — the language-level model that the checker and comptime VM implement.
- [The Typed Core](70-the-typed-core.md) — the representation the ownership check and HIR lowering read.
