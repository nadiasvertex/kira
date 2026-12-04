#pragma once

#include "src/semantic/ids.h"

namespace cinder::hir {

/// Identity for a bound HIR-level declaration (parameter, `let`/`var`
/// binding, or function). Reused rather than reinvented: the semantic session
/// already assigns every binding a stable id, so HIR only needs to remember
/// which one a reference points at.
using symbol_id = semantic::symbol_id;

/// Sentinel meaning "no symbol" — mirrors `semantic::k_invalid_symbol_id`.
inline constexpr symbol_id k_invalid_symbol_id = semantic::k_invalid_symbol_id;

/// The key of the core node a HIR node was lowered from (`hir_node::key`).
using node_key = semantic::node_key;

} // namespace cinder::hir
