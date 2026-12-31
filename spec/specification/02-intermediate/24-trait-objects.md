# 24. Trait Objects

**Status:** Partial

`unique[trait]`, object-safety rules, and the `some trait` opaque-return-type comparison.

## Opaque Return Types: `some trait`

A function that returns a concrete type implementing a trait, but whose exact type is unnameable or unimportant, uses `some trait` as its return type. This is zero-cost static polymorphism: the compiler monomorphizes at each call site.

```cinder
def make_shape() -> some drawable:
    return @circle(10.0)

def make_iter() -> some iterator[int32]:
    return range(0, 100).filter(x => x % 2 == 0).map(x => x * x)
```

The caller sees only the trait interface:

```cinder
let s = make_shape()
s.draw()                    # works — s is known to implement drawable
# s.radius                  # error — concrete type is hidden
```

`some A` promises `A` and the traits that `A` requires, and nothing else about the hidden type:

- Methods, operators, loops, indexing and interpolation work on the value when a promised trait has them. A `some show` can be written in a string, and `x == y` needs `some eq`.
- The value meets a bound on a promised trait, and an impl for every type that has the trait serves it too.
- A concept can stand beside the traits. `some show + integer` promises that the hidden type is one of the builtin integers. The value then has their operators and conversions, copies, and works with a number literal that every integer type can hold, so `x + 1` is accepted and `x + 1000` is not. A concept with a body promises the bounds in it. The hidden type must satisfy the concept.
- It moves, whatever the hidden type is, unless the bound promises `copy`, as in `some show + copy` or `some integer`. The hidden type must then be `copy`. It can be sent to or shared with another task only when it promises that, as in `some show + send`.
- What a method returns is what the trait says. A method that returns `self` returns the same `some A`.

Each `some A` written in a return type is one type for each set of type arguments of its function. Two calls of `make_shape()` give the same type, so they can be put in one list. The results of two functions, or of a generic function at two types, have different types even when both are `some drawable`. Use a sum type (`@circle | @square`) for a closed, inspectable set of variants; use `unique[trait]` when the set is open; use `some trait` when the concrete type is static but inconvenient to name.

The hidden type is read from the function's body, with these limits:

- `some` stands for the whole result. `(some show, int32)` is an error.
- Every path returns the same type, and that type cannot contain the `some A` itself. A path may return the result of a call of the same function.
- It can depend on the function's type parameters. It cannot depend on a parameter with no written type.
- A method declared in a trait cannot return `some`, with or without a default body. Each impl would hide another type, so generic code could not name what the call returns. This is an error at the declaration. Give the trait an associated type with the bound, as in `type items: iterator[int32]`, and return `self.items`. A `generator def` in a trait is written with `some` all the same, because all generators of one item type have the same type.

## Trait Objects: `unique[trait]`

Generic bounds resolve at compile time, so `[T: show]` is monomorphized and costs nothing. But some programs must hold values whose concrete types are not known together at compile time — a `list` of user-defined shapes, handlers registered by plugins loaded at run time. That is open-world polymorphism, and it cannot be monomorphized. For it, `unique[trait]` is a **trait object**: an owned, heap-allocated value whose concrete type is erased behind the trait, its methods dispatched through a vtable. Unlike `shared[T]`, which reference-counts many read-only handles to one value, `unique[T]` has exactly one owner and allows mutation.

```cinder
trait drawable:
    def area(self) -> float64
# disk and square are structs that implement drawable

var shapes: list[unique[drawable]] = []
shapes.push(unique(disk { radius: 1.0 }))
shapes.push(unique(square { side: 2.0 }))

let total = shapes.map(s => s.area()).sum()   # each call dispatches through the vtable
```

`unique[fn(A) -> B]` is the special case where the trait is a callable (see [Closures and Capture](16-closures-and-capture.md)). Because coherence guarantees one implementation per type, a trait object's vtable is never ambiguous.

### Object Safety

A trait can be used as `unique[...]` only when it is *object-safe*:

- Every method dispatches on `&self` or `&mut self`.
- No method takes type parameters of its own.
- No method takes or returns `self` by value (the concrete size is erased).

`unique[drawable]` and `unique[show]` work; `unique[add]`, whose method takes `other: &self` and returns `self.output`, does not. Add `send`/`share` as extra bounds (`unique[drawable + send]`) to move a trait object across tasks.

### `some trait` vs. `unique[trait]`

| Feature | `some trait` | `unique[trait]` |
|---|---|---|
| Cost | Zero — monomorphized | Heap allocation + vtable |
| Use case | One concrete type, just unnameable | Open set of types, runtime choice |
| Can store in `list` | Only results of one function, at the same type arguments | Yes — uniform type |
| Escapes a function | Yes | Yes |

Reach for `unique` only at a genuinely open boundary. To merely *accept* any type implementing a trait, use a generic bound — monomorphized and free; `unique` is for *storing or returning* values whose types are not known together.

## Implementation status

- `some trait` (general existential return types) **is implemented** (`semantic::type_kind::existential_kind`, `type_table::existential`), for every function and not only `generator def`. See [Type Checking and Inference](../05-implementation/63-type-checking-and-inference.md#generics). Corpus programs 560 to 564 and diagnostics 046 and 047 cover it. A value whose hidden type is `copy` still moves in the ownership check (`expr::hides_copy`). Tests: corpus 591, 592 and 594, `reject_some_value_reused.cn`. `copy` is the only concept that can stand in a `some` (todo 530).
- `unique[trait]` **is not implemented**, and the checker reports it as not supported yet. `unique` exists only as a bare unary type constructor registered under the name `box` (`{.name = "box", .min_args = 1, .max_args = 1}` in `src/semantic/types.cpp`) with no object-safety checking, no vtable construction, and no lowering: no reference to `"box"` or `"unique"` was found in `src/hir/`, `src/bytecode/`, or `src/llvm_codegen/`. No trait-object/vtable dynamic dispatch exists anywhere in the compiler. Neither the object-safety rules nor the `some trait`/`unique[trait]` comparison table above can currently be exercised end-to-end — `unique[trait]` is design-only content, same as `unique[fn(A) -> B]` in [Closures and Capture](16-closures-and-capture.md).

## See also

- [Traits](18-traits.md) — the trait mechanism this builds on.
- [Closures and Capture](16-closures-and-capture.md) — `unique[fn(A) -> B]` as the callable special case.
- [Generics and Inference](19-generics-and-inference.md) — the monomorphized alternative when the type set is closed/known.
