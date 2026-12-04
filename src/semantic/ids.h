#pragma once

#include <cstdint>

namespace cinder::semantic {

/// Stable index into a `semantic_session`'s symbol table.
using symbol_id = uint32_t;
/// Stable index into a `semantic_session`'s scope table.
using scope_id = uint32_t;

/// Sentinel meaning "no symbol" (e.g. an unresolved reference).
inline constexpr symbol_id k_invalid_symbol_id = static_cast<symbol_id>(-1);
/// Sentinel meaning "no scope" (e.g. the parent of a root scope).
inline constexpr scope_id k_invalid_scope_id = static_cast<scope_id>(-1);

/// A node of one function's typed core, as the ownership graph and the drop
/// schedule name it: a scope, a binding, a jump, an assignment, a pattern, a
/// closure or a suspension point. Keys are given out densely, from 1, when a
/// function's core is built, and they are unique only within that function
/// (its lambdas and task bodies included); HIR lowering copies them onto the
/// nodes it makes (`hir::hir_node::key`). `none` names nothing.
enum class node_key : std::uint32_t { none = 0 };

} // namespace cinder::semantic
