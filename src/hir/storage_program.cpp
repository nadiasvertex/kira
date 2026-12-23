#include "src/hir/storage_program.h"

#include <cstdlib>
#include <format>
#include <print>
#include <string_view>

#include "src/hir/storage_verify.h"

namespace cinder::hir {

auto internal_compiler_error(std::string_view what, std::string_view why)
    -> std::string {
  return std::format("internal compiler error: could not {}: {}; this is a bug "
                     "in the compiler, not in your program",
                     what, why);
}

auto prepare_storage_program(std::span<const hir::hir_module *const> modules,
                             const core::program_facts &facts)
    -> std::expected<std::unique_ptr<storage_program>, std::string> {
  auto program = std::make_unique<storage_program>();
  program->layouts =
      std::make_unique<runtime::value_layouts>(facts.types(), facts.shapes());
  program->env = std::make_unique<hir::storage_env>(
      hir::storage_env{facts, *program->layouts});
  program->lowerings.reserve(modules.size());
  for (const auto *module : modules) {
    program->lowerings.push_back(hir::lower_to_storage(*module, *program->env));
    const auto &lowering = program->lowerings.back();
    if (!lowering.refused.empty()) {
      const auto &first = lowering.refused.front();
      return std::unexpected(internal_compiler_error(
          std::format("lower `{}.{}`", module->module_name, first.name),
          first.error.message));
    }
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
      return std::unexpected(internal_compiler_error(
          std::format("verify the storage form of `{}.{}`", module->name,
                      checked_module.error().function),
          checked_module.error().message));
    }
  }
  return program;
}

} // namespace cinder::hir
