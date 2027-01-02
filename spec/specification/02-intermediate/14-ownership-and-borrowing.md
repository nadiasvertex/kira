# 14. Ownership and Borrowing

**Status:** Partial

Ownership transfer on assignment and call, which types copy instead of moving, moving out of places, `&`/`&mut` borrowing, and the invariant that a borrow never outlives what it borrows.

## Ownership

1. Assigning a value or passing it to a function transfers ownership by default. The source binding is no longer accessible afterward. Values of a `copy` type (below) are copied instead, and the source stays usable.
2. Every value has exactly one owner at a time. When the owner goes out of scope while still holding the value, the value is dropped (see [Shared Ownership and Drop](17-shared-ownership-and-drop.md)).

```cinder
def process(data: list[int32]) -> int32:    # takes ownership of data
    ...

let numbers = [1, 2, 3]
let result = process(numbers)
# numbers is no longer accessible here — process owns it now
```

To use a value again after a call, lend it instead.

## Copy and move

Whether using a value by value copies it or moves it depends only on its type. A type is `copy` when a bit-for-bit duplicate is an independent, correct value that owns nothing the original also owns. Every other type moves.

These types are `copy`:

- the scalars: `bool`, `char`, `byte`, `unit`, and every integer and floating-point type
- `str`, which is a read-only view of bytes it does not own
- `&T` for any `T`, and the raw pointers `*T` and `*mut T`
- the read-only view `slice[T]`
- the ranges `range[T]`, `closed_range[T]` and `range_from[T]`, when `T` is `copy`
- a sum type — a user sum, `option[T]` or `result[T, E]` — whose every variant payload is `copy` and that does not implement `drop`, including a sum whose variants carry nothing (`ordering`). A sum value never changes after it is built, so sharing it is a copy.

Every other type moves, including `string` (which owns its bytes and frees them when dropped), `&mut T`, `slice_mut[T]`, function values, and every other struct, tuple, fixed array and `list`, whatever they contain: each of those can be changed in place. A type that implements `drop` is never `copy`.

`copy` is a built-in concept (see [Concepts](../03-advanced/35-concepts.md)). Like any concept it is satisfied structurally, with no `impl`, and it can be used as a bound:

```cinder
def larger[T: copy + ord](a: T, b: T) -> T:
    return if a > b: a else: b
```

A type parameter is `copy` only under a `copy` bound. Without one, a value of type `T` moves, and a second use after a move is rejected exactly as it is for a concrete type:

```cinder
def keep_if[T](x: T, pred: fn(T) -> bool) -> option[T]:
    if pred(x):          # moves x into pred
        return @some(x)  # error: `x` used after being moved
    return @none
```

The fix is to lend the value (`pred: fn(&T) -> bool`) or to require `T: copy`. Inside `static if implements[T, copy]():` the taken branch may copy a `T`; the other branch is checked without that fact ([Generics](19-generics-and-inference.md), *Bounded Generics*).

A `copy` bound holds in the declaration that writes it, like any other bound. A method's `where T: copy` says nothing in the other methods of its block. A bound on a sum or a range says that the parts it depends on are `copy`: under `where option[T]: copy`, both `T` and `option[T]` copy. Under `where &T: copy` nothing is learned about `T`, since every `&T` copies. A `copy` bound on a type that can never copy, such as `(T, T)`, `string` or `option[list[T]]`, is an error at the bound.

An array fill `[v; n]` puts the same value in every element, so `v` must be `copy`.

A `string` is lent as a `str` wherever a `str` is expected. The `str` borrows the `string` like any other loan: the `string` cannot be moved or dropped while the `str` is in use. When the `string` is not a place (an interpolation, a call result), it lives in a temporary that is dropped at the end of the statement, so a `str` made from it cannot be kept longer. Returning a lent `str`, or storing it where it outlives its statement, is an error, and the diagnostic says to keep the `string`. See [Strings](../01-core/07-strings.md).

## Moving out of places

A place is a local, or a field, element, or dereference reached from one: `p`, `p.a.b`, `xs[i]`, `*r`. Using a place by value moves out of it unless its type is `copy`.

- **Fields of a local.** Moving out of a field of a local the function owns is a partial move. The moved field cannot be used again, and neither can the whole local, until the field is assigned a new value. The other fields stay usable. When the local goes out of scope, only the fields it still owns are dropped.
- **A type with its own `drop`.** A field of a value whose type implements `drop` cannot be moved out, because that type's `drop` needs the whole value.
- **Matching.** `match`, `if let`, `while let`, and a destructuring `let` on a field, element, or dereference move out of it only when a pattern binds a non-`copy` part by value. A pattern that binds only `copy` parts, or nothing, leaves the place as it was. To bind parts of a place that cannot be moved out of, match on a borrow of it (`match &self.head`). A name for a non-`copy` part of a place behind a reference is a borrow of that place (see [Parts behind a reference](../01-core/09-pattern-matching.md#parts-behind-a-reference)).
- **Elements and dereferences.** Moving out of `xs[i]`, `*r`, or a field reached through a reference or through a lent `self` is an error. The owner of that storage would still drop the value later, so the move would give it two owners. Borrow the place instead, or exchange it with `swap`, `replace`, or a collection method that removes the element, such as `pop`.

```cinder
type job = { name: str, input: list[int32], output: list[int32] }

def split(j: job) -> list[int32]:
    let out = j.output         # partial move: j.output is gone
    println(j.name)            # fine: j.name is untouched (and copy)
    return out                 # j.input is dropped at the end of split

def first(xs: &list[list[int32]]) -> list[int32]:
    return xs[0]               # error: cannot move out of `xs[0]`
```

Assigning to a place that still holds a value drops the old value, after the new value has been computed. Assigning to a place that was moved out of fills it again without dropping anything.

## Borrowing

A borrow lends a value without giving up ownership: the owner keeps it, and whoever holds the borrow may use the value but not move it. Most borrows are made for a single call, but a borrow is also a value in its own right — it may be bound to a name, stored in a struct field or collection, and returned, as long as it never outlives the value it borrows. There are no lifetime annotations: the compiler tracks how long each borrow is held by following the values that carry it.

Syntax: `&` marks an immutable-borrow parameter type and, at the call site, lends the value; `&mut` does the same for a mutable borrow. Writing `&mut` at the call site is the idiomatic form and keeps mutation-through-a-call visible where it happens. Two borrows are also created implicitly: a bare argument passed to a `&`/`&mut` parameter is borrowed rather than moved (implicit autoref), and a method receiver `x` in `x.m(...)` is borrowed for the call, unless the method takes `self` by value (see [Receivers](#receivers)). These implicit borrows obey exactly the same rules below as an explicit `&`/`&mut`. A `&&T` parameter takes a `T`, a `&T` or a `&&T`, and the call borrows as often as it needs to. In a generic function `T` is solved from what is under the references. A call never adds a `&mut` below another borrow: a `&&mut T` parameter takes a `&mut T` and not a `T` or a `&T`.

```cinder
def sum(data: &list[int32]) -> int32:
    var total = 0
    for x in data: total += x
    return total

let numbers = [1, 2, 3, 4, 5]
let total = sum(&numbers)                # lend it; numbers is still accessible

def double_all(data: &mut list[int32]) -> unit:
    for i in 0..data.len():
        data[i] = data[i] * 2

var ns = [1, 2, 3]
double_all(&mut ns)    # ns is now [2, 4, 6]
```

The declared rules:

- Any number of immutable borrows (`&`) may exist simultaneously.
- At most one mutable borrow (`&mut`) may exist at a time.
- A mutable borrow cannot coexist with any immutable borrows.
- While a borrow is held, the borrowed value cannot be moved or replaced, and cannot be changed except through a `&mut` borrow — nor, while a `&mut` borrow is held, read directly.
- A borrow cannot outlive the value it borrows. In particular, a function cannot return a borrow of one of its own locals — scalar or not, directly or through a call — since every local is gone once the function returns. A borrow of a parameter the function was itself lent, or of a part of one, may be returned; the caller then keeps that value borrowed for as long as the returned borrow is used.
- A value whose `drop` may read what it borrows holds the borrow until it drops, not only until its last use (see [Drops that read a borrow](17-shared-ownership-and-drop.md#drops-that-read-a-borrow)).
- A `&T` may be copied freely; a `&mut T` is exclusive, so binding or passing it by value moves it.
- What is reached through a `&mut` or a mutable view keeps that `&mut` or view borrowed, and the value that holds it. It makes no difference whether it is reached directly or by a call.

```cinder
type pair = { a: int32, b: int32 }

def second(q: &pair) -> &int32:    # a borrow of part of the caller's pair
    return &q.b

def dangle() -> &int32:
    let n = 5
    return &n                       # error: `n` is gone once `dangle` returns
```

```cinder
type lines = { all: &mut list[int32] }

def first(x: &mut lines) -> &mut int32: &mut x.all[0]

var sm: slice_mut[int32] = &mut xs[0..3]
let w = sm[0..2]
sm[0] = 9                           # error while `w` is in use

var x = lines { all: &mut ys }
let f = first(&mut x)
x.all.push(4)                       # error while `f` is in use
```

When a function returns a borrow, the compiler does not know which argument it came from, so the caller keeps *every* value it lent that call borrowed while the result is in use. A view (see [Views](15-views.md)) is the same kind of tracked borrow, of a range or element of a collection.

## Receivers

How a method takes its receiver is stated by how it writes `self`, and by nothing else. There are three ways:

| Written | Also written | The method |
|---|---|---|
| `self` | `self: &t` | borrows the receiver with `&`, and only reads it |
| `mut self` | `self: &mut t` | borrows the receiver with `&mut`, and may change it |
| `self: t` | `self: self` | takes ownership of the receiver |

`t` is the type the method is on. Any other type is an error. So is `mut self: &t`: the type says that the method only reads the receiver, and a method that changes it writes `self: &mut t` or `mut self`. A name for a reference type is an error too, so that the method's first line shows whether it takes ownership.

A `self` taken by value is an ordinary parameter. The method owns it: it may move it, or a field of it, to somewhere else, change it in place, or let it drop when the method returns. The caller gives the value up, so using the receiver after the call is an error unless its type is `copy`:

```cinder
type builder = { parts: list[string] }

extend builder:
    def count(self) -> usize: self.parts.len()
    def finish(self: builder) -> list[string]: self.parts

let b = builder { parts: ["a".to_string()] }
let n = b.count()        # borrows b
let parts = b.finish()   # moves b
b.count()                # error: `b` used after being moved
```

- Such a call needs a receiver that can be moved out of: a value the caller owns, or a new one. Calling it through a reference, on an element, on a captured value, or on a value reached through `deref` is an error unless the type is `copy`.
- A borrow of a part of a `self` taken by value cannot be returned, since `self` is dropped when the method returns.
- A trait's method states the receiver for every impl. An impl that takes it another way is an error, because code that knows only the trait passes the receiver as the trait says.
- `into_iterator`'s `into_iter(self: self)` is an ordinary method of this kind. It is why `for x in xs` consumes `xs`.

The table holds for a scalar too. In a `mut self` method `self` is a `&mut`, so the method reads and writes the number through `*self`, and the caller sees the change. The call needs a receiver that may change, so it is an error on a `let`:

```cinder
extend int32:
    def raise(mut self, by: int32) -> unit:
        *self += by

var n = 3
n.raise(4)      # n is 7
let k = 3
k.raise(4)      # error: `k` is bound with `let`
```

A scalar that is only read, `self`, is passed as a copy, which reads the same and is written without a `*`. A borrow of that copy cannot be returned. A method that returns a borrow of its scalar receiver writes `self: &int32`.

## Implementation status

- All of this chapter's rules — ownership transfer, the four borrow rules, and the view and closure borrows of the next two chapters — are enforced by one pass, `check_ownership` (`src/semantic/ownership_check.cpp`), run on the typed core after type checking (`src/driver/driver.cpp`). It checks every function the core holds: the user's code, the standard library, generic bodies, and impls made by a `deriving` clause or an item splice. A diagnostic in a derived impl is placed at the `deriving` clause. A file with an ownership error never reaches lowering.
- Each function, lambda and task body is lowered from the typed core to a small control-flow graph of ownership events (`src/core/ownership.cpp`): every access to a local — read, move, borrow, write, and the end of its scope — and every flow of borrows from one value to another, in evaluation order. Loops, early exits (`return`, `break`, `continue`, `?`), and every pattern-binding form are ordinary edges and assignments in that graph, so no construct is handled by a special case.
- **Moves.** A forward "maybe moved" pass: passing a value by value, binding it, returning it, matching on it, or capturing it by move moves it, and any later use on *some* path is rejected — including the next iteration of a loop, and a use after a move in only one branch. Scalars, raw pointers, `&T` references and shared views copy. A bare argument passed to a `&`/`&mut` parameter is lent, not moved (the parameter's passing mode is recorded once by the checker, `call_argument_mapping::passing_by_param`).
- **Loans.** A *loan* is one borrow of a local: an explicit `&`/`&mut`, an implicit autoref of an argument or method receiver, a `slice`/`cell` view made by indexing, or a closure's `&`/`&mut` capture. A loan is live exactly as long as some value carrying it is live: the call whose arguments are being evaluated, a view binding, a struct that stores a view, a closure, a `for` loop's source, or the returned value. Liveness is computed backward over the graph (last use, not lexical scope), so a view that is overwritten before it is read again is dead in between. A value whose drop may read what it borrows is live until it drops or is moved away (see [Drops that read a borrow](17-shared-ownership-and-drop.md#drops-that-read-a-borrow)).
- **Exclusivity.** Every access is checked against the live loans of the local it touches, with one table: a read conflicts with a live `&mut`; a `&` borrow conflicts with a live `&mut`; a `&mut` borrow, a write, a move, or the end of the local's scope conflicts with any live loan. A method receiver's mutable autoref is two-phase (as in Rust): a shared reservation while the call's arguments are evaluated, activated as `&mut` when the call runs — so `xs.set(i, xs.get(j))` is accepted and `xs.set(i, take(&mut xs))` is not.
- **Names of patterns.** A name for a part that is neither copied nor moved is a loan of the matched place, live while the name is used. A guard holds a loan of the whole matched place while it runs. Two names from one pattern stand for separate parts, so they do not conflict. Tests: `borrows_test` in `src/test_grid/`, `reject_write_under_pattern_name.cn` and `reject_change_in_guard.cn`.
- **Borrows through a `&mut`.** A borrow made through a `&mut` or mutable view that another value holds is a loan of that value too, in a body and through a call (`graph_builder::may_reborrow`). One made through a `&` is not, since the `&` can be copied out. So the `next` of an iterator over `&mut T` cannot return `&mut self.src[i]`: the iterator would stay borrowed, which the trait does not allow. The library's `list_iter_mut` lends each element through a raw pointer in a `machine` method. Tests: `reject_use_behind_view_of_mutable_view.cn`, corpus `637_views_of_mutable_views.cn`.
- **Dangling borrows.** A loan still carried by a live value when the local it borrows goes out of scope is rejected: a view outliving the block of its source, or a returned view or closure that borrows one of the function's own locals. Views of borrowed parameters and of a lent `self` may be returned; the caller then keeps that data borrowed.
- **Stored and returned borrows.** A `&`/`&mut` is a value like a view: bound, stored in an aggregate, or returned, it is a loan carried by whatever holds it, with the same exclusivity and dangling checks. A `&mut T` is move-only, so it cannot be copied into a second live alias. A reference returned by a call reads the original storage on both backends (checked for a scalar local and a struct field).
- **Function summaries.** The language has no lifetime annotations, so the compiler infers from each function's body which arguments its result may borrow, which borrows it may store where a `&mut` argument points, and which a task it spawns outside a `crew` may borrow. The summaries are inferred over the whole program, recursion included, and recorded in each module's metadata. A call applies its callee's summary, so `pick(&a, &b)` whose body returns a borrow of `a` keeps only `a` borrowed. A call without a body to infer from (through a trait bound, a function value, an intrinsic) uses what its signature allows: a result or `&mut` argument whose type can carry a borrow may receive the borrows of an argument it can hold, and a borrow of an argument's place only when that type can point at it. A type parameter counts as able to carry a borrow, except one bounded by a category (`T: numeric`, `T: integer`), which is always a builtin scalar. Through a function value, a `T` holds only what arrived as a `T`. Through a trait bound, the impl may make a `T` from anything an argument holds, but not from a borrow of an argument itself: an impl method must stay within what its trait method's signature allows, because generic code calls it knowing only that signature. A closure keeps nothing its caller gives it, so a closure body may not store a borrow from its parameter in a captured value.
- **Stores through parameters.** A borrow stored where a parameter points (`*out = v`, `out.push(&n)`, through a local alias, a by-value argument that holds a `&mut`, or a closure's capture) must outlive what the caller can see: a borrow of the callee's own local is rejected (`cannot store a borrow of the local `n` through parameter `out``), and the caller's argument carries every borrow the callee may store in it. Tests: `reject_callee_stores_local_borrow.cn`, `reject_caller_mutates_after_callee_store.cn` and the other `reject_*store*` fixtures in `src/testdata/semantic_ownership_check_test/`.
- **Stores through a lock, channel or watch.** The handles of `std.sync` are the one way to store a borrow through a `&`. They may hold borrows only of values declared before the lock, channel or watch is made, and what one handle stores is held by every other ([Borrows in locks, channels and watches](29-channels-and-sync-primitives.md#borrows-in-locks-channels-and-watches)). Tests: `reject_late_borrow_in_shared_cell.cn`, `reject_borrow_kept_by_shared_cell.cn`, corpus `443_borrows_in_locks_and_channels.cn`.
- **References are addresses.** A `&x`/`&mut x` is the address of the place `x`, for every type, on both backends; a `*r` loads from it. A lent `self` in a method on a heap-represented type is a `&T` (`mut self`: `&mut T`); a scalar `self` is passed by value, and a scalar `mut self` is a `&mut T` (`checker::lent_self_type`). The checker still lets a `&T` stand where a `T` is expected for heap-represented types; lowering spells every such borrow and deref out (`hir::make_references_explicit`, `src/hir/reference_check.cpp`), and the driver rejects any it missed (`find_implicit_references`) rather than run it.
- Borrows are compared by field path: a loan is rooted at the deepest field of the place it borrows, stopping at a dereference, an element or a variant payload, so `&mut p.a` and `&mut p.b` do not conflict. An element borrow covers the whole collection.
- **Receivers** are implemented. `declared_receiver` (`src/semantic/receiver.h`) reads the mode from the declaration, and every stage uses it: the checker for the type of `self`, for comparing an impl with its trait and for `deref`, the emitter for the core's `receiver_mode`, and the ownership check from there. After the checker a `self` taken by value is a parameter like any other. Tests: `receivers_test` in `src/test_grid/`, `lent_receivers_test` for scalars behind `mut self`, corpus `407_self_by_value.cn` and `588_scalars_changed_by_methods.cn`, `src/testdata/std_test/self_by_value_drops.cn`.
- **A lent `self` is a reference.** Moving a non-`copy` part out of it, or out of anything reached through a reference, is rejected, in a generic body too, where a type parameter counts as non-`copy` unless a bound says otherwise. Tests: `reject_method_moves_out_of_self.cn`, `reject_generic_method_moves_out_of_self.cn`.
- **`string` and `str`.** The checker accepts a `string` where a `str` is expected, and the emitter makes the lending a call of `string.as_str` on the string's place. The ownership graph treats `str` as a view whose pointee is `byte`, so a lent `str` is a loan of its `string`. Returning a lent `str` or keeping one past its statement is rejected (`src/semantic/ownership_check_test.cpp`). A `string` is dropped by the same rule as any owner: a local, field, closure, task, generator, moved argument or temporary.
- The source material's `E0013` example is illustrative only — this compiler attaches no numeric error codes to diagnostics.
- **Copy and move** is implemented. `type_table::is_copy` (`src/semantic/types.cpp`) classifies the built-in `copy` types, and `type_classes::copy_when` gives, for each sum and range that can copy, the type parameters that must be `copy` for it to (`checker::copies_when`); the checker answers the `copy` concept (`src/std/traits.cn`) from it, and the ownership graph uses it to decide what moves. A type parameter moves unless a fact of the declaration being checked says it is `copy` (`type_facts::copies`, `checker::copies`); the core carries a method's bounds on its block's parameters with the method (`function::copy_params`). `checker::report_copy_bounds` reports a bound no type meets. Tests: `accept_copy_values_reused.cn` and `reject_type_param_reused_after_move.cn` (`src/testdata/semantic_ownership_check_test/`), `reject_copy_bound_of_other_method.cn` and `reject_some_value_reused.cn` beside them, `report_copy_bound_unsatisfied.cn`, `report_copy_bound_never_met.cn` and `report_bounds_kept_to_their_method.cn` (`src/testdata/semantic_check_test/`), corpus 590 and 593. A category bound (`T: integer`, `T: numeric`) implies `copy`.
- **Writes behind a read-only place.** An assignment, a compound assignment, a `&mut`, or a call of a `mut self` method that would change something behind a `&T`, a raw pointer `*T`, or a shared view is rejected, whatever the place is reached through: a field, an element, another pointer, a pattern's name, or a capture. The check is `graph_builder::reject_shared_write` (`src/core/ownership.cpp`). Tests: `reject_shared_reference_write.cn` and `reject_raw_pointer_write.cn` (`src/testdata/semantic_ownership_check_test/`).
- **Moving out of places** is implemented in the ownership graph (`src/core/ownership.cpp`). A part of an owning local reached through fields alone is tracked as its own `field_path` local, so a partial move, a use of the whole afterward, and a refill by assignment are all ordinary moves and writes in the "maybe moved" pass. A move the rules forbid is an `invalid_move_event`, reported by `check_ownership`. A borrow written in the place itself lends its value as a named one does, so `f(*(&mut xs[0..2]))` and `f(*(&make()))` are rejected like `f(*r)`. A raw-pointer read is not a blocked move (ch. 38). Tests: `accept_partial_moves.cn`, `reject_moves_out_of_places.cn` and `reject_moves_out_of_written_borrows.cn` (`src/testdata/semantic_ownership_check_test/`).
  - A direct call of `index_at` that would copy out an element that is not `copy` is rejected (`graph_builder::duplicates_element`), as chapter 43 describes. Test: `reject_at_of_owned_element.cn`.
  - Not yet implemented: `match` on a whole local still moves it even when no pattern binds a non-`copy` part. The codegen corpus (`src/testdata/codegen_stress/`) is held to the ownership rules too. The standard library is checked like user code.

## See also

- [Views](15-views.md) — the one first-class way for a borrow to outlive a call.
- [Closures and Capture](16-closures-and-capture.md) — borrow vs. move capture follows the same rules.
