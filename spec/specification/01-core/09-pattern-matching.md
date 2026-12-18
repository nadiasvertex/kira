# 9. Pattern Matching

**Status:** Implemented

Covers `match`, guard clauses, destructuring of tuples and structs, and `if let`/`while let`.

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

## See also

- [Type Declarations](10-type-declarations.md) — sum types and structs, `match`'s primary subjects.
- [Error Handling](11-error-handling.md) — `option`/`result`, the sum types `if let`/`while let` are most often used with.
