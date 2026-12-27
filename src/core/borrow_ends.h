#pragma once

#include "src/core/facts.h"
#include "src/core/nodes.h"
#include "src/semantic/ownership_cfg.h"

namespace cinder::core {

/// Places the invariant checks of `fn`'s borrows (`borrow_guard`) where those
/// borrows end (ch. 34), as statements of the core that is lowered. The
/// ownership graph says where: a check goes to the first point between two
/// statements, or after the value a body returns, at which nothing in use can
/// still change the object. `summaries` are those the ownership check
/// inferred; without them a call is taken to keep whatever its signature
/// allows, which can only move a check later.
///
/// The ownership rules are checked before this, so an added check never makes
/// a program break them.
auto check_borrow_ends(function &fn, const program_facts &facts,
                       const semantic::ownership::summary_table *summaries)
    -> void;

} // namespace cinder::core
