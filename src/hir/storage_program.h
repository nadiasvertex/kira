#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "src/core/facts.h"
#include "src/hir/nodes.h"
#include "src/hir/storage.h"
#include "src/hir/storage_lower.h"
#include "src/runtime/value_layout.h"

namespace cinder::hir {

/// A program lowered to the storage form and verified, ready for either
/// backend: the driver's program, or the code a compile-time call reaches. Owns
/// the layouts and the environment the storage modules refer to, so it must
/// outlive anything compiled from it.
struct storage_program {
  std::unique_ptr<runtime::value_layouts> layouts;
  std::unique_ptr<hir::storage_env> env;
  std::vector<hir::storage_lowering> lowerings;
  /// `lowerings`' modules, entry module first.
  std::vector<const hir::storage_module *> modules;
};

/// The error for a stage after the checker that cannot build `what`, for the
/// reason `why`. The checker reports every mistake in a program and every
/// feature the compiler does not build (`core::unbuilt`), so this is always a
/// bug in the compiler.
[[nodiscard]] auto internal_compiler_error(std::string_view what,
                                           std::string_view why) -> std::string;

/// A variable or temporary value that takes much of a frame.
struct large_value {
  /// The source name, empty for a temporary.
  std::string name;
  source_span span{};
  uint64_t bytes = 0;
};

/// A function whose frame is over `k_max_frame_stack_bytes`.
struct frame_overflow {
  /// What needs the frame, ready to print: "`name`", or "a lambda in `name`".
  std::string frame_name;
  /// The function as lowered, and its module.
  std::string function;
  std::string module;
  /// The file `function_span` and the spans in `largest` are in, when known.
  std::optional<file_id_type> file_id;
  source_span function_span{};
  /// `UINT64_MAX` when the size cannot be counted.
  uint64_t bytes = 0;
  /// The largest values the function itself holds, largest first. Empty when
  /// no single value is large.
  std::vector<large_value> largest;

  /// "`main` needs 1600104 bytes of stack storage, more than the 1 MiB one
  /// function frame may use".
  [[nodiscard]] auto message() const -> std::string;
};

/// Why a program has no storage form.
struct prepare_error {
  /// The whole story in one line. An internal compiler error unless `frames`
  /// says otherwise.
  std::string message;
  /// Every function whose frame is too large, which is the program's error.
  std::vector<frame_overflow> frames;
};

/// Lowers `modules` (the entry module first, then every module it reaches)
/// to the storage form and verifies each one. A failure is either frames over
/// the limit or an internal compiler error, which names the function.
[[nodiscard]] auto
prepare_storage_program(std::span<const hir::hir_module *const> modules,
                        const core::program_facts &facts)
    -> std::expected<std::unique_ptr<storage_program>, prepare_error>;

} // namespace cinder::hir
