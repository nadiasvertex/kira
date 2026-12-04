#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "src/core/facts.h"
#include "src/core/nodes.h"
#include "src/core/program.h"
#include "src/parser/source_location.h"
#include "src/semantic/analysis.h"

namespace cinder::semantic {
struct checker_output;
} // namespace cinder::semantic

/// The typed core of a checked program, and the results it is lowered with.
///
/// The checker emits the core itself (`emit_*.cpp`): each function
/// compile-time code runs as it is needed, and the whole program once
/// checking is over. Every type, callee, conversion and dispatch in it comes
/// from a record the checker made. When a record the emitter needs is absent,
/// or a construct has no core form yet, it reports a `gap` and leaves that
/// function out.
namespace cinder::core {

/// The checker's results for a whole program: the core it emitted, and the
/// facts the stages after it read.
class checked_program {
public:
  checked_program();
  explicit checked_program(std::unique_ptr<semantic::checker_output> output);
  checked_program(const checked_program &) = delete;
  auto operator=(const checked_program &) -> checked_program & = delete;
  checked_program(checked_program &&) noexcept;
  auto operator=(checked_program &&) noexcept -> checked_program &;
  ~checked_program();

  [[nodiscard]] auto facts() const -> program_facts;
  /// The core. Not const: the ownership check changes a closure's captures
  /// to moves in it (ch. 16), and lowering reads them.
  [[nodiscard]] auto core() const -> adapted_program &;

private:
  std::unique_ptr<semantic::checker_output> output_;
};

/// Checks a program as `semantic::validate_semantics` does, and emits its
/// core when it has no errors.
[[nodiscard]] auto
validate_program(const std::vector<semantic::parsed_module> &inputs,
                 diagnostic_bag &diag, std::vector<bool> &file_has_errors,
                 const semantic::semantic_options &options) -> checked_program;

/// Checks a program as `semantic::check_program` does, and emits its core
/// when it has no errors, with contract checks unless `contract_checks` is
/// false.
[[nodiscard]] auto check_program(const std::vector<semantic::parsed_module> &inputs,
                                 diagnostic_bag &diag,
                                 std::vector<bool> &file_has_errors,
                                 semantic::comptime_backend *comptime = nullptr,
                                 bool contract_checks = true)
    -> checked_program;

/// The function `module` declares under the bare name `name`, or null: the
/// table a bare call `f(x)` and string interpolation's `std.fmt` calls are
/// found in (`program_index` members, plus a functor instance's clones).
/// Run-time emission builds it from the program; compile-time code asks the
/// checker for it.
using function_lookup = std::function<const ast::func_decl *(
    std::string_view module, std::string_view name)>;

/// A name a compile-time expression reads from where it is written (a
/// `static for` loop variable, say), passed in as a parameter.
struct expression_capture {
  std::string name;
  type_id type = k_unknown_type;
};

} // namespace cinder::core
