#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// A use of the value `p` that gives an integer. `{as}` marks where a generic
/// state must convert the `T` it reads to `int32`.
struct construct {
  std::string_view name;
  subject of;
  std::string_view setup;      ///< Statements before `expression`, if any.
  std::string_view expression; ///< Has type `int32`.
  int result;                  ///< What `expression` must give.
  bool moves = false;          ///< Whether it moves `p`, or a part of it.
};

/// Whether the language allows `row` on the `p` of `state`.
auto allowed(const construct &row, const type_state &state) -> bool {
  const auto is_integer = row.of.type == "{N}" || row.of.type == "int32";
  return applies(state, row.of) && !(row.moves && !state.can_move) &&
         !(is_integer && state.by_reference);
}

const auto k_constructs = std::vector<construct>{
    {"tuple_field", {"({N}, {N})", "(3, 4)"}, "", "p.0{as}", 3},
    {"nested_tuple_field",
     {"(({N}, {N}), {N})", "((3, 4), 5)"},
     "",
     "p.0.1{as}",
     4},
    {"struct_field", {"pt", "pt { a: 3, b: 4 }"}, "", "p.a", 3},
    {"generic_struct_field", {"box[{N}]", "box { v: 3 }"}, "", "p.v{as}", 3},
    {"field_beside_list", {"bag", "bag { v: [1], n: 3 }"}, "", "p.n", 3},
    {"index", {"list[{N}]", "[3, 4]"}, "", "p[0]{as}", 3},
    {"slice", {"list[{N}]", "[3, 4, 5]"}, "", "p[1..3].len() as int32", 2},
    {"builtin_method", {"list[{N}]", "[3, 4]"}, "", "p.len() as int32", 2},
    {"user_method", {"box[{N}]", "box { v: 3 }"}, "", "p.get(){as}", 3},
    {"call", {"fn(int32) -> int32", "inc"}, "", "p(2)", 3},
    {"call_of_tuple_element",
     {"(fn(int32) -> int32, {N})", "(inc, 4)"},
     "",
     "p.0(2)",
     3},
    {"generic_call", {"{N}", "3"}, "", "same(p){as}", 3},
    {"move_into_call", {"list[int32]", "[3, 4]"}, "", "sum_of(p)", 7, true},
    {"binary", {"{N}", "3"}, "", "(p + 1){as}", 4},
    {"negate", {"int32", "3"}, "", "(-p + 8)", 5},
    {"compare", {"{N}", "3"}, "", "(if p == 3: 5 else: 6)", 5},
    {"compare_tuples",
     {"({N}, {N})", "(3, 4)"},
     "",
     "(if p == (3, 4): 5 else: 6)",
     5},
    {"or_else", {"option[{N}]", "@some(3)"}, "", "(p or else 0){as}", 3},
    {"interpolation",
     {"{N}", "3"},
     "let s = \"{p}{p}\"",
     "s.len() as int32",
     2},
    {"compound_assignment", {"{N}", "3"}, "var q = p\nq += 1", "q{as}", 4},
    {"let_tuple", {"({N}, {N})", "(3, 4)"}, "let (a, b) = p", "(a + b){as}", 7},
    {"for_loop",
     {"list[{N}]", "[3, 4]"},
     "var total = 0\nfor e in p:\n    total = total + e{as}",
     "total",
     7},
    {"for_loop_names",
     {"list[({N}, {N})]", "[(3, 4)]"},
     "var total = 0\nfor a, b in p:\n    total = total + a{as} + b{as}",
     "total",
     7,
     true},
    {"for_range",
     {"int32", "3"},
     "var total = 0\nfor i in 0..p:\n    total = total + i",
     "total",
     3},
    {"comprehension",
     {"list[{N}]", "[3, 4]"},
     "let ys = for e in p => e{as} + 1",
     "ys[1]",
     5},
    {"capture", {"({N}, {N})", "(3, 4)"}, "let g = () => p.1{as}", "g()", 4},
    {"match_option",
     {"option[{N}]", "@some(3)"},
     "let m = match p:\n    @some(n) => n{as}\n    @none => 9",
     "m",
     3},
    {"match_tuple",
     {"({N}, {N})", "(3, 4)"},
     "let m = match p:\n    (3, n) => n{as}\n    _ => 9",
     "m",
     4},
};

/// A place an expression can stand. `body` uses the construct's `{setup}` and
/// `{expression}` and returns the expression's value.
struct position {
  std::string_view name;
  std::string_view body;
  /// Whether the expression may run again, so that it cannot move `p`.
  bool repeats = false;
};

const auto k_positions = std::vector<position>{
    {"operand", R"({setup}
var t = 0
t = t + {expression}
return t)"},
    {"let", R"({setup}
let r = {expression}
return r)"},
    {"return", R"({setup}
return {expression})"},
    {"argument", R"({setup}
return same({expression}))"},
    {"if_branch", R"({setup}
var choice = 1
return if choice == 1: {expression} else: 9)"},
    {"match_arm", R"({setup}
var choice = 1
return match choice:
    1 => {expression}
    _ => 9)"},
    {"tuple_element", R"({setup}
let r = (1, {expression})
return r.1)"},
    {"struct_field", R"({setup}
let r = pt { a: 1, b: {expression} }
return r.b)"},
    {"list_element", R"({setup}
let r = [1, {expression}]
return r[1])"},
    {"variant_payload", R"({setup}
let r = @some({expression})
return r or else 9)"},
    {"compound_right", R"({setup}
var t = 1
t += {expression}
return t - 1)"},
    {"range_bound", R"({setup}
var t = 0
for i in 0..{expression}:
    t = t + 1
return t)"},
    {"condition", R"({setup}
var t = 0
while t < {expression}:
    t = t + 1
return t)",
     true},
    {"interpolated", R"({setup}
let s = "{{expression}}"
return match s.as_str():
    "2" => 2
    "3" => 3
    "4" => 4
    "5" => 5
    "7" => 7
    _ => 9)"},
    {"lambda_result", R"({setup}
let g = () => {expression}
return g())",
     true},
    {"lambda_return", R"({setup}
let g = () -> int32 =>:
    return {expression}
return g())",
     true},
};

/// Positions that are the end of a function's body, so the whole function is
/// written here. Used with a by-value parameter `p`.
const auto k_function_positions = std::vector<type_state>{
    {.name = "tail", .program = R"(
def run(p: {type}) -> int32:
    {body}
pub def answer() -> int32:
    return run({value})
)"},
    {.name = "inferred_tail", .program = R"(
def run(p: {type}):
    {body}
pub def answer() -> int32:
    return run({value})
)"},
    {.name = "one_line", .program = R"(
def run(p: {type}) -> int32: {body}
pub def answer() -> int32:
    return run({value})
)"},
    {.name = "task_tail", .program = R"(
async def run(p: {type}) -> int32:
    {body}
pub async def answer() -> int32:
    return await run({value})
)"},
};

auto make_cell(std::string_view plane, std::string_view column,
               const construct &row, const position &at,
               const type_state &state) -> cell {
  const auto body =
      fill(at.body, {{"setup", row.setup}, {"expression", row.expression}});
  return {.name = std::format("{}/{}/{}", plane, row.name, column),
          .program = program_in_state(state, row.of, body),
          .result = row.result};
}

} // namespace

// A cell varies two of the three axes and keeps the third at its plainest
// entry: every construct in every state, every construct in every position,
// and every position in every state. The full product would be ten times
// larger, for bugs that need three things at once.
auto construct_cells() -> std::vector<cell> {
  const auto &plain_position = k_positions.front();
  const auto &plain_state = find_state("parameter");
  const auto &plain_construct = k_constructs.front();
  auto cells = std::vector<cell>{};

  for (const auto &row : k_constructs) {
    for (const auto &state : type_states()) {
      if (allowed(row, state)) {
        cells.push_back(
            make_cell("state", state.name, row, plain_position, state));
      }
    }
    for (const auto &at : k_positions) {
      if (&at != &plain_position && !(row.moves && at.repeats)) {
        cells.push_back(make_cell("position", at.name, row, at, plain_state));
      }
    }
    for (const auto &function : k_function_positions) {
      // One line has no room for statements before the expression.
      if (function.name == "one_line" && !row.setup.empty()) {
        continue;
      }
      const auto at =
          position{.name = function.name, .body = "{setup}\n{expression}"};
      cells.push_back(make_cell("position", at.name, row, at, function));
    }
  }
  for (const auto &at : k_positions) {
    for (const auto &state : type_states()) {
      if (&at != &plain_position && &state != &plain_state) {
        auto made =
            make_cell("position", state.name, plain_construct, at, state);
        made.name = std::format("position_state/{}/{}", at.name, state.name);
        cells.push_back(std::move(made));
      }
    }
  }
  return cells;
}

} // namespace cinder::test_grid
