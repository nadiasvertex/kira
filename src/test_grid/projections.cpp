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
    def index_at(self, i: usize) -> int32: self.n + (i as int32)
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
    {"index_borrow_mutably", R"(
def run[C](xs: &mut C, v: C.output) -> unit where C: index_mut[usize]:
    let p = &mut xs[1]
    *p = v
pub def answer() -> int32:
    var xs = [[1], [2]]
    run(&mut xs, [7])
    return xs[1][0] * 10 + xs[0][0]
)",
     71},
    {"index_add_in_place", R"(
def run[C](xs: &mut C, v: C.output) -> unit where C: index_mut[usize], C.output: add + copy:
    xs[1] += v
    xs[1] += v
pub def answer() -> int32:
    var xs: list[int32] = [3, 4]
    run(&mut xs, 5)
    return xs[1] * 10 + xs[0]
)",
     143},
    {"index_lend_to_a_function", R"(
def put[T](p: &mut T, v: T) -> unit:
    *p = v
def run[C](xs: &mut C, v: C.output) -> unit where C: index_mut[usize]:
    put(&mut xs[0], v)
pub def answer() -> int32:
    var xs = ["a{1}", "b{2}"]
    run(&mut xs, "long{3}")
    return xs[0].len() as int32
)",
     5},
    {"index_method_that_changes", R"(
trait bump:
    def bump(mut self) -> unit
impl bump for nums:
    def bump(mut self) -> unit:
        self.n += 1
def run[C](xs: &mut C) -> unit where C: index_mut[usize] + index_ref[usize], C.output: bump:
    xs[0].bump()
    xs[0].bump()
pub def answer() -> int32:
    var xs = [nums { n: 3 }]
    run(&mut xs)
    return xs[0].n
)",
     5},
    {"index_in_a_nested_collection", R"(
def run[C](xs: &mut C, v: C.output.output) -> unit where C: index_mut[usize] + index_ref[usize], C.output: index_mut[usize]:
    let p = &mut xs[1][0]
    *p = v
pub def answer() -> int32:
    var xs: list[list[int32]] = [[1], [2]]
    run(&mut xs, 7)
    return xs[1][0] * 10 + xs[0][0]
)",
     71},
    {"index_mut_of_own_type", R"(
type row = { a: int32, b: int32 }
impl index[usize] for row:
    type output = int32
    def index_at(self, i: usize) -> int32: if i == 0: self.a else: self.b
impl index_mut[usize] for row:
    def at_mut(mut self, i: usize) -> self.output_mut:
        if i == 0:
            return &mut self.a
        return &mut self.b
def run[C](xs: &mut C, v: C.output) -> unit where C: index_mut[usize], C.output: add + copy:
    xs[1] += v
    let p = &mut xs[0]
    *p = xs_value(v)
def xs_value[T](v: T) -> T: v
pub def answer() -> int32:
    var r = row { a: 1, b: 2 }
    run(&mut r, 4)
    let q = &mut r[0]
    *q += 1
    return r[0] * 10 + r[1]
)",
     56},
    {"mutable_view", R"(
def fill_two(s: &mut slice_mut[int32]) -> unit:
    s[0] = 8
    s[1] = 9
def run[C](xs: &mut C, f: fn(&mut C.view) -> unit) -> unit where C: index_view_mut[range[usize]]:
    f(&mut xs[1..3])
pub def answer() -> int32:
    var xs: list[int32] = [1, 2, 3, 4]
    run(&mut xs, s => fill_two(s))
    return xs[1] * 100 + xs[2] * 10 + xs[3]
)",
     894},
    {"mutable_view_of_own_type", R"(
type pair = { a: int32, b: int32 }
type row = { ps: list[pair] }
impl index[range[usize]] for row:
    type output = usize
    def index_at(self, i: range[usize]) -> usize: i.end - i.start
impl index_view_mut[range[usize]] for row:
    type view = slice_mut[pair]
    def view_mut(mut self, i: range[usize]) -> slice_mut[pair]:
        return self.ps.view_mut(i)
def set_first(s: &mut slice_mut[pair]) -> unit:
    s[0].b = 6
pub def answer() -> int32:
    var r = row { ps: [pair { a: 1, b: 2 }, pair { a: 3, b: 4 }] }
    set_first(&mut r[1..2])
    return r.ps[1].b * 10 + r[0..2] as int32
)",
     62},
    {"loop_by_the_traits_own_bound", R"(
def run[C, E](xs: C, z: E) -> E where C: into_iterator[E], E: add + copy:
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
    {"iterator_by_the_traits_own_bound", R"(
def sum[I](it: I) -> int32 where I: iterator[int32]:
    var t = 0
    for v in it:
        t += v
    return t
def run[C](xs: C) -> int32 where C: into_iterator[int32]: sum(xs.into_iter())
pub def answer() -> int32:
    let xs: list[int32] = [1, 2, 5]
    return run(xs)
)",
     8},
    {"bound_in_a_trait", R"(
trait measured:
    type size: integer
    type name: show + eq
    def size(self) -> self.size
    def name(self) -> self.name
impl measured for nums:
    type size = int64
    type name = string
    def size(self) -> int64: 6
    def name(self) -> string: "ab{self.n}"
def run[T: measured](x: T) -> int32:
    if x.name() == x.name():
        return (x.size() * 10 + 1) as int32 + (x.name().show().len() as int32)
    return 0
pub def answer() -> int32: run(nums { n: 3 })
)",
     64},
    {"bound_in_a_required_trait", R"(
trait measured:
    type size: integer
    def size(self) -> self.size
trait weighed requires measured:
    def weight(self) -> self.size
impl measured for nums:
    type size = int64
    def size(self) -> int64: 6
impl weighed for nums:
    def weight(self) -> int64: 20
def run[T: weighed](x: &T) -> T.size: x.size() + x.weight() + 1
pub def answer() -> int32: run(&nums { n: 3 }) as int32
)",
     27},
    {"bound_that_names_its_trait", R"(
trait step:
    type next: step
    def next(self) -> self.next
    def depth(self) -> int32
type even = { n: int32 }
type odd = { n: int32 }
impl step for even:
    type next = odd
    def next(self) -> odd: odd { n: self.n + 1 }
    def depth(self) -> int32: self.n * 10
impl step for odd:
    type next = even
    def next(self) -> even: even { n: self.n + 1 }
    def depth(self) -> int32: self.n * 100
def run[T: step](x: &T) -> int32:
    let a = x.next()
    let b = a.next()
    let c = b.next()
    return a.depth() + b.depth() + c.depth()
pub def answer() -> int32: run(&even { n: 0 })
)",
     420},
    {"bound_on_the_traits_parameter", R"(
trait keyed[K]:
    type keys: into_iterator[K]
    def keys(self) -> self.keys
impl keyed[int32] for nums:
    type keys = list[int32]
    def keys(self) -> list[int32]: [self.n, 4]
def run[K, T: keyed[K]](x: &T, z: K) -> K where K: add + copy:
    var t = z
    for k in x.keys():
        t = t + k
    return t
pub def answer() -> int32:
    let zero: int32 = 0
    return run(&nums { n: 3 }, zero)
)",
     7},
    {"bound_met_by_a_parameter", R"(
trait measured:
    type size: integer
    def size(self) -> self.size
type wrap[S] = { s: S }
impl measured for nums:
    type size = int32
    def size(self) -> int32: self.n
impl[S: measured] measured for wrap[S]:
    type size = S.size
    def size(self) -> S.size: self.s.size() + 1
def run[T: measured](x: &T) -> T.size: x.size() + 1
pub def answer() -> int32: run(&wrap { s: nums { n: 3 } })
)",
     5},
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
    {"known_type_in_a_static_if", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T) -> int64 where T.part: copy:
    static if is_same[T.part, int64]():
        let n: T.part = 3
        var t = x.part() * 2 + n
        t += x.part()
        return t
    else:
        return 1
pub def answer() -> int32: (run(&big { n: 5 }) + run(&flag { n: true })) as int32
)",
     19},
    {"known_type_as_a_tail", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T) -> T.part where T.part: copy:
    let v = x.part()
    static if is_same[int64, T.part]():
        v + 1
    else:
        v
pub def answer() -> int32: run(&big { n: 5 }) as int32 + (if run(&flag { n: true }): 10 else: 0)
)",
     16},
    {"known_type_inside_a_list", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def fill[T: src](x: &T, xs: &mut list[T.part]) where T.part: copy:
    static if is_same[T.part, int64]():
        let ys: list[int64] = [x.part(), 1]
        let zs: list[T.part] = ys
        xs.push(3)
        xs.push(zs[0])
        let add = (y) => y + x.part()
        xs.push(add(10))
pub def answer() -> int32:
    let one = big { n: 5 }
    let two = flag { n: true }
    var xs: list[int64] = []
    var fs: list[bool] = []
    fill(&one, &mut xs)
    fill(&two, &mut fs)
    var t: int64 = fs.len() as int64
    for v in xs:
        t += v
    return t as int32
)",
     23},
    {"known_type_in_the_other_branch", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T) -> int64:
    static if not is_same[T.part, int64]():
        return 1
    else:
        return x.part()
pub def answer() -> int32: (run(&big { n: 5 }) + run(&flag { n: true })) as int32
)",
     6},
    {"known_type_past_a_static_if", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T) -> int64 where T.part: integer:
    static if not is_same[T.part, int64]():
        return 1
    return x.part()
pub def answer() -> int32: run(&big { n: 5 }) as int32
)",
     5},
    {"known_name_or_category", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def by_name[T: src](x: &T) -> int64:
    static if T.part.name() == "int64":
        return x.part()
    return 1
def by_category[T: src](x: &T) -> T.part:
    static if is_integer[T.part]():
        return x.part() + 1
    return x.part()
pub def answer() -> int32:
    return (by_name(&big { n: 5 }) + by_name(&flag { n: true }) + by_category(&big { n: 5 })) as int32
)",
     12},
    {"known_trait_or_copy", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def twice[T: src](x: &T) -> int32:
    static if implements[T.part, copy]():
        let v = x.part()
        let a = v
        let b = v
        return 2
    return 1
def text[T: src](x: &T) -> string:
    static if implements[T.part, show]():
        return x.part().show()
    return "no".to_string()
pub def answer() -> int32: twice(&big { n: 5 }) * 10 + text(&flag { n: true }).len() as int32
)",
     24},
    {"known_type_of_a_parameter", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: copy](x: T) -> int64:
    static if is_same[T, int64]():
        let r = &x
        return *r + 1
    return 1
def text[T: copy](x: T) -> str:
    static if is_same[T, str]():
        if x == "ab":
            return x
    return "none"
pub def answer() -> int32:
    return (run(int64(5)) + run(true)) as int32 * 10 + (text("ab").len() + text(1).len()) as int32
)",
     76},
    {"known_type_in_a_recursive_call", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T, deep: bool) -> int64:
    static if is_same[T.part, int64]():
        if deep:
            return x.part() + run(&flag { n: true }, false) + run(x, false)
        return x.part()
    return 7
pub def answer() -> int32: run(&big { n: 5 }, true) as int32
)",
     17},
    {"call_of_itself_at_an_item", R"(
trait step:
    type next: step
    def next(self) -> self.next
    def depth(self) -> int32
type even = { n: int32 }
type odd = { n: int32 }
impl step for even:
    type next = odd
    def next(self) -> odd: odd { n: self.n + 1 }
    def depth(self) -> int32: self.n * 10
impl step for odd:
    type next = even
    def next(self) -> even: even { n: self.n + 1 }
    def depth(self) -> int32: self.n * 100
def run[T: step](x: &T, left: int32) -> int32:
    if left == 0:
        return x.depth()
    let y = x.next()
    return x.depth() + run(&y, left - 1)
pub def answer() -> int32: run(&even { n: 0 }, 3)
)",
     420},
    {"type_that_follows_a_chain", R"(
trait step:
    type next: step
type even = { n: int32 }
type odd = { n: int32 }
type top = { n: int32 }
impl step for top:
    type next = even
impl step for even:
    type next = odd
impl step for odd:
    type next = even
type tree[T: step] = { n: int32, below: list[tree[T.next]] }
def sum[T: step](t: &tree[T]) -> int32:
    var s = t.n
    for u in &t.below:
        s += sum(u)
    return s
def fifth[T: step](t: &tree[T]) -> int32: t.below[0].below[0].below[0].below[0].below[0].n
def down(n: int32) -> tree[even]:
    if n < 2:
        return tree { n: n, below: [] }
    return tree { n: n, below: [tree { n: n - 1, below: [down(n - 2)] }] }
pub def answer() -> int32:
    let t: tree[top] = tree { n: 100, below: [down(6), down(1)] }
    return sum(&t) + fifth(&t)
)",
     124},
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
    {"other_type_in_a_static_if", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T) -> T.part:
    static if is_same[T.part, int64]():
        return true # mistake
    return x.part()
pub def answer() -> int32: 1
)"},
    {"known_type_after_its_branch", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T) -> int64:
    var n = 0
    static if is_same[T.part, int64]():
        n = 1
    return x.part() # mistake
pub def answer() -> int32: 1
)"},
    {"one_of_two_types", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T) -> int32:
    static if is_same[T.part, int64]() or is_same[T.part, int32]():
        return x.part() # mistake
    return 1
pub def answer() -> int32: 1
)"},
    {"own_function_named_is_same", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def is_same[A, B]() -> bool: true
def run[T: src](x: &T) -> int64:
    static if is_same[T.part, int64]():
        return x.part() # mistake
    return 1
pub def answer() -> int32: 1
)"},
    {"copied_in_the_other_branch", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T) -> (T.part, T.part):
    let v = x.part()
    static if implements[T.part, copy]():
        return (v, v)
    else:
        return (v, v) # mistake
pub def answer() -> int32: 1
)"},
    {"condition_on_an_unknown_item", R"(
trait src:
    type part
    def part(self) -> self.part
type big = { n: int64 }
type flag = { n: bool }
impl src for big:
    type part = int64
    def part(self) -> int64: self.n
impl src for flag:
    type part = bool
    def part(self) -> bool: self.n
def run[T: src](x: &T) -> int32:
    static if implements[T.piece, copy](): # mistake
        return 1
    return 2
pub def answer() -> int32: 1
)"},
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
    {"element_changed_without_bound", R"(
def run[C](xs: &mut C) -> unit where C: index_ref[usize]:
    let p = &mut xs[0] # mistake
pub def answer() -> int32: 1
)"},
    {"element_added_to_without_bound", R"(
def run[C](xs: &mut C, v: C.output) -> unit where C: index_set[usize], C.output: add + copy:
    xs[0] += v # mistake
pub def answer() -> int32: 1
)"},
    {"element_changed_through_a_shared_reference", R"(
def run[C](xs: &C, v: C.output) -> unit where C: index_mut[usize]:
    let p = &mut xs[0] # mistake
pub def answer() -> int32: 1
)"},
    {"element_added_to_through_a_shared_reference", R"(
def run[C](xs: &C, v: C.output) -> unit where C: index_mut[usize], C.output: add + copy:
    xs[0] += v # mistake
pub def answer() -> int32: 1
)"},
    {"element_borrowed_mutably_twice", R"(
def run[C](xs: &mut C, v: C.output) -> unit where C: index_mut[usize]:
    let p = &mut xs[0]
    let q = &mut xs[1] # mistake
    *p = v
pub def answer() -> int32: 1
)"},
    {"view_borrowed_mutably_twice", R"(
def run[C](xs: &mut C, f: fn(&mut C.view, &mut C.view) -> unit) -> unit where C: index_view_mut[range[usize]]:
    f(&mut xs[0..2], &mut xs[1..3]) # mistake
pub def answer() -> int32: 1
)"},
    {"view_used_after_its_block", R"(
def run[C](xs: &mut C, f: fn(&mut C.view) -> unit) -> unit where C: index_view_mut[range[usize]]:
    let p = if true:
        let q = &mut xs[0..2] # mistake
        q
    else:
        return
    f(p)
pub def answer() -> int32: 1
)"},
    {"view_of_a_list_borrowed_mutably_twice", R"(
def set(s: &mut slice_mut[int32]) -> unit:
    s[0] = 1
pub def answer() -> int32:
    var xs: list[int32] = [1, 2, 3]
    let p = &mut xs[0..2]
    xs.push(4) # mistake
    set(p)
    return 1
)"},
    {"element_moved_out_of_a_mutable_borrow", R"(
def run[C](xs: &mut C) -> C.output where C: index_mut[usize]:
    let p = &mut xs[0]
    return *p # mistake
pub def answer() -> int32: 1
)"},
    {"element_borrow_outlives_its_owner", R"(
def run[C](mut xs: C) -> &mut C.output where C: index_mut[usize]:
    return &mut xs[0] # mistake
pub def answer() -> int32: 1
)"},
    {"index_mut_key", R"(
def run[C](xs: &mut C) -> unit where C: index_mut[usize]:
    let p = &mut xs["s"] # mistake
pub def answer() -> int32: 1
)"},
    {"impl_chooses_the_mutable_reference", R"(
type row = { a: int32, b: int64 }
impl index[usize] for row:
    type output = int32
    def index_at(self, i: usize) -> int32: self.a
impl index_mut[usize] for row:
    type output_mut = &mut int64 # mistake
    def at_mut(mut self, i: usize) -> &mut int64: &mut self.b
pub def answer() -> int32: 1
)"},
    {"mutable_reference_to_another_type", R"(
type row = { a: int32, b: int64 }
impl index[usize] for row:
    type output = int32
    def index_at(self, i: usize) -> int32: self.a
impl index_mut[usize] for row:
    def at_mut(mut self, i: usize) -> &mut int64: &mut self.b # mistake
pub def answer() -> int32: 1
)"},
    {"reference_to_another_type", R"(
type row = { a: int32, b: int64 }
impl index[usize] for row:
    type output = int32
    def index_at(self, i: usize) -> int32: self.a
impl index_ref[usize] for row:
    def at_ref(self, i: usize) -> &int64: &self.b # mistake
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
    {"impl_breaks_the_traits_bound", R"(
trait measured:
    type size: integer
impl measured for nums:
    type size = string # mistake
pub def answer() -> int32: 1
)"},
    {"impl_breaks_one_term_of_a_bound", R"(
trait measured:
    type size: show + copy
impl measured for nums:
    type size = string # mistake
pub def answer() -> int32: 1
)"},
    {"parameter_does_not_meet_the_traits_bound", R"(
trait holds:
    type inner: copy
type wrap[S] = { s: S }
impl[S] holds for wrap[S]:
    type inner = S # mistake
pub def answer() -> int32: 1
)"},
    {"iter_is_no_iterator", R"(
type sack = { n: int32 }
impl into_iterator[int32] for sack:
    type iter = nums # mistake
    def into_iter(self: self) -> nums: nums { n: 1 }
pub def answer() -> int32: 1
)"},
    {"iter_of_another_element", R"(
type sack = { n: int32 }
type ints = { n: int32 }
impl iterator[int32] for ints:
    def next(mut self) -> option[int32]: @none
impl into_iterator[string] for sack:
    type iter = ints # mistake
    def into_iter(self: self) -> ints: ints { n: 1 }
pub def answer() -> int32: 1
)"},
    {"bound_the_trait_does_not_give", R"(
trait measured:
    type size: eq
    def size(self) -> self.size
def run[T: measured](x: &T) -> T.size:
    return x.size() + x.size() # mistake
pub def answer() -> int32: 1
)"},
    {"copy_item_may_borrow_a_local", R"(
trait measured:
    type size: copy
    def size(self) -> self.size
def run[T: measured](x: T) -> T.size:
    return x.size() # mistake
pub def answer() -> int32: 1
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
