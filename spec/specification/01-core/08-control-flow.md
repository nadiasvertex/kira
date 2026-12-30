# 8. Control Flow

**Status:** Partial

Covers `if`/`elif`/`else` as an expression, the postfix `if/else` form, `while` (including `while let`), both forms of `for` (statement and comprehension), `break`/`continue`, and the `scope` block.

## Every construct is an expression

`if`, `match`, and block bodies all have a value and a type. `if`/`match` yield the value of the branch taken; a `for ... =>` comprehension yields a `list`; constructs that run only for effect — `while`, a plain `for` statement, an assignment — have type `unit`.

## `if`

`if_expr` in `spec/cinder-grammar.ebnf`.

```cinder
if score > 90:
    return "A"
elif score > 80:
    return "B"
else:
    return "C"
```

As an expression, `if`'s value is the last expression of the branch taken:

```cinder
let grade =
    if score > 90: "A"
    elif score > 80: "B"
    else: "C"
```

For an inline choice between two values, the postfix form puts the likely value first:

```cinder
let label = "pass" if score > 90 else "fail"
```

## `while`

`while_stmt`.

```cinder
var n = 1
while n < 100:
    n = n * 2
```

### `while let`

`while_stmt`'s second form repeats the body as long as a pattern keeps matching a re-evaluated scrutinee, binding the pattern's names inside the body on each successful match:

```cinder
while let @some(line) = reader.next():
    process(line)
```

The loop ends the first time the pattern fails to match (here, when `reader.next()` yields `@none`) without running the body for that iteration. See [Pattern Matching](09-pattern-matching.md#if-let-and-while-let) for the full rules shared with `if let`.

## `for`

`for_stmt` (statement form, runs for effect) and `for_expr` (expression form, uses `=>` to denote the yield expression — a distinct production from `for_stmt`, per the grammar's own note).

```cinder
for i in 0..10:          # 0, 1, ..., 9
    println(i)

for i in 0..=10:         # 0, 1, ..., 10
    println(i)

for name in names:
    println("Hello, {name}")
```

### Ranges

A range holds integers, characters or floats, and is an ordinary value:

```cinder
let digits  = 0..10            # range[int32]
let letters = 'a'..='z'        # closed_range[char]
let share   = 0.0..=1.0        # closed_range[float64]
let rest    = 3..              # range_from[int32]: no end
```

- `a..b` stops before `b`, and is a `range[T]` with the fields `start` and `end`. `a..=b` includes `b`, and is a `closed_range[T]` with the fields `start` and `last`. `..=` needs an end. The two are different types: a `closed_range[int32]` is not accepted where a `range[int32]` is expected.
- `a..=b` may end at the largest value of its type. `for x in 250..=last`, with `last: uint8 = 255`, stops after 255.
- `a..` has no end. A loop over it ends at a `break`, or panics when it goes past the largest value of the type. In an iterator chain, take some of it: `(0..).into_iter().take(5)`.
- A loop over characters goes from each to the next, and skips the surrogates, which are not characters.
- A float has no next value, so a loop over a range of floats is an error. Loop over integers and compute each value from them. A range of floats is for `in` and for its two ends.
- A range is `copy` when its element is, so it can be used again after a loop over it or a call that takes it.
- In the brackets of a list, an array, a slice or a `str`, `xs[a..b]` and `xs[a..=b]` are the elements of the range, and `xs[a..]` those from `a` to the end. The range may also be held in a variable: `xs[r]`.
- A write to an element of such a range, `xs[a..b][0] = v`, changes `xs`.

### Loops over held and borrowed values

A loop over a variable takes the value. A loop over a list moves it. A range of a `copy` type is copied, so `for i in r` leaves `r` usable. A loop may also borrow a range, `for i in &r`; each `i` is a value there too, since a range makes its elements.

A loop over an array hands out its elements, as a loop over a list does. The body owns each element, so it can move it, and an element it keeps is dropped at the end of its turn. The elements of a slice or a borrowed array stay where they are. The loop variable is then a copy of the element when its type is `copy`. Otherwise it names the element in place, as a name in a pattern does: it has the element's type, it can be read and lent, and moving it is an error.

| Loop | What happens to the array |
|---|---|
| `for y in ys` | the loop takes `ys` and gives each element to the body; a `break`, a `return` or a `?` drops the ones it has not reached |
| `for y in &ys` | `ys` is borrowed |
| `for mut y in &mut ys` | `ys` is borrowed, and a change to `y` changes the element |
| `for y in ys[a..b]` | `ys` is borrowed |

A loop over an `option` runs once for the value or not at all:

| Loop | The loop variable |
|---|---|
| `for x in o` | the value; `o` is moved |
| `for x in &o` | `&T` |
| `for x in &mut o` | `&mut T` |
| `for x in p`, with `p: &option[T]` | a copy of the value, as for a `&list[T]`; `T` must be `copy` |

A generator changes each time it gives a value. A loop over `g` takes the generator, and one over `&mut g` leaves it where the loop stopped, for later use. A loop over `&g`, or over a variable that holds a `&` of a generator, is an error that asks for `&mut g`: taking the next value changes the generator, and a shared borrow does not allow that.

### The loop head destructures, it does not match

`for_vars` accepts any `pattern`, so a `for` head can destructure a tuple or struct the same way a `let` can:

```cinder
for (x, y) in points:
    println("{x}, {y}")
```

This pattern must be **irrefutable** — guaranteed to match every element the iterable produces (see [Patterns that must match](09-pattern-matching.md#patterns-that-must-match)). `for` has no "skip elements that don't match" mode the way `while let` does for a single scrutinee; a `for` head is a destructuring bind repeated per element, not a per-element test. To drop non-matching elements, filter with a guard instead:

```cinder
for x in xs if keep(x):
    ...
```

Or name the whole element and take it apart in the body with `if let` or `match`, or, when the source is naturally an iterator that eventually stops matching, drive it with `while let` against `.next()` directly rather than a `for` loop.

### `for` as an expression (comprehension)

`for ... => expr` collects results into a `list`. It supports a filter guard and multiple generators (comma-separated), producing the cross product:

```cinder
let squares = for x in 1..=5 => x * x    # [1, 4, 9, 16, 25]
let evens   = for x in 0..20 if x % 2 == 0 => x
let pairs   = for x in 0..3, y in 0..3 => (x, y)
```

## `break` and `continue`

Inside a `while` or `for` *statement* loop, `break` exits the innermost enclosing loop and `continue` skips to the next iteration:

```cinder
for line in lines:
    if line.is_empty():
        continue
    if line == "stop":
        break
    process(line)
```

Rules:

- Both require an indented block body to appear in. The single-line `if cond: expr` form takes an *expression*, and `break`/`continue` are statements — `if line.is_empty(): continue` does not parse.
- Neither carries a value, and neither takes a loop label: `break` inside a nested loop exits only the innermost one.
- A `for` *expression* (the `for x in xs => expr` comprehension) has no block body, so there is nowhere to put a `break`/`continue`; use a guard (`for x in xs if keep(x) => f(x)`) to drop elements instead.

## `scope`

`scope_stmt`. A bare block, introduced without a condition or subject, that exists only to bound the lifetime of the bindings inside it:

```cinder
scope:
    let f = fs.open("build.log")
    f.write_all(summary)
# f is out of scope, and already dropped, by the time execution reaches here
process_next_step()
```

- A name bound with `let`/`var` inside a `scope` block is not visible past its `DEDENT` — the same rule that already applies to an `if`/`while`/`for`/`match` body, just without a loop or branch attached to it.
- Every live local declared directly in the block is dropped, in reverse declaration order, no later than the block's end — the same drop rule as any other scope (see [Shared Ownership and Drop](../02-intermediate/17-shared-ownership-and-drop.md)). This is what distinguishes `scope` from simply indenting code: it forces those drops to happen at that point rather than waiting for the enclosing function or loop body to end.
- `scope` is not a loop: `break` and `continue` pass through it and still target the nearest enclosing `while`/`for`. A `return` inside a `scope` block exits the function, unwinding through the block's drops on the way out, same as any other early return.
- Unlike Python's `with`, there is no separate enter/exit protocol to implement — `scope` is a plain block; whatever drop behavior its contents have is exactly the same `drop` a type already runs when any other scope ends. There's nothing to opt a type into beyond implementing `drop` itself.

## Implementation status

- `if`, `while` (including `while let`), both forms of `for`, and `break`/`continue` are implemented end-to-end.
- A `for` head that can fail to match an element, such as `for @some(x) in xs:`, is an error in both forms of `for`. A head written with `|` alternatives that together cover the element type passes the check but does not build yet.
- Ranges as described here are implemented on both backends (`src/testdata/codegen_stress/483_open_ranges.cn`, `484_ranges_of_characters_and_floats.cn`, `490_closed_ranges.cn`), and so are loops over held and borrowed values (`485_loops_over_borrowed_and_held_values.cn`). A loop over integers written in its head counts with no iterator; every other range goes through `into_iter` or `iter` of `std.iter`. The index of an array, a slice or a `str` may be a range held in a variable (`602_ranges_held_in_variables.cn`), and a loop over an array or a slice may go over elements that need a drop (`603_loops_over_owned_array_elements.cn`). A loop over an array gives its elements away (`610_array_loops_give_elements_away.cn`).
- `scope` is implemented end-to-end on both backends (`src/testdata/std_test/scope_block.cn`). It is a statement with no value, so a `scope` block cannot be used as an expression. Its bindings end at the `DEDENT` and drop in reverse order there, including on an early `return`.

## See also

- [Pattern Matching](09-pattern-matching.md) — `match`, the other primary expression-valued control construct.
- [Bindings](03-bindings.md) — `var`, typically the loop counter in a `while`.
- [Shared Ownership and Drop](../02-intermediate/17-shared-ownership-and-drop.md) — the drop rules `scope` relies on to end a resource's lifetime early.
