#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// A type as an argument in brackets. `{value}` makes one, with a local
/// `var n: int32 = 3`, a list `ns` and a tuple `pair` at hand, and `{read}`
/// gives 3 from one in `v`.
struct type_form {
  std::string_view name;
  std::string_view type;
  std::string_view value;
  std::string_view read;
};

const auto k_types = std::vector<type_form>{
    {"name", "int32", "n", "v"},
    {"struct", "bag", "bag { v: [n], n: 1 }", "v.v[0]"},
    {"path", "{here}.other", "other { m: n }", "v.m"},
    {"applied", "list[int32]", "[n, 1]", "v[0]"},
    {"applied_path", "{here}.crate[int32]", "crate { v: n }", "v.v"},
    {"applied_with_value", "sized[int32, 1 + 1]", "sized { v: [n, 1] }",
     "v.v[0]"},
    {"unit", "unit", "()", "3"},
    {"tuple", "(int32, str)", "(n, \"a\")", "v.0"},
    {"nested_tuple", "((int32, bool), array[int32, 1])", "((n, true), [1])",
     "v.0.0"},
    {"parenthesized", "(int32)", "n", "v"},
    {"reference", "&int32", "&n", "*v"},
    {"mut_reference", "&mut int32", "&mut n", "*v"},
    {"reference_to_applied", "&list[int32]", "&ns", "v[0]"},
    {"reference_to_tuple", "&(int32, str)", "&pair", "v.0"},
    {"array", "array[int32, 2]", "[n, 1]", "v[0]"},
    {"slice", "slice[int32]", "ns[0..2]", "v[0]"},
    {"function", "fn(int32) -> int32", "x => x + 1", "v(2)"},
    {"list_of_functions", "list[fn(int32) -> int32]", "[x => x + 1]",
     "v[0](2)"},
    {"option_of_tuple", "option[(int32, str)]", "@some((n, \"a\"))",
     "(v or else (0, \"b\")).0"},
};

/// A kind of name before the brackets.
struct place {
  std::string_view name;
  std::string_view program;
};

const auto k_type_places = std::vector<place>{
    {"function", R"(
def kept[T](x: T) -> T: x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let v = kept[{type}]({value})
    return {read}
)"},
    {"function_path", R"(
def kept[T](x: T) -> T: x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let v = {here}.kept[{type}]({value})
    return {read}
)"},
    {"function_value", R"(
def kept[T](x: T) -> T: x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let f = kept[{type}]
    let v = f({value})
    return {read}
)"},
    {"piped_function", R"(
def kept[T](x: T) -> T: x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let v = ({value}) |> kept[{type}]
    return {read}
)"},
    {"function_as_method", R"(
def second[T](n: int64, x: T) -> T: x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let first: int64 = 1
    let v = first.second[{type}]({value})
    return {read}
)"},
    {"first_of_two", R"(
def kept[T, k: usize](x: T) -> (T, usize): (x, k)
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let both = kept[{type}, 8]({value})
    let v = both.0
    return {read}
)"},
    {"method", R"(
type owner = { m: int32 }
extend owner:
    def kept[T](self, x: T) -> T: x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let o = owner { m: 1 }
    let v = o.kept[{type}]({value})
    return {read}
)"},
    {"method_of_field", R"(
type owner = { m: int32 }
type outer = { o: owner }
extend owner:
    def kept[T](self, x: T) -> T: x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let o = outer { o: owner { m: 1 } }
    let v = o.o.kept[{type}]({value})
    return {read}
)"},
    {"static_method", R"(
type owner = { m: int32 }
extend owner:
    static def kept[T](x: T) -> T: x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let v = owner.kept[{type}]({value})
    return {read}
)"},
    {"type", R"(
type held[T] = { x: T }
extend[T] held[T]:
    static def make(x: T) -> held[T]: held { x: x }
    def open(self: held[T]) -> T: self.x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let h = held[{type}].make({value})
    let v = h.open()
    return {read}
)"},
    {"trait", R"(
trait passes[T]:
    def pass(self, x: T) -> T
type owner = { m: int32 }
impl passes[{type}] for owner:
    def pass(self, x: {type}) -> {type}: x
impl passes[int8] for owner:
    def pass(self, x: int8) -> int8: x
pub def answer() -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let o = owner { m: 1 }
    let v = passes[{type}].pass(o, {value})
    return {read}
)"},
    {"method_of_bound", R"(
trait passes:
    def pass[T](self, x: T) -> T
type owner = { m: int32 }
impl passes for owner:
    def pass[T](self, x: T) -> T: x
def run[P: passes](p: &P) -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let v = p.pass[{type}]({value})
    return {read}
pub def answer() -> int32:
    return run(&owner { m: 1 })
)"},
    {"static_of_bound", R"(
trait passes:
    static def pass[T](x: T) -> T
type owner = { m: int32 }
impl passes for owner:
    static def pass[T](x: T) -> T: x
def run[P: passes](p: &P) -> int32:
    var n: int32 = 3
    let ns: list[int32] = [3, 1]
    let pair = (3, "a")
    let v = P.pass[{type}]({value})
    return {read}
pub def answer() -> int32:
    return run(&owner { m: 1 })
)"},
};

/// A number as an argument in brackets, equal to 3 where `k` is a value
/// parameter that is 2.
struct value_form {
  std::string_view name;
  std::string_view value;
};

const auto k_values = std::vector<value_form>{
    {"literal", "3"},
    {"sum", "1 + 2"},
    {"parenthesized", "(3)"},
    {"parameter", "j"},
    {"sum_with_parameter", "k + 1"},
};

const auto k_value_places = std::vector<place>{
    {"function", R"(
def take[n: usize]() -> usize: n
def run[k: usize, j: usize]() -> usize: take[{value}]()
pub def answer() -> int32: run[2, 3]() as int32
)"},
    {"function_path", R"(
def take[n: usize]() -> usize: n
def run[k: usize, j: usize]() -> usize: {here}.take[{value}]()
pub def answer() -> int32: run[2, 3]() as int32
)"},
    {"function_as_method", R"(
def take[n: usize](x: int32) -> usize: n
def run[k: usize, j: usize](x: int32) -> usize: x.take[{value}]()
pub def answer() -> int32: run[2, 3](1) as int32
)"},
    {"method", R"(
type owner = { m: int32 }
extend owner:
    def take[n: usize](self) -> usize: n
def run[k: usize, j: usize](o: &owner) -> usize: o.take[{value}]()
pub def answer() -> int32: run[2, 3](&owner { m: 1 }) as int32
)"},
    {"method_of_generic_type", R"(
type held[T] = { x: T }
extend[T] held[T]:
    def take[U, n: usize](self, u: U) -> (U, usize): (u, n)
def run[k: usize, j: usize](h: &held[int32]) -> usize:
    return h.take[&int32, {value}](&h.x).1
pub def answer() -> int32: run[2, 3](&held { x: 1 }) as int32
)"},
    {"static_method", R"(
type owner = { m: int32 }
extend owner:
    static def take[n: usize]() -> usize: n
def run[k: usize, j: usize]() -> usize: owner.take[{value}]()
pub def answer() -> int32: run[2, 3]() as int32
)"},
    {"method_of_bound", R"(
trait takes:
    def take[n: usize](self) -> usize
type owner = { m: int32 }
impl takes for owner:
    def take[n: usize](self) -> usize: n
def run[P: takes, k: usize, j: usize](p: &P) -> usize: p.take[{value}]()
pub def answer() -> int32: run[owner, 2, 3](&owner { m: 1 }) as int32
)"},
    {"length_in_result", R"(
type owner = { m: int32 }
extend owner:
    def take[n: usize](self, xs: array[int32, n]) -> array[int32, n]: xs
def run[k: usize, j: usize](o: &owner, xs: array[int32, 3]) -> usize:
    return o.take[3](xs).len()
pub def answer() -> int32:
    return run[2, 3](&owner { m: 1 }, [1, 2, 3]) as int32
)"},
};

/// A type constructor as an argument in brackets. `M` is a parameter.
const auto k_constructors = std::vector<value_form>{
    {"prelude", "option"},
    {"declared", "one"},
    {"path", "{here}.one"},
    {"parameter", "M"},
};

const auto k_constructor_places = std::vector<place>{
    {"function", R"(
def lift[F[_]: makes](n: int32) -> F[int32]: F.of(n)
def run[M[_]: makes](n: int32) -> int32:
    let made = lift[{value}](n)
    return get(&made)
pub def answer() -> int32: run[one](3)
)"},
    {"function_path", R"(
def lift[F[_]: makes](n: int32) -> F[int32]: F.of(n)
def run[M[_]: makes](n: int32) -> int32:
    let made = {here}.lift[{value}](n)
    return get(&made)
pub def answer() -> int32: run[one](3)
)"},
    {"method", R"(
type owner = { m: int32 }
extend owner:
    def lift[F[_]: makes](self) -> F[int32]: F.of(self.m)
def run[M[_]: makes](n: int32) -> int32:
    let made = owner { m: n }.lift[{value}]()
    return get(&made)
pub def answer() -> int32: run[one](3)
)"},
    {"second_of_two", R"(
def lift[T, F[_]: makes](n: T) -> F[T]: F.of(n)
def run[M[_]: makes](n: int32) -> int32:
    let made = lift[int32, {value}](n)
    return get(&made)
pub def answer() -> int32: run[one](3)
)"},
};

constexpr auto k_makes = std::string_view{R"(
trait makes[F[_]]:
    def of[A](x: A) -> F[A]
    def there[A](x: &F[A]) -> bool
type one[A] = { a: A }
impl makes for one:
    def of[A](x: A) -> one[A]: one { a: x }
    def there[A](x: &one[A]) -> bool: true
impl makes for option:
    def of[A](x: A) -> option[A]: @some(x)
    def there[A](x: &option[A]) -> bool:
        match x:
            @some(_) => true
            @none => false
def get[F[_]: makes](x: &F[int32]) -> int32: 3 if F.there(x) else 0
)"};

/// An index before a call. `i` is 1.
const auto k_keys = std::vector<value_form>{
    {"literal", "1"},         {"name", "i"},          {"sum", "i + 0"},
    {"parenthesized", "(i)"}, {"field", "k.at"},      {"call", "unit_index()"},
    {"element", "keys[0]"},   {"method", "k.spot()"},
};

/// What holds the function the index picks.
const auto k_indexed = std::vector<place>{
    {"local", R"(
    let fs: array[fn(int32) -> int32, 2] = [x => x, x => x + 1]
    return fs[{value}](2)
)"},
    {"array_field", R"(
    let h = arrays { fs: [x => x, x => x + 1] }
    return h.fs[{value}](2)
)"},
    {"list_field", R"(
    let h = lists { fs: [x => x, x => x + 1] }
    return h.fs[{value}](2)
)"},
    {"field_of_field", R"(
    let h = outer { h: arrays { fs: [x => x, x => x + 1] } }
    return h.h.fs[{value}](2)
)"},
    {"field_through_reference", R"(
    let h = arrays { fs: [x => x, x => x + 1] }
    let r = &h
    return r.fs[{value}](2)
)"},
    {"field_of_generic", R"(
    let h = held { fs: [(x: int32) => x, x => x + 1] }
    return h.run({value}, 2)
)"},
    {"tuple_element", R"(
    let fs: array[fn(int32) -> int32, 2] = [x => x, x => x + 1]
    let t = (fs, 1)
    return t.0[{value}](2)
)"},
    {"element", R"(
    let h = [arrays { fs: [x => x, x => x + 1] }]
    return h[0].fs[{value}](2)
)"},
    {"module_value", R"(
    return {here}.fns[{value}](2)
)"},
};

constexpr auto k_index_declarations = std::string_view{R"(
type arrays = { fs: array[fn(int32) -> int32, 2] }
type lists = { fs: list[fn(int32) -> int32] }
type outer = { h: arrays }
type held[A, B] = { fs: array[fn(A) -> B, 2] }
extend[A, B] held[A, B]:
    def run(self, i: usize, a: A) -> B: self.fs[i](a)
type keyed = { at: usize }
extend keyed:
    def spot(self) -> usize: self.at
def unit_index() -> usize: 1
def kept_number(x: int32) -> int32: x
def next_number(x: int32) -> int32: x + 1
static let fns: array[fn(int32) -> int32, 2] = [kept_number, next_number]
pub def answer() -> int32:
    let i: usize = 1
    let k = keyed { at: i }
    let keys: array[usize, 1] = [i]
)"};

/// Brackets that hold the wrong thing for the name before them.
const auto k_mistakes = std::vector<place>{
    {"value_for_type_of_function", "    kept[3](1) # mistake"},
    {"value_for_type_of_method", "    o.kept[3](1) # mistake"},
    {"local_for_type_of_method", "    o.kept[n](1) # mistake"},
    {"type_for_value_of_function", "    take[int32]() # mistake"},
    {"type_for_value_of_method", "    o.take[int32]() # mistake"},
    {"tuple_type_for_value", "    o.take[(int32, int32)]() # mistake"},
    {"function_type_for_value", "    o.take[fn(int32) -> int32]() # mistake"},
    {"local_for_value_of_method", "    o.take[n]() # mistake"},
    {"negative_for_value_of_method", "    o.take[-1]() # mistake"},
    {"bool_for_number", "    o.take[true]() # mistake"},
    {"none_wanted_by_function", "    plain[int32](1) # mistake"},
    {"none_wanted_by_method", "    o.plain[int32](1) # mistake"},
    {"too_many_for_function", "    kept[int32, int32](1) # mistake"},
    {"too_many_for_method", "    o.kept[int32, 3](1) # mistake"},
    {"type_for_constructor", "    lift[int32](1) # mistake"},
    {"applied_for_constructor", "    lift[option[int32]](1) # mistake"},
    {"constructor_for_type", "    kept[option](1) # mistake"},
    {"unknown_type", "    o.kept[&missing](1) # mistake"},
    {"type_for_index_of_field", "    o.fs[int32](1) # mistake"},
    {"reference_type_for_index", "    o.fs[&int32](1) # mistake"},
    {"array_type_for_index", "    o.fs[array[int32, 2]](1) # mistake"},
    {"two_for_index", "    o.fs[0, 1](1) # mistake"},
    {"two_for_index_of_local", "    xs[0, 1] # mistake"},
    {"two_for_stored_index", "    xs[0, 1] = 3 # mistake"},
    {"type_for_index_of_function_field", "    o.f[int32](1) # mistake"},
};

constexpr auto k_mistake_declarations = std::string_view{R"(
type owner = { f: fn(int32) -> int32, fs: array[fn(int32) -> int32, 2] }
extend owner:
    def kept[T](self, x: T) -> T: x
    def take[n: usize](self) -> usize: n
    def plain(self, x: int32) -> int32: x
def kept[T](x: T) -> T: x
def take[n: usize]() -> usize: n
def plain(x: int32) -> int32: x
def lift[F[_]: makes](n: int32) -> F[int32]: F.of(n)
pub def answer() -> int32:
    let o = owner { f: x => x, fs: [x => x, x => x] }
    let n = 3
    var xs: list[int32] = [1, 2]
{line}
    return 0
)"};

constexpr auto k_types_declared = std::string_view{R"(
type other = { m: int32 }
type crate[T] = { v: T }
type sized[T, k: usize] = { v: array[T, k] }
)"};

} // namespace

auto bracket_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &at : k_type_places) {
    for (const auto &of : k_types) {
      cells.push_back(
          {.name = std::format("type/{}/{}", at.name, of.name),
           .program = program_of(std::string(k_types_declared) +
                                 fill(at.program, {{"type", of.type},
                                                   {"value", of.value},
                                                   {"read", of.read}})),
           .result = 3});
    }
  }
  for (const auto &at : k_value_places) {
    for (const auto &of : k_values) {
      cells.push_back(
          {.name = std::format("value/{}/{}", at.name, of.name),
           .program = program_of(fill(at.program, {{"value", of.value}})),
           .result = 3});
    }
  }
  for (const auto &at : k_constructor_places) {
    for (const auto &of : k_constructors) {
      cells.push_back(
          {.name = std::format("constructor/{}/{}", at.name, of.name),
           .program = program_of(std::string(k_makes) +
                                 fill(at.program, {{"value", of.value}})),
           .result = 3});
    }
  }
  for (const auto &at : k_indexed) {
    for (const auto &of : k_keys) {
      cells.push_back({.name = std::format("index/{}/{}", at.name, of.name),
                       .program = program_of(
                           std::string(k_index_declarations) +
                           fill(at.program.substr(1), {{"value", of.value}})),
                       .result = 3});
    }
  }
  for (const auto &row : k_mistakes) {
    cells.push_back({.name = std::format("bracket_mistake/{}", row.name),
                     .program = program_of(
                         std::string(k_makes) +
                         fill(k_mistake_declarations, {{"line", row.program}})),
                     .result = std::nullopt});
  }
  return cells;
}

} // namespace cinder::test_grid
