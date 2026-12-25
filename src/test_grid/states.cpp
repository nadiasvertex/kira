#include "src/test_grid/grid.h"

#include <algorithm>
#include <format>
#include <ranges>
#include <regex>

#include "src/testing/test_assert.h"

namespace cinder::test_grid {
namespace {

/// Declarations every program starts with. The tables may use them.
constexpr auto k_declarations =
    std::string_view{R"(type pt = { a: int32, b: int32 }
type box[T] = { v: T }
type bag = { v: list[int32], n: int32 }
type sm = @left(int32) | @right(int32) | @own(list[int32])
extend[T: copy] box[T]:
    def get(self) -> T:
        return self.v
def inc(x: int32) -> int32:
    return x + 1
def same[T](x: T) -> T:
    return x
def sum_of(xs: list[int32]) -> int32:
    var total = 0
    for x in xs:
        total = total + x
    return total
async def one() -> int32:
    return 1

)"};

} // namespace

// The states before `literal` give `p` a settled type. In the rest it comes from a
// literal, from the call, or from a statement after the body. The line that
// settles it says so (`k_settles_marker`).
auto type_states() -> const std::vector<type_state> & {
  static const auto states = std::vector<type_state>{
      {.name = "parameter", .program = R"(
def run(p: {type}) -> int32:
    {body}
pub def answer() -> int32:
    return run({value})
)"},
      {.name = "annotated", .program = R"(
pub def answer() -> int32:
    let p: {type} = {value}
    {body}
)"},
      {.name = "reference",
       .by_reference = true,
       .can_move = false,
       .program = R"(
def run(p: &{type}) -> int32:
    {body}
pub def answer() -> int32:
    let v: {type} = {value}
    return run(&v)
)"},
      {.name = "static", .can_move = false, .program = R"(
static let p: {type} = {value}
pub def answer() -> int32:
    {body}
)"},
      {.name = "task", .program = R"(
async def run(p: {type}) -> int32:
    let z = await one()
    {body}
pub async def answer() -> int32:
    return await run({value})
)"},
      {.name = "lambda", .program = R"(
pub def answer() -> int32:
    let f = (p: {type}) -> int32 =>:
        {body}
    return f({value})
)"},
      {.name = "receiver", .is_self = true, .program = R"(
trait runs:
    def run(self: self) -> int32
impl runs for {type}:
    def run(self: {type}) -> int32:
        {body}
pub def answer() -> int32:
    let v: {type} = {value}
    return v.run()
)"},
      {.name = "literal", .untyped = true, .program = R"(
pub def answer() -> int32:
    let p = {value}
    {body}
)"},
      {.name = "implicit", .program = R"(
def run(p):
    {body}
pub def answer() -> int32:
    let v: {type} = {value}
    return run(v) # settles p
)"},
      {.name = "template", .generic = true, .program = R"(
def run[T](p: {type}) -> int32 where T: integer + copy + eq + show:
    {body}
pub def answer() -> int32:
    let v: {argument_type} = {value}
    return run(v)
)"},
      // The lambda's parameter is settled by the call after it.
      {.name = "late_call", .untyped = true, .program = R"(
pub def answer() -> int32:
    let f = p -> int32 =>:
        {body}
    return f({value}) # settles p
)"},
      // The body runs on the second iteration, on what the first assigned.
      {.name = "late_assign", .untyped = true, .program = R"(
pub def answer() -> int32:
    var x = @none
    for i in 0..2:
        if let @some(p) = x:
            {body}
        x = @some({value}) # settles p
    return 99
)"},
      {.name = "late_push",
       .by_reference = true,
       .untyped = true,
       .can_move = false,
       .program = R"(
pub def answer() -> int32:
    var xs = []
    for i in 0..2:
        for p in &xs:
            {body}
        xs.push({value}) # settles p
    return 99
)"},
  };
  return states;
}

/// `body` with the name `p` replaced by `self`.
auto about_self(std::string_view body) -> std::string {
  return std::regex_replace(std::string(body), std::regex{R"(\bp\b)"}, "self");
}

auto find_state(std::string_view name) -> const type_state & {
  for (const auto &state : type_states()) {
    if (state.name == name) {
      return state;
    }
  }
  testing::fail(std::format("no type state is named `{}`", name));
}

auto beside_owned(std::string_view program) -> std::string {
  auto lines = std::vector<std::string_view>{};
  for (const auto line : std::views::split(program, '\n')) {
    lines.emplace_back(line);
  }
  const auto indent = [](std::string_view line) -> std::size_t {
    return std::min(line.find_first_not_of(' '), line.size());
  };
  const auto opens_body = [&](std::size_t at) -> bool {
    auto line = lines[at].substr(indent(lines[at]));
    for (const auto word : {"pub ", "machine ", "async ", "generator "}) {
      if (line.starts_with(word)) {
        line.remove_prefix(std::string_view(word).size());
      }
    }
    return line.starts_with("def ") && line.ends_with(':') &&
           at + 1 < lines.size() && indent(lines[at + 1]) > indent(lines[at]);
  };
  auto out = std::string{};
  for (std::size_t at = 0; at < lines.size(); ++at) {
    out += lines[at];
    if (at + 1 < lines.size()) {
      out += '\n';
    }
    if (opens_body(at)) {
      out += std::string(indent(lines[at + 1]), ' ') + "let also_owned = [9]\n";
    }
  }
  return out;
}

auto applies(const type_state &state, const subject &of) -> bool {
  return !state.generic || of.type.contains("{N}");
}

auto program_in_state(const type_state &state, const subject &of,
                      std::string_view body) -> std::string {
  const auto type = fill(of.type, {{"N", state.generic ? "T" : "int32"}});
  const auto argument_type =
      fill(of.type, {{"N", state.generic ? "int64" : "int32"}});
  const auto statements =
      fill(state.is_self ? about_self(body) : std::string(body),
           {{"as", state.generic ? " as int32" : ""}});
  return program_of(
      fill(state.program.substr(1), {{"type", type},
                                     {"argument_type", argument_type},
                                     {"value", of.value},
                                     {"body", statements}}));
}

auto program_of(std::string_view text) -> std::string {
  return std::string(k_declarations) + std::string(text);
}

auto fill(
    std::string_view text,
    std::initializer_list<std::pair<std::string_view, std::string_view>> holes)
    -> std::string {
  auto out = std::string{};
  auto line_start = size_t{0}; // In `out`.
  for (auto at = size_t{0}; at < text.size();) {
    const auto *hole = holes.begin();
    while (hole != holes.end() &&
           !text.substr(at).starts_with(std::format("{{{}}}", hole->first))) {
      ++hole;
    }
    if (hole == holes.end()) {
      out += text[at];
      if (text[at++] == '\n') {
        line_start = out.size();
      }
      continue;
    }
    at += hole->first.size() + 2;
    const auto before = out.substr(line_start);
    const auto alone = before.find_first_not_of(' ') == std::string::npos &&
                       (at == text.size() || text[at] == '\n');
    if (hole->second.empty() && alone) {
      out.resize(line_start);
      at += at == text.size() ? 0 : 1;
      continue;
    }
    const auto indent = std::string(
        std::min(before.find_first_not_of(' '), before.size()), ' ');
    for (const auto c : hole->second) {
      out += c;
      if (c == '\n') {
        out += indent;
      }
    }
  }
  return out;
}

} // namespace cinder::test_grid
