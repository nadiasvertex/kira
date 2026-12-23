#include "src/core/unbuilt.h"

#include <utility>

namespace cinder::core {

auto describe(unbuilt feature) -> unbuilt_feature {
  switch (feature) {
  case unbuilt::alternatives_outside_match:
    return {.what = "a `|` pattern outside `match` and `if let`",
            .help = "Match the value with a `match`, which takes a "
                    "`|` pattern in an arm."};
  case unbuilt::asm_block:
    return {.what = "an `asm` block",
            .help = "Call a function from the standard library instead."};
  case unbuilt::async_contract:
    return {.what = "a `pre` or `post` condition on an `async def`",
            .help = "Check the condition in the body, with an `if`."};
  case unbuilt::async_generator:
    return {.what = "an `async generator def`",
            .help = "Make the function a `generator def` that does not "
                    "`await`, or an `async def` that returns a list."};
  case unbuilt::async_without_return_type:
    return {.what = "an `async def` without a return type",
            .help = "Write what the function returns, like `-> int32`, or "
                    "`-> unit` if it returns nothing."};
  case unbuilt::bare_yield:
    return {.what = "a `yield` with no value", .help = "Write `yield unit`."};
  case unbuilt::borrowed_loop:
    return {.what = "a `for` loop over a reference to an `option`, a range or "
                    "a generator",
            .help = "Loop over the value itself. To keep a generator for "
                    "later, loop over `&mut` of it."};
  case unbuilt::captured_part:
    return {.what = "taking a part out of a value the lambda captured",
            .help = "Match a reference to it, like `match &x`."};
  case unbuilt::compound_index_set:
    return {.what = "`v[i] op= x` through an `index_set` impl",
            .help = "Write `v[i] = v[i] op x`, or add an `index_mut` impl."};
  case unbuilt::computed_value_in_type:
    return {.what = "a value in a type that has to be computed",
            .help = "Write the number itself. A `static` cannot be named here "
                    "yet, and neither can a call."};
  case unbuilt::conditional_wait:
    return {.what = "waiting for a task in a part of a statement "
                    "that may not run",
            .help = "Write the `await`, `?` or `crew` as a "
                    "statement of its own, like `let v = await t`, "
                    "inside an `if` or a `match` that decides "
                    "whether it runs."};
  case unbuilt::destructuring_in_spliced_code:
    return {.what = "a `let` with a pattern directly inside a "
                    "`static if` or a splice",
            .help = "Bind the value to one name, and read its parts "
                    "from that."};
  case unbuilt::exit_from_value:
    return {.what = "leaving a loop from inside a value or a call "
                    "that already holds something to drop",
            .help = "Work out the part that may leave the loop in a "
                    "`let` before the statement."};
  case unbuilt::field_write_with_invariant:
    return {.what = "writing this field of a type with an "
                    "`invariant`",
            .help = "Bind the value that holds the field to a name, "
                    "write the field through the name, and store "
                    "the value back."};
  case unbuilt::float128:
    return {.what = "`float128`", .help = "Use `float64`."};
  case unbuilt::generic_default:
    return {.what = "a default value that depends on a parameter in the "
                    "function's brackets",
            .help = "Make this parameter required."};
  case unbuilt::generic_length_pattern:
    return {.what = "an array pattern on an array whose length is a "
                    "value parameter",
            .help = "Compare the length with an `if`, and read the "
                    "elements by index."};
  case unbuilt::guard_on_owned_part:
    return {.what = "a guard on an arm whose pattern takes or skips "
                    "a part that needs a drop",
            .help = "Test the condition with an `if` inside the "
                    "arm."};
  case unbuilt::infallible_result_task:
    return {.what = "a task that returns a `result` whose error is "
                    "`never`",
            .help = "Return the value itself, since the task cannot "
                    "fail."};
  case unbuilt::local_static:
    return {.what = "a `static let` inside a function or a `static if`",
            .help = "Move the `static let` to the top level of the file, or "
                    "use a `let`."};
  case unbuilt::membership:
    return {.what = "testing for a value with `in`",
            .help = "Look for the value in a loop. For a range, compare with "
                    "both ends, like `a <= x and x < b`."};
  case unbuilt::nested_declaration:
    return {.what = "a declaration inside a function",
            .help = "Move the declaration out of the function."};
  case unbuilt::open_range:
    return {.what = "a range without both ends",
            .help = "Write both ends, like `0..n`. To count without an end, "
                    "use a `while` loop."};
  case unbuilt::owned_alternatives:
    return {.what = "a `|` that binds a name in a value that needs "
                    "a drop",
            .help = "Write one arm for each alternative."};
  case unbuilt::owned_array_iteration:
    return {.what = "a `for` loop over an array or a slice whose elements "
                    "need a drop",
            .help = "Use a `list`, or loop over the positions, like "
                    "`for i in 0..2`, and read `xs[i]`."};
  case unbuilt::owned_array_pattern:
    return {.what = "an array pattern on elements that need a drop",
            .help = "Match a reference to the array, like `match "
                    "&xs`, or read the elements by index."};
  case unbuilt::owned_array_task_result:
    return {.what = "a task whose result holds an array of elements "
                    "that need a drop",
            .help = "Return a `list` of the elements."};
  case unbuilt::owned_element_write:
    return {.what = "writing an array element that needs a drop",
            .help = "Use a `list`, whose elements can be replaced."};
  case unbuilt::owned_part_test:
    return {.what = "this pattern on a value that needs a drop",
            .help = "Match a reference, like `match &x`, or bind "
                    "the value to a name and test its parts with "
                    "`if`."};
  case unbuilt::pipe:
    return {.what = "the operator `|` between two values",
            .help = "Call the function that does the same work."};
  case unbuilt::range_value_index:
    return {.what = "an index that is a range held in a variable",
            .help = "Write the range in the brackets, like "
                    "`xs[r.start..r.end]`."};
  case unbuilt::range_value_loop:
    return {.what = "a `for` loop over a range held in a variable",
            .help = "Write the range in the loop, like "
                    "`for i in r.start..r.end`."};
  case unbuilt::self_by_value:
    return {.what = "a method that takes `self` by value",
            .help = "Write `self` to read the value or `mut self` to change "
                    "it, or take the value as a parameter of a function."};
  case unbuilt::sequence_pattern:
    return {.what = "an array pattern on a list or a slice",
            .help = "Compare the length with an `if`, and read the "
                    "elements by index."};
  case unbuilt::static_expression:
    return {.what = "a `static` expression in a function",
            .help = "Write the value as a `static let` at the top of the file, "
                    "and use its name."};
  case unbuilt::static_function_value:
    return {.what = "a `static let` that holds a function",
            .help = "Name the function where it is used, or pass it as an "
                    "argument."};
  case unbuilt::static_reference_read:
    return {.what = "reading this `static let` while the program runs",
            .help = "Run-time code reads a static made of numbers, booleans, "
                    "strings, arrays, lists, tuples, structs and variants. "
                    "Read any other from compile-time code, or make it a "
                    "`let` in the function."};
  case unbuilt::too_many_alternatives:
    return {.what = "a pattern whose `|`s combine into this many alternatives",
            .help = "Split it into several arms, or match the inner value in "
                    "a nested `match`."};
  case unbuilt::trait_object:
    return {.what = "`unique[...]`, a value of any type that implements a "
                    "trait,",
            .help = "Use a type parameter with a bound, or a sum type that "
                    "lists the types."};
  case unbuilt::unnamed_coroutine:
    return {.what = "`get()` or `next()` on a task or a generator that has "
                    "no name",
            .help = "Bind it to a name first, like `let t = work()`, and "
                    "call the method on the name."};
  case unbuilt::yield_in_expression:
    return {.what = "a `yield` inside another expression",
            .help = "Write the `yield` as a statement of its own."};
  }
  std::unreachable();
}

} // namespace cinder::core
