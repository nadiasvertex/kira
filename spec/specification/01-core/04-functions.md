# 4. Functions

**Status:** Partial

Covers `def`, parameter/return-type inference and its limits, named arguments and defaults, and functions as values.

## Syntax

`func_decl` in `spec/cinder-grammar.ebnf`.

```cinder
def add(a: int32, b: int32) -> int32:
    return a + b
```

The last expression of the body is the return value when no explicit `return` is reached (functions are expression-bodied like blocks generally are).

## Type inference

A parameter or return type may be omitted. When omitted, the compiler infers it **from the function's body only** — never from a call site — assigning each unannotated parameter the most general type its uses in the body allow.

```cinder
def double(x):
    return x * 2        # x can be any number; double works for all of them
```

An unannotated parameter is not dynamically typed; it is resolved at compile time to the widest type the body permits (an implicit generic — the Intermediate chapter on generic functions formalizes this). Annotating narrows it to one concrete type:

```cinder
def double(x: int32) -> int32:
    return x * 2        # now double is specifically for int32
```

Two rules bound inference:

1. **`pub` functions must annotate every parameter and the return type.** Diagnosed at the declaration (`public function \`{name}\` must annotate its parameters ...`, `src/semantic/check.cpp`). An exported function's signature is a contract for external callers, so it is written down rather than inferred.
2. **Inference never crosses a call.** A function's types are determined by its own body alone. When the body underdetermines a type, the compiler reports it and asks for an annotation rather than inferring from callers.

### Bounds of implicit generics

The compiler infers a bound for each unannotated parameter from how the body uses it, and checks the body once against those bounds. A call is checked against the bounds at the call site, the same way an explicit `where` bound is.

```cinder
def twice(x):
    return x + x        # inferred: x : add[x, x]
```

A use implies a bound when it names an operation a trait or category provides:

- An operator implies the operator's trait (`+` implies `add`, `<` implies `ord`), and a literal combined with the parameter implies the matching category (`numeric`, `integer`).
- A cast to a numeric type implies `numeric`, and interpolation implies `show`, or the format trait the specifier names.
- Iteration implies `iter`, and indexing implies the index traits.
- A method call implies the one trait in scope that declares a method of that name. If no trait or more than one does, the call implies nothing and the function is checked per instance (below).
- Calling another implicit generic implies that function's bounds on the argument. Bounds are part of a function's signature, so this follows from the callee's signature and does not read the callee's body. A recursive call implies nothing.

A call whose argument lacks the operation is reported at the call, naming the bound and the use that implied it:

```
`w` does not satisfy `add[w, w]`, which `twice` needs for `x + x` (line 2)
```

Three things stay as they were:

- **Inference reads only the body.** The rule that inference never crosses a call is unchanged. A function's bounds come from its own body and from its callees' signatures.
- **Explicit parameters are not inferred.** A parameter written `[T]` gets exactly the bounds in its `where` clause. A body that needs more is an error at the declaration.
- **`pub` functions annotate everything.** A public function has no implicit parameters, so an inferred bound never appears in an exported signature.

#### Uses that imply no bound

A use that no trait provides is not a bound. Reading a field of the parameter (`x.name`), calling a method no trait declares, and `static for` over a type parameter's fields or members are examples. A function with such a use is an implicit generic that is **checked once per concrete argument type**, when a call asks for it:

- An implicit generic of this kind that is never called is never checked. Annotate the parameter, or write an explicit `[T]` with a `where` bound, to have the body checked on its own.
- A call with a type that lacks what the body uses is reported inside the instance for that type, with a note naming the call that requested it.

The bounds it does imply are still checked at the call. A method with an unannotated parameter is an implicit generic in the same way.

#### Literals and open types

A literal combined with an unannotated parameter gets its type from the parameter. In `def add_one(x): x + 1`, `x` is `T: numeric` and the literal has type `T`. It does not default to `int32`. A call `add_one(2.5)` has `T = float64`. A body that leaves a type open, such as `var out = []` with no use that fixes its element type, is reported at the declaration, as in a concrete function.

## Expression-bodied functions

When the whole body is a single expression, it can follow the `:` directly on the same line instead of an indented block. There is no separate syntax for this — `func_body` in `spec/cinder-grammar.ebnf` allows either an inline expression or an indented block after the colon, and the two are interchangeable everywhere a function body is expected.

```cinder
def add(a: int32, b: int32) -> int32: a + b

def square(x: int32) -> int32: x * x
```

This is the same rule that makes `add` from the opening example equivalent to:

```cinder
def add(a: int32, b: int32) -> int32:
    return a + b
```

Both `return a + b` and the bare expression `a + b` produce the same value; the inline form just skips the `return` and the indented block when the body is one expression. If the expression needs more than one line, use the block form instead.

## Named arguments and defaults

A parameter may declare a default value; a call may pass any argument by name (`name: value`) regardless of position.

```cinder
def greet(name: str, loud: bool = false) -> str:
  return "{name}!".to_uppercase() if loud else "Hello, {name}"

greet("Alice")                  # uses default: loud = false
greet("Bob", loud: true)        # named argument
```

A default value is evaluated **at the call site**, once per call that omits the argument — `def push(xs: list[int32] = [])` hands each such call its own fresh list, never one shared between them. It follows that a default may only name things the call site can also see (a literal, a `static let`, a function to call); it may not refer to another of the function's parameters, since those are values of a call that has not happened yet.

## Functions as values

A function name used as a value has type `fn(ParamTypes...) -> ReturnType` and may be passed, stored, and called like any other value.

```cinder
def apply(f: fn(int32) -> int32, x: int32) -> int32:
    return f(x)

let result = apply(double, 5)   # result = 10
```

## See also

- [Lambdas](05-lambdas.md) — anonymous functions, usable anywhere a `fn(...)->...` value is expected.
- Generic Functions (Intermediate) — the Layer 2 formalization of unannotated-parameter inference as implicit generics.

## Implementation status

Bounds of implicit generics (the section above) are planned and are not implemented yet. Today an implicit generic infers no bounds. It is checked once per concrete argument type, a call with a type that lacks an operation is reported inside the instance, and an implicit generic that is never called is never checked. The work is stage S10 of `spec/adapter-removal-plan.md`. Todo items 99, 100 and 101 are the gaps it closes.
