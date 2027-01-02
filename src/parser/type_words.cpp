#include "src/parser/type_words.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cinder {

namespace {

// A mark is `open`, a letter for its kind, its content, and `close`. A
// description is free text, so its own quotes are written `inner_quote`, and
// a mark inside it nests.
constexpr auto k_open = '\x01';
constexpr auto k_close = '\x02';
constexpr auto k_inner_quote = '\x03';
constexpr auto k_quote = '`';

auto is_name_char(char c) -> bool {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

/// The place after the mark that opens at `at`.
auto end_of_mark(std::string_view text, std::size_t at) -> std::size_t {
  auto depth = 0;
  for (; at < text.size(); ++at) {
    depth += text[at] == k_open ? 1 : text[at] == k_close ? -1 : 0;
    if (depth == 0) {
      return at + 1;
    }
  }
  return at;
}

/// `text` without the suffix of each compiler-made name in its quoted code. A
/// `$` joins such a name to the types it was made for, and nothing in the
/// language has a name with one. A quoted string literal is left alone.
auto without_copy_names(std::string_view text) -> std::string {
  auto out = std::string{};
  while (!text.empty()) {
    const auto from = text.find(k_quote);
    const auto to = from == std::string_view::npos
                        ? std::string_view::npos
                        : text.find(k_quote, from + 1);
    if (to == std::string_view::npos) {
      return out.append(text);
    }
    const auto code = text.substr(from, to + 1 - from);
    out.append(text.substr(0, from));
    const auto literal = code.find_first_of("\"'") != std::string_view::npos;
    for (auto at = std::size_t{0}; at < code.size(); ++at) {
      const auto joins = !literal && code[at] == '$' && is_name_char(code[at - 1]) &&
                         (is_name_char(code[at + 1]) || code[at + 1] == '?');
      if (!joins) {
        out += code[at];
        continue;
      }
      while (is_name_char(code[at + 1]) || code[at + 1] == '$' ||
             code[at + 1] == '?') {
        ++at;
      }
    }
    text.remove_prefix(to + 1);
  }
  return out;
}

/// Replaces the marks of one diagnostic, and remembers the names it gave.
class mark_reader {
public:
  auto read(diagnostic &diag) -> void {
    each_text(diag, [this](std::string &text) -> void { note_names(text); });
    each_text(diag, [this](std::string &text) -> void {
      text = without_copy_names(words_for(text));
    });
    drop_marked_fixes(diag);
    explain_names(diag);
  }

private:
  /// A name given to a mark, and the mark.
  struct given {
    std::string mark;
    std::string name;
  };

  std::vector<std::string> taken_;
  std::vector<given> given_;

  template <typename Fn> static auto each_text(diagnostic &diag, const Fn &fn) -> void {
    fn(diag.message);
    for (auto &label : diag.labels) {
      fn(label.message);
    }
    for (auto &child : diag.children) {
      each_text(child, fn);
    }
  }

  static auto drop_marked_fixes(diagnostic &diag) -> void {
    std::erase_if(diag.fixes, [](const suggested_fix &fix) -> bool {
      return fix.replacement.contains(k_open);
    });
    for (auto &child : diag.children) {
      drop_marked_fixes(child);
    }
  }

  auto note_names(std::string_view text) -> void {
    auto name = std::string{};
    for (const auto c : text) {
      if (is_name_char(c)) {
        name += c;
      } else if (!name.empty()) {
        taken_.push_back(std::exchange(name, {}));
      }
    }
    if (!name.empty()) {
      taken_.push_back(std::move(name));
    }
  }

  static auto kind_of(std::string_view mark) -> unwritable {
    return mark[1] == 'n'   ? unwritable::number
           : mark[1] == 'd' ? unwritable::described
                            : unwritable::type;
  }

  /// The name that stands for `mark` in this diagnostic.
  auto name_for(std::string_view mark) -> std::string {
    if (const auto found = std::ranges::find(given_, mark, &given::mark);
        found != given_.end()) {
      return found->name;
    }
    const auto letter = kind_of(mark) == unwritable::number ? 'N' : 'T';
    auto name = std::string{};
    for (auto at = 1; name.empty() || std::ranges::contains(taken_, name);
         ++at) {
      name = std::format("{}{}", letter, at);
    }
    taken_.push_back(name);
    given_.push_back({.mark = std::string(mark), .name = name});
    return name;
  }

  /// What `mark` is, in words.
  auto description_of(std::string_view mark) -> std::string {
    switch (kind_of(mark)) {
    case unwritable::type:
      return "a type that is not known yet";
    case unwritable::number:
      return "a number that is not known yet";
    case unwritable::described:
      break;
    }
    auto words = std::string(mark.substr(2, mark.size() - 3));
    std::ranges::replace(words, k_inner_quote, k_quote);
    return words_for(words);
  }

  /// Whether the words for a mark read well between `before` and `after`.
  /// "a `X` value" and "`X`'s field" need a name there.
  static auto takes_words(std::string_view before, std::string_view after)
      -> bool {
    return !before.ends_with(" a ") && !before.ends_with(" an ") &&
           before != "a " && before != "an " && !after.starts_with("'s") &&
           !after.starts_with(" value");
  }

  auto words_for(std::string_view text) -> std::string {
    auto out = std::string{};
    for (auto at = std::size_t{0}; at < text.size();) {
      if (text[at] != k_open) {
        out += text[at++];
        continue;
      }
      const auto end = end_of_mark(text, at);
      const auto mark = text.substr(at, end - at);
      at = end;
      const auto quoted = out.ends_with(k_quote) && at < text.size() &&
                          text[at] == k_quote;
      if (!quoted || !takes_words(std::string_view(out).substr(0, out.size() - 1),
                                  text.substr(at + 1))) {
        out += name_for(mark);
        continue;
      }
      ++at;
      out.pop_back();
      // "on type `X`" is "on a type that is not known yet".
      for (const auto *const article : {" the type ", " type "}) {
        if (out.ends_with(article)) {
          out.resize(out.size() - std::string_view(article).size() + 1);
          break;
        }
      }
      auto words = description_of(mark);
      if (out.ends_with(". ") || out.ends_with("\n")) {
        words.front() = static_cast<char>(
            std::toupper(static_cast<unsigned char>(words.front())));
      }
      out += words;
    }
    return out;
  }

  /// Adds the note that says what each name stands for. Explaining one can
  /// name another.
  auto explain_names(diagnostic &diag) -> void {
    auto unknown_types = std::vector<std::string>{};
    auto sentences = std::vector<std::string>{};
    for (auto at = std::size_t{0}; at < given_.size(); ++at) {
      const auto [mark, name] = given_[at];
      if (kind_of(mark) == unwritable::type) {
        unknown_types.push_back(name);
      } else {
        sentences.push_back(
            std::format("`{}` stands for {}", name, description_of(mark)));
      }
    }
    if (unknown_types.size() == 1) {
      sentences.insert(sentences.begin(),
                       std::format("`{}` stands for a type that is not known yet",
                                   unknown_types.front()));
    } else if (!unknown_types.empty()) {
      auto names = std::string{};
      for (auto at = std::size_t{0}; at < unknown_types.size(); ++at) {
        names += std::format("{}`{}`",
                             at == 0                          ? ""
                             : at + 1 == unknown_types.size() ? " and "
                                                              : ", ",
                             unknown_types[at]);
      }
      sentences.insert(
          sentences.begin(),
          std::format("{} stand for types that are not known yet", names));
    }
    for (auto &sentence : sentences) {
      diag.children.emplace_back(diagnostic_level::note, std::move(sentence),
                                 diag.file_id);
    }
  }
};

} // namespace

auto unknown_mark(unwritable kind, std::uint32_t id) -> std::string {
  return std::format("{}{}{}{}", k_open, kind == unwritable::number ? 'n' : 't',
                     id, k_close);
}

auto described_mark(std::string_view words) -> std::string {
  auto inner = std::string(words);
  std::ranges::replace(inner, k_quote, k_inner_quote);
  return std::format("{}d{}{}", k_open, inner, k_close);
}

auto in_writable_words(diagnostic diag) -> diagnostic {
  mark_reader{}.read(diag);
  return diag;
}

} // namespace cinder
