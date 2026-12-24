#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// A pattern that names a part `k` of a value reached through a reference. A
/// `copy` part is copied, so `k` keeps its value whatever happens to the
/// place. Any other part is borrowed, so the place cannot change while `k` is
/// used.
struct part {
  std::string_view name;
  subject of;             ///< The value: `k` holds 5.
  std::string_view other; ///< What is written over it.
  std::string_view text;  ///< The pattern.
  std::string_view read;  ///< An `int32` read from `k`.
  bool copies = false;
  bool always = false; ///< The pattern matches every value of the type.
};

const auto k_parts = std::vector<part>{
    {"tuple_copy", {"(int32, int32)", "(1, 5)"}, "(1, 9)", "(_, k)", "k", true,
     true},
    {"struct_copy", {"pt", "pt { a: 1, b: 5 }"}, "pt { a: 1, b: 9 }",
     "{b: k, ..}", "k", true, true},
    {"array_copy", {"array[int32, 2]", "[1, 5]"}, "[1, 9]", "[_, k]", "k",
     true, true},
    {"list_copy", {"list[int32]", "[1, 5]"}, "[1]", "[_, k]", "k", true},
    {"variant_copy", {"sm", "@left(5)"}, "@own([9])", "@left(k)", "k", true},
    {"option_copy", {"option[int32]", "@some(5)"}, "@none", "@some(k)", "k",
     true},
    {"copy_beside_owned", {"(list[int32], int32)", "([1], 5)"}, "([1], 9)",
     "(_, k)", "k", true, true},
    {"copy_in_owned", {"option[(list[int32], int32)]", "@some(([1], 5))"},
     "@none", "@some((_, k))", "k", true},
    {"alternatives_copy", {"sm", "@right(5)"}, "@own([9])",
     "@left(k) | @right(k)", "k", true},
    {"whole_copy", {"option[int32]", "@some(5)"}, "@none",
     "@some(_) as k", "(k or else 9)", true},
    {"tuple_owned", {"(list[int32], int32)", "([5], 1)"}, "([9], 1)", "(k, _)",
     "k[0]", false, true},
    {"struct_owned", {"bag", "bag { v: [5], n: 1 }"}, "bag { v: [9], n: 1 }",
     "{v: k, ..}", "k[0]", false, true},
    {"array_owned", {"array[list[int32], 2]", "[[1], [5]]"}, "[[1], [9]]",
     "[_, k]", "k[0]", false, true},
    {"list_owned", {"list[list[int32]]", "[[1], [5]]"}, "[[1]]", "[_, k]",
     "k[0]"},
    {"variant_owned", {"sm", "@own([5])"}, "@left(9)", "@own(k)", "k[0]"},
    {"option_owned", {"option[list[int32]]", "@some([5])"}, "@none",
     "@some(k)", "k[0]"},
    {"nested_owned", {"option[(list[int32], int32)]", "@some(([5], 1))"},
     "@none", "@some((k, 1))", "k[0]"},
    {"alternatives_owned",
     {"result[list[int32], list[int32]]", "@err([5])"},
     "@ok([9])",
     "@ok(k) | @err(k)",
     "k[0]",
     false,
     true},
    {"whole_owned", {"option[list[int32]]", "@some([5])"}, "@none",
     "@some(_) as k", "k.show_first()"},
};

/// Where the name is made, and how the place is written while it is used. The
/// holes are {type}, {value}, {other}, {pattern} and {read}. `# writes` marks
/// the write, which is the mistake when `k` borrows.
struct change {
  std::string_view name;
  bool refutable = true; ///< Takes a pattern that may not match.
  std::string_view program;
};

const auto k_changes = std::vector<change>{
    {"let", false, R"(
def run(p: &mut {type}) -> int32:
    let {pattern} = p
    *p = {other} # writes
    return {read}
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"let_deref", false, R"(
def run(p: &mut {type}) -> int32:
    let {pattern} = *p
    *p = {other} # writes
    return {read}
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"let_else", true, R"(
def run(p: &mut {type}) -> int32:
    let {pattern} = p else:
        return 8
    *p = {other} # writes
    return {read}
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"if_let", true, R"(
def run(p: &mut {type}) -> int32:
    if let {pattern} = *p:
        *p = {other} # writes
        return {read}
    return 8
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"while_let", true, R"(
def run(p: &mut {type}) -> int32:
    while let {pattern} = p:
        *p = {other} # writes
        return {read}
    return 8
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"match", true, R"(
def put(p: &mut {type}, v: {type}) -> int32:
    *p = v
    return 0
def run(p: &mut {type}) -> int32:
    return match p:
        {pattern} => put(p, {other}) + {read} # writes
        _ => 8
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"guard", true, R"(
def put(p: &mut {type}, v: {type}) -> bool:
    *p = v
    return true
def run(p: &mut {type}) -> int32:
    return match *p:
        ({pattern}) if put(p, {other}) => {read} # mistake
        _ => 8
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"owner", true, R"(
pub def answer() -> int32:
    var v: {type} = {value}
    let p = &mut v
    let {pattern} = p else:
        return 8
    v = {other} # writes
    return {read}
)"},
    {"loop", true, R"(
def run(p: &mut {type}) -> int32:
    var t = 0
    let {pattern} = p else:
        return 8
    for i in 0..2:
        t = t + {read}
        *p = {other} # writes
    return t - 5
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"field_of_self", true, R"(
type cell_of = { p: {type}, n: int32 }
extend cell_of:
    def put(mut self, v: {type}) -> unit:
        self.p = v
    def run(mut self) -> int32:
        if let {pattern} = self.p:
            self.n = 7
            self.put({other}) # writes
            return {read}
        return 8
pub def answer() -> int32:
    var v = cell_of { p: {value}, n: 1 }
    return v.run()
)"},
    {"element", true, R"(
pub def answer() -> int32:
    var v: list[{type}] = [{value}]
    if let {pattern} = v[0]:
        v.clear() # writes
        return {read}
    return 8
)"},
    {"captured", true, R"(
pub def answer() -> int32:
    var v: {type} = {value}
    let f = () => :
        let {pattern} = &mut v else:
            return 8
        v = {other} # writes
        {read}
    return f()
)"},
    {"task", true, R"(
async def run(p: &mut {type}) -> int32:
    let {pattern} = p else:
        return 8
    let z = await one()
    *p = {other} # writes
    return {read}
pub async def answer() -> int32:
    var v: {type} = {value}
    return await run(&mut v)
)"},
    {"template", true, R"(
def run[X](p: &mut {type}, x: X) -> int32:
    let {pattern} = p else:
        return 8
    *p = {other} # writes
    return {read}
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v, "s")
)"},
    {"unannotated", true, R"(
def run(p):
    let {pattern} = p else:
        return 8
    *p = {other} # writes
    return {read}
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"in_closure", true, R"(
def run(p: &mut {type}) -> int32:
    let {pattern} = p else:
        return 8
    let f = () => {read}
    *p = {other} # writes
    return f()
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"},
    {"escaping_closure", true, R"(
def run() -> fn() -> int32:
    let v: {type} = {value}
    let {pattern} = &v else:
        return () => 8
    return () => {read} # writes
pub def answer() -> int32:
    let f = run()
    return f()
)"},
    {"moved_place", true, R"(
pub def answer() -> int32:
    let v: {type} = {value}
    let {pattern} = &v else:
        return 8
    let w = v # writes
    return {read}
)"},
    {"mutex_guard", true, R"(
pub def answer() -> int32:
    let v: {type} = {value}
    let m = mutex.new(v)
    var g = m.lock()
    let {pattern} = *g else:
        return 8
    g.set({other}) # writes
    return {read}
)"},
};

/// The place is written once the name is no longer used.
const auto k_after = change{"used_before", true, R"(
def run(p: &mut {type}) -> int32:
    let {pattern} = p else:
        return 8
    let got = {read}
    *p = {other}
    return got
pub def answer() -> int32:
    var v: {type} = {value}
    return run(&mut v)
)"};

/// An element of a list reached by name: `xs.at(0)`, which borrows it, or
/// `xs.index_at(0)`, which copies it. `{read}` is the `*`
/// that reads a number through the reference, and `{body}` gives an `int32`
/// from `e`.
const auto k_takes = std::vector<type_state>{
    {.name = "value", .program = R"(
pub def answer() -> int32:
    let xs: list[{type}] = [{value}]
    let e = {read}xs.{method}(0) # takes
    return {body}
)"},
    {.name = "reference", .program = R"(
def run(xs: &list[{type}]) -> int32:
    let e = {read}xs.{method}(0) # takes
    return {body}
pub def answer() -> int32:
    let xs: list[{type}] = [{value}]
    return run(&xs)
)"},
    {.name = "discarded", .program = R"(
pub def answer() -> int32:
    let xs: list[{type}] = [{value}]
    let _ = {read}xs.{method}(0) # takes
    let e = &xs[0]
    return {body}
)"},
    {.name = "captured", .program = R"(
pub def answer() -> int32:
    let xs: list[{type}] = [{value}]
    let f = () => {read}xs.{method}(0) # takes
    let e = f()
    return {body}
)"},
    {.name = "task", .program = R"(
async def run(xs: &list[{type}]) -> int32:
    let z = await one()
    let e = {read}xs.{method}(0) # takes
    return {body}
pub async def answer() -> int32:
    let xs: list[{type}] = [{value}]
    return await run(&xs)
)"},
    {.name = "unannotated", .program = R"(
def first(xs):
    return {read}xs.{method}(0) # takes
pub def answer() -> int32:
    let xs: list[{type}] = [{value}]
    let e = first(&xs)
    return {body}
)"},
};

/// The same in code that does not know the element: a mistake unless a bound
/// says it is `copy`.
const auto k_open_takes = std::vector<type_state>{
    {.name = "template", .program = R"(
def first[X{bound}](xs: &list[X]) -> X:
    return {read}xs.{method}(0) # takes
pub def answer() -> int32:
    let xs: list[int32] = [5]
    return first(&xs)
)"},
    {.name = "method", .program = R"(
extend[X{bound}] list[X]:
    def first_one(self) -> X:
        return {read}self.{method}(0) # takes
pub def answer() -> int32:
    let xs: list[int32] = [5]
    return xs.first_one()
)"},
    {.name = "through_bound", .program = R"(
def first[C](xs: &C) -> C.output where C: index[usize]{output_bound}:
    return xs.index_at(0) # takes
pub def answer() -> int32:
    let xs: list[int32] = [5]
    return first(&xs)
)"},
};

/// Mistakes with the reference `xs.at(0)` gives.
const auto k_at_mistakes = std::vector<type_state>{
    {.name = "changed_while_used", .program = R"(
pub def answer() -> int32:
    var xs: list[{type}] = [{value}]
    let e = xs.at(0)
    xs.push({value}) # takes
    return {body}
)"},
    {.name = "outlives_the_list", .program = R"(
def run() -> &{type}:
    let xs: list[{type}] = [{value}]
    return xs.at(0) # takes
pub def answer() -> int32: 5
)"},
    {.name = "written_through", .program = R"(
pub def answer() -> int32:
    var xs: list[{type}] = [{value}]
    *xs.at(0) = {value} # takes
    return 5
)"},
    {.name = "no_method_of_the_bound", .program = R"(
def run[C](xs: &C) -> unit where C: index_ref[usize]:
    let e = xs.at(0) # takes
pub def answer() -> int32: 5
)"},
};

/// `program` with the line that ends in `marker` marked as the mistake, or
/// with no mark when it is none.
auto marked(std::string program, std::string_view marker, bool mistake)
    -> std::string {
  const auto at = program.find(marker);
  if (at != std::string::npos) {
    program.replace(at, marker.size(), mistake ? k_mistake_marker : "");
  }
  return program;
}

auto part_cell(const part &row, const change &in, std::optional<int> result)
    -> cell {
  const auto program = fill(in.program, {{"type", row.of.type},
                                         {"value", row.of.value},
                                         {"other", row.other},
                                         {"pattern", row.text},
                                         {"read", row.read}});
  return {.name = std::format("borrow/{}/{}", row.name, in.name),
          .program = program_of(
              std::string("use std.sync.mutex\n"
                          "extend option[list[int32]]:\n"
                          "    def show_first(self) -> int32:\n"
                          "        return match self:\n"
                          "            @some(xs) => xs[0]\n"
                          "            @none => 9\n") +
              marked(program, "# writes", !row.copies)),
          .result = result};
}

} // namespace

auto borrow_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &row : k_parts) {
    for (const auto &in : k_changes) {
      if (!in.refutable && !row.always) {
        continue;
      }
      const auto result = row.copies && in.name != "guard" ? std::optional{5}
                                                           : std::nullopt;
      cells.push_back(part_cell(row, in, result));
    }
    cells.push_back(part_cell(row, k_after, 5));
  }
  for (const auto copies : {true, false}) {
    const auto element = copies ? std::string_view("copy") : "owned";
    const auto result = copies ? std::optional{5} : std::nullopt;
    for (const auto &in : k_takes) {
      for (const auto method : {"at", "index_at"}) {
        const auto lends = method == std::string_view("at");
        // `at` gives a reference to an element of any type.
        const auto valid = copies || lends;
        const auto program =
            fill(in.program, {{"method", method},
                              {"read", copies && lends ? "*" : ""},
                              {"type", copies ? "int32" : "list[int32]"},
                              {"value", copies ? "5" : "[5]"},
                              {"body", !copies                 ? "e[0]"
                                       : in.name == "discarded" ? "*e"
                                                                : "e"}});
        cells.push_back({.name = std::format("take/{}/{}/{}", method, element,
                                             in.name),
                         .program = program_of(marked(program, "# takes", !valid)),
                         .result = valid ? std::optional{5} : std::nullopt});
      }
    }
    for (const auto &in : k_open_takes) {
      for (const auto method : {"at", "index_at"}) {
        const auto program = fill(
            in.program, {{"method", method},
                         {"read",
                          copies && method == std::string_view("at") ? "*" : ""},
                         {"bound", copies ? ": copy" : ""},
                         {"output_bound", copies ? ", C.output: copy" : ""}});
        cells.push_back({.name = std::format("take/{}/{}/{}", method, element,
                                             in.name),
                         .program =
                             program_of(marked(program, "# takes", !copies)),
                         .result = result});
        if (in.name == "through_bound") {
          break; // It names `index_at` itself.
        }
      }
    }
    for (const auto &in : k_at_mistakes) {
      const auto program =
          fill(in.program, {{"type", copies ? "int32" : "list[int32]"},
                            {"value", copies ? "5" : "[5]"},
                            {"body", copies ? "*e" : "e[0]"}});
      cells.push_back({.name = std::format("at_mistake/{}/{}", element, in.name),
                       .program = program_of(marked(program, "# takes", true)),
                       .result = std::nullopt});
    }
  }
  return cells;
}

} // namespace cinder::test_grid
