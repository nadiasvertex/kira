# 48. The Iterator Protocol

**Status:** Implemented

Covers the core iterator traits (`iterator[T]`, `double_ended[T]`, `exact_size[T]`, `into_iterator[T]`, `from_iter[T]`), `collect`, and the three concrete iterator types `list[T]` provides, all from `src/std/iter.cn`.

## Traits

```cinder
pub trait iterator[T]:
    def next(mut self) -> option[T]
    def size_hint(self) -> usize:
        return 0
```

- `next(mut self) -> option[T]` — advances the iterator, moving it. Returns `@some(value)` if a value is available, `@none` when exhausted.
- `size_hint(self) -> usize` — a defaulted method (default `0`), not a separate trait. A lower bound on the number of elements remaining, used only to pre-size a collection in `collect`; an answer that is too small costs a reallocation and nothing else. Adapters that can refine it do (see [Lazy Adapters](49-lazy-adapters.md) for which).

```cinder
pub trait double_ended[T] requires iterator[T]:
    def next_back(mut self) -> option[T]
```

- `next_back(mut self) -> option[T]` — removes and returns the last value. This is what makes `rev`, `last`, and (a future) `rfind` linear rather than quadratic: a `rev` over a `double_ended` source draws from its end directly rather than buffering.

```cinder
pub trait exact_size[T] requires iterator[T]:
    def exact_len(self) -> usize
```

- `exact_len(self) -> usize` — the exact number of elements remaining. Named `exact_len` rather than `len`, deliberately: under UFCS a trait method named `len` would collide with the free `len` function every container already provides.

```cinder
pub trait into_iterator[T]:
    type iter: iterator[T]
    def into_iter(self: self) -> self.iter
```

- For types where iterating means handing back something *else*. An iterator has this trait without an impl ([Iterators as collections](#iterators-as-collections)). `for` does not require it: a type with a suitable `next` in an `extend` block can be looped over too.
- The type an impl sets as `iter` must implement `iterator[T]`. A `next` method in an `extend` block is not enough here, because generic code calls `next` through the trait.

`into_iter` takes `self` by value ([Receivers](../../02-intermediate/14-ownership-and-borrowing.md#receivers)), and an impl writes it `into_iter(self: self)` too. So `for x in v` over a type that only implements `into_iterator` moves `v`. The loop owns the iterator `into_iter` returns and drops it when the loop ends, which drops the elements it never yielded; the loop variable owns each element it is given. Writing the loop's iterable as an explicit borrow instead — `for x in &v` / `for x in &mut v` — dispatches to a UFCS free function named `iter` / `iter_mut` (the same constructors described below for `list[T]`) rather than `into_iter`, so `v` is not moved and is fully usable again once the loop ends. This route is tried before `into_iterator`, so a type offering both never has its `&`/`&mut` iteration silently consume the collection.

### Loops over a borrow

Through a reference (`for x in r` with `r: &list[T]`) there is no collection to consume. The loop calls `iter` and copies each element out of the `&T` it gives, so it is rejected unless `T` is `copy`.

- A type that only implements `into_iterator` cannot be looped over through a `&` or `&mut`: "cannot loop over a borrowed `bag`". Its `into_iter` would take the collection. A method `iter(self)` in an `extend` block makes the loop possible. A borrow of a `copy` collection is copied instead.
- An iterator cannot be looped over through a `&`, since `next` changes it. Through a `&mut` the loop takes the values that are left.
- Generic code follows the same rules: a borrow meets `into_iterator[E]` only when a loop over it can give an `E` ([Call sites](../../02-intermediate/19-generics-and-inference.md)). Only a method `iter`, or the library's function, counts there. A function `iter(b: &bag)` of the program serves the loops written where it can be seen, and a bound has to mean the same in every module. For the same reason the method `iter` counts only when it is declared in the module of its type and is `pub`, or the type itself is not `pub`, and only when the same is true of the `next` of the iterator it gives.
- A loop may call a method only where the code around it may. When the only way to loop over a type is an `iter`, `iter_mut`, `into_iter` or `next` that is private to another module, the error names that method.

### Loops that mean the same everywhere

A loop over a type means the same in every module. A method or a function is an error where it is declared when some loops would call it and others, in modules that cannot call it, would go another way:

```cinder
pub type pick: copy = { n: int32 }
impl into_iterator[int32] for pick:
    type iter = countdown
    def into_iter(self: self) -> countdown: countdown { n: self.n }
extend pick:
    def iter(self) -> countdown: countdown { n: 1 }   # error: a loop over `&pick` copies the `pick` elsewhere
```

- The rule is for the names a loop looks for: a method `iter`, `iter_mut`, `into_iter` or `next` in an `extend` block, and a function `iter` or `iter_mut` whose parameter is the borrowed collection.
- A method is called by every loop when it is declared in the module of its type and is `pub`, or the type itself is not `pub`. Any other one is called by some loops only: a private one, one in an `extend` block of another module, and a function, since these depend on what a module imports. An `iter` whose iterator has a `next` like that counts too.
- It is allowed when the type cannot be looped over in another way. A loop in a module that cannot call it is then an error, and never gives other values.
- To fix it, mark the method `pub` beside the type, or give it another name.

```cinder
pub trait from_iter[T]:
    static def from_iter[I](it: I) -> self where I: iterator[T]
```

- Implement this to make a type a valid target of `collect`. `it: I` is drained (moved) to build `self`.

## `collect`

```cinder
pub def collect[I, C](it: I) -> C:
    return C.from_iter(it)
```

A single free function, generic over both the source iterator type `I` and the target collection type `C`. `C` is resolved from the expected type at the call site (`let names: list[str] = words.collect()`) or supplied explicitly where no expected type exists (`words.collect[list[str]]()`).

`collect` is **inferred, not bounds-checked**: a `C` that is not a valid collection is still a compile-time error, but it surfaces indirectly, as a missing `from_iter` on `C` rather than a direct complaint about the `collect` call.

Currently `list[T]` is the only `from_iter` implementor in the standard library:

```cinder
impl[T] from_iter[T] for list[T]:
    static def from_iter[I](it: I) -> list[T] where I: iterator[T]:
        var out = []
        var cursor = it
        while let @some(x) = cursor.next():
            out.push(x)
        return out
```

## The three iteration families over `list[T]`

Each is a plain generic struct holding its source and a cursor:

```cinder
pub type list_iter[T]      = { src: &list[T],     at: usize, end: usize }  # yields &T
pub type list_iter_mut[T]  = { src: &mut list[T], at: usize, end: usize }  # yields &mut T
pub type list_into_iter[T] = { src: list[T],       at: usize, end: usize }  # yields T
```

Each carries *both* a front cursor (`at`) and a back cursor (`end`) rather than only `at` with the length read from the source: a `next_back` computed as `src[src.len() - 1]` would hand back the same element forever and never meet `next` in the middle. The two cursors close on each other; the iterator is exhausted once `at >= end`.

Constructors, chainable via UFCS as `xs.iter()` / `xs.iter_mut()` / `xs.into_iter()`:

```cinder
pub def iter[T](xs: &list[T]) -> list_iter[T]
pub def iter_mut[T](xs: &mut list[T]) -> list_iter_mut[T]
pub def into_iter[T](xs: list[T]) -> list_into_iter[T]
```

`iter` borrows, `iter_mut` borrows mutably (so elements can be mutated in place through the yielded `&mut T`), `into_iter` consumes the list and yields owned values. Elements the iterator has not yet yielded drop with it.

Trait coverage of each, exactly as implemented:

| Type | `iterator[T]` | `double_ended[T]` | `exact_size[T]` |
|---|---|---|---|
| `list_iter[T]` | yes (yields `&T`) | yes | yes |
| `list_iter_mut[T]` | yes (yields `&mut T`) | no | no |
| `list_into_iter[T]` | yes (yields `T`) | yes | yes |

`list_iter_mut[T]` implements only `iterator` — it does not currently implement `double_ended` or `exact_size`, unlike the other two families.

## Arrays

`array[T, n]` implements `into_iterator[T]`. `ys.into_iter()` takes the array and gives an `array_into_iter[T, n]`, which yields owned elements, is an `iterator`, a `double_ended` and an `exact_size`, and drops the elements it has not yielded when it is dropped. A `for` over an array uses it when the elements are not `copy`. A loop over an array of `copy` elements needs no iterator.

## Slices, `str`, `option` and generators

These implement `into_iterator` too, so that generic code can take them ([Bounds that the built-in types meet](../../02-intermediate/19-generics-and-inference.md#bounds-that-the-built-in-types-meet)).

| Type | `iter` | Yields |
|---|---|---|
| `slice[T]`, `slice_mut[T]`, with `T: copy` | `slice_into_iter[T]` | copies of the elements |
| `str` | `str_into_iter` | the characters |
| `option[T]` | `option_into_iter[T]` | the value, if there is one |
| a generator of `T` | the generator | its values |

A generator is an `iterator[T]` as well, so the [lazy adapters](49-lazy-adapters.md) take it: `numbers().map(x => x * 2)`.

A `for` over one of these types does not use its iterator. It goes through the value directly.

## Iterators as collections

A type that implements `iterator[E]` has `into_iterator[E]` too, unless it has an impl of its own. Its `into_iter` gives the iterator itself. A function with the bound `C: into_iterator[E]` therefore takes `xs.iter().values()`, and an iterator of the program, as well as `xs`. A `for` over such an iterator calls `next` directly.

```cinder
type countdown = { n: int32 }

impl iterator[int32] for countdown:
    def next(mut self) -> option[int32]:
        if self.n == 0:
            return @none
        self.n -= 1
        @some(self.n + 1)

def total[C](xs: C) -> int32 where C: into_iterator[int32]:
    var t = 0
    for x in xs:
        t += x
    t

def total_of[I](it: I) -> int32 where I: iterator[int32]: total(it)

total(countdown { n: 3 })      # 6
total_of(countdown { n: 3 })   # 6
```

- This is a rule of the language, not an impl in the library. One impl for every iterator would overlap every other impl of `into_iterator`, because bounds do not keep two impls apart ([Coherence](../../02-intermediate/21-coherence-and-orphan-rule.md#an-iterator-is-its-own-collection)).
- An impl of `into_iterator` for an iterator takes the place of the rule. A `for` over the iterator then calls its `into_iter`, as generic code does.
- Under the bound `I: iterator[E]`, `I.iter` is not known to be `I`, since the type may have an impl of its own.
- For the same reason a borrow of an `I`, `&I` or `&mut I`, does not meet `into_iterator[E]` in generic code, unless a bound like `where &mut I: into_iterator[E]` says so. A `&mut` of an iterator whose type is known does.

## Example

```cinder
for x in nums.iter():
    ...                       # x: &int32

let doubled: list[int32] = nums.iter().values().map(x => x * 2).collect()
```

## See also

- [Lazy Adapters](49-lazy-adapters.md) — adapters built as generic `iterator[T]` impls over these types.
- [Aggregation](50-aggregation.md) — the terminals that drain an `iterator[T]`.
- [`list[T]`](../collections/43-list.md) — the container these three families iterate over.
