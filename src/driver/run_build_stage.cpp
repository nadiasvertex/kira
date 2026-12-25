#include "run_build_stage.h"

#include <filesystem>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "src/hir/frame_budget.h"
#include "src/hir/link.h"
#include "src/util/str.h"

namespace cinder::driver {

/// Find the first lowered HIR module that defines a function matching the
/// given name.  Returns nullptr when no match is found.
[[nodiscard]] static auto
find_module_by_function(const hir::ptr_vec<hir::hir_module> &modules,
                        std::string_view function_name)
    -> const hir::hir_module * {
  for (const auto &module : modules) {
    if (module == nullptr) {
      continue;
    }
    for (const auto &fn : module->functions) {
      if (fn != nullptr && fn->name == function_name) {
        return module.get();
      }
    }
  }
  return nullptr;
}

// Obtain a fallback stem for the first source file (used by build path).
static auto first_source_stem(const cli_config &cfg) -> std::string {
  auto stem = std::filesystem::path(cfg.sources.front()).stem().string();
  if (!stem.empty()) {
    return stem;
  }
  return "cinder";
}

/// Reports each function whose frame is over the limit, at the largest values
/// it holds. The size comes from the program, so this is the program's error.
static auto report_large_frames(const std::vector<hir::frame_overflow> &frames,
                                const diagnostic_renderer &renderer,
                                compile_report &report) -> void {
  const auto limit = hir::format_bytes(hir::k_max_frame_stack_bytes);
  for (const auto &frame : frames) {
    auto diag = diagnostic(diagnostic_level::error, frame.message(),
                           frame.file_id.value_or(0));
    const auto takes = [](const hir::large_value &value) -> std::string {
      return std::format("{} takes {}",
                         value.name.empty() ? "this value"
                                            : std::format("`{}`", value.name),
                         hir::format_bytes(value.bytes));
    };
    if (frame.largest.empty()) {
      diag.with_label(frame.function_span,
                      "its variables and temporary values add up to this");
    } else {
      const auto &first = frame.largest.front();
      diag.with_label(first.span, takes(first));
      for (const auto &value : frame.largest) {
        if (value.span != first.span) {
          diag.with_secondary_label(value.span, takes(value));
        }
      }
    }
    diag.with_note(std::format(
        "a function's variables and temporary values live in its stack frame, "
        "and a frame this large can overflow the thread's stack. The limit is "
        "{} on every backend.",
        limit));
    diag.with_help("keep this much data on the heap instead, for example in a "
                   "`list[T]` filled with `push`, or make it smaller");
    cinder::util::append_text(report.diagnostics, renderer.render(diag));
    ++report.error_count;
  }
}

auto run_requested_function(
    const cli_config &cfg, const hir::ptr_vec<hir::hir_module> &lowered_modules,
    const core::program_facts &facts, const diagnostic_renderer &renderer,
    compile_report &report) -> void {
  if (!cfg.run) {
    return;
  }

  const auto *target_module =
      find_module_by_function(lowered_modules, cfg.run_function);

  if (target_module == nullptr) {
    report.run =
        run_outcome{.succeeded = false,
                    .message = std::format(
                        "no compiled module defines a function named `{}`",
                        cfg.run_function)};
    return;
  }

  const auto reachable =
      hir::find_reachable_modules(*target_module, lowered_modules);
  auto outcome = run_hir_module(reachable, facts, cfg.run_function);
  if (!outcome.too_large_frames.empty()) {
    report_large_frames(outcome.too_large_frames, renderer, report);
    return;
  }
  report.run = std::move(outcome);
}

auto build_requested_function(
    const cli_config &cfg, const hir::ptr_vec<hir::hir_module> &lowered_modules,
    const core::program_facts &facts, const diagnostic_renderer &renderer,
    compile_report &report) -> void {
  // A frame too large to run was already reported.
  if (!cfg.build || report.error_count != 0) {
    return;
  }

  const auto *target_module =
      find_module_by_function(lowered_modules, cfg.build_function);

  if (target_module == nullptr) {
    report.build =
        build_outcome{.succeeded = false,
                      .message = std::format(
                          "no compiled module defines a function named `{}`",
                          cfg.build_function)};
    return;
  }

  const auto reachable =
      hir::find_reachable_modules(*target_module, lowered_modules);
  const auto output_path =
      cfg.build_output.empty()
          ? std::filesystem::path(first_source_stem(cfg) + ".out")
          : std::filesystem::path(cfg.build_output);
  auto outcome = build_hir_module(reachable, facts, cfg.build_function,
                                  output_path, cfg.program_name, cfg.opt_level);
  if (!outcome.too_large_frames.empty()) {
    report_large_frames(outcome.too_large_frames, renderer, report);
    return;
  }
  report.build = std::move(outcome);
}

} // namespace cinder::driver
