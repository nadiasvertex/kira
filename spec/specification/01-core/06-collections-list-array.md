# 6. Collections: `list` and `array`

**Status:** Implemented

Covers the two built-in prelude sequence types, `list[T]` and `array[T, n]`, their literal syntax and core operations, and the distinction between them. Other collections (`map[K, V]`, `set[T]`, etc.) are standard library types, not prelude built-ins — see [Collections](../04-stdlib/collections/) in the standard library section.

## `list[T]`

A resizable, heap-allocated sequence, available without any import.

```cinder
let names: list[str] = ["Alice", "Bob", "Carol"]
let first = names[0]           # "Alice"
let count = names.len()        # 3

var items: list[int32] = []
items.push(1)
items.push(2)
```

Standard operations include `map`, `filter`, `find` (returns `option[T]`), `any`, `all`:

```cinder
names.map(n => n.to_uppercase())      # produces a new list
names.filter(n => n.len() > 3)        # keeps elements matching predicate
names.find(n => n.starts_with("A"))   # returns option[str]
names.any(n => n == "Bob")            # returns bool
names.all(n => n.len() > 0)           # returns bool
```

## `array[T, n]`

A fixed-size sequence whose length `n` is part of its type and known at compile time. A `[value; n]` literal repeats `value` `n` times.

```cinder
let zeros: array[float64, 4] = [0.0; 4]    # four zeros
let rgb:   array[uint8,   3] = [255, 0, 0] # red
```

Two arrays of the same type are equal when their elements are, compared in order ([Equality on tuples, arrays, `option` and `result`](../02-intermediate/20-operator-overloading.md#equality-on-tuples-arrays-option-and-result)).

## `list` vs. `array`

`list` is heap-allocated and growable; its length is a runtime property. `array` is fixed-size; its length is part of the type (`array[T, n]` is a distinct type per `n`) and requires no heap allocation. For general-purpose code, `list` is the default choice; `array` is for when the size is fixed and known at compile time.

### What an unannotated literal is

A sequence literal with no expected type is a **`list`** — for both spellings, including the repeat form:

```cinder
let xs = [1, 2, 3]                        # list[int32]
let zeros = [0.0; 4]                      # list[float64]
let rgb: array[uint8, 3] = [255, 0, 0]    # array, because it was asked for
```

One rule covers both forms deliberately. "A literal with a constant repeat count is an array, otherwise a list" would make `[0; 4]` and `[0, 0, 0, 0]` different types — a distinction nothing else in the language draws, and one a reader would have to memorize rather than derive. An `array` is what you ask for, matching the default this section states.

A literal is asked for as an array by the place it is written in:

- the type written for a binding, a field, a parameter or a result;
- in a call of a generic function, what the rest of the call says of its type parameter: another argument, a type in brackets, or the type the result has to be. A parameter with no written type counts as one, and so does the value a function is called on with a dot;
- what stands beside it and has to have the same type: the other operand of a comparison or of `in`, the other elements of a collection, the other branches of an `if` or `match`, the fallback of an `or else`, or another `return` of a function with no written result type. The order does not matter.

```cinder
def pick[T](a: T, b: T) -> T: b

let a: array[int32, 2] = [1, 2]
let b = pick(a, [3, 4])                   # array[int32, 2], like `a`
let c: array[int32, 2] = pick([1, 2], [3, 4])
let same = [1, 2] == a                    # compares two arrays
let rows = [[5, 6], a]                    # list[array[int32, 2]]
let row = if same: [7, 8] else: c         # array[int32, 2]
let some_row = @some([1, 2]) or else row  # array[int32, 2]

def either(c: bool, a: array[int32, 2]):  # gives an array[int32, 2]
    if c:
        return [1, 2]
    return a
```

A `&` before the literal passes on what its place asks for, so `f(&[9, 1])` gives a `&array[int32, 2]` to a function that takes one.

A later use does not count: what a literal makes is decided by the end of its statement, or by the end of the function for one that `return` gives. A name bound to a literal with no type is a `list`, also when the name is then used where an array is needed. The use is an error, and the message asks for the type where the name is bound:

```cinder
def first(xs: array[int32, 2]) -> int32: xs[0]

let p = [3, 4]                            # list[int32]
let x = first(p)                          # error: expected `array[int32, 2]`
let q: array[int32, 2] = [3, 4]
let y = first(q)
```

This differs from a number in the literal, whose type a later use does decide: a `list` and an `array` are built in different ways, so which one a name holds is visible where it is bound.

### Indexing and iteration are traits

`v[i]`, `v[i] = x` and `for x in v` are not reserved for the built-in sequences. A user type provides them by implementing `std.traits.index`, `std.traits.index_set`, and `std.iter.into_iterator`; a literal builds one through `std.traits.from_array`. The built-in types meet these traits too, so a function with the bound `C: index[usize]` or `C: into_iterator[E]` takes an array, a slice or a `str` as it takes a `list` ([Bounded Generics](../02-intermediate/19-generics-and-inference.md#bounds-that-the-built-in-types-meet)). See [The `machine` Layer](../03-advanced/38-machine-layer.md) — `std.list`'s `list[T]` is a growable sequence written entirely in Cinder over exactly those traits.

## See also

- [Strings](07-strings.md) — `str` is a view type with its own method surface, not a `list`.
- Collections (Standard Library) — `map[K, V]`, `set[T]`, and the rest of the collection types outside the prelude.
