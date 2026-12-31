# 4. Functions

**Status:** Partial

Covers `def`, parameter/return-type inference and its limits, named arguments and defaults, and functions as values.

## Syntax

`func_decl` in `spec/cinder-grammar.ebnf`.

```cinder
def add(a: int32, b: int32) -> int32:
    return a + b
```

The last expression of the body is the return value when no explicit `return` is reached (functions are expression-bodied like blocks generally are). A last `if` with an `else`, and a last `match`, are such an expression: the function returns what the branch or arm that runs gives, whether or not a return type is written.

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

Functions that call each other have their result types inferred together, from all of their bodies. At least one of them must return a value that says the type; otherwise each is reported ("cannot tell what `f` returns"). A function that can end without a value returns `unit`, also when its last call is to itself:

```cinder
def even(n: int32):
    if n == 0:
        return true
    odd(n - 1)

def odd(n: int32):
    if n == 0:
        return false
    even(n - 1)          # both return bool

def count_down(n: int32):
    if n > 0:
        count_down(n - 1)   # returns unit
```

Two rules bound inference:

1. **`pub` functions must annotate every parameter and the return type.** Diagnosed at the declaration (`public function \`{name}\` must annotate its parameters ...`, `src/semantic/check.cpp`). An exported function's signature is a contract for external callers, so it is written down rather than inferred.
2. **Inference never crosses a call.** A function's types are determined by its own body alone. When the body underdetermines a type, the compiler reports it and asks for an annotation rather than inferring from callers.

Only a parameter that is a plain name can leave its type out. A parameter written as a pattern (`(a, b)`, `{x, y}`, `[a, b]`, `&v`, `_`) needs a type, as in `(a, b): (int32, int32)`, since the compiler does not infer a type from the shape of a pattern. A missing one is reported at the pattern. The pattern must also match every value of that type (see [Patterns that must match](09-pattern-matching.md#patterns-that-must-match)). A lambda's parameter may be a pattern without a type where the lambda's use supplies the type (see [Lambdas](05-lambdas.md)).

### Bounds of implicit generics

The compiler infers a bound for each unannotated parameter from how the body uses it, and checks the body once against those bounds. A call is checked against the bounds at the call site, the same way an explicit `where` bound is.

```cinder
def twice(x):
    return x + x        # inferred: x : add
```

A use implies a bound when it names an operation a trait or category provides:

- An operator implies the operator's trait (`+` implies `add`, `<` implies `ord`, unary `-` implies `neg`), and a literal combined with the parameter implies the matching category (`numeric`, `integer`). A number category stands in for the operator traits every number has, so `def add_one(x): x + 1` is bounded by `numeric` alone. An unsigned integer has no unary `-`, so `neg` is kept beside `numeric` or `integer`: `def shifted(x): -x + 1` is bounded by `neg` and `numeric`.
- A comparison implies `eq` or `ord`, and `~` implies `integer`.
- A conversion to a numeric type (`int64(x)`) implies `numeric_convertible`, the category of the types such a conversion accepts: the `numeric` types and `bool`. A parameter that also has `numeric` or a narrower category keeps only that one. Interpolation without a format specifier implies `show`.
- A method call implies the one trait in scope that declares a method of that name, when that trait has no type parameters and no type has an inherent method of that name (an `extend` method, or one the compiler provides, such as `len`). Otherwise the call implies nothing and the function is checked per instance (below). A type can answer the call with its own `extend` method, as a user iterator answers `next`, so a trait bound would reject a valid argument.
- Calling another implicit generic implies that function's bounds on the argument. Bounds are part of a function's signature, so this follows from the callee's signature and does not read the callee's body. A recursive call implies nothing.

`not` is defined on `bool` alone, so it implies a type rather than a bound: in `def flip(b): not b`, `b` is a `bool`, as it would be if the body passed it to a `bool` parameter, and `flip` is not generic.

The traits and categories an operator, a comparison, a literal, a conversion and an interpolation imply are the ones `std.traits` declares. A module's own trait named like one of them (`trait show`, `trait add`) does not take its place: in such a module, `def label(v): "v={v}"` is still bounded by the standard `show`, and a type that implements only the module's `show` does not satisfy it. A bound implied by a method call or by a callee's signature is the trait that the method or the signature names.

A call whose argument lacks the operation is reported at the call, naming the bound and the use that implied it:

```
error: `w` does not satisfy `add`, which `twice` needs for `+`
  --> main.cn:11:13
   11 |     let v = twice(w { n: 1 })
      |             ^^^^^^^^^^^^^^^^^ `w` is passed here
  note: `twice`'s parameter has no annotation, so its bounds come from how the body uses it
    --> main.cn:8:15
      8 | def twice(x): x + x
        |               ^^^^^ this needs `add`
```

A call through another implicit generic names the call that implied the bound: "`w` does not satisfy `add`, which `quad` needs for its call to `twice`".

Three things stay as they were:

- **Inference reads only the body.** The rule that inference never crosses a call is unchanged. A function's bounds come from its own body and from its callees' signatures.
- **Explicit parameters are not inferred.** A parameter written `[T]` gets exactly the bounds in its `where` clause. A body that needs more is an error at the declaration.
- **`pub` functions annotate everything.** A public function has no implicit parameters, so an inferred bound never appears in an exported signature.

#### Uses that imply no bound

A use that no trait provides is not a bound. Reading a field of the parameter (`x.name`), calling a method no trait declares or that some type has as an inherent method, and `static for` over a type parameter's fields or members are examples. Iteration and indexing (`for v in xs`, `xs[0]`), interpolation with a format specifier, and a call to an implicit generic that is itself checked per instance are in this group too. A function with such a use is an implicit generic that is **checked once per concrete argument type**, when a call asks for it:

- An implicit generic of this kind that is never called is never checked. Annotate the parameter, or write an explicit `[T]` with a `where` bound, to have the body checked on its own.
- A call with a type that lacks what the body uses is reported inside the instance for that type, with a note naming the call that requested it.

An explicit generic function can call one that is checked per instance. The called function is then also checked at the caller's own type parameters, so the caller knows what the call returns and what it does with its arguments:

```cinder
def first_of(xs): xs[0]
def lead[T: copy + show](xs: &list[T]) -> string:
    let r = first_of(xs)    # r is a T
    "<{r}>"
```

The caller is checked once, for types and for ownership, whether or not the program calls it. If the called function cannot be checked at those type parameters, because its body uses something not every `T` has, that is not a mistake by itself. The caller is checked for each instance instead, and a type that lacks what the body uses is reported there.

The result of such a call has its type before a number literal beside it takes a default, and a literal in an argument can still get its type from the result:

```cinder
def size_of(x): x.len()
def value_of(p): p.v
type cell_of[T] = { v: T }

size_of(xs) == 3                            # the 3 is a usize
let e: int64 = value_of(cell_of { v: 3 })   # the 3 is an int64
```

The bounds it does imply are still checked at the call. A method with an unannotated parameter is an implicit generic in the same way, and so is a trait default. A call through a bound (`x.tag(1)` with `x: &T` and `T: tagged`) is checked against the bounds that the default's body implies.

A function can write some type parameters in brackets and leave the types of other parameters out. A call answers the written ones as for any generic function, from its arguments, its brackets or the type it is expected to have. The others work as described above, and their bounds are added to the written ones:

```cinder
def repeat[T: copy](x: T, n) -> list[T]:
    var out: list[T] = []
    for _ in 0..n.len():
        out.push(x)
    out

repeat(7, "abc")            # T is int32, and `n` is a str
repeat[int64](7, "abc")     # T is int64
```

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

A default may use the parameters in the function's brackets, and those of the block around a method. They are known at the call:

```cinder
def pad[n: usize](text: str, width: usize = n) -> usize: width
def held[T](a: T, b: option[T] = @none) -> T: b or else a

pad[8]("x")      # width is 8
held(5)          # b is an empty `option[int32]`
```

A default that needs itself, as in `def f(a: int32 = f()) -> int32`, is an error at a call that uses it.

A default never helps to find what a parameter is. The arguments, the brackets and the expected type decide that first, and a call that leaves a parameter open is an error. The default is checked once, against the declaration: `def f[T](a: T, b: T = 3)` needs a bound such as `T: numeric`.

A call through a bound uses the defaults of the trait, not those of the impl. With `def pick(self, other: option[self] = @none)` in the trait `picks`, `x.pick()` for `x: T` and `T: picks` passes an empty `option[T]`, whatever the impl of `picks` writes. A trait's default may name `self` as a type, the parameters of the trait and those of the method. A call on a known type uses the defaults the impl writes.

## The pipe

`x |> f` is the call `f(x)`, and `x |> f(a)` is `f(x, a)`. A chain reads in the order the calls run:

```cinder
let total = 5 |> double |> add(1)     # add(double(5), 1)

let report = (
    input
    |> parse
    |> render(width: 80)
)
```

- The left side becomes the first argument. The other arguments may be named, and may be left out if they have a default.
- The right side is a call, or something that can be called: a function, a function in a module, a method `a.plus`, a generic function with its arguments `f[int32]`, a constructor such as `@some`, or a lambda in parentheses. Anything else is an error.
- `x |> (f(a))` calls the function that `f(a)` returns. The parentheses make the call a value.
- The pipe binds more loosely than every other operator, so `a or else b |> f` passes `a or else b`. Write `(x |> f) + 1`, `(x |> f)?` or `await (x |> f)` to use its result with another operator.
- A chain over several lines goes in parentheses, since a line break ends an expression elsewhere.

The type checker and every rule about calls see the call. It is checked, moves its arguments and reports errors as if it were written `f(x)`.

## Functions as values

A function name used as a value has type `fn(ParamTypes...) -> ReturnType` and may be passed, stored, and called like any other value.

A function held in a tuple, a struct or an array is called where it is held: `t.0(x)`, `s.f(x)`, `fs[i](x)`. The call borrows the function, so it can be called again. Calling a part that is not a function is an error. A method takes precedence over a field of the same name. Brackets after a field are an index, as in `s.fs[i](x)`, and brackets after a method are its compile-time arguments.

```cinder
def apply(f: fn(int32) -> int32, x: int32) -> int32:
    return f(x)

let result = apply(double, 5)   # result = 10
```

A generic function named as a value works like a generic lambda: each use has the instance for its own types. A function whose parameters have no types is generic too.

```cinder
def same[T](x: T) -> T: x

apply(same, 5)                  # an instance for int32
let f = same                    # one instance for each type `f` is used at
f(4)
f("x")
let g = same[int32]             # the brackets choose the instance
```

One function type must be known where the name is used. In `let fs = [same]` nothing says which instance is meant, and the checker asks for a type or a lambda with annotated parameters.

A default value belongs to a call, so the function type of any function counts all its parameters: a function of two parameters is not a `fn(int32) -> int32`, even if the second has a default.

The functions the compiler provides, such as `println`, `panic` and `size_of[int32]`, are values in the same way: `let show: fn(str) -> unit = println`.

A `static let` can hold a function too ([Compile-Time Execution](../03-advanced/31-compile-time-execution.md#functions-in-a-static-let)).

## See also

- [Lambdas](05-lambdas.md) — anonymous functions, usable anywhere a `fn(...)->...` value is expected.
- Generic Functions (Intermediate) — the Layer 2 formalization of unannotated-parameter inference as implicit generics.

## Implementation status

Bounds of implicit generics (the section above) are implemented. The differences from the section are these:

- Iteration and indexing are among the uses that imply no bound because the compiler cannot infer one for them yet (todo 110). The bound each would imply names a type that is not one of the function's parameters: the element `E` of `into_iterator[E]`, and the index type and the `output` of `index[I]`. An implicit generic has one type parameter per unannotated parameter, so it has no parameter for the element, and a use of the element would have to imply bounds on it. With written bounds both work, and the body is checked once against them ([Bounded Generics](../02-intermediate/19-generics-and-inference.md#bounded-generics)).
- An implicit generic first checked because a call asked for it is checked per instance.
- Functions with unannotated parameters that call each other, such as `even` and `odd`, are checked per instance.
- A body is checked against its inferred bounds after the probe that inferred them. If that check fails where the probe found no error, the function is checked per instance instead, so a program that was valid before stays valid. Some uses imply no bound yet and reach per-instance checking this way: the bitwise and shift operators, an `as` cast, and calling a parameter as a function.
- Instances of an implicit generic are still checked one by one, as before, and so is its ownership. No `copy` bound is inferred, so `def dup(x): (x, x)` stays valid for an `int64`.
