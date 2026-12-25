#pragma once

#include <cstdint>

#include "src/core/nodes.h"

namespace cinder::core {

/// Gives a key, from `next` on, to every node of `body` that a temporary or
/// the end of temporaries may be named by (`semantic::node_key`) and that has
/// none yet: the values and statements the elaboration made up. No two
/// expressions keep the same key. Blocks, `if`s, `match`es and loops are left
/// as they are, since a stage after this one reads from a missing key that the
/// source did not write them.
auto complete_keys(function &body, std::uint32_t &next) -> void;

} // namespace cinder::core
