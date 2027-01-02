#pragma once

#include <cctype>
#include <string>
#include <string_view>

namespace cinder::testing {

/// The first thing in rendered diagnostics that a program could not write,
/// with the line that holds it, or empty: a mark that nothing replaced
/// (`src/parser/type_words.h`), the compiler's name for its copy of a function
/// (`first$int32`), or a `_` for a type argument (`list[_]`). `F[_]` is how a
/// program writes a constructor parameter. Lines that quote the program are
/// skipped.
[[nodiscard]] inline auto unwritable_code(std::string_view rendered)
    -> std::string {
  const auto in_name = [](char c) -> bool {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
  };
  while (!rendered.empty()) {
    const auto end = rendered.find('\n');
    const auto line = rendered.substr(0, end);
    rendered.remove_prefix(end == std::string_view::npos ? rendered.size()
                                                         : end + 1);
    if (line.find_first_of("\x01\x02\x03") != std::string_view::npos) {
      return "an unreplaced mark in: " + std::string(line);
    }
    const auto start = line.find_first_not_of(" 0123456789");
    const auto quotes_program = start != std::string_view::npos &&
                                start != 0 && line[start] == '|' &&
                                line.find('^') == std::string_view::npos;
    for (auto at = std::size_t{1}; !quotes_program && at + 1 < line.size();
         ++at) {
      if (line[at] == '$' && in_name(line[at - 1]) && in_name(line[at + 1])) {
        return "a compiler-made name in: " + std::string(line);
      }
      if (line[at] == '[' &&
          std::islower(static_cast<unsigned char>(line[at - 1])) != 0) {
        const auto args = line.substr(at, line.find_first_of("]`", at) - at);
        if (args.starts_with("[_") ? args.size() == 2 || args[2] == ','
                                   : args.ends_with(" _") ||
                                         args.contains(" _,")) {
          return "a `_` for a type in: " + std::string(line);
        }
      }
    }
  }
  return {};
}

} // namespace cinder::testing
