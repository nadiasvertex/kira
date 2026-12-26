#include "src/test_grid/grid.h"

#include <format>
#include <utility>

namespace cinder::test_grid {
namespace {

/// Two types a copy of a generic function is made for: with names spelled
/// alike, or of one shape. The copies must stay two.
struct twins {
  std::string_view name;
  std::string_view declarations;
  std::string_view left;       ///< A value of the one type.
  std::string_view right;      ///< A value of the other.
  std::string_view read_left;  ///< Gives 3 from the value `p`.
  std::string_view read_right; ///< Gives 4 from the value `q`.
};

const auto k_twins = std::vector<twins>{
    {"structs_of_two_modules", R"(
module left:
    pub type bag = { pub n: int32 }
module right:
    pub type bag = { pub xs: list[int32], pub n: int32 }
)",
     "left.bag { n: 3 }", "right.bag { xs: [4, 5], n: 6 }", "p.n", "q.xs[0]"},
    {"structs_of_one_layout", R"(
module left:
    pub type bag = { pub n: int32 }
    extend bag:
        pub def read(self) -> int32: self.n
module right:
    pub type bag = { pub n: int32 }
    extend bag:
        pub def read(self) -> int32: self.n + 1
use {here}.left
use {here}.right
)",
     "left.bag { n: 3 }", "right.bag { n: 3 }", "p.read()", "q.read()"},
    {"argument_and_plain_name", R"(
type one[A] = { v: A }
type one_int32_ = { xs: list[int64] }
)",
     "one { v: 3 }", "one_int32_ { xs: [4] }", "p.v", "q.xs[0] as int32"},
    {"array_lengths", "", "[3, 1]", "[1, 1, 4]", "p[0]", "q[2]"},
    {"tuples", "", "(3, [1])", "(1, [4], [5])", "p.0", "q.1[0]"},
    {"functions", R"(
def three() -> int32: 3
def one_more(n: int32) -> int32: n + 1
)",
     "three", "one_more", "p()", "q(3)"},
};

/// Something the compiler makes one copy of for each type it is used at.
struct copier {
  std::string_view name;
  std::string_view program; ///< `answer` binds `p` and `q` and reads both.
};

const auto k_copiers = std::vector<copier>{
    {"generic_function", R"(
def keep[X](x: X) -> X: x
pub def answer() -> int32:
    let p = keep({left})
    let q = keep({right})
    return {read_left} * 10 + {read_right}
)"},
    {"implicit_generic", R"(
def keep(x): x
pub def answer() -> int32:
    let p = keep({left})
    let q = keep({right})
    return {read_left} * 10 + {read_right}
)"},
    {"generic_task", R"(
async def keep[X](x: X) -> X: x
pub async def answer() -> int32:
    let p = await keep({left})
    let q = await keep({right})
    return {read_left} * 10 + {read_right}
)"},
    {"generic_method", R"(
type holder[X] = { x: X }
extend[X] holder[X]:
    def keep[Y](self, y: Y) -> Y: y
pub def answer() -> int32:
    let h = holder { x: 1 }
    let p = h.keep({left})
    let q = h.keep({right})
    return {read_left} * 10 + {read_right}
)"},
    {"generic_block", R"(
type holder[X] = { pub x: X }
extend[X] holder[X]:
    def around(x: X) -> holder[X]: holder { x: x }
    def back(self) -> &X: &self.x
pub def answer() -> int32:
    let a = holder.around({left})
    let b = holder.around({right})
    let p = a.back()
    let q = b.back()
    return {read_left} * 10 + {read_right}
)"},
    {"generic_lambda", R"(
pub def answer() -> int32:
    let keep = x => x
    let p = keep({left})
    let q = keep({right})
    return {read_left} * 10 + {read_right}
)"},
    {"drop_of_list", R"(
def held[X](x: X) -> list[X]: [x]
pub def answer() -> int32:
    let a = held({left})
    let b = held({right})
    let p = &a[0]
    let q = &b[0]
    return {read_left} * 10 + {read_right}
)"},
    {"closure", R"(
def later[X](x: X) -> int32:
    let f = () => same(&x)
    let y = f()
    return 1
pub def answer() -> int32:
    let p = {left}
    let q = {right}
    return {read_left} * 10 + {read_right} + later({left}) - later({right})
)"},
};

/// A body of an unrolled loop that makes something of its own in each
/// iteration. `i` is 0 and then 1, and `t` is the sum the loop adds to.
struct iteration {
  std::string_view name;
  std::string_view body;
  int result; ///< What `t` is after both, from 0.
  bool in_task = false;
};

const auto k_iterations = std::vector<iteration>{
    {"lambda_used_once_in_each",
     "let r = [5 + i]\n"
     "let g = move y => r[0] + (if y == y: 1 else: 0)\n"
     "static if i == 0:\n    t = t + g(1)\nelse:\n    t = t + g(\"s\")",
     13},
    {"lambda_through_lambda",
     "let r = [5 + i]\n"
     "let g = move y => r[0] + (if y == y: 1 else: 0)\n"
     "let f = move y => g(y) + 1\n"
     "static if i == 0:\n    t = t + f(1)\nelse:\n    t = t + f(\"s\")",
     15},
    {"lambda_used_in_nested_loop",
     "let r = [5 + i]\n"
     "let g = move y => r[0] + (if y == y: 1 else: 0)\n"
     "static for j in [1, 2]:\n"
     "    static if i == 0 and j == 1:\n        t = t + g(1)\n"
     "    static if i == 1 and j == 2:\n        t = t + g(\"s\")",
     13},
    {"lambda_used_twice",
     "let r = 5 + i\n"
     "let g = y => r + (if y == y: 1 else: 0)\n"
     "t = t + g(1) + g(\"s\") + g(2)",
     39},
    {"lambda_unused_in_one",
     "let r = [5 + i]\n"
     "let g = move y => r[0] + (if y == y: 1 else: 0)\n"
     "static if i == 1:\n    t = t + g(\"s\")",
     7},
    {"typed_lambda",
     "let r = [5 + i]\nlet g = move (y: int32) => r[0] + y\nt = t + g(1)", 13},
    {"comprehension", "let ys = for y in [1, 2] => y + i\nt = t + ys[1]", 5},
    {"generic_call",
     "static if i == 0:\n    t = t + size(1)\nelse:\n    t = t + size(\"s\")",
     2},
    {"task_block",
     "let r = [5 + i]\nlet h = async:\n    r[0] + i\nt = t + await h", 12,
     true},
    {"lambda_that_makes_a_task",
     "let r = 5 + i\n"
     "let g = y => async:\n    r + (if y == y: 1 else: 0)\n"
     "static if i == 0:\n    t = t + await g(1)\n"
     "else:\n    t = t + await g(\"s\")",
     13, true},
};

struct loop_context {
  std::string_view name;
  bool is_task;
  std::string_view program;
};

const auto k_loops = std::vector<loop_context>{
    {"function", false, R"(
def size[X](x: X) -> int32: 1
pub def answer() -> int32:
    var t = 0
    static for i in [0, 1]:
        {body}
    return t
)"},
    {"task", true, R"(
def size[X](x: X) -> int32: 1
pub async def answer() -> int32:
    var t = 0
    static for i in [0, 1]:
        {body}
    return t
)"},
    {"template", false, R"(
def size[X](x: X) -> int32: 1
def run[X](x: X) -> int32:
    var t = 0
    static for i in [0, 1]:
        {body}
    return t
pub def answer() -> int32:
    return run(1) + run("s") - run(true)
)"},
    {"task_template", true, R"(
def size[X](x: X) -> int32: 1
async def run[X](x: X) -> int32:
    var t = 0
    static for i in [0, 1]:
        {body}
    return t
pub async def answer() -> int32:
    return (await run(1)) + (await run("s")) - (await run(true))
)"},
    {"method", false, R"(
def size[X](x: X) -> int32: 1
type holder[X] = { x: X }
extend[X] holder[X]:
    def run(self) -> int32:
        var t = 0
        static for i in [0, 1]:
            {body}
        return t
pub def answer() -> int32:
    return holder { x: 1 }.run() + holder { x: "s" }.run() - holder { x: true }.run()
)"},
};

/// Who declares the function `pick`: free, in an `extend` or `impl` block of a
/// plain or a generic type, or as the default of a trait. `{generics}`,
/// `{params}`, `{result}` and `{body}` are the function's own parts.
struct owner {
  std::string_view name;
  std::string_view declarations;
  std::string_view call;       ///< With `{args}`, on the value `x`.
  std::string_view value_type; ///< The type of `x`, which holds a 1 in `n`.
  /// The type of `x` in a generic caller with the parameter `Q`.
  std::string_view template_type;
  bool in_trait = false;
};

const auto k_owners = std::vector<owner>{
    {"function", R"(
type w = { n: int32 }
def pick{generics}({params}) -> {result}:
    {body}
)",
     "pick({args})", "w", "w"},
    {"extend", R"(
type w = { n: int32 }
extend w:
    def pick{generics}(self, {params}) -> {result}:
        {body}
)",
     "x.pick({args})", "w", "w"},
    {"generic_extend", R"(
type w[T] = { n: T }
extend[T] w[T]:
    def pick{generics}(self, {params}) -> {result}:
        {body}
)",
     "x.pick({args})", "w[int32]", "w[Q]"},
    {"impl", R"(
type w = { n: int32 }
trait picks:
    def pick{generics}(self, {params}) -> {result}
impl picks for w:
    def pick{generics}(self, {params}) -> {result}:
        {body}
)",
     "x.pick({args})", "w", "w", true},
    {"generic_impl", R"(
type w[T] = { n: T }
trait picks:
    def pick{generics}(self, {params}) -> {result}
impl[T] picks for w[T]:
    def pick{generics}(self, {params}) -> {result}:
        {body}
)",
     "x.pick({args})", "w[int32]", "w[Q]", true},
    {"trait_default", R"(
type w = { n: int32 }
trait picks:
    def other(self) -> int32
    def pick{generics}(self, {params}) -> {result}:
        {body}
impl picks for w:
    def other(self) -> int32: 1
)",
     "x.pick({args})", "w", "w", true},
    {"generic_trait_default", R"(
type w[T] = { n: T }
trait picks:
    def other(self) -> int32
    def pick{generics}(self, {params}) -> {result}:
        {body}
impl[T] picks for w[T]:
    def other(self) -> int32: 1
)",
     "x.pick({args})", "w[int32]", "w[Q]", true},
    {"extend_without_self", R"(
type w = { n: int32 }
extend w:
    def pick{generics}({params}) -> {result}:
        {body}
)",
     "w.pick({args})", "w", "w"},
    {"generic_extend_without_self", R"(
type w[T] = { n: T }
extend[T] w[T]:
    def pick{generics}(z: &w[T], {params}) -> {result}:
        {body}
)",
     "w.pick(x, {args})", "w[int32]", "w[Q]"},
};

/// The parameters `pick` takes. It gives back `seven`, the `int64` 7.
struct signature {
  std::string_view name;
  std::string_view generics;
  std::string_view params;
  std::string_view result; ///< Empty when it is left to be inferred.
  std::string_view body;
  std::string_view args;
};

const auto k_signatures = std::vector<signature>{
    {"plain", "", "u: int64", "int64", "return u", "seven"},
    {"type_parameter", "[U]", "u: U", "U", "return u", "seven"},
    {"unannotated", "", "u", "", "return u", "seven"},
    {"inferred_result", "", "u: int64", "", "return u", "seven"},
    {"value_parameter", "[k: usize]", "u: &array[int64, k]", "int64",
     "return u[0]", "&sevens"},
    {"lambda", "[A, R]", "f: fn(A) -> R, u: A", "R", "return f(u)",
     "v => v + 0, seven"},
};

/// Where the call of `pick` stands.
struct caller {
  std::string_view name;
  std::string_view program;
  bool through_bound = false;
};

const auto k_callers = std::vector<caller>{
    {"function", R"(
def go(x: &{value_type}) -> int64:
    let seven: int64 = 7
    let sevens: array[int64, 1] = [7]
    return {call}
pub def answer() -> int32:
    let v: {value_type} = w { n: 1 }
    return go(&v) as int32
)"},
    {"template", R"(
def go[Q](x: &{template_type}, q: Q) -> int64:
    let seven: int64 = 7
    let sevens: array[int64, 1] = [7]
    return {call}
pub def answer() -> int32:
    let v: {value_type} = w { n: 1 }
    return go(&v, 1) as int32
)"},
    {"bound", R"(
def go[Q: picks](x: &Q) -> int64:
    let seven: int64 = 7
    let sevens: array[int64, 1] = [7]
    return {call}
pub def answer() -> int32:
    let v: {value_type} = w { n: 1 }
    return go(&v) as int32
)",
     true},
    {"static", R"(
static def go() -> int64:
    let made: {value_type} = w { n: 1 }
    let x = &made
    let seven: int64 = 7
    let sevens: array[int64, 1] = [7]
    return {call}
static let r: int64 = go()
pub def answer() -> int32:
    return r as int32
)"},
    {"task", R"(
async def go(x: {value_type}) -> int64:
    let seven: int64 = 7
    let sevens: array[int64, 1] = [7]
    let z = await one()
    return {call}
pub async def answer() -> int32:
    let v: {value_type} = w { n: 1 }
    return (await go(v)) as int32
)"},
};

/// Every kind of method, from every kind of caller.
auto method_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &in : k_owners) {
    for (const auto &takes : k_signatures) {
      // A trait's method states its types.
      if (takes.result.empty() && in.name.ends_with("impl")) {
        continue;
      }
      for (const auto &from : k_callers) {
        if (from.through_bound && !in.in_trait) {
          continue;
        }
        const auto call = fill(in.call, {{"args", takes.args}});
        auto declared =
            fill(in.declarations.substr(1), {{"generics", takes.generics},
                                             {"params", takes.params},
                                             {"result", takes.result},
                                             {"body", takes.body}});
        if (takes.result.empty()) {
          for (auto at = declared.find(" -> :"); at != std::string::npos;
               at = declared.find(" -> :")) {
            declared.erase(at, std::string_view{" -> "}.size());
          }
        }
        cells.push_back(
            {.name =
                 std::format("method/{}_{}/{}", in.name, takes.name, from.name),
             .program = program_of(declared +
                                   fill(from.program.substr(1),
                                        {{"value_type", in.value_type},
                                         {"template_type", in.template_type},
                                         {"call", call}})),
             .result = 7});
      }
    }
  }
  return cells;
}

} // namespace

auto copy_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &pair : k_twins) {
    for (const auto &by : k_copiers) {
      const auto program = fill(by.program, {{"left", pair.left},
                                             {"right", pair.right},
                                             {"read_left", pair.read_left},
                                             {"read_right", pair.read_right}});
      cells.push_back(
          {.name = std::format("copy/{}/{}", pair.name, by.name),
           .program = program_of(std::string(pair.declarations) + program),
           .result = 34});
    }
  }
  for (const auto &row : k_iterations) {
    for (const auto &in : k_loops) {
      if (row.in_task && !in.is_task) {
        continue;
      }
      cells.push_back(
          {.name = std::format("iteration/{}/{}", row.name, in.name),
           .program = program_of(fill(in.program, {{"body", row.body}})),
           .result = row.result});
    }
  }
  for (auto &made : method_cells()) {
    cells.push_back(std::move(made));
  }
  return cells;
}

} // namespace cinder::test_grid
