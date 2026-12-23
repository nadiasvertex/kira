#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// Statements that are wrong for `p`, whatever state gives it its type.
struct mistake {
  std::string_view name;
  std::string_view body;
  bool wrong_for_struct = true;
  bool wrong_for_integer = true;
};

const auto k_mistakes = std::vector<mistake>{
    {"missing_field", "let r = p.zz # mistake"},
    {"missing_method", "let r = p.zz() # mistake"},
    {"index", "let r = p[\"k\"] # mistake"},
    {"call", "let r = p(1) # mistake"},
    {"for_loop", "for e in p: # mistake\n    let z = 1"},
    {"comprehension", "let r = for e in p => 1 # mistake"},
    {"add_str", "let r = p + \"x\" # mistake"},
    {"compare_str", "let r = p < \"x\" # mistake"},
    {"negate", "let r = -p # mistake", true, false},
    {"not", "let r = not p # mistake"},
    {"try", "let r = p? # mistake"},
    {"or_else", "let r = p or else 1 # mistake"},
    {"await", "let r = await p # mistake"},
    {"cast_to_str", "let r = p as str # mistake"},
    {"cast_to_list", "let r = p as list[int32] # mistake"},
    {"bit_and_str", "let r = p & \"x\" # mistake"},
    {"shift_str", "let r = p << \"x\" # mistake"},
    {"range_to_str", "for i in p..\"x\": # mistake\n    let z = 1"},
    {"index_key", "let ys: array[int32, 2] = [1, 2]\nlet r = ys[p] # mistake",
     true, false},
    {"on_task", "let r = on(cpu, p) # mistake"},
    {"named_payload", "let r = @some(v: p) # mistake"},
    {"compare_function", "let r = takes_str == takes_str # mistake"},
    {"compare_unit", "let r = () == () # mistake"},
    {"repeated_name", "let (a, a) = (p, 1) # mistake"},
    {"name_in_one_alternative",
     "let r = match p:\n    n | _ => 1 # mistake\n    _ => 2"},
    {"condition", "if p: # mistake\n    let z = 1"},
    {"argument", "let r = takes_str(p) # mistake"},
    {"assign_str", "var q = p\nq = \"x\" # mistake"},
    {"compound_str", "var q = p\nq += \"x\" # mistake"},
    {"interpolated_field", "let r = \"{p.zz}\" # mistake"},
    {"variant_pattern",
     "let r = match p:\n    @zz(n) => 1 # mistake\n    _ => 2"},
    {"tuple_pattern", "let (a, b) = p # mistake"},
};

struct wrong_subject {
  std::string_view name;
  subject of;
  bool is_integer;
};

const auto k_subjects = std::vector<wrong_subject>{
    {"struct", {"box[{N}]", "box { v: 3 }"}, false},
    {"integer", {"{N}", "3"}, true},
};

/// Statements whose first line marked `# mistake` is wrong, or whose first
/// line marked `# unbuilt` uses a feature the compiler does not build yet,
/// wherever they stand.
struct form {
  std::string_view name;
  std::string_view body;
};

const auto k_forms = std::vector<form>{
    {"cast_function", "let r = inc as int64 # mistake"},
    {"compare_tasks", "let r = one() == one() # mistake"},
    {"mixed_bits", "let a: int64 = 1\nlet r = x & a # mistake"},
    {"mixed_range",
     "let a: int64 = 1\nfor i in x..a: # mistake\n    let z = 1"},
    {"float_range", "for i in 1.5..2.5: # mistake\n    let z = 1"},
    {"index_int32",
     "let ys: array[int32, 2] = [1, 2]\nlet r = ys[x] # mistake"},
    {"slice_int32",
     "let ys: array[int32, 2] = [1, 2]\nlet r = ys[x..x] # mistake"},
    {"shift_float", "var f = 1.5\nf <<= 1.0 # mistake"},
    {"on_unknown_context", "let r = on(gpu): 3 # mistake"},
    {"yield_outside_generator", "yield 3 # mistake"},
    {"quote", "let r = `(1 + 2)` # mistake"},
    {"variant_payload_name", "let r: sm = @left(n: x) # mistake"},
    {"alternative_names",
     "let v: sm = @left(1)\nlet r = match v:\n"
     "    @left(a) | @right(b) => 1 # mistake\n    _ => 2"},
    {"alternative_types",
     "let v: result[int32, str] = @ok(1)\nlet r = match v:\n"
     "    @ok(a) | @err(a) => 1 # mistake"},
    {"repeated_lambda_parameter",
     "let f = (a: int32, a: int32) => a # mistake"},
    {"nested_def",
     "def g(y: int32) -> int32: # unbuilt\n    return y\nlet r = g(1)"},
    {"nested_type", "type q = { v: int32 } # unbuilt\nlet r = q { v: 1 }"},
    {"nested_use", "use std.mem.size_of # unbuilt"},
    {"local_static", "static let k: int32 = 5 # unbuilt\nlet r = k + 1"},
    {"open_range_loop", "for i in 3..: # unbuilt\n    break"},
    {"open_range_value", "let r = 3.. # unbuilt"},
    {"open_range_slice",
     "let ys: array[int32, 2] = [1, 2]\nlet r = ys[1..] # unbuilt"},
    {"range_value_index",
     "let ys: array[int32, 2] = [1, 2]\n"
     "let k: range[usize] = 0..1\nlet r = ys[k] # unbuilt"},
    {"pipe", "let r = x | x # unbuilt"},
    {"in", "let ys = [1, 2]\nlet r = x in ys # unbuilt"},
    {"float128", "let r: float128 = 1.0 # unbuilt"},
    {"static_expression", "let r = static 1 + 2 # unbuilt"},
};

/// Where a form stands. `{body}` is the form and a `return`.
const auto k_places = std::vector<form>{
    {"function", R"(
def run(x: int32) -> int32:
    {body}
)"},
    {"task", R"(
async def run(x: int32) -> int32:
    let z = await one()
    {body}
)"},
    {"lambda", R"(
def run() -> int32:
    let f = (x: int32) -> int32 =>:
        {body}
    return f(1)
)"},
    {"method", R"(
extend pt:
    def run(self, x: int32) -> int32:
        {body}
)"},
    {"template", R"(
def run[T](x: int32, t: T) -> int32:
    {body}
)"},
    {"implicit", R"(
def run(t, x: int32) -> int32:
    {body}
def use_run() -> int32:
    return run(true, 1)
)"},
};

/// Declarations that are wrong, or not built, by themselves.
const auto k_declarations = std::vector<form>{
    {"default_names_parameter",
     "def f(a: int32, b: int32 = a) -> int32: # mistake\n    return b\n"},
    {"default_names_self",
     "extend pt:\n    def f(self, b: int32 = self.a) -> int32: # mistake\n"
     "        return b\n"},
    {"default_calls_parameter",
     "def f(g: fn() -> int32, b: int32 = g()) -> int32: # mistake\n"
     "    return b\n"},
    {"repeated_parameter",
     "def f(a: int32, a: int32) -> int32: # mistake\n    return a\n"},
    {"result_not_inferred",
     "def f(n: int32): # mistake\n    return f(n - 1)\n"},
    {"await_yield_outside_task",
     "def f() -> int32:\n    await yield # mistake\n    return 1\n"},
    {"yield_without_value",
     "generator def f() -> some iterator[int32]:\n    yield # mistake\n"},
    {"bare_yield",
     "generator def f() -> some iterator[unit]:\n    yield # unbuilt\n"},
    {"async_without_return_type", "async def f(): # unbuilt\n    return 3\n"},
    {"async_generator",
     "async generator def f() -> some iterator[int32]: # unbuilt\n"
     "    yield 3\n"},
    {"static_function", "static let f: fn(int32) -> int32 = inc # unbuilt\n"},
    {"static_function_in_tuple", "static let f = (inc, 1) # unbuilt\n"},
    {"static_reference", "static let n: int32 = 3\nstatic let r: &int32 = &n\n"
                         "def f() -> int32:\n    return *r # unbuilt\n"},
    {"yield_in_let", "generator def f() -> some iterator[int32]:\n    let x = "
                     "yield 3 # unbuilt\n"},
    {"yield_in_arm",
     "generator def f(c: bool) -> some iterator[int32]:\n    match c:\n"
     "        true => yield 3 # unbuilt\n        false => yield 4\n"},
    {"asm_block",
     "machine def f() -> int32:\n    asm { nop } # unbuilt\n    return 1\n"},
    {"float128_parameter",
     "def f(a: float128) -> int32: # unbuilt\n    return 1\n"},
};

constexpr auto k_answer =
    std::string_view{"pub def answer() -> int32:\n    return 1\n"};

} // namespace

auto mistake_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &row : k_mistakes) {
    for (const auto &on : k_subjects) {
      if (!(on.is_integer ? row.wrong_for_integer : row.wrong_for_struct)) {
        continue;
      }
      for (const auto &state : type_states()) {
        const auto body = std::format("{}\nreturn 1", row.body);
        cells.push_back(
            {.name =
                 std::format("mistake/{}/{}_{}", row.name, on.name, state.name),
             .program = program_in_state(state, on.of, body) +
                        "def takes_str(s: str) -> int32:\n    return 1\n",
             .result = std::nullopt});
      }
    }
  }
  for (const auto &row : k_forms) {
    for (const auto &place : k_places) {
      cells.push_back(
          {.name = std::format("form/{}/{}", row.name, place.name),
           .program = program_of(fill(
                          place.body,
                          {{"body", std::format("{}\nreturn 1", row.body)}})) +
                      std::string(k_answer),
           .result = std::nullopt});
    }
  }
  for (const auto &row : k_declarations) {
    cells.push_back({.name = std::format("declaration/{}", row.name),
                     .program = program_of(row.body) + std::string(k_answer),
                     .result = std::nullopt});
  }
  return cells;
}

} // namespace cinder::test_grid
