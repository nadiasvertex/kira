#include "src/hir/storage_program.h"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <limits>
#include <print>
#include <string_view>

#include "src/hir/frame_budget.h"
#include "src/hir/inline.h"
#include "src/hir/storage_verify.h"

namespace cinder::hir {

auto internal_compiler_error(std::string_view what, std::string_view why)
    -> std::string {
  return std::format("internal compiler error: could not {}: {}; this is a bug "
                     "in the compiler, not in your program",
                     what, why);
}

auto frame_overflow::message() const -> std::string {
  const auto limit = format_bytes(k_max_frame_stack_bytes);
  if (bytes == std::numeric_limits<uint64_t>::max()) {
    return std::format("{} needs more stack storage than can be counted; one "
                       "function frame may use {}",
                       frame_name, limit);
  }
  return std::format("{} needs {} of stack storage, more than the {} one "
                     "function frame may use",
                     frame_name, format_bytes(bytes), limit);
}

namespace {

/// The most values one report points at.
constexpr size_t k_max_reported_values = 3;

/// How a report names the frame of the storage function `name`: without the
/// `$` suffixes of instances and lambda bodies.
[[nodiscard]] auto frame_name_of(std::string_view name) -> std::string {
  if (name == k_static_init_name) {
    return "the code that builds this module's `static` values";
  }
  auto source_name = std::string{name.substr(0, name.find('$'))};
  if (const auto at = source_name.find("::"); at != std::string::npos) {
    source_name.replace(at, 2, "."); // A method: `grid.sum`.
  }
  return name.contains("$closure")
             ? std::format("a lambda in `{}`", source_name)
             : std::format("`{}`", source_name);
}

[[nodiscard]] auto overflow_of(const hir_module &module,
                               const refused_function &refused,
                               const frame_plan &plan) -> frame_overflow {
  auto out = frame_overflow{.frame_name = frame_name_of(refused.name),
                            .function = refused.name,
                            .module = module.module_name,
                            .file_id = module.file_id,
                            .function_span = {},
                            .bytes = plan.bytes,
                            .largest = {}};
  const auto declared = refused.name.substr(0, refused.name.find("$closure"));
  for (const auto &function : module.functions) {
    if (function != nullptr && function->name == declared) {
      out.function_span = function->span;
    }
  }
  auto values = plan.contributors;
  std::ranges::stable_sort(values, std::ranges::greater{},
                           &frame_contributor::bytes);
  for (const auto &value : values) {
    // A smaller value may be an inlined callee's, whose span can be in
    // another file.
    if (value.bytes <= k_max_inlined_value_bytes ||
        out.largest.size() == k_max_reported_values) {
      break;
    }
    out.largest.push_back(large_value{
        .name = value.name, .span = value.span, .bytes = value.bytes});
  }
  return out;
}

[[nodiscard]] auto compiler_error(std::string_view what, std::string_view why)
    -> std::unexpected<prepare_error> {
  return std::unexpected(prepare_error{
      .message = internal_compiler_error(what, why), .frames = {}});
}

} // namespace

auto prepare_storage_program(std::span<const hir::hir_module *const> modules,
                             const core::program_facts &facts)
    -> std::expected<std::unique_ptr<storage_program>, prepare_error> {
  auto program = std::make_unique<storage_program>();
  program->layouts =
      std::make_unique<runtime::value_layouts>(facts.types(), facts.shapes());
  program->env = std::make_unique<hir::storage_env>(
      hir::storage_env{facts, *program->layouts});
  program->lowerings.reserve(modules.size());
  auto too_large = std::vector<frame_overflow>{};
  for (const auto *module : modules) {
    program->lowerings.push_back(hir::lower_to_storage(*module, *program->env));
    const auto &lowering = program->lowerings.back();
    for (const auto &refused : lowering.refused) {
      if (!refused.frame.has_value()) {
        return compiler_error(
            std::format("lower `{}.{}`", module->module_name, refused.name),
            refused.error.message);
      }
      too_large.push_back(overflow_of(*module, refused, *refused.frame));
    }
  }
  if (!too_large.empty()) {
    auto message = too_large.front().message();
    return std::unexpected(prepare_error{.message = std::move(message),
                                         .frames = std::move(too_large)});
  }
  for (const auto &lowering : program->lowerings) {
    program->modules.push_back(&lowering.module);
  }
  const auto span =
      std::span<const hir::storage_module *const>(program->modules);
  // `CINDER_STORAGE_DUMP=all` prints every function's storage form.
  if (const auto *dump = std::getenv("CINDER_STORAGE_DUMP");
      dump != nullptr && std::string_view{dump} == "all") {
    for (const auto *module : program->modules) {
      for (const auto &function : module->functions) {
        std::println(stderr, "{}", hir::dump(function, facts.types()));
      }
    }
  }
  for (const auto *module : program->modules) {
    if (const auto checked_module = hir::verify(
            *module, *program->env, hir::verify_options{.program = span});
        !checked_module.has_value()) {
      // `CINDER_STORAGE_DUMP=1` prints the function the verifier rejected.
      if (std::getenv("CINDER_STORAGE_DUMP") != nullptr) {
        for (const auto &function : module->functions) {
          if (function.name == checked_module.error().function) {
            std::println(stderr, "{}", hir::dump(function, facts.types()));
          }
        }
      }
      return compiler_error(std::format("verify the storage form of `{}.{}`",
                                        module->name,
                                        checked_module.error().function),
                            checked_module.error().message);
    }
  }
  return program;
}

} // namespace cinder::hir
