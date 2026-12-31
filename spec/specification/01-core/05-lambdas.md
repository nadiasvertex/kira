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

- `name` — capture by the default rule (borrow, or move if the closure escapes; `move` forces move for every bare name in the list). The borrow is mutable when the body changes the value, so `[n] () => n = n + 1` changes the `n` outside. `move [n]` gives the closure a copy of a `copy` value.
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

## Parameter types

A parameter whose type is omitted takes it from the lambda's use or from its body:

- **A function type.** Where a function type is expected, as for an argument of `map` or an annotated `let`, it gives each parameter its type.
- **A call.** The arguments of a call of the lambda give the parameters their types, and are checked before the lambda's body. A lambda bound by `let` is generic, and each call has its own types, as for an unannotated function parameter (see [Functions](04-functions.md)).
- **The body or a later use.** In `[x => x + 1]` the body says that `x` is an integer. A later use may say which: `fs[0](n)` with an `int64` makes it an `int64`. With no such use the literal's default, `int32`, applies.

```cinder
let sum = p => p.0 + p.1        # `p` is the tuple each call passes
let a = sum((40, 2))
let b = ((x, y) => x * y)(6, 7)

let fs = [x => x + 1]
let c: int64 = fs[0](3)         # `x` is an `int64`
```

A body that reads a field of a parameter, indexes it, loops over it or destructures it needs the parameter's type at that point, so a later use is too late to give it. `[p => p.0]` needs an annotation, as in `[(p: (int32, int32)) => p.0]`. A parameter that nothing gives a type is an error, reported at the parameter. An unannotated parameter of a called function gives a lambda no type: after `def ap(g, t): g(t)`, the call `ap(x => x, 41)` is an error, since inference does not cross a call.

A parameter written as a pattern, such as `(a, b)`, follows the same rules. `let add = ((a, b)) => a + b` takes the shape from each call.

## See also

- [Functions](04-functions.md) — parameter/return inference rules, `fn(...) -> ...` values.
- [Collections](06-collections-list-array.md) — `map`/`filter`/`find` and the other methods lambdas are commonly passed to.
- [Closures and Capture](../02-intermediate/16-closures-and-capture.md) — the borrow-vs-move capture rule that governs bare names in a capture list.
