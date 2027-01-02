# 19. Generics and Inference

**Status:** Implemented

Generic function bounds (`[T: show]`, `+` for multiple bounds) and the full type-argument inference order: sources, propagation, explicit arguments, bracket disambiguation, and static dispatch through a solved type parameter.

## Bounds

```cinder
def print_item[T: show](item: T) -> unit:
    println(item.show())

def largest[T: ord](items: &list[T]) -> option[usize]:
    if items.is_empty(): return @none
    var best = 0
    for i in 1..items.len():
        if items[i] > items[best]: best = i
    return @some(best)    # the index; a borrow into `items` would keep it borrowed
```

`[T: show]` means "`T` is any type that implements `show`." Multiple bounds use `+`:

```cinder
def inspect[T: show + eq](a: T, b: T) -> unit:
    if a == b:
        println("equal: {a.show()}")
    else:
        println("{a.show()} != {b.show()}")
```

A `where` bound can also be on a type that is not a parameter, such as `b[T]`, `(T, T)` or a struct of the program:

```cinder
def total[T](x: &b[T]) -> int32 where b[T]: measured: x.measure()
```

- In the body, such a bound decides what the type does, before the impls of the type. Calls, operators, indexing, loops and interpolation that the trait covers go through the bound.
- Each call checks the bound, for its own arguments. This also holds in a function without type parameters: `def f(x: &g) -> int32 where g: measured` can be called only when `g` implements `measured`.
- The bound holds in the declaration that writes it, and not in the rest of the block.
- `copy` is not supported on such a type yet: `where option[T]: copy` is checked at the call and does not let the body copy the value (todo 514).

## Inference Order

For each type parameter, the checker tries these sources in order and stops at the first that answers. A parameter already bound by an earlier source is never revisited by a later one.

1. **An explicit type argument.** `zeros[8]()` says `n` is 8, and that settles it. `f[T](x: T)` called as `f[int64](5i32)` uses `int64` even though the argument alone would have suggested `int32`, and a genuine conflict (argument incompatible with the explicit argument) is reported as a type mismatch.
2. **`unify_rigid` against the argument types.** `print_item(3)` solves `T := int32` because `item: T` was given an `int32`.
3. **An enclosing instance's fixed bindings**, when checking one generic body from inside another.
4. **The expected type at the call site**, as a fallback only. A parameter that appears only in the return type has nothing in the arguments to solve it:

```cinder
let names: list[str] = words.iter().collect()   # C is list[str], from the annotation
return counts.iter().collect()                  # C is the declared result type
```

### The expected type is a fallback, never an override

Arguments always win. An annotation that disagrees with the arguments is reported as a mismatch rather than quietly changing what the call means:

```cinder
let x: int64 = take(5i32)   # error: expected int64, found int32
                            # T was solved to int32 from the argument
```

This is deliberate, not incidental: `k_unknown_type` unifies with everything (see [Traits](18-traits.md) and the type-checking overview), so the checker has no way to distinguish a hint it is confident in from a hint standing in for "not known yet." If a hint could override an argument-derived binding, `let x: int64 = take(5i32)` would silently re-solve `T := int64` instead of reporting the mismatch, and any unknown-typed context could quietly rewrite a well-understood call. Fallback-only means adding the expected-type source can only turn errors into successes, never successes into different successes — annotations are still checked against what inference found, because inference runs first and independently.

Where no expected type exists, there is nothing to infer from:

```cinder
let xs = words.iter().collect()   # error: cannot tell which collection to build
                                  # help: annotate the binding, or write
                                  #       .collect[list[str]]()
```

### Where the expected type reaches

The expected type propagates to every position where the checker knows one: annotated `let`/`var` initializers, call arguments, `return` expressions, assignment right-hand sides, struct literal fields, collection elements, match arm results (joined against the other arms), and a lambda body with a declared result type. An unannotated `let` has no expected type and inference fails there, correctly.

## Explicit Type Arguments

Writing type arguments explicitly uses the same square brackets as the declaration, on both free functions and methods:

```cinder
let xs = words.iter().collect[list[str]]()
let ys = zeros[8]()
```

A type argument may be any type: `list[str]` above is one argument, and `f[(int32, str)](x)`, `f[&int32](&n)`, `f[array[int32, 2]](xs)` and `f[fn(int32) -> int32](g)` name a tuple, a reference, an array and a function type. A type and a trait in front of a call take the same arguments: `mutex[&counter].new(&c)`.

The argument for a parameter that stands for a type constructor is the bare name of a generic type, or another such parameter: `step[option](3)`, `step[M](3)` for `def step[F[_]: monad](n: int32) -> F[int32]`.

## Bracket Disambiguation

Brackets carry three meanings: indexing, a const-generic value argument, and a type argument. What stands before them decides, never what is written in them or what follows. The rule, in order:

1. If the base resolves in the value namespace to a local binding, parameter, or static, the brackets are **indexing**. A value shadowing a generic name means the user meant the value. A field is a value too, so `s.fs[i](x)` calls an element of the field `fs`. An index is one value.
2. Otherwise, if the base resolves in the type namespace or names a generic callable (a function or a method), the brackets are a **compile-time argument list**. A trait in front of a call is such a base: `convert[str].convert(g)`.
3. Within a compile-time argument list, each argument's meaning is fixed by the *declaration's* parameter at that position, never by the argument's own syntax: a `[n: usize]` parameter takes a value argument, a bare `[T]` parameter takes a type argument. `f[list[int32]]` and `f[3]` are not distinguished by inspecting the brackets — the declaration of `f` says which is expected, and a mismatch is a diagnosable error, not an ambiguity.
4. Anything else is an error, not a fallback to indexing.

Types and values are kept in separate namespaces, so rule 1 is a single lookup. This is why type arguments use `[]` rather than `<>`: the `[]`/indexing collision is decidable by name lookup in one step, while `<>` collides with the comparison operators (`a < b, c > (d)` is simultaneously a valid expression and a valid instantiation) in a way no namespace lookup resolves, requiring unbounded lookahead or a disambiguating token (`::<>` in one language, the `template` keyword in another).

## Recursion at Other Arguments

A generic function may call itself with other type or constant arguments. The compiler makes a copy for each set of arguments, so these must come to an end, usually by a `static if`:

```cinder
def nest[T, n: usize](x: T) -> int32:
    static if n == 0:
        return 0
    else:
        return nest[list[T], n - 1]([x]) + 1
```

A chain of more than 32 copies, each asked for by the one before, is reported as endless. An ordinary `if` does not end a chain, because both of its branches are compiled in every copy.

## Static Dispatch Through a Type Parameter

A trait's `static` member can be called through a type parameter once that parameter is solved:

```cinder
pub trait from_iter[T]:
    static def from_iter[I: iterator[T]](it: I) -> self

pub def collect[I, C](self: I) -> C:
    return C.from_iter(self)
```

`C` is solved first (by the ordinary inference order above), and `C.from_iter` then resolves to the static member of the `impl` for the type `C` was solved to. Resolution substitutes the active binding for the type parameter and resolves the member against the resulting concrete type; inside an uninstantiated generic template, no binding exists yet, so the path resolves to `k_unknown_type` and is checked only once instantiated. `from_iter` needs no object safety — dispatch through a type parameter is always static and monomorphic, never boxed.

A bound like `C: from_iter` is checked where `C` is solved, like every other bound (see *Bounded Generics* below): an unsuitable `C` is reported at the caller's call, naming the bound and where it was declared.

The trait may be named in place of the parameter. `from_iter.from_iter(it)` is the call of `C` when a `C` is wanted of it, and `shape.describe(x)` calls the method that `T: shape` promises for an `x: &T` ([Naming the Trait in a Call](18-traits.md#naming-the-trait-in-a-call)). With two bounds that each have the method, this says which one is meant.

## Bounded Generics

A generic body is checked **once**, against the facts its signature declares — never against the instances that happen to exist — and a type argument is checked against those facts at the call that supplies it. A mistake in a generic body is therefore reported once, at its own line; a wrong type argument is reported at the user's call, not inside library code under an "instantiated from here" chain.

1. **Facts.** A type parameter's facts are its inline bounds (`[T: ord]`), its `where` bounds, everything those `require`, what the trait of a bound says of its associated types (`type iter: iterator[T]`), the bounds of an enclosing generic `impl`/`extend` block, and the narrowing facts of an enclosing `static if` (rule 5). Nothing else. A method's `where` bounds, category and `copy` bounds included, hold in that method and not in the rest of its block.
2. **Operations on a value of type `T`** are justified by a fact or rejected at the line that performs them:
   - a method call — a method of a trait among `T`'s facts, or a free function whose own signature accepts the receiver by UFCS;
   - an operator — its trait (`add`/`sub`/`mul`/`div`/`rem`/`neg`; `==`/`!=` by `eq`; ordering by `ord`);
   - a numeric literal, or `as` to or from `T` — a *category* bound (rule 4);
   - indexing and iteration — `index`, `into_iterator`/`iterator` (below);
   - a call to another generic — the callee's bounds must follow from the caller's facts (entailment, not instantiation).
   Under `C: index[usize]`, `xs[i]` has the type `C.output`. The value read must be `copy` (`where C.output: copy`), since the collection keeps its element; otherwise borrow it with `&xs[i]` under `C: index_ref[usize]`. `xs[i] = v` needs `C: index_set[usize]`. `&mut xs[i]` needs `C: index_mut[usize]` and has the type `&mut C.output`; `xs[i] += v` needs the same bound, and one for the operator on `C.output`. `&mut xs[a..b]` needs `C: index_view_mut[range[usize]]` and has the type `&mut C.view`; since a view may own something, it lasts only to the end of its statement, so pass it to a call. A `for` over a `C: into_iterator[E]` needs no other bound, because the trait says that its `iter` is an `iterator[E]`:

   ```cinder
   def total[C](xs: C) -> int64 where C: into_iterator[int64]:
       var t: int64 = 0
       for v in xs:
           t += v
       return t
   ```
3. **Call sites.** When a call solves `T := X`, every bound on `T` is checked against `X` there, and a failure names the bound and where it was declared. No instance of a function whose bounds do not hold is ever made. A method of a generic `impl` or `extend` block is called under its block's bounds too: the block's parameters are solved from the receiver or the target, and its inline bounds and an `impl` block's `where` clause are checked at the call. The bounds of a `type` declaration's parameters (`type held[S: source]`) are checked where the type is written with its arguments, and where a struct literal or a variant gives them.

   A `&X` or `&mut X` meets a bound that `X` meets, with two exceptions. They count a method of a trait that the bound's trait requires, too.
   - A trait with a method that takes `self` by value. Such a method could keep or drop the value, and the borrow does not own it, so only a borrow of a `copy` type meets the trait.
   - A trait with a `mut self` method. A `&X` does not meet it, since the method would change a value that is only lent for reading. A `&mut X` does. So `&it` does not meet `iterator[E]` for an iterator `it`, and `(&it).sum()` is an error.

   `into_iterator[E]` has a rule of its own, because a loop over a borrow copies the elements out and leaves the collection. A borrowed collection meets it when `E` is `copy` and the collection has an `iter` that gives those elements ([The Iterator Protocol](../04-stdlib/algorithms/48-iterator-protocol.md#loops-over-a-borrow)), as the built-in collections do, or is `copy` itself. A borrow of a type parameter, `&C` or `&mut C`, does not meet it under `C: into_iterator[E]`, because that bound says nothing of borrows. `where &C: into_iterator[E]` does:

   ```cinder
   def added[C](xs: &C) -> int32 where &C: into_iterator[int32]:
       var t = 0
       for x in xs:
           t += x
       t + total(xs)
   ```

   The loop leaves what `xs` refers to, and so does `total(xs)`. With `trait closes` and `def close(self: self)`, `shut(&door)` is an error for `def shut[T: closes](x: T)`, and `shut(door)` is not.

  `into_iter` itself takes the collection, so a generic function that calls it by name cannot be given a borrow of a collection that is not `copy`. The call of the function is accepted, since the bound holds, and the error is reported in the instance: "`into_iter` takes the value for itself, and a `&list[int32]` only lends it".
4. **Category bounds** are builtin concepts — `integer`, `signed_integer`, `unsigned_integer`, `float`, `numeric`, and `numeric_convertible` (the `numeric` types and `bool`) (`std.traits`, prelude-visible) — satisfied by exactly the builtin scalar types their names say. They are what a literal or a numeric cast on `T` needs, and each implies the operator traits its members implement. A numeric conversion (`int64(x)`) needs only `numeric_convertible`.
5. **`static if` narrows.** A condition that mentions a type parameter is checked for the facts it establishes, and its taken branch is checked under them:
   - `T.name() == "int8"`, `is_same[T, int8]()` (directly or through a `let` alias of `T.name()`) — equality; each disjunct of an `or` narrows its own branch;
   - `is_integer[T]()` and the other category predicates — the matching category bound;
   - `implements[T, C]()` — `C`, when `C` is a trait, a category concept or `copy`;
   - `not` of any of these — the same fact in the other branch;
   - anything else — no facts.

   The condition can also ask about an associated type of a parameter, as in `is_same[T.item, int64]()`, and the facts are then about `T.item`. Where only one type is left, the parameter is that type: under `is_same[T.item, int64]()` a `T.item` can be returned as an `int64`, an `int64` can be stored in a `T.item`, and a `list[T.item]` is a `list[int64]`. Equality is a fact only for the builtin scalar types and `str`; `is_same[T, point]()` gives none (todo 380).

   Both branches of a type-dependent `static if` are checked, each under its own facts; the code after a branch that returns is checked under the negation. For a condition that does not mention a type parameter, the branch not taken is not type-checked ([31](../03-advanced/31-compile-time-execution.md)).

An instance is made by substitution: its types are the template's with the type arguments filled in, and only the decisions the template could not make without them — which impl an operator or method call on `T` dispatches to, which branch of a type-dependent `static if` is taken — are made per instance. The exception is a function that calls one which can only be [checked per instance](../01-core/04-functions.md#uses-that-imply-no-bound), when the call has no known type in the template: its body is checked for each instance.

### Bounds that the built-in types meet

The built-in types have standard impls of the indexing and iteration traits, so a written bound takes them.

| Type | Indexing | `into_iterator[E]`, with `E` |
|---|---|---|
| `array[T, n]`, `list[T]` | `index`, `index_ref`, `index_mut` and `index_set` at `usize`; `index` and `index_view_mut` at the three range types | `T` |
| `slice[T]` | `index` and `index_ref` at `usize`; `index` at the three range types | `T`, if `T` is `copy` |
| `slice_mut[T]` | as an array | `T`, if `T` is `copy` |
| `str` | `index` at `usize`, whose `output` is `byte`; `index` at the three range types, whose `output` is `str` | `char` |
| `option[T]` | none | `T` |
| a generator of `T` | none | `T`; it is an `iterator[T]` too |
| a range | none | the type of its bounds |
| an iterator, of the library or of a program | none | what it gives; `into_iter` gives the iterator itself |

- A range of an array, a `list` or a `slice[T]` reads as a `slice[T]`. Through a bound this is so for a `slice_mut[T]` as well, because `index` only borrows it. `xs[a..b]` written on a `slice_mut[T]` itself is a `slice_mut[T]`.
- A slice only lends its elements, so one of elements that are not `copy` does not meet `into_iterator`.
- A `&` of an iterator or a generator does not meet `into_iterator` or `iterator`, since taking a value changes it. A `&mut` of one does, and a loop over it takes the values that are left.
- A type parameter with the bound `I: iterator[E]` meets `into_iterator[E]`, as the types it stands for do ([The Iterator Protocol](../04-stdlib/algorithms/48-iterator-protocol.md#iterators-as-collections)). A `&I` or `&mut I` does not.

```cinder
def total[C](xs: C) -> int32 where C: into_iterator[int32]:
    var t = 0
    for x in xs:
        t += x
    t

total(xs[0..2])               # a slice
total(@some(3))
total((1..4).iter().map(x => x * 2))
```

## Implementation status

Implemented in `src/semantic/check.cpp`:

- Solving: `solve_call` is the one entry point for a generic call. Sources are added in the order above — arguments (`solve_from_argument_types`), bounds (`solve_from_bounds`), the expected type (`solve_from_expected_type`) — and all feed the one unifier (`match_params`, over `infer::match_pattern`). A solution is keyed by the parameter's identity (`param_subst`), never its spelling.
- Bounded generics: facts (`record_declared_facts`), bound-checked methods and operators (`check_bound_method_call`, `check_bound_arithmetic`), category bounds (`check_literal_as_param`, `check_cast_with_param`), `static if` narrowing (`narrowing_of`; `predicate_narrowing` for the predicates of `std.traits`, `as_known_here` for a parameter with one type left, `implements_subject_of` for `implements[T, C]()`, which gives the taken branch `T: C` for a trait, the category's types for a category concept, and `T: copy` for `copy` (a scoped fact like the others, recorded per arm in `static_if_arms` for the ownership check), and narrows nothing for another concept), call-site bound checks (`check_call_bounds`), instances by substitution (`substitute_instance`).
- Changing an element in place through a bound (`&mut xs[i]`, `xs[i] += v`): `infer_bound_index_mut`. Tests: `projections_test`, corpus 400.
- Arguments in brackets: `explicit_generic_callee`, read as types by `type_written_as` and `resolve_type_for_param` and as values by `explicit_value_argument`. The grid `brackets_test` covers each form of argument after each kind of name.
- Static dispatch through a type parameter: `type_param_slots_` holds the active per-instantiation binding used to resolve a qualified path whose base names a type parameter.

## See also

- [Traits](18-traits.md) — the bounds generic parameters are checked against.
- [Trait Objects](24-trait-objects.md) — the dynamic alternative when a type set is open rather than solved at compile time.
