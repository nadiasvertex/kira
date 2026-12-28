# 31. Compile-Time Execution

**Status:** Implemented

Compile-time evaluation of `static` declarations, `static if`/`static assert`/`static for`, compile-time reflection, `pure` functions, and quoting/splicing.

There is no separate template or macro language. Compile-time code is ordinary Cinder — the same functions, loops, and pattern matching — checked, lowered and run on the bytecode VM (`src/comptime_vm`) with a step budget and no access outside the VM. Compile-time code the VM cannot run is reported as an error at the expression or call that needed it. See [Compile-Time Semantics](32-compile-time-semantics.md) for the execution model this section's constructs run inside.

## `static` bindings

Grammar: `static_decl` in `spec/cinder-grammar.ebnf`.

```cinder
static PI:    float64          = 3.141592653589793
static LIMIT: int32            = 1_000_000
static TABLE: array[int32, 256] = build_lookup_table()
```

- A `static` binding is declared at the top level of a file, in a submodule, or in a `trait` or `impl`. One inside a function is an error: a value that only one function uses is a `let`.
- A `static` binding's initializer is evaluated at compile time. Evaluation failure (an expression that is not closed, or that depends on runtime input) is a compile error.
- `build_lookup_table` above is an ordinary function; nothing marks it `static` — the binding forces evaluation of whatever it calls.
- The result is reified: frozen, immutable data baked into the binary. See [Compile-Time Semantics § Compile-Time Memory](32-compile-time-semantics.md#compile-time-memory).
- A static may read any other static, also one written later in the file or in another module, and may call functions that do. Two statics that need each other's value are an error, which shows each step from the one back to itself: through a static, a function it calls, or a value in a type.
- Code cannot change a static. Assigning to it or to any part of it, borrowing it with `&mut`, calling a `mut self` method on it, and moving a non-`copy` part out of it are compile errors. Reading it, borrowing it with `&`, and copying it into a local `var` are allowed. Because of this rule, every function and task can share one copy of a static without locks.
- A `static` item may also appear inside a `trait`/`impl` body as a required or provided constant (`check.cpp`'s trait-item handling for `static_decl`).

### Reading a static at run time

A `static let` that run-time code reads is stored once in the program. It may be made of numbers, booleans, strings, `()`, functions, arrays, lists, tuples, structs, variants, and `&` references to any of these.

```cinder
type named = {label: string, n: int32}

static let first: named = named{label: "ab{1}", n: 4}
static let held: &named = &named{label: "cd{2}", n: 5}

def label() -> &string: &first.label

def main() -> int32:
    let own = first.label           # a new string, which `own` drops
    return own.len() as int32 + held.n
```

- **A borrow** of a static, or of a part of one through a field path, points at the stored value. It lasts as long as the program, so a function may return it, and it allocates nothing.
- **A read that takes the value** gives the reader a value of its own. One that owns memory is built again for each such read and dropped by its owner. The stored value is never dropped, and its text is never freed.
- **A reference** in a static points at a stored value of its own, which also lasts as long as the program. This includes a temporary the initializer borrows (`&7`, `&make()`), which is never dropped.
- A `&mut` reference, a view (`slice[T]`), quoted syntax and a type cannot be read at run time.

### `static` expressions

`static e` inside a function evaluates `e` while the program is compiled and leaves its value there.

```cinder
def area() -> int32:
    let side = static width * 2
    return side * static square(3)
```

- `static` covers the whole expression after it, `width * 2` above.
- The expression may use literals, statics, functions given known values, a value parameter (`n` in `def f[n: usize]`), the variable of an enclosing `static for`, and an immutable `let` whose own initializer is known.
- A name whose value is known only when the program runs, such as a parameter or a `var`, is an error at that name.
- The value must have a run-time form, as for a static that is read at run time.

### Functions in a `static let`

A `static let` may hold a function, alone or inside a tuple, a struct or another value. Run-time and compile-time code can both call it.

```cinder
type operation = {name: str, run: fn(int32) -> int32}

static let step: fn(int32) -> int32 = double
static let limits = (clamp, (x: int32) => x * 10)
static let shown = operation{name: "double", run: double}
static assert step(4) == 8

def main() -> int32: step(1) + limits.1(2) + shown.run(3)
```

- The function is a named function or a lambda, written there or returned by the compile-time code that made the value.
- It may capture nothing. A captured value exists only while the program is compiled.
- It may not be a `static def` or a lambda that calls one, because the finished program can call what a static holds and does not contain a `static def`.
- A generic function needs a function type: `static let f: fn(int32) -> int32 = same`.

```cinder
static IS_64BIT: bool = size_of[usize]() == 8

static if IS_64BIT:
    type word = uint64
else:
    type word = uint32
```

- The condition is evaluated at compile time; it must be closed.
- The branch not taken is **not compiled or type-checked** — it is discarded before name resolution sees it (`static_decl_kind::conditional_compilation`, `check.cpp`'s `check_static_decl`). The exception is a condition that mentions a type parameter of an enclosing generic: both branches are then checked, each under the facts its condition establishes, and the branch is chosen per instance ([19, Bounded Generics](../02-intermediate/19-generics-and-inference.md#bounded-generics)).
- `static if` is valid at module scope, selecting between top-level items, and inside a function body, where each branch's body may hold ordinary statements (`return`, `let`, an assignment, ...) as well as declarations — `parser::parse_static_branch_node` dispatches each line to whichever parses. Inside a generic `static def[T]`, a condition that depends on `T` (e.g. `T.name() == "int64"`) cannot be evaluated while the template itself is being checked (`T` is not yet bound to a concrete type); the checker falls back to type-checking both branches in that case, and real branch selection happens per call, once `T` is concretely bound, via the same evaluator that runs the rest of the `static def`'s body.
- In a function body the condition may read an immutable `let` whose initializer is itself a compile-time value (`let n = T.name()` followed by `static if n == "int8"`). The initializer is evaluated when the condition reads it, against the bindings in scope where the `let` was written. A `let` whose initializer cannot be evaluated at compile time has no compile-time value.

## `static assert`

```cinder
static assert size_of[T]() <= 64, "T must fit in a cache line"
```

- If the condition is closed and false, this is a compile error at the assertion's location, with the optional message attached.
- If the condition depends on runtime input, it lowers to a runtime panic instead (`static_decl_kind::assertion`, `check.cpp:15100`).
- The optional `, "message"` form matches contract condition messages; see [Contracts](34-contracts.md).

## `static for`

Two forms: an inline expression-yielding form and a block-statement form.

```cinder
def field_names[T]() -> list[str]:
    static for field in T.fields() => field.name
```

```cinder
static for field in T.fields():
    println(field.name)
```

- The iterable must be a compile-time value (typically the result of reflection, see below). `static for` unrolls: one code path is generated per iteration, each with `field` bound to that iteration's concrete value.
- An optional guard filters iterations: `static for x in xs if pred(x) => ...`.
- The inline form evaluates to a `list` of the yielded values, like a `for ... =>` comprehension. In a function body the yield may use runtime values such as a parameter (`static for i in 0..3 => i + n`): it is unrolled to one copy per iteration, with the loop variable written in as that iteration's constant. A loop variable used this way must be a value the program can hold at run time: a number, boolean, string, or a struct, sum, tuple, array or `list` of those, such as a `field_info` or a variant of a user sum type. When the yield uses no runtime value and every yielded value has such a run-time form, the list is computed at compile time instead. The element type is the yield's type, else the type the context expects (such as a `-> list[str]` return), else the type of the values. The inline form is also a value anywhere an expression is (`let names = static for f in T.fields() => f.name`, or a `for` iterable); the block form is a statement only.
- A `static for` over `T.fields()` binds its loop variable to a `field_info` (a `std.traits` struct with fields `name: str`, `type_name: str`, `is_data_member: bool`). This is what gives `f.name` the type `str` inside a generic body, before `T` is known.
- The block form in a function body runs its body once per iteration, with the loop variable a constant in each copy; the loop variable must have a run-time form, as above. `static for f in forms` over a `list[shape]` binds `f` to each variant in turn. A loop variable that owns storage (a `list`, or a struct holding one) is built fresh in each copy and dropped at the end of it, like any other local. A block `static for` inside another is unrolled once per outer iteration, so its iterable may read the outer loop's variables (`static for i in 0..v.payload_count`).
- In a `static def`, a `static for` whose iterable reads a value known only when the call runs, such as a parameter, is an ordinary loop (or, in the inline form, a comprehension) that runs with the call. The same holds for a `static if` whose condition reads such a value: it is an ordinary `if`, and both branches are type-checked. A `static for` or `static if` that reads only types and compile-time values is still unrolled or decided while checking.
- At module level, the block form's body holds compile-time declarations. It is checked once, and its `static assert`, `static if` and nested `static for` run once per iteration with the loop variable bound.
- `static_decl_kind::for_inline` and `static_decl_kind::for_block` are the two AST forms (`ast.h:1836`); both are handled in `check.cpp:15145`–`15211`.
- This is the mechanism `deriving` is built from: reflect over a type's fields, unroll, and (typically combined with quoting) emit one code fragment per field.

## Compile-time reflection

```cinder
T.fields()          # list of field descriptors
T.field_count()     # number of fields (compile-time integer)
T.name()            # name of the type as str
```

Each call has an ordinary type: `T.fields()` is a `list[field_info]`, `T.variants()` a `list[variant_info]`, `M.functions()` and `M.types()` a `list[member_info]`, `T.kind()` a `type_kind`, `T.name()` a `str`, and the counts `int32`. The descriptor types are structs in `std.traits`. On a concrete type each call is a constant, so its result can be kept, indexed and iterated in run-time code too.

- Reflection is implemented in `src/comptime/reflect.cpp` as a read-only traversal of the type's already-parsed declaration syntax — it does not consult the type checker's `type_table`.
- Because Cinder monomorphizes generics, the type `T` a reflective call queries is always concrete by the time it is evaluated, so the result is an ordinary compile-time constant.
- Reflection may only invoke `pure` functions and is itself referentially transparent — see [Compile-Time Semantics § Reflection](32-compile-time-semantics.md#reflection) for why this matters for contracts.

## `pure` functions

`pure` asserts a function is referentially transparent — same inputs, same output, no side effects — and the compiler verifies the claim.

```cinder
pure def clamp(x: float64, lo: float64, hi: float64) -> float64:
    if x < lo: return lo
    if x > hi: return hi
    return x
```

- `pure` and `static` are independent modifiers (two separate axes — see [Compile-Time Semantics](32-compile-time-semantics.md#two-axes-phase-and-effect)). A function may be `pure` only, `static` only, or `static pure`.
- A call to a `static def` from run-time code runs while compiling, and the program holds its result in place of the call: `let x = score(3)` is `let x = 6`. In a block `static for` the call runs once per iteration, with that iteration's bindings, so `total = total + score(it)` adds a different constant in each copy of the body. Every argument must be known at compile time and the result must be a value the program can hold: a scalar, a `str`, or a struct, sum, tuple, array or `list` of those. A closure, quoted syntax or a type has no run-time form, and a call returning one is an error (`checker::fold_static_call`). Inside a `static def`, a call to another runs when the caller runs.
- Only calls to `pure` functions are legal inside `pre`/`post`/`invariant` conditions (`check.cpp:4430` rejects a non-pure call `in_contract_`). See [Contracts](34-contracts.md).
- A `pure` lambda uses `pure` before the arrow: `let square = pure x => x * x`.

```cinder
static pure def align_up(n: usize, align: usize) -> usize:
    (n + align - 1) & ~(align - 1)

type aligned_buf[n: usize] = array[byte, align_up(n, 16)]
```

## Quoting and splicing

A backtick captures syntax as a compile-time value; `~` inserts a compile-time value's syntax at the splice site.

```cinder
static let increment: expr = `(x + 1)`

def apply(x: int32) -> int32:
    return ~increment    # equivalent to: return x + 1
```

Quote value types (`ast::quote_fragment_kind`):

| Type | Captures |
|---|---|
| `expr` | a single expression |
| `stmt` | a single statement |
| `def_expr` | a definition (function, type, impl, etc.) |
| `type_expr` | a type expression |

All are compile-time only; none has a runtime representation.

Building expressions programmatically, via `expr.lit`, `expr.field`, `expr.ty`, and friends:

```cinder
static def make_adder(n: int32) -> expr:
    `(x + ~(expr.lit(n)))`

static let add5 = make_adder(5)

def apply(x: int32) -> int32:
    return ~add5    # equivalent to: return x + 5
```

Generating definitions — combined with `static for` and reflection, this is how `deriving` works internally:

```cinder
static def derive_show[T]() -> def_expr:
    let fields = T.fields()
    let parts  = for f in fields =>
        `(~(expr.lit(f.name)) + ": " + self.(~(expr.field(f))).show())`
    let body   = parts.join(` + ", "`)
    `impl show for ~(expr.ty[T]()):
        def show(self) -> str:
            ~body`

~derive_show[point]()    # emits the impl at this point in the module
```

Item-level splices and `deriving` clauses run after every written `impl` is known. The `impl` each one produces is added to the program as it is made, so compile-time code a splice runs sees the written `impl`s and those earlier splices produced, but not those later splices produce.

### Hygiene

Quotes are hygienic by default: a plain (non-destructuring) `let`/`var` binding introduced *inside* a quoted fragment is renamed to a fresh, globally-unique synthetic name before splicing, so it cannot capture or be captured by a same-named binding at the splice site (`src/comptime/hygiene.{h,cpp}`, `rename_internal_bindings`).

- Deliberately narrow: only plain-name `let`/`var` bindings are renamed. Destructuring patterns, `for`/`while let`/`match` pattern bindings, lambda parameters, and struct-literal shorthand fields are left unrenamed — a free reference to such a name resolves against the splice site, not the quote's own definition site.
- A nested quote or splice found inside a fragment is left untouched; hygiene does not recurse into nested quotes.
- Use `expr.capture("name")` to deliberately capture a name from the surrounding context, opting out of hygiene for that one reference.

## Implementation status

Implemented end to end:

- `static` bindings, `static if`, `static assert`, `static for` (both forms) — `static_decl` and its four `static_decl_kind` variants, handled in `check.cpp` (`check_static_decl`, `~15074`–`15230`) and by the evaluator (`src/comptime/eval.cpp`).
- Loops in compile-time code: `while`, `while let`, and `for` over a range or list, with `break`, `continue`, and the arithmetic compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`). Each loop may run at most 1,000,000 iterations; a loop that exceeds this is reported as one that never ends. A `static` whose initializer fails is reported once, and no module that refers to it is lowered.
- Method calls in compile-time code, on `str` values (`f.name.len() > 1`, `s.trim()`, `s.find(x)`, `s.split(",")`, ...) and on struct, sum-type, integer, and generic-instance values (`p.scaled(2).sum()`). The checker finds the method from the receiver expression's checked type, and the evaluator runs its real body; for `str` that is `std.string`'s body, implementing the `rt_str_*` intrinsics with the same `src/runtime/string_ops` code the backends use. `str` also supports `<`, `<=`, `>`, `>=`, `+`, and `s[a .. b]`. A compile-time list has `len()`, `push(x)` on a local `var`, and `xs[a .. b]`. A receiver typed with a type parameter (`x.size()` with `x: T`) is callable: a compile-time call to a generic `static def`, implicit (`measure(b)`) or explicit (`measure[box3](b)`), binds its type parameters to the types the checker solved, and the method is found for that exact type. An unannotated `static` read before its declaration is checked takes its initializer's type, so methods on it work. `std.unicode`'s casing (`to_uppercase`, `to_lowercase`, `fold_case`, `eq_ignore_case`) also runs. Shared references (`&x`) and dereferences (`*r`) read as the value itself, since compile-time values are immutable; `&mut` is rejected. Compile-time code can call prelude functions (`binary_search`, `partition_point`, ...) and write and call lambdas, which capture the enclosing locals by value, as both backends do; an explicit `&`/`&mut` capture is rejected. An error inside another file, such as the standard library, carries a note at the user's own call.
- Compile-time reflection (`T.fields()`, `T.field_count()`, `T.name()`) — `src/comptime/reflect.cpp` for `static` contexts. `T.name()` called on a generic function's own type parameter from *ordinary* (non-`static`) code also lowers, via `semantic::type_param_reflection`/`hir::lower_call` (`checker::infer_call` records the concrete name once inside a monomorphized instance; `comptime::evaluator` itself has no notion of that binding, being a wholly separate subsystem used only for `static if`/`static for`/`static assert`/`static let`). `T.field_count()`/`T.fields()` on a type parameter remain `static`-only.
- Functions in a `static let`, anywhere in its value. References in a `static let`, except `&mut` ones, which run-time code cannot read.
- `static` expressions in a function (`checker::infer_static_expr`).
- `pure` verification for functions and lambdas — enforced in `check.cpp` and required inside contract conditions.
- Quoting/splicing with all four fragment kinds (`expr`, `stmt`, `def_expr`, `type_expr`), reification at splice sites, and hygienic renaming of internal bindings — `src/comptime/hygiene.{h,cpp}`, `src/comptime/eval.cpp`, and the `quote_expr`/`splice_expr`/`splice_stmt`/`splice_type` node kinds in `check.cpp`.
- The AST-builder intrinsics, as `expr.lit(value)`, `expr.ident(name)`, `expr.field(object, name)`, `expr.interp_concat(a, b)`, `expr.debug(value)`, `expr.binary(op, lhs, rhs)` (`==`, `!=`, `and`, `or`) and `expr.call(callee, args...)` — `evaluator::try_eval_expr_builder_call` (`src/comptime/eval.cpp`), with the same list mirrored in `checker::infer_method_call` so an unrecognized one is a type-check error rather than an evaluation-time surprise. `expr.call` is what lets a generated body be a *fold* rather than one flat expression, which is how `derive_ord` (`src/std/deriving.cn`) builds a lexicographic comparison. The builders construct only expressions: there is no statement or match-arm builder, so a generated body that needs branching calls a helper function instead.

Documented gap: resolving a quote's free references against its own definition site (the other half of full hygiene, as opposed to the splice site) is explicitly not implemented — `hygiene.h`'s own comment notes this is "still-unimplemented."

## See also

- [Compile-Time Semantics](32-compile-time-semantics.md) — the phase/effect model and evaluation/reasoning split these constructs run inside.
- [Dependent and Refinement Types](33-dependent-and-refinement-types.md) — uses `pure` functions as uninterpreted atoms in the reasoning solver.
- [Contracts](34-contracts.md) — `pure` requirement on `pre`/`post`/`invariant`.
