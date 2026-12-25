#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// Declarations the cells use, after the ones every program has.
constexpr auto k_uses = std::string_view{R"(
def wrap[T](x: T) -> box[T]:
    return box { v: x }
def pick_first[T](a: T, b: T) -> T:
    return a
def pick_last[T](a: T, b: T) -> T:
    return b
type maker[T] = { v: T }
extend[T] maker[T]:
    def make(x: T) -> box[T]:
        return box { v: x }
    def echo[U](self, x: U) -> U:
        return x
def total[C, E](xs: C, z: E) -> E where C: into_iterator[E], E: add + copy:
    var sum = z
    for x in xs:
        sum = sum + x
    return sum
def total_after[E, C](z: E, xs: C) -> E where C: into_iterator[E], E: add + copy:
    return total(xs, z)
extend[T] maker[T]:
    def total_of[C, E](self, xs: C, z: E) -> E where C: into_iterator[E], E: add + copy:
        return total(xs, z)
    def total_from[C, E](xs: C, z: E) -> E where C: into_iterator[E], E: add + copy:
        return total(xs, z)
)"};

/// A literal and a type it can have that is not the one it has with nothing
/// said. `read` takes the 5 it starts with out of a value `{r}` of that type.
struct typed_literal {
  std::string_view name;
  std::string_view type;
  std::string_view text;
  std::string_view read;
};

const auto k_literals = std::vector<typed_literal>{
    {"integer", "int64", "5", "({r} as int32)"},
    {"float", "float32", "5.5", "({r} as int32)"},
    {"negative_float", "float32", "-5.5", "(-{r} as int32)"},
    {"integer_as_float", "float32", "5", "({r} as int32)"},
    {"array", "array[int32, 2]", "[5, 6]", "{r}[0]"},
    {"wide_array", "array[int64, 2]", "[5, 6]", "({r}[0] as int32)"},
    {"float_array", "array[float32, 2]", "[5.5, 6]", "({r}[0] as int32)"},
    {"fill", "array[int32, 2]", "[5; 2]", "{r}[1]"},
    {"list_of_arrays", "list[array[int32, 1]]", "[[5], [6]]", "{r}[0][0]"},
    {"array_of_lists", "array[list[int32], 2]", "[[5], [6]]", "{r}[0][0]"},
};

/// An expression the literal `{v}` is part of, with a type `{t}` is part of.
/// `{r}` in `read` is a value of it.
struct holder {
  std::string_view name;
  std::string_view expression;
  std::string_view type;
  std::string_view read;
};

const auto k_holders = std::vector<holder>{
    {"itself", "{v}", "{t}", "{r}"},
    {"generic_call", "same({v})", "{t}", "{r}"},
    {"wrapping_call", "wrap({v})", "box[{t}]", "{r}.v"},
    {"call_in_call", "wrap(same({v}))", "box[{t}]", "{r}.v"},
    {"static_method", "maker.make({v})", "box[{t}]", "{r}.v"},
    {"method", "maker { v: 1 }.echo({v})", "{t}", "{r}"},
    {"literal_struct", "box { v: {v} }", "box[{t}]", "{r}.v"},
    {"option_in_call", "wrap(@some({v}))", "box[option[{t}]]",
     "({r}.v or else return 0)"},
    {"tuple_in_call", "same((1, {v}))", "(int32, {t})", "{r}.1"},
    {"branch_in_call", "same(if one == 1: {v} else: {v})", "{t}", "{r}"},
};

/// A place that says what the type of `{e}` is. `{read}` gives the 5.
struct typed_place {
  std::string_view name;
  std::string_view program;
};

const auto k_places = std::vector<typed_place>{
    {"annotated", R"(
pub def answer() -> int32:
    let one = 1
    let r: {type} = {e}
    return {read}
)"},
    {"argument", R"(
def take(r: {type}) -> int32:
    return {read}
pub def answer() -> int32:
    let one = 1
    return take({e})
)"},
    {"returned", R"(
def give(one: int32) -> {type}:
    return {e}
pub def answer() -> int32:
    let r = give(1)
    return {read}
)"},
    {"assigned", R"(
def start(one: int32) -> {type}:
    return {e}
pub def answer() -> int32:
    let one = 1
    var r = start(1)
    r = {e}
    return {read}
)"},
    {"beside_first", R"(
def start(one: int32) -> {type}:
    return {e}
pub def answer() -> int32:
    let one = 1
    let r = pick_last(start(1), {e})
    return {read}
)"},
    {"beside_last", R"(
def start(one: int32) -> {type}:
    return {e}
pub def answer() -> int32:
    let one = 1
    let r = pick_first({e}, start(1))
    return {read}
)"},
};

/// A call of a function in which the bound on one argument says what the type
/// of another is. `{z}` is that other argument.
struct bound_call {
  std::string_view name;
  std::string_view expression;
};

const auto k_bound_calls = std::vector<bound_call>{
    {"after", "total(xs, {z})"},
    {"before", "total_after({z}, xs)"},
    {"method", "maker { v: 1 }.total_of(xs, {z})"},
    {"static_method", "maker[int32].total_from(xs, {z})"},
    {"nested", "total(xs, same({z}))"},
    // Another argument states it, after a bound has not.
    {"beside", "(xs[0] + xs[1] + pick_last(xs[0], {z}))"},
};

/// The type of the elements, and what is written for them.
struct element {
  std::string_view name;
  std::string_view type;
  std::string_view values; ///< Their sum is 3.
};

const auto k_elements = std::vector<element>{
    {"int64", "int64", "[1, 2]"},
    {"uint8", "uint8", "[1, 2]"},
    {"float32", "float32", "[1.5, 1.5]"},
    {"parameter", "T", "[1, 2]"},
};

/// How `{z}`, a 2, is written.
struct start {
  std::string_view name;
  std::string_view setup;
  std::string_view text;
};

const auto k_starts = std::vector<start>{
    {"literal", "", "2"},
    {"sum", "", "1 + 1"},
    {"name", "let z = 2", "z"},
    {"call", "let z = same(same(2))", "z"},
    {"static_call", "let z = maker.make(2)", "z.v"},
    {"method_call", "let z = maker { v: true }.echo(2)", "z"},
};

} // namespace

// Literals whose type comes from somewhere else in the same statement: each
// literal inside each expression in each place that states a type, and number
// literals whose type the bound of another argument states.
auto literal_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &literal : k_literals) {
    for (const auto &in : k_holders) {
      const auto expression = fill(in.expression, {{"v", literal.text}});
      const auto type = fill(in.type, {{"t", literal.type}});
      const auto part = fill(in.read, {{"r", "r"}});
      const auto read = fill(literal.read, {{"r", part}});
      for (const auto &place : k_places) {
        cells.push_back(
            {.name = std::format("literal/{}/{}/{}", literal.name, in.name,
                                 place.name),
             .program = program_of(std::string(k_uses) +
                                   fill(place.program, {{"type", type},
                                                        {"e", expression},
                                                        {"read", read}})),
             .result = 5});
      }
    }
  }
  for (const auto &call : k_bound_calls) {
    for (const auto &of : k_elements) {
      const auto generic = of.type == "T";
      for (const auto &from : k_starts) {
        const auto expression = fill(call.expression, {{"z", from.text}});
        cells.push_back(
            {.name = std::format("bound/{}/{}/{}", call.name, of.name,
                                 from.name),
             .program = program_of(
                 std::string(k_uses) +
                 fill(R"(
def run{params}(xs: list[{type}]) -> int32:
    {setup}
    return {expression} as int32
pub def answer() -> int32:
    let xs: list[{given}] = {values}
    return run(xs)
)",
                      {{"params", generic ? "[T: numeric + copy]" : ""},
                       {"type", of.type},
                       {"given", generic ? "int64" : of.type},
                       {"setup", from.setup},
                       {"values", of.values},
                       {"expression", expression}})),
             .result = 5});
      }
    }
  }
  return cells;
}

} // namespace cinder::test_grid
