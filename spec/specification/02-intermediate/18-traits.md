# 18. Traits

**Status:** Implemented

Trait definition and `impl`, default methods, `requires` trait dependencies, and `deriving`.

## Defining and Implementing a Trait

A trait defines a set of capabilities a type can have — "this function works for any type that supports X."

```cinder
trait show:
    def show(self) -> str

type point = { x: float64, y: float64 }

impl show for point:
    def show(self) -> str:
        "({self.x}, {self.y})"
```

Any function accepting `T: show` can call `.show()` on a value of type `T`.

An `impl` always names both a trait and a type. `impl point:` and `impl show:` are errors. Methods that belong to no trait go in an `extend point:` block ([Extension Methods](22-extension-methods.md)). The type is never a reference: `impl show for &point:` is an error, since the methods of `point` can be called through a `&point` already.

Traits can provide default implementations, overridable per `impl`:

```cinder
trait greet:
    def name(self) -> str

    def greeting(self) -> str:           # default — may be overridden
        "Hello, {self.name()}!"
```

A default is a method of each type whose impl does not override it, as if the impl had written it. It may have type and compile-time parameters of its own, parameters without a type, an inferred result, and no `self`:

```cinder
trait sized:
    def size(self) -> int32
    def beside[U](self, u: U) -> (int32, U): (self.size(), u)
    def tag(self, u): (u, self.size())
    def default_size() -> int32: 1
```

A method without `self` can be called on the type (`point.default_size()`, `T.default_size()`) or on a value of it (`p.default_size()`, and `self.default_size()` in a default). The value is no argument of the method; it says which type is meant. This holds for a value of a known type and of a type parameter. In a method that has no `self` parameter, `self` names the type and no value: `self.default_size()` calls the method of the type, and reading `self` or `self.v` is an error.

The value is still evaluated, once and before the arguments. In `make().default_size()`, `make` runs, and what it returns is dropped before the arguments are evaluated. A place, such as `p` or `xs[i]`, is read and not moved, so `p` must still hold its value and may not be mutably borrowed at that point.

### Bounds on `self`

A method of a trait can ask more of the type than the trait does, with a `where` bound on `self`, `&self`, `&mut self` or `self.item`:

```cinder
trait sums:
    def id(self) -> int32
    def sum(self) -> int32 where &self: into_iterator[int32]:
        var t = 0
        for x in self:
            t += x
        return t
```

- The default body can use what the bound says.
- Each call is checked. `x.sum()` is an error when a borrow of the type of `x` cannot be looped over, and in generic code when nothing says so of its type parameter (`where &T: into_iterator[int32]`).
- A type that does not meet the bound can still implement the trait. It has the trait's other methods, and the default body of this one is not compiled for it.
- A bound on `self` in a method of an `extend` block is checked at each call in the same way.

## Associated Types

A trait can declare a type that each `impl` chooses. Inside the trait and its impls it is written `self.item`:

```cinder
trait source:
    type item
    def get(self) -> self.item

type nums = { n: int64 }

impl source for nums:
    type item = int64
    def get(self) -> int64: self.n
```

In generic code, `T.item` is the associated type of the type parameter `T`. A bound on `T` must name a trait that declares it. `T.item` can be written wherever a type can, and it can have bounds of its own in a `where` clause:

```cinder
def first[T: source](x: &T) -> T.item: x.get()

def doubled[T: source](x: &T) -> T.item where T.item: add + copy:
    let v = x.get()
    return v + v

type held[S: source] = { v: S.item }
```

- Inside the generic, `T.item` is a type about which only its bounds are known. It is equal to no other type, `U.item` included. At each call it is the type that the impl for `T` sets.
- `T.item.make(1)` calls a method of `T.item` that has no receiver, as `T.make(1)` does for `T`. A bound on `T.item` must promise it. In a trait or an impl, `self.item.make(1)` does so for `self`. A field of `self` called `item` is what the name means in an impl's own method, and never in a trait's default body.
- `T.item.item` is the associated type of `T.item`, which then needs a bound that declares it (`where T.item: source`, or a bound in the trait).
- When no bound on `T` declares `item`, or two bounds do, `T.item` is an error.
- A default (`type output = self`) is what a bound on the trait fixes the type to, so `T.output` under `T: add` is `T` ([Operator Overloading](20-operator-overloading.md)).
- A `T.item` returned by a method called through a bound is taken to borrow from the arguments that are references, the receiver included, because an impl may choose a view, such as `type item = slice[int64]`. So it cannot outlive a receiver the function owns. Take the receiver as `&T`, or bound the type by a category (`where T.item: integer`), which no view meets.

### Bounds on an associated type

A trait can say what its associated type must meet. Generic code can then use a `T.size` in that way with no `where` clause of its own:

```cinder
trait measured:
    type size: integer
    def size(self) -> self.size

impl measured for nums:
    type size = int64
    def size(self) -> int64: self.n

def next_size[T: measured](x: &T) -> T.size: x.size() + 1
```

- The bound is written as a type parameter's is: traits, concepts and `copy`, joined by `+`. It can name the trait's parameters and `self`'s associated types: `into_iterator[T]` declares `type iter: iterator[T]`.
- Each impl is checked against the bound, and a type that does not meet it is an error where the impl sets it.
- A default is written after the bound (`type size: integer = int64`). A bound on the trait fixes the type to its default, so generic code knows the type itself.
- The bound can name the trait it is written in: with `type next: step` in `trait step`, `T.next.next` is a `step` as well.

## `requires` — Trait Dependencies

A trait can require that implementing types also implement other traits:

```cinder
trait ord requires eq:
    def cmp(self, other: &self) -> ordering
```

Any type implementing `ord` must first implement `eq`. Given a bound `T: ord`, `eq` methods on `T` are callable without adding `T: eq` — `ord` implies it.

A trait can also require `copy`. Only a type that is `copy` may then implement the trait, and a bound on the trait promises `copy` as well: `T: small` lets a function use a `T` twice, and so does `self` in the trait's default bodies.

```cinder
trait small requires copy:
    def size(self) -> int32

impl small for int32:
    def size(self) -> int32: self

impl small for list[int32]:          # error: `list[int32]` is not `copy`
    def size(self) -> int32: 0

def twice[T: small](x: T) -> (T, T): (x, x)
```

`requires` takes traits and `copy`. Another concept in it, such as `integer`, is an error.

## Traits With Parameters

A type may implement a trait with parameters several times, with different arguments. Each is an impl of its own:

```cinder
trait convert[T]:
    def convert(self) -> T

impl convert[int32] for gauge:
    def convert(self) -> int32: self.n

impl convert[str] for gauge:
    def convert(self) -> str: "gauge"
```

A bound names one of them, so `X: convert[str]` is met by the second impl. In a direct call the arguments and the type wanted decide:

```cinder
let a: int32 = g.convert()    # the first
let b = g.convert()           # error: `convert` is ambiguous on `gauge`
let c = convert[str].convert(g)  # the second, by naming the trait
```

An impl that takes an argument's own type comes before one that needs the argument converted: a `string` also passes as a `str`, and goes to the `string` impl when there is one. An argument that is a number literal means an `int32` when one of the impls takes one. The order of the impls in the source has no effect. `?` finds the `from` impl of its error type, and `v[i]` the `index` impl of its key, by the same rule. In a default method, a method of the same trait called on `self` is the one of the impl the default was copied for.

## Methods of the Same Name in Two Traits

A type may implement two traits that each have a method of one name. A call of the method on a value of the type, or on the type itself for a method without `self`, could then mean either, and is an error that names both traits. It makes no difference which trait is declared first, or whether an impl writes its method or takes the default.

```cinder
trait shape:
    def describe(self) -> str
trait product:
    def describe(self) -> str

impl shape for crate: ...
impl product for crate: ...

c.describe()                  # error: `describe` is ambiguous on `crate`

def describe_shape[T: shape](x: &T) -> str: x.describe()

describe_shape(&c)            # `shape`'s
```

Naming the trait says which is meant: `shape.describe(c)` ([Naming the Trait in a Call](#naming-the-trait-in-a-call)). Code that knows the value only by a bound is not ambiguous either: the call is the bound's trait's. A trait's default body also knows only what its trait says. A call on `self` there is the trait's own method, or that of a trait it `requires`, and a call on an associated type is a method of the item's bound.

A method that an `extend` block adds is not in question here: a trait's method comes before it ([Extension Methods](22-extension-methods.md)). Nor is one from an impl for every type when an impl names the type: that one comes first ([Impls for Every Type](21-coherence-and-orphan-rule.md#impls-for-every-type)).

The standard library's impls of the indexing and iteration traits for the built-in types are there for bounds. In a call by name, such as `s.into_iter()` on a `str`, their methods come last: after every other method, and after a free function that takes the receiver. So a program's own trait can have an `into_iter` for `str`.

## Naming the Trait in a Call

A call may name the trait of the method, with the receiver as the first argument:

```cinder
shape.describe(c)             # `c.describe()`, by `shape`
product.describe(c)           # `c.describe()`, by `product`
shape.scale(c, 3)             # `c.scale(3)`
convert[str].convert(g)       # the impl of `convert[str]`
```

- The call is the one `c.describe()` makes, with only the methods of that trait looked at. The receiver is lent, changed or taken as the method declares, so it is written without `&` or `&mut`; a reference works too. `deref` and conversions apply as in the other form.
- The arguments of the trait go on the trait. They may be left out when the call says which impl is meant.
- The trait is any trait the file can name: by its own name, by a path (`lib.shape.describe(c)`), or by the name an import gives it.
- The method is one the trait declares, or one of a trait it `requires`, directly or through another. `ord.eq(a, b)` is the `eq` of `eq`, and needs values that are `ord`. The trait's own method comes first. When two of the required traits have a method of the name, the call is an error, and names one of them instead.
- With arguments, a required trait's method is the one the named trait requires. After `trait scaled[A] requires convert[A]`, `scaled.convert(x)` on a type with only `impl scaled[str]` is the `convert` of `convert[str]`.
- In generic code the type parameter needs a bound that promises the trait.
- `drop.drop(x)` is an error, as `x.drop()` is.

A method without `self` has no receiver to say whose it is. Its arguments say it, or else the type wanted of the result:

```cinder
trait shape:
    def make() -> self
    def join(a: &self, b: &self) -> self

let s: square = shape.make()
let t = shape.join(s, s)
let u = shape.make()          # error: cannot tell which `shape` is meant
```

When neither the arguments nor the result mention the type, the method is called on the type: `square.make()`.

If the trait's name has a second meaning in the file, such as a function or a `static`, the call is an error ([Dotted Names](../01-core/12-modules-and-imports.md#dotted-names)).

## Which Trait a Name Means

A trait's method also states how it takes its receiver: `self`, `mut self`, or `self: self` to take ownership ([Receivers](14-ownership-and-borrowing.md#receivers)). An impl's method must take it the same way; an impl writes `self: self` or names its own type, `self: point`. A default body of a method that takes `self: self` owns the value, and may pass it to the trait's other consuming methods.

A trait is its declaration, not its name. A module may declare a trait called `eq` or `drop`; it has no effect on `==` or on when a value is dropped, which use the traits of `std.traits`. A `deriving` clause always means the standard trait.

## Deriving Common Traits

Common trait implementations can be generated automatically:

```cinder
type color = @red | @green | @blue
    deriving eq, ord, show, hash

type point = { x: float64, y: float64 }
    deriving eq, show
```

`deriving` generates the implementation the same way it would be written by hand. Specific methods may be overridden while the rest stay derived.

## `deref`

`deref` lets a handle type expose the members of the value it refers to:

```cinder
trait deref:
    type target
    def deref(self) -> &target
```

- Field access and method calls first look for the member on the receiver's own type. If none is found and the receiver type implements `deref`, lookup is retried on `target`.
- A member on the receiver wins over a member of the same name on `target`.
- Lookup through `deref` happens only once the receiver type is fully known. It is never used to guess the type of a receiver that is still being inferred.
- `deref` returns a shared reference, so a member reached through it is read-only, unless the handle also implements `deref_mut` (below). A `mut self` method on `target` cannot be called through `deref` alone.
- The reference returned by `deref()` borrows the receiver and cannot outlive it.
- `*h` on a value whose type implements `deref` reads the target: it means `*h.deref()`. A non-`copy` target cannot be moved out of it. `&*h` borrows the target for as long as `h` lives.
- `*` on any other value that is not a reference or raw pointer is an error.

### `deref_mut`

A handle that gives exclusive access to its value, such as a lock guard, also implements `deref_mut`:

```cinder
trait deref_mut requires deref:
    def deref_mut(mut self) -> &mut target
```

- A place written through such a handle is reached through `deref_mut()`: `*h = v`, `*h += 1`, `h.x = v` for a field `x` of the target, `&mut *h`, and a `mut self` method on the target (`h.push(1)`). Each borrows `h` mutably, so `h` must be writable (`var h`).
- On a handle without `deref_mut` these are errors. `shared[T]` has none: every other handle to the same value would see the change.

## `clone`

`clone` produces a second owner of a value from a reference to the first:

```cinder
trait clone:
    def clone(self) -> Self
```

`clone` is declared in `std.traits` and is in the prelude (see [The Prelude](../04-stdlib/42-prelude.md)). `copy` types do not receive automatic `clone` implementations. `shared[T]` is the first type intended to implement it (see [Shared Ownership and Drop](17-shared-ownership-and-drop.md)).

## Implementation status

`deref` and `clone` are implemented. Both are declared in `src/std/traits.cn`. The checker retries field access, dotted paths, and method calls through `deref` when the receiver's own type lacks the member, records the steps it took (in the checker's place record for the receiver), and lowering inserts the `deref()` calls. The `*` operator on a handle records the same single step for its operand. `deref_mut` is declared there too, and `mutex_guard` and `write_guard` implement it. A place written through a handle that implements it, and the receiver of a `mut self` method called through it, records a `deref_mut` step instead (in the same place record, per segment for a dotted path), and lowering calls `deref_mut()`. In a generic body each instance resolves its own `deref_mut` step. Writing through a handle without it (assignment, `&mut`), and a `mut self` method called through `deref`, is rejected with a dedicated diagnostic, and the ownership checker treats a member reached through `deref` as borrowed from the handle, so it cannot be moved out or outlive the handle. Only struct, sum, and opaque handle types are looked through, and a receiver whose type is still being inferred is never looked through. `shared[T]` implements `deref` (see [Shared Ownership and Drop](17-shared-ownership-and-drop.md)).

Calls that name the trait are implemented in `checker::infer_trait_call` (`src/semantic/check_trait_calls.cpp`). Corpus programs `434_trait_named_in_call`, `435_trait_named_over_other_types` and `452_trait_prefix_reaches_required` cover them, with cells in the grids `receivers_test` and `names_test`. The grid `brackets_test` covers the arguments of the trait.

Associated types of type parameters are implemented (`checker::resolve_projection`, `checker::project`). Test grid `projections_test` and corpus `390_associated_type_of_a_parameter` cover them.

Trait declarations, `impl`, default methods, `requires` (`requires copy` is `checker::requires_copy`, `src/testdata/codegen_stress/605_traits_that_require_copy.cn`; a trait is checked as `trait_decl::requires_bound` in `src/semantic/check.cpp`, which both validates that an implementing type satisfies the required trait and lets bound code use the required trait's methods without a separate bound), and `deriving` (validated against unknown derive names, e.g. `test_reports_unknown_deriving` in `src/semantic/check_test.cpp`) are all implemented and exercised by the semantic test suite.

`deriving` produces a real, runnable method body — not merely a type-check-only rule — for `show`, `eq`, `debug`, and `ord`, on a concrete (non-generic), struct-shaped type. `checker::resolve_deriving_traits` splices in the corresponding `derive_<trait>[T]()` from `std.derive` (`src/std/deriving.cn`), which reflects over the type's own field list at compile time; the derived `ord` is a lexicographic, declaration-order, field-by-field comparison. Two gaps remain:

- `hash` still has no real derivation — no builtin scalar implements `.hash()` and there is no hash-combining primitive to fold field hashes with — so `deriving hash` types the call and does not lower.
- A generic type or a sum-shaped type falls back to the same type-check-only path for *every* derived trait, because the derivation is written against `T.fields()`. `deriving` on such a type still records the conformance, but calling the derived method fails at lowering.

## See also

- [Generics and Inference](19-generics-and-inference.md) — bounds (`[T: show]`) built on traits.
- [Coherence and the Orphan Rule](21-coherence-and-orphan-rule.md) — the at-most-one-impl guarantee `T: show` relies on.
- [Extension Methods](22-extension-methods.md) — adding methods without claiming trait conformance.
- [Trait Objects](24-trait-objects.md) — `unique[trait]`, the dynamic counterpart to a generic bound.
