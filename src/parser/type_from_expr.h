#pragma once

#include "ast.h"

namespace cinder::ast {

/// The type an argument in brackets spells: `int32`, `list[int32]`,
/// `&int32`, `(int32, str)`, `fn(int32) -> int32`. The parser reads what it
/// can as an expression, since only the declaration of what stands before the
/// brackets says whether a type is wanted; this gives the tree the same text
/// has where a type is expected.
///
/// An argument of a named type may be a value (`vec[int32, n + 1]`) and stays
/// an expression there. Null when `written` spells no type.
[[nodiscard]] auto type_from_expr(const expr &written) -> ptr<type_expr>;

} // namespace cinder::ast
