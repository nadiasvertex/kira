// `static if` and `static for` in function bodies (spec/unified-checker-plan.md,
// phase 2).
//
// The checker evaluates both while checking and records the result: the
// branch each `static if` takes, and each `static for` unrolled to its
// iterations. The core holds what lowering builds from those records: the
// taken branch's statements in place, and one block per iteration holding a
// `let` for each loop binding that has a run-time form, then that
// iteration's copy of the body or yield. Reads of a binding with no run-time
// form (a `field_info`'s `f.name`) are the static values the checker folded
// them to.

#include <format>
#include <functional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <utility>

#include "src/semantic/emit_builder.h"
#include "src/parser/ast_traversal.h"

namespace cinder::core {

auto body_builder::static_fold(const ast::expr &source) const
    -> const semantic::reified_value * {
  if (static_folds_ == nullptr) {
    return nullptr;
  }
  const auto found = static_folds_->find(&source);
  if (found == static_folds_->end()) {
    return nullptr;
  }
  // A local of the body's own with the binding's name shadows it, as in
  // lowering's `static_for_read_root` check.
  const auto *root = &source;
  while (root->kind == ast::node_kind::field_expr) {
    const auto *object = ast::cast<const ast::field_expr>(*root).object.get();
    if (object == nullptr) {
      return &found->second;
    }
    root = object;
  }
  auto name = std::string{};
  if (root->kind == ast::node_kind::ident_expr) {
    name = ast::cast<const ast::ident_expr>(*root).name;
  } else if (root->kind == ast::node_kind::module_path_expr) {
    const auto &path = ast::cast<const ast::module_path_expr>(*root);
    if (!path.segments.empty()) {
      name = path.segments.front();
    }
  }
  for (const auto &scope : scopes_) {
    if (!name.empty() && scope.contains(name)) {
      return nullptr;
    }
  }
  return &found->second;
}

auto body_builder::known_static_if(const ast::static_decl &decl) const
    -> std::optional<bool> {
  for (const auto *frame : static_frames_ | std::views::reverse) {
    if (const auto found = frame->static_ifs.find(&decl);
        found != frame->static_ifs.end()) {
      return found->second;
    }
  }
  return src_.settled(src_.static_if_taken_branch, &decl);
}

auto body_builder::static_if_taken(const ast::static_decl &decl)
    -> result<bool> {
  const auto taken = known_static_if(decl);
  if (!taken.has_value()) {
    return std::unexpected(
        failure{.construct = "missing record: static_if_taken_branch",
                .detail = "this condition is not known at compile time",
                .span = decl.if_condition != nullptr ? decl.if_condition->span
                                                     : decl.span,
                .unsettled = unsettled_part::branch});
  }
  return (*taken);
}

auto body_builder::static_if_of(const ast::static_decl &decl, type_id type,
                                bool tail) -> result<ptr<expr>> {
  const auto found = src_.static_if_arms.find(&decl);
  if (found == src_.static_if_arms.end() || open_params_.empty()) {
    return nullptr;
  }
  const auto &arms = found->second;
  const auto facts_of = [&](const std::optional<std::vector<type_id>> &domain,
                            const std::vector<type_id> &copies,
                            const std::vector<bound> &bounds) -> arm_facts {
    auto facts = arm_facts{.domains = {}, .copy_params = copies, .bounds = {}};
    for (const auto &b : bounds) {
      if (is_open_param(b.subject)) {
        facts.bounds.push_back(b);
      }
    }
    if (domain.has_value() && is_open_param(arms.param)) {
      auto members = *domain;
      for (auto &member : members) {
        member = src_.settle_type(member);
      }
      facts.domains.push_back(
          generic_domain{.param = arms.param, .members = std::move(members)});
    }
    return facts;
  };
  auto made = make_node<if_expr>(decl.span, type);
  made->tail_statement = tail;
  made->static_if =
      static_arms{.then_facts = facts_of(arms.then_domain, arms.then_copy,
                                         arms.then_bounds),
                  .else_facts = facts_of(arms.else_domain, arms.else_copy, {})};
  // Each arm is a block of its own, built under its facts.
  const auto arm_of = [&](const std::vector<ast::ptr<ast::node>> &body,
                          const arm_facts &facts) -> result<ptr<block>> {
    const auto saved_domains = arm_domains_.size();
    const auto saved_copies = copy_params_.size();
    for (const auto &domain : facts.domains) {
      arm_domains_.emplace_back(domain.param, domain.members);
    }
    copy_params_.insert(copy_params_.end(), facts.copy_params.begin(),
                            facts.copy_params.end());
    auto built = block_of(body, decl.span, type);
    arm_domains_.resize(saved_domains);
    copy_params_.resize(saved_copies);
    return built;
  };
  CORE_TRY(then_arm, arm_of(decl.if_body, made->static_if->then_facts));
  made->then_branch = std::move(then_arm);
  if (!decl.else_body.empty() || !src_.types.is_unit(type)) {
    CORE_TRY(else_arm, arm_of(decl.else_body, made->static_if->else_facts));
    made->else_branch = std::move(else_arm);
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::iteration_of(
    const semantic::static_for_iteration &iteration, source_span span,
    std::vector<const ast::node *> source,
    const std::function<result<ptr<expr>>()> &body) -> result<ptr<expr>> {
  push_scope();
  auto enclosing_source = std::exchange(built_source_, std::move(source));
  auto enclosing_uses = std::exchange(lambda_uses_, std::nullopt);
  // Every iteration is a copy of one body: a frame of its own gives the
  // nodes built from that body keys the other copies do not have.
  key_frames_.emplace_back();
  auto made = make_node<block>(span, unit_type());
  // The iteration is the scope of its bindings.
  made->key = key_of(&iteration);
  auto built = [&]() -> result<void> {
    for (const auto &binding : iteration.bindings) {
      CORE_TRY(value, reified(binding.second, span));
      const auto type = value->type;
      auto bound = let_of(binding.first, type, false, std::move(value), span);
      // The drop schedule names a binding that owns a value (a list, a
      // struct holding one) by its entry in the iteration.
      bound->binding_key = key_of(&binding);
      made->statements.push_back(std::move(bound));
    }
    const auto *saved_folds = std::exchange(static_folds_, &iteration.folded);
    static_frames_.push_back(&iteration);
    auto value = body();
    static_frames_.pop_back();
    static_folds_ = saved_folds;
    if (!value.has_value()) {
      return std::unexpected(value.error());
    }
    made->type = (*value)->type;
    made->result = std::move(*value);
    return {};
  }();
  key_frames_.pop_back();
  built_source_ = std::move(enclosing_source);
  lambda_uses_ = std::move(enclosing_uses);
  pop_scope();
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return ptr<expr>(std::move(made));
}

/// The iterable of a `static for` in a template can depend on a parameter
/// (`T.fields()`), and the body has types only in an iteration.
static auto not_unrolled(source_span span) -> std::unexpected<failure> {
  return std::unexpected(
      failure{.construct = "missing record: static_for_iterations",
              .detail = "this `static for` was not unrolled during checking",
              .span = span,
              .per_instance = true});
}

auto body_builder::static_for_block_into(const ast::static_decl &decl,
                                         ptr_vec<stmt> &out) -> result<void> {
  // A loop inside another was unrolled with the enclosing iteration.
  const std::vector<semantic::static_for_iteration> *iterations = nullptr;
  // Settled copy of the outermost loop's record; the nested ones point
  // into it while the body is built.
  auto outermost = std::optional<std::vector<semantic::static_for_iteration>>{};
  if (!static_frames_.empty()) {
    for (const auto &[nested, unrolled] : static_frames_.back()->nested) {
      if (nested == &decl) {
        iterations = &unrolled;
      }
    }
  } else {
    outermost = src_.settled(src_.static_for_iterations, &decl);
    if (outermost.has_value()) {
      iterations = &*outermost;
    }
  }
  if (iterations == nullptr) {
    return not_unrolled(decl.span);
  }
  for (const auto &iteration : *iterations) {
    auto source = std::vector<const ast::node *>{};
    for (const auto &item : decl.for_body) {
      source.push_back(item.get());
    }
    CORE_TRY(copy, iteration_of(iteration, decl.span, std::move(source),
                                [&]() -> result<ptr<expr>> {
      CORE_TRY(body, block_of(decl.for_body, decl.span, unit_type()));
      return ptr<expr>(std::move(body));
    }));
    // The body's value is unused: the iteration is a unit block holding it.
    auto &unrolled = static_cast<block &>(*copy);
    unrolled.statements.push_back(
        expr_stmt_of(std::move(unrolled.result), decl.span));
    unrolled.type = unit_type();
    out.push_back(expr_stmt_of(std::move(copy), decl.span));
  }
  return {};
}

auto body_builder::static_for_inline_of(const ast::static_decl &decl)
    -> result<ptr<expr>> {
  const auto elements = src_.settled(src_.static_for_elements, &decl);
  const auto iterations = src_.settled(src_.static_for_iterations, &decl);
  const auto dispatch = src_.settled(src_.static_for_dispatches, &decl);
  if ((!elements.has_value() &&
       !iterations.has_value()) ||
      !dispatch.has_value() ||
      decl.for_yield == nullptr) {
    return not_unrolled(decl.span);
  }
  const auto span = decl.span;
  CORE_TRY(list_type, settle((*dispatch).list_type, span));
  push_scope();
  auto made = make_node<block>(span, list_type);
  auto built = [&]() -> result<void> {
    CORE_TRY(fresh, list_builder_call((*dispatch).new_callee, {}, span));
    auto acc = let_of("<static for result>", fresh->type, true,
                      std::move(fresh), span);
    auto pushes = ptr_vec<stmt>{};
    if (elements.has_value()) {
      for (const auto &element : (*elements)) {
        CORE_TRY(value, reified(element, span));
        CORE_TRY(push,
                 push_onto(*acc, (*dispatch), std::move(value), span));
        pushes.push_back(std::move(push));
      }
    } else {
      for (const auto &iteration : (*iterations)) {
        CORE_TRY(value, iteration_of(iteration, span, {decl.for_yield.get()}, [&]() {
                   return value_of(*decl.for_yield);
                 }));
        CORE_TRY(push,
                 push_onto(*acc, (*dispatch), std::move(value), span));
        pushes.push_back(std::move(push));
      }
    }
    auto result_place = place{};
    result_place.root.kind = place_root::origin::local;
    result_place.root.symbol = acc->symbol;
    result_place.root.name = acc->name;
    result_place.root.type = acc->type;
    made->statements.push_back(std::move(acc));
    for (auto &push : pushes) {
      made->statements.push_back(std::move(push));
    }
    CORE_TRY(result_value,
             exactly(use_of(std::move(result_place), span), list_type));
    made->result = std::move(result_value);
    return {};
  }();
  pop_scope();
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::static_decl_into(const ast::static_decl &decl,
                                    ptr_vec<stmt> &out) -> result<void> {
  switch (decl.decl_kind) {
  case ast::static_decl_kind::assertion:
    return {};
  case ast::static_decl_kind::for_inline: {
    CORE_TRY(list, static_for_inline_of(decl));
    out.push_back(expr_stmt_of(std::move(list), decl.span));
    return {};
  }
  case ast::static_decl_kind::for_block:
    return static_for_block_into(decl, out);
  case ast::static_decl_kind::conditional_compilation: {
    CORE_TRY(both, static_if_of(decl, unit_type(), false));
    if (both != nullptr) {
      out.push_back(expr_stmt_of(std::move(both), decl.span));
      return {};
    }
    CORE_TRY(taken, static_if_taken(decl));
    // The taken branch's statements splice into the enclosing list, as the
    // checker checked them, with no scope of their own.
    for (const auto &inner : taken ? decl.if_body : decl.else_body) {
      if (inner == nullptr) {
        continue;
      }
      if (is_pattern_let(*inner)) {
        return fail_unbuilt(unbuilt::destructuring_in_spliced_code,
                            inner->span);
      }
      CORE_CHECK(stmt_into(*inner, out));
    }
    return {};
  }
  case ast::static_decl_kind::binding:
    break;
  }
  return fail("static_decl", "a `static` declaration in a function body",
              decl.span);
}

auto body_builder::static_tail_of(const ast::static_decl &decl, type_id type)
    -> std::optional<result<ptr<expr>>> {
  if (decl.decl_kind == ast::static_decl_kind::for_inline) {
    auto list = static_for_inline_of(decl);
    if (!list.has_value()) {
      return std::unexpected(list.error());
    }
    return exactly(std::move(*list), type);
  }
  if (decl.decl_kind == ast::static_decl_kind::conditional_compilation) {
    auto both = static_if_of(decl, type, true);
    if (!both.has_value() || *both != nullptr) {
      return both;
    }
    auto taken = static_if_taken(decl);
    if (!taken.has_value()) {
      return std::unexpected(taken.error());
    }
    auto branch =
        block_of(*taken ? decl.if_body : decl.else_body, decl.span, type);
    if (!branch.has_value()) {
      return std::unexpected(branch.error());
    }
    return ptr<expr>(std::move(*branch));
  }
  return std::nullopt;
}

} // namespace cinder::core
