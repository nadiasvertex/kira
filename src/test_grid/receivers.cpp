#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// How a method takes ownership of `self` and what it does with it. Every body
/// gives 7 from a `w` that holds `a: [3, 4]`, an owned `b` and `n: 1`.
struct taking {
  std::string_view name;
  std::string_view body;
};

const auto k_takings = std::vector<taking>{
    {"read", "return self.a[0] + 4"},
    {"unused", "return 7"},
    {"whole", "let s = self\nreturn s.a[0] + 4"},
    {"part", "let a = self.a\nreturn a[0] + a[1]"},
    {"every_part", "let a = self.a\nlet b = self.b\nreturn a[0] + 4"},
    {"destructured", "let { a: p, b: q, n: k } = self\nreturn p[0] + 4"},
    {"sometimes",
     "if self.n == 2:\n    let s = self\n    return s.n\nreturn self.a[0] + 4"},
    {"part_sometimes",
     "if self.n == 1:\n    let a = self.a\n    return a[0] + 4\nreturn 8"},
    {"changed", "self.a = [7]\nreturn self.a[0]"},
    {"part_replaced", "let a = self.a\nself.a = [a[0], 4]\nlet s = "
                      "self\nreturn s.a[0] + s.a[1]"},
    {"passed_on", "return sum_of(self.a)"},
    {"looped", "var t = 0\nfor x in self.a:\n    t = t + x\nreturn t"},
    {"captured", "let f = move () => self.a[0] + 4\nreturn f() + f() - 7"},
    {"lent_call", "return self.look()"},
    {"left_early",
     "for x in self.a:\n    if x == 3:\n        return x + 4\nreturn 8"},
};

/// What a trait's default can do: it knows only the trait.
const auto k_default_takings = std::vector<taking>{
    {"unused", "return 7"},
    {"lent_call", "return self.look()"},
    {"whole", "let s = self\nreturn s.look()"},
    {"consuming_call", "return self.eat()"},
};

/// Who declares the consuming method `grab`. `{body}` is what it does.
struct owner {
  std::string_view name;
  std::string_view declarations;
  std::string_view type;
  /// The type in a generic caller with the parameter `Q`.
  std::string_view template_type;
  bool in_trait = false;
  bool is_default = false;
  /// Whether `grab` makes a task, which only a task can await.
  bool in_task = false;
};

const auto k_owners = std::vector<owner>{
    {"extend", R"(
type w = { a: list[int32], b: list[int32], n: int32 }
extend w:
    def look(self) -> int32: self.a[0] + 4
    def grab(self: w) -> int32:
        {body}
)",
     "w", "w"},
    {"extend_written_self", R"(
type w = { a: list[int32], b: list[int32], n: int32 }
extend w:
    def look(self) -> int32: self.a[0] + 4
    def grab(self: self) -> int32:
        {body}
)",
     "w", "w"},
    {"generic_extend", R"(
type w[T] = { a: list[int32], b: T, n: int32 }
extend[T] w[T]:
    def look(self) -> int32: self.a[0] + 4
    def grab(self: w[T]) -> int32:
        {body}
)",
     "w[list[int32]]", "w[Q]"},
    {"impl", R"(
type w = { a: list[int32], b: list[int32], n: int32 }
trait takes:
    def grab(self: self) -> int32
extend w:
    def look(self) -> int32: self.a[0] + 4
impl takes for w:
    def grab(self: w) -> int32:
        {body}
)",
     "w", "w", true},
    {"generic_impl", R"(
type w[T] = { a: list[int32], b: T, n: int32 }
trait takes:
    def grab(self: self) -> int32
extend[T] w[T]:
    def look(self) -> int32: self.a[0] + 4
impl[T] takes for w[T]:
    def grab(self: self) -> int32:
        {body}
)",
     "w[list[int32]]", "w[Q]", true},
    {"trait_default", R"(
type w = { a: list[int32], b: list[int32], n: int32 }
trait takes:
    def look(self) -> int32
    def eat(self: self) -> int32
    def grab(self: self) -> int32:
        {body}
impl takes for w:
    def look(self) -> int32: self.a[0] + 4
    def eat(self: w) -> int32: sum_of(self.a)
)",
     "w", "w", true, true},
    {"generic_trait_default", R"(
type w[T] = { a: list[int32], b: T, n: int32 }
trait takes:
    def look(self) -> int32
    def eat(self: self) -> int32
    def grab(self: self) -> int32:
        {body}
impl[T] takes for w[T]:
    def look(self) -> int32: self.a[0] + 4
    def eat(self: self) -> int32: sum_of(self.a)
)",
     "w[list[int32]]", "w[Q]", true, true},
    {"async_extend", R"(
type w = { a: list[int32], b: list[int32], n: int32 }
extend w:
    def look(self) -> int32: self.a[0] + 4
    async def grab(self: w) -> int32:
        let z = await one()
        {body}
)",
     "w", "w", false, false, true},
};

/// Where the receiver comes from, and who calls. `{type}` is the owner's type,
/// `{made}` a new value of it and `{grab}` the call after the receiver, with
/// `{await}` before both.
struct caller {
  std::string_view name;
  std::string_view program;
  bool through_bound = false;
  bool in_task = false;
};

const auto k_callers = std::vector<caller>{
    {"local", R"(
pub def answer() -> int32:
    let x = {made}
    return x.grab()
)"},
    {"temporary", R"(
pub def answer() -> int32:
    return {made}.grab()
)"},
    {"call_result", R"(
def make() -> {type}: {made}
pub def answer() -> int32:
    return make().grab()
)"},
    {"parameter", R"(
def go(x: {type}) -> int32: x.grab()
pub def answer() -> int32:
    return go({made})
)"},
    {"field", R"(
type held = { it: {type}, other: list[int32] }
pub def answer() -> int32:
    let x = held { it: {made}, other: [5] }
    let r = x.it.grab()
    return r + x.other[0] - 5
)"},
    {"tuple_part", R"(
pub def answer() -> int32:
    let x = ({made}, [5])
    return x.0.grab() + x.1[0] - 5
)"},
    {"part_of_call", R"(
def make() -> ({type}, list[int32]): ({made}, [5])
pub def answer() -> int32:
    return make().0.grab()
)"},
    {"popped", R"(
pub def answer() -> int32:
    var xs = [{made}, {made}]
    return (xs.pop() or else {made}).grab()
)"},
    {"loop_variable", R"(
pub def answer() -> int32:
    var t = 0
    for x in [{made}, {made}]:
        t = t + x.grab()
    return t - 7
)"},
    {"pattern_name", R"(
pub def answer() -> int32:
    match @some({made}):
        @some(x) => x.grab()
        @none => 8
)"},
    {"on_one_path", R"(
def go(x: {type}, k: int32) -> int32:
    if k == 1:
        return x.grab()
    return x.look()
pub def answer() -> int32:
    return go({made}, 1) + go({made}, 2) - 7
)"},
    {"assigned_again", R"(
pub def answer() -> int32:
    var x = {made}
    let r = x.grab()
    x = {made}
    return r + x.grab() - 7
)"},
    {"template", R"(
def go[Q](x: {template_type}, q: &Q) -> int32: x.grab()
pub def answer() -> int32:
    let b: list[int32] = [5]
    return go({made}, &b)
)"},
    {"bound", R"(
def go[Q: takes](x: Q) -> int32: x.grab()
pub def answer() -> int32:
    return go({made})
)",
     true},
    {"implicit", R"(
def go(x): x.grab()
pub def answer() -> int32:
    return go({made})
)"},
    {"lambda", R"(
pub def answer() -> int32:
    let f = (x: {type}) => x.grab()
    return f({made})
)"},
    {"static", R"(
static def go() -> int32:
    let x = {made}
    return x.grab()
static let r: int32 = go()
pub def answer() -> int32:
    return r
)"},
    {"task", R"(
async def go(x: {type}) -> int32:
    let z = await one()
    return {await}x.grab()
pub async def answer() -> int32:
    return await go({made})
)",
     false, true},
    {"task_temporary", R"(
pub async def answer() -> int32:
    let r = {await}{made}.grab()
    return r
)",
     false, true},
    {"task_kept", R"(
pub async def answer() -> int32:
    let x = {made}
    let t = async:
        {await}x.grab()
    let z = await one()
    return await t
)",
     false, true},
};

/// A type that is not a struct, with a consuming method of a trait.
struct target {
  std::string_view name;
  std::string_view type;
  std::string_view made;
  std::string_view body;
};

const auto k_targets = std::vector<target>{
    {"scalar", "int32", "(7)", "return self"},
    {"str", "str", "\"seven\"", "return self.len() as int32 + 2"},
    {"string", "string", "\"{3}{4}\"",
     "let s = self\nreturn s.len() as int32 + 5"},
    {"list", "list[int32]", "[3, 4]",
     "var t = 0\nfor x in self:\n    t = t + x\nreturn t"},
    {"list_in_place", "list[int32]", "[3, 4]",
     "self.push(5)\nreturn self[0] + 4"},
    {"array", "array[int32, 2]", "pair_of(3)", "return self[0] + 4"},
    {"tuple", "(list[int32], int32)", "([3, 4], 1)",
     "let xs = self.0\nreturn xs[0] + 4"},
    {"option", "option[list[int32]]", "@some([3, 4])",
     "match self:\n    @some(xs) => sum_of(xs)\n    @none => 8"},
    {"option_if_let", "option[list[int32]]", "@some([3, 4])",
     "if let @some(xs) = self:\n    return sum_of(xs)\nreturn 8"},
    {"option_or_else", "option[list[int32]]", "@some([3, 4])",
     "return sum_of(self or else [1])"},
    {"sum", "sm", "own_list([3, 4])",
     "match self:\n    @own(xs) => sum_of(xs)\n    @left(n) => n\n"
     "    @right(n) => n"},
    {"result", "result[list[int32], str]", "fine([3, 4])",
     "return sum_of(self or else [1])"},
};

/// A use of a receiver the rules forbid.
struct mistake {
  std::string_view name;
  std::string_view program;
};

const auto k_mistakes = std::vector<mistake>{
    {"used_after", R"(
pub def answer() -> int32:
    let x = mk()
    let r = x.grab()
    return r + x.n # mistake
)"},
    {"taken_twice", R"(
pub def answer() -> int32:
    let x = mk()
    let r = x.grab()
    return r + x.grab() # mistake
)"},
    {"taken_in_a_loop", R"(
pub def answer() -> int32:
    let x = mk()
    var r = 0
    for i in 0..2:
        r = r + x.grab() # mistake
    return r
)"},
    {"used_after_one_path", R"(
pub def answer() -> int32:
    let x = mk()
    if x.n == 1:
        let r = x.grab()
    return x.n # mistake
)"},
    {"used_in_its_own_argument", R"(
pub def answer() -> int32:
    let x = mk()
    return x.grab_with(x.n) # mistake
)"},
    {"passed_beside_itself", R"(
pub def answer() -> int32:
    let x = mk()
    return x.grab_both(x) # mistake
)"},
    {"named_trait_used_after", R"(
pub def answer() -> int32:
    let x = mk()
    let r = takes.eat(x)
    return r + x.n # mistake
)"},
    {"named_trait_through_reference", R"(
def go(x: &w) -> int32: takes.eat(x) # mistake
pub def answer() -> int32:
    return go(&mk())
)"},
    {"part_used_after", R"(
pub def answer() -> int32:
    let x = (mk(), 1)
    let r = x.0.grab()
    return r + x.0.n # mistake
)"},
    {"whole_used_after_part", R"(
def eat(x: (w, int32)) -> int32: x.1
pub def answer() -> int32:
    let x = (mk(), 1)
    let r = x.0.grab()
    return r + eat(x) # mistake
)"},
    {"through_reference", R"(
def go(x: &w) -> int32: x.grab() # mistake
pub def answer() -> int32:
    return go(&mk())
)"},
    {"through_mut_reference", R"(
def go(x: &mut w) -> int32: x.grab() # mistake
pub def answer() -> int32:
    var x = mk()
    return go(&mut x)
)"},
    {"element", R"(
pub def answer() -> int32:
    let xs = [mk()]
    return xs[0].grab() # mistake
)"},
    {"borrowed", R"(
pub def answer() -> int32:
    let x = mk()
    let r = &x.a
    let t = x.grab() # mistake
    return t + r[0]
)"},
    {"captured", R"(
pub def answer() -> int32:
    let x = mk()
    let f = () => x.grab() # mistake
    return f() + f()
)"},
    {"captured_before", R"(
pub def answer() -> int32:
    let x = mk()
    let f = () => x.a[0]
    let t = x.grab() # mistake
    return t + f()
)"},
    {"through_shared", R"(
pub def answer() -> int32:
    use std.shared.shared
    let x = shared.new(mk())
    return x.grab() # mistake
)"},
    {"bound_taken_twice", R"(
def go[Q: takes](x: Q) -> int32: x.eat() + x.eat() # mistake
pub def answer() -> int32:
    return go(mk())
)"},
    {"bound_through_reference", R"(
def go[Q: takes](x: &Q) -> int32: x.eat() # mistake
pub def answer() -> int32:
    return go(&mk())
)"},
    {"from_a_lent_self", R"(
extend w:
    def go(self) -> int32: self.grab() # mistake
pub def answer() -> int32:
    return mk().go()
)"},
    {"from_a_mut_self", R"(
extend w:
    def go(mut self) -> int32: self.grab() # mistake
pub def answer() -> int32:
    return mk().go()
)"},
    {"part_of_a_lent_self", R"(
extend w:
    def go(self) -> list[int32]: self.a # mistake
pub def answer() -> int32:
    return mk().go()[0]
)"},
    {"self_used_after_move", R"(
extend w:
    def go(self: w) -> int32:
        let s = self
        return self.n # mistake
pub def answer() -> int32:
    return mk().go()
)"},
    {"self_used_after_part", R"(
extend w:
    def go(self: w) -> int32:
        let s = self.a
        return self.grab() # mistake
pub def answer() -> int32:
    return mk().go()
)"},
    {"self_taken_twice_in_default", R"(
trait twice:
    def eat2(self: self) -> int32
    def go(self: self) -> int32: self.eat2() + self.eat2() # mistake
impl twice for w:
    def eat2(self: w) -> int32: self.n
pub def answer() -> int32:
    return mk().go()
)"},
    {"borrow_of_part_returned", R"(
extend w:
    def go(self: w) -> &list[int32]: &self.a # mistake
pub def answer() -> int32:
    return mk().go()[0]
)"},
    {"borrow_of_self_returned", R"(
extend w:
    def go(self: w) -> &w: &self # mistake
pub def answer() -> int32:
    return mk().go().n
)"},
    {"view_returned", R"(
extend w:
    def go(self: w) -> slice[int32]: self.a[0..1] # mistake
pub def answer() -> int32:
    return mk().go()[0]
)"},
    {"borrow_of_scalar_self_returned", R"(
extend int32:
    def go(self) -> &int32: &self # mistake
pub def answer() -> int32:
    let n: int32 = 3
    return *n.go()
)"},
    {"part_of_a_type_with_drop", R"(
type z = { a: list[int32] }
impl drop for z:
    def drop(mut self) -> unit:
        self.a.push(1)
extend z:
    def go(self: z) -> list[int32]: self.a # mistake
pub def answer() -> int32:
    return z { a: [3] }.go()[0]
)"},
    {"type_of_another", R"(
extend w:
    def go(self: int32) -> int32: 3 # mistake
pub def answer() -> int32: 3
)"},
    {"reference_to_reference", R"(
extend w:
    def go(self: &&w) -> int32: 3 # mistake
pub def answer() -> int32: 3
)"},
    {"hidden_reference", R"(
type lent = &w
extend w:
    def go(self: lent) -> int32: 3 # mistake
pub def answer() -> int32: 3
)"},
    {"one_instance_of_a_generic_type", R"(
type z[T] = { v: T }
extend[T] z[T]:
    def go(self: z[int32]) -> int32: 3 # mistake
pub def answer() -> int32: 3
)"},
};

/// How a trait's method, or its impl's, writes `self`.
struct receiver {
  std::string_view name;
  std::string_view text;
  int mode;
};

const auto k_receivers = std::vector<receiver>{
    {"lent", "self", 0},        {"lent_typed", "self: &self", 0},
    {"mut", "mut self", 1},     {"mut_typed", "self: &mut self", 1},
    {"owned", "self: self", 2},
};

/// The program with each `x.grab()` written as `takes.grab(x)`.
auto with_trait_prefix(std::string_view program) -> std::string {
  constexpr auto call = std::string_view{".grab()"};
  auto out = std::string{};
  for (auto at = program.find(call); at != std::string_view::npos;
       at = program.find(call)) {
    // Back over the receiver, to a space or `(` that is outside its brackets.
    auto from = at;
    for (auto depth = 0; from > 0; --from) {
      const auto before = program[from - 1];
      depth += before == ')' ? 1 : 0;
      if (depth == 0 && std::string_view{" =(\n"}.contains(before)) {
        break;
      }
      depth -= before == '(' ? 1 : 0;
    }
    if (program.substr(from).starts_with("{await}")) {
      from += std::string_view{"{await}"}.size();
    }
    out += program.substr(0, from);
    out += "takes.grab(";
    out += program.substr(from, at - from);
    out += ")";
    program.remove_prefix(at + call.size());
  }
  return out + std::string(program);
}

} // namespace

auto receiver_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  const auto made = std::string_view{"w { a: [3, 4], b: [5], n: 1 }"};
  for (const auto &by : k_owners) {
    for (const auto &does : by.is_default ? k_default_takings : k_takings) {
      const auto declared =
          fill(by.declarations.substr(1), {{"body", does.body}});
      for (const auto &from : k_callers) {
        if ((from.through_bound && !by.in_trait) ||
            (by.in_task && !from.in_task)) {
          continue;
        }
        cells.push_back(
            {.name = std::format("receiver/{}_{}/{}", by.name, does.name,
                                 from.name),
             .program = program_of(
                 declared + fill(from.program.substr(1),
                                 {{"type", by.type},
                                  {"template_type", by.template_type},
                                  {"made", made},
                                  {"await", by.in_task ? "await " : ""}})),
             .result = 7});
        // One way of taking `self` is enough for the other form of the call.
        if (by.in_trait && does.name == "whole" &&
            from.program.contains(".grab()")) {
          auto named = cells.back();
          named.name += "/trait_named";
          named.program = program_of(
              declared + fill(with_trait_prefix(from.program.substr(1)),
                              {{"type", by.type},
                               {"template_type", by.template_type},
                               {"made", made},
                               {"await", ""}}));
          cells.push_back(std::move(named));
        }
      }
    }
  }
  for (const auto &on : k_targets) {
    const auto declared = fill(R"(trait takes:
    def look(self) -> int32
    def grab(self: self) -> int32
impl takes for {type}:
    def look(self) -> int32: 7
    def grab(self: {type}) -> int32:
        {body}
def own_list(xs: list[int32]) -> sm: @own(xs)
def pair_of(n: int32) -> array[int32, 2]: [n, 4]
def fine(xs: list[int32]) -> result[list[int32], str]: @ok(xs)
)",
                               {{"type", on.type}, {"body", on.body}});
    for (const auto &from : k_callers) {
      cells.push_back(
          {.name = std::format("receiver/on_{}/{}", on.name, from.name),
           .program = program_of(declared + fill(from.program.substr(1),
                                                 {{"type", on.type},
                                                  {"template_type", on.type},
                                                  {"made", on.made},
                                                  {"await", ""}})),
           .result = 7});
    }
  }
  for (const auto &wrong : k_mistakes) {
    cells.push_back(
        {.name = std::format("receiver/mistake/{}", wrong.name),
         .program = program_of(
             std::string{
                 R"(type w = { a: list[int32], b: list[int32], n: int32 }
def mk() -> w: w { a: [3, 4], b: [5], n: 1 }
trait takes:
    def eat(self: self) -> int32
impl takes for w:
    def eat(self: w) -> int32: self.n
extend w:
    def grab(self: w) -> int32: self.a[0] + 4
    def grab_with(self: w, k: int32) -> int32: k
    def grab_both(self: w, k: w) -> int32: k.n
)"} + std::string(wrong.program.substr(1))),
         .result = std::nullopt});
  }
  // A method of an impl takes `self` the way its trait declares it, however
  // either is written.
  for (const auto &stated : k_receivers) {
    for (const auto &written : k_receivers) {
      const auto agree = stated.mode == written.mode;
      cells.push_back(
          {.name = std::format("receiver/trait_{}/impl_{}", stated.name,
                               written.name),
           .program = program_of(fill(R"(type w = { a: list[int32] }
trait goes:
    def go({stated}) -> int32
impl goes for w:
    def go({written}) -> int32: self.a[0] + 4{mark}
def through[Q: goes](q: Q) -> int32:
    var x = q
    return x.go()
pub def answer() -> int32:
    var x = w { a: [3] }
    return x.go() + through(w { a: [3] }) - 7
)",
                                      {{"stated", stated.text},
                                       {"written", written.text},
                                       {"mark", agree ? "" : " # mistake"}})),
           .result = agree ? std::optional{7} : std::nullopt});
    }
  }
  // The same call with the trait named, `goes.go(x)`: `x` is lent, changed or
  // taken as `x.go()` would.
  for (const auto &by : k_receivers) {
    for (const auto *binding : {"var", "let"}) {
      const auto fine = by.mode != 1 || std::string_view{binding} == "var";
      cells.push_back(
          {.name = std::format("receiver/trait_named/{}_{}", by.name, binding),
           .program = program_of(fill(R"(type w = { a: list[int32] }
trait goes:
    def go({by}) -> int32
impl goes for w:
    def go({by}) -> int32:
        {body}
pub def answer() -> int32:
    {binding} x = w { a: [3] }
    let r = goes.go(x){mark}
    return {after}
)",
                                      {{"by", by.text},
                                       {"body", by.mode == 1
                                                    ? "self.a[0] = 7\nreturn 0"
                                                    : "return self.a[0] + 4"},
                                       {"binding", binding},
                                       {"mark", fine ? "" : " # mistake"},
                                       {"after", by.mode == 1 ? "r + x.a[0]"
                                                 : by.mode == 0
                                                     ? "r + x.a[0] - 3"
                                                     : "r"}})),
           .result = fine ? std::optional{7} : std::nullopt});
    }
  }
  return cells;
}

} // namespace cinder::test_grid
