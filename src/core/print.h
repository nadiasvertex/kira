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
/// function by first appearance (`%0`, `%1`). Node keys (`key`, printed as
/// `origin=`, and `closure_key`, `binding_key`, `suspension` and the rest)
/// and host call subjects are renumbered the same way (`k1`, `k2`), in one
/// numbering per function, so the text shows which keys are set and which
/// are equal. The labels are the ones the keys had when they were AST
/// pointers, so the golden did not change with their type. The parameters'
/// scope (`function::key`) is printed after the body. Source spans and the
/// AST declarations behind `decl` are left out; a callee's declaration is
/// printed by name.
namespace cinder::core {

/// Prints `modules`, types spelled with `types.display`.
[[nodiscard]] auto print_modules(std::span<const ptr<module>> modules,
                                 const semantic::type_table &types)
    -> std::string;

/// Prints one function, as `print_modules` prints each.
[[nodiscard]] auto print_function(const function &f,
                                  const semantic::type_table &types)
    -> std::string;

} // namespace cinder::core
