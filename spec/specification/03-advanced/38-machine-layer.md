# 38. The `machine` Layer

**Status:** Partial

`machine` is a function-modifier prefix granting access to low-level machine details — raw pointers, pointer arithmetic, explicit layout, SIMD, unsafe casts, and inline assembly — inside which the compiler makes none of its usual safety guarantees.

## Syntax

`machine` is one of the `func_modifier` alternatives (`spec/cinder-grammar.ebnf`, `func_prefix`/`func_modifier`), composing with `pure`, `async`, and `static`; canonical order is `static` before `pure` before `async` before `machine`. Raw pointer types use `ptr_type = "*" type_expr | "*" "mut" type_expr`. Inline assembly is a statement, `asm_stmt = "asm" "{" ASM_CONTENT "}" NEWLINE`.

```cinder
machine def fast_sum(data: slice[float32], len: usize) -> float32:
    let p = data.as_ptr()
    var sum: float32 = 0.0
    for i in 0..len:
        sum += *(p + i)
    return sum
```

Prefixes compose:

```cinder
async machine def dma_transfer(src: *byte, dst: *mut byte, n: usize) -> result[unit, dma_error]:
    ...

pure machine def read_le_u32(p: *uint32) -> uint32:
    *p
```

## Semantics

Outside a `machine` function the compiler assumes no pointer aliasing and no invalid memory; `machine` is where that assumption is lifted. Contracts (`pre`/`post`) are permitted on `machine` functions; all checks within a `machine` body are runtime-only, not statically verified.

Facilities available inside `machine` functions, per the reference design:

- Raw pointer types `*T` and `*mut T`, and pointer arithmetic.
- Explicit memory layout via `packed` (see below — not `machine`-gated).
- SIMD intrinsics.
- Unsafe casts (`transmute`).
- Inline assembly (`asm { ... }`).
- `uninit[T, N]`, a fixed-capacity, alignment-correct buffer for `N` slots of `T` that carries no guarantee any slot holds a valid `T`:

```cinder
pub type uninit[T, N: usize]     # opaque; N slots, sized/aligned for T

machine def slot_ptr[T, N: usize](buf: &uninit[T, N], i: usize) -> *mut T: ...
machine def write_slot[T, N: usize](buf: &mut uninit[T, N], i: usize, value: T) -> unit: ...
machine def read_slot[T, N: usize](buf: &mut uninit[T, N], i: usize) -> T: ...
    # moves the value out of slot i — the caller must not treat it as initialized afterward
machine def drop_first[T, N: usize](buf: &mut uninit[T, N], len: usize) -> unit: ...
    # runs T's drop over slots 0..len only; slots len..N are assumed never initialized
machine def as_slice[T, N: usize](buf: &uninit[T, N], len: usize) -> slice[T]: ...
    # claims slots 0..len are initialized and hands back an ordinary view over them
```

Only these functions need the `machine` prefix — the unsafety is contained inside them. Ordinary, non-`machine` code is free to call them; a type built on `uninit[T, N]` calls them once, internally, and exposes a fully safe API to everyone else (`small_list[T, N]`, see [Small List](../04-stdlib/collections/47-small-list.md), is the motivating use). `uninit[T, N]`'s alignment tracks `T`'s natural alignment automatically — narrower than general per-field layout control, but sufficient to size and align a buffer to match a type the compiler already lays out.

As implemented, the buffer needs fewer operations than the sketch above: `buf[i]` and `buf[i] = v` cover `read_slot`/`write_slot`, `buf.as_mut_ptr()` covers `slot_ptr`, and `buf.len()` is `N`. See the implementation status below for what is and is not built.

`std.mem` is the worked example of this containment: every function in it is `machine` and a handful of lines long, and `std.list`'s `vector[T]` — a growable list owning its own heap storage — is written entirely against it with a fully safe public API.

### Raw memory and ownership

Memory behind a raw pointer has no owner the compiler knows about. The code holding the pointer decides which slots hold live values, and is responsible for dropping each one exactly once. These rules follow:

- A `*T` only permits reads. Assigning through it, lending what it points at with `&mut`, and calling a `mut self` method on it are errors, also through a field, an element, or another pointer. This depends on the pointer's type alone, so declaring the pointer with `var` does not permit a write, and a `*mut T` held by a `let` does.
- `.` does not read through a raw pointer. A field or method of the value it points at is reached as `(*p).x` or `p[i].x`.
- A raw read, `p[i]` or `*p`, is a bitwise copy whatever the element type. For a type that is not `copy`, the read gives the caller ownership of the value, and the slot must then be treated as empty.
- A raw write, `p[i] = v`, takes ownership of `v` and never drops what the slot held before, since the slot may be uninitialized.
- A `machine` method that stores its argument behind a raw pointer through a `&self` can put a borrow where another holder of the pointer reads it later. The ownership check follows such stores for the types of `std.sync` only. The author of any other such type must keep borrows out of it, or take `mut self` and have no second handle.
- `std.mem.drop_in_place[T](p: *mut T)` runs `T`'s drop glue on the value at `p` and leaves the slot empty. It does nothing for a type that needs no drop.
- `std.mem.forget[T](value: T)` takes ownership of `value` and never drops it. A collection that has moved each element out of an `array[T, n]` by raw reads uses it to give up the array, as `list.from_array` does.
- `needs_drop[T]() -> bool` (a prelude query, like `size_of`) answers whether `T` needs a drop. It folds to a constant, so a loop guarded by it disappears for a type that needs none.

### Atomic operations

`std.mem.atomic_fetch_add(p: *mut usize, n: usize) -> usize` and `std.mem.atomic_fetch_sub(p: *mut usize, n: usize) -> usize` update the `usize` at `p` in one atomic step and return the value it held before. Both use acquire-release ordering and wrap on overflow. `p` must be non-null and 8-byte aligned. They exist so that a reference count, such as the one in `shared[T]`, can be written in Cinder.

A collection built on raw memory uses these to meet [the element rule](../02-intermediate/17-shared-ownership-and-drop.md#owners): its `drop` calls `drop_in_place` on each slot that holds a value, and a method that overwrites a live element drops it first.

```cinder
impl[T] drop for list[T]:
    machine def drop(mut self) -> unit:
        if needs_drop[T]():
            for i in 0..self.len:
                drop_in_place(&mut self.data[i])
        free(self.data, self.cap)
```

### `packed` struct layout

`packed` is a struct-only modifier — fields laid back-to-back with no padding, final size rounded up to the widest field's alignment (or not rounded at all when packed) — and is available on any struct declaration, **not** gated by `machine`; see [Type Declarations](../01-core/10-type-declarations.md) for the full field-layout rules. Finer-grained per-field `layout`/`align`/`offset` control beyond `packed` remains aspirational.

## Implementation status

- **Implemented:**
  - `machine` parses and composes with the other function modifiers (`is_machine` on `ast::type_modifiers`, `token_kind::kw_machine`), and now **grants a real capability**: every raw-memory operation below is refused outside a `machine` function (`checker::require_machine_context`, `src/semantic/check.cpp`). Until this landed the modifier was syntax with nothing behind it.
  - `packed` on struct declarations, fully implemented and tested end-to-end (layout computed by `src/runtime/layout.{h,cpp}`, exercised by `src/testdata/codegen_test/packed_struct_layout.cn` and `src/testdata/semantic_check_test/accept_packed_struct.cn`/`report_packed_on_sum_type.cn`).
  - Raw pointer types `*T`/`*mut T` parse, intern (`type_kind::ptr_kind`), and lower on both backends.
  - `.as_ptr()` / `.as_mut_ptr()` on a `list[T]`, `slice`/`slice_mut[T]`, `str`, fixed `array[T, N]`, and `uninit[T, N]` — the address of element 0 of the receiver's data block (`hir_container_data`, read through the same `resolve_container_view` indexing uses, so the two cannot disagree about where elements start). A write through a `*T` is refused by the ownership check ([chapter 14](../02-intermediate/14-ownership-and-borrowing.md)).
  - **Pointer arithmetic and raw read/write, spelled as indexing:** `p[i]` reads and `p[i] = v` writes at `p + i * size_of[T]()`, and `&p[i]` is the offset address. Unchecked — a raw pointer carries no length, which is the whole distinction from a `slice`. `*p` is `p[0]`.
  - `p == q` and `p != q` compare the addresses two raw pointers hold. The pointers must have the same pointee type; a `*mut T` may be compared with a `*T`. They read no memory, so they need no `machine`. Every raw pointer type satisfies a `T: eq` bound (`std.traits` has the impls), whatever it points to. So `contains(pointers, p)` works for a generic `contains`, a tuple that holds a pointer has `==`, and a struct that holds one can derive `eq`. A raw pointer has no other operator, and no `ord` or `hash`.
  - `size_of[T]()` and `align_of[T]()`, answered from the same layouts both backends read every field offset and element stride from, so a `size_of[T]()` cannot disagree with the stride `T` actually occupies. `size_of` previously type-checked to `usize` and then failed to lower at all.
  - `ptr_cast[U](p)` — reinterprets a raw pointer's pointee type. No code: every raw pointer is an address. Mutability follows the operand, so a cast can never *gain* the right to write. A reference operand (`&T`/`&mut T`) is accepted too and gives a pointer to the place it borrows; the prelude's `swap` and `replace` are written with it.
  - `uninit[T, N]` and genuine stack storage for it: an `alloca` in the LLVM tier's entry block, a statically-sized frame-local byte range (`op_stack_alloc`) in the bytecode tier. `buf[i]` is bounds-checked against `N` (a compile-time constant, so the check is free); `.len()` folds to `N`; `.as_mut_ptr()` hands out the buffer. Buffers are zero-filled, which `uninit` does not promise — it only removes the nondeterminism, so a read of an unwritten slot fails the same way every run. A function's `uninit` buffers together may use at most **1 MiB** of frame storage (`hir::k_max_frame_stack_bytes`); a larger frame is a compile error on every backend, naming each contributing buffer. The limit holds for a function's other variables and temporary values too: a frame that is over 1 MiB in total is an error at the largest of them when the program is run, built, or evaluated at compile time. Lambda bodies are frames of their own. A callee holding a buffer is never inlined (which would move the buffer into the caller's budget), and a function owning a buffer makes no tail calls (a callee may still point into it). On the LLVM tier every function carries inline stack probes, so running out of thread stack under the limit faults on the guard page instead of stepping past it.
  - Raw heap memory: the `rt_alloc`/`rt_realloc`/`rt_free` intrinsics (`src/runtime/allocator.h`), wrapped in typed, element-counted form by [`std.mem`](../04-stdlib/collections/43-list.md). The allocator is selectable at run time (`CINDER_ALLOCATOR=system|arena`).
  - `std.mem.atomic_fetch_add`/`atomic_fetch_sub`, over the inline intrinsics `rt_atomic_fetch_add`/`rt_atomic_fetch_sub` (`src/intrinsics.h`). The VM has an opcode for each; the LLVM tier emits one `atomicrmw` with `acq_rel` ordering. Neither calls into the runtime.
- **Not implemented:**
  - The four named machine functions in the sketch above (`slot_ptr`, `write_slot`, `read_slot`, `drop_first`, `as_slice`) do not exist under those names. `slot_ptr`/`write_slot`/`read_slot` are subsumed by `buf.as_mut_ptr()` and `buf[i]`. `as_slice` has no equivalent: there is no way to form a `slice[T]` over the first `len` slots of a buffer. `drop_first` is blocked on `drop_in_place`.
  - `std.mem.drop_in_place` exists, written in Cinder as a raw read handed to the prelude's `drop(x)`, with `drop_range` for a run of slots. `needs_drop[T]()` exists and `drop_in_place`/`drop_range` are guarded by it, so a loop over elements that need no drop is not lowered. It works in ordinary `if` conditions only, not in `static if`.
  - `small_list[T, N]` ([Small List](../04-stdlib/collections/47-small-list.md)) is now *buildable* on `uninit[T, N]`, but has not been built.
  - `transmute` does not exist anywhere in the source tree.
  - SIMD intrinsics do not exist.
  - `asm_stmt` parses to an AST node and type-checks to `unit`, but nothing builds it. The checker reports an `asm { ... }` block as not supported yet (`spec/todo.md` item 206).
  - `machine` does not relax any *other* rule: arithmetic overflow still traps, and the borrow/move checkers still run. It gates raw-memory access and nothing more.
  - Contracts (`pre`/`post`) on `machine` functions are not special-cased in any way.

## See also

- [Type Declarations](../01-core/10-type-declarations.md) — `packed` and general struct layout.
- [Small List](../04-stdlib/collections/47-small-list.md) — the motivating consumer of `uninit[T, N]`, now buildable on it.
- [List](../04-stdlib/collections/43-list.md) — `std.mem` and `vector[T]`, the first things built on this layer.
