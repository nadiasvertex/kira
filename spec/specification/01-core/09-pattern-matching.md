# 9. Pattern Matching

**Status:** Implemented

Covers `match`, guard clauses, destructuring of tuples, structs and references, and `if let`/`while let`.

## `match`

`match_expr`, `pattern` in `spec/cinder-grammar.ebnf`. `match` is an expression: it produces a value, and its type is the unified type of all arms. A `match` must cover every value of its subject's type, and a value no arm covers is a compile error (see [Exhaustiveness](#exhaustiveness)).

```cinder
let description = match score:
    100      => "perfect"
    90..=99  => "excellent"
    70..=89  => "good"
    _        => "needs work"
```

`match` is the required way to inspect a sum type (see [Type Declarations](10-type-declarations.md)):

```cinder
type shape =
    | @circle(float64)
    | @rect(float64, float64)

def area(s: shape) -> float64:
    match s:
        @circle(r)    => 3.14159 * r * r
        @rect(w, h)   => w * h
```

## Exhaustiveness

The arms of a `match` must cover every value of the subject's type. The check looks inside patterns: the variants of a sum (and of `option` and `result`), `true` and `false`, and the parts of tuples, structs, fixed-length arrays and variant payloads, at any depth. An or-pattern covers what each of its alternatives covers, and a binding or `_` covers any value. A struct pattern's `..` covers any value of the fields it leaves out. Integers, floats, characters, strings, lists and slices have more values than arms can list, so a literal, a range or an array pattern on them needs a later wildcard or binding. Inside a generic function, a part whose type is a type parameter is not looked into.

When arms are missing, the error names a value no arm covers:

```cinder
def pick(a: bool, b: bool) -> int32:
    return match (a, b):
        (true, true) => 1
        (false, _) => 2
# error: non-exhaustive match on `(bool, bool)`: `(true, false)` not covered
```

When the arms never name some variants of a sum (or `true` or `false`), the error lists all of them, as in "`@rect`, `@point` not covered". A `_` in the named value stands for a value of that part that no arm covers, such as `(_, false)` for a match on `(int32, bool)` whose only `false` arm is `(0, false)`.

## Guard clauses

An `if` condition after a pattern further restricts when that arm matches; the pattern must still match, and the guard must also hold. A guarded arm does not count toward exhaustiveness on its own — a following unguarded arm for the same shape is required (as `@circle(r)` is, above).

An arm takes parts out of its subject only once its guard holds. The guard can read the names the pattern binds and borrow them, but it cannot move them or change them, because a later arm may still match the whole value. In an arm with `|`, the guard is asked again for each alternative that matches, until one holds.

```cinder
match s:
    @circle(r) if r <= 0.0 => 0.0
    @circle(r)             => 3.14159 * r * r
    @rect(w, h)            => w * h
```

## Destructuring

Patterns destructure tuples and structs positionally or by field name.

```cinder
let point = (3.0, 4.0)
let (x, y) = point

type person = { name: str, age: int32 }
let { name, age } = someone
```

## Patterns and types

A pattern must have a shape that values of its type can have. One that could never match is a compile error at the pattern, wherever the pattern stands:

| Pattern | Matches a value of |
|---|---|
| `@name(...)` | a sum type, `option` or `result` that has the variant, with one pattern per value it carries |
| `(a, b)` | a tuple, or a fixed-length array, with as many elements |
| `{x, y}` | a struct that has the fields |
| `[a, b]` | a fixed-length array with as many elements, a list or a slice |
| a literal, or a number with a `-` | the literal's type; an integer literal also matches a floating-point value |
| `a..b`, `a..=b`, `a..`, `..b` | a number or a `char` |
| `&p` | a reference (see [Reference patterns](#reference-patterns)) |

```cinder
match 3:
    @some(x) => x
    _ => 0
# error: the pattern `@some` matches a variant of a sum type, but this value is a `int32`
```

A bound of a range is a number, which may have a `-`, or a character. A `-` in a pattern belongs to the number after it, so `-5` matches the value minus five. An unsigned value has no negative, and a pattern that writes one for it is an error.

```cinder
match change:
    ..-100 => "a large drop"
    -100..0 => "a drop"
    0 => "no change"
    _ => "a rise"
```

Except for `&p`, a pattern looks through references to the value they point at. In a generic function, a value whose type is a type parameter could be anything, so only a name or `_` matches it, and a literal where the parameter's bounds allow one. A `string` is matched against text through `.as_str()`.

A pattern may be written before the type of its value is known. It is then checked once a later statement gives the type:

```cinder
var last = @none
while let @some((id, name)) = last:
    last = @none
last = @some((1, "a"))      # `id` is an `int32` and `name` a `str`
```

## Parts behind a reference

A pattern can match a value that has another owner: what a reference points at, an element of a list or array, or the value of a lock's guard. What a name then holds depends on the type of its part:

- A `copy` part is copied. The name has a value of its own, which a later write to the matched value does not change. Assigning to the name is an error, because it would not change the matched value. With `mut` before the name it is allowed, and changes the copy.
- Any other part is borrowed. The matched value cannot be changed or moved while the name is in use, and nothing can be moved out through the name. Through a `&mut`, a write through the name changes the part.

```cinder
def f(r: &mut (list[int32], int32)) -> int32:
    let (xs, n) = *r
    let first = xs[0]
    *r = ([], 0)            # fine: `xs` is not used again, and `n` is a copy
    return first + n

def g(r: &mut (list[int32], int32)) -> int32:
    let (xs, _) = *r
    *r = ([], 0)            # error: `xs`, a pattern's name for part of `r`, is still in use
    return xs[0]
```

A part that is itself a reference is taken as it is: the name holds the reference. What it points at can be changed through the name (`*p = 5`, `p.push(4)`) when it is a `&mut`. The name cannot be given another reference unless it is bound with `mut`.

A part that the pattern skips with `_` or `..` stays with its owner, which drops it.

A name for a part of a temporary, as in `let { s, .. } = &make()`, can be used to the end of the block. The temporary drops there, after the names.

In a generic function a part of type `T` is borrowed unless a bound says that `T` is `copy`, also where the function is used with a `copy` type. The same holds in every position that takes a pattern.

A guard cannot change the value being matched. The names of its arm, and the arms tried after it, need the value as the patterns found it.

## Reference patterns

`&p` matches a reference (`&T` or `&mut T`) and matches `p` against the value it points at. It can be written wherever a pattern can: a parameter, a `match` arm, a `let`, a `for` head, or inside another pattern.

```cinder
def total(&xs: &list[int32]) -> int32:
    return xs.len() as int32

match maybe_ref:            # an option[&int32]
    @some(&0) => "zero"
    @some(&n) => "{n}"
    @none     => "nothing"
```

- A `copy` part that `p` names is copied. The name has a value of its own, and `&mut n` makes that copy changeable.
- Any other part is read in place and still belongs to its owner. The name cannot be moved, changed or bound with `mut`. To change the value, bind the reference itself, without the `&`.
- A `&` pattern on a value that is not a reference is an error. A loop over a borrowed collection of `copy` elements yields the elements themselves, so its head takes no `&`.
- `&` binds tighter than `|` and `as`: `&1 | &2` is two alternatives, and `&(1 | 2)` is one reference to either value.
- A parameter written as a `&` pattern needs a type, as any parameter pattern does, except in a lambda whose use gives it one (see [Functions](04-functions.md)).

`match`, `if let`, `while let` and `let` read through every reference of their subject before matching, so a `&` at the head of the pattern may be left out there. With a subject that is a reference to a reference, `&q` cannot name the inner reference; bind it first with `let q = *r`.

## Patterns that must match

A parameter of a function, method or lambda, a `for` head (in a loop or a comprehension) and a `let` without `else` have no branch to take when a pattern fails. A pattern there must be irrefutable: it must match every value of its type. One that does not is a compile error, and the error names a value it misses where it can.

```cinder
def value(@some(x): option[int32]) -> int32:
    return x
# error: this pattern does not match every value of `option[int32]`: `@none` is not matched
```

The rule is the one a `match` uses, applied to a single pattern (see [Exhaustiveness](#exhaustiveness)). Names, `_`, and tuple, struct and fixed-length array patterns made of irrefutable parts qualify. So does the variant of a sum that has only one, and a `|` whose alternatives together cover the type. A literal, a range, a variant of a larger sum and an array pattern on a list or slice do not.

To handle a value that may not match, give it a plain name and use `match` or `if let`, or write `let ... else:`.

## `if let` and `while let`

`if let` matches a single pattern and binds on success, running its block only when the match holds:

```cinder
if let @some(u) = find_user(42):
    println("found {u.name}")
```

`while let` repeats as long as the pattern keeps matching — for draining a source that eventually stops matching (e.g. yields `@none`):

```cinder
while let @some(line) = reader.next():
    process(line)
```

## `let ... else`

`let PATTERN = expr else:` binds the pattern's names for the rest of the enclosing block when the match holds. When it does not, the `else` block runs. The block must not fall through: it ends in `return`, `break`, `continue` or `panic(...)`.

```cinder
def first_even(xs: list[int32]) -> int32:
    let @some(n) = xs.iter().values().find((x) => *x % 2 == 0) else:
        return -1
    return n
```

When the whole point is to unwrap one `option` or `result` and give a fallback, [`or else`](11-error-handling.md#or-else) is shorter. `let ... else:` stays the form for other patterns, and for failure handling that takes several statements.

## Implementation status

Every pattern above works in every position that takes one: `match`, `if let`, `while let`, `let`, `let ... else`, `for` heads, comprehensions and parameters. The test grid crosses the patterns with the positions on both tiers (`src/test_grid/patterns.cpp`), and names for parts behind a reference with writes to the matched value (`src/test_grid/borrows.cpp`). A third grid crosses how the subject is borrowed with what the arm does to the part: read, write, replace or skip it (`src/test_grid/subjects.cpp`).

- An arm whose `|` binds names may have at most 64 combinations of alternatives. A `|` that binds nothing has no limit. The checker reports an arm over the limit as not supported yet.
- A pattern cannot take a part out of a value that a lambda captured, unless the part is `copy`. The lambda may run again and would find the part gone, so this is a move out of the closure, which the ownership checker rejects ([Closures and Capture](../02-intermediate/16-closures-and-capture.md)). The pattern can match a borrow (`match &k:`) and lend the part.

## See also

- [Type Declarations](10-type-declarations.md) — sum types and structs, `match`'s primary subjects.
- [Error Handling](11-error-handling.md) — `option`/`result`, the sum types `if let`/`while let` are most often used with.
