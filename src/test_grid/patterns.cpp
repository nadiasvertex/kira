#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

struct pattern {
  std::string_view name;
  subject of;               ///< A value the pattern matches.
  std::string_view text;    ///< The pattern.
  std::string_view matched; ///< An `int32` read from the names it binds: 5.
  /// A value of the type that the pattern does not match. Empty for a pattern
  /// that always matches, which may also stand where nothing else is tried.
  std::string_view other;
};

const auto k_patterns = std::vector<pattern>{
    {"name", {"int32", "5"}, "n", "n", ""},
    {"wildcard", {"int32", "5"}, "_", "5", ""},
    {"literal", {"int32", "5"}, "5", "5", "6"},
    {"range", {"int32", "5"}, "1..9", "5", "9"},
    {"literal_alternatives", {"int32", "5"}, "4 | 5", "5", "6"},
    {"negative_literal", {"int32", "-5"}, "-5", "5", "5"},
    {"negative_range", {"int32", "-5"}, "-9..-4", "5", "-4"},
    {"negative_closed_range", {"int32", "-5"}, "-9..=-5", "5", "-4"},
    {"range_across_zero", {"int32", "-1"}, "-1..2", "5", "-2"},
    {"range_alternatives", {"int32", "-5"}, "-9..-4 | 1..3", "5", "3"},
    {"negative_float", {"float64", "-1.5"}, "-1.5", "5", "1.5"},
    {"negative_float_range", {"float64", "-1.5"}, "-2.0..=-1.0", "5", "-0.5"},
    {"negative_small", {"int8", "-128"}, "-128", "5", "-127"},
    {"negative_wide",
     {"int128", "int128(-170141183460469231731687303715884105728)"},
     "..-170141183460469231731687303715884105727",
     "5",
     "int128(-1)"},
    {"nested_negative",
     {"option[int64]", "@some(-5)"},
     "@some(-5)",
     "5",
     "@some(5)"},
    {"str_literal", {"str", "\"ab\""}, "\"ab\"", "5", "\"b\""},
    {"bool", {"bool", "true"}, "true", "5", "false"},
    {"char", {"char", "'a'"}, "'a'", "5", "'b'"},
    {"unit", {"unit", "()"}, "unit", "5", ""},
    {"tuple", {"(int32, int32)", "(1, 5)"}, "(a, n)", "n", ""},
    {"tuple_test", {"(int32, int32)", "(1, 5)"}, "(1, n)", "n", "(2, 5)"},
    {"tuple_alternatives",
     {"(int32, int32)", "(2, 5)"},
     "(1 | 2, n)",
     "n",
     "(3, 5)"},
    {"tuple_name_alternatives",
     {"(int32, int32)", "(5, 1)"},
     "(1, n) | (n, 1)",
     "n",
     "(2, 3)"},
    {"tuple_owned_alternatives",
     {"(list[int32], int32)", "([5], 2)"},
     "(xs, 1 | 2)",
     "xs[0]",
     "([5], 3)"},
    {"tuple_owned",
     {"(list[int32], int32)", "([5], 1)"},
     "(xs, a)",
     "xs[0]",
     ""},
    {"tuple_owned_test",
     {"(list[int32], int32)", "([5], 1)"},
     "(xs, 1)",
     "xs[0]",
     "([5], 2)"},
    {"tuple_owned_skipped",
     {"(list[int32], int32)", "([1], 5)"},
     "(_, 5)",
     "5",
     "([1], 6)"},
    {"struct", {"pt", "pt { a: 1, b: 5 }"}, "{a, b}", "b", ""},
    {"struct_test",
     {"pt", "pt { a: 1, b: 5 }"},
     "{a: 1, b}",
     "b",
     "pt { a: 2, b: 5 }"},
    {"struct_owned", {"bag", "bag { v: [5], n: 1 }"}, "{v, n}", "v[0]", ""},
    {"struct_owned_test",
     {"bag", "bag { v: [5], n: 1 }"},
     "{n: 1, ..}",
     "5",
     "bag { v: [5], n: 2 }"},
    {"array", {"array[int32, 2]", "[1, 5]"}, "[a, n]", "n", ""},
    {"array_test", {"array[int32, 2]", "[1, 5]"}, "[1, n]", "n", "[2, 5]"},
    {"array_owned",
     {"array[list[int32], 2]", "[[1], [5]]"},
     "[a, b]",
     "b[0]",
     ""},
    {"array_owned_test",
     {"array[option[list[int32]], 2]", "[@some([1]), @some([5])]"},
     "[_, @some(b)]",
     "b[0]",
     "[@some([1]), @none]"},
    {"list", {"list[int32]", "[1, 5]"}, "[1, n]", "n", "[1]"},
    {"list_owned",
     {"list[list[int32]]", "[[1], [5]]"},
     "[_, b]",
     "b[0]",
     "[[1]]"},
    {"variant_owned_alternatives",
     {"sm", "@own([5])"},
     "@left(n) | @own([n])",
     "n",
     "@own([5, 6])"},
    {"variant", {"sm", "@left(5)"}, "@left(n)", "n", "@right(5)"},
    {"variant_literal", {"sm", "@left(1)"}, "@left(1)", "5", "@left(2)"},
    {"variant_owned", {"sm", "@own([5])"}, "@own(xs)", "xs[0]", "@left(5)"},
    {"variant_alternatives",
     {"sm", "@right(5)"},
     "@left(n) | @right(n)",
     "n",
     "@own([5])"},
    {"variant_every_alternative",
     {"result[int32, int32]", "@err(5)"},
     "@ok(n) | @err(n)",
     "n",
     ""},
    {"nested_variant",
     {"option[option[int32]]", "@some(@some(5))"},
     "@some(@some(n))",
     "n",
     "@some(@none)"},
    {"nested_tuple",
     {"option[(int32, int32)]", "@some((1, 5))"},
     "@some((1, n))",
     "n",
     "@some((2, 5))"},
    {"nested_tuple_owned",
     {"option[(list[int32], int32)]", "@some(([5], 1))"},
     "@some((xs, 1))",
     "xs[0]",
     "@some(([5], 2))"},
    {"nested_struct_owned",
     {"option[bag]", "@some(bag { v: [5], n: 1 })"},
     "@some({v, n})",
     "v[0]",
     "@none"},
    {"nested_alternatives",
     {"option[sm]", "@some(@right(5))"},
     "@some(@left(n) | @right(n))",
     "n",
     "@some(@own([5]))"},
    {"as_name",
     {"option[int32]", "@some(5)"},
     "@some(n) as whole",
     "n",
     "@none"},
};

/// A construct that takes a pattern. Its holes are {type}, {value}, {pattern}
/// and
struct context {
  std::string_view name;
  std::string_view program;
};

/// Contexts with somewhere to go when the pattern does not match: they return
/// 9 then, and take every pattern.
const auto k_refutable = std::vector<context>{
    {"match", R"(
def run(p: {type}) -> int32:
    return match p:
        {pattern} => {matched}
        _ => 9
pub def answer() -> int32:
    return run({value})
)"},
    {"match_reference", R"(
def run(p: &{type}) -> int32:
    return match p:
        {pattern} => {matched}
        _ => 9
pub def answer() -> int32:
    let v: {type} = {value}
    return run(&v)
)"},
    {"match_guard", R"(
def run(p: {type}, g: bool) -> int32:
    return match p:
        {pattern} if g => {matched}
        _ => 9
pub def answer() -> int32:
    return run({value}, true)
)"},
    {"match_temporary", R"(
def make() -> {type}:
    return {value}
pub def answer() -> int32:
    return match make():
        {pattern} => {matched}
        _ => 9
)"},
    {"match_implicit", R"(
def run(p):
    return match p:
        {pattern} => {matched}
        _ => 9
pub def answer() -> int32:
    let v: {type} = {value}
    return run(v)
)"},
    {"match_late", R"(
pub def answer() -> int32:
    var x = @none
    for i in 0..2:
        if let @some(p) = x:
            return match p:
                {pattern} => {matched}
                _ => 9
        let v: {type} = {value}
        x = @some(v)
    return 99
)"},
    {"match_in_task", R"(
async def run(p: {type}) -> int32:
    let z = await one()
    return match p:
        {pattern} => {matched}
        _ => 9
pub async def answer() -> int32:
    return await run({value})
)"},
    {"if_let", R"(
def run(p: {type}) -> int32:
    if let {pattern} = p:
        return {matched}
    return 9
pub def answer() -> int32:
    return run({value})
)"},
    {"let_else", R"(
def run(p: {type}) -> int32:
    let {pattern} = p else:
        return 9
    return {matched}
pub def answer() -> int32:
    return run({value})
)"},
    {"while_let", R"(
def run(p: {type}) -> int32:
    while let {pattern} = p:
        return {matched}
    return 9
pub def answer() -> int32:
    return run({value})
)"},
};

/// An arm whose pattern matches and whose guard does not hold: the arm after
/// it still owns the whole value, which must be dropped once.
const auto k_failing_guard = context{"match_guard_fails", R"(
def run(p: {type}, g: bool) -> int32:
    return match p:
        ({pattern}) if g => {matched}
        _ => 9
pub def answer() -> int32:
    return run({value}, false)
)"};

/// Contexts that need a pattern that always matches. The checker must reject
/// any other at the line marked as the mistake.
const auto k_irrefutable = std::vector<context>{
    {"let", R"(
pub def answer() -> int32:
    let p: {type} = {value}
    let {pattern} = p # mistake
    return {matched}
)"},
    {"parameter", R"(
def run({pattern}: {type}) -> int32: # mistake
    return {matched}
pub def answer() -> int32:
    return run({value})
)"},
    {"lambda_parameter", R"(
pub def answer() -> int32:
    let f = ({pattern}: {type}) -> int32 => {matched} # mistake
    return f({value})
)"},
    {"for", R"(
pub def answer() -> int32:
    let xs: list[{type}] = [{value}]
    for {pattern} in xs: # mistake
        return {matched}
    return 9
)"},
    {"comprehension", R"(
pub def answer() -> int32:
    let xs: list[{type}] = [{value}]
    let ys = for {pattern} in xs => {matched} # mistake
    return ys[0]
)"},
};

auto make_cell(const pattern &row, const context &in, std::string_view value,
               std::string_view column, std::optional<int> result) -> cell {
  const auto of = subject{.type = row.of.type, .value = value};
  const auto program =
      fill(in.program, {{"pattern", row.text}, {"matched", row.matched}});
  return {.name = std::format("pattern/{}/{}", row.name, column),
          .program = program_in_state(
              type_state{.name = in.name, .program = program}, of, ""),
          .result = result};
}

} // namespace

auto pattern_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &row : k_patterns) {
    for (const auto &in : k_refutable) {
      cells.push_back(make_cell(row, in, row.of.value, in.name, 5));
    }
    cells.push_back(
        make_cell(row, k_failing_guard, row.of.value, k_failing_guard.name, 9));
    // The other way out, where the value must also be dropped once.
    if (!row.other.empty()) {
      for (const auto &in : k_refutable) {
        if (in.name == "match" || in.name == "let_else") {
          cells.push_back(make_cell(row, in, row.other,
                                    std::format("{}_unmatched", in.name), 9));
        }
      }
    }
    for (const auto &in : k_irrefutable) {
      cells.push_back(
          make_cell(row, in, row.of.value, in.name,
                    row.other.empty() ? std::optional{5} : std::nullopt));
    }
  }
  return cells;
}

} // namespace cinder::test_grid
