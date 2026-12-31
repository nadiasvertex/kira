# 22. Extension Methods

**Status:** Implemented

`extend` blocks, how they differ from `impl`, and method resolution priority.

## `extend`

Adding a *method* to a type is different from making it implement a trait, and it is not restricted. An `extend` block adds methods to any type — including one you do not own — without claiming any conformance:

```cinder
extend str:
    def is_palindrome(self) -> bool:
        self == self.reversed()

"racecar".is_palindrome()      # true
```

## Rules

- An `extend` method is not an `impl`: it does not make the type satisfy any trait, so generic code bounded by `T: some_trait` still requires a real `impl`.
- Because it makes no global claim, `extend` needs neither coherence nor the orphan rule — foreign types may be extended freely.
- Extensions are visible only in the module that declares them, in the modules inside it, and where their module is `use`d.
- An `extend` block in the module that declares its type needs no `use`: code that gets a `point` from another function calls the methods that the module of `point` declares in `extend point`. Its `pub` rules are unchanged.
- Any `use` of the module will do: `use lib`, `use lib.parse`, `use lib.{ point }` or `use lib.*`. A `use` inside a function makes the methods visible in its block only. As for names, a `use` serves the module it is in and the modules inside that one. A `use` of a module also makes visible the extensions of the modules it re-exports with `pub use`.
- The prelude uses `std.iter`, `std.list`, `std.option`, `std.result`, `std.shared` and `std.string`, so the methods those modules give need no `use`. A file with `no_prelude` writes the `use` itself.
- The code of a function sees the extensions of the place where it is written, not of its caller. A generic function, and the standard library, never call a method that only a caller's module sees.
- The target is a type, or a generic type with parameters (`extend[T] list[T]`). A block for every type, `extend[T] T:`, is an error. To give every type a method, declare a trait and implement it for every type ([Impls for Every Type](21-coherence-and-orphan-rule.md#impls-for-every-type)).
- The target is not a reference. `extend &point:` is an error, and so is `impl show for &point:`. A method of `point` that takes `self` or `mut self` borrows its receiver, so it can be called on a `&point` as well.
- The `extend` blocks of one module may not give a type two methods of one name.
- A generic block's bounds hold for every call of its methods. With `extend[T: copy] bag[T]:`, each call of one of its methods solves `T` from the receiver (`b.get()`) or the target (`bag.make(v)`) and checks `T: copy` at that call; `bag { v: [1, 2] }.get()` is rejected because `list[int32]` is not `copy`. In a generic function, a receiver of type `bag[U]` needs `U: copy` written on that function. An `impl` block's inline bounds and `where` clause are checked the same way for its methods.
- A call like `s.is_palindrome()` compiles to a direct static call, never a virtual one.
- Resolution priority: methods from an impl take priority; extensions fill in only when no such method matches. A method from an impl for every type (`impl[T] tr for T`) comes after both.
- Between extensions with a method of one name, that of the module itself comes first, then those of the modules around it from the inside out, then that of a module it uses or of the type's own module, then that of the prelude. In one of these groups a block for one instance of a type (`extend box[int32]`) comes before one for all of them. Two blocks that are still equal make the call ambiguous, which is an error at the call. Importing only one of the modules resolves it.
- **The target may hold a computed value**, as in `extend array[int32, n()]`. See [Coherence](21-coherence-and-orphan-rule.md#values-in-the-first-line).

Use `impl` to say a type *is* something (coherent, orphan-restricted); use `extend` to *add convenience* to a type (unrestricted, import-scoped).

## Implementation status

Implemented in `method_resolver` (`src/semantic/method_resolution.h`): the impls of a type are looked at first, and its `extend` blocks only when they have no answer. `str`'s `contains`, `starts_with`, `split`, and similar are `extend str` methods in `std.string` found this way.

- `checker::extension_distance` says whether, and how near, the code being checked sees the blocks of a module. The modules it uses are in `checker::used_modules`.
- An unknown method that a module gives without being imported is reported with the `use` to write (`checker::hidden_extension_help`), and an ambiguous one by `checker::report_rival_extension`.
- Corpus programs: `492_extensions_by_import.cn` and `493_extension_beside_its_type.cn`.

## See also

- [Traits](18-traits.md) — the `impl` mechanism `extend` is deliberately not.
- [Coherence and the Orphan Rule](21-coherence-and-orphan-rule.md) — the restriction `extend` sidesteps.
