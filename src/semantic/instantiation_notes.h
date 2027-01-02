#pragma once

#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "src/parser/ast.h"
#include "src/parser/diagnostic.h"
#include "src/parser/source_location.h"

namespace cinder::semantic {

/// One link in the chain of generic instantiations being checked. A
/// diagnostic raised inside a monomorphized body points back at the call that
/// asked for that body.
struct instantiation_frame {
  source_span call_span{};      ///< The call that demanded this instance.
  file_id_type call_file = 0; ///< File that call was written in.
  std::string name{};           ///< The function, as its author named it.
  /// What the copy is made for, one per parameter: "`T` = `int32`".
  std::vector<std::string> answers{};
  /// One line per parameter solved from the expected type rather than from
  /// an argument.
  std::vector<std::string> context_solutions{};
  /// The frame is a use of the generic lambda `name`, which checks
  /// its own copy of the lambda (`instantiate_generic_lambda`).
  bool lambda_use = false;
  /// The frame is the check of this symbolic instance (`symbolic_instance`),
  /// which reports nothing.
  const ast::func_decl *symbolic = nullptr;
};

/// Appends the §5.4 instantiation-site notes to an error raised while
/// checking a monomorphized body, for types or for ownership.
///
/// A generic instance is compiled because some call asked for it, and the
/// user wrote that call — not the template. Without these notes a failure
/// inside `collect`'s body reads as an error in the standard library at a
/// line the user has never seen, and the type the parameter was solved to
/// appears to come from nowhere at all. Innermost frame first, so the
/// nearest call is the one read first.
[[nodiscard]] inline auto
with_instantiation_notes(const diagnostic &diag,
                         std::span<const instantiation_frame> sites)
    -> diagnostic {
  if (sites.empty() || diag.level != diagnostic_level::error) {
    return diag;
  }
  // A long chain repeats itself, so only its ends are shown: the copies
  // nearest the error, and the call the user made first.
  constexpr auto k_nearest = std::size_t{3};
  const auto copy_of = [](const instantiation_frame &frame) -> std::string {
    auto text = std::format("`{}`", frame.name);
    for (auto at = std::size_t{0}; at < frame.answers.size(); ++at) {
      text += at == 0                          ? " with "
              : at + 1 == frame.answers.size() ? " and "
                                               : ", ";
      text += frame.answers[at];
    }
    return text;
  };
  auto annotated = diag;
  for (auto from_error = std::size_t{0}; from_error < sites.size();
       ++from_error) {
    if (from_error == k_nearest && sites.size() > 2 * k_nearest + 2) {
      const auto skipped = sites.size() - k_nearest - 1;
      annotated.children.emplace_back(
          diagnostic_level::note,
          std::format("{} more calls like these lead here from the first one",
                      skipped),
          diag.file_id);
      from_error += skipped;
    }
    const auto &frame = sites[sites.size() - 1 - from_error];
    if (frame.lambda_use) {
      annotated.children.push_back(
          diagnostic(diagnostic_level::note,
                     std::format("found in the copy of `{}` checked for "
                                 "this use",
                                 frame.name),
                     frame.call_file)
              .with_label(frame.call_span,
                          std::format("this use of `{}` needs that copy",
                                      frame.name)));
      continue;
    }
    annotated.children.push_back(
        diagnostic(
            diagnostic_level::note,
            std::format("instantiated from here, as {}", copy_of(frame)),
            frame.call_file)
            .with_label(frame.call_span, "this call needs that copy"));
    for (const auto &solution : frame.context_solutions) {
      annotated.children.emplace_back(diagnostic_level::note, solution,
                                      frame.call_file);
    }
  }
  return annotated;
}

} // namespace cinder::semantic
