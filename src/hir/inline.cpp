#include "src/hir/inline.h"

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/hir/tail_calls.h"
#include "src/hir/traversal.h"
#include "src/intrinsics.h"
#include "src/runtime/value_layout.h"

namespace cinder::hir {

namespace {

using semantic::type_kind;
using semantic::type_table;

/// Largest callee body, in HIR nodes, worth copying into a caller. `list`'s
/// `at`/`set_at`/`push` sit well under it; anything doing real work is well
/// over it, and pays for its call frame many times over anyway.
constexpr size_t k_max_callee_nodes = 64;
/// How many levels of calls-within-inlined-copies are expanded.
constexpr size_t k_max_depth = 3;
/// A caller this large stops growing: past it, more copies cost more in
/// code size than they save in frames.
constexpr size_t k_max_caller_nodes = 4000;

[[nodiscard]] auto count_nodes(hir_node &node) -> size_t {
  auto count = size_t{0};
  walk(node, [&](hir_node &) -> void { ++count; });
  return count;
}

/// Every symbol a binding site under `node` introduces: `let`, `let else`,
/// `match`/`while let` subjects, and lambda parameters.
auto collect_binders(hir_node &node, std::unordered_set<symbol_id> &out)
    -> void {
  walk(node, [&](hir_node &n) -> void {
    switch (n.kind) {
    case hir_node_kind::hir_let:
      out.insert(dynamic_cast<hir_let &>(n).symbol);
      return;
    case hir_node_kind::hir_let_else:
      out.insert(dynamic_cast<hir_let_else &>(n).subject_symbol);
      return;
    case hir_node_kind::hir_match:
      out.insert(dynamic_cast<hir_match &>(n).subject_symbol);
      return;
    case hir_node_kind::hir_while_let:
      out.insert(dynamic_cast<hir_while_let &>(n).subject_symbol);
      return;
    case hir_node_kind::hir_lambda:
      for (const auto &param : dynamic_cast<hir_lambda &>(n).params) {
        out.insert(param.symbol);
      }
      return;
    default:
      return;
    }
  });
}

/// The largest symbol id `fn` mentions anywhere, bound or referenced.
[[nodiscard]] auto max_symbol(hir_function &fn) -> symbol_id {
  auto top = symbol_id{0};
  const auto note = [&](symbol_id s) -> void {
    if (s != k_invalid_symbol_id) {
      top = std::max(top, s);
    }
  };
  for (const auto &param : fn.params) {
    note(param.symbol);
  }
  auto binders = std::unordered_set<symbol_id>{};
  collect_binders(*fn.body, binders);
  for (const auto s : binders) {
    note(s);
  }
  walk(*fn.body, [&](hir_node &n) -> void {
    if (n.kind == hir_node_kind::hir_local_ref) {
      note(dynamic_cast<hir_local_ref &>(n).symbol);
    } else if (n.kind == hir_node_kind::hir_lambda) {
      const auto &lambda = dynamic_cast<hir_lambda &>(n);
      if (lambda.captures.has_value()) {
        for (const auto &capture : *lambda.captures) {
          note(capture.symbol);
        }
      }
    }
  });
  return top;
}

// --------------------------------------------------------------------------
//  Cloning
// --------------------------------------------------------------------------

/// How a clone renames symbols. With `next` null the clone is exact; with it
/// set, every distinct symbol is mapped, on first sight, to `*next` (which
/// then advances) — so references inside the copy stay consistent with each
/// other and collide with nothing already in the caller.
struct symbol_renamer {
  symbol_id *next = nullptr;
  std::unordered_map<symbol_id, symbol_id> renamed;

  [[nodiscard]] auto operator()(symbol_id s) -> symbol_id {
    if (next == nullptr || s == k_invalid_symbol_id) {
      return s;
    }
    const auto [it, inserted] = renamed.try_emplace(s, *next);
    if (inserted) {
      ++*next;
    }
    return it->second;
  }
};

[[nodiscard]] auto clone_node(const hir_node &node, symbol_renamer &rename)
    -> ptr<hir_node>;

template <typename T>
[[nodiscard]] auto clone_as(const T &node, symbol_renamer &rename) -> ptr<T> {
  auto copy = clone_node(node, rename);
  return ptr<T>(dynamic_cast<T *>(copy.release()));
}

template <typename T>
[[nodiscard]] auto clone_opt(const ptr<T> &node, symbol_renamer &rename)
    -> ptr<T> {
  return node == nullptr ? nullptr : clone_as(*node, rename);
}

template <typename T>
[[nodiscard]] auto clone_all(const ptr_vec<T> &nodes, symbol_renamer &rename)
    -> ptr_vec<T> {
  auto out = ptr_vec<T>{};
  out.reserve(nodes.size());
  for (const auto &node : nodes) {
    out.push_back(clone_as(*node, rename));
  }
  return out;
}

[[nodiscard]] auto clone_params(const std::vector<hir_param> &params,
                                symbol_renamer &rename)
    -> std::vector<hir_param> {
  auto out = std::vector<hir_param>{};
  out.reserve(params.size());
  for (const auto &param : params) {
    out.push_back(hir_param{.symbol = rename(param.symbol),
                            .name = param.name,
                            .type = param.type});
  }
  return out;
}

/// Copies a pattern's own `subject_type` onto its clone — every pattern
/// kind carries one, set by lowering only where a backend cannot derive it.
template <typename T>
[[nodiscard]] auto with_subject(ptr<T> pattern, const hir_pattern &from)
    -> ptr<hir_node> {
  pattern->subject_type = from.subject_type;
  return pattern;
}

auto clone_node(const hir_node &node, symbol_renamer &rename) -> ptr<hir_node> {
  const auto span = node.span;
  const auto type = node.type;
  switch (node.kind) {
  case hir_node_kind::hir_literal: {
    const auto &n = dynamic_cast<const hir_literal &>(node);
    auto copy = hir::make<hir_literal>(span, type, n.lit_kind, n.value);
    copy->question = n.question;
    return copy;
  }
  case hir_node_kind::hir_local_ref: {
    const auto &n = dynamic_cast<const hir_local_ref &>(node);
    return hir::make<hir_local_ref>(span, type, rename(n.symbol), n.name,
                                    n.owner_module);
  }
  case hir_node_kind::hir_global_ref: {
    const auto &n = dynamic_cast<const hir_global_ref &>(node);
    return hir::make<hir_global_ref>(span, type, n.name, n.owner_module);
  }
  case hir_node_kind::hir_binary: {
    const auto &n = dynamic_cast<const hir_binary &>(node);
    return hir::make<hir_binary>(span, type, n.op, clone_as(*n.lhs, rename),
                                 n.rhs != nullptr ? clone_as(*n.rhs, rename)
                                                  : nullptr);
  }
  case hir_node_kind::hir_unary: {
    const auto &n = dynamic_cast<const hir_unary &>(node);
    return hir::make<hir_unary>(span, type, n.op, clone_as(*n.operand, rename));
  }
  case hir_node_kind::hir_call: {
    const auto &n = dynamic_cast<const hir_call &>(node);
    auto copy = hir::make<hir_call>(span, type, clone_as(*n.callee, rename),
                                    clone_all(n.args, rename));
    copy->is_tail_call = n.is_tail_call;
    copy->is_drop = n.is_drop;
    copy->lent_args = n.lent_args;
    copy->target = n.target;
    copy->target_signature = n.target_signature;
    copy->self_receiver = n.self_receiver;
    return copy;
  }
  case hir_node_kind::hir_field: {
    const auto &n = dynamic_cast<const hir_field &>(node);
    return hir::make<hir_field>(span, type, clone_as(*n.object, rename),
                                n.field_name);
  }
  case hir_node_kind::hir_index: {
    const auto &n = dynamic_cast<const hir_index &>(node);
    auto copy = hir::make<hir_index>(span, type, clone_as(*n.object, rename),
                                     clone_as(*n.index, rename));
    copy->by_range_value = n.by_range_value;
    return copy;
  }
  case hir_node_kind::hir_tuple: {
    const auto &n = dynamic_cast<const hir_tuple &>(node);
    return hir::make<hir_tuple>(span, type, clone_all(n.elements, rename));
  }
  case hir_node_kind::hir_struct_init: {
    const auto &n = dynamic_cast<const hir_struct_init &>(node);
    auto fields = std::vector<hir_struct_init_field>{};
    fields.reserve(n.fields.size());
    for (const auto &field : n.fields) {
      fields.push_back(hir_struct_init_field{
          .name = field.name, .value = clone_as(*field.value, rename)});
    }
    return hir::make<hir_struct_init>(span, type, std::move(fields));
  }
  case hir_node_kind::hir_array_init: {
    const auto &n = dynamic_cast<const hir_array_init &>(node);
    return hir::make<hir_array_init>(span, type, clone_all(n.elements, rename),
                                     clone_opt(n.fill_value, rename),
                                     clone_opt(n.fill_count, rename));
  }
  case hir_node_kind::hir_cast: {
    const auto &n = dynamic_cast<const hir_cast &>(node);
    return hir::make<hir_cast>(span, type, clone_as(*n.operand, rename));
  }
  case hir_node_kind::hir_block: {
    const auto &n = dynamic_cast<const hir_block &>(node);
    return hir::make<hir_block>(span, type, clone_all(n.stmts, rename));
  }
  case hir_node_kind::hir_if: {
    const auto &n = dynamic_cast<const hir_if &>(node);
    auto branches = std::vector<hir_if_branch>{};
    branches.reserve(n.branches.size());
    for (const auto &branch : n.branches) {
      branches.push_back(
          hir_if_branch{.condition = clone_as(*branch.condition, rename),
                        .body = clone_as(*branch.body, rename)});
    }
    return hir::make<hir_if>(span, type, std::move(branches),
                             clone_opt(n.else_body, rename));
  }
  case hir_node_kind::hir_match: {
    const auto &n = dynamic_cast<const hir_match &>(node);
    auto subject = clone_as(*n.subject, rename);
    const auto subject_symbol = rename(n.subject_symbol);
    auto arms = std::vector<hir_match_arm>{};
    arms.reserve(n.arms.size());
    for (const auto &arm : n.arms) {
      arms.push_back(hir_match_arm{.pattern = clone_as(*arm.pattern, rename),
                                   .guard = clone_opt(arm.guard, rename),
                                   .body = clone_as(*arm.body, rename)});
    }
    return hir::make<hir_match>(span, type, std::move(subject), subject_symbol,
                                std::move(arms));
  }
  case hir_node_kind::hir_lambda: {
    const auto &n = dynamic_cast<const hir_lambda &>(node);
    auto params = clone_params(n.params, rename);
    auto captures = std::optional<std::vector<hir_capture>>{};
    if (n.captures.has_value()) {
      captures.emplace();
      for (const auto &capture : *n.captures) {
        captures->push_back(hir_capture{.symbol = rename(capture.symbol),
                                        .mode = capture.mode});
      }
    }
    auto copy =
        hir::make<hir_lambda>(span, type, std::move(params), n.return_type,
                              clone_as(*n.body, rename), std::move(captures));
    copy->drop_glue = clone_opt(n.drop_glue, rename);
    copy->written = n.written;
    return copy;
  }
  case hir_node_kind::hir_tuple_index: {
    const auto &n = dynamic_cast<const hir_tuple_index &>(node);
    return hir::make<hir_tuple_index>(span, type, clone_as(*n.object, rename),
                                      n.index);
  }
  case hir_node_kind::hir_variant_payload: {
    const auto &n = dynamic_cast<const hir_variant_payload &>(node);
    return hir::make<hir_variant_payload>(
        span, type, clone_as(*n.object, rename), n.variant_name, n.index);
  }
  case hir_node_kind::hir_variant_init: {
    const auto &n = dynamic_cast<const hir_variant_init &>(node);
    return hir::make<hir_variant_init>(span, type, n.variant_name,
                                       clone_all(n.args, rename));
  }
  case hir_node_kind::hir_host_call: {
    const auto &n = dynamic_cast<const hir_host_call &>(node);
    return hir::make<hir_host_call>(span, type, n.operation, n.subject,
                                    clone_all(n.args, rename));
  }
  case hir_node_kind::hir_stack_buffer: {
    return hir::make<hir_stack_buffer>(span, type);
  }
  case hir_node_kind::hir_container_data: {
    const auto &n = dynamic_cast<const hir_container_data &>(node);
    auto out =
        hir::make<hir_container_data>(span, type, clone_as(*n.object, rename));
    out->takes_elements = n.takes_elements;
    return out;
  }
  case hir_node_kind::hir_slice_from_raw_parts: {
    const auto &n = dynamic_cast<const hir_slice_from_raw_parts &>(node);
    return hir::make<hir_slice_from_raw_parts>(
        span, type, clone_as(*n.pointer, rename), clone_as(*n.len, rename));
  }
  case hir_node_kind::hir_container_len: {
    const auto &n = dynamic_cast<const hir_container_len &>(node);
    return hir::make<hir_container_len>(span, type,
                                        clone_as(*n.object, rename));
  }
  case hir_node_kind::hir_generator_next: {
    const auto &n = dynamic_cast<const hir_generator_next &>(node);
    return hir::make<hir_generator_next>(
        span, type, clone_as(*n.object, rename), n.awaiting, n.borrows);
  }
  case hir_node_kind::hir_coroutine_cancel: {
    const auto &n = dynamic_cast<const hir_coroutine_cancel &>(node);
    return hir::make<hir_coroutine_cancel>(span, type,
                                           clone_as(*n.object, rename));
  }
  case hir_node_kind::hir_closure_drop: {
    const auto &n = dynamic_cast<const hir_closure_drop &>(node);
    return hir::make<hir_closure_drop>(span, type, clone_as(*n.object, rename));
  }
  case hir_node_kind::hir_coroutine_cancelled:
    return hir::make<hir_coroutine_cancelled>(span, type);
  case hir_node_kind::hir_str_decode_scalar: {
    const auto &n = dynamic_cast<const hir_str_decode_scalar &>(node);
    return hir::make<hir_str_decode_scalar>(span, type,
                                            clone_as(*n.object, rename),
                                            clone_as(*n.byte_offset, rename));
  }
  case hir_node_kind::hir_str_scalar_width: {
    const auto &n = dynamic_cast<const hir_str_scalar_width &>(node);
    return hir::make<hir_str_scalar_width>(span, type,
                                           clone_as(*n.object, rename),
                                           clone_as(*n.byte_offset, rename));
  }
  case hir_node_kind::hir_wildcard_pattern:
    return with_subject(hir::make<hir_wildcard_pattern>(span),
                        dynamic_cast<const hir_pattern &>(node));
  case hir_node_kind::hir_literal_pattern: {
    const auto &n = dynamic_cast<const hir_literal_pattern &>(node);
    return with_subject(
        hir::make<hir_literal_pattern>(span, n.lit_kind, n.value), n);
  }
  case hir_node_kind::hir_or_pattern: {
    const auto &n = dynamic_cast<const hir_or_pattern &>(node);
    auto binds = std::vector<hir_alternative_binds>{};
    for (const auto &lets : n.binds) {
      binds.push_back(
          hir_alternative_binds{.names = clone_all(lets.names, rename),
                                .taken = clone_all(lets.taken, rename)});
    }
    return with_subject(
        hir::make<hir_or_pattern>(span, clone_all(n.alternatives, rename),
                                  std::move(binds)),
        n);
  }
  case hir_node_kind::hir_tuple_pattern: {
    const auto &n = dynamic_cast<const hir_tuple_pattern &>(node);
    return with_subject(
        hir::make<hir_tuple_pattern>(span, clone_all(n.elements, rename)), n);
  }
  case hir_node_kind::hir_array_pattern: {
    const auto &n = dynamic_cast<const hir_array_pattern &>(node);
    auto sequence =
        hir::make<hir_array_pattern>(span, clone_all(n.elements, rename));
    sequence->tests_length = n.tests_length;
    return with_subject(std::move(sequence), n);
  }
  case hir_node_kind::hir_struct_pattern: {
    const auto &n = dynamic_cast<const hir_struct_pattern &>(node);
    auto fields = std::vector<hir_struct_pattern_field>{};
    fields.reserve(n.fields.size());
    for (const auto &field : n.fields) {
      fields.push_back(hir_struct_pattern_field{
          .name = field.name, .pattern = clone_as(*field.pattern, rename)});
    }
    return with_subject(hir::make<hir_struct_pattern>(span, std::move(fields)),
                        n);
  }
  case hir_node_kind::hir_constructor_pattern: {
    const auto &n = dynamic_cast<const hir_constructor_pattern &>(node);
    return with_subject(hir::make<hir_constructor_pattern>(
                            span, n.variant_name, clone_all(n.args, rename)),
                        n);
  }
  case hir_node_kind::hir_range_pattern: {
    const auto &n = dynamic_cast<const hir_range_pattern &>(node);
    return with_subject(
        hir::make<hir_range_pattern>(span, clone_opt(n.start, rename),
                                     clone_opt(n.end, rename), n.inclusive),
        n);
  }
  case hir_node_kind::hir_let: {
    const auto &n = dynamic_cast<const hir_let &>(node);
    auto initializer =
        n.initializer != nullptr ? clone_as(*n.initializer, rename) : nullptr;
    auto cloned = hir::make<hir_let>(span, rename(n.symbol), n.name,
                                     std::move(initializer), n.is_mut);
    cloned->declared_type = n.declared_type;
    cloned->how = n.how;
    return cloned;
  }
  case hir_node_kind::hir_let_else: {
    const auto &n = dynamic_cast<const hir_let_else &>(node);
    auto initializer = clone_as(*n.initializer, rename);
    const auto subject_symbol = rename(n.subject_symbol);
    return hir::make<hir_let_else>(span, subject_symbol, std::move(initializer),
                                   clone_as(*n.pattern, rename),
                                   clone_opt(n.else_body, rename));
  }
  case hir_node_kind::hir_assign: {
    const auto &n = dynamic_cast<const hir_assign &>(node);
    return hir::make<hir_assign>(span, n.op, clone_as(*n.target, rename),
                                 clone_as(*n.value, rename));
  }
  case hir_node_kind::hir_expr_stmt: {
    const auto &n = dynamic_cast<const hir_expr_stmt &>(node);
    return hir::make<hir_expr_stmt>(span, clone_as(*n.expr, rename));
  }
  case hir_node_kind::hir_return: {
    const auto &n = dynamic_cast<const hir_return &>(node);
    return hir::make<hir_return>(span, clone_opt(n.value, rename));
  }
  case hir_node_kind::hir_yield: {
    const auto &n = dynamic_cast<const hir_yield &>(node);
    return hir::make<hir_yield>(span, clone_opt(n.value, rename), n.awaits,
                                n.awaits_all);
  }
  case hir_node_kind::hir_while: {
    const auto &n = dynamic_cast<const hir_while &>(node);
    return hir::make<hir_while>(span, clone_as(*n.condition, rename),
                                clone_as(*n.body, rename),
                                clone_opt(n.step, rename));
  }
  case hir_node_kind::hir_while_let: {
    const auto &n = dynamic_cast<const hir_while_let &>(node);
    auto subject = clone_as(*n.subject, rename);
    const auto subject_symbol = rename(n.subject_symbol);
    return hir::make<hir_while_let>(span, std::move(subject), subject_symbol,
                                    clone_as(*n.pattern, rename),
                                    clone_as(*n.body, rename));
  }
  case hir_node_kind::hir_break:
    return hir::make<hir_break>(span);
  case hir_node_kind::hir_continue:
    return hir::make<hir_continue>(span);
  case hir_node_kind::hir_contract_check: {
    const auto &n = dynamic_cast<const hir_contract_check &>(node);
    return hir::make<hir_contract_check>(span, clone_as(*n.condition, rename),
                                         n.kind, n.message);
  }
  case hir_node_kind::hir_function:
  case hir_node_kind::hir_module:
    break;
  }
  // A function or module never appears inside a body.
  return nullptr;
}

// --------------------------------------------------------------------------
//  Turning a body's `return`s into a block value
// --------------------------------------------------------------------------

[[nodiscard]] auto contains_return(hir_node &node) -> bool {
  auto found = false;
  walk(node, [&](hir_node &n) -> void {
    found = found || n.kind == hir_node_kind::hir_return;
  });
  return found;
}

/// The `if` a statement is, whether it sits in the block bare or wrapped in
/// a `hir_expr_stmt` — lowering produces both.
[[nodiscard]] auto as_if(hir_node &node) -> hir_if * {
  if (node.kind == hir_node_kind::hir_if) {
    return &dynamic_cast<hir_if &>(node);
  }
  if (node.kind == hir_node_kind::hir_expr_stmt) {
    auto &expr = *dynamic_cast<hir_expr_stmt &>(node).expr;
    if (expr.kind == hir_node_kind::hir_if) {
      return &dynamic_cast<hir_if &>(expr);
    }
  }
  return nullptr;
}

[[nodiscard]] auto always_returns(const hir_block &block) -> bool;

/// Whether control can never fall out the bottom of `node` — every path
/// through it ends in a `return`.
[[nodiscard]] auto always_returns(hir_node &node) -> bool {
  if (node.kind == hir_node_kind::hir_return) {
    return true;
  }
  if (node.kind == hir_node_kind::hir_block) {
    return always_returns(dynamic_cast<const hir_block &>(node));
  }
  const auto *iff = as_if(node);
  if (iff == nullptr || iff->else_body == nullptr ||
      !always_returns(*iff->else_body)) {
    return false;
  }
  return std::ranges::all_of(iff->branches,
                             [](const hir_if_branch &branch) -> bool {
                               return always_returns(*branch.body);
                             });
}

auto always_returns(const hir_block &block) -> bool {
  return !block.stmts.empty() && always_returns(*block.stmts.back());
}

[[nodiscard]] auto unit_value(source_span span, type_id unit) -> ptr<hir_expr> {
  return hir::make<hir_literal>(span, unit, token_kind::kw_unit, "");
}

/// Rewrites a function body's statements so that, run as a *block*, they
/// produce what the function would have returned — `return x` becomes the
/// tail value `x`. `nullopt` when that isn't possible without duplicating
/// code, in which case the function is simply not inlined.
///
/// The one non-trivial shape is an `if` whose every branch returns: the
/// statements after it can only run when no branch was taken, so they move
/// into its `else`, and the whole `if` becomes the block's value. That is
/// the guard clause — `if i >= self.len: panic(...)` needs nothing, but
/// `if i >= self.len: return @none` followed by `return @some(...)` becomes
/// `if i >= self.len { @none } else { @some(...) }`.
[[nodiscard]] auto to_block_value(ptr_vec<hir_node> stmts, type_id result,
                                  const type_table &types)
    -> std::optional<ptr_vec<hir_node>> {
  auto out = ptr_vec<hir_node>{};
  for (size_t i = 0; i < stmts.size(); ++i) {
    auto &stmt = stmts[i];
    if (stmt->kind == hir_node_kind::hir_return) {
      auto &ret = dynamic_cast<hir_return &>(*stmt);
      // The value may leave the function itself, as `return @some(o? + 1)`
      // does.
      if (ret.value != nullptr && contains_return(*ret.value)) {
        return std::nullopt;
      }
      auto value = ret.value != nullptr ? std::move(ret.value)
                                        : unit_value(ret.span, result);
      out.push_back(hir::make<hir_expr_stmt>(ret.span, std::move(value)));
      // Anything after an unconditional `return` is unreachable.
      return out;
    }
    if (!contains_return(*stmt)) {
      out.push_back(std::move(stmt));
      continue;
    }
    auto *iff = as_if(*stmt);
    if (iff == nullptr ||
        !std::ranges::all_of(iff->branches,
                             [](const hir_if_branch &branch) -> bool {
                               return always_returns(*branch.body) &&
                                      (branch.condition == nullptr ||
                                       !contains_return(*branch.condition));
                             })) {
      return std::nullopt;
    }
    auto else_stmts = ptr_vec<hir_node>{};
    auto else_span = iff->span;
    auto rest_is_dead = false;
    if (iff->else_body != nullptr) {
      else_span = iff->else_body->span;
      rest_is_dead = always_returns(*iff->else_body);
      else_stmts = std::move(iff->else_body->stmts);
    }
    if (!rest_is_dead) {
      for (size_t j = i + 1; j < stmts.size(); ++j) {
        else_stmts.push_back(std::move(stmts[j]));
      }
    }
    auto branches = std::vector<hir_if_branch>{};
    branches.reserve(iff->branches.size());
    for (auto &branch : iff->branches) {
      auto body = to_block_value(std::move(branch.body->stmts), result, types);
      if (!body.has_value()) {
        return std::nullopt;
      }
      branches.push_back(
          hir_if_branch{.condition = std::move(branch.condition),
                        .body = hir::make<hir_block>(branch.body->span, result,
                                                     std::move(*body))});
    }
    auto else_body = to_block_value(std::move(else_stmts), result, types);
    if (!else_body.has_value()) {
      return std::nullopt;
    }
    const auto span = iff->span;
    out.push_back(hir::make<hir_expr_stmt>(
        span, hir::make<hir_if>(span, result, std::move(branches),
                                hir::make<hir_block>(else_span, result,
                                                     std::move(*else_body)))));
    return out;
  }
  // Control falls out the bottom: the tail expression, if any, is the value.
  const auto *last =
      out.empty() || out.back()->kind != hir_node_kind::hir_expr_stmt
          ? nullptr
          : dynamic_cast<const hir_expr_stmt *>(out.back().get());
  const auto tail_matches = last != nullptr && last->expr->type == result;
  if (types.is_unit(result)) {
    if (!tail_matches) {
      const auto span = out.empty() ? source_span{} : out.back()->span;
      out.push_back(hir::make<hir_expr_stmt>(span, unit_value(span, result)));
    }
    return out;
  }
  if (!tail_matches) {
    return std::nullopt;
  }
  return out;
}

/// The value expression a statement list ends in: the operand of a trailing
/// `return`, or a trailing expression statement of the function's result
/// type. Null when the list ends in anything else.
[[nodiscard]] auto tail_value_of(hir_node &stmt, type_id result)
    -> ptr<hir_expr> * {
  if (stmt.kind == hir_node_kind::hir_return) {
    auto &ret = dynamic_cast<hir_return &>(stmt);
    return ret.value != nullptr ? &ret.value : nullptr;
  }
  if (stmt.kind == hir_node_kind::hir_expr_stmt) {
    auto &expr_stmt = dynamic_cast<hir_expr_stmt &>(stmt);
    return expr_stmt.expr->type == result ? &expr_stmt.expr : nullptr;
  }
  return nullptr;
}

/// Whether `push_returns` can rewrite `stmts`: every path ends in a value of
/// the result type, so each can become an explicit `return`.
[[nodiscard]] auto returns_pushable(const ptr_vec<hir_node> &stmts,
                                    type_id result) -> bool {
  if (stmts.empty()) {
    return false;
  }
  const auto *slot = tail_value_of(*stmts.back(), result);
  if (slot == nullptr) {
    return false;
  }
  const auto &expr = **slot;
  switch (expr.kind) {
  case hir_node_kind::hir_block:
    return returns_pushable(dynamic_cast<const hir_block &>(expr).stmts,
                            result);
  case hir_node_kind::hir_if: {
    const auto &iff = dynamic_cast<const hir_if &>(expr);
    return iff.else_body != nullptr &&
           returns_pushable(iff.else_body->stmts, result) &&
           std::ranges::all_of(
               iff.branches, [&](const hir_if_branch &branch) -> bool {
                 return returns_pushable(branch.body->stmts, result);
               });
  }
  default:
    return true;
  }
}

/// Rewrites the value-position tail of `stmts` into statement form: a block
/// is spliced in, an `if`/`match` becomes a statement whose every branch
/// ends in `return`. Inlining leaves a callee's body as `return { ... }`;
/// without this its final call sits inside a value, where neither backend
/// emits a tail call, and mutual recursion through inlined callees grows the
/// stack. Call only when `returns_pushable` holds.
auto push_returns(ptr_vec<hir_node> &stmts, type_id result) -> void {
  while (true) {
    auto *slot = tail_value_of(*stmts.back(), result);
    const auto was_return = stmts.back()->kind == hir_node_kind::hir_return;
    const auto span = stmts.back()->span;
    auto value = std::move(*slot);
    if (value->kind == hir_node_kind::hir_block) {
      auto inner = std::move(dynamic_cast<hir_block &>(*value).stmts);
      stmts.pop_back();
      for (auto &stmt : inner) {
        stmts.push_back(std::move(stmt));
      }
      continue;
    }
    if (value->kind == hir_node_kind::hir_if) {
      auto &iff = dynamic_cast<hir_if &>(*value);
      for (auto &branch : iff.branches) {
        push_returns(branch.body->stmts, result);
      }
      push_returns(iff.else_body->stmts, result);
      stmts.back() = ptr<hir_node>(value.release());
      return;
    }
    if (!was_return) {
      stmts.back() = hir::make<hir_return>(span, std::move(value));
    } else {
      *slot = std::move(value);
    }
    return;
  }
}

// --------------------------------------------------------------------------
//  Callees
// --------------------------------------------------------------------------

/// An inlinable function's body, prepared once: `return`s already turned
/// into a block value, bare-name references to other functions already
/// qualified with this function's module, tail-call marks cleared. Every
/// call site copies it with fresh symbols.
struct inline_template {
  const hir_function *fn = nullptr;
  std::vector<hir_param> params;
  ptr_vec<hir_node> stmts;
  /// Every symbol the body binds, parameters included — what, in a copy,
  /// becomes a local of the caller.
  std::unordered_set<symbol_id> bound;
};

[[nodiscard]] auto disqualifying_node(const hir_node &node) -> bool {
  switch (node.kind) {
  case hir_node_kind::hir_lambda:
  case hir_node_kind::hir_yield:
  case hir_node_kind::hir_contract_check:
  case hir_node_kind::hir_stack_buffer:
    return true;
  default:
    return false;
  }
}

[[nodiscard]] auto
build_template(hir_function &fn, const std::string &module_name,
               const type_table &types, runtime::value_layouts &layouts)
    -> std::optional<inline_template> {
  if (fn.is_coroutine() || fn.body == nullptr ||
      count_nodes(*fn.body) > k_max_callee_nodes) {
    return std::nullopt;
  }
  auto params = std::unordered_set<symbol_id>{};
  for (const auto &param : fn.params) {
    params.insert(param.symbol);
  }
  // A type with no layout is never lowered as a value.
  const auto too_large = [&](type_id type) -> bool {
    return type != k_unknown_type &&
           layouts.size_of(type).value_or(0) > k_max_inlined_value_bytes;
  };
  auto eligible =
      std::ranges::none_of(fn.params, [&](const hir_param &param) -> bool {
        return too_large(param.type);
      });
  walk(*fn.body, [&](hir_node &n) -> void {
    if (disqualifying_node(n) || too_large(n.type)) {
      eligible = false;
    } else if (n.kind == hir_node_kind::hir_assign) {
      // A parameter the callee reassigns may be passed by reference
      // (`mut self` on a scalar); a copy bound with `let` would silently
      // stop writing back.
      const auto &target = *dynamic_cast<hir_assign &>(n).target;
      if (target.kind == hir_node_kind::hir_local_ref &&
          params.contains(dynamic_cast<const hir_local_ref &>(target).symbol)) {
        eligible = false;
      }
    }
  });
  if (!eligible) {
    return std::nullopt;
  }

  auto bound = params;
  collect_binders(*fn.body, bound);

  auto exact = symbol_renamer{};
  auto body = clone_all(fn.body->stmts, exact);
  for (auto &stmt : body) {
    walk(*stmt, [&](hir_node &n) -> void {
      if (n.kind == hir_node_kind::hir_local_ref) {
        auto &ref = dynamic_cast<hir_local_ref &>(n);
        if (!bound.contains(ref.symbol) && !ref.owner_module.has_value()) {
          ref.owner_module = module_name;
        }
      } else if (n.kind == hir_node_kind::hir_call) {
        dynamic_cast<hir_call &>(n).is_tail_call = false;
      }
    });
  }
  auto stmts = to_block_value(std::move(body), fn.return_type, types);
  if (!stmts.has_value()) {
    return std::nullopt;
  }
  return inline_template{.fn = &fn,
                         .params = fn.params,
                         .stmts = std::move(*stmts),
                         .bound = std::move(bound)};
}

/// Whether binding an argument of type `arg` with `let` reproduces passing
/// it to a parameter of type `param`: only when the types are the same. An
/// aggregate is its own bytes (spec/value-semantics.md), so a value and a
/// reference to it are different things to bind.
[[nodiscard]] auto same_representation(type_id arg, type_id param) -> bool {
  return arg == param;
}

// --------------------------------------------------------------------------
//  Callers
// --------------------------------------------------------------------------

using template_table =
    std::map<std::pair<std::string, std::string>, inline_template>;

struct caller_state {
  const std::string *module_name = nullptr;
  symbol_id next_symbol = 0;
  /// Symbols bound as locals anywhere in the caller, copies included: a
  /// call through one of these is a closure call, never inlined.
  std::unordered_set<symbol_id> bound;
  size_t nodes = 0;
  std::vector<const hir_function *> expanding;
  size_t inlined = 0;
};

class inliner {
public:
  explicit inliner(const template_table &templates) : templates_(templates) {}

  auto rewrite(hir_node &node, caller_state &state, size_t depth) -> void {
    if (node.kind == hir_node_kind::hir_lambda) {
      return;
    }
    for_each_child(node, [&](auto &slot) -> void {
      rewrite(*slot, state, depth);
      if constexpr (std::is_same_v<std::remove_cvref_t<decltype(slot)>,
                                   ptr<hir_expr>>) {
        if (auto expansion = expand(*slot, state, depth);
            expansion != nullptr) {
          slot = std::move(expansion);
        }
      }
    });
  }

private:
  [[nodiscard]] auto find_template(const hir_expr &expr,
                                   const caller_state &state) const
      -> const inline_template * {
    if (expr.kind != hir_node_kind::hir_call) {
      return nullptr;
    }
    const auto &call = dynamic_cast<const hir_call &>(expr);
    // A scheduled drop stays a call: the storage form discharges a value's
    // drop obligation at the drop call itself (`storage_lower`), and an
    // expanded body would leave the value still owing it. So does a call
    // with a lent task argument: the storage form implements that convention
    // at the call, and a `let` of the argument would not.
    if (call.is_drop || !call.lent_args.empty() ||
        call.callee->kind != hir_node_kind::hir_local_ref) {
      return nullptr;
    }
    const auto &ref = dynamic_cast<const hir_local_ref &>(*call.callee);
    // A local holding a closure, or an intrinsic — both backends check for
    // the intrinsic name first, so a user function can't shadow one.
    if (state.bound.contains(ref.symbol) ||
        cinder::intrinsic_index_of(ref.name).has_value() ||
        cinder::inline_intrinsic_of(ref.name).has_value()) {
      return nullptr;
    }
    const auto found = templates_.find(
        {ref.owner_module.value_or(*state.module_name), ref.name});
    if (found == templates_.end()) {
      return nullptr;
    }
    const auto &candidate = found->second;
    if (call.args.size() != candidate.params.size()) {
      return nullptr;
    }
    for (size_t i = 0; i < call.args.size(); ++i) {
      if (!same_representation(call.args[i]->type, candidate.params[i].type)) {
        return nullptr;
      }
      // `f(xs, o?)`: leaving here drops the arguments before this one, which
      // only a call knows are not the callee's yet.
      if (i > 0 && contains_return(*call.args[i])) {
        return nullptr;
      }
    }
    return &candidate;
  }

  /// The block replacing `expr`, or null to leave it a call.
  [[nodiscard]] auto expand(hir_expr &expr, caller_state &state, size_t depth)
      -> ptr<hir_expr> {
    const auto *candidate = find_template(expr, state);
    if (candidate == nullptr || depth >= k_max_depth ||
        state.nodes > k_max_caller_nodes ||
        std::ranges::contains(state.expanding, candidate->fn)) {
      return nullptr;
    }
    auto &call = dynamic_cast<hir_call &>(expr);

    auto rename = symbol_renamer{.next = &state.next_symbol, .renamed = {}};
    auto stmts = ptr_vec<hir_node>{};
    stmts.reserve(candidate->params.size() + candidate->stmts.size());
    for (size_t i = 0; i < candidate->params.size(); ++i) {
      const auto &param = candidate->params[i];
      const auto span = call.args[i]->span;
      stmts.push_back(hir::make<hir_let>(span, rename(param.symbol), param.name,
                                         std::move(call.args[i])));
    }
    const auto body_start = stmts.size();
    for (const auto &stmt : candidate->stmts) {
      stmts.push_back(clone_node(*stmt, rename));
    }
    for (const auto symbol : candidate->bound) {
      if (const auto found = rename.renamed.find(symbol);
          found != rename.renamed.end()) {
        state.bound.insert(found->second);
      }
    }

    state.expanding.push_back(candidate->fn);
    for (size_t i = body_start; i < stmts.size(); ++i) {
      rewrite(*stmts[i], state, depth + 1);
    }
    state.expanding.pop_back();

    // A statement-only call (`xs[i] = v`'s `set_at`) is lowered without a
    // result type of its own; the block still needs one.
    const auto type =
        call.type == k_unknown_type ? candidate->fn->return_type : call.type;
    auto block = hir::make<hir_block>(call.span, type, std::move(stmts));
    state.nodes += count_nodes(*block);
    ++state.inlined;
    return block;
  }

  const template_table &templates_;
};

} // namespace

auto inline_small_calls(ptr_vec<hir_module> &modules,
                        const core::program_facts &facts) -> inline_stats {
  const auto &types = facts.types();
  auto layouts = runtime::value_layouts(facts.types(), facts.shapes());
  // Every template is built before any caller changes, so what gets copied
  // is always a function as lowered, whatever order callers are visited in.
  auto templates = template_table{};
  for (auto &module : modules) {
    for (auto &fn : module->functions) {
      if (auto built = build_template(*fn, module->module_name, types, layouts);
          built.has_value()) {
        templates.emplace(std::pair{module->module_name, fn->name},
                          std::move(*built));
      }
    }
  }

  auto stats = inline_stats{};
  auto pass = inliner(templates);
  for (auto &module : modules) {
    for (auto &fn : module->functions) {
      if (fn->is_coroutine() || fn->body == nullptr) {
        continue;
      }
      auto state = caller_state{.module_name = &module->module_name,
                                .next_symbol = max_symbol(*fn) + 1,
                                .bound = {},
                                .nodes = count_nodes(*fn->body),
                                .expanding = {fn.get()},
                                .inlined = 0};
      for (const auto &param : fn->params) {
        state.bound.insert(param.symbol);
      }
      collect_binders(*fn->body, state.bound);
      pass.rewrite(*fn->body, state, 0);
      if (state.inlined > 0) {
        if (!fn->body->stmts.empty() && !types.is_unit(fn->return_type) &&
            returns_pushable(fn->body->stmts, fn->return_type)) {
          push_returns(fn->body->stmts, fn->return_type);
        }
        mark_tail_calls(*fn);
        stats.call_sites += state.inlined;
      }
    }
  }
  return stats;
}

} // namespace cinder::hir
