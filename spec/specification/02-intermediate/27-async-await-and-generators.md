# 27. `async`/`await` and Generators

**Status:** Partial

`async`/`await` basics, `generator`/`yield`, the shared coroutine-lowering explanation, and async+generator composing into a stream.

## `async` and `await`

Marking a function `async` makes it a suspendable computation. Inside an `async` function, `await` pauses execution until another async operation completes, freeing the current thread for other work.

```cinder
async def fetch_name(id: int32) -> result[str, network_error]:
    let response = await http.get("https://api.example.com/users/{id}")?
    let body     = await response.text()?
    return @ok(body)
```

`async` functions return `task[T, E, C]` (see [The Execution Model](26-concurrency-execution-model.md)) — nothing runs until something awaits or runs the task.

The result type may be left out, as for any private function ([Functions](../01-core/04-functions.md)). It is the type the body returns, and a call gives a task of it. A function whose body calls itself needs the type written:

```cinder
async def answer():
    return 42            # calling `answer()` gives a `task[int32, ...]`
```

## Generators: `generator` and `yield`

`async` compiles a function into a suspendable state machine: locals live across `await` points, and the function resumes from wherever it last paused. A `generator` is that exact same transform with a different reason to pause. Where `await` suspends waiting on another computation, `yield` suspends to hand a value back to the caller:

```cinder
generator def fibonacci() -> some iterator[uint64]:
    var a: uint64 = 0
    var b: uint64 = 1
    loop:
        yield a
        (a, b) = (b, a + b)
```

`generator def` produces `some iterator[T]` — the same trait an ordinary hand-written `next()` implementation satisfies (see [Traits](18-traits.md)). Nothing about calling a generator differs from calling any other iterator; `for x in fibonacci().take(10)` works whether `fibonacci`'s `next()` was written by hand or generated from a `yield`-based body. `generator` only changes how a body is *written*, never how the result is *used*.

`yield` is a statement. It hands a value out and gets none back, so `let x = yield 5` is an error. It may also be the whole value of a `match` arm:

```cinder
match n % 2:
    0 => yield n
    _ => yield -n
```

In a generator of `unit`, `yield` alone hands out `unit`. It marks a step and carries nothing.

A generator or task frame holds its arguments, including any borrows they carry. If
`g = each(&xs)` yields integers, a later `g.next()` still needs the borrow of `xs`.
Calling `xs.push(4)` before that use is an ownership error.


`async` and `generator` are two surface names over one coroutine lowering, so they compose the same way other prefixes do:

```cinder
async generator def lines_from(url: str) -> some iterator[str]:
    let conn = await connect(url)?
    loop:
        let chunk = await conn.read_chunk()?
        if chunk.is_empty(): break
        for line in chunk.split("\n"):
            yield line
```

A function that is both `async` and `generator` produces a *stream* — a value that suspends on `await` while producing values with `yield`. There is no third lowering to write or maintain for this case; it falls out of the two suspension protocols sharing one state-machine transform.

`yield` inside a generator suspended mid-body can be holding locals with live destructors, the same as `await` can — a generator abandoned before it runs to completion must still run `drop` on anything it was holding, exactly as an early `return` would. This is the same "every path out of a scope runs drops" rule that applies to functions in general (see [Shared Ownership and Drop](17-shared-ownership-and-drop.md)).

A generator that calls itself recursively does not automatically compose into one flat state machine — each recursive call is its own coroutine, resumed by the one that called it. This is fine for shallow, bounded recursion, but a deeply recursive generator (walking a tree structure and `yield`ing each node, for example) pays a per-level cost on every element it produces. Prefer an explicit stack over recursion in a generator when depth may be large.

## Implementation status

This chapter is split down the middle.

- **`generator`/`yield` is implemented end-to-end**, both backends: `hir_yield` plus `hir::live_across_yield` liveness analysis, VM `op_make_generator`/`op_yield`/resume-index machinery (`src/bytecode/opcodes.h`), and LLVM lowering. This is real, working compiler surface — write and run generator code today.
- **An abandoned generator drops what it holds**, both backends. Dropping a generator that has not finished (`hir_coroutine_cancel`, VM `op_coroutine_cancel`) marks it cancelled and resumes it once; its body tests for that (`hir_coroutine_cancelled`) before it first runs and after every `yield`, and returns, dropping its live locals and parameters through the ordinary early-exit drops (`src/testdata/std_test/generator_drops.cn`). The coroutine object and its state block are then freed.
- **`async`/`await` works on both backends, scheduled across threads.** An `async def` compiles to a coroutine that yields its result once (`coroutine_kind::task`); the call returns a `task[T, E, io]` and nothing runs until the scheduler takes the task over. Inside a task, `await` is a suspension point (a `hir_yield` with `awaits` set): if the awaited task is unfinished the task returns `pending`, is woken when the awaited task finishes, and resumes at the same `await`. The entry `async def main()` is an ordinary function whose awaits block the calling thread. A task dropped before it finishes is cancelled like a generator. `await` consumes the task it waits for, and a task is freed once it has finished and been dropped ([Task Scheduler](../05-implementation/69-task-scheduler.md)).
- **Evaluation order.** An `await` is a suspension point, which has to be a statement, so the compiler hoists each `await` in a statement ahead of it. Operands still run in written order: in `read(&x) + await set(&mut x)`, `read` sees `x` before `set` changes it. A loop condition that awaits is evaluated on each pass. An `if` or `match` whose value is used, and whose branches can suspend, is lowered as a statement that assigns the value to a hidden local. An `await` that is evaluated conditionally inside an expression (the right side of `&&`/`||`, an `elif` condition) is rejected with a message asking for a `let` first.
- **Borrowed locals survive suspension.** A local whose address is taken in a task or generator lives in storage that outlives the step function's frame: a heap cell on the VM, the coroutine's state block in compiled code. A `&x` held across an `await` therefore stays valid.
- **`await yield`** suspends a task without waiting on anything. The task goes to the back of its pool's queue and checks for cancellation when it resumes, like any `await`. In the entry `async def main` it does nothing. The compiler accepts it only in an `async def` or a task block (`async:`, `on(...):`).
- **Forms of `yield` and inferred results** are implemented on both backends (`src/testdata/codegen_stress/481_yield_forms.cn`, `482_async_inferred_result.cn`).
- Not yet built: `async generator`, and a `pre` or `post` on an `async def`. The checker reports each as not supported yet, and also a wait in a place that may not run (the right side of `and` or `or`, an `elif` condition, a `match` guard), and a task whose result is `result[T, never]` or an array of values that need a drop. `get()` and `next()` work on a task or generator with no name, which is a temporary of its statement (`src/testdata/codegen_stress/424_unnamed_task_and_generator.cn`).
- A task or generator dropped before it first runs drops its parameters and does nothing else, also when its body is one expression (`src/testdata/codegen_stress/427_one_line_task_dropped_before_it_runs.cn`).

## See also

- [The Execution Model](26-concurrency-execution-model.md) — `task[T, E, C]`, contexts, cancellation.
- [Shared Ownership and Drop](17-shared-ownership-and-drop.md) — the drop-on-abandonment rule generators follow.
- [Traits](18-traits.md) — the `iterator` trait a generator's result satisfies.
