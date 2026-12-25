#include "src/test_grid/grid.h"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

namespace cinder::test_grid {
namespace {

/// A name that a module `lib` declares, and a use of it from another module.
/// `run` gives 3. `{p}` is the name as the user has to write it.
struct exported {
  std::string_view name;
  std::string_view identifier;
  std::string_view use;
};

constexpr auto k_library = std::string_view{R"(
module lib:
    pub type bag = { pub n: int32 }
    pub type cell[T] = { pub v: T }
    pub type side = @left(int32) | @right
    pub def three() -> int32: 3
    pub def keep[T](x: T) -> T: x
    pub trait reads:
        def read(self) -> int32
    impl reads for int32:
        def read(self) -> int32: self
    pub static let limit: int32 = 3
    pub module inner:
        pub def three() -> int32: 3
)"};

const auto k_exported = std::vector<exported>{
    {"struct", "bag", R"(
def get(x: &{p}) -> int32: x.n
pub def run() -> int32: get(&{p} { n: 3 })
)"},
    {"generic_struct", "cell", R"(
def get(x: {p}[int32]) -> int32: x.v
pub def run() -> int32: get({p} { v: 3 })
)"},
    {"sum", "side", R"(
def get(x: {p}) -> int32:
    return match x:
        @left(n) => n
        @right => 9
pub def run() -> int32: get(@left(3))
)"},
    {"function", "three", R"(
pub def run() -> int32: {p}()
)"},
    {"generic_function", "keep", R"(
pub def run() -> int32: {p}(3)
)"},
    {"trait_as_bound", "reads", R"(
def get[T: {p}](x: &T) -> int32: x.read()
pub def run() -> int32:
    let n: int32 = 3
    return get(&n)
)"},
    {"trait_to_implement", "reads", R"(
type mine = { n: int32 }
impl {p} for mine:
    def read(self) -> int32: self.n
pub def run() -> int32: mine { n: 3 }.read()
)"},
    {"trait_as_prefix", "reads", R"(
def get[T: {p}](x: &T) -> int32: {p}.read(x)
pub def run() -> int32:
    let n: int32 = 3
    return {p}.read(n) * 2 - get(&n)
)"},
    {"static", "limit", R"(
pub def run() -> int32: {p}
)"},
    {"module", "inner", R"(
pub def run() -> int32: {p}.three()
)"},
};

/// A way to name something from `lib` in a sibling module.
struct import_form {
  std::string_view name;
  std::string_view line; ///< With the hole `{name}`.
  std::string_view path; ///< How the name is written after it.
  /// What the module `front`, between `lib` and the user, declares.
  std::string_view front = "pub def nothing() -> int32: 1";
};

const auto k_imports = std::vector<import_form>{
    {"root", "use {here}.lib.{name}", "{name}"},
    {"root_module", "use {here}.lib", "lib.{name}"},
    {"root_braces", "use {here}.lib.{ {name} }", "{name}"},
    {"root_renamed", "use {here}.lib.{name} as other", "other"},
    {"root_module_renamed", "use {here}.lib as other", "other.{name}"},
    {"root_wildcard", "use {here}.lib.*", "{name}"},
    {"super", "use super.lib.{name}", "{name}"},
    {"super_module", "use super.lib", "lib.{name}"},
    {"super_braces", "use super.lib.{ {name} }", "{name}"},
    {"super_renamed", "use super.lib.{name} as other", "other"},
    {"super_wildcard", "use super.lib.*", "{name}"},
    {"super_path", "", "super.lib.{name}"},
    {"reexported", "use {here}.front.{name}", "{name}",
     "pub use {here}.lib.{name}"},
    {"reexported_by_super", "use super.front.{name}", "{name}",
     "pub use super.lib.{name}"},
    {"reexported_renamed", "use {here}.front.other", "other",
     "pub use {here}.lib.{name} as other"},
    {"reexported_renamed_path", "use {here}.front", "front.other",
     "pub use {here}.lib.{name} as other"},
    {"reexported_wildcard", "use {here}.front.{name}", "{name}",
     "pub use {here}.lib.*"},
    {"wildcard_of_reexported", "use {here}.front.*", "{name}",
     "pub use {here}.lib.{name}"},
    {"wildcard_of_wildcard", "use {here}.front.*", "{name}",
     "pub use {here}.lib.*"},
    {"reexported_module", "use {here}.front.lib.{name}", "{name}",
     "pub use {here}.lib"},
    {"reexported_path", "", "{here}.front.{name}", "pub use {here}.lib.{name}"},
};

auto import_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  constexpr auto program = std::string_view{R"(
module front:
    {front}
module user:
    {line}
    {use}
pub def answer() -> int32:
    return user.run()
)"};
  for (const auto &from : k_imports) {
    for (const auto &what : k_exported) {
      const auto path = fill(from.path, {{"name", what.identifier}});
      const auto front = fill(from.front, {{"name", what.identifier}});
      cells.push_back(
          {.name = std::format("import/{}/{}", what.name, from.name),
           .program =
               std::string(k_library.substr(1)) +
               fill(program.substr(1),
                    {{"front", front},
                     {"line", fill(from.line, {{"name", what.identifier}})},
                     {"use", fill(what.use.substr(1), {{"p", path}})}}),
           .result = 3});
    }
    // A name that `lib` does not declare.
    if (from.line.contains("{name}") &&
        (from.front.contains("nothing") || from.front.contains('*'))) {
      cells.push_back(
          {.name = std::format("import/undeclared/{}", from.name),
           .program = std::string(k_library.substr(1)) +
                      fill(program.substr(1),
                           {{"front", "pub use {here}.lib.*"},
                            {"line", fill(from.line, {{"name", "missing"}}) +
                                         " # mistake"},
                            {"use", "pub def run() -> int32: 3"}}),
           .result = std::nullopt});
    }
  }
  // A path that starts with no module of the program.
  for (const auto *line :
       {"use bogus.missing", "use bogus.*", "use super.super.bogus.missing"}) {
    cells.push_back({.name = std::format(
                         "import/unknown_module/{}",
                         std::string_view{line}.ends_with('*')      ? "wildcard"
                         : std::string_view{line}.contains("super") ? "super"
                                                                    : "root"),
                     .program = std::format("{} # mistake\n"
                                            "pub def answer() -> int32: 3\n",
                                            line),
                     .result = std::nullopt});
  }
  return cells;
}

/// Two declarations of one name where only one can be meant.
struct repeated {
  std::string_view name;
  std::string_view declarations;
};

const auto k_repeated = std::vector<repeated>{
    {"functions", "def f() -> int32: 1\ndef f() -> int32: 2 # mistake\n"},
    {"functions_that_differ",
     "def f(a: int32) -> int32: 1\ndef f(a: str) -> int32: 2 # mistake\n"},
    {"types", "type r = { a: int32 }\ntype r = { b: int32 } # mistake\n"},
    {"type_and_alias", "type r = { a: int32 }\ntype r = int32 # mistake\n"},
    {"traits", "trait t:\n    def a(self) -> int32\n"
               "trait t: # mistake\n    def b(self) -> int32\n"},
    {"type_and_trait", "type r = { a: int32 }\n"
                       "trait r: # mistake\n    def b(self) -> int32\n"},
    {"statics", "static let k: int32 = 1\nstatic let k: int32 = 2 # mistake\n"},
    {"function_and_static",
     "def f() -> int32: 1\nstatic let f: int32 = 2 # mistake\n"},
    {"fields", "type r = { a: int32, a: str } # mistake\n"},
    {"variants", "type r = @a(int32) | @a(str) # mistake\n"},
    {"type_parameters", "def f[T, T](x: T) -> int32: 1 # mistake\n"},
    {"type_parameters_of_impl",
     "trait t:\n    def f(self) -> int32\ntype r[T] = { a: T }\n"
     "impl[T, T] t for r[T]: # mistake\n    def f(self) -> int32: 1\n"},
    {"type_parameters_of_method",
     "type r = { a: int32 }\nextend r:\n"
     "    def f[T, T](self, x: T) -> int32: 1 # mistake\n"},
    {"type_parameters_of_type", "type r[T, T] = { v: T } # mistake\n"},
    {"methods_of_extend",
     "type r = { a: int32 }\nextend r:\n    def f(self) -> int32: 1\n"
     "    def f(self) -> int32: 2 # mistake\n"},
    {"methods_of_two_extends",
     "type r = { a: int32 }\nextend r:\n    def f(self) -> int32: 1\n"
     "extend r:\n    def f(self) -> int32: 2 # mistake\n"},
    {"methods_of_two_generic_extends",
     "type r[T] = { a: T }\nextend[T] r[T]:\n    def f(self) -> int32: 1\n"
     "extend[U] r[U]:\n    static def f() -> int32: 2 # mistake\n"},
    {"methods_of_impl",
     "trait t:\n    def f(self) -> int32\ntype r = { a: int32 }\n"
     "impl t for r:\n    def f(self) -> int32: 1\n"
     "    def f(self) -> int32: 2 # mistake\n"},
    {"methods_of_trait", "trait t:\n    def f(self) -> int32\n"
                         "    def f(self) -> int64 # mistake\n"},
    {"associated_types",
     "trait t:\n    type item\ntype r = { a: int32 }\n"
     "impl t for r:\n    type item = int32\n    type item = str # mistake\n"},
    {"associated_types_of_trait",
     "trait t:\n    type item\n    type item # mistake\n"},
    {"impls", "trait t:\n    def f(self) -> int32\ntype r = { a: int32 }\n"
              "impl t for r:\n    def f(self) -> int32: 1\n"
              "impl t for r: # mistake\n    def f(self) -> int32: 2\n"},
};

/// A standard trait's name given to a trait of the module's own.
struct standard_name {
  std::string_view trait;
  /// A use of the operator or form the standard trait gives a meaning, on `q`.
  /// Empty when there is none that must be refused.
  std::string_view operation;
};

const auto k_standard_names = std::vector<standard_name>{
    {"add", "let r = q + q"},
    {"neg", "let r = -q"},
    {"eq", "let r = q == q"},
    {"ord", "let r = q < q"},
    {"index", "let r = q[0]"},
    {"index_ref", "let r = &q[0]"},
    {"deref", "let r = *q"},
    {"show", "let r = \"{q}\""},
    {"into_iterator", "for r in q:\n    let k = r"},
    {"iterator", "for r in q:\n    let k = r"},
    {"from", ""},
    {"drop", ""},
    {"copy", "let r = q\nlet s = q"},
    {"hash", ""},
    {"from_array", "let r: own = [1, 2]"},
};

/// A use of a trait `{trait}` of the module's own, which `own` implements.
struct own_trait_use {
  std::string_view name;
  std::string_view program;
};

const auto k_own_trait_uses = std::vector<own_trait_use>{
    {"method", R"(
trait {trait}:
    def read(self) -> int32
type own = { v: list[int32], n: int32 }
impl {trait} for own:
    def read(self) -> int32: self.n
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    let r = q.read()
    return r + q.v[0]
)"},
    {"bound", R"(
trait {trait}:
    def read(self) -> int32
type own = { v: list[int32], n: int32 }
impl {trait} for own:
    def read(self) -> int32: self.n
def get[X: {trait}](x: &X) -> int32: x.read()
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    return get(&q) + q.v[0]
)"},
    {"impl_before_trait", R"(
type own = { v: list[int32], n: int32 }
impl {trait} for own:
    def read(self) -> int32: self.n
trait {trait}:
    def read(self) -> int32
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    return q.read() + q.v[0]
)"},
    {"imported", R"(
module lib:
    pub trait {trait}:
        def read(self) -> int32
module user:
    use {here}.lib.{trait}
    type own = { v: list[int32], n: int32 }
    impl {trait} for own:
        def read(self) -> int32: self.n
    def get[X: {trait}](x: &X) -> int32: x.read()
    pub def run() -> int32:
        let q = own { v: [1], n: 2 }
        return get(&q) + q.v[0]
pub def answer() -> int32: user.run()
)"},
};

/// The method has the standard trait's method's name and another meaning.
const auto k_same_method = std::vector<own_trait_use>{
    {"drop", R"(
trait drop:
    def drop(self) -> int32
type own = { v: list[int32], n: int32 }
impl drop for own:
    def drop(self) -> int32: self.n
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    return q.drop() + q.v[0]
)"},
    {"into_iterator", R"(
trait into_iterator:
    def into_iter(self) -> int32
type own = { v: list[int32], n: int32 }
impl into_iterator for own:
    def into_iter(self) -> int32: self.n
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    let r = q.into_iter()
    return r + q.v[0]
)"},
    {"eq", R"(
trait eq:
    def eq(self, other: int32) -> int32
type own = { v: list[int32], n: int32 }
impl eq for own:
    def eq(self, other: int32) -> int32: self.n + other
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    return q.eq(1)
)"},
    {"add", R"(
trait add:
    def add(self, other: int32) -> int32
type own = { v: list[int32], n: int32 }
impl add for own:
    def add(self, other: int32) -> int32: self.n + other
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    return q.add(1)
)"},
    {"index", R"(
trait index[I]:
    def index_at(self, i: I) -> int32
type own = { v: list[int32], n: int32 }
impl index[int32] for own:
    def index_at(self, i: int32) -> int32: self.n + i
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    return q.index_at(1)
)"},
    {"deref", R"(
trait deref:
    def deref(self) -> int32
type own = { v: list[int32], n: int32 }
impl deref for own:
    def deref(self) -> int32: self.n
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    return q.deref() + q.v[0]
)"},
    {"from", R"(
trait from[T]:
    def from(e: T) -> self
type own = { n: int32 }
impl from[int32] for own:
    def from(e: int32) -> own: own { n: e }
pub def answer() -> int32: own.from(3).n
)"},
    {"deriving_eq", R"(
trait eq:
    def same(self, other: int32) -> bool
type own = { n: int32 } deriving eq
pub def answer() -> int32:
    return if own { n: 2 } == own { n: 2 }: 3 else: 4
)"},
    {"deriving_hash", R"(
trait hash:
    def mix(self) -> int32
type own = { n: int32 } deriving hash
impl hash for own:
    def mix(self) -> int32: self.n + 1
pub def answer() -> int32: own { n: 2 }.mix()
)"},
};

constexpr auto k_operation_program = std::string_view{R"(
trait {trait}:
    def read(self) -> int32
type own = { v: list[int32], n: int32 }
impl {trait} for own:
    def read(self) -> int32: self.n
pub def answer() -> int32:
    let q = own { v: [1], n: 2 }
    {operation}
    return 1
)"};

/// Two impls that differ in one thing, by which a use picks one of them.
struct impl_pair {
  std::string_view name;
  std::string_view before;
  std::string_view left;
  std::string_view right;
  /// The statements of `answer` that mean the left impl, and give 3.
  std::string_view uses_left;
  std::string_view uses_right; ///< Likewise the right one, and give 3.
  std::string_view after;      ///< Declarations `answer` uses.
  /// Whether `after` needs both impls, so that one alone cannot stand.
  bool needs_both = false;
};

constexpr auto k_conv = std::string_view{R"(
trait conv[T]:
    def conv(self) -> T
type own = { n: int32 }
)"};
constexpr auto k_conv_left = std::string_view{R"(
impl conv[int32] for own:
    def conv(self) -> int32: self.n + 1
)"};
constexpr auto k_conv_right = std::string_view{R"(
impl conv[int64] for own:
    def conv(self) -> int64: self.n as int64 + 1
)"};

const auto k_impl_pairs = std::vector<impl_pair>{
    {"result_by_bound", k_conv, k_conv_left, k_conv_right,
     "return left(&own { n: 2 })", "return right(&own { n: 2 }) as int32", R"(
def left[X: conv[int32]](x: &X) -> int32: x.conv()
def right[X: conv[int64]](x: &X) -> int64: x.conv()
)"},
    {"result_by_annotation", k_conv, k_conv_left, k_conv_right,
     "let r: int32 = own { n: 2 }.conv()\nreturn r",
     "let r: int64 = own { n: 2 }.conv()\nreturn r as int32", ""},
    {"argument_of_method", R"(
trait takes[T]:
    def take(self, t: T) -> int32
type own = { n: int32 }
)",
     R"(
impl takes[int32] for own:
    def take(self, t: int32) -> int32: self.n + t
)",
     R"(
impl takes[str] for own:
    def take(self, t: str) -> int32: self.n + t.len() as int32
)",
     "return own { n: 2 }.take(1)", "return own { n: 2 }.take(\"a\")", ""},
    {"argument_by_bound", R"(
trait takes[T]:
    def take(self, t: T) -> int32
type own = { n: int32 }
)",
     R"(
impl takes[int32] for own:
    def take(self, t: int32) -> int32: self.n + t
)",
     R"(
impl takes[str] for own:
    def take(self, t: str) -> int32: self.n + t.len() as int32
)",
     "return left(&own { n: 2 })", "return right(&own { n: 2 })", R"(
def left[X: takes[int32]](x: &X) -> int32: x.take(1)
def right[X: takes[str]](x: &X) -> int32: x.take("a")
)"},
    {"error_of_try", R"(
type left_error = { n: int32 }
type right_error = { n: int32 }
type own = { n: int32 }
)",
     R"(
impl from[left_error] for own:
    def from(e: left_error) -> own: own { n: e.n + 1 }
)",
     R"(
impl from[right_error] for own:
    def from(e: right_error) -> own: own { n: e.n + 1 }
)",
     "return match left():\n    @ok(n) => n\n    @err(e) => e.n",
     "return match right():\n    @ok(n) => n\n    @err(e) => e.n", R"(
def left_fails() -> result[int32, left_error]: @err(left_error { n: 2 })
def right_fails() -> result[int32, right_error]: @err(right_error { n: 2 })
def left() -> result[int32, own]:
    let x = left_fails()?
    return @ok(x)
def right() -> result[int32, own]:
    let x = right_fails()?
    return @ok(x)
)",
     true},
    {"index", "type own = { n: int32 }\n", R"(
impl index[int32] for own:
    type output = int32
    def index_at(self, i: int32) -> int32: self.n + i
)",
     R"(
impl index[str] for own:
    type output = int32
    def index_at(self, i: str) -> int32: self.n + i.len() as int32
)",
     "let k: int32 = 1\nreturn own { n: 2 }[k]", "return own { n: 2 }[\"a\"]",
     ""},
    {"index_literal", "type own = { n: int32 }\n", R"(
impl index[int64] for own:
    type output = int32
    def index_at(self, i: int64) -> int32: self.n + i as int32
)",
     R"(
impl index[range[int64]] for own:
    type output = int32
    def index_at(self, i: range[int64]) -> int32:
        self.n + (i.end - i.start) as int32
)",
     "return own { n: 2 }[1]", "return own { n: 2 }[4..5]", ""},
    {"static_method", "type own = { n: int32 }\n", R"(
impl from[int32] for own:
    def from(e: int32) -> own: own { n: e }
)",
     R"(
impl from[str] for own:
    def from(e: str) -> own: own { n: e.len() as int32 }
)",
     "return own.from(3).n", "return own.from(\"abc\").n", ""},
    // The second of two arguments is what tells the impls apart.
    {"second_argument", R"(
trait conv[A, B]:
    def conv(self, a: A) -> B
type own = { n: int32 }
)",
     R"(
impl conv[int32, int32] for own:
    def conv(self, a: int32) -> int32: self.n + a
)",
     R"(
impl conv[int32, str] for own:
    def conv(self, a: int32) -> str: "abc"
)",
     "let r: int32 = own { n: 2 }.conv(1)\nreturn r",
     "let r: str = own { n: 2 }.conv(1)\nreturn r.len() as int32", ""},
    {"value_parameter", R"(
trait conv[T]:
    def conv(self) -> T
type own[n: usize] = { v: int32 }
)",
     R"(
impl[n: usize] conv[int32] for own[n]:
    def conv(self) -> int32: self.v + n as int32
)",
     R"(
impl[n: usize] conv[int64] for own[n]:
    def conv(self) -> int64: n as int64 + 2
)",
     "let q: own[1] = own { v: 2 }\nlet r: int32 = q.conv()\nreturn r",
     "let q: own[1] = own { v: 2 }\nlet r: int64 = q.conv()\n"
     "return r as int32",
     ""},
    // The copy of a default calls the method of its own impl.
    {"default_method", R"(
trait conv[T]:
    def conv(self) -> T
    def again(self) -> T:
        let r = self.conv()
        return r
type own = { n: int32 }
)",
     k_conv_left, k_conv_right, "return left(&own { n: 2 })",
     "let r: int64 = own { n: 2 }.again()\nreturn r as int32", R"(
def left[X: conv[int32]](x: &X) -> int32: x.again()
)"},
    {"default_method_of_generic", R"(
trait conv[A]:
    def conv(self) -> A
    def pair(self) -> (A, A): (self.conv(), self.conv())
type own[A, T] = { a: A, t: T }
type other[A] = { a: A }
)",
     R"(
impl[A, T] conv[T] for own[A, T] where T: copy:
    def conv(self) -> T: self.t
)",
     R"(
impl[T] conv[T] for other[T] where T: copy:
    def conv(self) -> T: self.a
)",
     "return own { a: \"x\", t: 3 }.pair().1", "return other { a: 3 }.pair().1",
     ""},
    {"associated_type", R"(
trait conv[T]:
    type out
    def conv(self, t: T) -> self.out
type own = { n: int32 }
)",
     R"(
impl conv[int32] for own:
    type out = int32
    def conv(self, t: int32) -> int32: self.n + t
)",
     R"(
impl conv[str] for own:
    type out = int64
    def conv(self, t: str) -> int64: self.n as int64 + 1
)",
     "return left(&own { n: 2 })", "return right(&own { n: 2 }) as int32", R"(
def left[X: conv[int32]](x: &X) -> X.out: x.conv(1)
def right[X: conv[str]](x: &X) -> X.out: x.conv("a")
)"},
    // One trait, for two instances of one generic type.
    {"instances", R"(
trait reads:
    def read(self) -> int32
type own[T] = { v: T }
)",
     R"(
impl reads for own[int32]:
    def read(self) -> int32: self.v + 1
)",
     R"(
impl reads for own[str]:
    def read(self) -> int32: self.v.len() as int32
)",
     "return get(&own { v: 2 })", "return get(&own { v: \"abc\" })",
     "def get[X: reads](x: &X) -> int32: x.read()\n"},
    // Two traits of two modules with one name.
    {"traits_of_two_modules", R"(
module one:
    pub trait reads:
        def first(self) -> int32
module two:
    pub trait reads:
        def second(self) -> int32
type own = { n: int32 }
)",
     R"(
impl one.reads for own:
    def first(self) -> int32: self.n + 1
)",
     R"(
impl two.reads for own:
    def second(self) -> int32: self.n + 1
)",
     "return left(&own { n: 2 })", "return right(&own { n: 2 })", R"(
def left[X: one.reads](x: &X) -> int32: x.first()
def right[X: two.reads](x: &X) -> int32: x.second()
)"},
    {"methods_of_two_modules", R"(
module one:
    pub trait reads:
        def first(self) -> int32
module two:
    pub trait reads:
        def second(self) -> int32
type own = { n: int32 }
)",
     R"(
impl one.reads for own:
    def first(self) -> int32: self.n + 1
)",
     R"(
impl two.reads for own:
    def second(self) -> int32: self.n + 1
)",
     "return own { n: 2 }.first()", "return own { n: 2 }.second()", ""},
    // The standard trait and one of the module's own with its name.
    {"standard_and_own", R"(
use std.traits.eq as standard_eq
trait eq:
    def same(self) -> int32
type own = { n: int32 }
)",
     R"(
impl standard_eq for own:
    def eq(self, other: &own) -> bool: self.n == other.n
)",
     R"(
impl eq for own:
    def same(self) -> int32: self.n + 1
)",
     "return if own { n: 2 } == own { n: 2 }: 3 else: 4",
     "return own { n: 2 }.same()", ""},
};

auto without_first_line(std::string_view text) -> std::string_view {
  return text.starts_with('\n') ? text.substr(1) : text;
}

/// Each pair of impls: the left one alone, and both in each order, with a use
/// of each.
auto impl_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  struct present {
    std::string_view name;
    bool right;
    bool right_first = false;
  };
  constexpr auto all = std::array{present{"one", false}, present{"two", true},
                                  present{"two_reversed", true, true}};
  for (const auto &pair : k_impl_pairs) {
    for (const auto &there : all) {
      for (const auto left : {true, false}) {
        if (!there.right && (!left || pair.needs_both)) {
          continue;
        }
        const auto &first = there.right_first ? pair.right : pair.left;
        const auto &second = there.right_first ? pair.left : pair.right;
        auto text = std::string(without_first_line(pair.before));
        text += without_first_line(first);
        if (there.right) {
          text += without_first_line(second);
        }
        text += without_first_line(pair.after);
        text += fill("pub def answer() -> int32:\n    {body}\n",
                     {{"body", left ? pair.uses_left : pair.uses_right}});
        cells.push_back(
            {.name = std::format("impl/{}/{}_{}", pair.name, there.name,
                                 left ? "first" : "second"),
             .program = std::move(text),
             .result = 3});
      }
    }
  }
  return cells;
}

/// Programs that need an impl that is not there.
const auto k_missing_impls = std::vector<repeated>{
    {"other_argument", R"(
trait conv[T]:
    def conv(self) -> T
type own = { n: int32 }
impl conv[int32] for own:
    def conv(self) -> int32: self.n
def right[X: conv[int64]](x: &X) -> int64: x.conv()
pub def answer() -> int32: right(&own { n: 2 }) as int32 # mistake
)"},
    {"other_instance", R"(
trait reads:
    def read(self) -> int32
type own[T] = { v: T }
impl reads for own[int32]:
    def read(self) -> int32: self.v
def get[X: reads](x: &X) -> int32: x.read()
pub def answer() -> int32: get(&own { v: "a" }) # mistake
)"},
    // The type is settled by a later line, away from the impl.
    {"other_instance_of_index", R"(
type own[T] = { v: T }
impl index[usize] for own[int32]:
    type output = int32
    def index_at(self, i: usize) -> int32: self.v
pub def answer() -> int32:
    let q = own { v: 2 }
    let r = q[0] # mistake
    let s: int64 = q.v
    return r
)"},
    {"other_instance_of_eq", R"(
type own[T] = { v: T }
impl eq for own[int32]:
    def eq(self, other: &own[int32]) -> bool: self.v == other.v
pub def answer() -> int32:
    let q = own { v: 2 }
    let r = q == own { v: 3 } # mistake
    let s: int64 = q.v
    return 1
)"},
    {"other_instance_of_loop", R"(
type own[T] = { v: T }
impl iterator[int32] for own[int32]:
    def next(mut self) -> option[int32]: @none
pub def answer() -> int32:
    var q = own { v: 2 }
    let s: int64 = q.v
    for x in q: # mistake
        return x
    return 1
)"},
    {"other_instance_by_method", R"(
trait reads:
    def read(self) -> int32
type own[T] = { v: T }
impl reads for own[int32]:
    def read(self) -> int32: self.v
pub def answer() -> int32: own { v: "a" }.read() # mistake
)"},
    {"bound_of_the_impl", R"(
trait reads:
    def read(self) -> int32
type plain = { n: int32 }
type own[T] = { v: T }
impl[T: reads] reads for own[T]:
    def read(self) -> int32: self.v.read()
def get[X: reads](x: &X) -> int32: x.read()
pub def answer() -> int32: get(&own { v: plain { n: 2 } }) # mistake
)"},
    {"required_argument", R"(
trait base[T]:
    def low(self) -> T
trait conv[T] requires base[T]:
    def conv(self) -> T
type own = { n: int32 }
impl base[int32] for own:
    def low(self) -> int32: self.n
impl conv[int64] for own: # mistake
    def conv(self) -> int64: 1
pub def answer() -> int32: 1
)"},
    {"ambiguous", R"(
trait conv[T]:
    def conv(self) -> T
type own = { n: int32 }
impl conv[int32] for own:
    def conv(self) -> int32: self.n
impl conv[int64] for own:
    def conv(self) -> int64: self.n as int64
pub def answer() -> int32:
    let r = own { n: 2 }.conv() # mistake
    return 1
)"},
    {"ambiguous_loop", R"(
type own = { n: int32 }
impl into_iterator[int32] for own:
    type iter = list_into_iter[int32]
    def into_iter(self: self) -> list_into_iter[int32]: [self.n].into_iter()
impl into_iterator[str] for own:
    type iter = list_into_iter[str]
    def into_iter(self: self) -> list_into_iter[str]: ["a"].into_iter()
pub def answer() -> int32:
    for x in own { n: 2 }: # mistake
        return 1
    return 2
)"},
    {"own_from_for_try", R"(
trait from[T]:
    def from(e: T) -> self
type low = { n: int32 }
type own = { n: int32 }
impl from[low] for own:
    def from(e: low) -> own: own { n: e.n }
def fails() -> result[int32, low]: @err(low { n: 2 })
def wrapped() -> result[int32, own]:
    let x = fails()? # mistake
    return @ok(x)
pub def answer() -> int32: 1
)"},
    {"other_module", R"(
module one:
    pub trait reads:
        def first(self) -> int32
module two:
    pub trait reads:
        def second(self) -> int32
type own = { n: int32 }
impl one.reads for own:
    def first(self) -> int32: self.n
def right[X: two.reads](x: &X) -> int32: x.second()
pub def answer() -> int32: right(&own { n: 2 }) # mistake
)"},
    {"own_for_standard", R"(
trait eq:
    def same(self) -> int32
type own = { n: int32 }
impl eq for own:
    def same(self) -> int32: self.n
def alike[X](x: &X) -> bool where X: std.traits.eq: x == x
pub def answer() -> int32: if alike(&own { n: 2 }): 1 else: 2 # mistake
)"},
};

} // namespace

auto name_cells() -> std::vector<cell> {
  auto cells = import_cells();
  for (const auto &row : k_repeated) {
    cells.push_back({.name = std::format("repeated/{}", row.name),
                     .program = std::string(row.declarations) +
                                "pub def answer() -> int32: 1\n",
                     .result = std::nullopt});
  }
  for (const auto &standard : k_standard_names) {
    for (const auto &use : k_own_trait_uses) {
      cells.push_back(
          {.name = std::format("own_trait/{}/{}", standard.trait, use.name),
           .program = fill(use.program.substr(1), {{"trait", standard.trait}}),
           .result = 3});
    }
    if (!standard.operation.empty()) {
      auto operation = std::string(standard.operation);
      operation.insert(std::min(operation.find('\n'), operation.size()),
                       standard.trait == "copy" ? "" : " # mistake");
      if (standard.trait == "copy") {
        operation += " # mistake";
      }
      cells.push_back(
          {.name = std::format("own_trait/{}/operation", standard.trait),
           .program =
               fill(k_operation_program.substr(1),
                    {{"trait", standard.trait}, {"operation", operation}}),
           .result = std::nullopt});
    }
  }
  for (const auto &row : k_same_method) {
    cells.push_back({.name = std::format("own_trait/{}/same_method", row.name),
                     .program = std::string(row.program.substr(1)),
                     .result = 3});
  }
  for (auto &made : impl_cells()) {
    cells.push_back(std::move(made));
  }
  for (const auto &row : k_missing_impls) {
    cells.push_back({.name = std::format("impl_missing/{}", row.name),
                     .program = std::string(row.declarations.substr(1)),
                     .result = std::nullopt});
  }
  for (auto &made : cells) {
    made.alone = made.program.contains("use ");
  }
  return cells;
}

} // namespace cinder::test_grid
