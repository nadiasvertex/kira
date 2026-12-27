#pragma once

#include "src/core/nodes.h"

namespace cinder::core {

/// Calls `visit` with each node directly inside `at`, in the order they are
/// evaluated. The checks a borrow keeps for where it ends (`borrow_guard`)
/// are not among them: they run elsewhere.
template <typename Visit> auto for_each_child(node &at, Visit &&visit) -> void {
  const auto one = [&](auto &child) -> void {
    if (child != nullptr) {
      visit(*child);
    }
  };
  const auto all = [&](auto &of) -> void {
    for (auto &child : of) {
      one(child);
    }
  };
  const auto in_place = [&](place &p) -> void {
    one(p.root.value);
    for (auto &step : p.path) {
      one(step.subscript);
    }
  };
  using k = node_kind;
  switch (at.kind) {
  case k::literal:
  case k::function_ref:
  case k::value_param:
    return;
  case k::use:
    return in_place(static_cast<use &>(at).from);
  case k::borrow:
    return in_place(static_cast<borrow &>(at).of);
  case k::call:
    one(static_cast<call &>(at).target.value);
    return all(static_cast<call &>(at).args);
  case k::primitive:
    return all(static_cast<primitive &>(at).operands);
  case k::cast:
    return one(static_cast<cast &>(at).operand);
  case k::tuple_init:
  case k::array_init:
  case k::struct_init:
    all(static_cast<aggregate_init &>(at).elements);
    return one(static_cast<aggregate_init &>(at).count);
  case k::variant_init:
    return all(static_cast<variant_init &>(at).payload);
  case k::lambda: {
    auto &made = static_cast<lambda &>(at);
    for (auto &held : made.captures) {
      in_place(held.from);
    }
    return one(made.body);
  }
  case k::block:
    all(static_cast<block &>(at).statements);
    return one(static_cast<block &>(at).result);
  case k::if_expr:
    one(static_cast<if_expr &>(at).condition);
    one(static_cast<if_expr &>(at).then_branch);
    return one(static_cast<if_expr &>(at).else_branch);
  case k::match_expr: {
    auto &matched = static_cast<match_expr &>(at);
    in_place(matched.subject);
    for (auto &arm : matched.arms) {
      one(arm.guard);
      one(arm.body);
    }
    return;
  }
  case k::await_expr:
    return one(static_cast<await_expr &>(at).task);
  case k::host_call:
    return all(static_cast<host_call &>(at).args);
  case k::let:
    return one(static_cast<let &>(at).value);
  case k::assign:
    in_place(static_cast<assign &>(at).target);
    return one(static_cast<assign &>(at).value);
  case k::expr_stmt:
    return one(static_cast<expr_stmt &>(at).value);
  case k::while_loop:
    one(static_cast<while_loop &>(at).condition);
    one(static_cast<while_loop &>(at).body);
    return one(static_cast<while_loop &>(at).step);
  case k::break_stmt:
  case k::continue_stmt:
  case k::return_stmt:
  case k::yield_stmt:
    return one(static_cast<jump &>(at).value);
  case k::contract_check:
    return one(static_cast<contract_check &>(at).condition);
  case k::borrow_end_check:
    return;
  }
}

} // namespace cinder::core
