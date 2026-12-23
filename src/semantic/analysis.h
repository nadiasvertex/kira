#pragma once

#include <cstdint>
#include <functional>

#include <vector>

#include "src/parser/ast.h"
#include "src/parser/diagnostic.h"
#include "src/parser/source_location.h"

namespace cinder::semantic {

// Forward-declared: `checker_results.h` includes this header (for
// `parsed_module`), and only the checker and its tests, which include it,
// use the result.
struct checker_output;
struct session_records;
class comptime_backend;

/// One parsed module file borrowed from the driver for semantic validation.
struct parsed_module {
  file_id_type file_id = 0;
  const ast::file *ast_file = nullptr;
};

/// Options controlling how much of the semantic pipeline runs.
struct semantic_options {
  /// Run name resolution and type checking after module-graph validation.
  /// Parser-focused drivers (e.g. the parser stress corpus) disable this to
  /// exercise syntax without requiring semantically complete programs.
  bool check_names_and_types = true;
  /// Runs compile-time code; without one, compile-time code is reported as
  /// unable to run.
  comptime_backend *comptime = nullptr;
  /// Whether the emitted core checks contracts and type invariants at run
  /// time (`--no-contract-checks` turns them off). Compile-time code always
  /// checks them.
  bool contract_checks = true;
  /// Report a function that uses a feature the compiler does not build yet
  /// as an error at the construct. The driver asks for it when code is
  /// wanted (`--run`, `--build`): only then does the gap stop the user, and
  /// a check that wants no code stays quiet about code it would not make.
  bool report_feature_gaps = false;
  /// Report an expression that checking left without a type and without an
  /// error. The driver asks for it when the session has the standard library;
  /// without one, `[1, 2]` and `println` have no type to find. Wanting code
  /// (`report_feature_gaps`) asks for it too.
  bool report_unsettled_types = false;
  /// For tests: called with the checker's records at the end of checking,
  /// while the checker still holds them.
  std::function<void(const session_records &)> inspect{};
};

/// Run the semantic validation pipeline over parsed modules.
///
/// The caller owns the ASTs and source manager. This pass only reads the ASTs,
/// emits diagnostics, and marks files as failing in `file_has_errors` so later
/// driver phases can skip metadata emission.
///
/// Returns what the checker leaves (`checker_output`): the core it emitted
/// when checking found no error, and the facts. Empty when
/// `options.check_names_and_types` is false.
[[nodiscard]] auto validate_semantics(const std::vector<parsed_module> &inputs,
                                      diagnostic_bag &diag,
                                      std::vector<bool> &file_has_errors)
    -> checker_output;

/// Overload with explicit pipeline options.
[[nodiscard]] auto validate_semantics(const std::vector<parsed_module> &inputs,
                                      diagnostic_bag &diag,
                                      std::vector<bool> &file_has_errors,
                                      const semantic_options &options)
    -> checker_output;

} // namespace cinder::semantic
