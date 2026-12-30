# 17. Shared Ownership and Drop

**Status:** Implemented

`shared[T]` reference-counted values, and the `drop` trait's rules for destructor execution.

## Shared Ownership

When single ownership is too restrictive — a value held by multiple parts of a program at once — use `shared`:

```cinder
let config: shared config_t = shared load_config("app.toml")

# config can now be cloned freely; both copies refer to the same data
let worker_config = config.clone()
```

- `shared` values are *atomically* reference-counted, so a single `shared` value is always safe to hand to another task.
- A `shared` handle gives **read-only** access — it never yields `&mut` — so any number of tasks may hold and read the same `shared` value at once without a data race.
- To *mutate* data behind a `shared`, wrap it in a synchronized cell such as `mutex[T]` (see [Data-Race Freedom](30-data-race-freedom.md)).
- `shared` carries a small runtime cost; prefer single ownership, and prefer scoped borrowing (free) whenever possible.
- `clone()` on a handle makes another handle to the same value; it does not copy the value. The value drops when the last handle drops.
- Handles that form a cycle keep each other alive and are never dropped. There is no weak handle.
- `shared[T]` is an ordinary standard library type (`std.shared`). The `shared e` expression form needs no import; naming the type (`shared T` or `shared[T]`) needs `use std.shared.shared`.

### Representation

A handle holds one pointer to a heap block that records the number of live handles and the value:

```cinder
type shared_block[T] = { count: usize, value: T }
pub type shared[T] = { inner: *mut shared_block[T] }
```

- `shared[T].new(v)` allocates a block, moves `v` into it, and sets the count to 1. `shared e` is the same call written as an expression, and the bare form `shared.new(e)` solves `T` from its argument.
- `clone()` atomically increments the count and returns a second handle to the same block. `drop` atomically decrements it; the handle that takes the count to zero runs the value's drop glue and frees the block.
- `strong_count()` reports the number of live handles.
- A handle is one pointer wide. The `shared_block` lives inline in the heap allocation the handle points at, and `std.shared` writes a new block there as one whole value.
- Reading through a handle uses [`deref`](18-traits.md#deref). `clone` is found on the handle before the target's own `clone`, so `h.clone()` always adds a handle and never copies the value. A target's own method of the same name is reached with `(*h).clone()`.
- `shared` is a keyword that is also accepted as a module path segment and a type declaration name. The type name is not in the prelude and needs `use std.shared.shared`; the `shared e` expression form needs no import.

## Destructors: `drop`

A type that owns a resource — a file handle, a socket, a lock — implements `drop` to release it automatically:

```cinder
trait drop:
    def drop(mut self) -> unit

type file = { fd: raw_fd }

impl drop for file:
    def drop(mut self) -> unit:
        close_fd(self.fd)
```

Every value is dropped exactly once, by whoever owns it when it stops being needed, unless it was moved away first. Nothing is added to types that need no drop (zero cost when unused). There is no Python-style `with`/context-manager protocol to opt into — a type just implements `drop`, and it runs at the end of *any* scope the value's owner is declared in, including a bare [`scope`](../01-core/08-control-flow.md#scope) block written solely to end that lifetime early.

### What needs a drop

A type needs a drop when it implements `drop`, or when any of its fields, variant payloads, or elements needs one. Dropping a value of such a type runs its *drop glue*: the type's own `drop()` first, if it has one, then the drop glue of each field in declaration order (for a sum, of the payload of the variant it holds). A type writes `drop()` only for the resource it directly owns, never to recurse into its fields by hand. A `copy` type never needs a drop (see [Ownership and Borrowing](14-ownership-and-borrowing.md#copy-and-move)).

### Owners

Each of these owns a value, and drops it when its lifetime ends while it still holds it:

- **A binding.** A `let`/`var` name, a by-value parameter, a pattern binding, and a `for` loop variable each own their value. A binding drops at the end of the scope it is declared in; a `for` loop variable drops at the end of each iteration.
- **A matched value.** A `match`, `if let`, `while let` or destructuring `let` moves its subject only when some pattern binds a non-`copy` part of it by value; the bindings then own the parts they bind, and a `_` drops the part it skips. When the patterns bind only copies, a place keeps its value and its owner drops it. A pattern on a fixed-length array takes its elements apart as a tuple pattern does. A pattern whose bindings overlap (an `as` alias, a `|` that binds names, or an array pattern on a list or a slice) cannot split a value between owners: an alias of the whole pattern (`p as whole`) owns the value, any other overlapping binding must be `copy`, and an arm that binds only copies owns and drops a moved subject itself.
- **A loop.** `for x in xs` consumes `xs`: the iterator the loop makes of it (`into_iter`), or the iterator or generator it is handed, belongs to the loop, which drops it when the loop ends, so it drops the elements the loop never reached. The loop variable owns each element it is given. A loop over a borrowed collection (`for x in r` where `r: &list[T]`) cannot consume it, so it is allowed only when the elements are `copy`; to borrow the elements, iterate `r.iter()`.
- **A generator.** A `generator def` owns its parameters and the locals its body binds. A generator dropped before it finishes is resumed once to return from where it is suspended, which drops what it still owns; one that never ran drops its parameters.
- **A field.** A struct or sum value owns its fields and payloads, and drops them as part of its own drop glue. After a partial move, a binding drops only the fields it still owns.
- **An element.** A collection owns its elements and drops each one that it still holds when it is itself dropped. A library collection does this with `drop_in_place` (see [The `machine` Layer](../03-advanced/38-machine-layer.md)).
- **A temporary.** A value that an expression produces and nothing takes ownership of, such as a call result that is discarded, used as a method receiver, or read for one field, drops at the end of the statement that produced it. The exception is a `let` that borrows a temporary directly (`let r = &make()`): that temporary lives until the end of `r`'s scope.

### When drops run

- **Moves.** A value that was moved never drops at its old owner. If it was moved on some paths to a scope's end and not on others, it drops on exactly the paths where it is still owned. The compiler keeps a hidden flag at run time when it cannot tell the paths apart from the program's structure.
- **Assignment.** Assigning to a binding, field, or element that still holds a value drops the old value, after the new value has been computed.
- **Temporaries.** A value that no binding holds is a temporary: a call result that is discarded, borrowed (`make().len()`, `&make()`), or read a field from (`make().id`). It drops at the end of the statement that made it. A field moved out of a temporary is not dropped with it; a type with its own `drop` does not allow that move. The condition of an `if` or `while`, a `match` guard, the right operand of `and`/`or`, a returned value, and the value a block ends with each count as a statement of their own, so their temporaries drop as soon as they are evaluated. Otherwise a borrow of a temporary cannot outlive its statement; to keep the value, bind it with `let` first. A value moved into a call or a binding is not a temporary. An operand that is finished while a later operand of the same call or literal leaves the statement was not taken yet, so it drops as a temporary does: in `f(make(), o?)` with an empty `o`, the made value drops on the way out.
- **A temporary that a `let` borrows.** In `let r = &make()`, and in `let { s, .. } = &make()`, the temporary lives to the end of the block, as if a `let` before this one had bound it. It drops after the names that borrow it, on every way out of the block. This holds for a `let` whose value is written with `&` or `&mut`, for a part of the temporary (`&make().field`, `&make()[0]`), and for each temporary that an index, a range or a `*` in the borrowed place goes through (`&mut xs[2..=3][1]`, `&*make()`). It does not hold for a temporary that a call borrows (`let n = f(&make())`), that a part of a larger value borrows (`let t = (&make(), 1)`), or that is lent as a `str` (`let s: str = make_string()`): these drop at the end of the statement.
- **Order.** Within one scope, bindings drop in reverse declaration order. Temporaries in one statement drop in reverse order of creation. A collection drops its elements in index order.
- **Early exits.** `return`, `break`, `continue`, and `?` drop what they leave from the inside out, as if each scope and statement had ended there: the temporaries of the innermost statement, then the names of the scope around it, then the temporaries of the statement that scope is part of, and so on. In `if let @some(v) = wrap(&make()): return 3`, `v` drops before the temporary it may borrow from. A `while let` subject's temporaries last one iteration.
- `shared[T]` drops the pointee when the atomic reference count reaches zero, not when any single handle goes out of scope.
- The method of `drop` cannot be called: its owner drops the value as well, so it would drop twice. This holds however the call reaches it: `x.drop()` on a value of a known type or behind a `some drop`, through a bound (`T: drop`, or a trait or concept that requires it), in a trait's default body, through a `deref`, and as `drop.drop(x)`. A method named `drop` of a program's own trait or `extend` block is called like any other.
- To release a value early, use the prelude function `drop(x)`, which moves `x` in and drops it. On a type without a `drop` of its own, `x.drop()` is that function called by UFCS, so it moves `x` too.
- A panic **unwinds through drops**: every live destructor on the panicking path still runs, the same as on an ordinary early return.

### Drops that read a borrow

A drop is a use of what the value borrows, when it may read it. A borrow held by such a value lasts until the value drops, even if nothing else uses the value again. What it borrows cannot be dropped, moved or changed before that.

```cinder
type hold = { r: &counter }

impl drop for hold:
    def drop(mut self):
        println("{self.r.id}")

def out_of_order() -> unit:
    var v: option[hold] = @none
    let t = make(1)
    v = @some(hold { r: &t })    # error: `t` is dropped before `v`, whose own
                                 # drop may read it
```

Declaring `t` before `v` makes this correct, since the names of a scope drop in reverse order. `drop(v)`, or a new value for `v`, ends the borrow early.

Dropping a value may read a borrow when a type inside the value has a `drop` that may:

- A `drop` written in a program may read anything its type holds: its references and views, and the values of its type parameters.
- A `drop` in the standard library reads only the references its own fields hold, and drops the elements it owns. A `list[&counter]` therefore does not keep its elements borrowed until it drops, and a `list[hold]` does. A guard of a `mutex` or `rwlock` reads the lock it came from.
- A closure's drop drops the values the closure owns. It does not read what the closure only borrows. A closure that is not known to come from one lambda, such as a parameter, a call's result or an element, may own anything.
- A generator or task that has not finished may own anything, and so may a value of a type parameter that is not `copy`.

```cinder
def demo(flag: bool) -> unit:
    var a = file.open("a")
    let b = file.open("b")
    if flag:
        consume(b)               # b moves on this path only
    a = file.open("c")           # "a" is closed here, after "c" is opened
    file.open("d").size()        # "d" is closed at the end of this statement
                                 # scope end: b is closed only if flag was false, then "c"
```

## Implementation status

- **`drop` runs at scope exit for the common case.** `checker::resolve_drop_plans` (`src/semantic/check.cpp`) resolves each droppable type's own `impl drop` plus its droppable fields; `hir::compute_drop_schedule` (`src/hir/drop_schedule.{h,cpp}`) reads the ownership graphs built from the typed core (`core::ownership_graphs`), and core lowering (`src/hir/lower_core*.cpp`) synthesizes the calls. Verified end-to-end, both backends, exact output: reverse-declaration-order drop, a moved-from binding never dropping, implicit field-wise drop for a struct with no own `impl drop`, and drop firing correctly on early `return`/`break`/`continue` (`src/testdata/std_test/scope_exit_drop.cn`). A call of the `drop` trait's method is rejected in one place, `checker::check_call`, for every kind of callee (`test_reports_every_drop_call` in `src/semantic/check_test.cpp`).
  - Pattern bindings drop in `match`, `if let`, `while let`, destructuring `let`/`let ... else`, destructuring parameters and `for` heads, including struct shorthand fields, a `match` on a field of a local, an `as` alias of the whole pattern, and an arm that owns a subject its `|` pattern binds nothing of. Any test may stand before or beside a part that needs a drop, and a guard runs before the arm takes anything (`src/testdata/codegen_stress/374_tests_on_owned_parts.cn`, `375_guard_before_the_arm_takes.cn`, `376_array_pattern_takes_elements.cn`) (`src/testdata/std_test/pattern_drops.cn`). A non-`copy` binding in an overlapping pattern is rejected (`src/testdata/semantic_ownership_check_test/reject_overlapping_owned_binding.cn`).
  - An owned `array[T, n]` drops its elements in index order, as a local, a parameter, a temporary, a field, or an element of another array (`src/testdata/codegen_stress/188_array_element_drops.cn`).
  - `for` loops own their iterator and drop it after the loop and on every jump out of it, and the loop variable, or each binding of a destructuring head, owns its element; comprehension variables do too (`src/testdata/std_test/for_loop_drops.cn`). A loop over a borrowed collection of `copy` elements walks it with the borrowing `iter` and copies each element out, so nothing is moved or dropped (`src/testdata/codegen_stress/254_for_over_borrowed_list.cn`); its pattern can only be a name or `_` for now. One over non-`copy` elements is rejected (`src/testdata/semantic_ownership_check_test/reject_consuming_loop_over_borrow.cn`).
  - Generators drop their locals as any function does, and a generator dropped before it finishes is cancelled (`hir_coroutine_cancel`): resumed with its `finished` slot set to `2`, its body returns from its start or the `yield` it is suspended at (`src/testdata/std_test/generator_drops.cn`).
  - A partly moved binding drops the fields it still owns, one by one (`pending_drop::moved_paths`, `src/hir/drop_schedule.h`).
  - Assigning over a value drops the old one first, for a local, a field of one, and a field or `*r` reached through a reference (`semantic::ownership::drop_facts_of`, `src/semantic/ownership_check.cpp`).
  - Run-time drop flags: a `let`/`var` binding or single-name parameter, or a field of one, moved on some paths only is dropped under a flag that the move clears and an assignment sets again (`drop_schedule::binding_flags`/`move_clears`, `src/testdata/std_test/drop_flags.cn`). Pattern bindings and `for` loop variables get flags the same way.
  - Temporaries drop at the end of their statement. One that a `let` borrows is in the block's scope instead (`keep_with_let` in `src/core/ownership.cpp`; `src/testdata/std_test/let_borrows_temporary.cn`, `src/testdata/codegen_stress/606_let_keeps_a_borrowed_temporary.cn`). The ownership graph lists each one that needs a drop, and where it ends, beside the bindings; the drop schedule gives lowering the list (`drop_schedule::temporaries`, `temporary_exits`), and no later stage finds temporaries for itself. The same graph rejects a borrow that outlives one (`src/testdata/std_test/temporary_drops.cn`, `src/testdata/semantic_ownership_check_test/reject_temporary_outlived.cn`). A `return`, `break`, `continue` or `?` that leaves a statement drops the temporaries it has made so far, finished operands included, each statement's after the names of the scopes inside it (`src/testdata/codegen_stress/440_early_exit_drops_innermost_first.cn`), and a `while let` subject's temporaries drop every iteration (`src/testdata/std_test/early_exit_drops.cn`, `src/testdata/codegen_stress/423_leaving_beside_finished_values.cn`). A statement that is only a value drops it (`421_owned_value_as_statement.cn`). The failure path of `?` drops the function's locals too.
  - A value whose drop may read a borrow keeps it until it drops (`graph_builder::drop_reads`, `src/core/ownership.cpp`; `report_drop_reads`, `src/semantic/ownership_check.cpp`; `src/testdata/semantic_ownership_check_test/reject_drop_reads_borrow.cn`, `accept_drop_after_borrow_ends.cn`). A borrow stored through a handle that is itself only read, such as `m.lock().set(v)` with a `mutex`, is not followed (todo 291).
  - A field or tuple element taken from a temporary by value is moved out of it, and the temporary drops the rest; one that is called or borrowed stays, and drops with it. A function or lambda whose body ends in its value drops its by-value parameters after computing the value (`src/testdata/codegen_stress/340_call_of_stored_function.cn`).
  - `list` drops its elements (`std.mem.drop_in_place`/`drop_range`), as do `clear`, `set` and `v[i] = x`; `list_into_iter` drops the elements it has not yielded (`src/testdata/std_test/list_element_drops.cn`).
  - `needs_drop[T]()` answers from the same drop plans scope exit reads, and `if` branches whose condition lowers to a literal `false` are not lowered (`src/testdata/std_test/needs_drop.cn`). It is a prelude query like `size_of`, usable in ordinary `if` conditions but not in `static if` or compile-time functions, since drop plans exist only after checking ends.
  - Unwinding through drops on panic is moot: this compiler has no stack unwinding at all (`panic` traps/aborts).
  - The prelude `drop(x)` function exists (`src/std/traits.cn`) and drops `x` when it returns (`src/testdata/std_test/swap_replace_drop.cn`).
  - The ownership checker (`src/semantic/ownership_check.h`) rejects any use after a move; `hir::compute_drop_schedule` is a separate, HIR-oriented walker that decides where drops go, and keeps its own record of which bindings were moved (see that file's doc comment).
- **`shared[T]` is implemented** in `src/std/shared.cn` over `std.mem`'s allocator and atomic primitives, with `clone`, `deref` and `drop` impls. Both backends run it (`src/testdata/std_test/shared_*.cn`, `accept_shared_expr.cn`; layout checked by `src/testdata/codegen_stress/134_shared_layout.cn`). Writing through a handle is rejected (`src/testdata/semantic_check_test/reject_mutate_through_shared.cn`), and so is a borrow through a handle that outlives it or a move out of the shared value (`src/testdata/semantic_ownership_check_test/reject_shared_borrow_outlived.cn`). A cycle of handles leaks; no test builds one, because a cycle needs interior mutability, which does not exist yet.
- **`scope` blocks work** (`src/testdata/std_test/scope_block.cn`), and so do drops for `where` bindings (`src/testdata/std_test/where_inline.cn`). The block's locals drop in reverse order at its `DEDENT`; a `where` binding drops when its `let` finishes, after the initializer is evaluated.

## See also

- [Ownership and Borrowing](14-ownership-and-borrowing.md) — ownership and moves that `drop` runs against.
- [Control Flow](../01-core/08-control-flow.md#scope) — the `scope` block, for ending a value's lifetime (and its drop) before the enclosing scope would.
- [Data-Race Freedom](30-data-race-freedom.md) — `mutex[T]`/`rwlock[T]`/`atomic[T]` for mutating behind `shared`.
