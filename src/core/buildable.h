#pragma once

#include <vector>

#include "src/core/facts.h"
#include "src/core/nodes.h"
#include "src/core/program.h"

namespace cinder::core {

/// Whether evaluating `at` may suspend the task it runs in, or leave it from
/// inside a branch: an `await`, `par` or `race`, a crew, a task's `get()`, a
/// `?`, or a jump the source wrote. A lambda is a body of its own.
[[nodiscard]] auto may_suspend(const node &at) -> bool;

/// Whether evaluating `at` may leave it with a jump: a `return`, a `?`, or a
/// `break` or `continue` of a loop around it.
[[nodiscard]] auto may_leave(const node &at) -> bool;

/// The valid uses, in the core of a checked program, of features the later
/// stages do not build yet, as gaps with a `feature`. These need the whole
/// body, the drop plans or an instance's types, so the checker could not
/// report them where it checked the construct. Templates are not read: their
/// instances are.
///
/// The conditions here are the limits of `src/hir`'s lowering. A program one
/// of them leaves out is an internal error there, so a change to what
/// lowering builds changes this function too.
[[nodiscard]] auto find_unbuilt(const emitted_program &program,
                                const program_facts &facts)
    -> std::vector<emission_gap>;

/// The same for one function, such as one emitted for compile-time code.
[[nodiscard]] auto find_unbuilt(const function &source,
                                const program_facts &facts)
    -> std::vector<emission_gap>;

} // namespace cinder::core
