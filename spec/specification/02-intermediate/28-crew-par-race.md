# 28. `crew`, `par`, `race`

**Status:** Partial

`crew` structured concurrency, `par`, `race`, `on(target)`, and error handling in concurrent code (`on_error: collect`).

## `crew` — Structured Concurrency

`crew` runs multiple async tasks together. A `crew` block waits for all its tasks before continuing. If any task fails, the rest are cancelled and the error propagates.

```cinder
async def fetch_dashboard(user_id: int32) -> result[dashboard, app_error]:
    let (user_task, orders_task, prefs_task) = crew c:
        let user_task   = c.spawn(fetch_user(user_id))
        let orders_task = c.spawn(fetch_orders(user_id))
        let prefs_task  = c.spawn(fetch_preferences(user_id))
        (user_task, orders_task, prefs_task)

    let user   = (await user_task)?
    let orders = (await orders_task)?
    let prefs  = (await prefs_task)?
    return @ok(build_dashboard(user, orders, prefs))
```

The body of a `crew` is its own scope, and its last expression is the value of the block. The block waits for every task spawned into it, so a task handed out as the block's value has already finished when it is read. `c.spawn(t)` returns `t`; dropping that handle does not cancel the task.

## Reading a Task's Result

A finished task keeps its result until the task is dropped. There are two ways to read it:

- `await t` moves the result out of `t` and consumes `t`. It is the way to own the result.
- `t.get()` waits for `t` to finish, as `await` does, and gives a `&` of the result `t` keeps. `t` is not consumed, so `get()` may be called any number of times, and the result has one owner, the task. The borrow is of `t`: `t` cannot be moved, awaited, or dropped while the borrow is in use. For a fallible task `get()` gives `&result[T, E]`. A `copy` result is read out with `*`, as in `*t.get() + 1`.

When the task is dropped with its result still in it, the task drops the result.

Tasks in a `crew` cannot outlive the `crew` block — enforced by the compiler, so there are no dangling background tasks. This is what lets a closure spawned into a `crew` borrow local data instead of moving it; see [Closures and Capture](16-closures-and-capture.md#crew-scoped-borrowing).

## `par` — Parallel Composition

`par` runs a fixed set of tasks simultaneously and gives all the results as a tuple:

```cinder
let (user, orders, prefs) = await par:
    fetch_user(id)
    fetch_orders(id)
    fetch_preferences(id)
```

If any task fails, the others are cancelled.

## `race`

`race` runs multiple tasks and returns the first to complete, cancelling the rest:

```cinder
let result = await race:
    fetch_from_primary(key)
    fetch_from_replica(key)
```

## Moving Work to a Different Context: `on(target)`

`on(target)` runs a block on another context or executor and returns the result to the caller's context (see [The Execution Model](26-concurrency-execution-model.md)):

```cinder
let result = await on(pool):
    expensive_computation(req.body)
```

## Error Handling in Concurrent Code

Errors from concurrent tasks follow the same `result` model as sequential code. A `crew` that uses `on_error: collect` gathers all errors rather than stopping on the first:

```cinder
crew c(on_error: collect):
    for item in items:
        let _ = c.spawn(process(item))
    for err in c.errors():
        log("failed: {err}")
```

`on_error: collect` is the one crew option. It allows `c.errors()` inside the crew's body. The call waits for every task spawned so far, then gives a `list[&E]` of borrows of the errors they finished with, in spawn order. The crew holds its tasks until it ends, and each task keeps its error, so the list borrows `c` and is used inside the crew's body; to keep errors past the crew, copy or clone them out. `c.errors()` may be called more than once. A task that finishes with `err` does not stop its siblings, and the `ok` results stay readable through `get()`. Every task spawned into a collecting crew must have the same type, `task[T, E]`, so `errors()` has one element type. A panic still cancels the other tasks and propagates, as in any crew.

Once `c.errors()` has lent a task's error, that error stays lent until the crew ends, since the compiler cannot tell which handle a borrow in the list came from. `await` of such a task before the crew ends would move the error out from under the list, so it panics instead; `get()` reads it. A `copy` result is not moved by `await`, so it can still be awaited. A task already awaited holds no result, so a later `c.errors()` leaves it out: its error went to the `await`.

## Implementation status

Partial. `par`, `race`, `spawn`, `await on(cpu|pool|io):` and `crew` work on both backends; `crew` options work too (`on_error: collect`). Only the built-in `io` and `cpu` contexts exist.

- `await par: ...` starts every branch task, waits for each in order, and gives the tuple of results. `await race: ...` waits until any branch has finished, gives the first finished one in branch order, and cancels the others. Both work inside a task and in the entry `async def main`. If a `par` branch panics, the runtime cancels the other branches and the panic propagates to the awaiting task once they have stopped. `race` cancels its losers without waiting for them.
- `task.spawn()` starts a task without waiting; a later `await` collects its result. A spawned task still unfinished when the entry function returns is cancelled.
- All of these run on the `io` pool. With the default single `io` worker they interleave; they run in parallel only when `CINDER_IO_WORKERS` is raised (the stress-test harness does this).
- `on(ctx): body` is a task value (`task[T, E, C]`, typed like an `async def` call, with `C` the context it is written in); `await on(ctx): body` awaits it, and `let w = on(ctx): body` keeps it for a later `await w`. The body runs as a task on that context's pool (`cpu`/`pool` → cpu pool). The body is lowered like an `async:` block, a task function whose parameters are the outer locals it reads, so it may `await`. `await on(ctx, t)` runs the existing task `t` on that pool; its second argument must be a task. A local the body only reads is lent to it, and a non-copy local it consumes moves in; [Data-Race Freedom](30-data-race-freedom.md#implementation-status) gives the whole rule.
- `crew c: body` binds `c` (a `crew` handle) for the body, runs it, then waits for every task passed to `c.spawn(t)` and frees the handle. It is a statement or an expression whose value is the body's last expression. In a task the wait suspends the task; in an ordinary function it blocks the thread, and if a task called that function another worker takes the blocked one's place in the pool. If a spawned task panics the others are cancelled, and the panic propagates once they have stopped. Every exit from the body waits the same way: `return`, `?`, and a `break` or `continue` out of the block join the crew and free it, and cancelling the task that runs the block cancels the crew's tasks and waits for them. In a task, such an exit is a suspension; one inside an `if` or `match` that produces a value is lowered by turning the branch into a statement. `t.get()` waits as `await t` does, then gives a `&` of the result the task keeps (the storage form's `item` operation); `await t` moves the result out (`rt_task_take`). A task whose result needs a drop calls `rt_task_keep_result` when it hands the result over; if it is freed with the result still in it, the runtime resumes its step once more, past that handover, and the step drops the result. A handle owes nothing for the result. Spawned tasks run on the `io` pool. With `on_error: collect`, `c.errors()` waits (it suspends the task, or blocks the thread outside one), then reads each spawned task through `rt_crew_len` and `rt_crew_task` and pushes a `&` of each `err` payload onto a list. Before it reads a task, `rt_task_lend` marks it lent, or reports that an `await` already took its result, and the task is skipped; an `ok` result is unmarked after the read (`rt_task_unlend`). `rt_task_take` panics on a lent task until the crew is freed. The ownership check makes the list borrow the crew and everything its tasks borrow, so the list cannot outlive the crew, and makes a `get()` borrow its task and what the task holds. `c.errors()` works inside a generic function; each instance records its own task type. A spawned task is an `async def` call or an `async:` block, and either may borrow the enclosing function's locals.
- `send`/`share` are checked on everything a task carries to another worker, and crew-scoped borrows are checked, so two tasks in one crew cannot both hold `&mut` to the same value ([Data-Race Freedom](30-data-race-freedom.md#implementation-status)).

## See also

- [The Execution Model](26-concurrency-execution-model.md) — contexts, tasks, cancellation tokens.
- [Closures and Capture](16-closures-and-capture.md) — the crew-scoped borrowing exception to move-on-escape.
- [Data-Race Freedom](30-data-race-freedom.md) — scoped sharing across a crew's tasks.
