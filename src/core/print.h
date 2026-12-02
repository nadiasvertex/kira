#pragma once

#include <span>
#include <string>

#include "src/core/nodes.h"
#include "src/semantic/type_table.h"

/// A stable text form of the typed core, for golden snapshots
/// (`spec/adapter-removal-plan.md`, stage S0).
///
/// Every field of a node that carries meaning is printed: a change to any of
/// them changes the text. Modules, and the functions in each, are sorted by
/// name, so a diff sits next to its cause. The text holds no pointer values,
/// no type ids and no source offsets. Local symbols are renumbered per
/// function by first appearance (`%0`, `%1`). Pointer-valued keys (`origin`,
/// `closure_origin`, `binding_origin`, `suspension`, the pairs of
/// `unrolled_keys` and the rest) are renumbered the same way (`k1`, `k2`), in
/// one numbering per function, so the text shows which keys are set and which
/// are equal. Source spans and the AST declarations behind `decl` are left
/// out; a callee's declaration is printed by name.
namespace cinder::core {

/// Prints `modules`, types spelled with `types.display`.
[[nodiscard]] auto print_modules(std::span<const ptr<module>> modules,
                                 const semantic::type_table &types)
    -> std::string;

} // namespace cinder::core
