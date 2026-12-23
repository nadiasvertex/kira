#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// What an impl of `source` gives as its associated type `item`.
struct item_type {
  std::string_view name;
  std::string_view type;
  std::string_view value; ///< Makes one, inside the impl. `self.n` is 3.
  std::string_view read;  ///< Gives 3 from the item `v`.
};

const auto k_items = std::vector<item_type>{
    {"integer", "int32", "self.n", "v"},
    {"string", "string", "\"ab{self.n}\"", "v.len() as int32"},
    {"list", "list[int32]", "[self.n, 1]", "v[0]"},
    {"tuple", "(int32, string)", "(self.n, \"s{self.n}\")", "v.0"},
    {"struct", "bag", "bag { v: [self.n], n: 1 }", "v.v[0]"},
    {"variant", "sm", "@own([self.n])",
     "match v:\n    @own(xs) => xs[0]\n    @left(_) => 0\n    @right(_) => 0"},
    {"option", "option[string]", "@some(\"ab{self.n}\")",
     "match v:\n    @some(s) => s.len() as int32\n    @none => 0"},
};

/// A way for generic code to come by a `T.item`. `v` is the item in `answer`.
struct route {
  std::string_view name;
  std::string_view program;
};

const auto k_routes = std::vector<route>{
    {"result", R"(
def run[T: source](x: &T) -> T.item: x.get()
pub def answer() -> int32:
    let v = run(&nums { n: 3 })
    {read}
)"},
    {"annotated_local", R"(
def run[T: source](x: &T) -> T.item:
    let v: T.item = x.get()
    let w: (T.item, int32) = (v, 1)
    return w.0
pub def answer() -> int32:
    let v = run(&nums { n: 3 })
    {read}
)"},
    {"argument", R"(
def pass[T: source](x: &T, v: T.item) -> T.item: v
def run[T: source](x: &T) -> T.item: pass(x, x.get())
pub def answer() -> int32:
    let v = run(&nums { n: 3 })
    {read}
)"},
    {"option_parameter", R"(
def run[T: source](x: &T, o: option[T.item]) -> T.item:
    match o:
        @some(v) => return v
        @none => return x.get()
pub def answer() -> int32:
    let v = run(&nums { n: 3 }, @none)
    {read}
)"},
    {"list_of_items", R"(
def run[T: source](x: &T) -> list[T.item]:
    var out: list[T.item] = []
    out.push(x.get())
    out.push(x.get())
    return out
pub def answer() -> int32:
    var xs = run(&nums { n: 3 })
    let v = xs.pop() or else return 0
    {read}
)"},
    {"struct_field", R"(
type held[S: source] = { v: S.item, n: int32 }
def run[S: source](x: &S) -> held[S]: held { v: x.get(), n: 1 }
def open[S: source](h: held[S]) -> S.item: h.v
pub def answer() -> int32:
    let v = open(run(&nums { n: 3 }))
    {read}
)"},
    {"variant_payload", R"(
type held[S: source] =
    | @full(S.item)
    | @empty
def run[S: source](x: &S) -> held[S]: @full(x.get())
pub def answer() -> int32:
    if let @full(v) = run(&nums { n: 3 }):
        {read}
    return 0
)"},
    {"method_of_generic_type", R"(
type wrap[S] = { s: S }
extend[S: source] wrap[S]:
    def mine(self) -> S.item: self.s.get()
pub def answer() -> int32:
    let w = wrap { s: nums { n: 3 } }
    let v = w.mine()
    {read}
)"},
    {"item_of_an_item", R"(
type wrap[S] = { s: S }
impl[S: source] source for wrap[S]:
    type item = (S.item, S.item)
    def get(self) -> (S.item, S.item): (self.s.get(), self.s.get())
def run[T: source](x: &T) -> T.item: x.get()
pub def answer() -> int32:
    let w = wrap { s: wrap { s: nums { n: 3 } } }
    let v = run(&w).1.0
    {read}
)"},
    {"trait_default", R"(
def run[T: source](x: &T) -> (T.item, T.item): x.two()
pub def answer() -> int32:
    let v = run(&nums { n: 3 }).1
    {read}
)"},
    {"function_argument", R"(
def run[T: source, R](x: &T, f: fn(T.item) -> R) -> R: f(x.get())
pub def answer() -> int32:
    let v = run(&nums { n: 3 }, y => y)
    {read}
)"},
    {"lambda_inside", R"(
def run[T: source](x: &T) -> T.item:
    let f = (y: T.item) => (y, 1)
    let r = f(x.get())
    return r.0
pub def answer() -> int32:
    let v = run(&nums { n: 3 })
    {read}
)"},
    {"dropped_items", R"(
def run[T: source](x: &T) -> T.item:
    let a = x.get()
    var b = x.get()
    b = x.get()
    x.get()
    return b
pub def answer() -> int32:
    let v = run(&nums { n: 3 })
    {read}
)"},
    {"task", R"(
async def run[T: source](x: &T) -> list[T.item]:
    let v = x.get()
    let n = await one()
    return [v]
pub async def answer() -> int32:
    let s = nums { n: 3 }
    var xs = await run(&s)
    let v = xs.pop() or else return 0
    {read}
)"},
};

/// An operation the bounds of a parameter allow, in generic code. The body
/// gives an `int32`.
struct operation {
  std::string_view name;
  std::string_view program;
  int result;
};

const auto k_operations = std::vector<operation>{
    {"add_items", R"(
def run[T: source](x: &T) -> T.item where T.item: add + copy:
    let v = x.get()
    return v + v + x.get()
pub def answer() -> int32: run(&nums { n: 3 })
)",
     9},
    {"negate_items", R"(
def run[T: source](x: &T) -> T.item where T.item: neg: -x.get()
pub def answer() -> int32: 5 + run(&nums { n: 3 })
)",
     2},
    {"negate_parameter", R"(
def run[T: neg](x: T) -> T: -x
pub def answer() -> int32: 5 + run(3)
)",
     2},
    {"compare_items", R"(
def run[T: source](x: &T) -> int32 where T.item: eq:
    if x.get() == x.get():
        return 1
    return 0
pub def answer() -> int32: run(&nums { n: 3 })
)",
     1},
    {"category_of_items", R"(
def run[T: source](x: &T) -> int32 where T.item: integer: (x.get() + 1) as int32
pub def answer() -> int32: run(&nums { n: 3 })
)",
     4},
    {"item_of_a_projection", R"(
type outer = { n: int32 }
impl source for outer:
    type item = nums
    def get(self) -> nums: nums { n: self.n }
def run[T: source](x: &T) -> T.item.item where T.item: source, T.item.item: integer:
    let u = x.get()
    let v = u.get()
    return v
pub def answer() -> int32: run(&outer { n: 6 })
)",
     6},
    {"item_named_by_a_parameter", R"(
def run[T: source, U: source](x: &T, y: &U) -> int32 where T.item: integer, U.item: integer:
    return (x.get() as int32) * 10 + (y.get() as int32)
pub def answer() -> int32: run(&nums { n: 3 }, &nums { n: 4 })
)",
     34},
    {"default_of_two_traits", R"(
trait first:
    def a(self) -> int32
    def m(self) -> int32: 1
trait second:
    def b(self) -> int32
    def m(self) -> int32: 2
impl first for nums:
    def a(self) -> int32: 0
impl second for nums:
    def b(self) -> int32: 0
def one_of[T: first](x: &T) -> int32: x.m()
def two_of[T: second](x: &T) -> int32: x.m()
pub def answer() -> int32: one_of(&nums { n: 3 }) * 10 + two_of(&nums { n: 3 })
)",
     12},
    {"index_copy", R"(
def run[C](xs: &C) -> C.output where C: index[usize], C.output: copy: xs[1]
pub def answer() -> int32:
    let xs: list[int32] = [3, 4]
    return run(&xs)
)",
     4},
    {"index_borrow", R"(
def run[C](xs: &C) -> usize where C: index_ref[usize], C.output: show:
    let v = &xs[1]
    return v.show().len()
pub def answer() -> int32:
    let xs = ["a{1}", "bcd{2}"]
    return run(&xs) as int32
)",
     4},
    {"index_of_own_type", R"(
type row = { n: int32 }
impl index[usize] for row:
    type output = int32
    def at(self, i: usize) -> int32: self.n + (i as int32)
def run[C](xs: &C) -> C.output where C: index[usize], C.output: add + copy: xs[1] + xs[2]
pub def answer() -> int32: run(&row { n: 3 })
)",
     9},
    {"index_write", R"(
def run[C](xs: &mut C, v: C.output) -> unit where C: index_set[usize]:
    xs[1] = v
pub def answer() -> int32:
    var xs = [[1], [2]]
    run(&mut xs, [7])
    return xs[1][0]
)",
     7},
    {"loop", R"(
def run[C, E](xs: C, z: E) -> E where C: into_iterator[E], C.iter: iterator[E], E: add + copy:
    var t = z
    for v in xs:
        t = t + v
    return t
pub def answer() -> int32:
    let xs: list[int32] = [1, 2, 4]
    let zero: int32 = 0
    return run(xs, zero)
)",
     7},
    {"loop_in_a_loop", R"(
def run[C, D](xs: C) -> int32 where C: into_iterator[D], C.iter: iterator[D], D: into_iterator[int32], D.iter: iterator[int32]:
    var n = 0
    for d in xs:
        for v in d:
            n = n + v
    return n
pub def answer() -> int32:
    let xs: list[list[int32]] = [[1, 2], [3]]
    return run(xs)
)",
     6},
    {"loop_that_leaves", R"(
def run[C](xs: C) -> int32 where C: into_iterator[string], C.iter: iterator[string]:
    for v in xs:
        return v.len() as int32
    return 0
pub def answer() -> int32: run(["ab{1}", "c{2}", "d{3}"])
)",
     3},
};

/// A mistake with an associated type, or a feature that is not built, on the
/// line that ends in a marker of `grid.h`.
struct mistake {
  std::string_view name;
  std::string_view program;
};

const auto k_mistakes = std::vector<mistake>{
    {"misspelled", R"(
def run[T: source](x: &T) -> T.itme: x.get() # mistake
pub def answer() -> int32: 1
)"},
    {"no_bound", R"(
def run[T](x: &T, v: option[T.item]) -> int32: 1 # mistake
pub def answer() -> int32: 1
)"},
    {"two_bounds", R"(
trait other:
    type item
def run[T: source + other](x: &T) -> T.item: x.get() # mistake
pub def answer() -> int32: 1
)"},
    {"operator_without_bound", R"(
def run[T: source](x: &T) -> T.item:
    return x.get() + x.get() # mistake
pub def answer() -> int32: 1
)"},
    {"moved_twice", R"(
def run[T: source](x: &T) -> (T.item, T.item):
    let v = x.get()
    return (v, v) # mistake
pub def answer() -> int32: 1
)"},
    {"items_of_two_parameters", R"(
def run[T: source, U: source](x: &T, y: &U) -> T.item:
    return y.get() # mistake
pub def answer() -> int32: 1
)"},
    {"item_where_a_type_is_wanted", R"(
def run[T: source](x: &T) -> int32:
    return x.get() # mistake
pub def answer() -> int32: 1
)"},
    {"bound_not_met", R"(
def run[T: source](x: &T) -> int32 where T.item: float: 1
pub def answer() -> int32:
    return run(&nums { n: 3 }) # mistake
)"},
    {"wrong_item_argument", R"(
def run[T: source](x: &T, v: T.item) -> int32: 1
pub def answer() -> int32:
    return run(&nums { n: 3 }, "s") # mistake
)"},
    {"index_key", R"(
def run[C](xs: &C) -> C.output where C: index[usize], C.output: copy:
    return xs["s"] # mistake
pub def answer() -> int32: 1
)"},
    {"index_write_without_bound", R"(
def run[C](xs: &mut C, v: C.output) -> unit where C: index[usize]:
    xs[0] = v # mistake
pub def answer() -> int32: 1
)"},
    {"index_moves_an_element", R"(
def run[C](xs: &C) -> C.output where C: index[usize]:
    return xs[0] # mistake
pub def answer() -> int32: 1
)"},
    {"element_changed_in_place", R"(
def run[C](xs: &mut C) -> unit where C: index_mut[usize]:
    let p = &mut xs[0] # unbuilt
pub def answer() -> int32: 1
)"},
    {"type_argument_without_bound", R"(
type held[S: source] = { v: S.item }
pub def answer() -> int32:
    let h = held[int32] { v: 3 } # mistake
    return 1
)"},
    {"type_annotation_without_bound", R"(
type held[S: source] = { v: S.item }
def run(h: held[int32]) -> int32: 1 # mistake
pub def answer() -> int32: 1
)"},
    {"solved_type_without_bound", R"(
type held[S: source] = { s: S, v: S.item }
pub def answer() -> int32:
    let h = held { s: 3, v: 3 } # mistake
    return 1
)"},
    {"result_may_borrow_a_local", R"(
def run[T: source](x: T) -> T.item:
    return x.get() # mistake
pub def answer() -> int32: 1
)"},
};

/// The trait every program here reads an associated type of, and its impl for
/// `nums`, whose item is `{type}`.
constexpr auto k_source = std::string_view{R"(
trait source:
    type item
    def get(self) -> self.item
    def two(self) -> (self.item, self.item):
        return (self.get(), self.get())
type nums = { n: int32 }
impl source for nums:
    type item = {type}
    def get(self) -> {type}: {value}
)"};

auto with_source(const item_type &item, std::string_view program)
    -> std::string {
  return program_of(
      fill(k_source, {{"type", item.type}, {"value", item.value}}) +
      std::string(program));
}

} // namespace

auto projection_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &item : k_items) {
    for (const auto &by : k_routes) {
      const auto read = std::format("return {}", item.read);
      cells.push_back(
          {.name = std::format("item/{}/{}", item.name, by.name),
           .program = with_source(item, fill(by.program, {{"read", read}})),
           .result = 3});
    }
  }
  const auto &integer = k_items.front();
  for (const auto &row : k_operations) {
    cells.push_back({.name = std::format("through_bound/{}", row.name),
                     .program = with_source(integer, row.program),
                     .result = row.result});
  }
  for (const auto &row : k_mistakes) {
    cells.push_back({.name = std::format("associated_mistake/{}", row.name),
                     .program = with_source(integer, row.program),
                     .result = std::nullopt});
  }
  return cells;
}

} // namespace cinder::test_grid
