#include "src/core/unbuilt.h"

#include <utility>

namespace cinder::core {

auto describe(unbuilt feature) -> unbuilt_feature {
  switch (feature) {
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
  case unbuilt::compound_index_set:
    return {.what = "`v[i] op= x` through an `index_set` impl",
            .help = "Write `v[i] = v[i] op x`, or add an `index_mut` impl."};
  case unbuilt::float128:
    return {.what = "`float128`", .help = "Use `float64`."};
  case unbuilt::local_static:
    return {.what = "a `static let` inside a function",
            .help = "Move the `static let` out of the function, or use a "
                    "`let`."};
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
  case unbuilt::pipe:
    return {.what = "the operator `|` between two values",
            .help = "Call the function that does the same work."};
  case unbuilt::range_value_index:
    return {.what = "an index that is a range held in a variable",
            .help = "Write the range in the brackets, like "
                    "`xs[r.start..r.end]`."};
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
  case unbuilt::yield_in_expression:
    return {.what = "a `yield` inside another expression",
            .help = "Write the `yield` as a statement of its own."};
  }
  std::unreachable();
}

} // namespace cinder::core
