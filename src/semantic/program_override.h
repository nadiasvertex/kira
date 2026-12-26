#pragma once

#include <format>
#include <string>
#include <utility>
#include <vector>

#include "src/parser/diagnostic.h"
#include "src/parser/source_location.h"

namespace cinder::semantic {

/// A call or loop in the standard library that, by name, reached a method the
/// program gives a type. The library's own functions check without the
/// program, so an error in one that has such a call is laid at the program's
/// block, which the user can change, and not at a line of the library.
struct program_override {
  file_id_type library_file = 0;
  source_span call;     ///< The call or loop, in the library.
  source_span function; ///< The library's function around it.
  std::string method;   ///< `twice`.
  std::string receiver; ///< The type it was called on, as shown to the user.
  std::string source{}; ///< `impl[T] greedy for T`, or `extend point`.
  file_id_type program_file = 0;
  source_span block{}; ///< What the program's block is for: trait and type.
};

/// The override behind an error in a library file: the last one before the
/// error in the function it is in. With `untouched_code`, the error is in
/// code no caller had a part in, so that any override of the file, and then
/// any at all, stands behind it: a private function whose result changed.
[[nodiscard]] inline auto
find_override(const diagnostic &diag,
              const std::vector<program_override> &overrides,
              bool untouched_code) -> const program_override * {
  if (diag.labels.empty()) {
    return nullptr;
  }
  const auto at = diag.labels.front().span;
  const program_override *near = nullptr;
  const program_override *same_file = nullptr;
  for (const auto &one : overrides) {
    if (one.library_file != diag.file_id) {
      continue;
    }
    same_file = &one;
    if (one.function.start <= at.start && at.end <= one.function.end &&
        (near == nullptr || one.call.start <= at.end)) {
      near = &one;
    }
  }
  if (near != nullptr || !untouched_code) {
    return near;
  }
  return same_file != nullptr  ? same_file
         : !overrides.empty() ? &overrides.back()
                              : nullptr;
}

/// The error the user sees for `diag`, which `cause` led to: at the program's
/// block, with the library's call and then what is wrong there.
[[nodiscard]] inline auto explain_override(const diagnostic &diag,
                                           const program_override &cause)
    -> diagnostic {
  auto shown = diagnostic(
      diagnostic_level::error,
      std::format("`{}` changes what `{}` means in the standard library, and "
                  "the library no longer compiles",
                  cause.source, cause.method),
      cause.program_file);
  shown.with_label(cause.block, std::format("this gives `{}` a method `{}`",
                                            cause.receiver, cause.method));
  shown.children.push_back(
      diagnostic(diagnostic_level::note,
                 std::format("the library uses the name `{}` on `{}` here, and "
                             "finds your method",
                             cause.method, cause.receiver),
                 cause.library_file)
          .with_label(cause.call, "this now means your method"));
  auto inside = diag;
  inside.level = diagnostic_level::note;
  inside.message = std::format("that leads to this error: {}", diag.message);
  auto details = std::exchange(inside.children, {});
  shown.children.push_back(std::move(inside));
  for (auto &detail : details) {
    // How to change the library's code is no help to its user.
    if (detail.level != diagnostic_level::help) {
      shown.children.push_back(std::move(detail));
    }
  }
  shown.with_help(
      "Give your method a name of its own, or give it only to types of yours. "
      "A call finds a type's methods before a free function of the same name, "
      "and those of an impl before those of an `extend` block. That holds in "
      "the library's code too.");
  return shown;
}

} // namespace cinder::semantic
