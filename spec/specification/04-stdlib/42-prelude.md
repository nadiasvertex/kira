# 42. The Prelude

**Status:** Implemented

The prelude is the set of names available in every module without a `use` declaration. It is injected by the driver for every file unless the file opts out.

## Contents

**Types:** `bool`, `char`, `str`, `unit`, `byte`, all numeric types (`int8`..`int128`, `uint8`..`uint128`, `float32`/`float64`/`float128`, `isize`, `usize`), `array`, `slice`, `mut slice`, `option`, `result`, `list`, `unique`.

**Traits:** `eq`, `ord`, `hash`, `show`, `from`, `into`, `add`, `sub`, `mul`, `div`, `rem`, `neg`, `drop`, `clone`, `deref`, `index`, `index_ref`, `index_mut`, `index_view_mut`, `index_set`, `from_array`, `contains`, `step` (the value after this one, for the integers and `char`), and the remaining arithmetic operator traits. `clone` and `deref` are declared in `std.traits` and specified in [Traits](../02-intermediate/18-traits.md#deref).

`index`, `index_ref`, `index_mut` and `index_set` are what make `v[i]`, `&v[i]`, `&mut v[i]` and `v[i] = x` work on a user type, and `from_array` is what makes `let v: my_type = [1, 2, 3]` work — the operators that used to be reserved for the built-in sequences.

| Written | Trait | Method | Result |
|---|---|---|---|
| `v[i]` | `index[I]` | `index_at(self, i: I)` | `self.output`, which the impl chooses |
| `&v[i]` | `index_ref[I]` | `at_ref(self, i: I)` | `&self.output` |
| `&mut v[i]`, `v[i] += x` | `index_mut[I]` | `at_mut(mut self, i: I)` | `self.output_mut`, which the trait sets to `&mut self.output` |
| `&mut v[a..b]` | `index_view_mut[I]` | `view_mut(mut self, i: I)` | `self.view`, which the impl chooses; the expression lends it as a `&mut self.view` |
| `v[i] = x` | `index_set[I]` | `set_at(mut self, i: I, value: self.output)` | |
| `x in v` | `contains[T]` | `contains(self, item: &T)` | `bool`; see [Operator Overloading](../02-intermediate/20-operator-overloading.md#membership-in-and-not-in) |

An impl cannot set `output_mut` to another type. A type that hands out a mutable view and not a reference, as a `list` does for a range, implements `index_view_mut`. If a type has both for one key, `&mut v[i]` uses `index_mut`. A write to an element of such a view, `v[a..b][0] = x`, also goes through `view_mut`.

`v[i] += x` on an element whose `+` is a method borrows the element with `index_ref` while the method runs, and calls `at_mut` afterwards to store the result. So `v[0].name += v[1].name` is allowed. `v` and `i` are evaluated once. When the type has no `index_ref` for the key, or the key is not `copy`, `at_mut` is called once, before the method, and `x` may not borrow `v`.

On a type with no `index_mut` for the key, `v[i] += x` reads the element with `index` and stores the result with `index_set`. `v` and `i` are evaluated once. The key is used twice, so its type must be `copy`.

**Concepts:** `copy`, `send`, `share`. `copy` is satisfied by the types listed in [Ownership and Borrowing](../02-intermediate/14-ownership-and-borrowing.md#copy-and-move). It is declared in `std.traits` and answered by the checker, not by its body.

**Functions:** `println`, `print`, `panic`, `assert`, `size_of`, `align_of`, `ptr_cast`, `uninit`, `args`, `env`, `drop`, `swap`, `replace`.

The three ownership functions exist so that a value can leave a place it cannot be moved out of (see [Ownership and Borrowing](../02-intermediate/14-ownership-and-borrowing.md#moving-out-of-places)):

```cinder
def drop[T](x: T) -> unit                    # takes x and drops it now
def swap[T](a: &mut T, b: &mut T) -> unit    # exchanges the two values
def replace[T](dest: &mut T, value: T) -> T  # stores value, returns the old one
```

All three are in `std.traits` (`src/std/traits.cn`). `swap` and `replace` move values with raw reads and writes through `ptr_cast` of the references, so neither value is dropped; `drop(x)` is an empty function whose by-value parameter drops when it returns. Tested by `src/testdata/std_test/swap_replace_drop.cn`.

Four of these are not ordinary functions but compiler-answered forms, each taking its argument in brackets:

- `size_of[T]()` and `align_of[T]()` are constants: the bytes a `T` occupies and the boundary it must start on, answered from the same layouts both backends read every field offset and element stride from. A value is stored inline, so a struct answers the size of its fields with their padding (`{ a: int32, b: int64 }` is 16), and a `list` or `str` answers the size of its own header. That is the number a collection needs to stride its storage by. `size_of(expr)` is also accepted, asking about the expression's type; the expression is type-checked but never evaluated.
- `ptr_cast[U](p)` reinterprets a raw pointer as pointing at a `U`. Mutability follows the operand, so a cast can never gain the right to write.
- `uninit[T, N]()` is a fixed-capacity, alignment-correct buffer of `N` slots sized for `T`, allocated in the enclosing frame rather than on the heap.

The last three are raw-memory operations and are refused outside a `machine` function — see [The `machine` Layer](../03-advanced/38-machine-layer.md). `size_of`/`align_of` are not gated: they only ask about a type.

Each prelude type/trait/function is specified in full in its owning chapter — this list is an index, not the normative definition of any of them. See [Built-in Types](../01-core/02-built-in-types.md), [Traits](../02-intermediate/18-traits.md), [Error Handling](../01-core/11-error-handling.md) (`option`/`result`), [Views](../02-intermediate/15-views.md) (`slice`), [Trait Objects](../02-intermediate/24-trait-objects.md) (`unique`), and [Data-Race Freedom](../02-intermediate/30-data-race-freedom.md) (`send`/`share`).

**Methods:** those of the `extend` blocks in `std.iter`, `std.list`, `std.option`, `std.result`, `std.shared` and `std.string` ([Extension Methods](../02-intermediate/22-extension-methods.md)). Those of another module, such as `std.time` or `std.io`, need a `use` of it.

## Opting out

A file that declares `no_prelude` after its `module` line receives none of the above and must `use` everything it needs, including basic operator traits:

```cinder
module my_module
no_prelude
```

This is intended for low-level or embedded code that wants full control over what's in scope.

## See also

- [Overview](../00-overview.md)
