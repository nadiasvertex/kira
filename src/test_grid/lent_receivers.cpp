#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// A type with a `mut self` method `up`, which changes `before` to `after`.
struct changed {
  std::string_view name;
  std::string_view type;
  std::string_view before;
  std::string_view after;
  /// What `up` does.
  std::string_view body;
};

const auto k_changed = std::vector<changed>{
    {"int8", "int8", "int8(3)", "int8(4)", "*self += 1"},
    {"int16", "int16", "int16(3)", "int16(4)", "*self += 1"},
    {"int32", "int32", "int32(3)", "int32(4)", "*self += 1"},
    {"int64", "int64", "int64(3)", "int64(4)", "*self += 1"},
    {"int128", "int128", "int128(3)", "int128(4)", "*self += 1"},
    {"uint8", "uint8", "uint8(3)", "uint8(4)", "*self += 1"},
    {"uint16", "uint16", "uint16(3)", "uint16(4)", "*self += 1"},
    {"uint32", "uint32", "uint32(3)", "uint32(4)", "*self += 1"},
    {"uint64", "uint64", "uint64(3)", "uint64(4)", "*self += 1"},
    {"uint128", "uint128", "uint128(3)", "uint128(4)", "*self += 1"},
    {"usize", "usize", "usize(3)", "usize(4)", "*self += 1"},
    {"float32", "float32", "float32(1.5)", "float32(2.0)", "*self += 0.5"},
    {"float64", "float64", "1.5", "2.0", "*self += 0.5"},
    {"bool", "bool", "false", "true", "*self = not *self"},
    {"char", "char", "'a'", "'b'", "*self = 'b'"},
    // The same methods on types that are not scalars.
    {"str", "str", "\"a\"", "\"b\"", "*self = \"b\""},
    {"option", "option[int32]", "@some(3)", "@some(4)", "*self = @some(4)"},
};

/// Who declares `up`. `{type}` is the type it is on and `{body}` what it does.
struct changer {
  std::string_view name;
  std::string_view declarations;
  bool in_trait = false;
};

const auto k_changers = std::vector<changer>{
    {"impl", R"(
trait changes:
    def up(mut self) -> unit
impl changes for {type}:
    def up(mut self) -> unit:
        {body}
)",
     true},
    {"impl_written_type", R"(
trait changes:
    def up(self: &mut self) -> unit
impl changes for {type}:
    def up(self: &mut {type}) -> unit:
        {body}
)",
     true},
    {"extend", R"(
extend {type}:
    def up(mut self) -> unit:
        {body}
)"},
    {"trait_default", R"(
trait changes:
    def step(mut self) -> unit
    def up(mut self) -> unit: self.step()
impl changes for {type}:
    def step(mut self) -> unit:
        {body}
)",
     true},
    {"blanket", R"(
trait stepped:
    def step(mut self) -> unit
impl stepped for {type}:
    def step(mut self) -> unit:
        {body}
trait changes:
    def up(mut self) -> unit
impl[T: stepped] changes for T:
    def up(mut self) -> unit: self.step()
)",
     true},
};

/// Where the changed value is, and who calls. `seen(&x)` is 7 when `x` has the
/// value `up` leaves.
struct change_site {
  std::string_view name;
  std::string_view program;
  /// Whether it needs the trait `changes`.
  bool with_trait = false;
  /// Whether it is run for every type, not only for `int32`.
  bool every_type = true;
};

const auto k_change_sites = std::vector<change_site>{
    {"local", R"(
pub def answer() -> int32:
    var x: {type} = {before}
    x.up()
    return seen(&x)
)"},
    {"temporary", R"(
pub def answer() -> int32:
    var x: {type} = {after}
    {before}.up()
    return seen(&x)
)"},
    {"parameter", R"(
def go(x: {type}) -> int32:
    x.up()
    return seen(&x)
pub def answer() -> int32:
    var x: {type} = {before}
    let r = go(x)
    return if x == {before}: r else: 8
)"},
    {"reference", R"(
def go(x: &mut {type}) -> unit: x.up()
pub def answer() -> int32:
    var x: {type} = {before}
    go(&mut x)
    return seen(&x)
)"},
    {"reference_local", R"(
pub def answer() -> int32:
    var x: {type} = {before}
    let r = &mut x
    r.up()
    return seen(&x)
)"},
    {"field", R"(
type held = { k: bool, it: {type}, other: list[int32] }
pub def answer() -> int32:
    var x = held { k: true, it: {before}, other: [5] }
    x.it.up()
    return seen(&x.it) + x.other[0] - 5
)"},
    {"field_of_self", R"(
type held = { k: bool, it: {type} }
extend held:
    def go(mut self) -> unit: self.it.up()
pub def answer() -> int32:
    var x = held { k: true, it: {before} }
    x.go()
    return seen(&x.it)
)"},
    {"tuple_part", R"(
pub def answer() -> int32:
    var x: (bool, {type}) = (true, {before})
    x.1.up()
    return seen(&x.1)
)"},
    {"element", R"(
pub def answer() -> int32:
    var xs: list[{type}] = [{before}, {before}]
    xs[1].up()
    return if xs[0] == {before}: seen(&xs[1]) else: 8
)"},
    {"array_element", R"(
pub def answer() -> int32:
    var xs: array[{type}, 2] = [{before}, {before}]
    xs[1].up()
    return if xs[0] == {before}: seen(&xs[1]) else: 8
)"},
    {"loop_variable", R"(
pub def answer() -> int32:
    var xs: list[{type}] = [{before}, {before}]
    for x in &mut xs:
        x.up()
    return seen(&xs[0]) + seen(&xs[1]) - 7
)"},
    {"pattern_name", R"(
pub def answer() -> int32:
    let made: option[{type}] = @some({before})
    match made:
        @some(mut x) =>:
            x.up()
            return seen(&x)
        @none => return 8
)"},
    {"lock_guard", R"(
use std.sync.mutex
pub def answer() -> int32:
    let m = mutex.new({before})
    m.lock().up()
    let g = m.lock()
    return seen(&*g)
)"},
    {"captured", R"(
pub def answer() -> int32:
    var x: {type} = {before}
    let f = [&mut x] () => x.up()
    f()
    return seen(&x)
)"},
    {"static", R"(
static def go() -> {type}:
    var x: {type} = {before}
    x.up()
    return x
static let made: {type} = go()
pub def answer() -> int32:
    let x = made
    return seen(&x)
)"},
    {"task", R"(
async def go(x: {type}) -> int32:
    let z = await one()
    x.up()
    let y = await one()
    return seen(&x)
pub async def answer() -> int32:
    return await go({before})
)"},
    {"template", R"(
def go[Q](x: {type}, q: &Q) -> int32:
    x.up()
    return seen(&x)
pub def answer() -> int32:
    return go({before}, &1)
)"},
    {"implicit", R"(
def go(x):
    x.up()
    return x
pub def answer() -> int32:
    let x: {type} = go({before})
    return seen(&x)
)"},
    {"bound", R"(
def go[Q: changes](x: Q) -> Q:
    x.up()
    return x
pub def answer() -> int32:
    let x: {type} = go({before})
    return seen(&x)
)",
     true},
    {"bound_reference", R"(
def go[Q: changes](x: &mut Q) -> unit: x.up()
pub def answer() -> int32:
    var x: {type} = {before}
    go(&mut x)
    return seen(&x)
)",
     true},
    {"bound_field", R"(
type held[Q] = { k: bool, it: Q }
extend[Q: changes] held[Q]:
    def go(mut self) -> unit: self.it.up()
pub def answer() -> int32:
    var x: held[{type}] = held { k: true, it: {before} }
    x.go()
    return seen(&x.it)
)",
     true},
    {"trait_named", R"(
pub def answer() -> int32:
    var x: {type} = {before}
    changes.up(x)
    return seen(&x)
)",
     true},
    {"trait_named_reference", R"(
pub def answer() -> int32:
    var x: {type} = {before}
    changes.up(&mut x)
    return seen(&x)
)",
     true},
    // Places where a change is not allowed. The line with the mistake has the
    // type the change would be lost on.
    {"mistake/let", R"(
pub def answer() -> int32:
    let x: {type} = {before}
    x.up() # mistake
    return seen(&x)
)"},
    {"mistake/let_trait_named", R"(
pub def answer() -> int32:
    let x: {type} = {before}
    changes.up(x) # mistake
    return seen(&x)
)",
     true},
    {"mistake/shared_reference", R"(
def go(x: &{type}) -> unit: x.up() # mistake
pub def answer() -> int32:
    let x: {type} = {before}
    go(&x)
    return seen(&x)
)"},
    {"mistake/part_of_let", R"(
pub def answer() -> int32:
    let x: (bool, {type}) = (true, {before})
    x.1.up() # mistake
    return seen(&x.1)
)",
     false, false},
    {"mistake/element_of_let", R"(
pub def answer() -> int32:
    let xs: list[{type}] = [{before}]
    xs[0].up() # mistake
    return seen(&xs[0])
)",
     false, false},
    {"mistake/loop_variable", R"(
pub def answer() -> int32:
    let xs: list[{type}] = [{before}]
    for x in xs:
        x.up() # mistake
    return 7
)",
     false, false},
    {"mistake/lent_self", R"(
extend {type}:
    def go(self) -> unit: self.up() # mistake
pub def answer() -> int32:
    var x: {type} = {before}
    x.go()
    return seen(&x)
)",
     false, false},
    {"mistake/through_shared", R"(
pub def answer() -> int32:
    use std.shared.shared
    let x = shared.new({before})
    x.up() # mistake
    return seen(&*x)
)"},
    {"mistake/through_shared_bound", R"(
use std.shared.shared
def go[Q: changes](x: &shared[Q]) -> unit: x.up() # mistake
pub def answer() -> int32:
    let x = shared.new({before})
    go(&x)
    return seen(&*x)
)",
     true, false},
    {"mistake/assigned_self", R"(
extend {type}:
    def go(mut self) -> unit:
        self = {after} # mistake
pub def answer() -> int32:
    var x: {type} = {before}
    x.go()
    return seen(&x)
)"},
};

/// A method without `self`, or a builtin whose answer needs only the type.
/// `call` gives 3 for any receiver.
struct selfless {
  std::string_view name;
  /// The receiver's type, and one that holds `n`.
  std::string_view type;
  std::string_view made;
  std::string_view declarations;
  std::string_view call;
  bool through_bound = false;
};

const auto k_selfless = std::vector<selfless>{
    {"impl", "bag", "bag { v: [n], n: n }", R"(
trait sized:
    def three() -> int32
impl sized for bag:
    def three() -> int32: 3
)",
     ".three()", true},
    {"impl_on_scalar", "int32", "n", R"(
trait sized:
    def three() -> int32
impl sized for int32:
    def three() -> int32: 3
)",
     ".three()", true},
    {"impl_on_list", "list[int32]", "[n]", R"(
trait sized:
    def three() -> int32
impl sized for list[int32]:
    def three() -> int32: 3
)",
     ".three()", true},
    {"trait_default", "bag", "bag { v: [n], n: n }", R"(
trait sized:
    def three() -> int32: 3
    def look(self) -> int32
impl sized for bag:
    def look(self) -> int32: self.n
)",
     ".three()", true},
    {"extend", "bag", "bag { v: [n], n: n }", R"(
extend bag:
    def three() -> int32: 3
)",
     ".three()"},
    {"generic_block", "box[list[int32]]", "box { v: [n] }", R"(
extend[T] box[T]:
    def three() -> int32: 3
)",
     ".three()"},
    {"generic_method", "bag", "bag { v: [n], n: n }", R"(
extend bag:
    def three[T](x: T) -> T: x
)",
     ".three(3)"},
    {"static_method", "bag", "bag { v: [n], n: n }", R"(
extend bag:
    static def three(x: int32) -> int32: x + 1
)",
     ".three(2)"},
    {"array_len", "array[list[int32], 3]", "[[n], [n], [n]]", R"(
extend usize:
    def narrow(self) -> int32: int32(self)
)",
     ".len().narrow()"},
};

/// How the receiver is written. `make(n)` gives a receiver, and adds one to a
/// count, which `made()` reads. Each answer is 7 when every `make` written ran
/// once.
struct unused_site {
  std::string_view name;
  std::string_view program;
  bool through_bound = false;
};

const auto k_unused_sites = std::vector<unused_site>{
    {"call_result", R"(
pub def answer() -> int32:
    var log: list[int32] = []
    let r = make(&mut log, 4){call}
    return r + log[0] + int32(log.len()) - 1
)"},
    {"alone", R"(
pub def answer() -> int32:
    var log: list[int32] = []
    make(&mut log, 7){call}
    return log[0] + int32(log.len()) - 1
)"},
    {"operands", R"(
pub def answer() -> int32:
    var log: list[int32] = []
    let r = make(&mut log, 4){call} + make(&mut log, 5){call}
    return if log[0] == 4 and log[1] == 5: r + int32(log.len()) - 1 else: 8
)"},
    {"argument", R"(
def second(a: list[int32], b: int32, c: list[int32]) -> int32: b + c[0]
pub def answer() -> int32:
    var log: list[int32] = []
    let r = second([1], make(&mut log, 3){call}, [3])
    return r + int32(log.len())
)"},
    {"condition", R"(
pub def answer() -> int32:
    var log: list[int32] = []
    if make(&mut log, 1){call} == 4 and make(&mut log, 1){call} == 3:
        return 8
    while make(&mut log, 1){call} == 3 and log.len() < 4:
        log.push(0)
    return int32(log.len()) + 3
)"},
    {"left_early", R"(
def go(log: &mut list[int32]) -> option[int32]:
    let no: option[{type}] = @none
    let yes: option[{type}] = @some(make(log, 1))
    let a = yes?{call}
    let b = no?{call}
    log.push(9)
    return @some(a + b)
pub def answer() -> int32:
    var log: list[int32] = []
    let r = go(&mut log) or else 6
    return r + int32(log.len())
)"},
    {"part_of_call", R"(
def pair(log: &mut list[int32]) -> ({type}, list[int32]): (make(log, 4), [5])
pub def answer() -> int32:
    var log: list[int32] = []
    let r = pair(&mut log).0{call}
    return r + log[0]
)"},
    {"index", R"(
def at(log: &mut list[int32]) -> usize:
    log.push(4)
    return 1
pub def answer() -> int32:
    var other: list[int32] = []
    var log: list[int32] = []
    let xs = [make(&mut other, 1), make(&mut other, 2)]
    let r = xs[at(&mut log)]{call}
    return r + log[0] + int32(log.len()) - 1
)"},
    {"local", R"(
def keep(x: {type}) -> int32: 1
pub def answer() -> int32:
    var log: list[int32] = []
    let x = make(&mut log, 1)
    let r = x{call} + (&x){call}
    return r + keep(x)
)"},
    {"loop", R"(
pub def answer() -> int32:
    var log: list[int32] = []
    var t = 0
    for i in 0..2:
        t = t + make(&mut log, i){call}
    return t + log[1]
)"},
    {"lambda", R"(
pub def answer() -> int32:
    var log: list[int32] = []
    let f = [&mut log] () => make(&mut log, 1){call}
    let r = f() + f()
    return r + int32(log.len()) - 1
)"},
    {"static", R"(
static def go() -> int32:
    var log: list[int32] = []
    let r = make(&mut log, 4){call}
    return r + log[0]
static let kept: int32 = go()
pub def answer() -> int32: kept
)"},
    {"template", R"(
def go[Q](q: &Q) -> int32:
    var log: list[int32] = []
    let r = make(&mut log, 4){call}
    return r + log[0]
pub def answer() -> int32: go(&"a")
)"},
    {"bound", R"(
def told[Q: sized](log: &mut list[int32], q: Q) -> Q:
    log.push(4)
    return q
def go[Q: sized](q: Q) -> int32:
    var log: list[int32] = []
    let r = told(&mut log, q).three()
    return r + log[0]
pub def answer() -> int32:
    var log: list[int32] = []
    return go(make(&mut log, 1))
)",
     true},
    {"task", R"(
async def later(n: int32) -> {type}:
    let z = await one()
    var log: list[int32] = []
    return make(&mut log, n)
pub async def answer() -> int32:
    let owned = [4]
    let r = (await later(1)){call}
    let z = await one()
    return r + owned[0]
)"},
};

} // namespace

auto lent_receiver_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &by : k_changers) {
    for (const auto &on : k_changed) {
      // The other ways to declare the method do not depend on the type.
      if (by.name != "impl" && on.name != "int32") {
        continue;
      }
      for (const auto &at : k_change_sites) {
        if ((at.with_trait && !by.in_trait) ||
            (!at.every_type && on.name != "int32")) {
          continue;
        }
        const auto text =
            std::string(by.declarations.substr(1)) + R"(def seen(x: &{type}) -> int32:
    return if *x == {after}: 7 else: 8
)" + std::string(at.program.substr(1));
        const auto valid = !at.name.starts_with("mistake/");
        cells.push_back({.name = std::format("lent_receiver/{}/on_{}/{}",
                                             by.name, on.name, at.name),
                         .program = program_of(fill(text,
                                                    {{"type", on.type},
                                                     {"before", on.before},
                                                     {"after", on.after},
                                                     {"body", on.body}})),
                         .result = valid ? std::optional{7} : std::nullopt});
      }
    }
  }
  for (const auto &method : k_selfless) {
    for (const auto &at : k_unused_sites) {
      if (at.through_bound && !method.through_bound) {
        continue;
      }
      cells.push_back(
          {.name = std::format("lent_receiver/unused/{}/{}", method.name,
                               at.name),
           .program = program_of(fill(
               std::string(method.declarations.substr(1)) +
                   R"(def make(log: &mut list[int32], n: int32) -> {type}:
    log.push(n)
    return {made}
)" + std::string(at.program.substr(1)),
               {{"type", method.type},
                {"made", method.made},
                {"call", method.call}})),
           .result = 7});
    }
  }
  return cells;
}

} // namespace cinder::test_grid
