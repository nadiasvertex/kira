# 65. Compile-Time Execution in the Compiler

**Status:** Implemented

How the reference compiler runs compile-time code: it lowers that code to HIR and executes it on the same bytecode VM that runs programs, in the middle of type checking.

## What runs at compile time

Compile-time code includes `static let` initializers, `static assert` and `static if` conditions, `static for` iterables, splice operands, item-level splices, `deriving` clauses, and calls to `static def` functions ([Compile-Time Execution](../03-advanced/31-compile-time-execution.md)). Each of these produces a value the checker needs before it can continue: a constant that appears in a type, a branch to keep, or syntax to splice in.

## One executor

Compile-time code is not interpreted from the AST. It goes through the same path as run-time code: check, lower to HIR, compile to bytecode, run on the VM. The language's semantics are therefore implemented in one lowering and two backends, and compile-time results cannot drift from run-time results.

## How a compile-time call runs

The checker cannot call HIR lowering or the VM directly, because both depend on the checker's output. Two interfaces in `src/semantic/comptime_backend.h` break the cycle:

- The checker implements `comptime_program`. It emits the core of each function, expression and static the VM asks for (`emit`, `emit_expression`, `emit_static`, `emit_intrinsic`), checking a function out of turn if compile-time code reaches it before the checker's normal walk does.
- `src/comptime_vm/` implements `comptime_backend`. It lowers the callee and every function its lowered code names, prepares them in the storage form (`hir::prepare_storage_program`, the same step the driver runs), compiles that into one bytecode module, and runs it.

A compile-time expression that is not a call, such as a `static assert` condition, is lowered as the body of a synthetic function. Names it reads from its surroundings, such as a `static for` loop variable or a type parameter, are passed in as parameters.

Arguments and results cross the boundary through `src/comptime_vm/values.cpp`. Each conversion is given the type the checker assigned and writes or reads the value's inline bytes under the program's `value_layouts`, the layouts compiled code uses. The entry function's calling convention says how each value travels: in a register, or as the address of bytes the run owns (an aggregate argument, or a result written through the caller's address). Integers, floats, `bool`, `char`, `unit`, `str`, `string` (a block of exactly its length, null when empty, so the program's drop frees it), tuples, arrays, `list[T]`, structs, sum types, `option`, and `result` convert in any nesting. Quoted syntax (`expr`, `stmt`, and related types) is held by handle.

Because values are laid out while checking is under way, the checker records the shape of each struct and sum instance as soon as its field types are settled (`checker::add_aggregate_shapes`), instead of only once checking ends.

A compile-time expression is lowered without a drop schedule: it runs once, and what it owns is not dropped. Each static it reads is rebuilt as a fresh value, which reads the same as the static because a static never changes, so the expression never moves out of a shared global.

## Asking for a value early

Checking can need a compile-time value before the walk over the modules reaches what makes it: a type names a static, a static reads a later one, or compile-time code calls a function not yet checked. Each of these is one request, answered on the spot.

- `evaluate_static_binding` evaluates a static, and `constant_in_type` evaluates the value written in a type. The work is done in the module and file that declare it, away from the state of the code being checked (`checker::out_of_turn`). The result is kept, so each is evaluated once (`type_constants_` for a type).
- `cache_state::evaluating_` is the stack of values being worked out. A request for one already on it is a cycle, and `report_cycle` reports each step on the stack from that one to the top, with the place that asked for it.
- A run-time read of a static still being evaluated is no cycle, since the code it is in need not run for the static's value. It is kept in `early_reads_` and recorded when the static has its value.
- The headers of `impl` and `extend` blocks are read before any body is checked. One with a value that has to be computed is *late*: its target keeps a hole, and its block is put on `late_blocks_`. Once the other headers, the splices and the `deriving` clauses are done, `checker::read_late_headers` (`check_late_headers.cpp`) computes the values, with none of the late blocks added yet, and then adds them all. A lookup that a late block might answer calls `need_late_impls` or `need_late_methods`, which make an error of it, so nothing is answered from a table that is missing a block. The bodies of trait defaults wait for this step when there is a late block, and compile-time code that needs one method of a block checks only that method (`early_method_`).
- The bound table and the facts about types are filled in while a value may still be on the stack (`refresh_comptime_facts`). A value they ask for then counts as missing (`surveying_types_`), and what holds one is worked out again later.

## Static values

A value computed at compile time reaches lowering in one form, `semantic::reified_value` (`src/semantic/checker_facts.h`): a tree that follows the value's type, with a leaf for each scalar, string, function or reference and a node for each array, tuple, `list`, struct and variant. `checker::reify_value` (`check_scopes.cpp`) builds it from a `comptime::value` and its checked type, and refuses a value with no run-time form (quoted syntax, a type). The emitter builds a core value from it with `body_builder::reified` (`src/semantic/emit_stmt.cpp`), one constructor per node; a `list` node is built by handing an array to its `from_array` impl.

Three rules produce these values, and each records them in one table:

- **Reading a static** (`checker::record_static_read`). A read of a whole `static`, or of a part through a field path, takes the static's compile-time value and walks the path (`checker::static_part`: a field by name, a tuple element by position). Two records are made, keyed by the reading node. `static_global_refs` names the global that holds the static, with the path in `static_part_paths`; a borrow is a place rooted there. `static_values` holds the part's tree; a read that takes an owned value builds a new one from it (a `string` through `rt_str_concat`), so each reader owns a block of its own. A number, a `bool`, a `str` or a function is written in place at each read, and has a global only when `&` is written on it (`cache_state::borrowed_operand_`).
- **Evaluating a `static` expression** (`checker::infer_static_expr`). Its value is recorded in `static_values` as well. Inside a `static for` it is evaluated once per iteration (`fold_static_exprs`), and kept with that iteration's folded calls.
- **Folding a call** (`checker::fold_static_call`). A run-time call to a `static def` whose arguments are all known runs on the VM, and its result is recorded in `folded_comptime_calls`. Inside a block `static for`, each iteration's folds are recorded in that iteration's `static_for_iteration::folded`.
- **Unrolling a `static for`**. Each iteration's loop variables are recorded in `static_for_iteration::bindings` (block form) or `static_for_elements` (inline form computed whole). The emitter declares each binding as a `let` in a block per iteration; the block and the binding carry drop-schedule keys (the iteration and its binding entry), so a binding that owns storage is dropped at the end of its copy of the body. Every copy is built from the same AST body, so the emitter builds each iteration in a key frame of its own (`body_builder::iteration_of`, `src/semantic/emit_static.cpp`): `key_of` gives every AST node the iteration has not met outside it a fresh key in that frame. Without this the copies' drops, drop flags, pattern keys, closure captures and copies of a generic lambda would be joined under one key. A host call's `subject` is not a key; every copy names the same quoted syntax.

**Functions in a `static let`**. A `fn` value the VM returns is `{entry, env, glue}`. The compiled function `entry` names carries what it stands for: the written lambda (`written_lambda`, an opaque handle passed down from `core::lambda::written`), or the named function a forwarder calls (`forwards_to`). `src/comptime_vm/values.cpp` turns it into a `comptime::value` of kind `function` that points at the declaration or the lambda, and refuses one with an environment. `check_static_functions` (`src/semantic/check_scopes.cpp`) reports a function that needs a `static def`.

**Globals**. A `static_global_def` holds one static's tree, or the value a reference in a static points at (`referent`, in creation order). A reference is a `reified_value` leaf that names its global, and the emitter places the globals references point at before the ones that name them. The core of a global is a function whose body is one expression (`core::static_global::init`), so a lambda in it has a body to be compiled like any other. Lowering turns the expression into the global's value or into code of the module's static init. Nothing drops a global.

**References in a compile-time value**. A `&` in an initializer can point into the frame of the function the VM ran, or at a temporary it built. When the type of a compile-time expression holds a reference, its function keeps its temporaries (`hir_function::keeps_temporaries`, which also turns off the storage verifier's leak checks for it), and the VM keeps the entry frame's storage (`run_limits::entry_storage`) until the value is converted.

A value's parts are typed when the value is computed, which can be before a literal leaf among them is solved (`static for k in [1, 5]`). The records keep the parts as they were typed; the emitter settles each part when it reads the value (`emit_source::settle_in_place`), at the end of checking and for a run that happens mid-check alike.

## Limits on a compile-time run

- **No effects.** A compile-time run uses the VM's hosted mode with effects disallowed. It cannot perform I/O or reach anything outside the VM.
- **Step budget.** A run stops with a diagnostic when it exceeds a fixed step budget. The diagnostic says this usually means a loop or recursion that never ends.
- **Host calls for syntax.** Building quoted syntax and calling the `expr.*` builders are host calls (`op_host_call`) from the VM back into the compiler. In the storage form a host call is a call whose target is the operation; its operands follow the call convention (the result's address first when the result is built by address, then each argument that is not zero-sized), and `bytecode::host_site` records how each one travels. `src/comptime/fragments.cpp` builds the nodes, and `src/comptime/hygiene.cpp` renames bindings introduced inside a quote so a splice cannot capture names at the splice site. A `~` splice inside a quote is resolved when the quote is evaluated, while the values it reads still exist; this works inside binary and unary operators, calls, `return`, function and impl bodies, and reference types, and a quote whose splices sit anywhere else is refused by name.
- **Freed memory stays mapped.** Compile-time code runs before the ownership check has accepted it. While a run lasts, a block it frees or moves by a `realloc` is held back from the C library (`runtime::heap_quarantine`, `src/runtime/allocator.h`) and released when the outermost run ends. A body the ownership check later rejects for a use after free reads the block's old bytes, not memory the compiler has reused.
- **Unsupported conversions fail closed.** A value whose type has no conversion yet (closures, slices, types as values) produces an error naming the type.

## Consistency with the final program

A compile-time run uses functions while checking is still in progress. The checker emits the core of each one from its records at that moment (`checker::emit_for_comptime`, `src/semantic/check_comptime_vm.cpp`) and keeps it in the compile-time cache, so each function is emitted once. Before a function is emitted it is checked if file order has not reached it yet, and the open leaves in it are defaulted and the interpolations waiting on them are dispatched, each with the `std.fmt` helper it calls (`checker::default_leaves_of`), so `"p{i}"` over an unannotated range formats an `int32`. The emitter settles each type it reads, and decides a conversion recorded while a type was still a leaf from the settled types; a type that is still open (an unsolved leaf, or a type parameter) makes the function not ready, and the run is reported as unable to run on the VM.

Run-time emission at the end of checking emits every run-time function again. Only the module-level `static def`s the VM ran are taken from the cache, for the ownership check. A record a function reads is final once the function is ready, so emitting a cached function again from the final records gives the same core; a transition check of the adapter-removal plan did this over the whole test suite and found no difference.

Code the ownership check would reject can fail to lower, since a value moved twice is read after it is gone. When a run cannot be prepared, the error is held (`evaluator::held_errors`) and an expression's core is kept (`checker::hold_expression`). The ownership check reads that core with the `static def`s, and the held errors are reported only if it finds no mistake.

## See also

- [Compile-Time Semantics](../03-advanced/32-compile-time-semantics.md) — the language-level evaluation model.
- [HIR and the Bytecode VM](66-hir-and-bytecode-vm.md) — the VM these runs use.
