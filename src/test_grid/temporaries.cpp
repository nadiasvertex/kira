#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// An expression whose value owns something: a `list[int32]` with elements 3
/// and 4. `xs` is such a list, and `f` a closure that gives a pair of one.
struct source {
  std::string_view name;
  std::string_view expression;
  bool in_task = false;
};

const auto k_sources = std::vector<source>{
    {"name", "xs"},
    {"call", "same(xs)"},
    {"part_of_call", "beside_one(xs).0"},
    {"field_of_call", "in_bag(xs).v"},
    {"part_of_function_value", "f(xs).0"},
    {"part_of_method", "maker { n: 1 }.pair(xs).0"},
    {"part_of_literal", "(xs, 1).0"},
    {"part_of_part", "((xs, [5]), 1).0.0"},
    {"part_beside_owned", "([5], xs).1"},
    {"or_else", "(perhaps(xs) or else [5])"},
    {"try", "perhaps(xs)?"},
    {"part_of_try", "perhaps((xs, 1))?.0"},
    {"conditional", "(if xs.len() == 2: xs else: [5])"},
    {"part_of_conditional", "(if xs.len() == 2: (xs, 1) else: ([5], 2)).0"},
    {"awaited", "(await later(xs))", true},
    {"part_of_awaited", "(await later((xs, 1))).0", true},
};

/// A place that takes the value. The body gives 7, the sum of the elements,
/// in an option. `{value}` is the expression.
struct sink {
  std::string_view name;
  std::string_view body;
};

const auto k_sinks = std::vector<sink>{
    {"let", "let r = {value}\nreturn @some(sum_of(r))"},
    {"assign", "var r = [1]\nr = {value}\nreturn @some(sum_of(r))"},
    {"argument", "return @some(sum_of({value}))"},
    {"borrowed_argument", "return @some(sum_in(&{value}))"},
    {"method", "return @some({value}[0] + 4)"},
    {"tuple_element", "let r = ({value}, 1)\nreturn @some(sum_of(r.0))"},
    {"struct_field",
     "let r = bag { v: {value}, n: 1 }\nreturn @some(sum_of(r.v))"},
    {"list_element", "let r = [{value}]\nreturn @some(sum_in(&r[0]))"},
    {"payload", "let r = @some({value})\nreturn @some(sum_of(r or else [1]))"},
    {"loop", "var t = 0\nfor e in {value}:\n    t = t + e\nreturn @some(t)"},
    {"for_left_early",
     "var t = 0\nfor e in {value}:\n    t = t + e\n    if t == 7:\n"
     "        return @some(t)\nreturn @none"},
    {"left_by_break",
     "while true:\n    let k = ({value}, nothing() or else break)\n"
     "    return @some(k.1)\nreturn @some(7)"},
    {"before_a_return",
     "return @some(sum_and({value}, perhaps(0) or else return @none))"},
    {"unused", "let r = 7\n{value}\nreturn @some(r)"},
    {"skipped", "let _ = {value}\nreturn @some(7)"},
};

/// What surrounds the body. `{expected}` is `run(..)`'s result.
struct surrounding {
  std::string_view name;
  std::string_view before; ///< Statements before the body.
};

const auto k_surroundings = std::vector<surrounding>{
    {"alone", ""},
    {"beside_owned", "let kept = [9]"},
};

constexpr auto k_program = std::string_view{R"(
type maker = { n: int32 }
extend maker:
    def pair[X](self, x: X) -> (X, int32): (x, self.n)
def beside_one(x: list[int32]) -> (list[int32], int32):
    return (x, 1)
def in_bag(x: list[int32]) -> bag:
    return bag { v: x, n: 1 }
def perhaps[X](x: X) -> option[X]:
    return @some(x)
async def later[X](x: X) -> X:
    return x
def nothing() -> option[int32]:
    return @none
def sum_and(xs: list[int32], n: int32) -> int32:
    return xs[0] + xs[1] + n
def sum_in(xs: &list[int32]) -> int32:
    return xs[0] + xs[1]
{async}def run(xs: list[int32]) -> option[int32]:
    {closure}
    {before}
    {body}
pub {async}def answer() -> int32:
    return ({await}run([3, 4])) or else 0
)"};

/// The value is what the function returns, whole.
constexpr auto k_returning_program = std::string_view{R"(
type maker = { n: int32 }
extend maker:
    def pair[X](self, x: X) -> (X, int32): (x, self.n)
def beside_one(x: list[int32]) -> (list[int32], int32):
    return (x, 1)
def in_bag(x: list[int32]) -> bag:
    return bag { v: x, n: 1 }
def perhaps[X](x: X) -> option[X]:
    return @some(x)
async def later[X](x: X) -> X:
    return x
{async}def run(xs: list[int32]) -> {result}:
    {closure}
    {before}
    {body}
pub {async}def answer() -> int32:
    return sum_of({await}run([3, 4]){after})
)"};

} // namespace

// Every way to make an owned value, in every place that takes one, alone and
// with another value alive that needs a drop.
auto temporary_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  const auto closure_of = [](const source &from) -> std::string_view {
    return from.expression.starts_with("f(")
               ? "let f = (y: list[int32]) => (y, 1)"
               : "";
  };
  for (const auto &from : k_sources) {
    for (const auto &around : k_surroundings) {
      for (const auto &to : k_sinks) {
        cells.push_back(
            {.name = std::format("temporary/{}/{}_{}", from.name, to.name,
                                 around.name),
             .program = program_of(
                 fill(k_program,
                      {{"closure", closure_of(from)},
                       {"before", around.before},
                       {"body", fill(to.body, {{"value", from.expression}})},
                       {"async", from.in_task ? "async " : ""},
                       {"await", from.in_task ? "await " : ""}})),
             .result = 7});
      }
      // A `?` can only leave a function that returns an option.
      const auto tries = from.expression.contains("?");
      for (const auto returned : {false, true}) {
        const auto value = tries ? std::format("@some({})", from.expression)
                                 : std::string(from.expression);
        cells.push_back(
            {.name = std::format("temporary/{}/{}_{}", from.name,
                                 returned ? "return" : "tail", around.name),
             .program = program_of(fill(
                 k_returning_program,
                 {{"closure", closure_of(from)},
                  {"before", around.before},
                  {"body", (returned ? "return " : "") + value},
                  {"result", tries ? "option[list[int32]]" : "list[int32]"},
                  {"after", tries ? " or else [1]" : ""},
                  {"async", from.in_task ? "async " : ""},
                  {"await", from.in_task ? "await " : ""}})),
             .result = 7});
      }
    }
  }
  return cells;
}

} // namespace cinder::test_grid
