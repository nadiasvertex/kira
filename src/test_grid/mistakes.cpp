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
    {"bit_or_str", "let r = p | \"x\" # mistake"},
    {"pipe_as_bit_or", "let r = p | takes_str # mistake"},
    {"in_list_of_str", "let r = p in [\"x\"] # mistake"},
    {"in_range_to_str", "let r = p in p..\"x\" # mistake"},
    {"in_number", "let r = p in true # mistake"},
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
    {"match_without_arms", "match p: # mistake"},
    {"lambda_result", "let f = () -> str =>:\n    p # mistake"},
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
    // A name bound to an array literal with no type is a `list`.
    {"array_from_name",
     "let ys = [1, 2]\nlet r: array[int32, 2] = ys # mistake"},
    {"array_from_name_in_call",
     "let ys = [1, 2]\nlet r: array[int32, 2] = same(ys) # mistake"},
    {"array_from_struct",
     "let ys = box { v: [1, 2] }\nlet r: array[int32, 2] = ys.v # mistake"},
    {"array_from_tuple",
     "let ys = ([1, 2], 3)\nlet r: array[int32, 2] = ys.0 # mistake"},
    {"array_from_call",
     "let ys = same([1, 2])\nlet r: array[int32, 2] = ys # mistake"},
    {"float_as_integer", "let f = 1.5\nlet r: int32 = f # mistake"},
    {"float_index", "let ys = [1, 2]\nlet f = 1.5\nlet r = ys[f] # mistake"},
    {"float_of_two_types",
     "let f = 1.5\nlet a: float32 = f\nlet r: float64 = f # mistake"},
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
    {"assign_to_reference", "var a = 1\nlet r = &mut a\nr = 5 # mistake"},
    {"add_to_reference", "var a = 1\nlet r = &mut a\nr += 5 # mistake"},
    {"static_if_on_local",
     "var a = 1\na = 2\nstatic if a == 2: # mistake\n    let r = 1"},
    {"nested_def",
     "def g(y: int32) -> int32: # mistake\n    return y\nlet r = g(1)"},
    {"nested_type", "type q = { v: int32 } # mistake\nlet r = q { v: 1 }"},
    {"nested_trait", "trait q: # mistake\n    def m(self) -> int32"},
    {"nested_impl", "impl neg for pt: # mistake\n    type output = pt\n"
                    "    def neg(self) -> pt: self"},
    {"nested_extend", "extend pt: # mistake\n    def nested(self) -> int32: 1"},
    {"local_static", "static let k: int32 = 5 # mistake\nlet r = k + 1"},
    {"use_of_nothing", "use std.mem.zz # mistake\nlet r = zz(1)"},
    {"use_of_no_module", "use zz.value # mistake\nlet r = value"},
    {"use_of_name_in_scope", "use std.algo.map as x # mistake"},
    {"use_of_module_name", "use std.algo.map as inc # mistake"},
    {"use_after_its_block",
     "if x == 1:\n    use std.unicode.to_lowercase\n"
     "let r = to_lowercase # mistake"},
    {"negate_unsigned", "let k: usize = 1\nlet r = -k # mistake"},
    {"negate_unsigned_literal", "let k: uint8 = -1 # mistake"},
    {"negative_unsigned_pattern",
     "let k: uint8 = 1\nlet r = match k:\n    -1 => 1 # mistake\n"
     "    _ => 2"},
    {"range_value_index",
     "let ys: array[int32, 2] = [1, 2]\n"
     "let k: range[usize] = 0..1\nlet r = ys[k] # unbuilt"},
    {"pipe", "let r = x |> x # mistake"},
    {"float_range_loop", "for v in 0.0..1.0: # mistake\n    break"},
    {"closed_range_for_a_range", "let r: range[int32] = 0..=1 # mistake"},
    {"float128", "let r: float128 = 1.0 # unbuilt"},
    {"static_expression", "let r = static x + 1 # mistake"},
    {"undefined_root", "let r = zz.value # mistake"},
    {"let_else_goes_on",
     "let o: option[int32] = @some(1)\nlet @some(v) = o else:\n"
     "    inc(1) # mistake"},
    {"let_else_goes_on_after_if",
     "let o: option[int32] = @some(1)\nlet @some(v) = o else:\n"
     "    if x == 1: # mistake\n        return 1"},
    {"lambda_without_value",
     "let f = (k: int32) -> int32 =>:\n    let q = k # mistake"},
    {"lambda_loop_that_ends",
     "let f = (k: int32) -> int32 =>:\n    while true: # mistake\n"
     "        break"},
    {"lambda_some_returns", "let f = (k: int32) =>:\n    if k == 1: # mistake\n"
                            "        return k"},
    {"lambda_mixed_returns",
     "let f = (k: int32) =>:\n    if k == 1:\n        return \"a\"\n"
     "    return k # mistake"},
};

/// Forms that are reported only when every type is known, so a template that
/// nothing calls is not reported.
const auto k_built_forms = std::vector<form>{
    {"owned_array_loop", "let ys: array[list[int32], 2] = [[1], [2]]\n"
                         "for y in ys: # unbuilt\n    break"},
    {"owned_array_loop_reference",
     "let ys: array[list[int32], 2] = [[1], [2]]\n"
     "for y in &ys: # unbuilt\n    break"},
    {"moved_in_guard",
     "let k: option[list[int32]] = @some([x])\nlet r = match k:\n"
     "    @some(v) if @some(v) == k => 1 # mistake\n    _ => 2"},
    {"changed_in_guard",
     "let k: option[list[int32]] = @some([x])\nlet r = match k:\n"
     "    @some(mut v) if v.pop() == @none => 1 # mistake\n    _ => 2"},
    {"captured_part", "let k = @some([x])\nlet f = () => match k: # mistake\n"
                      "    @some(v) => v[0]\n    @none => 2"},
    {"function_without_type", "let r = @some(fold) # mistake"},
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
    {"some_returns",
     "def f(n: int32):\n    if n == 1: # mistake\n        return n\n"},
    {"bare_return_beside_value",
     "def f(n: int32):\n    if n == 1:\n        return\n"
     "    return n # mistake\n"},
    {"loop_that_ends", "def f(n: int32) -> int32:\n    while true: # mistake\n"
                       "        break\n"},
    {"literal_result", "def f() -> str:\n    let s = 0\n    s # mistake\n"},
    {"await_yield_outside_task",
     "def f() -> int32:\n    await yield # mistake\n    return 1\n"},
    {"yield_without_value",
     "generator def f() -> some iterator[int32]:\n    yield # mistake\n"},
    {"async_generator",
     "async generator def f() -> some iterator[int32]: # unbuilt\n"
     "    yield 3\n"},
    {"static_lambda_in_list",
     "static let f: list[fn(int32) -> int32] = [(x: int32) => \"a\"] "
     "# mistake\n"},
    {"static_holds_static_function",
     "static def g() -> int32: 5\n"
     "static let f: fn() -> int32 = g # mistake\n"},
    {"static_function_captures",
     "static def g(n: int32) -> fn() -> int32: () => n\n"
     "static let f = (g(1), 1) # mistake\n"},
    {"static_reference", "static let n: int32 = 3\nstatic let r: &int32 = \"a\" # "
                         "mistake\ndef f() -> int32:\n    return *r\n"},
    {"static_mutable_reference",
     "static let r: &mut int32 = &mut 7\n"
     "def f() -> int32:\n    return *r # unbuilt\n"},
    {"yield_in_let", "generator def f() -> some iterator[int32]:\n    let x = "
                     "yield 3 # mistake\n"},
    {"await_on_right", "async def f(x: int32) -> bool:\n"
                       "    return x > 0 and (await one()) > 0 # unbuilt\n"},
    {"length_undefined", "type r = { v: array[int32, zz] } # mistake\n"},
    {"length_negative", "def f(v: array[int32, -1]) -> int32: 1 # mistake\n"},
    {"length_float", "def f(v: array[int32, 1.5]) -> int32: 1 # mistake\n"},
    {"length_is_type", "def f(v: array[int32, str]) -> int32: 1 # mistake\n"},
    {"length_parameter",
     "def f(n: usize, v: int32) -> int32:\n"
     "    let a: array[int32, n] = [v] # mistake\n    return 1\n"},
    {"length_product",
     "def f[n: usize](v: array[int32, n * n]) -> int32: 1 # mistake\n"},
    {"length_static_of_other_type",
     "static let k: int32 = 1\n"
     "def f(v: array[int32, k]) -> int32: 1 # mistake\n"},
    {"length_function", "def k() -> usize: 1\n"
                        "def f(v: array[int32, k]) -> int32: 1 # mistake\n"},
    {"length_call_on_parameter",
     "def k(n: usize) -> usize: n\n"
     "def f[n: usize](v: array[int32, k(n)]) -> int32: 1 # mistake\n"},
    {"length_call_in_extend",
     "def k() -> usize: 1\nextend array[int32, k()]: # unbuilt\n"
     "    def one(self) -> int32: 1\n"},
    {"static_cycle", "static let a = b # mistake\nstatic let b = a\n"},
    {"static_cycle_through_function",
     "static let a: int32 = g() # mistake\ndef g() -> int32: a + 1\n"},
    {"static_cycle_through_type",
     "static let a: array[int32, b] = [1] # mistake\n"
     "static let b: usize = a.len()\n"},
    {"value_as_type", "def f(v: list[3]) -> int32: 1 # mistake\n"},
    {"call_argument_negative", "def g[n: usize]() -> usize: n\n"
                               "def f() -> usize: g[-1]() # mistake\n"},
    {"trait_as_type", "def f(v: eq) -> int32: 1 # mistake\n"},
    {"trait_as_field", "type r = { v: list[eq] } # mistake\n"},
    {"trait_behind_reference", "def f(v: &eq) -> int32: 1 # mistake\n"},
    {"trait_object", "def f(v: unique[eq]) -> int32: 1 # unbuilt\n"},
    {"self_outside_impl", "def f(v: self) -> int32: 1 # mistake\n"},
    {"type_arguments_missing", "def f(v: list) -> int32: 1 # mistake\n"},
    {"method_of_other_instance",
     "type cell[T] = { v: T }\nextend cell[int32]:\n"
     "    def twice(self) -> int32: self.v * 2\n"
     "def f(c: cell[bool]) -> int32: c.twice() # mistake\n"},
    {"impl_result_differs",
     "trait size:\n    def size(self) -> int32\ntype r = { v: int32 }\n"
     "impl size for r:\n    def size(self): \"a\" # mistake\n"},
    {"method_result_declared_later",
     "type r = { v: int32 }\n"
     "def f(k: r) -> int64: k.pair() # mistake\n"
     "extend r:\n    def pair(self): (self.v, 1)\n"},
    {"method_without_body",
     "trait size:\n    def size(self) -> int32\ntype r = { v: int32 }\n"
     "impl size for r:\n    def size(self) -> int32 # mistake\n"},
    {"static_function_as_value",
     "static def g() -> int32: 5\n"
     "def f() -> int32:\n    let h = g # mistake\n    return h()\n"},
    {"static_needs_itself", "def f() -> int32: k + 1\n"
                            "static let k: int32 = f() # mistake\n"},
    {"compare_pointers",
     "machine def f(a: *int32, b: *int32) -> bool: a < b # mistake\n"},
    {"compare_pointer_types",
     "machine def f(a: *int32, b: *int64) -> bool: a == b # mistake\n"},
    {"repeated_function",
     "def f() -> int32: 1\ndef f(a: int32) -> int32: a # mistake\n"},
    {"repeated_method", "extend pt:\n    def f(self) -> int32: 1\n"
                        "    static def f() -> int32: 1 # mistake\n"},
    {"repeated_impl_method",
     "trait size:\n    def size(self) -> int32\nimpl size for pt:\n"
     "    def size(self) -> int32: 1\n"
     "    def size(self) -> int32: 2 # mistake\n"},
    {"module_type_parameter",
     "module wrap[T]: # mistake\n    pub def id(v: T) -> T: v\n"},
    {"module_value_parameter",
     "module wrap[n: usize]: # mistake\n    pub def id() -> usize: n\n"},
    {"try_in_function_returning_reference",
     "def f(o: &option[int32]) -> &option[int32]:\n"
     "    let k = o? # mistake\n    return o\n"},
    {"value_lent_for_a_reference", "def f(out: &mut &int32) -> int32: 1\n"
                                   "def g() -> int32:\n    var a: int32 = 1\n"
                                   "    return f(&mut a) # mistake\n"},
    {"value_given_to_a_reference",
     "def f() -> int32:\n    let a: int32 = 1\n    var r = &a\n"
     "    r = 5 # mistake\n    return *r\n"},
    {"type_in_an_interpolation",
     "def f() -> usize:\n    return \"{str}\".len() # mistake\n"},
    {"default_does_not_infer",
     "def g[T](a: int32, b: option[T] = @none) -> int32: a\n"
     "def f() -> int32: g(1) # mistake\n"},
    {"default_names_self_through_bound",
     "trait size:\n    def size(self, b: option[self] = @none) -> int32\n"
     "def f[T: size](a: T) -> int32: a.size() # unbuilt\n"},
    {"try_moves_from_reference",
     "def f(o: &option[string]) -> option[string]:\n"
     "    return @some(o?) # mistake\n"},
    {"drop_ends_in_value",
     "use std.traits.drop\ntype r = { v: int32 }\nimpl drop for r:\n"
     "    def drop(mut self): # mistake\n        self.v\n"},
    {"impl_receiver_differs",
     "trait size:\n    def size(self) -> int32\ntype r = { v: int32 }\n"
     "impl size for r:\n    def size(v: r) -> int32: 1 # mistake\n"},
    {"static_moved_value",
     "static def g() -> int32:\n    let v = [5]\n    let w = v\n"
     "    return v[0] # mistake\nstatic let k = g()\n"},
    {"captured_value_moved", "def f(v: list[int32]) -> fn() -> fn() -> int32:\n"
                             "    return () => move () => v[0] # mistake\n"},
    {"await_in_guard",
     "async def f(x: int32) -> int32:\n    return match x:\n"
     "        1 if (await one()) > 0 => 1 # unbuilt\n        _ => 2\n"},
    {"try_on_right",
     "async def f(x: result[bool, str], b: bool) -> result[bool, str]:\n"
     "    return @ok(b and x?) # unbuilt\n"},
    {"infallible_task",
     "async def f(x: int32) -> result[int32, never]: # unbuilt\n"
     "    return @ok(x)\n"},
    {"owned_array_task", "async def f() -> array[list[int32], 1]: # unbuilt\n"
                         "    return [[1]]\n"},
    {"pattern_in_static_if",
     "def f() -> int32:\n    static if true:\n"
     "        let (a, b) = (5, 1) # unbuilt\n    return 1\n"},
    {"asm_block",
     "machine def f() -> int32:\n    asm { nop } # unbuilt\n    return 1\n"},
    {"type_stores_itself", "type r = { v: r } # mistake\n"},
    {"type_stores_itself_in_option",
     "type r = { v: int32, next: option[r] } # mistake\n"},
    {"type_stores_itself_in_payload",
     "type r = @end | @more(int32, r) # mistake\n"},
    {"type_stores_itself_in_array", "type r = { v: array[r, 2] } # mistake\n"},
    {"type_stores_itself_through_another",
     "type r = { v: s } # mistake\ntype s = { v: (int32, r) } # mistake\n"},
    {"type_stores_itself_through_generic",
     "type r = { v: box[option[r]] } # mistake\n"},
    {"type_stores_itself_and_is_used",
     "type r = { v: r } # mistake\ndef f(x: r) -> r: x\n"
     "def g(xs: list[r]) -> usize: xs.len()\n"},
    {"alias_of_itself", "type r = (r, int32) # mistake\n"},
    {"type_argument_grows", "type r[T] = { v: list[r[r[T]]] } # mistake\n"},
    {"type_argument_grows_through_another",
     "type r[T] = { v: list[s[T]] }\n"
     "type s[T] = { v: list[r[(T, T)]] } # mistake\n"},
    {"length_argument_grows",
     "type r[n: usize] = { v: list[r[n + 1]] } # mistake\n"},
    {"type_argument_grows_and_is_used",
     "type r[T] = { v: list[r[r[T]]], n: int32 } # mistake\n"
     "def f(x: r[int32]) -> int32: x.v[0].n\n"},
    {"associated_type_leads_back",
     "trait source:\n    type item\n"
     "type r[S: source] = { v: option[S.item] } # mistake\n"
     "type s = { n: int32 }\nimpl source for s:\n    type item = r[s]\n"
     "def f(x: r[s]) -> int32: 1\n"},
    {"associated_type_grows",
     "trait source:\n    type item\n"
     "type r[S: source] = { v: list[S.item] } # mistake\n"
     "type s[S] = { s: S }\nimpl[S] source for s[S]:\n"
     "    type item = r[s[s[S]]]\ndef f(x: r[s[int32]]) -> int32: 1\n"},
    {"function_type_grows",
     "def f[T](x: T, n: int32) -> int32:\n    if n == 0:\n"
     "        return 1\n    return f((x, 1), n - 1) # mistake\n"
     "def g() -> int32: f(1, 3)\n"},
    {"function_type_doubles",
     "def both[T](x: T) -> (list[T], option[T]):\n    return ([x], @none)\n"
     "def f[T](x: T, n: int32) -> int32:\n    if n == 0:\n"
     "        return 1\n    return f(both(x), n - 1) # mistake\n"
     "def g() -> int32: f(1, 3)\n"},
    {"function_constant_grows",
     "def f[n: usize]() -> int32:\n    return f[n + 1]() # mistake\n"
     "def g() -> int32: f[0]()\n"},
    {"function_type_grows_through_another",
     "def f[T](x: T, n: int32) -> int32:\n    return h([x], n) # mistake\n"
     "def h[T](x: T, n: int32) -> int32:\n    return f(x, n) # mistake\n"
     "def g() -> int32: f(1, 3)\n"},
    {"method_type_grows",
     "type r[T] = { v: T }\nextend[T] r[T]:\n"
     "    def f(self, n: int32) -> int32:\n"
     "        return r { v: (1, n) }.g(n) + r { v: self }.f(n) # mistake\n"
     "    def g(self, n: int32) -> int32: n\n"
     "def g() -> int32: r { v: 1 }.f(3)\n"},
    {"static_function_type_grows",
     "static def f[T](x: T, n: int32) -> int32:\n    if n == 0:\n"
     "        return 1\n    return f((x, 1), n - 1) # mistake\n"
     "static let k: int32 = f(1, 3)\n"},
    {"drop_type_grows",
     "use std.traits.drop\ntype r[T] = { v: T } # mistake\n"
     "def make[T](x: &T) -> int32:\n    let z: option[r[list[T]]] = @none\n"
     "    return 1\nimpl[T] drop for r[T]:\n    def drop(mut self) -> unit:\n"
     "        let n = make(&self.v)\n"
     "def f() -> int32:\n    let x = r { v: 1 }\n    return 1\n"},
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
  const auto place_form = [&](const form &row, const form &place) -> void {
    cells.push_back(
        {.name = std::format("form/{}/{}", row.name, place.name),
         .program = program_of(fill(
                        place.body,
                        {{"body", std::format("{}\nreturn 1", row.body)}})) +
                    std::string(k_answer),
         .result = std::nullopt});
  };
  for (const auto &place : k_places) {
    for (const auto &row : k_forms) {
      place_form(row, place);
    }
    if (place.name != "template") {
      for (const auto &row : k_built_forms) {
        place_form(row, place);
      }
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
