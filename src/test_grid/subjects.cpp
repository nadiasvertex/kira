#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// What the fields `a` and `b` of the matched part hold.
struct payload {
  std::string_view name;
  std::string_view type;
  std::string_view make; ///< `{id}` is a power of ten.
  bool owns = false;
};

const auto k_payloads = std::vector<payload>{
    {"plain", "int32", "{id}"},
    {"owned", "token", "make({id}, left)", true},
};

/// How the part stands in the value that is matched, and the pattern that
/// gets to it. `{part}` is the part's type, value or pattern.
struct shape {
  std::string_view name;
  std::string_view type;
  std::string_view value;
  std::string_view text;
  bool always = false; ///< The pattern matches every value of the type.
};

const auto k_shapes = std::vector<shape>{
    {"option", "option[{part}]", "@some({part})", "@some({part})"},
    {"sum", "holder[{part}]", "@full(1, {part})", "@full(_, {part})"},
    {"nested", "option[option[{part}]]", "@some(@some({part}))",
     "@some(@some({part}))"},
    {"payload_of_tuple", "option[(int32, {part})]", "@some((1, {part}))",
     "@some((_, {part}))"},
    {"tuple", "(int32, {part})", "(1, {part})", "(_, {part})", true},
    {"tuple_of_option", "(int32, option[{part}])", "(1, @some({part}))",
     "(_, @some({part}))"},
};

/// What an arm does with the part. The part's `v` is 3 before.
struct use {
  std::string_view name;
  std::string_view part; ///< The pattern for the part.
  std::string_view body; ///< `{new}` is another `a`.
  int after = 3;         ///< The part's `v` afterwards.
  bool writes = false;
};

const auto k_uses = std::vector<use>{
    {"read", "o", "t += o.v"},
    {"read_field", "{ v, .. }", "t += v"},
    {"skip_all", "_", "t += 3"},
    {"skip_one", "{ a, v, .. }", "t += v"},
    {"skip_named", "{ a: _, b, v }", "t += v"},
    {"write", "o", "o.v = 5\nt += 3", 5, true},
    {"add", "o", "o.v += 2\nt += 3", 5, true},
    {"write_twice", "o", "o.v = 4\no.v = 5\nt += 3", 5, true},
    {"write_on_one_path", "o", "if t < 9:\n    o.v = 5\nt += 3", 5, true},
    {"replace_field", "o", "o.a = {new}\nt += o.v", 3, true},
    {"replace_named", "{ a, v, .. }", "a = {new}\nt += v", 3, true},
    {"replace_on_one_path", "o",
     "if t < 9:\n    o.a = {new}\nelse:\n    o.v = 5\nt += 3", 3, true},
    {"replace_and_write", "o", "o.a = {new}\no.v = 5\nt += 3", 5, true},
};

/// Where the subject comes from. `{pattern}` and `{use}` are the arm; `h` is
/// the matched value where a function has it, and what it returns is
/// `t * 10 + after`, where `after` is read from `h` by `value_in`.
struct place {
  std::string_view name;
  std::string_view program;
  bool refutable = true; ///< Takes a pattern that may not match.
  bool writable = true;
};

const auto k_places = std::vector<place>{
    {"match_local", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    match &mut h:
        {pattern} =>:
            {use}
        _ => return 1
    return t * 10 + value_in(&h)
)"},
    {"if_let_local", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    if let {pattern} = &mut h:
        {use}
    return t * 10 + value_in(&h)
)"},
    {"while_let_local", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    while let {pattern} = &mut h:
        {use}
        break
    return t * 10 + value_in(&h)
)"},
    {"let_local", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    let {pattern} = &mut h
    {use}
    return t * 10 + value_in(&h)
)",
     false},
    {"let_else_local", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    let {pattern} = &mut h else:
        return 1
    {use}
    return t * 10 + value_in(&h)
)"},
    {"field", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var w: (string, {type}) = ("w".to_string(), {value})
    if let {pattern} = &mut w.1:
        {use}
    return t * 10 + value_in(&w.1)
)"},
    {"name_of_reference", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    let r = &mut h
    if let {pattern} = r:
        {use}
    return t * 10 + value_in(&h)
)"},
    {"parameter", R"(
def visit(h: &mut {type}, left: *mut int32) -> int32:
    var t = 0
    match h:
        {pattern} =>:
            {use}
        _ => return 1
    return t
def run(left: *mut int32) -> int32:
    var h: {type} = {value}
    return visit(&mut h, left) * 10 + value_in(&h)
)"},
    {"element", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var hs: list[{type}] = [{value}]
    if let {pattern} = &mut hs[0]:
        {use}
    return t * 10 + value_in(&hs[0])
)"},
    {"in_loop", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    for i in 0..3:
        if i == 1:
            h = {empty}
        if let {pattern} = &mut h:
            {use}
        if i == 0:
            t = t * 10 + value_in(&h)
    return t
)"},
    {"loop_over_borrow", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var hs: list[{type}] = [{value}]
    for {pattern} in &mut hs:
        {use}
    return t * 10 + value_in(&hs[0])
)",
     false},
    {"beside_moved", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    let both = (&mut h, "s".to_string())
    match both:
        ({pattern}, s) =>:
            {use}
            t += s.len() as int32 - 1
        _ => return 1
    return t * 10 + value_in(&h)
)"},
    {"let_beside_moved", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    let both = (&mut h, "s".to_string())
    let ({pattern}, s) = both else:
        return 1
    {use}
    return t * 10 + value_in(&h)
)"},
    {"loop_beside_moved", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    if true:
        let hs = [(&mut h, "s".to_string())]
        for ({pattern}, s) in hs:
            {use}
    return t * 10 + value_in(&h)
)",
     false},
    {"in_option", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    let o: option[&mut {type}] = @some(&mut h)
    if let @some({pattern}) = o:
        {use}
    return t * 10 + value_in(&h)
)"},
    {"template", R"(
def visit[X](h: &mut {type}, x: X, left: *mut int32) -> int32:
    var t = 0
    match h:
        {pattern} =>:
            {use}
        _ => return 1
    return t
def run(left: *mut int32) -> int32:
    var h: {type} = {value}
    return visit(&mut h, "s", left) * 10 + value_in(&h)
)"},
    {"task", R"(
async def run(left: *mut int32) -> int32:
    var t = 0
    var h: {type} = {value}
    if let {pattern} = &mut h:
        let z = await one()
        {use}
    return t * 10 + value_in(&h)
)"},
    {"shared_local", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    let h: {type} = {value}
    if let {pattern} = &h:
        {use}
    return t * 10 + value_in(&h)
)",
     true, false},
    {"loop_over_shared", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    let hs: list[{type}] = [{value}]
    for {pattern} in hs.iter():
        {use}
    return t * 10 + value_in(&hs[0])
)",
     false, false},
    {"shared_beside_moved", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    let h: {type} = {value}
    let ({pattern}, s) = (&h, "s".to_string()) else:
        return 1
    {use}
    return t * 10 + value_in(&h)
)",
     true, false},
    {"borrowed_temporary", R"(
def fresh(left: *mut int32) -> {type}: {value}
def run(left: *mut int32) -> int32:
    var t = 0
    if let {pattern} = &fresh(left):
        {use}
    return t * 10 + 3
)",
     true, false},
    {"owned", R"(
def run(left: *mut int32) -> int32:
    var t = 0
    let h: {type} = {value}
    if let {pattern} = h:
        {use}
    return t * 10 + 3
)",
     true, false},
};

constexpr auto k_program = std::string_view{R"(
type token = { id: int32, left: *mut int32 }
impl drop for token:
    machine def drop(mut self):
        self.left[0] = self.left[0] - self.id
machine def make(id: int32, left: *mut int32) -> token:
    left[0] = left[0] + id
    return token { id: id, left: left }
type parts = { a: {held}, b: {held}, v: int32 }
type holder[X] = @full(int32, X) | @empty
def value_in(h: &{type}) -> int32:
    if let {reading} = h:
        return o.v
    return 0
{place}
pub machine {async}def answer() -> int32:
    var left = [0]
    let n = {await}run(left.as_mut_ptr())
    return if left[0] == 0: n else: 1000 + left[0]
)"};

/// A name for a `copy` part is a copy, so a write to it is a mistake unless it
/// says `mut`, and then it does not reach the matched value.
struct copied {
  std::string_view name;
  subject of; ///< `v` is 3.
  std::string_view text;
  std::string_view text_mut;
  std::string_view reading; ///< `v`, read from `h`.
};

const auto k_copied = std::vector<copied>{
    {"field", {"bag", "bag { v: [1], n: 3 }"}, "{ n, .. }", "{ n: mut n, .. }",
     "h.n"},
    {"tuple", {"(list[int32], int32)", "([1], 3)"}, "(_, n)", "(_, mut n)",
     "h.1"},
    {"payload", {"option[int32]", "@some(3)"}, "@some(n)", "@some(mut n)",
     "(h or else 9)"},
    {"all_copy", {"(int32, int32)", "(1, 3)"}, "(_, n)", "(_, mut n)", "h.1"},
};

/// `{write}` changes `n`. `# writes` marks the line of the mistake.
const auto k_copied_places = std::vector<place>{
    {"match_local", R"(
pub def answer() -> int32:
    var h: {type} = {value}
    match &mut h:
        {pattern} =>:
            {write}
        _ => return 1
    return {reading}
)"},
    {"let_local", R"(
pub def answer() -> int32:
    var h: {type} = {value}
    let {pattern} = &mut h else:
        return 1
    {write}
    return {reading}
)"},
    {"untyped_local", R"(
pub def answer() -> int32:
    var h = {value}
    if let {pattern} = &mut h:
        {write}
    return {reading}
)"},
    {"in_lambda", R"(
pub def answer() -> int32:
    var h: {type} = {value}
    if let {pattern} = &mut h:
        let f = () => :
            {write}
        f()
    return {reading}
)"},
    {"shared", R"(
pub def answer() -> int32:
    let h: {type} = {value}
    if let {pattern} = &h:
        {write}
    return {reading}
)"},
    {"parameter", R"(
def run(h: &mut {type}) -> int32:
    if let {pattern} = h:
        {write}
    return 3
pub def answer() -> int32:
    var h: {type} = {value}
    return run(&mut h)
)"},
};

struct write {
  std::string_view name;
  std::string_view text;
};

const auto k_writes = std::vector<write>{
    {"assign", "n = 4{mark}"},
    {"add", "n += 1{mark}"},
    {"borrow", "let q = &mut n{mark}\n*q = 4"},
};

/// A name for a part that is itself a reference: what it points at can be
/// written through it, and the name cannot be given another reference.
const auto k_reference_parts = std::vector<cell>{
    {.name = "subject/reference_part/written_through",
     .program = R"(
pub def answer() -> int32:
    var x: int32 = 1
    match (&mut x, 1):
        (p, _) =>:
            *p = 5
    return x
)",
     .result = 5},
    {.name = "subject/reference_part/called_on",
     .program = R"(
pub def answer() -> int32:
    var x = [1]
    if let @some(p) = @some(&mut x):
        p.push(4)
    return sum_of(x)
)",
     .result = 5},
    {.name = "subject/reference_part/pointed_elsewhere",
     .program = R"(
pub def answer() -> int32:
    var x: int32 = 1
    var y: int32 = 2
    match (&mut x, 1):
        (p, _) =>:
            p = &mut y # mistake
            *p = 5
    return y
)",
     .result = std::nullopt},
    {.name = "subject/reference_part/loop_name_pointed_elsewhere",
     .program = R"(
pub def answer() -> int32:
    var xs: list[int32] = [1]
    var y: int32 = 2
    for p in &mut xs:
        p = &mut y # mistake
        *p = 5
    return y
)",
     .result = std::nullopt},
    {.name = "subject/reference_part/mut_pointed_elsewhere",
     .program = R"(
pub def answer() -> int32:
    var x: int32 = 1
    var y: int32 = 2
    match (&mut x, 1):
        (mut p, _) =>:
            p = &mut y
            *p = 5
    return y
)",
     .result = 5},
};

auto with_part(std::string_view text, std::string_view part) -> std::string {
  return fill(text, {{"part", part}});
}

} // namespace

auto subject_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &held : k_payloads) {
    const auto made = [&](std::string_view id) -> std::string {
      return fill(held.make, {{"id", id}});
    };
    const auto part = std::format("parts {{ a: {}, b: {}, v: 3 }}", made("1"),
                                  made("10"));
    for (const auto &how : k_shapes) {
      const auto type = with_part(how.type, "parts");
      for (const auto &in : k_places) {
        if (!in.refutable && !how.always) {
          continue;
        }
        const auto in_task = in.name == "task";
        for (const auto &does : k_uses) {
          // A name for the whole of a `copy` part is a copy (`k_copied`).
          if ((does.writes && !in.writable) ||
              (does.name == "replace_named" && !held.owns)) {
            continue;
          }
          // The value `h` is given in the second round.
          const auto empty = how.name == "tuple_of_option" ? "(1, @none)"
                             : how.name == "sum"           ? "@empty"
                                                           : "@none";
          if (in.name == "in_loop" && how.always) {
            continue;
          }
          const auto place_text =
              fill(in.program,
                   {{"type", type},
                    {"value", with_part(how.value, part)},
                    {"empty", empty},
                    {"pattern", with_part(how.text, does.part)},
                    {"use", fill(does.body, {{"new", made("100")}})}});
          cells.push_back(
              {.name = std::format("subject/{}_{}/{}/{}", held.name, how.name,
                                   in.name, does.name),
               .program = program_of(
                   fill(k_program, {{"async", in_task ? "async " : ""},
                                    {"await", in_task ? "await " : ""},
                                    {"held", held.type},
                                    {"type", type},
                                    {"reading", with_part(how.text, "o")},
                                    {"place", place_text.substr(1)}})),
               .result = 30 + (in.writable ? does.after : 3)});
        }
      }
    }
  }
  for (const auto &row : k_copied) {
    for (const auto &in : k_copied_places) {
      for (const auto &does : k_writes) {
        for (const auto is_mut : {false, true}) {
          const auto program = fill(
              in.program,
              {{"type", row.of.type},
               {"value", row.of.value},
               {"pattern", is_mut ? row.text_mut : row.text},
               {"reading", row.reading},
               {"write",
                fill(does.text, {{"mark", is_mut ? "" : " # mistake"}})}});
          cells.push_back({.name = std::format("subject/copied_{}/{}/{}{}",
                                               row.name, in.name, does.name,
                                               is_mut ? "_mut" : ""),
                           .program = program_of(program),
                           .result = is_mut ? std::optional{3} : std::nullopt});
        }
      }
    }
  }
  for (const auto &each : k_reference_parts) {
    cells.push_back({.name = each.name,
                     .program = program_of(each.program),
                     .result = each.result});
  }
  return cells;
}

} // namespace cinder::test_grid
