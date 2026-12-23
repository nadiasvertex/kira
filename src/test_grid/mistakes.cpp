#include "src/test_grid/grid.h"

#include <format>

namespace cinder::test_grid {
namespace {

/// Statements that are wrong for `p`, whatever state gives it its type.
struct mistake {
  std::string_view name;
  std::string_view body;
  bool wrong_for_struct = true;
  bool wrong_for_integer = true;
};

const auto k_mistakes = std::vector<mistake>{
    {"missing_field", "let r = p.zz # mistake"},
    {"missing_method", "let r = p.zz() # mistake"},
    {"index", "let r = p[\"k\"] # mistake"},
    {"call", "let r = p(1) # mistake"},
    {"for_loop", "for e in p: # mistake\n    let z = 1"},
    {"comprehension", "let r = for e in p => 1 # mistake"},
    {"add_str", "let r = p + \"x\" # mistake"},
    {"compare_str", "let r = p < \"x\" # mistake"},
    {"negate", "let r = -p # mistake", true, false},
    {"not", "let r = not p # mistake"},
    {"try", "let r = p? # mistake"},
    {"or_else", "let r = p or else 1 # mistake"},
    {"await", "let r = await p # mistake"},
    {"cast_to_str", "let r = p as str # mistake"},
    {"condition", "if p: # mistake\n    let z = 1"},
    {"argument", "let r = takes_str(p) # mistake"},
    {"assign_str", "var q = p\nq = \"x\" # mistake"},
    {"compound_str", "var q = p\nq += \"x\" # mistake"},
    {"interpolated_field", "let r = \"{p.zz}\" # mistake"},
    {"variant_pattern",
     "let r = match p:\n    @zz(n) => 1 # mistake\n    _ => 2"},
    {"tuple_pattern", "let (a, b) = p # mistake"},
};

struct wrong_subject {
  std::string_view name;
  subject of;
  bool is_integer;
};

const auto k_subjects = std::vector<wrong_subject>{
    {"struct", {"box[{N}]", "box { v: 3 }"}, false},
    {"integer", {"{N}", "3"}, true},
};

} // namespace

auto mistake_cells() -> std::vector<cell> {
  auto cells = std::vector<cell>{};
  for (const auto &row : k_mistakes) {
    for (const auto &on : k_subjects) {
      if (!(on.is_integer ? row.wrong_for_integer : row.wrong_for_struct)) {
        continue;
      }
      for (const auto &state : type_states()) {
        const auto body = std::format("{}\nreturn 1", row.body);
        cells.push_back(
            {.name =
                 std::format("mistake/{}/{}_{}", row.name, on.name, state.name),
             .program = program_in_state(state, on.of, body) +
                        "def takes_str(s: str) -> int32:\n    return 1\n",
             .result = std::nullopt});
      }
    }
  }
  return cells;
}

} // namespace cinder::test_grid
