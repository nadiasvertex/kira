#pragma once

#include <unordered_map>
#include <vector>

#include "src/parser/diagnostic.h"
#include "src/semantic/analysis.h"
#include "src/semantic/checker_results.h"
#include "src/semantic/emit_source.h"
#include "src/semantic/module_index.h"
#include "src/semantic/program_index.h"

namespace cinder::semantic {

/// Run name resolution and type checking over every parsed module.
///
/// This pass resolves unqualified value and type names, infers and checks
/// expression types for core language constructs, validates pattern matches
/// (including sum-type exhaustiveness), and validates trait implementations
/// (coherence, member completeness, and `requires` obligations).
///
/// Files already marked in `file_has_errors` are skipped so parse errors do
/// not cascade into low-value semantic noise.
///
/// Returns what the checker leaves (`checker_output`): the core it emitted,
/// when checking found no error, and the facts the stages after it read.
///
/// `comptime` runs compile-time code; without one, compile-time code is
/// reported as unable to run.
[[nodiscard]] auto check_program(const std::vector<parsed_module> &inputs,
                                 diagnostic_bag &diag,
                                 std::vector<bool> &file_has_errors,
                                 comptime_backend *comptime = nullptr)
    -> checker_output;

/// As above, with explicit options.
[[nodiscard]] auto check_program(const std::vector<parsed_module> &inputs,
                                 diagnostic_bag &diag,
                                 std::vector<bool> &file_has_errors,
                                 const semantic_options &options)
    -> checker_output;

/// As above, reusing a module graph the caller already built (the
/// `validate_semantics` pipeline builds it for its own passes). The graph is
/// what module-rooted dotted paths (`pkg.mod.value`) are validated against.
[[nodiscard]] auto
check_program(const std::vector<parsed_module> &inputs,
              const module_session_index &session_index,
              const semantic_resolution_index &semantic_index,
              program_index index, diagnostic_bag &diag,
              std::vector<bool> &file_has_errors,
              const semantic_options &options) -> checker_output;

/// The checker's records as a test reads them (`semantic_options::inspect`):
/// live, so a type read from them is settled with `source.settle`.
struct session_records {
  const core::emit_source &source;
  /// The file each typed node was checked in.
  const std::unordered_map<const ast::node *, file_id_type> &node_files;
};

} // namespace cinder::semantic
