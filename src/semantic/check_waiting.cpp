#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

// ==========================================================================
//  Waiting for a type
//
//  A construct that is chosen by the shape of a value (a field, an index, a
//  loop, `?`) cannot be checked while that shape is open. It asks here: the
//  construct's parts are checked where they are written, the construct
//  answers with a variable, and it is checked in full once the shape is
//  known.
// ==========================================================================

auto checker::has_open_shape(type_id type) -> bool {
  return leaf_ctxt_.meta_count() != 0 &&
         session_.types_.entry(base_shape(settle(type))).kind ==
             type_kind::type_var_kind;
}

auto checker::check_when_known(std::string_view what, type_id subject,
                               known_enough enough,
                               const std::vector<const ast::expr *> &parts,
                               std::optional<std::vector<type_id>> binds,
                               std::function<void()> check) -> void {
  auto checked = std::unordered_map<const ast::expr *, type_id>{};
  for (const auto *part : parts) {
    if (part == nullptr) {
      continue;
    }
    if (const auto found = session_.node_types_.find(part);
        found != session_.node_types_.end()) {
      checked.emplace(part, found->second);
    }
  }
  defer_method_call(
      what, settle(subject), std::move(binds),
      [this, checked = std::move(checked), check = std::move(check),
       context = capture_body_context()](type_id /*settled*/) mutable -> void {
        swap_body_context(context);
        auto outer = std::exchange(replayed_exprs_, std::move(checked));
        check();
        replayed_exprs_ = std::move(outer);
        swap_body_context(context);
      });
  pending_method_calls_.back().needs_head_only = enough == known_enough::shape;
}

auto checker::infer_when_known(const ast::expr &expr, std::string_view what,
                               type_id subject, known_enough enough,
                               const std::vector<const ast::expr *> &parts)
    -> type_id {
  const auto result = leaf_ctxt_.fresh_type(
      std::format("the type of {}", what),
      source_location{.file_id = file_.file_id_, .span = expr.span});
  waiting_exprs_.insert_or_assign(
      &expr, open_wait{.subject = subject, .enough = enough});
  auto binds = std::vector<type_id>{result};
  for (const auto *part : parts) {
    if (const auto found = session_.node_types_.find(part);
        found != session_.node_types_.end()) {
      binds.push_back(found->second);
    }
  }
  check_when_known(what, subject, enough, parts, std::move(binds),
                   [this, &expr, result]() -> void {
                     waiting_exprs_.erase(&expr);
                     settle_result(expr, result,
                                   infer_expr_impl(expr, k_unknown_type));
                   });
  return result;
}

auto checker::place_wait(const ast::expr &place) const
    -> std::optional<open_wait> {
  auto wait = std::optional<open_wait>{};
  const auto *step = &place;
  while (step != nullptr) {
    if (const auto found = waiting_exprs_.find(step);
        found != waiting_exprs_.end()) {
      wait = found->second;
    }
    switch (step->kind) {
    case ast::node_kind::field_expr:
      step = ast::cast<const ast::field_expr>(*step).object.get();
      break;
    case ast::node_kind::index_expr:
      step = ast::cast<const ast::index_expr>(*step).object.get();
      break;
    case ast::node_kind::group_expr:
      step = ast::cast<const ast::group_expr>(*step).inner.get();
      break;
    case ast::node_kind::unary_expr:
      step = ast::cast<const ast::unary_expr>(*step).operand.get();
      break;
    default:
      step = nullptr;
      break;
    }
  }
  return wait;
}

auto checker::settle_result(const ast::expr &expr, type_id result,
                            type_id answer) -> void {
  record_expr_type(expr, answer);
  answer = settle(answer);
  if (answer == k_error_type) {
    // Reported where it was found; what used the result says nothing more.
    (void)leaf_ctxt_.bind(result, k_error_type, infer::k_no_cause);
    return;
  }
  if (answer == k_unknown_type ||
      leaf_engine_.unify(result, answer, infer::k_no_cause).has_value()) {
    return;
  }
  // What the result was used as is another type: a `string` used as a `str`
  // is lent there, and anything else is a mistake.
  type_mismatch(expr.span, settle(result), answer, "by how it is used", &expr);
}

auto checker::is_absent(type_id type) const -> bool {
  return type == k_unknown_type || type == k_error_type;
}

auto checker::may_be_lent(type_id have, type_id need) -> bool {
  if (leaf_ctxt_.meta_count() == 0) {
    return false;
  }
  have = settle(have);
  need = settle(need);
  return session_.types_.entry(have).kind == type_kind::type_var_kind &&
         !leaf_ctxt_.is_open_number(have) &&
         (session_.types_.is_str(need) ||
          session_.types_.entry(need).kind == type_kind::ref_kind) &&
         // An unannotated parameter's type is what its function's own body
         // needs.
         !is_probed_param(have) && type_params_in_scope(need);
}

auto checker::accept_when_known(type_id have, type_id need,
                                std::function<void()> again) -> void {
  have = settle(have);
  leaf_queue_.add(infer::obligation{
      .kind = infer::obligation_kind::defaulting,
      .watches = {have},
      .goal =
          std::format("a value used as a `{}`", session_.types_.display(need)),
      .why = infer::k_no_cause,
      .payload = static_cast<uint64_t>(need),
  });
  check_when_known("a value", have, known_enough::shape, {},
                   std::vector<type_id>{}, std::move(again));
  pending_method_calls_.back().accounted = true;
}

auto checker::is_awaited_answer(type_id have) -> bool {
  if (leaf_ctxt_.meta_count() == 0) {
    return false;
  }
  const auto open = base_shape(settle(have));
  return session_.types_.entry(open).kind == type_kind::type_var_kind &&
         !leaf_ctxt_.is_open_number(open) && !is_probed_param(open) &&
         leaf_queue_.is_awaited(open);
}

auto checker::operand_to_await(type_id lhs, type_id rhs)
    -> std::optional<type_id> {
  const auto left_waits = is_awaited_answer(lhs);
  const auto right_waits = is_awaited_answer(rhs);
  if (!left_waits && !right_waits) {
    return std::nullopt;
  }
  const auto awaited = left_waits ? lhs : rhs;
  const auto other = base_shape(settle(left_waits ? rhs : lhs));
  if (session_.types_.entry(other).kind == type_kind::type_var_kind) {
    return leaf_ctxt_.is_open_number(other) || held_.probing != nullptr ||
                   leaf_ctxt_.find(other) ==
                       leaf_ctxt_.find(base_shape(settle(awaited)))
               ? std::nullopt
               : std::optional{awaited};
  }
  return !is_absent(other) && !session_.types_.is_never(other) &&
                 session_.types_.reference_is_transparent(other) &&
                 type_params_in_scope(other)
             ? std::optional{awaited}
             : std::nullopt;
}

auto checker::relate_operands(type_id awaited, type_id lhs, type_id rhs,
                              std::optional<type_id> result) -> void {
  wire_leaf_queue();
  awaited = base_shape(settle(awaited));
  lhs = base_shape(settle(lhs));
  rhs = base_shape(settle(rhs));
  const auto other = lhs == awaited ? rhs : lhs;
  if (session_.types_.entry(other).kind != type_kind::type_var_kind) {
    leaf_queue_.add(infer::obligation{
        .kind = infer::obligation_kind::defaulting,
        .watches = {awaited},
        .goal = "an operand",
        .why = infer::k_no_cause,
        .payload = static_cast<uint64_t>(other),
    });
    return;
  }
  auto alike = std::vector<type_id>{lhs, rhs};
  if (result.has_value()) {
    alike.push_back(*result);
  }
  leaf_queue_.add(infer::obligation{
      .kind = infer::obligation_kind::agreement,
      .watches = alike,
      .binds = alike,
      .goal = "operands that agree if they are numbers",
      .why = infer::k_no_cause,
  });
}

auto checker::settle_as_bool(type_id type) -> type_id {
  type = strip_refs(settle(type));
  solve_leaves(session_.types_.builtin("bool"), type);
  return settle(type);
}

} // namespace cinder::semantic::detail
