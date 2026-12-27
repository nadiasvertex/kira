# 12. Modules and Imports

**Status:** Implemented — see Implementation status

Covers `use`, visibility, and re-exporting with `pub use`. This is the basic module chapter; module-spanning-files and project structure are covered in the Intermediate module-system chapter.

## `use`

`use_decl`, `use_path`, `use_selector` in `spec/cinder-grammar.ebnf`.

```cinder
use my_app.geometry.point
use my_app.geometry.{ point, shape }   # multiple at once
use my_app.geometry.point as pt        # rename
use my_app as app                      # rename a root module
```

A `use` is for the module it is written in and the modules inside that one. A `use` in a submodule brings nothing into the rest of the file, and a `use` at the top of a file also serves the submodules in that file.

A `use_selector` may also be `*` for a wildcard import of everything a module exports: its declarations, its submodules, and what it re-exports. A name the importing module declares comes before one from a wildcard.

The path of a `use` starts at a root module, at `std`, or with `super`, which is the module around the one the `use` is in. `super` may be repeated: in `my_app.shapes.round`, `use super.super.point` is `use my_app.point`. A `use` that names nothing is an error, also when no module has the name its path starts with. A module may import a module declared in it (`module lib`, then `use my_app.lib`), which gives the name no second meaning.

### `use` inside a function

A `use` may also be a statement in a function. Its names are in scope from there to the end of the block it is in, and nowhere else.

```cinder
def smallest(xs: &mut list[int32]) -> int32:
    use std.algo.sort
    sort(&mut xs[0..xs.len()])
    return xs[0]
```

It takes the same forms as a `use` at the top of a file, with two exceptions. It has no visibility, since nothing outside the block sees its names, and it cannot give a parameterized module its arguments ([Modules as Compile-Time Values](../03-advanced/36-modules-as-compile-time-values.md)), since that makes a module.

A name it brings in may not have another meaning at that point: a variable or type parameter of the function, a declaration of the module, or an import of something else. The error suggests `as`. Importing the same thing again is allowed, and a later `let` may reuse the name. A name of the prelude or of a wildcard import may be replaced, as at the top of a file.

`use` is the only declaration that may be inside a function. A `def`, `type`, `trait`, `concept`, `signature`, `impl`, `extend`, `module` or `static let` there is an error. A small function that only one function needs can be a lambda bound to a name.

## Repeated names

A name has one declaration where a use of it could not choose between two. A second one is an error, at the later declaration, with a note at the first. This holds for:

- the functions and `static` bindings of a module, over all of its files, also when the parameters of two functions differ. Two `file def`s in different files are the exception: each file sees only its own, so they may have the same name. A `file def` beside a function of another file that is not a `file def` is an error, since its own file sees both;
- the types, traits, concepts, signatures and submodules of a module, over all of its files;
- the functions, and the associated types, of one `impl`, `extend`, `trait` or `signature` block;
- the methods that the `extend` blocks of one module give a type. Blocks for two different instances of a generic type, like `extend r[int32]` and `extend r[str]`, may repeat a name, and so may the blocks of two modules ([Extension Methods](../02-intermediate/22-extension-methods.md));
- the type parameters of one list.

A function or a `static` may have the name of a type, as `std.traits.type_category` does.

A declaration of a module may not have the name of something that a `use` of the same module brings in by name. The error is at the `use`, and suggests another name for the import:

```cinder
use lib.parse                      # error: `parse` names both an import and a function

def parse(x: str) -> int32: ...

use lib.parse as lib_parse         # accepted
```

As above, a value and a type may share the name. A name from a wildcard import gives way to the declaration, and so does one from a `use` around a submodule to a declaration of the submodule. Importing the module's own declaration is allowed.

Two `use`s of one module may not bring in different things under one name, also when one is a type and the other a value. The error is at the later one:

```cinder
use a.f
use b.f                            # error: `f` names two imports

use a.f as af                      # accepted
use b.f as bf
```

Importing the same thing twice is allowed, by any path that leads to it. A name from a wildcard import gives way to one that a `use` names, and so does one from a `use` around a submodule to a `use` in the submodule.

These rules also hold in the body of a [parameterized module](../03-advanced/36-modules-as-compile-time-values.md). An import there may not have the name of one of the module's parameters either. An instance, `use wrap[one] as w`, is an import of a module named `w`, and two different instances may not have one name.

## Visibility

The keyword set is `pub` / `module` / `file` (`ast::visibility` in `src/parser/ast.h`; `spec/cinder-grammar.ebnf`'s `visibility` production):

```
pub     visible to any importer, anywhere
module  visible anywhere within the current module (declaring module and
        its descendants) — this is the default when no visibility modifier
        is written
file    visible only within the immediately enclosing file
```

`token_to_visibility` maps an absent modifier to `visibility::def`, which `module_index.cpp`'s `visibility_name` reports as `"module"` — confirming `module` is the true default, not a separate case from writing `module` explicitly.

`module` visibility reuses the same keyword spelling as the `module` keyword that introduces a submodule declaration (`sub_module_decl = [visibility] "module" IDENT ...`). The parser resolves the two uses with one token of lookahead: a `module` token immediately followed by an identifier is always the submodule-declaration keyword itself (a bare identifier never starts a declaration on its own), so `module module inner:` declares a submodule named `inner` with explicit `module` visibility, while a plain `module inner:` declares it with the (identical) default visibility.

```cinder
module my_app.geometry

pub type point = { pub x: float64, pub y: float64 }

pub def distance(a: point, b: point) -> float64:
    let dx = a.x - b.x
    let dy = a.y - b.y
    sqrt(dx*dx + dy*dy)

file def scratch_helper() -> float64:    # file-private
    ...
```

### Function and field visibility

The modifiers apply to calls: a function or an `extend` method without `pub` can be called only from the module that declares it and that module's descendants, and a `file` one only from its file. A trait's methods are as visible as the trait. An `intrinsic def` without `pub` is visible to its root module and every descendant, so the whole standard library shares the runtime intrinsics of `std.intrinsics` and code outside `std` cannot call them; a module that needs one directly declares it with its own `intrinsic def`. This is what keeps a `machine` helper that trusts its caller (a sort's unchecked `swap_elems`) inside the module that calls it correctly.

A struct field takes the same modifiers, and the same default. A field without `pub` can be read, written, set in a struct literal, or named in a pattern only by code in the module that declares its type and that module's descendants; a `file` field only in the declaring file. Elsewhere each of those uses is an error that points at the field's declaration and suggests the type's own functions. This is what lets a type keep invariants its memory safety depends on: code outside `std.string` cannot set a `string`'s length, and code outside `std.list` cannot set a list's length or capacity. A type whose fields are its interface, such as `range[T]` or `field_info`, marks them `pub`.

## Re-exporting

`use_decl` itself takes an optional leading `visibility`; `pub use` brings a name in from another module and re-exports it as part of the current module's own public surface — a facade gathering names from several places into one import point.

```cinder
module my_app

pub use my_app.geometry.{ point, shape }
pub use my_app.transform.rotate
```

Importers of `my_app` now see `point`, `shape`, and `rotate` directly, and `my_app.point` names the type where a path is written. A re-export may rename (`pub use my_app.geometry.point as pt`), be a wildcard, or name a module or another re-export. The name means the declaration itself, so a type re-exported by two modules is one type. A re-exported name may come from a submodule that importers cannot see. The standard library prelude itself is built this way: several `std.*` modules are re-exported into every file implicitly (`k_prelude_reexport_modules` in `src/semantic/check.cpp`). Only a `pub` declaration can be re-exported: `pub use` of any other name is an error, while a plain `use` of it works wherever the name is visible.

## Visible Modules

A module path is only ever resolved against the modules **visible** in the current scope. From inside module `a.b`, the visible modules are:

- `a.b`'s declared child modules — each `sub_module_decl` in `a.b`, either bodiless (`module c`) or inline (`module c:` with a block);
- `a.b`'s ancestors, reached through its own root (`a.x`) or `super`;
- every module brought in by a `use` in the file, under its imported (or `as`-renamed) name;
- `std`, which every file sees as if it began with an implicit `use std`.

No other module is visible. A shared path prefix alone creates no relationship: a module `a.b.c` that `a.b` never declares or imports is not visible from `a.b`, and neither is another root module the file does not `use`. Naming one is an unresolved path, with help pointing at the missing `use`.

## Dotted Names

`a.b` is written the same way whether `a` is a value (field access) or a module (a qualified path). The meaning is decided by resolving the first segment:

1. **Local bindings shadow modules.** If the first segment names a binding in an enclosing lexical scope — a `let`/`var`, a parameter, `self`, a pattern binding in a `match` arm, `if let`, `while let`, or `for`, or a `static for` binder — the path is field access on that binding, even when a visible module has the same name. Shadowing is silent: code never has to know which module names exist elsewhere, so a user module named `s` cannot break a library function with a loop variable `s`. The same holds inside compile-time code: a `static def` parameter or a `let` in its body shadows a module exactly as it would at run time.
2. **Nothing else shares a name with a visible module.** No other name in a module's scope — a `def`, a `static` binding, a `type`, `trait`, `concept`, or `signature`, or a name brought in by `use` — may share its name with a module visible there: one the module *declares* as a child, or one the file *imports*. Two imports may not bind one name if either is a module. This is a compile-time error reported once, where the clash was introduced — at the declaration for a declared child, at the `use` for an import — never at the individual uses:

   ```cinder
   module a.b

   module c              # declares child module a.b.c

   static c: int32 = 3   # error: `c` names both a static binding and the
                         #        module `a.b.c` visible in `a.b`
   ```

   The fix is to rename one of the two, or to import the module under another name (`use x.c as c_mod`, or `use x as x_mod` for a root module). A module that exists in the program but that this module neither declares nor imports is no conflict. The module's own root and `std` are not checked: a path starting with either always means the module, so `module main` may declare `def main`.
3. **Module-level values.** If the first segment is not the module's own root or `std` and names a `def` or `static` of the module, or one the file imports, the path is field access on that value: `origin.x` reads a field of `static let origin`. Rule 2 guarantees such a name is never also a visible module.
4. **Traits.** If the path before the last name is a trait, and the trait declares a method of that name, `shape.describe(x)` calls the method ([Naming the Trait in a Call](../02-intermediate/18-traits.md#naming-the-trait-in-a-call)). A local name is still nearer, by rule 1. A function or `static` may share its name with a trait, and `shape.describe` could then mean a part of either, so it is an error at the call. A trait of the prelude is not in question: anything the file declares or imports under its name is nearer.
5. **Otherwise** the first segment is looked up among the visible modules, and the rest of the path is resolved inside that module. When the path reaches a `static` binding before it ends, the remaining segments are field access on the static's value: `geo.origin.x`.

Because every rule is evaluated against a finite, locally-declared set — the enclosing lexical scopes, the module's own declarations, and the file's imports — whether a dotted name is ambiguous is decided entirely by the file it appears in.

## Implementation status

- `use`, visibility, and re-exporting are implemented. `bindings_of_use` (`src/semantic/program_index.cpp`) turns every `use` into absolute paths, and `program_index::resolve_path` follows `pub use`. `validate_use` (`src/semantic/resolution.cpp`) reports a `use` that names nothing, at the top of a file, in a parameterized module, and in a function (`checker::check_local_use`).
- `program_index::imports_seen_from` gives the imports a module sees: its own, then those of each module around it in the file.
- Repeated names are reported by `validate_declaration_scopes` (`src/semantic/resolution.cpp`), and the methods of two `extend` blocks by `checker::validate_extend_methods`. The names of imports are checked by `check_import_conflicts`, in the same file: against each other (`check_repeated_imports`, `check_import_import_conflicts`) and against the declarations of the module (`check_import_declaration_conflicts`). It reads a parameterized module as written, once for all of its instances, and takes the names that `use DB.{conn}` brings in from the signature of `DB`.
- Types, traits, concepts and `static`s without `pub` are refused outside their module, by name, path or wildcard (`names_visible_member`, `src/semantic/resolution.cpp`). Private functions used as values or named by `use`, and a private trait's methods called with a dot, are not refused yet.
- Function and field visibility are implemented. `checker::check_function_visible` runs in the one call pipeline (`check_call`) for every call that names a declaration. `checker::check_field_visible` covers a field read or write, a struct literal, a struct pattern, and a call through a `fn`-typed field.
- **Visible Modules** and **Dotted Names** are implemented. The checker alone decides what a dotted name means (`checker::classify_dotted_root`, `src/semantic/check.cpp`) and records value-rooted paths for lowering (the checker's `value_path_types` table); module-rooted ones are validated through `validate_module_reference` (`src/semantic/resolution.cpp`), and both path validation and the checker's own lookups apply the one visibility rule, `root_visible_without_import`. The compile-time evaluator asks the checker through `comptime::evaluator::set_path_resolver`, supplying only whether the root is one of its own frame locals. Rule 2 is `validate_module_name_conflicts`.
- A read of a module-level `static`, whole or through a field path (rules 3 and 5), is the value of the part it names, at compile time and at run time. A part with a run-time form (a scalar, a `str`, or a struct, sum, tuple, array or `list` of those) is built from its compile-time value at each run-time read. A whole `static` that is not a scalar, a `str` or a struct of those is instead stored once as a global and read from there.

## See also

- Module System In Depth (Intermediate) — files spanning a module, project structure, `project.cn`.
- [Programs and `main`](13-programs-and-main.md) — the entry module the compiler starts from.
