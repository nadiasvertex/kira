# 16. Closures and Capture

**Status:** Partial

Capture-by-borrow vs. capture-by-move, the `move` keyword, the `crew`-scoped borrowing rule, closure types (`fn(A) -> B`) and monomorphization, and the three ways to vary returned behavior.

## Capture

A lambda captures the variables it uses from the surrounding scope. How it captures depends on whether the closure escapes:

- A closure that does **not** escape — passed to `map`, `filter`, or any function that calls it and returns — captures by **borrow**. Nothing is copied; the borrow is bounded by the call, like any other borrow. This holds for a value of every type, a number included.
- A closure that **does** escape — stored somewhere longer-lived, or sent to another task — captures by **move**, taking ownership of what it uses, because a borrow cannot escape. `move` before the lambda forces move-capture explicitly.

```cinder
let factor = 3
let scaled = numbers.map(x => x * factor)   # borrows factor; does not escape
```

A closure that changes what it uses borrows it mutably, and the change is made to the variable. While the closure is still to be called, the variable cannot be changed in another way. `move` gives the closure its own copy of a `copy` value.

```cinder
var count = 0
let bump = () =>:
    count += 1
bump()
bump()                      # count is 2

var n = 1
let old = () => n
n = 2                       # error: `old` still borrows `n`
old()
```

An escaping closure moves a `copy` value by copying it, so the variable stays usable, and a change that the closure makes stays in the closure.

### Explicit capture lists

The rule above is the *implicit* capture rule: a lambda with no capture list captures every outer-scope name its body uses. A capture list — `[...]` before the parameters, see [Lambdas](../01-core/05-lambdas.md) — replaces this with an explicit, closed set: only listed names are reachable from the enclosing scope, and each one names its own capture mode (`name` for the default borrow-or-move rule, for a value of every type, `&name` to force borrow, `&mut name` for mutable borrow) instead of inheriting it from escape analysis. `move` still applies to the whole lambda, and when combined with a capture list forces move on every bare `name` entry — `&name`/`&mut name` entries are unaffected, since they already state their mode explicitly.

## `crew`-Scoped Borrowing

Because a `crew`'s tasks cannot outlive the `crew`, and the `crew` cannot outlive its enclosing scope, a closure spawned into a `crew` may **borrow** local data — no `'static`-style requirement, no forced `move`. Full `crew` semantics are in [`crew`, `par`, `race`](28-crew-par-race.md); the rule stated here is that spawn sites are an exception to "an escaping closure must move."

```cinder
async def totals() -> result[summary, app_error]:
    let rows = load_rows()
    let (a, b) = crew c:
        let a = c.spawn(sum_column(&rows, 0))   # borrows rows across the crew
        let b = c.spawn(sum_column(&rows, 1))
        (a, b)
    let total = (await a)? + (await b)?
    return @ok(total)
```

## Closure Types and Returning Closures

The capture rules above govern a closure's *environment*. Its *type* is `fn(A) -> B`, the type of any callable with that signature, capturing or not. Wherever `fn(A) -> B` appears as a parameter or return type, the compiler monomorphizes it to the concrete callable — calls stay direct, no vtable:

```cinder
def apply(f: fn(int32) -> int32, x: int32) -> int32:   # accepts any callable, zero cost
    return f(x)

def adder(n: int32) -> fn(int32) -> int32:
    return x => x + n        # returns one concrete closure, hidden behind fn(int32) -> int32
```

`adder` returns a single closure *shape*, so `fn(int32) -> int32` names it opaquely: the caller calls it and the compiler inlines through it — nothing is wrapped.

## Three Ways to Vary Returned Behavior

To return *different* behaviors, prefer expressing the variation as data over an opaque closure — it stays static, is inspectable, and fits the rest of the language:

1. **Chosen at compile time** — a dependent return type resolves to a concrete type from a `static` value. No runtime cost, no erasure.
2. **Chosen at runtime, from a known set** — return a sum type describing the behavior and interpret it:

```cinder
type op = @inc | @scale(int32) | @clamp(int32, int32)

def apply_op(o: op, x: int32) -> int32:
    match o:
        @inc           => x + 1
        @scale(k)      => x * k
        @clamp(lo, hi) => min(max(x, lo), hi)
```

A sum type is a static, matchable `variant` — dispatch is a branch on a tag, not a hidden call. Closures have anonymous types, so two different closures cannot be named to place them in a sum; modelling the behavior as data avoids the problem.

3. **Chosen at runtime, from an open set** — heterogeneous callbacks stored together, plugins loaded at run time — is the one case that cannot be monomorphized. `unique[fn(A) -> B]` is an owned, type-erased closure for this case only: it owns its captured environment and is called indirectly, and the cost is explicit in the type:

```cinder
var handlers: list[unique[fn(event) -> unit]] = []
handlers.push(unique(e => log(e)))
handlers.push(unique(e => metrics.record(e)))
```

`unique` generalizes beyond closures to any object-safe trait; see [Trait Objects](24-trait-objects.md).

## Implementation status

- `fn(A) -> B` closure types, lambda expressions, and monomorphized inlining at call sites are implemented and exercised throughout the semantic and codegen stress corpora.
- The `move` keyword parses (`parser.cpp` sets `lambda_expr::is_move` on `kw_move`) and survives AST cloning. Combined with an explicit capture list, `move` now has real effect: `parse_lambda_expr` promotes every bare `name` entry in the list to `ast::capture_mode::by_move` (`&name`/`&mut name` entries are untouched, since they already state their own mode); the ownership checker (`src/core/ownership.cpp`, `eval_lambda`) moves each `by_move` entry out of the enclosing scope at the point the lambda is created, so reusing the original binding afterward is a use-after-move error, the same as any other move. Without `move`, a captured value is borrowed, whatever its type: mutably when the body changes it (a write, a `&mut`, or a `mut self` call), shared otherwise. A write through a raw pointer changes what the pointer points at, so it does not count as a change of the pointer. A name written bare in a capture list follows the same rule. The emitter decides each mode from the lambda's built body (`body_builder::settle_captures`, `src/semantic/emit_lambda.cpp`), so the ownership checker and lowering read the same capture list. The ownership checker gives the closure the loan, recording the closure as the loan's carrier, so the value cannot move or change in conflict while the closure is live, and a conflict names the closure even when a value made from it (a call result) keeps the borrow alive. A closure nested in another borrows through the enclosing one; a nested closure that leaves an enclosing closure that owns the value has to move it, which is an error unless the value is `copy`. A captured reference or view is borrowed as a variable too, so a closure that outlives the variable takes the reference itself. A closure body may not move a captured value out of its environment, in any capture mode: the closure can be called again and still owns the value, so the ownership checker rejects the move (`move_block::captured`) and suggests borrowing it instead. Codegen-wise a move capture is indistinguishable from a by-value capture — both backends branch on `ast::is_reference_capture` rather than on `by_value` specifically, so `by_move` takes the existing value-capture path (a genuine copy at the bit level; only the move-checker enforces that the *source* is no longer usable). The escaping half of the implicit rule is implemented too. A closure escapes when a borrow it would capture outlives the captured value: it is returned, stored somewhere that lives longer, or reaches a task spawned outside a `crew`. Such a closure moves those values instead, with no `move` keyword, and a later use of a moved value is reported with a note that names the closure. A capture written `&x` or `&mut x` in a capture list states its mode and is never changed. A function that compile-time code runs before the ownership check has its escaping closures settled when it is lowered (`core::settle_escaping_captures`), from the signatures of the functions it calls. Exercised by `257` and `604` in `src/testdata/codegen_stress/`, `reject_use_after_escaping_closure.cn`, and `071` and `189` in `src/testdata/codegen_stress/` and `reject_implicit_capture_borrows.cn`/`accept_implicit_capture_borrows.cn` in `src/testdata/semantic_ownership_check_test/`.
- A closure owns the values moved into its environment (a `move` capture) and drops them when the closure itself is dropped, in reverse capture order. A `fn` value has a drop plan like any other owned type, so the ownership checker schedules its drop at scope exit, under a drop flag when it was moved on some paths, and inside whatever struct, callee, or other closure it was moved into. The ownership checker records which captures each lambda owns (`function_cfg::owned_captures`); lowering builds a *drop glue* lambda over the same environment (`hir_lambda::drop_glue`) and drops each closure value with `hir_closure_drop`. At run time a closure is a three-slot block `{ fn; env; drop_glue }` on both backends, with a null glue when the environment owns nothing to drop. A value captured by copy is not dropped by the closure; the enclosing scope still owns it. In the legacy typed-HIR representation the environment block itself is not freed; in the storage form (chapters 62, 66, and 67) the glue frees it, and a closure that captures nothing has no block. Exercised by `src/testdata/std_test/closure_drops.cn` and `drop_flags.cn` (VM) and `cli_test`'s `test_build_closure_drops_its_captures` (LLVM).
- Explicit capture lists (`[name, &name, &mut name]`, and `[]`) are implemented end to end:
  - **Parsing** — `parse_capture_list` (`src/parser/parser.cpp`), reached from a leading `[` in expression position by the `at_capture_list` lookahead, which distinguishes a capture list from an array literal by what follows the `]`. The list is stored as `std::optional<std::vector<lambda_capture>>` on `lambda_expr`, so `[]` (capture nothing) stays distinct from no list at all (capture implicitly).
  - **Restriction** — the checker keeps a stack of capture barriers alongside its lexical scopes (`capture_barrier` in `src/semantic/check.cpp`). A name resolved across a lambda boundary whose list omits it is rejected, with a diagnostic that points at both the reference and the list. The list itself is validated too: duplicate entries, names that do not resolve to an enclosing local, module-level names that never needed capturing, `&mut` of a non-`var` binding, and a by-reference entry reaching through an enclosing `move` capture are each their own error; a listed name the body never reads is a warning.
  - **Modes** — `capture_plan` (`src/hir/captures.h`) is the single ordered environment plan both backends build from: the explicit list in source order when there is one, `free_variables` otherwise. An entry that holds the value itself (moved, or copied by `move`) puts it in the environment block. A borrowed entry stores the *address* of the enclosing frame's storage instead, so reads and writes inside the body reach the original binding. In `llvm_codegen` that address is the local's `alloca`; the bytecode VM has no addressable registers, so `ref_captured_symbols` drives a pre-pass that boxes each by-reference-captured local into a one-slot heap cell which both frames then read and write through.
  - **Borrows** — a `&`/`&mut` entry registers a real borrow of the named local, live for as long as the closure is, as a loan the closure value carries, exactly like a `slice`/`cell` view (`src/semantic/ownership_check.cpp`). Two closures holding `&mut x` at once is the same error as two `mut slice` views of one collection; assigning `x` while a closure capturing `&x` is still going to be called is rejected; and returning a closure that borrows one of the function's own locals is rejected as a dangling borrow.
  - Exercised by `063`–`066` in `src/testdata/codegen_stress/` (each with a stated `# expect:` value, since a by-reference capture silently degrading to a copy would degrade *identically* on both backends and satisfy a cross-backend agreement check), plus fixtures in `src/testdata/semantic_check_test/` and `src/testdata/semantic_ownership_check_test/`.
- The three ways to vary returned behavior: the dependent-type and sum-type forms rely on ordinary generics and sum types, both implemented (see [Generics and Inference](19-generics-and-inference.md)). `unique[fn(A) -> B]` does **not** work today — no trait-object/vtable dynamic dispatch exists anywhere in the compiler (no lowering for `unique` was found in `src/hir/`, `src/bytecode/`, or `src/llvm_codegen/`; `unique` is registered only as a bare type constructor in `src/semantic/types.cpp`). See [Trait Objects](24-trait-objects.md) for the equivalent finding on `unique[trait]` generally.

## See also

- [Ownership and Borrowing](14-ownership-and-borrowing.md) — the borrow/move distinction closures follow.
- [`crew`, `par`, `race`](28-crew-par-race.md) — full structured-concurrency semantics for spawn-site borrowing.
- [Trait Objects](24-trait-objects.md) — `unique[trait]` as the general form of `unique[fn(A) -> B]`.
