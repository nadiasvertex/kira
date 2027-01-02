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
HIR lowering ──► HIR passes (frame budget, reference check, inlining, reachability)
   │
   ▼
storage form (lowered, then verified)
   │
   ├──► bytecode compiler ──► bytecode VM            (cinder FILE)
   └──► LLVM codegen ──► object file ──► link        (cinder --compile FILE)
```

## Layers

### 1. Driver (`src/driver/`)

- Reads the command line, adds the standard library's `.cn` sources (`src/std/`) to the session, and runs each stage below.
- The standard library is compiled from source in every session, under the same rules as user code. `std.platform` is assembled in memory from `platform.cn` and a generated block of constants about the target.

### 2. Parser (`src/parser/`)

- A hand-written lexer and recursive-descent parser produce one AST per file.
- The lexer synthesizes `INDENT`/`DEDENT`/`NEWLINE` tokens from indentation.
- Brackets after an expression are one node, `ast::index_expr`, whatever stands before them. The parser cannot tell an index from compile-time arguments, so it keeps what was written: an argument is an expression where it reads as one, and otherwise a type, in an `ast::type_form_expr` (`fn(int32) -> int32`, `*mut int32`). The checker decides, and `ast::type_from_expr` gives the type an expression spells.
- The parser never stops at the first error; it inserts error nodes and resynchronizes, so later stages see a structurally valid tree.

### 3. Import folding

- `src/driver/static_if_stage.cpp` replaces a top-level `static if` by the branch it takes, before the module graph is built, so the `use`s in that branch become ordinary top-level items.
- Only a condition made of `true`, `false`, `not`, `and`, `or` and parentheses is folded, because no name is resolved yet. A `static if` that holds a `use` and has any other condition is an error. One without a `use` is left to the checker.

### 4. Module graph and resolution (`src/semantic/analysis.cpp`, `resolution.cpp`, `scopes.cpp`)

- Files are grouped into modules, module boundaries and imports are validated, and a scope tree and symbol table are built.
- `build_program_index` (`program_index.cpp`) lists each module's declarations and each file's imports. An import is stored as the absolute path of the declaration it stands for, with `super` and every `pub use` already followed, so later stages see one form. The index is built once: the validation passes read it (`module_graph`), and the checker takes it over.
- An import belongs to the module its `use` is written in. That module and the submodules inside it see it; the rest of the file does not.
- Files of one module may each have a `file def` of the same name. `module_members::find_function` picks the one a file means.
- Types, values, type parameters and associated types live in separate namespaces, so a function may share its name with a type or a trait. Two imports that bind one name to different things are an error, also when one is a type and the other a value.
- A `use` inside a function is not part of the scope tree: the checker brings its names in when it reaches the statement (step 5).

### 5. Type checker (`src/semantic/check*.cpp`, `src/semantic/infer/`)

- Resolves every name, infers and checks every expression's type, resolves every call to a specific function or instance, checks trait coherence and bounds, and discharges proof obligations.
- It records each implicit conversion where it accepts a value, so the core it emits states every conversion.
- It reports every use of a feature the compiler does not build yet. `core::unbuilt` (`src/core/unbuilt.h`) is the only list of them; no later stage refuses a valid program for one.
- It runs compile-time code as it goes, on the bytecode VM (`src/comptime_vm/`), emitting the core of each function it runs, and emits the core of the whole program once checking has found no error ([The Typed Core](70-the-typed-core.md)).
- See [Type Checking and Inference](63-type-checking-and-inference.md), [Proof Solving](64-proof-solving.md), and [Compile-Time Execution in the Compiler](65-compile-time-execution-in-the-compiler.md).

### 6. Ownership check (`src/core/ownership.cpp`, `src/semantic/ownership_check.cpp`)

#### How it works

- `core::check_ownership` runs over the core once checking has found no error. It enforces use-after-move, borrow exclusivity, and loan lifetimes without annotations ([Ownership and Borrowing](../02-intermediate/14-ownership-and-borrowing.md)).
- It builds a small control-flow graph of ownership events for each function, lambda body and task body, and `semantic::ownership::check_graph` checks each graph.
- It first infers a summary of each function, to a fixed point over the whole program: which parts of the arguments the result may borrow, and which the body may store elsewhere. A call reads its callee's summary. The driver writes the summaries to the module metadata.
- Each ordinary function and each generic template is checked once: user code, the standard library, and impls made by a `deriving` clause or an item splice. An instance is not checked again, with three exceptions. A function that is generic because a parameter has no type is checked once per instance, and once more for each generic function that calls it with its own type parameters when no bounds describe it (chapter 63). A template that calls such a function and cannot tell what the call returns is checked once per instance too. An instance whose body has a handle to a lock, channel or watch that can hold a borrow is checked as well as its template, which cannot see such a handle behind a type parameter.
- A diagnostic in a derived impl is placed at the `deriving` clause, with a note that says so.
- The same graphs decide where values drop. `hir::compute_drop_schedule` reads them (`core::ownership_graphs`) and lists the drops at each scope exit, early exit, assignment and end of statement, with drop flags for values moved on only some paths.
- A function the emitter could not build is not ownership-checked. When it is a template, its instances are built and checked instead.
- The test fixtures that lower programs (`src/testing/stdlib_fixtures.h`, which the storage, HIR and LLVM tests use) run the same check before lowering.
- [The Typed Core](70-the-typed-core.md#ownership-on-the-core) has the details.

#### Loans and writes

- Places are the core's places, so a loan is rooted at the deepest field path it borrows (`p.a.b`, stopping at a dereference, an element or a variant payload), and borrows of different fields of one local do not conflict.
- A lent `self` is a reference: a method that moves a part that is not `copy` out of it is rejected in every body, including a generic body over `T`.
- A name a pattern gives to a part behind a reference borrows that part, unless the part is `copy` (see [References and temporaries](#references-and-temporaries)). Changing the matched value while such a name is still used is an error.
- A value whose `drop` may read what it borrows keeps the borrow until it drops.
- A `crew` body holds the borrows of every task spawned into it until the crew ends.
- The check rejects a write, `&mut`, `mut self` call, or move through a `static`, and a `&mut` or `mut self` call on a `let` binding or on a name a pattern binds to a value it owns.
- A write, `&mut`, or `mut self` call that reaches its target through a `&T`, a `*T` or a shared view is rejected (`graph_builder::reject_shared_write`). A `*mut` along the way makes what it points at writable again. The type checker does not report these; for an assignment it rejects only a change of a binding that cannot change.
- A store through a value reaches what the value can write to. The check keeps that apart from what the value holds (`forward_state::writable`): the result of a call whose type has no `&mut`, mutable view or callable in it (`iter(&xs)`) holds what its arguments hold, but gives no way to write there (`flow_event::read_only`). The same goes for any value whose type has none, so an iterator that generic code makes from a `&c` cannot store in what `c` holds, and the borrow of `c` ends with the iterator. A struct or sum is judged by its fields and payloads, so `T` in `src: &list[T]` does not count (`checker::type_carries_borrow`).
- A raw pointer carries no borrow.
- The handles of one lock, channel or watch share a hidden local (`local_role::shared_cell`), which holds what any of them stores. A borrow stored there of a value declared after it is an error (`report_late_borrow`).
- Each loan records what carries it, so a conflict names the closure that holds a capture's borrow even when a call result keeps it alive.

#### Captures and operators

- A lambda without a capture list that is not `move` borrows each captured value, mutably when its body changes it; its body may not move a capture out.
- A task block moves in a capture its body consumes or writes through as a `&mut`, copies a `copy` value, and borrows any other.
- The emitter decides these capture modes from the built body (`body_builder::settle_captures`).
- A closure that outlives a value it would borrow moves the value in instead, unless its capture list says otherwise. `core::check_ownership` finds these closures and changes their captures in the core, before lowering reads it. For a function that compile-time code runs earlier, `core::settle_escaping_captures` does so.
- A binary operator borrows both of its operands: one that dispatches to a user impl because the trait declares `other: &self`, and a builtin one because its operands are emitted as lent (`body_builder::lent_operand`) ([Operator Overloading](../02-intermediate/20-operator-overloading.md)).

### 7. HIR lowering (`src/hir/lower_core*.cpp`)

- Lowering turns each core module into HIR, a tree in which every node carries a concrete type, every call names its target, and generics, operators, method calls, `for` loops, contracts, and drops have been made explicit.
- The driver calls `hir::lower_emitted_program` after the ownership check. `hir::lower_program` does the same for a checked program.
- Lowering reads the core and the drop schedule. From the program facts it reads the type table, the aggregate shapes and the drop plans.
- `drop_emission.{h,cpp}` writes the drops the schedule lists. No later stage decides whether a value drops.
- As it finishes each function, lowering makes every remaining borrow and dereference explicit (`reference_check.cpp`) and marks tail calls (`tail_calls.cpp`).
- Lowering fails closed: a construct it cannot lower is reported, never skipped. Such a refusal is always an internal compiler error, since the checker has already reported what is not built yet.

### 8. HIR passes (`src/hir/`)

The driver runs these once for the whole program, before either backend, so both backends see the same program:

1. The frame budget (`frame_budget.cpp`) refuses a function whose `uninit` buffers need more than 1 MiB together.
2. The reference check (`find_implicit_references`) reports a borrow or dereference that is still implicit as an internal compiler error.
3. Inlining (`inline.cpp`) replaces calls of small functions by their bodies. A function that holds a value over 4 KiB (`k_max_inlined_value_bytes`) stays a call, so inlining cannot put a caller over the frame limit. `--no-inline` turns it off.
4. Reachability (`link.cpp`) finds the modules the entry function reaches.

### 9. Backends

- The bytecode compiler and VM ([HIR and the Bytecode VM](66-hir-and-bytecode-vm.md)) and LLVM code generation ([LLVM and Ahead-of-Time Compilation](67-llvm-and-aot.md)).
- Both compile the HIR storage form and read every layout from `src/runtime/value_layout.h`.

## Type layouts

- The checker records the concrete fields of every struct instance and the concrete payloads of every sum instance, with generic arguments substituted (`shapes`, `src/semantic/aggregate_shape.h`). Later stages read them through `core::program_facts`.
- `src/runtime/value_layout.h` computes byte layouts from them: inline members with offsets and padding, array strides, and sum tag and payload offsets. A type that contains itself by value gets a diagnostic that names the field path.
- These are the only layouts. Both backends, compile-time value conversion, `size_of`/`align_of`, and the frame budget read them.
- Every value is inline bytes. Only a type's own heap owner allocates: a `list`'s buffer, a `shared` block, a closure environment, a coroutine object.

## The storage form

The storage form states where each value lives. HIR is lowered to it and verified, and it is what both backends read.

### Parts

All of these are in `src/hir/`:

- `storage.{h,cpp}` defines slots, places, and the operations that build, copy, move, call into, and end values. A place is a slot plus projections: a member, an element, a payload, a dereference, or a descriptor's `length` or `data`.
- `abi.{h,cpp}` classifies each type as zero-sized, scalar, address, handle, descriptor, or aggregate. From that it derives internal signatures, in which a descriptor or aggregate result is written through an address the caller supplies.
- `storage_lower.{h,cpp}` lowers HIR into the form, passing destinations on into constructors and calls.
- `storage_verify.{h,cpp}` checks initialization, projections, transfers, storage lifetime, signature agreement, result completeness, and ownership.
- `storage_nrvo.{h,cpp}`, `storage_frame.{h,cpp}` and `static_data.{h,cpp}` hold the return value optimization, the frame size check and constant statics, described below.
- `storage_program.{h,cpp}` prepares a whole program: layouts, lowering, verification. The driver and compile-time execution both call its `hir::prepare_storage_program`.

The bytecode compiler's `storage_compile.{h,cpp}` ([HIR and the Bytecode VM](66-hir-and-bytecode-vm.md)) and the LLVM compiler's `storage_codegen.{h,cpp}` ([LLVM and Ahead-of-Time Compilation](67-llvm-and-aot.md)) read the form. They are the only backends.

A function the lowering refuses or the verifier rejects is an internal compiler error. `CINDER_STORAGE_DUMP=1` prints a function the verifier rejects, and `CINDER_STORAGE_DUMP=all` prints every function.

### Control flow

- The form expresses `if`, `while`, `break`, `continue`, and early `return` as structured markers in a flat operation list (`if`/`else`/`end_if`, `loop`, `block`, `exit N`). The verifier joins initialization and drop state where paths meet, and requires a loop body to end in the state it began with.
- `never` has a zero-sized layout. A call that returns it (`panic`) is followed by `unreachable`, which ends the path.
- The verifier accepts `unreachable` only after such a call, or marked `covered` after the last test of patterns that cover every value (rule M1 of the core verifier), or where a variable of type `never` would be read, as in an instance of a generic function made for `never`. It checks nothing on the path past it. The bytecode compiler emits a panic there as a backstop, and LLVM emits `unreachable`.
- A branch whose value is `never` writes nothing to the destination the other branches write.
- An operand that does not return ends the operation it is part of. `lower_into` evaluates such an operand and gives `storage_lower_error_kind::path_ended`, which passes up through the enclosing operations as an error does, so none of them has to look for the case. It stops at the end of the statement, branch or body (`to_the_end`), where lowering goes on. A new kind of operation needs no code for it, as long as it evaluates its operands before it writes.
- The body's trailing expression statement is the value the function returns, and is lowered as a `return` of that expression. When every path through it already leaves, it stays the statement it is.
- `and` and `or` lower to a conditional, so the right side runs only when the left does not decide the result.
- A contract the checker could not discharge (`hir_contract_check`) is a `check` operation on its `bool` condition, naming which promise it tests (`check_kind`). Both backends panic with that promise's reason when the condition is false.
- HIR binds an invariant's `self` after a field write as a shared borrow of the written object, so the check reads the object where it is.

### Drop flags and joins

- A value moved on only some paths is governed by a drop flag, a `bool` local named `<drop flag>` that HIR writes.
- Where one path holds the value and the other does not, the verifier keeps the value as maybe-held, together with the flags whose constant values tell the paths apart. An `if` on such a flag restores the held state on its `then` side and the empty state on the other.
- Writing a flag forgets what it told. A maybe-held value may not be overwritten or ended, and a return while one is still maybe-held is a leak.
- Where one path still holds a value and the other dropped it in place, the join keeps it maybe-held under the flags that tell the paths apart.
- Where paths meet, a structure or tuple that owes drops settles member by member, so a struct whose optional fields are each dropped under their own `if` joins cleanly, and a part whose variants a test narrowed is not folded back into a whole value.
- A tuple's drop plan lists its droppable members by position (`"0"`, `"1"`, as ownership paths name `t.0`), and HIR, the verifier, and the task-result drop match them by position rather than by name. An array of length zero owes nothing.

### Drop calls

- The drop calls HIR writes (`hir_call::is_drop`) stay calls on the address of a place, and return `unit`.
- The verifier reads them against the checker's drop plans. Each value's own drop and each droppable field's drop runs once, nothing is used after its drop, a replacement is written only after the old value's drops, and nothing droppable leaves its slot still owing a drop.
- A type with a `drop` of its own may have a sum or an array field. After its own drop, the verifier lets the glue test which variant the field holds and take an array field's address, and it joins two paths part by part when the own drop has run, or is still owed, on both.
- Generators, tasks and `fn` values end with `drop_in_place` instead.

### Raw memory and `uninit`

- Raw memory is expressed with a `pointer_offset` computation (`p + i * stride`, the stride being the element's size under the concrete layouts) followed by a dereference, so `p[i]` is a slot of inline bytes whatever the element type, and an array at a constant index is an `element` projection.
- Behind a raw pointer the verifier follows [chapter 38](../03-advanced/38-machine-layer.md) rather than the reference rules: a read moves or copies the value out and leaves the slot untracked, a write never drops the old value, and a drop call on a value there is accepted without tracking.
- An array whose elements need a drop is dropped by a loop HIR writes over a raw pointer to its first element (`container_data` with `takes_elements`), after which the array is given up by a `forget` operation, which the verifier treats like `drop_in_place` and the backends emit nothing for.
- `uninit` storage is zeroed by a `zero_fill` operation when it is made; the verifier allows it only on `uninit` and counts it as a write.
- An `uninit[T, N]` buffer is indexed like an array, but every index, constant or not, is checked against `N` and reaches its slot through the buffer's address. The slot is therefore raw memory under the chapter 38 rules.
- Moving a value out through a raw pointer leaves the pointer itself as it was.
- `ptr_cast` of a reference copies its address into a raw pointer, which the verifier accepts when the pointer is writable only if the reference is.
- A variable read through `ptr_cast`, which has no HIR node, is copied into a temporary of the cast pointer type.

### Value construction

- A value is built where it ends up. Constructors, tuple and array literals, sum payloads, `if` and `match` branches, blocks, calls (direct, indirect, and generic instances), `?`, and `or else` all receive the destination place, so none of them builds a temporary and moves it.
- An assignment is the exception, unless its value fits in a register: the replacement is built apart and then moved in. For a value that needs a drop, HIR builds the replacement in a local and drops the old value before the move.
- The failure arm of `x?` returns the operand itself in HIR. When the operand type is not the function's result type (the success types differ), the lowering rebuilds the failing variant in the result from the operand's payload (`err`, or `none`).
- When a later part of a construction, or a later argument of a call, may leave with `?`, `return`, `break` or `continue`, HIR first gives the earlier parts names of their own, and the drop schedule lists them at that exit. The storage lowering refuses an exit past a finished part that no name owns (`partials_`).
- A sum is built between two operations, `begin_variant` and `publish_variant`, with its payloads written in between. `begin_variant` emits no code. It tells the verifier that a new value starts, so that what the sum held no longer counts, and it is an error while that value still owes a drop. A write to a payload without it changes part of the sum that is there (`o.v = 5` in an arm of `match &mut h`), and the sum goes on holding the rest.
- An array fill `[v; n]` builds `v` into element 0, and then a `replicate` operation copies element 0 over the rest. The verifier requires the source to be element 0 of the destination, written, and `copy`.
- An array literal whose elements are all one literal (a `[v; n]` static is spelled out this way) is built like a fill. Any other literal writes each element, and the verifier tracks every element written, however long the array.
- A field, element, or constant index of a value that is not a place is read from a temporary that ends with the statement, and so is a called function value that is not a place. A temporary that needs a drop has a name in HIR (`<borrowed>`) and is dropped where the drop schedule says. The storage lowering refuses one that has no owner.

### References and temporaries

Names for parts behind a reference:

- When a pattern reaches a part through a reference (an arm of a `match` on a `&mut option[T]`), a `copy` part is copied into a local of its own. A write to the name then changes only the copy, and needs `mut` on the name.
- A name for any other part is an alias (`hir_let::form::alias`). The lowerer records it as a name for the part's place (`subjects_`), so a change through it (`xs.push(9)` behind a `&mut`) changes the matched value, and nothing moves out from behind the reference ([Parts behind a reference](../01-core/09-pattern-matching.md#parts-behind-a-reference)).
- A subject reached through a reference is recorded as borrowed (`borrowed_subjects_`), even when its place folds to one with no dereference step, as `match &h.hook` folds to `h.hook`. A binding read from it is recorded the same way. A call through such a name reads the `fn` value at that place.

Writes through a `&mut`:

- `*r = v` drops the old value through the `&mut` and then moves the replacement in. The verifier accepts a drop through a `&mut` only when the next operation, past `storage_dead` and drops of the target's parts, writes the target or a place that contains it (`self.cur = @none` after HIR drops `self.cur`'s payload).
- The search for that write steps out of an `if` it was found in, past the `else` side to the `end_if`.

How long temporaries last:

- The temporaries a destructuring `let` reads its subject through (`runs[i]` is `*at_ref(...)`) last as long as a named local would, since the bindings read through them.
- A dereference of a borrowed temporary (`*{ let <borrowed> = e; &<borrowed> }`, which HIR writes for a field of a computed value such as `mk_pair(5, 6).left`) names the temporary itself. Moving the field out then moves it out of a slot that owns it, not from behind a reference.
- A `break` or `continue` ends the temporaries of the enclosing expression that were made inside the loop it leaves (the argument `let`s of an inlined call in `f(x) or else break`). It also ends a computed `match` subject made there.
- The storage of a `while let` subject ends after its loop.
- A `while let` whose subject needs a drop becomes `while true` around a `match` in HIR. The arm for a miss drops what is left of the subject and breaks. A `for` over values that need a drop arrives as one.

### Closures and function values

- A lambda lowers to a `make_closure` operation that builds the `fn` value `{entry, env, glue}` in its destination, plus up to two more functions in the module, the body and the drop glue.
- The body takes the environment as a hidden first operand and reads each capture from an environment slot at its byte offset (`env_indirect` when the capture is a reference).
- The drop glue drops the owned captures in reverse capture order and then runs `release_environment` to free the block. It exists when the environment has bytes or the closure owns something that needs a drop.
- A named function used as a value lowers the same way, with an empty environment and no glue. Its entry is a forwarding function (`<enclosing>$fn<N>`, made once for each function named in an enclosing function) that calls the named function with its own parameters and returns the result.
- A capture is a copy, a move, or a reference (`capture_kind`).
- A zero-sized capture takes no bytes. One that is moved in and needs a drop is still owned, and the glue drops it even when the environment has no bytes.
- The same holds for a zero-sized generator or task parameter, an `async:` block capture, and a by-value call argument: the value moves into the callee (`move_into` in the storage form, with no bytes copied), which drops it once. A lent capture is passed by address, whatever its size.
- The verifier refuses to move a value out of an environment slot, and checks capture offsets, alignment, and the signatures of the entry and the glue.
- A call through a `fn` value reads its entry and environment from the value's bytes, and `drop_in_place` of a `fn` value runs its glue.

### Patterns

Tests:

- `match`, `while let`, and pattern `let`s lower to `test_variant` operations (`dest <- source is @variant`, a `bool` read from a sum's tag) and ordinary comparisons. They are nested so that a payload or a literal is read only inside the branch that confirmed its variant.
- The arms of a `match` are one chain. A test that fails falls through to the next test, and an arm that ends leaves the block around the chain. Each arm body, guard and failure path is emitted once, so the operations grow with the size of the source.
- Every position that takes a pattern is lowered by the same functions (`select`, `require`). Where the checker showed that the patterns cover every value, the last test is left out when nothing has to learn from it; otherwise the path after it ends in `unreachable covered`.
- A range pattern (`lo..hi`, `lo..=hi`, `lo..`, `..hi`) on a scalar is one comparison per bound, the lower first, each nested in the one before.
- A `str` literal pattern copies the subject's descriptor and the literal's into two outgoing slots and calls `rt_str_eq`, whose `bool` is the test.
- A tuple pattern or an array pattern on a fixed array tests the array's elements. An array pattern on a list or a slice tests the length first and reads the elements through the data pointer.

Subjects and bindings:

- A subject that is a place is used where it stands, and a computed subject is built in its own slot. So binding `copy` parts of `*r` does not move out of the reference. A `while let` builds its subject again on every iteration.
- A binding is the `let` that HIR placed in the arm. It copies or moves the part out of the subject's bytes, or is an alias of it.
- An arm may have a guard. Names that copy or alias a part are bound before it. The moves and the drops of the arm come after it, so a failed guard leaves the subject whole.
- An or-pattern whose alternatives bind names binds them into the same slots at each alternative. A slot for an alias holds the part's address. With a guard, each alternative that matches runs the guard, and the next alternative is tested when it fails.

Sums that owe drops:

- HIR writes the drops of a sum as a `match` over its variants with `drop` calls on the payload places. An arm that binds a payload moves it out and drops the rest.
- A sum that needs a drop may lose a payload only where an `if` on its `test_variant` flag showed the variant. After that the sum can no longer be read whole. Each tag test is the `if` itself, not a flag set in nested branches, so the verifier can narrow the sum on each side.
- The sum tested may be a payload or member of another value. The verifier splits each whole value on the way into its parts and narrows the inner sum. It does the same to move an element out of an array.
- Where two paths meet, the variants the sum can still hold are merged, at any depth. A sum that one path split and the other did not merges as a whole sum when the split one still has all its payloads. What the nested tests learned is forgotten, and later tests learn it again.
- A path that owes nothing on both sides leaves the slot empty.

### Strings, slices and indexing

- A `str` literal is a `string_literal` operation. Its decoded bytes are static data for the program's lifetime, and the operation writes the `{len, data}` descriptor into its destination, so no literal is ever allocated.
- A descriptor's two words are places of their own: `s.len` (a `usize`) and `s.data` (a raw pointer to the elements, `*byte` for a `str`). The verifier counts a descriptor complete once both words are written.
- `xs.len()` reads the length word; an array's count is a constant. `xs.as_ptr()` reads the data word or takes the address of an array. `slice_from_raw_parts(p, n)` writes both words.
- Indexing at a run-time index is a `checked_index` compute (the index against the length, both `usize`), a `pointer_offset` from the data word (or an array's address), and a place through the result. A constant index into an array stays an element projection.
- A range index checks `end <= len` and then `start <= end` with `checked_end`, and writes the view's data and length words. An inclusive end is widened by one first. `xs[a..]`, whose `hir_binary` has no `rhs`, ends at the container's length.
- `&mut xs[a..b]` is typed `&mut slice_mut[T]`, and on a type with its own `index_mut` (a `list`) it calls that method instead of slicing the value's bytes.
- The verifier requires an offset's stride to be the size of what its result points at.
- An element that needs a drop cannot be moved out by an index, since the container would still own it. The ownership check reports it.
- Decoding the scalars of a `str` (`for c in s`) calls the runtime intrinsics `rt_str_scalar_at` and `rt_str_scalar_width` with the descriptor's data, its length, and the byte cursor.
- An intrinsic whose parameter is declared `&T` receives the address of the `T`.
- A `size_of` or `align_of` literal carries its question (`hir_literal::question`), and the storage lowerer answers it from the concrete layouts.

### Statics

- A static whose value is a scalar, a `str` or a function has no storage unless `&` is written on it: its value is built at each read. Any other static that run-time code can read is a `global` slot, and its module lists it in `storage_module::globals`.
- A static made only of literals, arrays, tuples, structs and variants is constant: `static_data.{h,cpp}` turns it into pieces, each a literal at a byte offset, and the backends store its bytes as data. Each backend decodes the literals itself.
- A static that owns memory (a collection), that has a `str` in a packed struct, or that holds a function or a reference, is not constant. A module with such statics gets a function named `static init` (`k_static_init_name`, which no source function can be named) that builds them; a program runs each module's static init once, in module order, before anything else.
- The verifier lets only the static init write a `global` slot, which starts unwritten there and must be complete at its return; elsewhere it starts written and nothing moves out of it. It also checks that the pieces of a constant static stay inside its layout and do not overlap.

### Return value optimization (NRVO)

- NRVO is a pass over each lowered function (`storage_nrvo.{h,cpp}`). It is on by default, and tests turn it off with `storage_lower_options{.nrvo = false}`.
- It applies when every `return` of a function whose result is written through an address moves the same whole local into the result. The local's places become the result's, the moves and the local's `storage_dead` are removed, and its slot is deleted.
- The local qualifies when it is a `frame_local` of exactly the result type, holds no value on entry, is first written outside every `if` and loop, is moved only at the returns, has no address taken (a synthesized `drop` call excepted), and is not captured.
- A return that builds its value some other way, two different returned locals, a parameter, and a borrowed or captured local all keep the ordinary move.
- `storage_lowering::nrvo` records one decision per function with a returned local, with the reason when it was declined.
- The verifier's `normalize` drops stale member records under a whole value, so a loop that mutates a local built in the result compares equal at its ends.

### Frame size check

- The frame check (`storage_frame.{h,cpp}`) runs last in `lower_to_storage`, after NRVO. It covers every local, unlike the HIR frame budget, which counts only `uninit` buffers.
- `plan_frame` adds up the `frame_local` and `outgoing_argument` slots of nonzero size, each at its layout's alignment and in slot order. Parameters, the caller's result, globals, owner fields, closure environments, and coroutine frames belong to other storage and add nothing.
- No two slots share bytes, so a loop cannot grow its frame.
- A function over `storage_lower_options::max_frame_bytes` (the 1 MiB `k_max_frame_stack_bytes` by default) is refused with `frame_too_large`; the message gives the total, the limit, and the three largest contributors, and the span is the largest one's. `prepare_storage_program` returns such frames apart from internal errors (`prepare_error::frames`), and the driver reports each one at the largest values it holds (`report_large_frames`). A compile-time call reports it as a failure of the call.
- `storage_lowering::frames` holds the plan of each function that lowered. The bytecode compiler keeps its own 32-bit frame-offset check as a second line of defense.

### Tail calls

- A call HIR marks as a tail call (`hir_call::is_tail_call`) is a candidate in the storage form. After NRVO, `lower_to_storage` keeps the mark (`storage_op::tail_call`, dumped as `call.tail`) only where `is_safe_tail_call` admits it.
- A safe tail call is a direct call whose operands and result are scalars or nothing, followed only by `storage_dead` ops and the return of the call's whole result. The function it is in is not a step, a closure body, or the static initializer, and does not return through an address.
- A scalar cannot hold an address into the frame, and nothing runs in the frame after the call, so reusing it is safe.
- The verifier applies the same rule to every marked call.
- The bytecode compiler emits `op_tail_call`, which reuses the VM frame; LLVM emits `musttail` when the callee's return type, calling convention, and parameter types match the caller's, and the `tail` hint otherwise.

### Generators

- A `generator def` lowers to two functions, a constructor and a step.
- The constructor is an ordinary function. Its `make_generator` operation allocates the state block, copies or moves the parameters into it at the offsets the step assigned, builds the coroutine object (`src/runtime/coroutine.h`), and returns the handle.
- The step `<name>$step` (`coroutine_step`) takes the state block as its environment, and the resume index and the coroutine as parameters. The generator's parameters and every local and temporary are `coroutine_frame` slots at fixed offsets in the block, so a suspension saves and restores nothing and a borrow of a local stays valid. Only the outgoing argument slots of a call are in the step's own frame.
- The step begins with `dispatch`, which jumps to the point after the suspension the resume index names (zero starts the body).
- `yield` becomes `suspend #k`, which consumes the item, stores its address in the object's value word, stores the resume index, and returns.
- A `cancelled` test follows `dispatch` and each suspension. If a cancel was requested, the step runs the body's unwinding to a `finish` and `return`. `finish` marks the coroutine done.
- `.next()` becomes `resume` (the step's status), a comparison with the suspended status, and then either `take` into the `@some` payload or a published `@none`. The item is moved out, so items that need a drop work as any others.
- Dropping a generator is `drop_in_place` of the handle, which unwinds a suspended one and releases the object.
- The verifier requires each suspension point to be placed once, the dispatch to come first, step-only operations to appear only in a step, and the item type to match the generator's.

### Tasks

Bodies and waits:

- An `async def` lowers the same way, as a task whose body is `yield result; return`. The scheduler treats a `suspended` status from a task as "result handed back" and finishes it. An `async:` or `on(pool)` block is a task of its own.
- That `yield` builds its item at the task's item type (`T`, or `result[T, E]` when `E` is not `never`), so the failure arm of `?` rebuilds its operand at that type.
- Inside a task, `await task` becomes `await #k`, a resume point that polls the awaited task (`rt_task_await_poll`). When it has not finished, the step stores the resume index and returns `pending`, and resumes at the same `await` when the scheduler wakes it.
- The awaited task is a `coroutine_frame` slot, so it survives the suspension, and the step's cancel exit drops it before the other drops.
- In an ordinary function, including the entry `async def main`, `await task` and `task.get()` call `rt_task_block_on` (on the io pool) instead.
- Calls to `rt_task_*` and `rt_crew_*` borrow their handle arguments, except the task given to `rt_crew_spawn`. A borrowed handle is read in place even when a later argument has effects.
- The verifier requires an `await` to be in a task's step, to be placed once, and to wait for a task, a tuple of tasks or a crew, or for nothing (`await yield`).

Results:

- A task keeps its result until it is freed.
- `t.get()` is `item d = &t`, a `&` of the kept result (`coroutine_item`, which loads the object's value word), so it can be read any number of times.
- `await t` moves the result out with `take`, after `rt_task_take`, which clears the record's keep mark and panics if `c.errors()` lent the task's error. It then drops the task. A `copy` result is read in place instead (`take` with `storage_op::shallow`, dumped as `read`). The verifier refuses a shallow read of anything that is not `copy`.
- A task whose result needs a drop owns that drop, and a handle owes nothing for it. The step calls `rt_task_keep_result` before the handover. Past the handover it `take`s the item back into a temporary and drops it. The runtime resumes the step there only when it frees a task that still has the mark ([Task Scheduler](69-task-scheduler.md)).
- `lower_value_drop` writes that drop: the type's own `drop`, then each droppable field in declaration order or tuple member by position, a tag test per variant of a sum that owns drops, and `drop_in_place` for a closure or a coroutine. A sum inside a larger result first moves to a slot of its own.
- A task whose result holds an array of elements that need a drop is not built yet, and the checker reports it.

Groups:

- `await par` and `await race` start each branch task, move the handles into one tuple local, and wait on the tuple as a whole.
- In a step, `await all #k` or `await any #k` (`wait_mode`) polls the tuple with `rt_task_await_all_poll` or `rt_task_await_any_poll`, which read its handles in place. In a plain function, `block_on_group all|any` blocks the thread.
- After the wait, the results are taken out through the tuple (for a `race`, that of the first finished branch in source order) and each member is dropped. A `race` cancels the members first. The cancel exit of a group wait drops the members one by one.

Captures:

- A task block's capture that the task borrows (`hir_param::lent`, listed in `hir_call::lent_args`) is passed by address. The constructor's parameter is a reference, which it stores in the state block. The step's slot for the capture is the enclosing function's variable, reached through that address (`storage_slot::env_indirect`), as a closure's capture by reference is. The slot owns nothing (`storage_slot::owns_nothing`), so the task never drops the value. Lowering reads the mode from the core's capture. A `copy` capture is passed by value.

### Crews

- A `crew` block is a `rt_crew_new` handle, a `rt_crew_spawn` per task, and a wait before `rt_crew_free`. The wait is `await crew #k` in a step (`wait_mode::crew`, which polls `rt_crew_join_poll`) and `rt_crew_join` in a plain function.
- `rt_crew_spawn(crew, task)` takes the task and returns the same handle, so only the crew itself is borrowed. A handle that is dropped while the crew runs leaves the task to the crew, since `drop_in_place` of a task uses `cancel_on_drop`.
- `await yield` is `await reschedule #k` (`wait_mode::reschedule`). It names no task, and polls `rt_task_yield_poll` with the task's own object, so the step returns `pending` once and the scheduler queues the task again.
- `c.errors()` waits for the crew and then reads each task it still owns. `rt_crew_task` names the task in a local that owns nothing, `rt_task_lend` lends its result, `item` borrows it, and the `err` arm pushes a `&` of the payload. The crew keeps the task, so `get()` still works on it afterwards. An `ok` result is given back at once with `rt_task_unlend`, and a task whose result an `await` already took is skipped.
- When the cancel check after a `crew` wait fires, the block's value has no owner yet. The check releases the tasks in it and drops its other parts by their drop plans.
- The ownership graph has a cancel point after a `crew` wait, after `t.get()` and after `c.errors()` in a task, so the cancel exits HIR writes there drop what the task owns.
- An `on(pool, task)` wrapper dropped before it runs releases the task it carries.

### Calls between modules

- Each backend takes a program of several storage modules, the entry module first, and compiles them into one unit with one function table. An entry-module function is named plainly and any other module's function `module::name` (`program_function_name`), so modules may share a function's name.
- A call names its callee's owner module (`call_target::owner_module`, from `hir_local_ref::owner_module`), or none for a function of its own module, and `program_callee_name` turns that into the table key. The drop calls HIR writes carry the owner of the type's `impl drop`.
- The verifier checks a call into another module against that module's function when `verify_options::program` lists it, and takes it on trust otherwise.
- `src/hir/intrinsic_abi.{h,cpp}` holds the check that a call to a runtime intrinsic agrees with the runtime symbol (`src/intrinsics.h` marks which symbols build their result in caller storage; `src/runtime/result_out.h` has the layout constants those `_into` functions write).

### Tests

- The tests of the two backends share `src/testing/storage_fixture.h`, which lowers and verifies a program. A fixture names companion modules with `# with: <file>` lines.
- They also share the cases, with expectations computed by hand: `storage_cases.h` for values, and one `storage_*_cases.h` file each for intrinsics, raw memory, modules, patterns, closures, return values, generators and tasks.

## Cross-cutting rules

- **Errors stop execution, not analysis.** A file with a parse error is skipped by later semantic stages so one mistake does not produce a cascade. The ownership check and lowering run only when the checker found no error, and a program with any error is never run or linked.
- **Diagnostics are part of the output.** Every stage reports what it expected, what it found, and how to fix it. Inference failures are explained from a retained record of constraints, not from whichever constraint failed last.
- **Whole-module compilation.** A module the program reaches is compiled in full, not only the functions it calls.
- **Module metadata.** The driver writes protobuf metadata for each file without errors (`src/module_metadata.proto`), which includes its functions' ownership summaries, under `cinder-out/module-metadata/`, or the directory given by `--metadata-dir`.
- **Long tests are sharded.** `codegen_stress_test`, `cli_test`, `check_test` and `storage_codegen_test` honour Bazel's `TEST_TOTAL_SHARDS`, `TEST_SHARD_INDEX` and `TEST_SHARD_STATUS_FILE` through `src/testing/shard.h`: each shard runs the cases whose position modulo the shard count is its index, and without the variables every case runs. A case of the corpus is one program.
- **The compiler is built at `-O1`.** `.bazelrc` sets the level for every build that does not name another, with asserts on, because the tests spend most of their time in the compiler's own code. `--config=debug` builds at `-O0` and `--config=release` at `-O3` without asserts.
- **One semantics, two executors.** Run-time and compile-time code both execute as HIR. The language's behavior is implemented once in lowering and twice in the backends, and the test suite cross-checks the two backends against each other and against expected values.

## The test grid

`src/test_grid/` tries each rule of the language in every place it applies. Its tables hold short pieces of Cinder text (`grid.h` describes them), and crossing them generates about seventeen thousand small programs. There are eleven tests:

- `constructs_test` crosses uses of a value `p` with type states and with positions. A type state is a way for `p` to get its type: an annotation, a literal, a reference parameter, a template, or a statement after the use, among others. A position is a place an expression can stand. Each cell varies two of the three and keeps the third plain. Every use is also tried in every position beside another value that needs a drop.
- `patterns_test` crosses patterns with the contexts that take one. A pattern that can fail must be rejected where the pattern must always match.
- `borrows_test` tries names for parts behind a reference. It crosses patterns that copy or borrow a part with the ways to change the matched value while the name is used, and adds elements of a list reached by name, with `at` (a reference) and `index_at` (a copy).
- `brackets_test` tries arguments in brackets. It crosses the ways to write a type, a number and a type constructor with the kinds of name that take one (functions, methods, types, traits, members of a bound), and the ways to write an index with the places that hold a function to call. It adds brackets that hold the wrong thing for their name.
- `copies_test` tries what the compiler makes copies of. It crosses pairs of types whose names are spelled alike with the kinds of function that are copied for each type, and bodies of an unrolled `static for` with the kinds of function that can hold one. It also crosses who declares a function (a free function, the blocks of a plain or a generic type, a trait's default) with the kind of its parameter and with the kind of its caller.
- `projections_test` tries associated types of type parameters. It crosses what an impl sets as its associated type with the ways generic code comes by a `T.item`, and adds what a bound allows and mistakes with both.
- `temporaries_test` crosses the ways to make a value that owns memory with the places that take one, alone and beside another value that needs a drop.
- `names_test` tries names between modules. It crosses the forms of `use` with the kinds of declaration, and adds repeated names, traits that share a name with another trait, and pairs of impls in both orders. A cell with a `use` is compiled alone, since an import holds for its whole file.
- `literals_test` tries literals whose type something else in the statement says. It crosses number and array literals with the expressions they can be part of and with the places that state a type, and adds number literals typed by the bound on another argument.
- `receivers_test` tries methods that take `self` by value: what they do with it, who declares them, and where the receiver comes from. Each program is also tried with the call written as `trait.method(x)`.
- `lent_receivers_test` tries methods that change a scalar through `mut self`. It crosses every scalar type, and who declares the method, with where the value is, and adds the places that may not change. It also crosses the methods without `self` with the ways to write the value they are called on, which must be made once and dropped.
- `mistakes_test` crosses wrong uses of `p` with the type states, and wrong or unbuilt forms with the kinds of body they can stand in.

Every grid but `temporaries_test`, which has its own cells for it, also runs each valid cell with a second value that needs a drop alive in each of its functions (`beside_owned` in `states.cpp`). Such a cell has `+owned` after its name.

A valid program must give the expected value on the VM and on the LLVM JIT, pass the core and storage verifiers, and free every heap block. An invalid one must get an error from the checker, on the line of the mistake or on the line that settles the type it conflicts with. A feature that is not built yet must be reported as such, on its line. A refusal by a later stage is a failure.

`src/testdata/test_grid/known_failures.txt` lists the cells that fail, with the todo item and the kind of failure. The list may only shrink: a listed cell that passes fails the test, as does a failing cell that is not listed.

To add a case, add an entry to a table. Each grid's tables are in the file named after it (`constructs.cpp`), and the type states are in `states.cpp`. Cells that should pass are compiled in batches, each cell in its own submodule, and a batch that fails is split to find the cell. `CINDER_GRID_FILTER=<text>` runs only the cells whose name contains the text and prints their programs.

## See also

- [Compile-Time Semantics](../03-advanced/32-compile-time-semantics.md) — the language-level model that the checker and comptime VM implement.
- [The Typed Core](70-the-typed-core.md) — the representation the ownership check and HIR lowering read.
