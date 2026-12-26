#include "src/hir/tail_calls.h"

#include <unordered_set>

#include "src/hir/traversal.h"
#include "src/intrinsics.h"

namespace cinder::hir {

namespace {

/// Recursively records every symbol a `let`/pattern binding introduces
/// anywhere in `node`'s subtree — never descending into a nested
/// `hir_lambda`'s body, which is a separate scope (see `mark_tail_calls`'s
/// doc comment). Over-collecting a symbol bound in a sibling or nested
/// block that isn't actually visible at a given call site is harmless: it
/// only ever makes a call *less* eligible, never wrongly eligible, since a
/// real function reference's symbol id can never coincide with one this
/// pass hands out for a `let`/parameter binding.
auto collect_bound_symbols(const hir_node &node,
                           std::unordered_set<symbol_id> &bound) -> void {
  switch (node.kind) {
  case hir_node_kind::hir_block: {
    const auto &block = dynamic_cast<const hir_block &>(node);
    for (const auto &stmt : block.stmts) {
      collect_bound_symbols(*stmt, bound);
    }
    return;
  }
  case hir_node_kind::hir_let: {
    const auto &let = dynamic_cast<const hir_let &>(node);
    bound.insert(let.symbol);
    if (let.initializer != nullptr) {
      collect_bound_symbols(*let.initializer, bound);
    }
    return;
  }
  case hir_node_kind::hir_let_else: {
    const auto &let_else = dynamic_cast<const hir_let_else &>(node);
    bound.insert(let_else.subject_symbol);
    collect_bound_symbols(*let_else.initializer, bound);
    collect_bound_symbols(*let_else.pattern, bound);
    if (let_else.else_body != nullptr) {
      collect_bound_symbols(*let_else.else_body, bound);
    }
    return;
  }
  case hir_node_kind::hir_assign: {
    const auto &assign = dynamic_cast<const hir_assign &>(node);
    collect_bound_symbols(*assign.target, bound);
    collect_bound_symbols(*assign.value, bound);
    return;
  }
  case hir_node_kind::hir_expr_stmt: {
    collect_bound_symbols(*dynamic_cast<const hir_expr_stmt &>(node).expr,
                          bound);
    return;
  }
  case hir_node_kind::hir_return: {
    const auto &ret = dynamic_cast<const hir_return &>(node);
    if (ret.value != nullptr) {
      collect_bound_symbols(*ret.value, bound);
    }
    return;
  }
  case hir_node_kind::hir_yield: {
    if (const auto &value = dynamic_cast<const hir_yield &>(node).value;
        value != nullptr) {
      collect_bound_symbols(*value, bound);
    }
    return;
  }
  case hir_node_kind::hir_while: {
    const auto &loop = dynamic_cast<const hir_while &>(node);
    collect_bound_symbols(*loop.condition, bound);
    collect_bound_symbols(*loop.body, bound);
    if (loop.step != nullptr) {
      collect_bound_symbols(*loop.step, bound);
    }
    return;
  }
  case hir_node_kind::hir_while_let: {
    const auto &loop = dynamic_cast<const hir_while_let &>(node);
    bound.insert(loop.subject_symbol);
    collect_bound_symbols(*loop.subject, bound);
    collect_bound_symbols(*loop.pattern, bound);
    collect_bound_symbols(*loop.body, bound);
    return;
  }
  case hir_node_kind::hir_contract_check: {
    collect_bound_symbols(
        *dynamic_cast<const hir_contract_check &>(node).condition, bound);
    return;
  }
  case hir_node_kind::hir_if: {
    const auto &iff = dynamic_cast<const hir_if &>(node);
    for (const auto &branch : iff.branches) {
      collect_bound_symbols(*branch.condition, bound);
      collect_bound_symbols(*branch.body, bound);
    }
    if (iff.else_body != nullptr) {
      collect_bound_symbols(*iff.else_body, bound);
    }
    return;
  }
  case hir_node_kind::hir_match: {
    const auto &match = dynamic_cast<const hir_match &>(node);
    bound.insert(match.subject_symbol);
    collect_bound_symbols(*match.subject, bound);
    for (const auto &arm : match.arms) {
      collect_bound_symbols(*arm.pattern, bound);
      if (arm.guard != nullptr) {
        collect_bound_symbols(*arm.guard, bound);
      }
      collect_bound_symbols(*arm.body, bound);
    }
    return;
  }
  case hir_node_kind::hir_call: {
    const auto &call = dynamic_cast<const hir_call &>(node);
    collect_bound_symbols(*call.callee, bound);
    for (const auto &arg : call.args) {
      collect_bound_symbols(*arg, bound);
    }
    return;
  }
  case hir_node_kind::hir_binary: {
    const auto &bin = dynamic_cast<const hir_binary &>(node);
    collect_bound_symbols(*bin.lhs, bound);
    if (bin.rhs != nullptr) {
      collect_bound_symbols(*bin.rhs, bound);
    }
    return;
  }
  case hir_node_kind::hir_unary: {
    collect_bound_symbols(*dynamic_cast<const hir_unary &>(node).operand,
                          bound);
    return;
  }
  case hir_node_kind::hir_cast: {
    collect_bound_symbols(*dynamic_cast<const hir_cast &>(node).operand, bound);
    return;
  }
  case hir_node_kind::hir_field: {
    collect_bound_symbols(*dynamic_cast<const hir_field &>(node).object, bound);
    return;
  }
  case hir_node_kind::hir_index: {
    const auto &idx = dynamic_cast<const hir_index &>(node);
    collect_bound_symbols(*idx.object, bound);
    collect_bound_symbols(*idx.index, bound);
    return;
  }
  case hir_node_kind::hir_tuple: {
    for (const auto &elem : dynamic_cast<const hir_tuple &>(node).elements) {
      collect_bound_symbols(*elem, bound);
    }
    return;
  }
  case hir_node_kind::hir_struct_init: {
    for (const auto &field :
         dynamic_cast<const hir_struct_init &>(node).fields) {
      collect_bound_symbols(*field.value, bound);
    }
    return;
  }
  case hir_node_kind::hir_array_init: {
    const auto &arr = dynamic_cast<const hir_array_init &>(node);
    for (const auto &elem : arr.elements) {
      collect_bound_symbols(*elem, bound);
    }
    if (arr.fill_value != nullptr) {
      collect_bound_symbols(*arr.fill_value, bound);
    }
    if (arr.fill_count != nullptr) {
      collect_bound_symbols(*arr.fill_count, bound);
    }
    return;
  }
  case hir_node_kind::hir_tuple_index: {
    collect_bound_symbols(*dynamic_cast<const hir_tuple_index &>(node).object,
                          bound);
    return;
  }
  case hir_node_kind::hir_variant_payload: {
    collect_bound_symbols(
        *dynamic_cast<const hir_variant_payload &>(node).object, bound);
    return;
  }
  case hir_node_kind::hir_variant_init: {
    for (const auto &arg : dynamic_cast<const hir_variant_init &>(node).args) {
      collect_bound_symbols(*arg, bound);
    }
    return;
  }
  case hir_node_kind::hir_host_call: {
    for (const auto &arg : dynamic_cast<const hir_host_call &>(node).args) {
      collect_bound_symbols(*arg, bound);
    }
    return;
  }
  case hir_node_kind::hir_stack_buffer:
    return; // a leaf: fixed size, no sub-expressions
  case hir_node_kind::hir_container_data: {
    collect_bound_symbols(
        *dynamic_cast<const hir_container_data &>(node).object, bound);
    return;
  }
  case hir_node_kind::hir_slice_from_raw_parts: {
    const auto &parts = dynamic_cast<const hir_slice_from_raw_parts &>(node);
    collect_bound_symbols(*parts.pointer, bound);
    collect_bound_symbols(*parts.len, bound);
    return;
  }
  case hir_node_kind::hir_container_len: {
    collect_bound_symbols(*dynamic_cast<const hir_container_len &>(node).object,
                          bound);
    return;
  }
  case hir_node_kind::hir_str_decode_scalar: {
    const auto &n = dynamic_cast<const hir_str_decode_scalar &>(node);
    collect_bound_symbols(*n.object, bound);
    collect_bound_symbols(*n.byte_offset, bound);
    return;
  }
  case hir_node_kind::hir_str_scalar_width: {
    const auto &n = dynamic_cast<const hir_str_scalar_width &>(node);
    collect_bound_symbols(*n.object, bound);
    collect_bound_symbols(*n.byte_offset, bound);
    return;
  }
  case hir_node_kind::hir_generator_next: {
    collect_bound_symbols(
        *dynamic_cast<const hir_generator_next &>(node).object, bound);
    return;
  }
  case hir_node_kind::hir_coroutine_cancel: {
    collect_bound_symbols(
        *dynamic_cast<const hir_coroutine_cancel &>(node).object, bound);
    return;
  }
  case hir_node_kind::hir_closure_drop: {
    collect_bound_symbols(*dynamic_cast<const hir_closure_drop &>(node).object,
                          bound);
    return;
  }
  case hir_node_kind::hir_or_pattern: {
    for (const auto &lets : dynamic_cast<const hir_or_pattern &>(node).binds) {
      for (const auto &let : lets.names) {
        collect_bound_symbols(*let, bound);
      }
      for (const auto &let : lets.taken) {
        collect_bound_symbols(*let, bound);
      }
    }
    return;
  }
  // A lambda is a separate scope compiled as its own function — see
  // `mark_tail_calls`'s doc comment on why its body is never descended
  // into. Its own captures/params contribute nothing to this function's
  // bound-symbol set.
  case hir_node_kind::hir_lambda:
  case hir_node_kind::hir_local_ref:
  case hir_node_kind::hir_global_ref:
  case hir_node_kind::hir_literal:
  case hir_node_kind::hir_coroutine_cancelled:
  case hir_node_kind::hir_break:
  case hir_node_kind::hir_wildcard_pattern:
  case hir_node_kind::hir_literal_pattern:
  case hir_node_kind::hir_tuple_pattern:
  case hir_node_kind::hir_struct_pattern:
  case hir_node_kind::hir_constructor_pattern:
  case hir_node_kind::hir_range_pattern:
  case hir_node_kind::hir_array_pattern:
  case hir_node_kind::hir_continue:
  case hir_node_kind::hir_function:
  case hir_node_kind::hir_module:
    return;
  }
}

[[nodiscard]] auto
is_eligible_tail_callee(const hir_expr &callee,
                        const std::unordered_set<symbol_id> &bound) -> bool {
  if (callee.kind != hir_node_kind::hir_local_ref) {
    // Not a bare name — an indirect/closure call (computed callee
    // expression, immediately-invoked lambda, etc.). Decision 2 excludes
    // every shape but a direct, statically-resolved call.
    return false;
  }
  const auto &ref = dynamic_cast<const hir_local_ref &>(callee);
  if (bound.contains(ref.symbol)) {
    // Bound as a parameter or `let` within this function — a local
    // variable (possibly holding a closure), never a direct function call.
    return false;
  }
  // Every other `hir_local_ref` in call position resolves to a real
  // module-level function by construction (mirrors `compile_call` in both
  // backends) — except an `intrinsic def` name, which never gets a
  // `musttail`/frame-reuse treatment (it has no HIR body/frame of its own
  // to reuse into).
  return !cinder::intrinsic_index_of(ref.name).has_value() &&
         !cinder::inline_intrinsic_of(ref.name).has_value();
}

auto mark_tail_block(hir_block &block,
                     const std::unordered_set<symbol_id> &bound) -> void;

auto mark_tail_expr(hir_expr &expr, const std::unordered_set<symbol_id> &bound)
    -> void {
  switch (expr.kind) {
  case hir_node_kind::hir_call: {
    auto &call = dynamic_cast<hir_call &>(expr);
    call.is_tail_call = is_eligible_tail_callee(*call.callee, bound);
    return;
  }
  case hir_node_kind::hir_if: {
    auto &iff = dynamic_cast<hir_if &>(expr);
    for (auto &branch : iff.branches) {
      mark_tail_block(*branch.body, bound);
    }
    if (iff.else_body != nullptr) {
      mark_tail_block(*iff.else_body, bound);
    }
    return;
  }
  case hir_node_kind::hir_match: {
    auto &match = dynamic_cast<hir_match &>(expr);
    for (auto &arm : match.arms) {
      mark_tail_block(*arm.body, bound);
    }
    return;
  }
  case hir_node_kind::hir_block: {
    mark_tail_block(dynamic_cast<hir_block &>(expr), bound);
    return;
  }
  default:
    // Every other expression shape either can't be a call (a literal, a
    // field access) or, if it does contain one, that call is an operand
    // feeding a larger expression — non-tail by Decision 2's own rule
    // ("only the outermost call of `f(g(x))` could be tail, and it is
    // not, since its result feeds another operation").
    return;
  }
}

auto mark_tail_block(hir_block &block,
                     const std::unordered_set<symbol_id> &bound) -> void {
  if (block.stmts.empty()) {
    return;
  }
  auto &last = *block.stmts.back();
  switch (last.kind) {
  case hir_node_kind::hir_return: {
    auto &ret = dynamic_cast<hir_return &>(last);
    if (ret.value != nullptr) {
      mark_tail_expr(*ret.value, bound);
    }
    return;
  }
  case hir_node_kind::hir_expr_stmt: {
    mark_tail_expr(*dynamic_cast<hir_expr_stmt &>(last).expr, bound);
    return;
  }
  case hir_node_kind::hir_if: {
    auto &iff = dynamic_cast<hir_if &>(last);
    for (auto &branch : iff.branches) {
      mark_tail_block(*branch.body, bound);
    }
    if (iff.else_body != nullptr) {
      mark_tail_block(*iff.else_body, bound);
    }
    return;
  }
  case hir_node_kind::hir_match: {
    auto &match = dynamic_cast<hir_match &>(last);
    for (auto &arm : match.arms) {
      mark_tail_block(*arm.body, bound);
    }
    return;
  }
  case hir_node_kind::hir_block: {
    mark_tail_block(dynamic_cast<hir_block &>(last), bound);
    return;
  }
  default:
    // A `let`, `var`, assignment, loop, `break`/`continue`, contract
    // check, or bare non-tail statement as the last line of a block puts
    // nothing in tail position.
    return;
  }
}

/// Whether `node` holds a `uninit` buffer in its own frame — lambda bodies
/// are frames of their own and are not searched.
[[nodiscard]] auto owns_stack_buffer(hir_node &node) -> bool {
  if (node.kind == hir_node_kind::hir_stack_buffer) {
    return true;
  }
  if (node.kind == hir_node_kind::hir_lambda) {
    return false;
  }
  auto found = false;
  for_each_child(node, [&](auto &slot) -> void {
    found = found || owns_stack_buffer(*slot);
  });
  return found;
}

/// Whether `place` is storage in this frame: a local, or a field, element
/// or payload of one — not something reached through a pointer.
[[nodiscard]] auto is_frame_place(const hir_expr &place) -> bool {
  switch (place.kind) {
  case hir_node_kind::hir_local_ref:
    return true;
  case hir_node_kind::hir_field:
    return is_frame_place(*dynamic_cast<const hir_field &>(place).object);
  case hir_node_kind::hir_tuple_index:
    return is_frame_place(*dynamic_cast<const hir_tuple_index &>(place).object);
  case hir_node_kind::hir_variant_payload:
    return is_frame_place(
        *dynamic_cast<const hir_variant_payload &>(place).object);
  default:
    return false;
  }
}

/// Whether `operand`, borrowed, is storage in this frame. A local or a part
/// of one is (`is_frame_place`); so is any value that is not a place at all
/// — `&xs[0..n]`, `&f()` — since borrowing it first stores it in a register
/// of this frame. Only a place reached through a pointer (`&*p`, `&p.f`
/// where `p` is a reference) lives elsewhere.
[[nodiscard]] auto borrow_is_in_frame(const hir_expr &operand) -> bool {
  if (is_frame_place(operand)) {
    return true;
  }
  if (operand.kind == hir_node_kind::hir_unary) {
    return dynamic_cast<const hir_unary &>(operand).op != ast::unary_op::deref;
  }
  if (operand.kind == hir_node_kind::hir_field) {
    const auto &field = dynamic_cast<const hir_field &>(operand);
    return field.object == nullptr || borrow_is_in_frame(*field.object);
  }
  return true;
}

/// Whether the body borrows storage in its own frame (`&x`, `&x.f`, a
/// borrowed temporary such as `&xs[0..n]`, or a receiver lent implicitly,
/// which lowering spells the same way). Same hazard as
/// `owns_stack_buffer`: a callee may hold that address, and a tail call
/// would reuse the frame it points into.
[[nodiscard]] auto borrows_a_local(hir_node &node) -> bool {
  if (node.kind == hir_node_kind::hir_lambda) {
    return false;
  }
  if (node.kind == hir_node_kind::hir_unary) {
    const auto &unary = dynamic_cast<const hir_unary &>(node);
    if ((unary.op == ast::unary_op::addr_of ||
         unary.op == ast::unary_op::addr_of_mut) &&
        unary.operand != nullptr && borrow_is_in_frame(*unary.operand)) {
      return true;
    }
  }
  auto found = false;
  for_each_child(node, [&](auto &slot) -> void {
    found = found || borrows_a_local(*slot);
  });
  return found;
}

} // namespace

auto mark_tail_calls(hir_function &fn) -> void {
  if (fn.is_coroutine()) {
    // This body doubles as the generator step function's body — excluded
    // outright (Decision 2 / Future extensions item 4).
    return;
  }
  if (borrows_a_local(*fn.body)) {
    // A callee handed `&local` would read a frame the tail call reused.
    return;
  }
  if (owns_stack_buffer(*fn.body)) {
    // A tail call reuses this frame, and this frame holds an `uninit`
    // buffer the callee may have been handed a pointer into (`&buf`,
    // `buf.as_mut_ptr()`, a slice of it). Reusing the frame would free that
    // storage mid-call — and on LLVM, `musttail` with a callee that can
    // reach the caller's allocas is undefined behavior. The buffer must
    // outlive the call, so no call here is a tail call.
    return;
  }

  auto bound = std::unordered_set<symbol_id>{};
  for (const auto &param : fn.params) {
    bound.insert(param.symbol);
  }
  collect_bound_symbols(*fn.body, bound);

  mark_tail_block(*fn.body, bound);
}

} // namespace cinder::hir
