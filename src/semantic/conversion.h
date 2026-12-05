#pragma once

#include <cstdint>

#include "src/semantic/type_table.h"

namespace cinder::semantic {

/// The implicit conversion the checker applied where a value of one type
/// was accepted where another was needed (`checker::accept`). The emitter
/// writes out exactly this conversion, and treats a boundary whose types
/// differ with no recorded conversion as an internal error.
enum class conversion_kind : std::uint8_t {
  none,         ///< The types are the same.
  lend_str,     ///< A `string` lent as a `str` (through `string.as_str`).
  borrow,       ///< A `T` borrowed as a `&T` or `&mut T`.
  weaken_ref,   ///< A `&mut T` used as a `&T`.
  read_through, ///< A reference read through to the value it points at.
  weaken_ptr,   ///< A `*mut T` used as a `*T`.
  never,        ///< A `never` value, which fits any type.
  pending,      ///< Decided once the types settle (`classify_conversion`).
};

/// One accepted boundary: the conversion, and the types it was decided
/// from, which a `pending` record is classified from once they settle.
struct conversion {
  conversion_kind kind = conversion_kind::none;
  type_id need = 0;
  type_id have = 0;
};

/// The conversion that makes a `have` into a `need`, read from the two
/// types' heads: their reference depth, the mutability of a reference or
/// pointer, `string` against `str`, and `never`. `pending` while a head is
/// an unsolved leaf. It does not decide whether the two agree; that is
/// `checker::accept`'s equality.
[[nodiscard]] auto classify_conversion(const type_table &types, type_id need,
                                       type_id have) -> conversion_kind;

[[nodiscard]] auto conversion_name(conversion_kind kind) -> const char *;

} // namespace cinder::semantic
