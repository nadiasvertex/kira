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

The code of another package does not see these methods in calls by name. A program that gives every type a `next` does not change the loops of the standard library.

## The Orphan Rule

To keep the guarantee enforceable across separately compiled packages, an `impl` is allowed only where you own one of the two sides: **`impl Trait for Type` is allowed only if the trait or the type is defined in your package**. Because every impl is anchored to a package that owns one side, two packages can never implement the same trait for the same type, so a conflict can only arise inside one package, where the compiler sees it. `deriving` is always allowed — it implements a trait for your own type.

A type parameter is nobody's type, so a blanket impl is allowed only in the package that defines the trait. `impl[T] show for T` is an error outside the standard library.

## Newtype Workaround

When you need a trait you don't own on a type you don't own, wrap the type:

```cinder
type my_id = { inner: foreign_id }     # a newtype you own
impl show for my_id:                    # allowed — my_id is yours
    def show(self) -> str: self.inner.show()
```

## Implementation status

Coherence and blanket impls are implemented (`checker::record_impl_coherence`, `checker::impl_headers_overlap`). Corpus programs `450_impl_for_every_type` and `451_impls_apart_in_one_argument` cover them.

- The orphan rule is checked for blanket impls only, with the standard library as one package and the program as another (`checker::report_foreign_blanket_impl`). `impl show for list[int32]` outside the standard library is accepted (todo 320).
- `extend[T] T:` and a blanket impl of a higher-kinded trait (`impl[M[_]] tr for M`) are not built, and the checker reports them as not supported yet (todos 322 and 323).

## See also

- [Traits](18-traits.md) — trait/`impl` mechanics.
- [Extension Methods](22-extension-methods.md) — the unrestricted counterpart for adding methods without claiming conformance.
