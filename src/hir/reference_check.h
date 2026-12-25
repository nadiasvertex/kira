#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "src/core/facts.h"
#include "src/hir/nodes.h"

namespace cinder::hir {

/// One place where lowered HIR uses a reference as the value it refers to,
/// or a value where a reference is expected, without an explicit
/// `hir_unary` deref or address-of between them.
struct reference_violation {
  std::string module;
  std::string function;
  /// The file `span` indexes into, when the module records one.
  std::optional<file_id_type> file_id;
  source_span span = source_span::dummy();
  std::string what;
};

/// Finds every implicit reference conversion in `modules`: a projection
/// (`.f`, `[i]`, a payload) whose object is a reference, a direct call
/// whose argument and parameter disagree on being a reference, a `self`
/// parameter that is a heap-represented value rather than a reference (a
/// scalar `self` is passed by value), and a `return` or assignment whose
/// value and destination disagree.
///
/// Every `&`/`&mut` a program writes or implies must be explicit in HIR
/// before references to heap-represented values can become the address of
/// the place they borrow (`spec/todo.md` item 20): the backends then
/// compile an address-of and a deref as real operations, and an implicit
/// conversion would silently be the wrong one.
[[nodiscard]] auto find_implicit_references(const ptr_vec<hir_module> &modules,
                                            const semantic::type_table &types)
    -> std::vector<reference_violation>;

/// Makes every implicit reference conversion in `function` explicit, the
/// ones `find_implicit_references` reports: a projection through a
/// reference gets a `hir_unary` deref, and an argument, returned value or
/// assigned value whose reference-ness differs from its destination gets a
/// deref or an address-of. A value that is not a place is first stored in a
/// fresh local (`mint`), so the address-of has something to point at.
///
/// Parameter types come from each direct call's `target_signature`, or from
/// the callee's `fn` type for a call through a function value. A `self`
/// taken by value that is not `copy` is passed by reference all the same.
///
/// It drops nothing: which values are temporaries, and where each drops, is
/// already in the HIR it is given (`drop_schedule::temporaries`).
auto make_references_explicit(hir_function &function,
                              const core::program_facts &facts,
                              const std::function<symbol_id()> &mint) -> void;

} // namespace cinder::hir
