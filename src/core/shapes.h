#pragma once

#include <cstddef>

#include "src/core/nodes.h"

/// The blocks the elaboration makes for a source form, which the ownership
/// graph and HIR lowering know by their shape.
namespace cinder::core {

/// Whether `source` is the block a `for` loop elaborates to: its state,
/// then the loop (or, over an `option`, its one match).
[[nodiscard]] inline auto is_for_block(const block &source) -> bool {
  if (source.statements.empty() || source.result != nullptr) {
    return false;
  }
  const auto &last = *source.statements.back();
  if (last.kind == node_kind::while_loop) {
    return last.key != node_key::none;
  }
  if (last.kind != node_kind::expr_stmt) {
    return false;
  }
  const auto *value = static_cast<const expr_stmt &>(last).value.get();
  return value != nullptr && value->kind == node_kind::match_expr &&
         static_cast<const match_expr *>(value)->form ==
             match_form::for_option;
}

/// The loop match a `while_loop` holds alone: a `while let`, or a `for`
/// loop's test of `next`.
[[nodiscard]] inline auto loop_match(const while_loop &source)
    -> const match_expr * {
  if (source.condition != nullptr || source.step != nullptr ||
      source.body->result != nullptr || source.body->statements.size() != 1 ||
      source.body->statements[0]->kind != node_kind::expr_stmt) {
    return nullptr;
  }
  const auto *value =
      static_cast<const expr_stmt &>(*source.body->statements[0])
          .value.get();
  if (value == nullptr || value->kind != node_kind::match_expr) {
    return nullptr;
  }
  const auto *matched = static_cast<const match_expr *>(value);
  return matched->form == match_form::while_let ||
                 matched->form == match_form::for_next
             ? matched
             : nullptr;
}

[[nodiscard]] inline auto is_post_check(const stmt &statement) -> bool {
  return statement.kind == node_kind::contract_check &&
         static_cast<const contract_check &>(statement).kind ==
             contract_check::clause::post;
}

[[nodiscard]] inline auto is_crew_end(const stmt &statement) -> bool {
  if (statement.kind != node_kind::expr_stmt) {
    return false;
  }
  const auto *value = static_cast<const expr_stmt &>(statement).value.get();
  return value != nullptr && value->kind == node_kind::call &&
         static_cast<const call *>(value)->target.kind ==
             callee::form::intrinsic &&
         static_cast<const call *>(value)->target.name == "crew_end";
}

/// The block a `return` becomes when it checks postconditions, ends crews or
/// ends borrows with a check (`let return = v; <checks and crew ends>;
/// return return`), if `at` (a statement or a block) is one.
[[nodiscard]] inline auto exit_block(const node *at) -> const block * {
  if (at != nullptr && at->kind == node_kind::expr_stmt) {
    at = static_cast<const expr_stmt *>(at)->value.get();
  }
  if (at == nullptr || at->kind != node_kind::block) {
    return nullptr;
  }
  const auto &exit = static_cast<const block &>(*at);
  if (exit.key != node_key::none || exit.result != nullptr ||
      exit.statements.size() < 2 ||
      exit.statements.back()->kind != node_kind::return_stmt) {
    return nullptr;
  }
  for (std::size_t i = 0; i + 1 < exit.statements.size(); ++i) {
    const auto &statement = *exit.statements[i];
    const auto bound = i == 0 && statement.kind == node_kind::let &&
                       static_cast<const let &>(statement).name == "return";
    if (!bound && !is_post_check(statement) && !is_crew_end(statement) &&
        statement.kind != node_kind::borrow_end_check) {
      return nullptr;
    }
  }
  return &exit;
}

} // namespace cinder::core
