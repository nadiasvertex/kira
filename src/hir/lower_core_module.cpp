#include <algorithm>
#include <array>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "src/core/verify.h"
#include "src/hir/lower_core.h"
#include "src/hir/lower_core_lowerer.h"

/// Whole modules and programs from the core (`lower_core_program`,
/// `lower_program`).
namespace cinder::hir {

namespace {

/// Moves the functions lowering made inside `functions` (task blocks, see
/// `hir_function::nested`) into the list.
auto hoist_nested(ptr_vec<hir_function> &functions) -> void {
  for (std::size_t i = 0; i < functions.size(); ++i) {
    for (auto &function : std::exchange(functions[i]->nested, {})) {
      functions.push_back(std::move(function));
    }
  }
}

} // namespace

auto lower_core_static(const core::static_global &global,
                       const core::program_facts &facts,
                       const lowering_options &options)
    -> std::expected<hir_static_global, unsupported> {
  if (global.value() == nullptr) {
    return std::unexpected(unsupported{.kind = "static with no value",
                                       .span = source_span::dummy()});
  }
  const auto refused = [&](std::string why) {
    return std::unexpected(unsupported{.kind = std::move(why),
                                       .span = global.init->span});
  };
  auto lowerer = core_lowerer(facts, options, global.module, global.module);
  auto made = lowerer.expression_function(*global.init);
  if (!made.has_value()) {
    return std::unexpected(made.error());
  }
  // The value is all there is: nothing in it waits to be dropped, and the
  // global keeps it.
  auto &stmts = (*made)->body->stmts;
  if (stmts.size() != 1 ||
      stmts.front()->kind != hir_node_kind::hir_expr_stmt) {
    return refused("static value with a drop");
  }
  if (!(*made)->nested.empty()) {
    return refused("static value with a task block");
  }
  return hir_static_global{
      .name = global.name,
      .type = global.type,
      .value = std::move(static_cast<hir_expr_stmt &>(*stmts.front()).expr)};
}

auto lower_core_program(const core_lowering_input &input,
                        std::span<const core::emission_gap> gaps,
                        const core::program_facts &facts,
                        const lowering_options &options)
    -> core_program_lowering {
  auto result = core_program_lowering{};
  const auto names = hir_module_names(input);
  // The driver gives a file's own module its file, not its submodules.
  auto files_seen = std::unordered_set<file_id_type>{};
  for (const auto *module : input.modules) {
    const auto own_file =
        module->file_id.has_value() && files_seen.insert(*module->file_id).second
            ? module->file_id
            : std::nullopt;
    const auto &hir_name = names.at(module);
    auto failed = false;
    const auto fail = [&](std::string item, std::string message,
                          source_span span, std::string construct) {
      result.failures.push_back(
          core_module_failure{.module = hir_name,
                              .item = std::move(item),
                              .message = std::move(message),
                              .span = span,
                              .file_id = module->file_id,
                              .construct = std::move(construct)});
      failed = true;
    };
    // What the emitter left out of this module: a template is not lowered,
    // and an `intrinsic def` has no body to lower.
    for (const auto &gap : gaps) {
      if (gap.module != module->name || gap.in_template ||
          gap.item == core::emission_gap::item_kind::intrinsic) {
        continue;
      }
      fail(gap.function, std::format("{} ({})", gap.construct, gap.detail),
           gap.span, gap.construct);
    }
    auto functions = ptr_vec<hir_function>{};
    for (const auto &function : module->functions) {
      if (!function->generic_params.empty()) {
        continue;
      }
      auto lowered = lower_core_function(*function, module->name, hir_name,
                                         facts, options);
      if (!lowered.has_value()) {
        fail(function->name, lowered.error().kind, lowered.error().span,
             lowered.error().kind);
        continue;
      }
      functions.push_back(std::move(*lowered));
    }
    auto statics = std::vector<hir_static_global>{};
    for (const auto &global : module->statics) {
      auto lowered = lower_core_static(global, facts, options);
      if (!lowered.has_value()) {
        fail(global.name, lowered.error().kind, lowered.error().span,
             lowered.error().kind);
        continue;
      }
      statics.push_back(std::move(*lowered));
    }
    if (failed) {
      continue;
    }
    hoist_nested(functions);
    const auto span =
        functions.empty() ? source_span::dummy() : functions.front()->span;
    auto made = hir::make<hir_module>(span, hir_name, std::move(functions));
    made->statics = std::move(statics);
    made->file_id = own_file;
    result.modules.push_back(std::move(made));
  }
  return result;
}

auto lower_program(const core::checked_program &checked,
                   std::unordered_map<file_id_type, std::string>
                       file_module_names,
                   const lowering_options &options) -> lowered_program {
  return lower_emitted_program(checked.core(), checked.facts(),
                               std::move(file_module_names), options);
}

auto lower_emitted_program(const core::emitted_program &core,
                           const core::program_facts &facts,
                           std::unordered_map<file_id_type, std::string>
                               file_module_names,
                           const lowering_options &options)
    -> lowered_program {
  auto out = lowered_program{.core = &core, .hir = {}};
  auto program = std::vector<const core::module *>{};
  program.reserve(core.modules.size());
  for (const auto &module : core.modules) {
    program.push_back(module.get());
  }
  const auto input = core_lowering_input{
      .modules = program, .file_module_names = std::move(file_module_names)};
  out.hir = lower_core_program(input, core.gaps, facts, options);
  // `CINDER_CORE_VERIFY`, set by every test that compiles programs: a core
  // that breaks a verifier rule is an internal compiler error. The known
  // violations are skipped. Each names the todo item that removes it.
  struct known_violation {
    std::string_view rule;
    std::string_view module;   ///< Empty for any module.
    std::string_view function; ///< Empty for any function.
  };
  static constexpr auto known = std::array<known_violation, 0>{};
  if (std::getenv("CINDER_CORE_VERIFY") != nullptr) {
    for (const auto &v : core::verify(program, facts)) {
      if (std::ranges::any_of(known, [&](const known_violation &k) {
            return k.rule == v.rule &&
                   (k.module.empty() || k.module == v.module) &&
                   (k.function.empty() || k.function == v.function);
          })) {
        continue;
      }
      auto file = std::optional<file_id_type>{};
      for (const auto *module : program) {
        if (module->name == v.module) {
          file = module->file_id;
        }
      }
      out.hir.failures.push_back(core_module_failure{
          .module = v.module,
          .item = v.function,
          .message = std::format("the typed core breaks verifier rule {}: {}",
                                 v.rule, v.message),
          .span = v.span,
          .file_id = file,
          .construct = std::format("core verifier rule {}", v.rule)});
    }
  }
  return out;
}

} // namespace cinder::hir
