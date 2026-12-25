#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "defaults.h"
#include "src/core/facts.h"
#include "src/hir/nodes.h"
#include "src/hir/storage_program.h"

namespace cinder::driver {

/// Outcome of building `cli_config::build_function` into a standalone
/// executable when `cli_config::build` is set. Like `run_outcome`, this is a
/// distinct step layered on top of HIR lowering. It uses `src/llvm_codegen`
/// rather than `src/bytecode_compiler`.
struct build_outcome {
  bool succeeded = false; ///< True when a standalone executable was produced.
  std::string message;    ///< The output executable's path on success; the
                          ///< reason the build didn't happen otherwise.
  /// Functions whose frame is too large, when that is why nothing was built.
  /// The caller reports them against the source.
  std::vector<hir::frame_overflow> too_large_frames{};
};

} // namespace cinder::driver

namespace cinder::driver {

/// Locates one `alwayslink = True` cc_library's archive under `bazel_package`
/// (e.g. `src/llvm_codegen`) named `library_name` (e.g. `aot_runtime`), so
/// `--compile` can hand it to the system linker.
[[nodiscard]] auto find_bazel_archive(std::string_view program_name,
                                      std::string_view bazel_package,
                                      std::string_view library_name)
    -> std::optional<std::filesystem::path>;

/// Compiles `modules` to a native object file via `src/llvm_codegen`, then
/// links it against Cinder's AOT runtime support library into a standalone
/// executable at `output_path`. `modules.front()` is the entry module (which
/// owns `function_name`); see `run_hir_module`'s doc comment
/// (`interpret.h`) for the full contract, shared with this function.
[[nodiscard]] auto build_hir_module(
    std::span<const hir::hir_module *const> modules,
    const core::program_facts &facts, std::string_view function_name,
    const std::filesystem::path &output_path, std::string_view program_name,
    optimization_level level = k_default_optimization_level) -> build_outcome;

} // namespace cinder::driver
