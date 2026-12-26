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
  /// Whether `p` is used where a reference to it would be another type.
  bool by_value = false;
  /// Whether it needs an array in `p`, which a literal with no type written is
  /// not.
  bool needs_array = false;
};

/// Whether the language allows `row` on the `p` of `state`.
auto allowed(const construct &row, const type_state &state) -> bool {
  const auto by_value =
      row.by_value || row.of.type == "{N}" || row.of.type == "int32";
  return applies(state, row.of) && !(row.moves && !state.can_move) &&
         !(row.needs_array && state.untyped) &&
         !(by_value && state.by_reference);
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
    {"bitwise_or", {"{N}", "3"}, "", "(p | 4){as}", 7},
    {"in_list", {"{N}", "3"}, "", "(if p in [4, 3]: 5 else: 6)", 5},
    {"in_range", {"{N}", "3"}, "", "(if p in 0..3: 6 else: 5)", 5},
    {"list_holds", {"list[{N}]", "[3, 4]"}, "", "(if 4 in p: 5 else: 6)", 5},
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
    {"for_loop_left_early",
     {"list[{N}]", "[3, 4, 9]"},
     "var total = 0\nfor e in p:\n    if total == 0:\n"
     "        total = 1\n        continue\n"
     "    total = total + e{as}\n    break",
     "total",
     5},
    {"for_iterator_reference",
     {"list[{N}]", "[3, 4, 1]"},
     "var ends = p.iter()\nvar total = 0\nfor e in &mut ends:\n"
     "    total = (*e){as}\n    if total == 4:\n        break\n"
     "for e in &mut ends:\n    total = total + (*e){as}",
     "total",
     5},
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
    {"let_else_panic",
     {"option[{N}]", "@some(3)"},
     "let @some(n) = p else:\n    panic(\"none\")",
     "n{as}",
     3},
    {"let_else_branches",
     {"option[{N}]", "@some(3)"},
     "let @some(n) = p else:\n    match 1:\n        1 => return 9\n"
     "        _ => panic(\"none\")",
     "n{as}",
     3},
    {"lambda_with_returns",
     {"({N}, {N})", "(3, 4)"},
     "let g = (k: int32) =>:\n    if k == 1:\n        return k\n"
     "    return p.1{as}",
     "g(2)",
     4},
    {"use_in_function",
     {"list[{N}]", "[4, 3]"},
     "use std.algo.sorted",
     "sorted(&p[0..2])[0]{as}",
     3},
    {"use_renamed_in_function",
     {"list[{N}]", "[4, 3]"},
     "use std.algo.{count as how_many}",
     "how_many(p.iter()) as int32",
     2},
    {"use_module_in_function",
     {"list[{N}]", "[4, 3]"},
     "use std.algo",
     "algo.sorted(&p[0..2])[1]{as}",
     4},
    {"match_tuple",
     {"({N}, {N})", "(3, 4)"},
     "let m = match p:\n    (3, n) => n{as}\n    _ => 9",
     "m",
     4},
    // Numbers and arrays whose literal fits more than one type. In a state
    // where `p` is a literal, the use is what says which number it is. An
    // array literal is a `list` there (`array_from_*` in `mistakes.cpp`).
    {"wide_argument", {"int64", "3"}, "", "from_wide(p)", 3, false, true},
    {"float_argument", {"float32", "3.5"}, "", "from_float(p)", 3, false, true},
    {"float_binary",
     {"float64", "3.5"},
     "",
     "((p + 0.5) as int32)",
     4,
     false,
     true},
    {"float_negate",
     {"float64", "3.0"},
     "",
     "(-p as int32 + 8)",
     5,
     false,
     true},
    {"float_compare",
     {"float32", "3.5"},
     "let limit: float32 = 3.5",
     "(if p == limit: 5 else: 6)",
     5,
     false,
     true},
    {"float_in_tuple",
     {"(float32, int32)", "(3.5, 4)"},
     "let (a, b) = p",
     "(from_float(a) + b)",
     7},
    {"float_in_option",
     {"option[float32]", "@some(3.5)"},
     "let m = match p:\n    @some(n) => from_float(n)\n    @none => 9",
     "m",
     3},
    {"float_generic_call",
     {"float32", "3.5"},
     "",
     "from_float(same(p))",
     3,
     false,
     true},
    {"array_argument",
     {"array[int32, 2]", "[3, 4]"},
     "",
     "from_array(p)",
     3,
     true,
     true,
     true},
    {"array_index", {"array[{N}, 2]", "[3, 4]"}, "", "p[1]{as}", 4},
    {"array_for_loop",
     {"array[{N}, 2]", "[3, 4]"},
     "var total = 0\nfor e in p:\n    total = total + e{as}",
     "total",
     7},
    {"array_generic_call",
     {"array[int32, 2]", "[3, 4]"},
     "",
     "from_array(same(p))",
     3,
     true,
     true,
     true},
    {"array_in_struct",
     {"box[array[int32, 2]]", "box { v: [3, 4] }"},
     "",
     "from_array(p.v)",
     3,
     true,
     false,
     true},
    {"array_in_tuple",
     {"(array[int32, 2], int32)", "([3, 4], 5)"},
     "",
     "from_array(p.0)",
     3,
     true,
     false,
     true},
    // An owned part taken from the result of a call.
    {"part_of_call",
     {"list[int32]", "[3, 4]"},
     "",
     "sum_of(beside_one(p).0)",
     7,
     true},
    {"part_of_function_value",
     {"list[int32]", "[3, 4]"},
     "let f = (y: list[int32]) => (y, 1)",
     "sum_of(f(p).0)",
     7,
     true},
};

/// Declarations the rows above use, after the ones every program has.
constexpr auto k_uses = std::string_view{R"(
def from_wide(x: int64) -> int32:
    return x as int32
def from_float(x: float32) -> int32:
    return x as int32
def from_array(x: array[int32, 2]) -> int32:
    return x[0]
def beside_one(x: list[int32]) -> (list[int32], int32):
    return (x, 1)
)"};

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
          .program =
              program_in_state(state, row.of, body) + std::string(k_uses),
          .result = row.result};
}

/// A value that needs a drop, made as the first part of an expression.
struct owned_part {
  std::string_view name;
  std::string_view text; ///< A `list[int32]` whose element is 1.
};

const auto k_owned_parts = std::vector<owned_part>{
    {"call", "ones()"},
    {"literal", "[1]"},
    {"local", "xs"},
    {"awaited", "(await ones_later())"},
};

/// A later part of the same expression that may leave the function or wait,
/// and what the function gives when it leaves.
struct leaving_part {
  std::string_view name;
  std::string_view text; ///< An `int32`, 5 when `o` is `@some(5)`.
  int without;           ///< The result, plus 1, when `o` is `@none`.
};

const auto k_leaving_parts = std::vector<leaving_part>{
    {"try", "o?", 1},
    {"return", "(o or else return @some(3))", 4},
    {"await", "(await five_later(o))", 7},
    {"await_try", "(await later(o))?", 1},
};

/// An expression made of an owned part `{first}` and then `{second}`, which
/// gives 6.
struct pairing {
  std::string_view name;
  std::string_view expression;
};

const auto k_pairings = std::vector<pairing>{
    {"arguments", "head_and({first}, {second})"},
    {"tuple", "({first}, {second}).1 + 1"},
    {"struct", "bag { v: {first}, n: {second} }.n + 1"},
    {"list", "[{first}, [{second}]][1][0] + 1"},
    {"operands", "{first}[0] + {second}"},
    {"borrowed", "head(&{first}) + {second}"},
    {"nested_call", "same(head_and({first}, same({second})))"},
};

constexpr auto k_ordered_program = std::string_view{R"(
def ones() -> list[int32]:
    return [1]
async def ones_later() -> list[int32]:
    return [1]
async def later(o: option[int32]) -> option[int32]:
    return o
async def five_later(o: option[int32]) -> int32:
    return 5
def head(xs: &list[int32]) -> int32:
    return xs[0]
def head_and(xs: list[int32], n: int32) -> int32:
    return xs[0] + n
{async}def run(o: option[int32]) -> option[int32]:
    let xs = [1]
    {body}
pub {async}def answer() -> int32:
    let given = {await}run(@some(5))
    let missing = {await}run(@none)
    var total = 0
    if let @some(n) = given:
        total = n * 10
    if let @some(n) = missing:
        total = total + n + 1
    else:
        total = total + 1
    return total
)"};

/// Every owned part followed by every leaving part, in every pairing, as a
/// `let` and as the returned value, in a function and in a task.
auto ordered_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &pair : k_pairings) {
    for (const auto &first : k_owned_parts) {
      for (const auto &second : k_leaving_parts) {
        const auto value = fill(
            pair.expression, {{"first", first.text}, {"second", second.text}});
        for (const auto in_task : {false, true}) {
          if (!in_task && value.contains("await")) {
            continue;
          }
          for (const auto returned : {false, true}) {
            const auto body =
                returned ? std::format("return @some({})", value)
                         : std::format("let r = {}\nreturn @some(r)", value);
            cells.push_back(
                {.name =
                     std::format("ordered/{}/{}_{}/{}{}", pair.name, first.name,
                                 second.name, in_task ? "task" : "function",
                                 returned ? "_return" : "_let"),
                 .program = program_of(fill(
                     k_ordered_program, {{"body", body},
                                         {"async", in_task ? "async " : ""},
                                         {"await", in_task ? "await " : ""}})),
                 .result = 60 + second.without});
          }
        }
      }
    }
  }
  return cells;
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
  // Again with another value alive that needs a drop, so that leaving the
  // body has work to do after the expression.
  for (const auto &row : k_constructs) {
    const auto setup = std::format("let kept = [9]{}{}",
                                   row.setup.empty() ? "" : "\n", row.setup);
    auto beside = row;
    beside.setup = setup;
    for (const auto &at : k_positions) {
      if (!(row.moves && at.repeats)) {
        cells.push_back(make_cell("beside", at.name, beside, at, plain_state));
      }
    }
    for (const auto &function : k_function_positions) {
      if (function.name != "one_line") {
        const auto at =
            position{.name = function.name, .body = "{setup}\n{expression}"};
        cells.push_back(make_cell("beside", at.name, beside, at, function));
      }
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
  for (auto &made : ordered_cells()) {
    cells.push_back(std::move(made));
  }
  return cells;
}

} // namespace cinder::test_grid
