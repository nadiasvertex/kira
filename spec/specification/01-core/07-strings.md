# 7. Strings

**Status:** Implemented

Covers the `str` and `string` types, string literal interpolation and escape sequences, and `char`. This chapter covers only the types and the literal syntax; the method surface (`.contains`, `.split`, `.replace`, etc.) is specified in [std.string](../04-stdlib/strings-and-formatting/52-std-string.md) — not duplicated here.

## `str` and `string`

Cinder text is UTF-8 and has two types.

- `str` is a read-only view of bytes. It is `copy`. A string literal has type `str`, and its bytes are static and never freed.
- `string` owns bytes made at run time. It is not `copy`: it moves, and it drops its bytes when its owner goes out of scope (see [Ownership and Borrowing](../02-intermediate/14-ownership-and-borrowing.md)). An empty `string` holds no allocation. `"text".to_string()` copies a `str` into a new `string`; `s.as_str()` views a `string`.

`string` is defined in `std.string` and is in the prelude.

A `string` is accepted wherever a `str` is expected: as an argument, a method receiver, or an operand of `==`. The `str` is a loan of the `string`, so the `string` cannot be moved or dropped while the `str` is in use. A method that `string` does not define is looked up on `str`.

Expressions that build new text return `string`:

- string interpolation
- the `show` and `debug` traits and the impls that `deriving` generates
- `+` on `str`
- the `std.string`, `std.unicode` and `std.fmt` functions that allocate

Methods that only select part of their argument, such as `trim`, return a `str` of the argument and allocate nothing.

`s += t` on a `string` is `s = s + t`: it takes a `str` or a `string`, builds the joined `string`, and replaces `s` with it. A `str` target cannot take `+=`, since the joined text is a new `string` that a `str` cannot own.

## Interpolation

A string literal supports interpolation with `{...}`, evaluated and formatted in place. A literal with no interpolation has type `str`. A literal with one or more interpolations has type `string`.

```cinder
let name = "World"
let msg  = "Hello, {name}!"          # a string: "Hello, World!"
let calc = "2 + 2 = {2 + 2}"         # a string: "2 + 2 = 4"
```

An interpolation brace is written literally by doubling it:

```cinder
let literal = "{{x}} stays literal"    # "{x} stays literal" -- {{ is {, }} is }
```

## Rules for `string` and `str`

- A value that is stored in a struct, kept past its statement, or returned must be declared `string`. A function that returns formatted text has return type `string`.
- Returning a `str` that was lent by a `string` is an error, because the `string` is dropped when the function ends. The diagnostic says to keep the `string`. The same applies to keeping such a `str` past the statement that made it.
- The branches of an `if` or `match` must agree. Branches that give a `string` and a `str` are an error. Write `.to_string()` on the `str` branch.

```cinder
def label(n: int32, verbose: bool) -> string:
    return if verbose: "count is {n}" else: "n".to_string()

def bad(n: int32) -> str:
    return "n = {n}"        # error: returns a `str` lent by a temporary `string`; return `string`
```

`str` and `string` methods (`.len()`, `.to_uppercase()`, `.contains()`, `.split()`, ...) are specified in [std.string](../04-stdlib/strings-and-formatting/52-std-string.md), including the byte-vs-character-count distinction for `.len()`.

## Escape sequences

String and char literals use a backslash escape. Supported escapes: `\"`, `\\`, `\n`, `\t`, `\r`, `\0`.

```cinder
let quoted = "She said \"hi\"\n"
```

## `char`

`char` is a single Unicode scalar value, written in single quotes.

```cinder
let ch = 'a'    # a char; also '\n', '♥'
```

## Implementation status

`string` is implemented on both backends and at compile time. `src/std/string.cn` defines it, and interpolation, `show`, `std.fmt`, `std.unicode` and the allocating `std.string` methods return it. Lending, the lent-`str` return check, and the mixed-branch check are enforced (`src/semantic/ownership_check_test.cpp`, corpus programs 284 to 288).

Not yet done:

- Parts of the standard library and many test programs still declare `str` where a `string` now arrives. They compile because a `string` lends a `str`, but a result that outlives its statement must be `string`.
- In a function run at compile time, an interpolation of a value whose literal type is not yet settled (`"p{3}"`) fails with a missing-record error. A typed value works.
- A `static def` body is not ownership-checked, so a `static def` declared `-> str` that returns a lent `string` is accepted and the value points at freed bytes.

## See also

- [std.string](../04-stdlib/strings-and-formatting/52-std-string.md) — the `str` and `string` method surface.
- [Collections](06-collections-list-array.md) — `list`/`array`, the other built-in sequence types.
