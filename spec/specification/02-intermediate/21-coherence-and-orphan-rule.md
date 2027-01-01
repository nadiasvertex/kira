# 21. Coherence and the Orphan Rule

**Status:** Partial

The at-most-one-implementation guarantee, impls for every type, the orphan rule that keeps the guarantee enforceable across separately compiled packages, and the newtype workaround.

## Coherence

For any pair of a trait and a type, a program contains **at most one** implementation, and implementations may not overlap — no two can apply to the same concrete type. A specific `impl show for point` and a blanket `impl[T: show] show for list[T]` coexist because they never apply to the same type; two impls of `show` for `point` do not. The arguments of a trait are part of it, so `impl convert[int32] for point` and `impl convert[str] for point` do not overlap ([Traits With Parameters](18-traits.md#traits-with-parameters)).

Two impls of a trait overlap when some choice of their type parameters gives both the same target and the same trait arguments. The test is exact:

```cinder
impl[A] tr for own[A, int32]: ...
impl[A] tr for own[A, str]: ...        # no overlap: `int32` is not `str`

impl[A] tr2 for own[A, A]: ...
impl[A] tr2 for own[A, list[A]]: ...   # no overlap: no `A` is a `list[A]`

impl tr3 for buf[0]: ...
impl[n: usize] tr3 for buf[n + 1]: ... # no overlap: `n + 1` is not 0

impl[A] tr4 for own[A, int32]: ...
impl[B] tr4 for own[str, B]: ...       # error: both are for `own[str, int32]`
```

- An overlap is an error at the later impl, whether or not the program uses the type both are for. The order of the impls decides only where the error is.
- There is no specialization: a specific impl does not replace a general one.
- **Bounds play no part.** `impl[T: eq] tr for T` and `impl tr for point` overlap also when `point` is not `eq`. The type can be given the trait later, in a module that neither impl knows of, and an impl that is added must not turn two others into an error.
- An associated type in a target or an argument (`I.item`) may be any type.

This single-implementation guarantee is what lets `T: show` mean one unambiguous thing, and the standard library depends on it: `map[K, V]` relies on there being one canonical `hash` and `ord` for `K`, or two modules could corrupt the same map by hashing its keys differently.

## Impls for Every Type

The target of an impl may be a type parameter. Such a *blanket impl* gives the trait to every type that meets its bounds:

```cinder
trait described:
    def describe(self) -> str

impl[T: named] described for T:
    def describe(self) -> str: self.name()

point.describe()               # if `point` is `named`
def f[U: named](x: &U) -> str: x.describe()
```

- A type that does not meet the bounds does not have the trait. A call on it is an error that names the bound.
- In generic code a type parameter has the trait when its own bounds meet the impl's. With no bounds on the impl, every type parameter has it.
- Because impls may not overlap, a blanket impl is the only impl of its trait, at its trait arguments. `impl[T] conv[int32] for T` and `impl[T] conv[str] for T` are two.
- The target may also be an application of a parameter: `impl[F[_], A] tr for F[A]` is for every type made with one type argument, such as `list[int32]`.
- A lent `self` is a `&T` for every type, also for a scalar.
- When the bounds of a blanket impl need the impl itself, the type does not have the trait. With only `impl[T: b] a for T` and `impl[T: a] b for T`, no type has `a` or `b`. The same holds for bounds that go on for ever, as in `impl[T] a for T where list[T]: a`.

A blanket impl's method is the last one a call by name finds. A bound of the type parameter, a method of the type's own, an impl that names the type, and an `extend` block that names it all come first. Two blanket impls of different traits with a method of one name make the call ambiguous ([Methods of the Same Name in Two Traits](18-traits.md#methods-of-the-same-name-in-two-traits)). A call that names the trait reaches the method in every case.

A loop follows the same order: a type that implements `iterator` is looped over by that impl, whatever `into_iter` an impl for every type gives it.

## An Iterator Is Its Own Collection

A type that implements `iterator[E]` also implements `into_iterator[E]`, with itself as `iter`, unless the program has an impl of `into_iterator` for it ([Iterators as collections](../04-stdlib/algorithms/48-iterator-protocol.md#iterators-as-collections)). No blanket impl can say this, since it would overlap the impl of every collection. The compiler adds one impl for each impl of `iterator`:

- An impl of `into_iterator` that overlaps the one the compiler would add takes its place. That is not an overlap error, and the order of the two does not matter.
- Such an impl has to be for everything the impl of `iterator` is for. `impl into_iterator[int32] for own[int32]` beside `impl[T] iterator[T] for own[T]` is an error, because generic code relies on every `own[T]` being a collection.
- The elements are part of the trait. A type that is an `iterator[int32]` and has an impl of `into_iterator[str]` is a collection of both. A `for` over it uses the impl that was written.
- The added `into_iter` comes after everything else in a call by name: a field, a method or a function of that name is found first.

## Values in the First Line

The first line of an `impl` or an `extend` may hold a value that has to be computed, as any other type may:

```cinder
def lanes() -> usize: 4

extend array[float32, lanes()]:
    def sum(self) -> float32: self[0] + self[1] + self[2] + self[3]
```

The blocks whose first line needs nothing computed are added first. The values in the others are then computed, and those blocks are added together. The order of declarations makes no difference:

- The code that computes such a value sees every block of the first group, and every impl that a `deriving` clause or a splice makes.
- It cannot use a block of the second group. Code that needs one, or that might need one because its value is not known yet, is an error. This holds for a method call, a bound, `implements[T, C]()` and an impl of `drop`. The message names the block and the line whose value was being computed.

## Overriding a Call in the Standard Library

Names in the standard library are looked up by the same rules as names in a program. A method the program gives a type, in an impl of a trait of its own, is found by the library's calls too, and can take the place of the function the library meant:

```cinder
trait greedy:
    def twice(self) -> str

impl[T] greedy for T:
    def twice(self) -> str: ""
```

If a library module calls a free function `twice` with a dot, as `x.twice()`, the call now reaches this method.

A method of an `extend` block has no such effect. It is visible only where its module is imported ([Extension Methods](22-extension-methods.md)), and the library does not import the program.

- When the library no longer compiles, the error is reported at the program's impl. It says which call of the library changed, and what is wrong there.
- When the method fits, the program compiles and the library uses it. Nothing is reported.
- A call of the library is not affected when it names a trait, goes through a bound of a type parameter, or is an operator. These name the trait they mean. `==` and `<` on `str` always use the library's own comparison.

A name that the standard library does not use has no such effect. An impl for every type reaches the most calls, although its method comes last.

## The Orphan Rule

To keep the guarantee enforceable across separately compiled packages, an `impl` is allowed only where you own one of the two sides: **`impl Trait for Type` is allowed only if the trait or the type is defined in your package**. The standard library is one package, and the program is another. Because every impl is anchored to a package that owns one side, two packages can never implement the same trait for the same type, so a conflict can only arise inside one package, where the compiler sees it. `deriving` is always allowed — it implements a trait for your own type.

- The type is the one the impl is written for, without its arguments. `impl show for option[point]` is an error in a program, since `option` is not its type.
- A type of the language (`int32`, `str`, a tuple, an array) belongs to the standard library.
- A type alias is another name for the same type, so `type meters = int32` does not make a type to implement `show` for. A refined type, a struct or a sum type does.
- The arguments of the trait do not count. `impl from[my_error] for str` is an error in a program.

A type parameter is nobody's type, so a blanket impl is allowed only in the package that defines the trait. `impl[T] show for T` is an error outside the standard library.

## Newtype Workaround

When you need a trait you don't own on a type you don't own, wrap the type:

```cinder
type my_id = { inner: foreign_id }     # a newtype you own
impl show for my_id:                    # allowed — my_id is yours
    def show(self) -> str: self.inner.show()
```

## Implementation status

Coherence and blanket impls are implemented (`checker::record_impl_coherence`, `checker::impl_headers_overlap`). Corpus programs `450_impl_for_every_type` and `451_impls_apart_in_one_argument` cover them. Computed values in the first line are implemented (`checker::read_late_headers`), and corpus program `625_headers_that_call_functions` and diagnostics `058` cover them.

- The impls that make each iterator its own collection are added by `checker::settle_own_collections` (`src/semantic/check_own_collections.cpp`). Corpus program `636_iterators_are_collections` and diagnostics `065` cover them.
- The orphan rule is checked for every impl (`checker::report_orphan_impl`). All modules of a program count as one package, since the compiler does not read a dependency's package yet.
- An error in the standard library that a program's method leads to is reported at the program's block (`checker::note_program_override`, `src/semantic/program_override.h`).
- A blanket impl of a higher-kinded trait (`impl[M[_]] tr for M`) is not built, and the checker reports it as not supported yet (todo 323).

## See also

- [Traits](18-traits.md) — trait/`impl` mechanics.
- [Extension Methods](22-extension-methods.md) — the unrestricted counterpart for adding methods without claiming conformance.
