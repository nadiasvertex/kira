# 2. Built-in Types

**Status:** Implemented, except `float128`

Covers the built-in scalar type set, numeric literal defaulting, integer overflow behavior, and conversion between types via constructor-call syntax.

## Type list

All built-in type names are lowercase identifiers, interned by `type_table` (`src/semantic/types.cpp`):

```
bool                                            # true or false
int8  int16  int32  int64  int128               # signed integers
uint8 uint16 uint32 uint64 uint128              # unsigned integers
float32  float64  float128                      # floating point
byte                                            # alias for uint8
str                                             # UTF-8 text (view type; see Strings)
char                                            # one Unicode scalar value
unit                                            # the "no value" type; its one value is also written `unit`
isize  usize                                    # pointer-sized signed/unsigned integers
never                                           # the uninhabited/bottom type
```

`int32` is the default integer type and `float64` the default floating-point type when no other context is available.

`float128` is not implemented yet. Neither backend has a representation for it, and the standard library gives it no trait impls. `int128` and `uint128` are fully supported: literals up to their full range, checked arithmetic, casts, formatting, and the standard library's scalar trait impls.

## Numeric literal defaulting

A numeric literal's type is resolved from context: `let b: int64 = 42` types `42` as `int64`. The context may come later: a literal bound to a name with no type takes the type that a later use of the name needs. The first use that needs a particular type decides it. An integer literal can be of any numeric type, and a decimal literal of any floating-point type. A number that a trait method is called on, as in `let e: int64 = 3.add(4)`, and an integer in a pattern take their type in the same way. With no surrounding constraint, an integer literal defaults to `int32` and a decimal literal to `float64`. A literal that cannot fit the type required by context is a compile error, diagnosed at the literal, not deferred to a runtime failure.

```cinder
let a = 42          # int32 by default
let b: int64 = 42   # int64 from context
let c: uint8 = 300  # compile error: 300 does not fit in uint8

def half(x: float32) -> float32: x / 2.0
let d = 6.5         # float32, from the call below
let e = half(d)
```

In a generic function a literal may get a type parameter as its type. It then has to fit every type the parameter can be: with `x: T` and `T: numeric`, `x + 1` is valid and `x + 300` is not, because `T` can be `int8`. This holds for a literal bound to a name as well.

## Negation

Unary `-` is for signed integers and floating-point numbers. An unsigned integer has no negative, so `-` on one is a compile error, for a variable and for a literal. Convert to a signed type first when a negative value is meant.

```cinder
let n: usize = 4
let a = -n                # error: `usize` is unsigned
let b = -(n as isize)     # -4
let c: uint8 = -1         # error
```

## Integer overflow

Arithmetic on `+`, `-`, `*` is checked: a result that does not fit its type panics rather than wrapping silently or invoking undefined behavior. This is the same class of fault as an out-of-bounds index. `int32.min / -1`, negating `int32.min`, division by zero, and shifting by more than the type's bit width panic under the same principle.

```cinder
let x: int32 = int32.max
let y = x + 1        # panics: int32 overflow
```

Every numeric type exposes `.min` and `.max` associated constants (`src/semantic/check.cpp`, handling of the `min`/`max` member names on numeric types).

Three explicit, always-available alternatives to the panicking operators exist as ordinary operator tokens (`plus_percent`, `minus_percent`, `plus_pipe`, ... in `src/parser/token.h`; lowered to `op_add_wrap`/`op_sub_wrap`/`op_mul_wrap` and the saturating opcodes in `src/bytecode/opcodes.h`), not gated behind `machine` code:

- Wrapping (modular): `+%`, `-%`, `*%` — and their compound-assignment forms `+%=`, `-%=`.
- Saturating: `+|`, `-|`, `*|` — clamp at the type's `.min`/`.max` instead of panicking.

```cinder
let mixed = h *% 31 +% c     # wrapping — hashes, checksums, ring buffers
let level = volume +| gain   # saturating — clamps at the type's min or max
```

### Bitwise operators

`a & b`, `a | b` and `a ^ b` are the bitwise and, or and exclusive or of two integers of one type, and `~a` is the complement of one. `a << n` and `a >> n` shift `a`. The compound forms are `&=`, `|=`, `^=`, `<<=` and `>>=`. An operand that is not an integer is an error; `bool` values are combined with `and`, `or` and `not`.

The binary ones group from the left at the level of `+`, so they bind more tightly than a comparison: `flags | 4 == 5` is `(flags | 4) == 5`.

The pipe operator is written `|>` and binds more loosely than every other binary operator. `x |> f` is the call `f(x)` ([Functions](04-functions.md), *The pipe*). `x | f` with a function on the right is an error whose help names `|>`.

## Converting between types

### Constructor-call conversion (checked)

Calling the target type like a constructor converts a value to it:

```cinder
let n: int32   = 300
let x: float64 = float64(n)   # int32 -> float64
let b: uint8   = uint8(n)     # narrowing — panics: 300 does not fit in uint8
```

A conversion exists when the target type provides a `from` implementation for the source type; the built-in numeric types provide these for one another (`check_conversion_call` in `src/semantic/check.cpp`). Narrowing is checked the same way arithmetic is: a value that does not fit its destination panics rather than truncating silently. Attempting a conversion with no `from` available is diagnosed at the call site, naming both types:

```
no conversion from `str` to `float64`
  = A conversion exists when `float64` provides a `from` for the source
    type; the numeric types convert between one another.
```

The same `from` mechanism is invoked implicitly by `?` when propagating an error of a different type; see [Error Handling](11-error-handling.md).

### `as` (unchecked)

A separate `as` cast expression also exists (`cast_expr` in `spec/cinder-grammar.ebnf`; `hir_cast` in `src/hir/lower.cpp`; `op_cast` in `src/bytecode/opcodes.h`), and is exercised throughout the test corpus (`src/testdata/codegen_stress/019_cast_int_widen_narrow.cn`, `020_cast_float_conversions.cn`) for ordinary numeric conversions, not only in `packed`/machine-layout code. Unlike constructor-call conversion, `expr as T` never panics: integer-to-integer truncates or sign/zero-extends, integer-to-float and float-to-integer follow C++ conversion semantics, and float-to-float widens or narrows — silently, per the `op_cast` doc comment in `opcodes.h`.

```cinder
var big: int64 = 1000
var narrow = big as int8     # truncates silently — no panic
```

Prefer `T(x)` when a bad value should be a caught bug (panics on narrowing loss), and `as` when truncation/reinterpretation is the intended, silent behavior.

## See also

- [Error Handling](11-error-handling.md) — `?`'s use of `from` for error conversion.
- [Bindings](03-bindings.md) — type annotations that establish literal context.
