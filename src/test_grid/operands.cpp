#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// An operand that does not return. The operation it is part of must not run,
/// and what the operands before it own must still be dropped.
struct source {
  std::string_view name;
  std::string_view expression;
  /// Whether the program reaches it. The two that panic are not reached, so
  /// they show only that the program compiles.
  bool reached = false;
};

const auto k_sources = std::vector<source>{
    {.name = "call", .expression = "stop()"},
    {.name = "conditional",
     .expression = "(if n > 5: stop() else: panic(\"no\"))"},
    {.name = "leaves",
     .expression = "(match n:\n    1 => return 7\n    _ => return 8)",
     .reached = true},
};

/// A place that says which type it wants, or that takes any type. `{value}` is
/// the operand. Each body gives something other than 7 when the program goes
/// on past the operand.
struct position {
  std::string_view name;
  std::string_view body;
};

const auto k_positions = std::vector<position>{
    {"argument", "return add(3, {value})"},
    {"first_argument", "return add({value}, 3)"},
    {"argument_after_owned", "return sum_and([3], {value})"},
    {"argument_after_two_owned", "return sum_two([3], [4], {value})"},
    {"argument_after_moved", "let q = [3]\nreturn sum_and(q, {value})"},
    {"argument_after_struct",
     "return pair_and(pair { a: 3, b: 4 }, {value})"},
    {"argument_after_borrow", "let q = [3]\nreturn sum_in(&q, {value})"},
    {"argument_after_borrowed_temporary", "return sum_in(&[3], {value})"},
    {"owned_argument", "return sum_and({value}, 3)"},
    {"reference_argument", "return sum_in({value}, 3)"},
    {"inner_argument", "return sum_and([3], sum_and([4], {value}))"},
    {"method_argument", "let q = jar { v: [3] }\nreturn q.plus({value})"},
    {"method_argument_of_temporary",
     "return jar { v: [3] }.plus({value})"},
    {"function_value_argument", "let f = add\nreturn f(3, {value})"},
    {"generic_argument", "return first(3, {value})"},
    {"first_generic_argument", "return first({value}, 3)"},
    {"right_of_plus", "return add(3, 1) + {value}"},
    {"left_of_plus", "return {value} + add(3, 1)"},
    {"right_of_equal", "return if add(3, 1) == {value}: 1 else: 2"},
    {"left_of_less", "return if {value} < add(3, 1): 1 else: 2"},
    {"right_of_bit_and", "return add(3, 1) & {value}"},
    {"right_of_shift", "return add(3, 1) << {value}"},
    {"right_of_user_equal",
     "return if coin { n: 1 } == {value}: 1 else: 2"},
    {"right_of_user_plus", "return (coin { n: 1 } + {value}).n"},
    {"right_of_text_plus", "let s = \"a\" + {value}\nreturn 1"},
    {"left_of_in", "let c = [1, 2]\nreturn if {value} in c: 1 else: 2"},
    {"right_of_and", "return if n < 100 and {value}: 1 else: 2"},
    {"left_of_and", "return if {value} and n < 100: 1 else: 2"},
    {"right_of_or", "return if n > 100 or {value}: 1 else: 2"},
    {"if_condition", "if {value}:\n    return 1\nreturn 2"},
    {"elif_condition",
     "if n > 100:\n    return 1\nelif {value}:\n    return 2\nreturn 3"},
    {"if_value_condition", "let v = if {value}: 1 else: 2\nreturn v"},
    {"while_condition", "while {value}:\n    add(1, 1)\nreturn 2"},
    {"guard", "return match n:\n    x if {value} => x\n    _ => 2"},
    {"guard_of_owned",
     "return match @some([3]):\n    @some(x) if {value} => 1\n    _ => 2"},
    {"tuple_element", "let t: (int32, int32) = (3, {value})\nreturn t.0"},
    {"untyped_tuple_element", "let t = (3, {value})\nreturn t.0"},
    {"tuple_element_after_owned",
     "let t: (list[int32], int32) = ([3], {value})\nreturn t.1"},
    {"array_element",
     "let t: array[int32, 3] = [3, {value}, 4]\nreturn t[0]"},
    {"list_element", "let t = [3, {value}, 4]\nreturn t[0]"},
    {"first_list_element", "let t = [{value}, 3]\nreturn t[1]"},
    {"list_element_after_owned",
     "let t: list[list[int32]] = [[3], {value}]\nreturn t[0][0]"},
    {"array_fill", "let t: array[int32, 3] = [{value}; 3]\nreturn t[0]"},
    {"list_fill", "let t: list[int32] = [{value}; 3]\nreturn t[0]"},
    {"fill_count", "let t: list[int32] = [3; {value}]\nreturn t[0]"},
    {"counted_fill",
     "let k: usize = 3\nlet t: list[int32] = [{value}; k]\nreturn t[0]"},
    {"comprehension", "let t = for i in 0..3 => {value}\nreturn 1"},
    {"comprehension_after_owned",
     "let t = for i in 0..3 => sum_and([i], {value})\nreturn t[0]"},
    {"struct_field", "let t = pair { a: 3, b: {value} }\nreturn t.a"},
    {"struct_field_after_owned",
     "let t = two { v: [3], w: {value} }\nreturn t.v[0]"},
    {"payload", "let t: option[int32] = @some({value})\nreturn 1"},
    {"payload_after_owned", "let t: held = @one([3], {value})\nreturn 1"},
    {"let", "let t: int32 = {value}\nreturn t"},
    {"assigned", "var t = 3\nt = {value}\nreturn t"},
    {"assigned_owned", "var t = [3]\nt = {value}\nreturn t[0]"},
    {"assigned_field",
     "var t = two { v: [3], w: [4] }\nt.v = {value}\nreturn t.v[0]"},
    {"assigned_element", "var t = [3, 4]\nt[0] = {value}\nreturn t[0]"},
    {"assigned_through_reference",
     "var t = 3\nlet p = &mut t\n*p = {value}\nreturn 1"},
    {"added", "var t = 3\nt += {value}\nreturn t"},
    {"added_to_element", "var t = [3, 4]\nt[0] += {value}\nreturn t[0]"},
    {"index", "let t = [3, 4]\nreturn t[{value}]"},
    {"array_index", "let t: array[int32, 2] = [3, 4]\nreturn t[{value}]"},
    {"assigned_index", "var t = [3, 4]\nt[{value}] = 5\nreturn t[0]"},
    {"slice_end", "let t = [3, 4]\nlet s = t[0..{value}]\nreturn 1"},
    {"slice_start", "let t = [3, 4]\nlet s = t[{value}..1]\nreturn 1"},
    {"range_end", "var t = 0\nfor i in 0..{value}:\n    t += i\nreturn t"},
    {"range_start",
     "var t = 0\nfor i in {value}..n:\n    t += i\nreturn t"},
    {"or_else", "let o: option[int32] = @none\nreturn o or else {value}"},
    {"returned", "return {value}"},
    {"statement", "{value}\nreturn 1"},
    {"in_loop_after_owned",
     "var t = 0\nfor i in 0..3:\n    t += sum_and([i], {value})\nreturn t"},
};

/// The operand `stop()` where the operation asks something of whatever type it
/// is given, so that `never` is a mistake.
const auto k_mistakes = std::vector<position>{
    {"negated", "return -stop() # mistake"},
    {"inverted", "return if not stop(): 1 else: 2 # mistake"},
    {"converted", "return stop() as int32 # mistake"},
    {"searched", "return if n in stop(): 1 else: 2 # mistake"},
    {"both_sides", "return stop() + stop() # mistake"},
};

constexpr auto k_program = std::string_view{R"(
type pair = { a: int32, b: int32 }
type two = { v: list[int32], w: list[int32] }
type jar = { v: list[int32] }
type held = | @one(list[int32], int32) | @empty
type coin = { n: int32 }
impl eq for coin:
    def eq(self, other: &coin) -> bool: self.n == other.n
impl add for coin:
    def add(self, other: &coin) -> coin: coin { n: self.n + other.n }
extend jar:
    def plus(self, n: int32) -> int32: self.v[0] + n
def stop() -> never: panic("stopped")
def add(a: int32, b: int32) -> int32: a + b
def first[T](a: T, b: T) -> T: a
def sum_and(xs: list[int32], n: int32) -> int32:
    return xs[0] + n
def sum_two(xs: list[int32], ys: list[int32], n: int32) -> int32:
    return xs[0] + ys[0] + n
def pair_and(p: pair, n: int32) -> int32: p.a + p.b + n
def sum_in(xs: &list[int32], n: int32) -> int32: xs[0] + n
{async}def run(n: int32) -> int32:
    if n == 1:
        {body}
    return 7
pub {async}def answer() -> int32:
    return {await}run({n})
)"};

/// What kind of function the operand is in.
struct surrounding {
  std::string_view name;
  bool is_task = false;
};

const auto k_surroundings = std::vector<surrounding>{
    {.name = "function", .is_task = false},
    {.name = "task", .is_task = true},
};

auto program(std::string_view body, bool is_task, bool reached)
    -> std::string {
  return program_of(fill(k_program, {{"body", body},
                                     {"async", is_task ? "async " : ""},
                                     {"await", is_task ? "await " : ""},
                                     {"n", reached ? "1" : "2"}}));
}

} // namespace

// An operand that does not return, in every place that takes one.
auto operand_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &from : k_sources) {
    for (const auto &in : k_surroundings) {
      for (const auto &at : k_positions) {
        cells.push_back(
            {.name = std::format("operand/{}/{}_{}", from.name, at.name,
                                 in.name),
             .program =
                 program(fill(at.body, {{"value", from.expression}}),
                         in.is_task, from.reached),
             .result = 7});
      }
    }
  }
  for (const auto &at : k_mistakes) {
    cells.push_back({.name = std::format("operand/mistake/{}", at.name),
                     .program = program(at.body, false, false)});
  }
  return cells;
}

} // namespace cinder::test_grid
