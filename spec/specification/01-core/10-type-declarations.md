# 10. Type Declarations

**Status:** Implemented

Covers struct types, sum types, struct field layout (default padding and `packed`), and type aliases. `type_decl` in `spec/cinder-grammar.ebnf`.

## Structs

A struct groups named fields.

```cinder
type point = { x: float64, y: float64 }

let p = point { x: 1.0, y: 2.0 }
let d = p.x * p.x + p.y * p.y
```

## Sum types

A sum type (enum / tagged union) represents a value that is exactly one of several variants. Variant constructors are written `@lowercase_name`, optionally with payload types.

```cinder
type direction = @north | @south | @east | @west

type shape =
    | @circle(float64)           # holds a radius
    | @rect(float64, float64)    # holds width and height
    | @point                     # holds nothing
```

Constructors are lowercase. A sum type is inspected with `match` (see [Pattern Matching](09-pattern-matching.md)); the checker enforces exhaustiveness over its variants.

A variant name is looked up the same way when it builds a value and when it is a pattern: first among the variants of the type the context expects (a pattern's subject, an annotation, a parameter), then among the sum types the module declares or imports, then in the prelude. A sum type may therefore name its variants `@ok`, `@none`, `@some` or `@err`. Where the context expects an `option` or a `result`, those names mean the prelude's variants; elsewhere in the module they mean the user's.

## Struct layout: padding and `packed`

By default a struct's fields are laid out as in a systems language's C struct: each field sits at its own natural alignment (padding inserted before it as needed), and the whole struct's size rounds up to its widest field's alignment.

```cinder
type mixed = { a: bool, b: int32, c: bool }
# a @ offset 0 (1 byte), 3 bytes padding, b @ offset 4 (4 bytes),
# c @ offset 8 (1 byte), 3 bytes trailing padding -> size 12, align 4
```

`packed`, prefixed on the declaration, byte-packs fields back to back with no padding — for matching a fixed C struct layout, a hardware register block, or a wire-protocol frame:

```cinder
packed type header = { magic: uint16, flags: byte, len: uint32 }
# magic @ offset 0 (2 bytes), flags @ offset 2 (1 byte),
# len @ offset 3 (4 bytes) -> size 7, align 1
```

`packed` only applies to struct types; writing it before a sum type, type alias, or refinement type is diagnosed as an error, since those have no field layout to pack.

## Type aliases

```cinder
type meters   = float64
type name_map = list[(str, str)]
```

An alias is another name for a type written out in full, so it cannot name itself.

## Types that name themselves

A type may name itself in its own members when the inner value is kept elsewhere, as the elements of a `list` or the value of a `shared` are:

```cinder
type tree = { value: int32, children: list[tree] }
```

A struct or variant holds its members in place, so a type that stores a value of itself has no finite size and is rejected. A tuple, an array, an `option`, a `result` or another struct between the two does not change this.

```cinder
type wrong = { value: int32, next: option[wrong] }   # error: contains itself
type chain = { value: int32, next: option[shared[chain]] }
```

A generic type may name itself with its own parameters as the arguments, in any order. It may not name itself with an argument made from a parameter, directly or through other types, because each instance would then need another one:

```cinder
type wrong[T] = { inner: list[wrong[(T, T)]] }       # error: needs endlessly many types
```

Both rules hold for a declaration whether or not the program uses it.

An associated type of a parameter does not count as made from it, since each impl says what it is. `type g[T: chain] = { next: list[g[T.item]] }` is accepted. It is an error to use `g` with an argument whose chain of `T.item` does not end, and the error names that argument. A chain ends when it comes back to a type it already had, or to a type that leads no further. The compiler gives up on a chain when a type in it nests more than 64 deep, or after 256 types.

The same holds when only certain arguments make a type contain itself, as when a `trait`'s associated type names it: the error is reported once the type is used with them.

## See also

- [Pattern Matching](09-pattern-matching.md) — `match` over sum types, destructuring struct patterns.
- [Error Handling](11-error-handling.md) — `option`/`result` are ordinary sum types built from this same construct.
