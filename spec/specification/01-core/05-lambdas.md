# 5. Lambdas

**Status:** Implemented

Covers anonymous inline function syntax (`lambda_expr` in `spec/cinder-grammar.ebnf`), its multi-line form, explicit capture lists, and typical use.

## Syntax

A lambda is `params => expr` or `params -> ReturnType => expr`. A single untyped parameter needs no parentheses; multiple parameters, or an explicit type, require them.

```cinder
let double = x => x * 2
let add    = (x, y) => x + y

# With type annotations
let add = (x: int32, y: int32) -> int32 => x + y
```

## Explicit capture lists

By default a lambda captures every outer-scope name its body uses (`capture` in [Closures and Capture](../02-intermediate/16-closures-and-capture.md)). A capture list, written `[...]` immediately before the parameters, overrides this: only the listed names may be used from the enclosing scope, and each name's capture mode is stated explicitly rather than inferred.

- `name` — capture by the default rule (borrow, or move if the closure escapes; `move` forces move for every bare name in the list).
- `&name` — capture by borrow, regardless of escape.
- `&mut name` — capture by mutable borrow.
- `[]` — capture nothing; the body may reference only its own parameters and globals.

Referencing an outer-scope name that is not in the capture list is an error, the same as referencing an undeclared name.

```cinder
let factor = 3
let offset = 10
let scaled = numbers.map([factor] x => x * factor)   # `offset` is not in scope here

var total = 0
let accumulate = [&mut total] x =>:
    total = total + x

let pure_double = [] x => x * 2   # no outer state reachable
```

## Multi-line form

`params =>:` introduces an indented block whose last expression is the lambda's result, the same rule as a `def` body.

```cinder
let process = x =>:
    let y = transform(x)
    y * 2
```

## Typical use

Lambdas are most commonly passed as arguments to collection methods such as `map` and `filter`:

```cinder
let numbers = [1, 2, 3, 4, 5]
let doubled = numbers.map(x => x * 2)
let evens   = numbers.filter(x => x % 2 == 0)
```

A parameter's type, when omitted, is inferred the same way an unannotated function parameter is — see [Functions](04-functions.md). A parameter written as a pattern, such as `(a, b)`, can leave its type out only where the lambda is used as a function type that gives it, as in `apply((40, 2), ((a, b)) => a + b)`. Elsewhere it needs a type, as in `((a, b): (int32, int32)) => a + b`. A parameter that is only `_` may also leave its type to the calls of the lambda.

## See also

- [Functions](04-functions.md) — parameter/return inference rules, `fn(...) -> ...` values.
- [Collections](06-collections-list-array.md) — `map`/`filter`/`find` and the other methods lambdas are commonly passed to.
- [Closures and Capture](../02-intermediate/16-closures-and-capture.md) — the borrow-vs-move capture rule that governs bare names in a capture list.
