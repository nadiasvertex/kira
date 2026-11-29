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

#include "src/core/adapter_builder.h"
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

auto body_builder::static_if_taken(const ast::static_decl &decl)
    -> result<bool> {
  for (const auto *frame : static_frames_ | std::views::reverse) {
    if (const auto found = frame->static_ifs.find(&decl);
        found != frame->static_ifs.end()) {
      return found->second;
    }
  }
  const auto taken = checked_.lowering.static_if_taken_branch.find(&decl);
  if (taken == checked_.lowering.static_if_taken_branch.end()) {
    return fail("missing record: static_if_taken_branch",
                "an unresolved `static if`", decl.span);
  }
  return taken->second;
}

namespace {

/// Replaces each drop schedule key in a tree with the key `fresh` gives it.
/// The keys that the ownership check reads back as AST nodes are kept: an
/// arm's and a test's pattern, and a host call's subject. They name facts
/// about the written code (whether a pattern is disjoint, which `_` leaves a
/// part to drop), which every copy shares. A lambda's `closure_origin` is
/// replaced, since its captures are each copy's own; `lambda::written`
/// keeps the AST lambda.
class rekeyer {
public:
  explicit rekeyer(std::function<const void *(const void *)> fresh)
      : fresh_(std::move(fresh)) {}

  auto key(const void *&k) -> void {
    if (k != nullptr) {
      k = fresh_(k);
    }
  }

  auto node(core::node &n) -> void {
    key(n.origin);
    using k = core::node_kind;
    switch (n.kind) {
    case k::literal:
    case k::function_ref:
    case k::break_stmt:
    case k::continue_stmt:
      return;
    case k::use:
      place(static_cast<core::use &>(n).from);
      return;
    case k::borrow:
      place(static_cast<core::borrow &>(n).of);
      return;
    case k::call: {
      auto &c = static_cast<core::call &>(n);
      key(c.context_origin);
      child(c.target.value);
      children(c.args);
      return;
    }
    case k::primitive:
      children(static_cast<core::primitive &>(n).operands);
      return;
    case k::cast:
      child(static_cast<core::cast &>(n).operand);
      return;
    case k::tuple_init:
    case k::array_init:
    case k::struct_init:
      children(static_cast<core::aggregate_init &>(n).elements);
      return;
    case k::variant_init:
      children(static_cast<core::variant_init &>(n).payload);
      return;
    case k::lambda: {
      auto &l = static_cast<core::lambda &>(n);
      for (auto &p : l.params) {
        key(p.origin);
      }
      for (auto &c : l.captures) {
        place(c.from);
      }
      key(l.closure_origin);
      key(l.task_start);
      child(l.body);
      return;
    }
    case k::block: {
      auto &b = static_cast<core::block &>(n);
      children(b.statements);
      child(b.result);
      return;
    }
    case k::if_expr: {
      auto &i = static_cast<core::if_expr &>(n);
      child(i.condition);
      child(i.then_branch);
      child(i.else_branch);
      return;
    }
    case k::match_expr: {
      auto &m = static_cast<core::match_expr &>(n);
      place(m.subject);
      key(m.subject_origin);
      for (auto &arm : m.arms) {
        for (auto &alternative : arm.alternatives) {
          test(alternative.test);
          for (auto &binding : alternative.bindings) {
            key(binding.origin);
            path(binding.path);
          }
        }
        child(arm.guard);
        child(arm.body);
      }
      return;
    }
    case k::await_expr:
      child(static_cast<core::await_expr &>(n).task);
      return;
    case k::host_call:
      children(static_cast<core::host_call &>(n).args);
      return;
    case k::let: {
      auto &l = static_cast<core::let &>(n);
      key(l.binding_origin);
      child(l.value);
      return;
    }
    case k::assign: {
      auto &a = static_cast<core::assign &>(n);
      place(a.target);
      child(a.value);
      return;
    }
    case k::expr_stmt:
      child(static_cast<core::expr_stmt &>(n).value);
      return;
    case k::while_loop: {
      auto &w = static_cast<core::while_loop &>(n);
      child(w.condition);
      child(w.body);
      child(w.step);
      return;
    }
    case k::return_stmt:
    case k::yield_stmt: {
      auto &j = static_cast<core::jump &>(n);
      key(j.suspension);
      child(j.value);
      return;
    }
    case k::contract_check:
      child(static_cast<core::contract_check &>(n).condition);
      return;
    }
  }

private:
  template <typename T> auto child(core::ptr<T> &n) -> void {
    if (n != nullptr) {
      node(*n);
    }
  }
  template <typename T> auto children(core::ptr_vec<T> &ns) -> void {
    for (auto &n : ns) {
      child(n);
    }
  }
  auto path(std::vector<core::projection> &steps) -> void {
    for (auto &step : steps) {
      child(step.subscript);
    }
  }
  auto place(core::place &p) -> void {
    child(p.root.value);
    path(p.path);
  }
  auto test(core::pattern_test &t) -> void {
    child(t.low);
    child(t.high);
    for (auto &part : t.parts) {
      test(part);
    }
  }

  std::function<const void *(const void *)> fresh_;
};

} // namespace

auto body_builder::rekey_iteration(block &made, const void *iteration)
    -> void {
  auto fresh = std::unordered_map<const void *, const void *>{};
  auto walker = rekeyer([&](const void *key) -> const void * {
    const auto [found, added] = fresh.try_emplace(key, nullptr);
    if (added) {
      found->second = &unrolled_keys_.emplace_back(iteration, key);
    }
    return found->second;
  });
  walker.node(made);
}

auto body_builder::iteration_of(
    const semantic::static_for_iteration &iteration, source_span span,
    const std::function<result<ptr<expr>>()> &body) -> result<ptr<expr>> {
  push_scope();
  auto made = make_node<block>(span, unit_type());
  // The iteration is the scope of its bindings, so the drop schedule
  // names the scope by the iteration.
  made->origin = &iteration;
  auto built = [&]() -> result<void> {
    for (const auto &binding : iteration.bindings) {
      CORE_TRY(value, reified(binding.second, span));
      const auto type = value->type;
      auto bound = let_of(binding.first, type, false, std::move(value), span);
      // The drop schedule names a binding that owns a value (a list, a
      // struct holding one) by its entry in the iteration.
      bound->binding_origin = &binding;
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
  pop_scope();
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  rekey_iteration(*made, &iteration);
  return ptr<expr>(std::move(made));
}

auto body_builder::static_for_block_into(const ast::static_decl &decl,
                                         ptr_vec<stmt> &out) -> result<void> {
  // A loop inside another was unrolled with the enclosing iteration.
  const std::vector<semantic::static_for_iteration> *iterations = nullptr;
  if (!static_frames_.empty()) {
    for (const auto &[nested, unrolled] : static_frames_.back()->nested) {
      if (nested == &decl) {
        iterations = &unrolled;
      }
    }
  } else if (const auto found =
                 checked_.lowering.static_for_iterations.find(&decl);
             found != checked_.lowering.static_for_iterations.end()) {
    iterations = &found->second;
  }
  if (iterations == nullptr) {
    return fail_feature("missing record: static_for_iterations",
                        "this `static for` was not unrolled during checking",
                        decl.span);
  }
  for (const auto &iteration : *iterations) {
    CORE_TRY(copy, iteration_of(iteration, decl.span, [&]() -> result<ptr<expr>> {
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
  const auto elements = checked_.lowering.static_for_elements.find(&decl);
  const auto iterations = checked_.lowering.static_for_iterations.find(&decl);
  const auto dispatch = checked_.lowering.static_for_dispatches.find(&decl);
  if ((elements == checked_.lowering.static_for_elements.end() &&
       iterations == checked_.lowering.static_for_iterations.end()) ||
      dispatch == checked_.lowering.static_for_dispatches.end() ||
      decl.for_yield == nullptr) {
    return fail_feature("missing record: static_for_iterations",
                        "this `static for` was not unrolled during checking",
                        decl.span);
  }
  const auto span = decl.span;
  CORE_TRY(list_type, settle(dispatch->second.list_type, span));
  push_scope();
  auto made = make_node<block>(span, list_type);
  auto built = [&]() -> result<void> {
    CORE_TRY(fresh, list_builder_call(dispatch->second.new_callee, {}, span));
    auto acc = let_of("<static for result>", fresh->type, true,
                      std::move(fresh), span);
    auto pushes = ptr_vec<stmt>{};
    if (elements != checked_.lowering.static_for_elements.end()) {
      for (const auto &element : elements->second) {
        CORE_TRY(value, reified(element, span));
        CORE_TRY(push,
                 push_onto(*acc, dispatch->second, std::move(value), span));
        pushes.push_back(std::move(push));
      }
    } else {
      for (const auto &iteration : iterations->second) {
        CORE_TRY(value, iteration_of(iteration, span, [&]() {
                   return value_of(*decl.for_yield);
                 }));
        CORE_TRY(push,
                 push_onto(*acc, dispatch->second, std::move(value), span));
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
             coerce(use_of(std::move(result_place), span), list_type));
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
    CORE_TRY(taken, static_if_taken(decl));
    // The taken branch's statements splice into the enclosing list, as the
    // checker checked them, with no scope of their own.
    for (const auto &inner : taken ? decl.if_body : decl.else_body) {
      if (inner == nullptr) {
        continue;
      }
      if (is_pattern_let(*inner)) {
        return fail("let_stmt", "a destructuring `let` inside `static if`",
                    inner->span);
      }
      CORE_CHECK(stmt_into(*inner, out));
    }
    return {};
  }
  case ast::static_decl_kind::binding:
    break;
  }
  return fail_feature("static_decl",
                      "this `static` declaration is not lowered as a "
                      "function-body statement (see spec/todo.md)",
                      decl.span);
}

auto body_builder::static_tail_of(const ast::static_decl &decl, type_id type)
    -> std::optional<result<ptr<expr>>> {
  if (decl.decl_kind == ast::static_decl_kind::for_inline) {
    auto list = static_for_inline_of(decl);
    if (!list.has_value()) {
      return std::unexpected(list.error());
    }
    return coerce(std::move(*list), type);
  }
  if (decl.decl_kind == ast::static_decl_kind::conditional_compilation) {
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
