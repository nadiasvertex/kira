#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "src/bytecode/value.h"
#include "src/core/facts.h"
#include "src/hir/nodes.h"
#include "src/hir/storage_program.h"

namespace cinder::driver {

/// Outcome of executing `cli_config::run_function` when `cli_config::run` is
/// set. The run is a distinct step layered on top of
/// `compile_report::hir_modules`, not folded into `error_count`: a program
/// that lowers cleanly can still fail to run, for example when the storage
/// form or the bytecode compiler rejects a construct it does not lower yet
/// (see `src/bytecode_compiler/storage_compile.h`).
struct run_outcome {
  bool panicked = false;  ///< The function panicked; the CLI exits with
                          ///< `bytecode::k_panic_exit_code`.
  bool succeeded = false; ///< True when the function was found, compiled, and
                          ///< ran to completion without panicking.
  int32_t exit_code = 0;  ///< The function's return value, read back the same
                          ///< way `render_run_value` renders it, for integer
                          ///< return types (0 for `()` or any other return
                          ///< type). This is what the CLI uses as the
                          ///< process exit status in `run` mode, mirroring
                          ///< every other process whose `main` return value
                          ///< becomes its exit code. Meaningless when
                          ///< `succeeded` is false.
  std::string message;    ///< Rendered return value on success; the reason
                          ///< execution didn't happen or panicked otherwise.
  /// Functions whose frame is too large, when that is why the program did not
  /// run. The caller reports them against the source.
  std::vector<hir::frame_overflow> too_large_frames{};
};

} // namespace cinder::driver

namespace cinder::driver {

/// Renders a VM return value for `--run`'s output, using the function's
/// checked return type to pick how `slot_value`'s untagged union should be
/// read back (mirrors `bytecode_compiler::encode_literal`'s reverse
/// direction).
///
/// @param types Checked type table the function's `return_type` indexes
/// into.
/// @param return_type Checked return type of the executed function.
/// @param value Raw VM result to render.
[[nodiscard]] auto render_run_value(const semantic::type_table &types,
                                    semantic::type_id return_type,
                                    const bytecode::slot_value &value)
    -> std::string;

/// Compiles `modules` to bytecode and executes `function_name` with no
/// arguments, producing the `--run` outcome shown in the CLI summary. The
/// CLI has no argument-marshalling yet, so only zero-parameter functions are
/// runnable. Every other reason execution cannot proceed is reported as a
/// message, not a crash.
///
/// @param modules The entry module (`modules.front()`, which owns
/// `function_name`) plus every module `hir::find_reachable_modules` found it
/// transitively needs, lowered to the storage form together and compiled by
/// `bytecode_compiler::compile_storage_module`.
/// @param checked The checked program the modules' HIR indexes into; the
/// modules are lowered to the storage form (`prepare_storage_program`).
/// @param function_name Name of the zero-argument function to execute.
[[nodiscard]] auto
run_hir_module(std::span<const hir::hir_module *const> modules,
               const core::program_facts &facts, std::string_view function_name)
    -> run_outcome;

} // namespace cinder::driver
