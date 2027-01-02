#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "src/parser/diagnostic.h"

namespace cinder {

// ==========================================================================
//  Types that have no spelling
//
//  A diagnostic shows a type as code only when a program could write it.
//  Some types cannot be written: one that is not known yet, or the iterator
//  of a loop over a `&C`. `type_table::display` puts a mark in their place,
//  so the message that holds the type needs no case for it, and
//  `diagnostic_bag::emit` puts words in the place of each mark.
// ==========================================================================

/// What a mark stands for, which also picks the letter of a name made for it.
enum class unwritable : std::uint8_t {
  type,      ///< A type that is not known yet, told apart by a number.
  number,    ///< An array's length that is not known yet, likewise.
  described, ///< A type that is known, described in words.
};

/// The mark for what is not known yet. Two marks with one `id` are the same
/// unknown.
[[nodiscard]] auto unknown_mark(unwritable kind, std::uint32_t id)
    -> std::string;

/// The mark for a known type that `words` describe ("the iterator of a loop
/// over `&C`"). The words may quote code, and that code may hold marks.
[[nodiscard]] auto described_mark(std::string_view words) -> std::string;

/// `diag` with words for every mark, and without the compiler's names for
/// its copies of a function: `first$int32` is `first`.
///
/// A mark that is the whole of a quoted type is replaced by its words, quotes
/// and all. One inside a larger type is given a name that the diagnostic does
/// not use otherwise, and a note says what the name stands for.
[[nodiscard]] auto in_writable_words(diagnostic diag) -> diagnostic;

} // namespace cinder
