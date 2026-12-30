# 20. Operator Overloading

**Status:** Implemented

Operators as traits, and the `type output` associated-type mechanism for their result type.

## Operators Are Traits

To make a type work with `+`, implement the `add` trait:

```cinder
trait add:
    type output
    def add(self, other: &self) -> self.output

type vec2 = { x: float64, y: float64 }
    deriving show, eq

impl add for vec2:
    type output = vec2
    def add(self, other: &vec2) -> vec2:
        { x: self.x + other.x, y: self.y + other.y }

let a = vec2 { x: 1.0, y: 2.0 }
let b = vec2 { x: 3.0, y: 4.0 }
let c = a + b    # vec2 { x: 4.0, y: 6.0 }
```

`type output` is an associated type: each `impl` fixes what `self.output` means for that type, so `add`'s signature can describe "the result type of adding two `self`s" once, generically, without a type parameter on the trait itself.

A bound on an operator trait fixes `output` to its default, the type itself: under `T: add`, `a + b` is a `T`, and under `T: neg`, `-x` is a `T`. A type whose impl sets `output` to another type implements the trait but does not meet a bound on it. `str` adds to a `string`, so `def plus(a, b): a + b` called with two `str` values is an error at the call, as is a `money` whose `neg` gives a `flipped`. The error names the impl's `output`. Use the operator on such a type directly, or write the function with an annotated parameter.

An operator borrows both of its operands, for every arithmetic operator (`add`, `sub`, `mul`, `div`, `rem` and `neg`), as `==` and `<` do. The left operand is the receiver, a `self` borrow, and the right operand is the method's `other: &self`. Both stay usable after `a + b`, also when they are not `copy` (any struct, under [Ownership and Borrowing](14-ownership-and-borrowing.md)), and `a + a` is allowed. An operand that is a temporary is dropped at the end of the statement. The builtin operators follow the same rule, so a `some add` value behaves in the same way whether it hides a number or a struct. A method that needs to keep a part of an operand clones it.

The trait an operator calls is the one `std.traits` declares, and so is the trait `==` and `<` call (`eq`, `ord`) and the one interpolation formats through (`show`, and `debug`, `hex`, `octal`, `binary` for the format specifiers). A module can declare its own trait named `add` or `show`. That trait is an ordinary trait under its own name, and implementing it does not give a type the operator or the formatting. Inside such a module, `impl add for money` implements the module's trait, so to overload `+` there, rename the module's trait. Using the operator on a type that has only the module's trait is an error that names both traits.

Unary `-` calls the `neg` trait's method, `def neg(self) -> self.output`, with its operand as the receiver. On a builtin number it is the builtin negation. `-m` on a type with no `neg` impl is an error that names the trait. On a type parameter, `neg` must be among its bounds, or a signed integer or floating-point category must hold it.

A compound assignment `a += b` is `a = a + b` ([Bindings](../01-core/03-bindings.md#compound-assignment)), so it works on any type that implements the operator's trait: it calls the method, which borrows `a` and `b`, and assigns the result to `a`. The method's `output` must be the target's own type. On a type parameter the trait must be among its bounds, as for `+`. A type with no impl is an error that names the trait.

## Membership: `in` and `not in`

`x in c` asks whether `c` holds `x`, and is a `bool`. `x not in c` is `not (x in c)`. The type on the right decides, through the `contains` trait:

```cinder
trait contains[T]:
    def contains(self, item: &T) -> bool

type evens = { top: int32 }

impl contains[int32] for evens:
    def contains(self, item: &int32) -> bool:
        return *item % 2 == 0 and *item <= self.top

4 in evens { top: 6 }        # true
5 not in evens { top: 6 }    # true
```

- Both operands are borrowed, so both stay usable. They are evaluated in the order they are written. An operand that is a reference is asked about the value it refers to.
- `T` is a parameter of the trait, so a type can hold items of several types. The impl is chosen by the type of the value on the left. A number literal there takes the type the collection holds.
- Under a bound `C: contains[T]`, `x in c` works in generic code.
- The trait is the one `std.traits` declares, as for the other operators.

The standard library implements it for these types:

| Type | `x in c` is true when |
|---|---|
| `list[T]`, `array[T, n]`, `slice[T]`, `slice_mut[T]`, with `T: eq` | an element equals `x`; the elements are compared in order |
| `range[T]`, with `T: ord` | `x` is at least `start` and less than `end` |
| `closed_range[T]`, with `T: ord` | `x` is at least `start` and at most `last` |
| `range_from[T]`, with `T: ord` | `x` is at least `start` |
| `str`, `string` | the text `x` (`str` or `string`) occurs in it, or the `char` `x` is one of its characters |

A range written after `in` is compared with its two ends, and no `range` value is made: `x in a..b` is `a <= x and x < b`, and `x in a..=b` is `a <= x and x <= b`, with each operand evaluated once. Its ends are two numbers or two characters of the type of `x`, as in a [range pattern](../01-core/09-pattern-matching.md), so `c in 'a'..='z'` and `x in 0.0..1.0` are allowed. A range with no end, `x in a..`, is a `range_from` value like any other right side.

`in` with such a range is understood by the proofs of [refinement types](../03-advanced/33-dependent-and-refinement-types.md): `type digit = int32 where self in 0..10` is the type `int32 where self >= 0 and self < 10` describes, and `if v in 0..10:` proves that `v` is one.

`in` groups as a comparison does, so `x + 1 in xs` is `(x + 1) in xs`, and `a in b in c` is an error. In the head of a `for`, `in` is part of the loop and calls nothing.

An `in` with no impl is an error that names both types, and says what the right one can hold, which bound its elements miss, or which impl to write.

## Equality on tuples, arrays, `option` and `result`

Two tuples, two arrays, two `option`s or two `result`s of the same type are equal when what they hold is equal. `==` compares them part by part with each part's own `==`, and `!=` is its negation:

- a tuple or an `array[T, n]` element by element, in order;
- an `option` is equal when both are `@none`, or both are `@some` with equal values;
- a `result` is equal when both are the same variant with equal payloads.

```cinder
let xs: array[int32, 3] = [1, 2, 3]
let ys: array[int32, 3] = [1, 2, 4]
(1, "a") == (1, "a")                  # true
xs != ys                              # true
@some((1, 2)) == @none                # false
```

The comparison is an ordinary `eq` impl in `std.traits` (`src/std/traits.structural.cn`), bounded on its parts: `impl[T: eq] eq for option[T]`, `impl[T0: eq, T1: eq] eq for (T0, T1)`, and so on. So a type built from these is `eq`, and satisfies a `T: eq` bound, exactly when every type it holds is. `==` on a tuple holding a function value is an error that names the function type, and so is passing that tuple where `T: eq` is required. Tuples have an `eq` impl for 2 to 12 elements; the language has no variadic generics, and a longer tuple has no `==`.

These types have no order: `<`, `<=`, `>` and `>=` on them are errors.

## See also

- [Traits](18-traits.md) — trait/`impl` mechanics this builds on.
- [Coherence and the Orphan Rule](21-coherence-and-orphan-rule.md) — why `a + b` has exactly one meaning for a given type.
