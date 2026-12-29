#include <algorithm>
#include <format>
#include <string>
#include <utility>

#include "src/core/intrinsics.h"
#include "src/core/buildable.h"
#include "src/hir/lower_core_lowerer.h"
#include "src/runtime/value_layout.h"

/// Expressions, places and calls.
namespace cinder::hir {

using semantic::type_kind;

auto core_lowerer::hir_type(type_id type) const -> type_id {
  const auto &entry = facts_.types().entry(type);
  return entry.kind == type_kind::existential_kind ? entry.result : type;
}

auto core_lowerer::hir_type_in_statement(type_id type) const -> type_id {
  return facts_.types().is_unit(type) ? k_unknown_type : hir_type(type);
}

auto core_lowerer::holds_operands(const core::expr &source) const -> bool {
  const auto any = [&](const ptr_vec<core::expr> &operands) -> bool {
    return std::ranges::any_of(operands, [&](const auto &operand) {
      return is_temporary(operand->key);
    });
  };
  switch (source.kind) {
  case core::node_kind::call:
    return any(static_cast<const core::call &>(source).args);
  case core::node_kind::tuple_init:
  case core::node_kind::array_init:
  case core::node_kind::struct_init:
    return any(static_cast<const core::aggregate_init &>(source).elements);
  case core::node_kind::variant_init:
    return any(static_cast<const core::variant_init &>(source).payload);
  default:
    return false;
  }
}

auto core_lowerer::expr(const core::expr &source)
    -> core_result<ptr<hir_expr>> {
  // Operands that wait for one that may leave are evaluated by statements
  // ahead of the call: `{ let a = ..; let b = ..; f(a, b) }`. In a task those
  // go ahead of the enclosing statement, as what it waits for does.
  if (operands_held_ != &source && holds_operands(source) &&
      (!in_task_body_ || cannot_hoist())) {
    auto stmts = ptr_vec<hir_node>{};
    auto *const enclosing = std::exchange(operand_statements_, &stmts);
    const auto *const outer = std::exchange(operands_held_, &source);
    auto made = expr(source);
    operand_statements_ = enclosing;
    operands_held_ = outer;
    if (!made.has_value() || stmts.empty()) {
      return made;
    }
    const auto type = (*made)->type;
    stmts.push_back(hir::make<hir_expr_stmt>(source.span, std::move(*made)));
    return ptr<hir_expr>(
        hir::make<hir_block>(source.span, type, std::move(stmts)));
  }
  auto lowered = [&]() -> core_result<ptr<hir_expr>> {
    using k = core::node_kind;
    switch (source.kind) {
    case k::literal:
      return literal(static_cast<const core::literal &>(source));
    case k::use:
      return use(static_cast<const core::use &>(source));
    case k::borrow:
      return borrow(static_cast<const core::borrow &>(source));
    case k::call:
      return call(static_cast<const core::call &>(source));
    case k::primitive:
      return primitive(static_cast<const core::primitive &>(source));
    case k::cast:
      return cast(static_cast<const core::cast &>(source));
    case k::tuple_init:
    case k::array_init:
    case k::struct_init:
      return aggregate(static_cast<const core::aggregate_init &>(source));
    case k::variant_init:
      return variant(static_cast<const core::variant_init &>(source));
    case k::block: {
      const auto &inner = static_cast<const core::block &>(source);
      if (const auto *crew = crew_block(inner)) {
        const auto type = hir_type(inner.type);
        // In a task the crew's statements go ahead of this one, where its
        // waits are suspension points.
        if (in_task_body_) {
          if (cannot_hoist()) {
            return refuse("crew where it cannot go ahead of its statement",
                          source.span);
          }
          auto result = crew_into(*crew, type, *hoist_);
          if (!result.has_value() || *result != nullptr) {
            return result;
          }
          return ptr<hir_expr>(
              hir::make<hir_block>(source.span, type, ptr_vec<hir_node>{}));
        }
        auto nodes = ptr_vec<hir_node>{};
        auto result = crew_into(*crew, type, nodes);
        if (!result.has_value()) {
          return result;
        }
        if (*result != nullptr) {
          nodes.push_back(
              hir::make<hir_expr_stmt>(source.span, std::move(*result)));
        }
        return ptr<hir_expr>(
            hir::make<hir_block>(source.span, type, std::move(nodes)));
      }
      auto made = block(inner, hir_type(inner.type));
      if (!made.has_value()) {
        return std::unexpected(made.error());
      }
      return ptr<hir_expr>(std::move(*made));
    }
    case k::match_expr: {
      const auto &matched = static_cast<const core::match_expr &>(source);
      using f = core::match_form;
      if (matched.form != f::match && matched.form != f::if_let &&
          matched.form != f::or_else && matched.form != f::try_operator) {
        return refuse("match_expr in this position", source.span);
      }
      const auto type = hir_type(source.type);
      const auto lower = [&]() -> core_result<ptr<hir_expr>> {
        auto made = match(matched, type);
        if (!made.has_value()) {
          return std::unexpected(made.error());
        }
        return ptr<hir_expr>(std::move(*made));
      };
      // A block's tail `match` statement, and the `?` operator, are not
      // value branches. In a task, handing the failure back suspends, so
      // `?` is a statement of its own.
      if (matched.form == f::try_operator && in_task_body_) {
        return try_in_task(matched, type);
      }
      // A block's tail `match` statement is its value, but its branches are
      // statement lists like any statement's.
      if (matched.form == f::try_operator || matched.tail_statement) {
        return lower();
      }
      if (source.key != node_key::none && branch_value_suspends(source, type)) {
        return suspending_branch_value(source.span, type, lower);
      }
      ++value_branch_depth_;
      auto made = lower();
      --value_branch_depth_;
      return made;
    }
    case k::await_expr:
      return await_value(static_cast<const core::await_expr &>(source));
    case k::host_call:
      return host_call(static_cast<const core::host_call &>(source));
    case k::value_param:
      // Only a template holds one, and lowering builds instances.
      return refuse("value_param outside a template", source.span);
    case k::lambda:
      return lambda(static_cast<const core::lambda &>(source));
    case k::function_ref: {
      // A function named as a value is named as a call names it.
      const auto &named = static_cast<const core::function_ref &>(source);
      auto made = function_callee(named.target, source.span);
      made->type = hir_type(source.type);
      return made;
    }
    case k::if_expr: {
      const auto type = hir_type(source.type);
      const auto lower = [&]() -> core_result<ptr<hir_expr>> {
        auto made = if_expr(static_cast<const core::if_expr &>(source), type);
        if (!made.has_value()) {
          return std::unexpected(made.error());
        }
        return ptr<hir_expr>(std::move(*made));
      };
      if (static_cast<const core::if_expr &>(source).tail_statement) {
        return lower();
      }
      if (source.key != node_key::none && branch_value_suspends(source, type)) {
        return suspending_branch_value(source.span, type, lower);
      }
      ++value_branch_depth_;
      auto made = lower();
      --value_branch_depth_;
      return made;
    }
    default:
      return refuse(source);
    }
  }();
  if (!lowered.has_value() || source.key == node_key::none) {
    return lowered;
  }
  // What evaluating it moves no longer owns its value: clear its drop flag.
  auto cleared = drops_.clear_moved(source.key, std::move(*lowered));
  if (!cleared.has_value()) {
    return refuse_drop(cleared.error());
  }
  return std::move(*cleared);
}

auto core_lowerer::host_call(const core::host_call &source)
    -> core_result<ptr<hir_expr>> {
  // Only the compile-time VM runs one (`hir_host_call`); the core verifier
  // keeps it out of run-time code (E12).
  if (!compile_time_) {
    return refuse("host_call outside compile-time code", source.span);
  }
  auto args = ptr_vec<hir_expr>{};
  for (const auto &arg : source.args) {
    auto lowered = expr(*arg);
    if (!lowered.has_value()) {
      return std::unexpected(lowered.error());
    }
    args.push_back(std::move(*lowered));
  }
  return ptr<hir_expr>(hir::make<hir_host_call>(
      source.span, hir_type(source.type), source.operation, source.subject,
      std::move(args)));
}

auto core_lowerer::literal(const core::literal &source)
    -> core_result<ptr<hir_expr>> {
  return ptr<hir_expr>(hir::make<hir_literal>(source.span, hir_type(source.type),
                                         source.token, source.spelling));
}

auto core_lowerer::place(const core::place &source, source_span span)
    -> core_result<ptr<hir_expr>> {
  auto made = ptr<hir_expr>{};
  switch (source.root.kind) {
  case core::place_root::origin::local: {
    if (const auto alias = aliases_.find(source.root.symbol);
        alias != aliases_.end()) {
      made = alias->second();
      break;
    }
    const auto found = symbols_.find(source.root.symbol);
    if (found == symbols_.end()) {
      return refuse("local declared outside the supported forms", span);
    }
    made = hir::make<hir_local_ref>(span, hir_type(source.root.type), found->second,
                               names_.at(found->second));
    break;
  }
  case core::place_root::origin::global:
    // A reified `static`, read in place. An owned read never gets here: the
    // emitter builds the static's value again as a temporary.
    made = hir::make<hir_global_ref>(span, hir_type(source.root.type),
                                     source.root.name, source.root.module);
    break;
  case core::place_root::origin::temporary: {
    if (source.root.value == nullptr) {
      return refuse("temporary with no value", span);
    }
    // One that needs a drop has a name, which its drop is made on; any other
    // is the value itself, which `make_references_explicit` stores where it
    // is borrowed.
    auto value = expr(*source.root.value);
    if (!value.has_value()) {
      return std::unexpected(value.error());
    }
    made = is_temporary(source.root.value->key)
               ? temporary_place(source.root.value->key, std::move(*value))
               : std::move(*value);
    break;
  }
  }
  for (const auto &step : source.path) {
    const auto type = hir_type(step.type);
    switch (step.kind) {
    case core::projection::step::field:
      made = hir::make<hir_field>(span, type, std::move(made), step.name);
      break;
    case core::projection::step::tuple_element:
      made = hir::make<hir_tuple_index>(span, type, std::move(made), step.index);
      break;
    case core::projection::step::deref:
      made = hir::make<hir_unary>(span, type, ast::unary_op::deref, std::move(made));
      break;
    case core::projection::step::element: {
      if (step.subscript == nullptr) {
        return refuse("element step with no subscript", span);
      }
      auto index = later_operand(*step.subscript, {}, &made);
      if (!index.has_value()) {
        return std::unexpected(index.error());
      }
      made = hir::make<hir_index>(span, type, std::move(made), std::move(*index));
      break;
    }
    case core::projection::step::variant_payload:
      made = hir::make<hir_variant_payload>(span, type, std::move(made),
                                            step.name, step.index);
      break;
    }
  }
  return made;
}

auto core_lowerer::later_operand(const core::expr &source,
                                 std::vector<ptr<hir_expr> *> earlier,
                                 ptr<hir_expr> *in_place)
    -> core_result<ptr<hir_expr>> {
  const auto first = hoist_ != nullptr ? hoist_->size() : std::size_t{0};
  auto made = expr(source);
  if (made.has_value() && went_ahead(first)) {
    hold_ahead_of(first, earlier, in_place);
  }
  return made;
}

auto core_lowerer::went_ahead(std::size_t first) const -> bool {
  return in_task_body_ && hoist_ != nullptr && hoist_->size() > first;
}

auto core_lowerer::hold_ahead_of(std::size_t first,
                                 std::span<ptr<hir_expr> *const> earlier,
                                 ptr<hir_expr> *in_place) -> void {
  auto waits = ptr_vec<hir_node>{};
  for (auto i = first; i < hoist_->size(); ++i) {
    waits.push_back(std::move((*hoist_)[i]));
  }
  hoist_->resize(first);
  if (in_place != nullptr) {
    hold_in_place(*in_place);
  }
  for (auto *one : earlier) {
    hold_operand(*one);
  }
  for (auto &wait : waits) {
    hoist_->push_back(std::move(wait));
  }
}

auto core_lowerer::hold_waiting(const core::expr &source,
                                ptr<hir_expr> &operand,
                                std::span<ptr<hir_expr> *const> earlier,
                                ptr<hir_expr> *in_place) -> void {
  const auto ahead = in_task_body_ && !cannot_hoist();
  auto *const out = ahead ? hoist_ : operand_statements_;
  auto *const enclosing = std::exchange(hoist_, out);
  if (in_place != nullptr) {
    hold_in_place(*in_place);
  }
  for (auto *one : earlier) {
    hold_operand(*one);
  }
  if (!is_temporary(source.key)) {
    hold_operand(operand);
  } else if (const auto *held =
                 dynamic_cast<const hir_local_ref *>(operand.get());
             held != nullptr && held_results_.contains(held->symbol)) {
    own(source.key, held->symbol);
  } else {
    operand = keep_temporary(source.key, std::move(operand), "<operand>", *out);
  }
  hoist_ = enclosing;
}

auto core_lowerer::hold_operand(ptr<hir_expr> &operand) -> void {
  if (operand->kind == hir_node_kind::hir_literal ||
      facts_.types().is_unknown(operand->type)) {
    return;
  }
  // The address of a value is taken again; only the value is held.
  if (operand->kind == hir_node_kind::hir_unary) {
    auto &unary = dynamic_cast<hir_unary &>(*operand);
    if (unary.op == ast::unary_op::addr_of ||
        unary.op == ast::unary_op::addr_of_mut) {
      hold_in_place(unary.operand);
      return;
    }
  }
  if (operand->kind == hir_node_kind::hir_local_ref) {
    const auto &ref = dynamic_cast<const hir_local_ref &>(*operand);
    // A function's own name, or a value already held.
    if (!names_.contains(ref.symbol) || held_results_.contains(ref.symbol)) {
      return;
    }
  }
  const auto type = operand->type;
  const auto span = operand->span;
  operand = hold_result(*hoist_, std::move(operand), type, span);
}

auto core_lowerer::hold_in_place(ptr<hir_expr> &operand) -> void {
  switch (operand->kind) {
  case hir_node_kind::hir_local_ref:
  case hir_node_kind::hir_global_ref:
    return;
  case hir_node_kind::hir_field:
    hold_in_place(dynamic_cast<hir_field &>(*operand).object);
    return;
  case hir_node_kind::hir_tuple_index:
    hold_in_place(dynamic_cast<hir_tuple_index &>(*operand).object);
    return;
  case hir_node_kind::hir_variant_payload:
    hold_in_place(dynamic_cast<hir_variant_payload &>(*operand).object);
    return;
  case hir_node_kind::hir_index: {
    auto &element = dynamic_cast<hir_index &>(*operand);
    hold_in_place(element.object);
    hold_operand(element.index);
    return;
  }
  case hir_node_kind::hir_unary:
    if (auto &unary = dynamic_cast<hir_unary &>(*operand);
        unary.op == ast::unary_op::deref) {
      // A temporary's own name goes ahead (`temporary_place`).
      if (auto *made = dynamic_cast<hir_block *>(unary.operand.get());
          made != nullptr && made->stmts.size() == 2) {
        const auto *bound = dynamic_cast<const hir_let *>(made->stmts[0].get());
        if (bound != nullptr && held_results_.contains(bound->symbol)) {
          const auto symbol = bound->symbol;
          const auto name = bound->name;
          const auto type = bound->type();
          hoist_->push_back(std::move(made->stmts[0]));
          operand = hir::make<hir_local_ref>(unary.span, type, symbol, name);
          return;
        }
      }
      hold_in_place(unary.operand);
      return;
    }
    break;
  default:
    break;
  }
  hold_operand(operand);
}

auto core_lowerer::operands_into(const ptr_vec<core::expr> &sources,
                                 ptr_vec<hir_expr> &out, ptr<hir_expr> *callee)
    -> core_result<void> {
  auto waiting = false;
  for (const auto &source : sources) {
    const auto first = hoist_ != nullptr ? hoist_->size() : std::size_t{0};
    auto made = expr(*source);
    if (!made.has_value()) {
      return std::unexpected(made.error());
    }
    // Only then, so a long list costs no more than its elements.
    const auto waits = is_temporary(source->key);
    // One that may leave does so before the ones that wait are taken.
    const auto leaves = waiting && !waits && core::may_leave(*source);
    waiting = waiting || waits;
    if (waits || leaves || went_ahead(first)) {
      auto earlier = std::vector<ptr<hir_expr> *>{};
      for (auto &one : out) {
        earlier.push_back(&one);
      }
      if (went_ahead(first)) {
        hold_ahead_of(first, earlier, callee);
      }
      if (waits || leaves) {
        hold_waiting(*source, *made, earlier, callee);
      }
    }
    out.push_back(std::move(*made));
  }
  return {};
}

auto core_lowerer::use(const core::use &source) -> core_result<ptr<hir_expr>> {
  // A copy and a move read the place alike; what a move leaves behind is the
  // drop schedule's concern.
  return place(source.from, source.span);
}

auto core_lowerer::borrow(const core::borrow &source)
    -> core_result<ptr<hir_expr>> {
  if (facts_.types().entry(source.type).kind != type_kind::ref_kind) {
    return refuse("borrow as a view", source.span);
  }
  auto of = place(source.of, source.span);
  if (!of.has_value()) {
    return std::unexpected(of.error());
  }
  // An inserted reborrow `&*r` of a reference `r` passes `r` itself, as the
  // old lowerer does: the address is the same. A reborrow that weakens a
  // `&mut T` to a `&T` stays a borrow, so the value has the shared type.
  if (source.inserted && (*of)->kind == hir_node_kind::hir_unary) {
    auto &deref = dynamic_cast<hir_unary &>(**of);
    if (deref.op == ast::unary_op::deref &&
        facts_.types().entry(deref.operand->type).kind == type_kind::ref_kind &&
        deref.operand->type == hir_type(source.type)) {
      return std::move(deref.operand);
    }
  }
  return ptr<hir_expr>(hir::make<hir_unary>(
      source.span, hir_type(source.type),
      source.is_mut ? ast::unary_op::addr_of_mut : ast::unary_op::addr_of,
      std::move(*of)));
}

auto core_lowerer::function_callee(const core::callee &target,
                                   source_span span) -> ptr<hir_expr> {
  const auto symbol = callee_symbol(target.name);
  // A function of the module being lowered is named without a module, as
  // the old lowerer names a bare call: both resolve in the current module.
  auto owner = target.owner_module == core_module_
                   ? std::optional<std::string>{}
                   : std::optional<std::string>{target.owner_module};
  return hir::make<hir_local_ref>(span, target.signature, symbol, target.name,
                             std::move(owner));
}

auto core_lowerer::callee_symbol(std::string_view name) -> symbol_id {
  auto [found, inserted] =
      callee_symbols_.try_emplace(std::string(name), next_symbol_);
  if (inserted) {
    ++next_symbol_;
  }
  return found->second;
}

auto core_lowerer::call(const core::call &source)
    -> core_result<ptr<hir_expr>> {
  const auto &target = source.target;
  switch (target.kind) {
  case core::callee::form::function:
    break;
  case core::callee::form::trait_method:
    // Only templates call through a bound, and no template is lowered; the
    // verifier rejects one anywhere else (C9, C10).
    return refuse("a call through a bound in a lowered function (C9)",
                  source.span);
  case core::callee::form::intrinsic:
    if (core::is_compiler_operation(target.name)) {
      return intrinsic_call(source);
    }
    // An `intrinsic def`: a function the runtime supplies, called by name.
    break;
  case core::callee::form::value: {
    // The function value is the callee, as written: an inserted borrow of
    // the place holding it is that place.
    if (target.value == nullptr) {
      return refuse("a call through a function value with no value",
                    source.span);
    }
    auto callee = receiver_operand(*target.value);
    if (!callee.has_value()) {
      return callee;
    }
    if (is_temporary(target.value->key)) {
      *callee = temporary_place(target.value->key, std::move(*callee));
    }
    auto args = ptr_vec<hir_expr>{};
    if (auto done = operands_into(source.args, args, &*callee); !done) {
      return std::unexpected(done.error());
    }
    return ptr<hir_expr>(hir::make<hir_call>(source.span,
                                             hir_type(source.type),
                                             std::move(*callee),
                                             std::move(args)));
  }
  }
  auto args = ptr_vec<hir_expr>{};
  args.reserve(source.args.size());
  if (auto done = operands_into(source.args, args); !done) {
    return std::unexpected(done.error());
  }
  auto made = hir::make<hir_call>(source.span, hir_type(source.type),
                             function_callee(target, source.span),
                             std::move(args));
  made->target = target.decl;
  made->target_signature = target.signature;
  made->self_receiver = target.receiver != core::receiver_mode::none;
  return ptr<hir_expr>(std::move(made));
}

auto core_lowerer::intrinsic_call(const core::call &source)
    -> core_result<ptr<hir_expr>> {
  const auto &name = source.target.name;
  const auto type = hir_type(source.type);
  // A verified core gives each operation its operands; a call with others
  // is a compiler bug, reported as one.
  const auto wrong_operands = [&](std::size_t count,
                                  std::size_t type_count = 0) -> bool {
    return source.args.size() != count ||
           source.target.generic_args.size() < type_count;
  };
  const auto refuse_operands = [&]() {
    return refuse(std::format("`{}` with the wrong operands", name),
                  source.span);
  };
  const auto type_operand = [&]() -> type_id {
    return source.target.generic_args.front();
  };
  if (name == "stack_buffer") {
    if (wrong_operands(0)) {
      return refuse_operands();
    }
    return ptr<hir_expr>(hir::make<hir_stack_buffer>(source.span, type));
  }
  // A raw pointer is an address whatever it points at: the operand is the
  // result, retyped so the next `p[i]` reads the new element stride.
  if (name == "ptr_cast") {
    if (wrong_operands(1)) {
      return refuse_operands();
    }
    auto operand = expr(*source.args.front());
    if (operand.has_value()) {
      (*operand)->type = type;
    }
    return operand;
  }
  if (name == "slice_from_raw_parts") {
    if (wrong_operands(2)) {
      return refuse_operands();
    }
    auto pointer = expr(*source.args[0]);
    if (!pointer.has_value()) {
      return std::unexpected(pointer.error());
    }
    auto len = later_operand(*source.args[1], {&*pointer});
    if (!len.has_value()) {
      return std::unexpected(len.error());
    }
    return ptr<hir_expr>(hir::make<hir_slice_from_raw_parts>(
        source.span, type, std::move(*pointer), std::move(*len)));
  }
  // The storage form answers a layout question from `value_layouts`, and
  // `needs_drop` from the drop plans every drop decision reads.
  if (name == "size_of" || name == "align_of") {
    if (wrong_operands(0, 1)) {
      return refuse_operands();
    }
    auto size = ptr<hir_literal>(
        hir::make<hir_literal>(source.span, type, token_kind::int_lit, ""));
    size->question = layout_question{.wants_alignment = name == "align_of",
                                     .type = type_operand()};
    return ptr<hir_expr>(std::move(size));
  }
  if (name == "needs_drop") {
    if (wrong_operands(0, 1)) {
      return refuse_operands();
    }
    const auto drops = facts_.drop_plans().contains(type_operand());
    return ptr<hir_expr>(hir::make<hir_literal>(
        source.span, type, drops ? token_kind::kw_true : token_kind::kw_false,
        drops ? "true" : "false"));
  }
  if (name == "uninit_len") {
    if (wrong_operands(0, 1)) {
      return refuse_operands();
    }
    const auto count = runtime::uninit_slot_count(
        facts_.types(), facts_.types().entry(type_operand()));
    if (!count.has_value()) {
      return refuse("an `uninit` buffer with no slot count", source.span);
    }
    return ptr<hir_expr>(hir::make<hir_literal>(
        source.span, type, token_kind::int_lit, std::to_string(*count)));
  }
  // The container operations read the receiver as written: a value, or the
  // reference it is reached through. The storage form follows references.
  if (name == "len" || name == "container_data" || name == "as_bytes") {
    if (wrong_operands(1)) {
      return refuse_operands();
    }
    auto object = receiver_operand(*source.args.front());
    if (!object.has_value() || name == "as_bytes") {
      // `str` and `slice[byte]` are both `{len, data}`: no conversion.
      return object;
    }
    if (name == "len") {
      return ptr<hir_expr>(
          hir::make<hir_container_len>(source.span, type, std::move(*object)));
    }
    return ptr<hir_expr>(
        hir::make<hir_container_data>(source.span, type, std::move(*object)));
  }
  // A generator resumes through its handle, as the old lowerer names it.
  if (name == "generator_next") {
    if (wrong_operands(1)) {
      return refuse_operands();
    }
    auto object = receiver_operand(*source.args.front());
    if (!object.has_value()) {
      return object;
    }
    return ptr<hir_expr>(
        hir::make<hir_generator_next>(source.span, type, std::move(*object)));
  }
  if (name == "str_decode_scalar" || name == "str_scalar_width") {
    if (wrong_operands(2)) {
      return refuse_operands();
    }
    auto object = receiver_operand(*source.args[0]);
    if (!object.has_value()) {
      return object;
    }
    auto offset = later_operand(*source.args[1], {}, &*object);
    if (!offset.has_value()) {
      return offset;
    }
    if (name == "str_decode_scalar") {
      return ptr<hir_expr>(hir::make<hir_str_decode_scalar>(
          source.span, type, std::move(*object), std::move(*offset)));
    }
    return ptr<hir_expr>(hir::make<hir_str_scalar_width>(
        source.span, type, std::move(*object), std::move(*offset)));
  }
  // `&p[i]` on a raw pointer: the old lowerer takes the address of the
  // element, which the backends compute as an offset.
  if (name == "ptr_offset") {
    if (wrong_operands(2, 1)) {
      return refuse_operands();
    }
    auto pointer = expr(*source.args[0]);
    if (!pointer.has_value()) {
      return pointer;
    }
    auto offset = later_operand(*source.args[1], {&*pointer});
    if (!offset.has_value()) {
      return offset;
    }
    const auto &pointer_entry = facts_.types().entry(source.type);
    auto element = hir::make<hir_index>(source.span,
                                        hir_type(type_operand()),
                                        std::move(*pointer), std::move(*offset));
    return ptr<hir_expr>(hir::make<hir_unary>(
        source.span, type,
        pointer_entry.is_mut ? ast::unary_op::addr_of_mut
                             : ast::unary_op::addr_of,
        std::move(element)));
  }
  if (name == "range_view_by") {
    if (wrong_operands(2)) {
      return refuse_operands();
    }
    auto object = receiver_operand(*source.args[0]);
    if (!object.has_value()) {
      return object;
    }
    auto held = later_operand(*source.args[1], {}, &*object);
    if (!held.has_value()) {
      return held;
    }
    auto view = hir::make<hir_index>(source.span, type, std::move(*object),
                                     std::move(*held));
    view->by_range_value = true;
    return ptr<hir_expr>(std::move(view));
  }
  // Range-indexing a builtin sequence is an index by the range, `a..b`,
  // `a..=b` or `a..`, which the storage form reads.
  if (name == "range_view" || name == "range_view_inclusive" ||
      name == "range_view_from") {
    const auto open = name == "range_view_from";
    if (wrong_operands(open ? 2 : 3)) {
      return refuse_operands();
    }
    auto object = receiver_operand(*source.args[0]);
    if (!object.has_value()) {
      return object;
    }
    auto start = later_operand(*source.args[1], {}, &*object);
    if (!start.has_value()) {
      return start;
    }
    auto end = core_result<ptr<hir_expr>>{};
    if (!open) {
      end = later_operand(*source.args[2], {&*start}, &*object);
      if (!end.has_value()) {
        return end;
      }
    }
    auto bounds = hir::make<hir_binary>(source.span, k_unknown_type,
                                        name == "range_view_inclusive"
                                            ? ast::binary_op::range_inclusive
                                            : ast::binary_op::range,
                                        std::move(*start), std::move(*end));
    return ptr<hir_expr>(hir::make<hir_index>(
        source.span, type, std::move(*object), std::move(bounds)));
  }
  // Joining interpolated pieces calls the runtime helper by name, as the
  // old lowerer's interpolation does.
  if (name == "rt_str_concat") {
    if (wrong_operands(2)) {
      return refuse_operands();
    }
    auto args = ptr_vec<hir_expr>{};
    if (auto done = operands_into(source.args, args); !done) {
      return std::unexpected(done.error());
    }
    // A call written in the source names the declaration; one an
    // interpolation made names the helper in `std.fmt`.
    if (source.target.decl != nullptr) {
      auto made = hir::make<hir_call>(source.span, type,
                                      function_callee(source.target,
                                                      source.span),
                                      std::move(args));
      made->target = source.target.decl;
      made->target_signature = source.target.signature;
      made->self_receiver =
          source.target.receiver != core::receiver_mode::none;
      return ptr<hir_expr>(std::move(made));
    }
    auto callee = hir::make<hir_local_ref>(source.span, k_unknown_type,
                                           callee_symbol(name),
                                           std::string(name),
                                           std::string("std.fmt"));
    return ptr<hir_expr>(hir::make<hir_call>(source.span, type,
                                             std::move(callee),
                                             std::move(args)));
  }
  if (auto task = task_intrinsic(source)) {
    return std::move(*task);
  }
  return refuse(std::format("intrinsic {}", name), source.span);
}

auto core_lowerer::receiver_operand(const core::expr &arg)
    -> core_result<ptr<hir_expr>> {
  // An inserted `&x` of a place not reached through a reference is `x`.
  if (arg.kind == core::node_kind::borrow) {
    const auto &lent = static_cast<const core::borrow &>(arg);
    if (lent.inserted &&
        (lent.of.path.empty() ||
         lent.of.path.back().kind != core::projection::step::deref)) {
      return place(lent.of, lent.span);
    }
  }
  return expr(arg);
}

auto core_lowerer::primitive(const core::primitive &source)
    -> core_result<ptr<hir_expr>> {
  const auto type = hir_type(source.type);
  if (source.binary.has_value()) {
    if (source.operands.size() != 2) {
      return refuse("a binary operator with the wrong operands", source.span);
    }
    auto lhs = expr(*source.operands[0]);
    if (!lhs.has_value()) {
      return std::unexpected(lhs.error());
    }
    // The right side of `&&` and `||` runs only sometimes.
    const auto short_circuit = *source.binary == ast::binary_op::logical_and ||
                               *source.binary == ast::binary_op::logical_or;
    conditional_depth_ += short_circuit ? 1 : 0;
    auto rhs = later_operand(*source.operands[1], {&*lhs});
    conditional_depth_ -= short_circuit ? 1 : 0;
    if (rhs.has_value() && short_circuit) {
      rhs = full_expression(source.operands[1]->key, std::move(*rhs));
    }
    if (!rhs.has_value()) {
      return std::unexpected(rhs.error());
    }
    return ptr<hir_expr>(hir::make<hir_binary>(source.span, type, *source.binary,
                                          std::move(*lhs), std::move(*rhs)));
  }
  if (!source.unary.has_value() || source.operands.size() != 1) {
    return refuse("a unary operator with the wrong operands", source.span);
  }
  auto operand = expr(*source.operands[0]);
  if (!operand.has_value()) {
    return std::unexpected(operand.error());
  }
  return ptr<hir_expr>(
      hir::make<hir_unary>(source.span, type, *source.unary, std::move(*operand)));
}

auto core_lowerer::cast(const core::cast &source)
    -> core_result<ptr<hir_expr>> {
  auto operand = expr(*source.operand);
  if (!operand.has_value()) {
    return std::unexpected(operand.error());
  }
  // `*mut T` to `*T` changes no bits: the pointer passes through, as the
  // old lowerer leaves it, since no tier has a cast between pointers.
  const auto &to = facts_.types().entry(source.type);
  const auto &from = facts_.types().entry(source.operand->type);
  if (to.kind == type_kind::ptr_kind && from.kind == type_kind::ptr_kind &&
      to.result == from.result) {
    return operand;
  }
  // `&mut place` as `*mut T` is the address of the place, typed so.
  if (to.kind == type_kind::ptr_kind && from.kind == type_kind::ref_kind) {
    (*operand)->type = hir_type(source.type);
    return operand;
  }
  return ptr<hir_expr>(
      hir::make<hir_cast>(source.span, hir_type(source.type), std::move(*operand)));
}

auto core_lowerer::aggregate(const core::aggregate_init &source)
    -> core_result<ptr<hir_expr>> {
  const auto type = hir_type(source.type);
  auto elements = ptr_vec<hir_expr>{};
  elements.reserve(source.elements.size());
  if (auto done = operands_into(source.elements, elements); !done) {
    return std::unexpected(done.error());
  }
  switch (source.kind) {
  case core::node_kind::tuple_init:
    return ptr<hir_expr>(
        hir::make<hir_tuple>(source.span, type, std::move(elements)));
  case core::node_kind::array_init: {
    if (source.count != nullptr) {
      return refuse("an array counted by a value parameter outside a template",
                    source.span);
    }
    if (!source.repeat.has_value()) {
      return ptr<hir_expr>(hir::make<hir_array_init>(
          source.span, type, std::move(elements), nullptr, nullptr));
    }
    if (elements.size() != 1) {
      return refuse("a repeated array with other than one element",
                    source.span);
    }
    // The fill form `[v; n]`: the backends repeat the value.
    auto count = hir::make<hir_literal>(source.span,
                                        facts_.types().usize_type(),
                                        token_kind::int_lit,
                                        std::to_string(*source.repeat));
    return ptr<hir_expr>(hir::make<hir_array_init>(
        source.span, type, ptr_vec<hir_expr>{}, std::move(elements.front()),
        std::move(count)));
  }
  case core::node_kind::struct_init: {
    const auto shape = facts_.shapes().find(source.type);
    if (shape == facts_.shapes().end()) {
      return refuse("struct_init with no shape", source.span);
    }
    auto fields = std::vector<hir_struct_init_field>{};
    for (std::size_t i = 0; i < elements.size(); ++i) {
      const auto index = source.field_indices.at(i);
      fields.push_back(hir_struct_init_field{
          .name = source.field_names.at(i),
          .value = std::move(elements[i]),
          .declared = shape->second.fields.at(index).type});
    }
    return ptr<hir_expr>(
        hir::make<hir_struct_init>(source.span, type, std::move(fields)));
  }
  default:
    return refuse("an aggregate of an unknown form", source.span);
  }
}

auto core_lowerer::variant(const core::variant_init &source)
    -> core_result<ptr<hir_expr>> {
  auto args = ptr_vec<hir_expr>{};
  if (auto done = operands_into(source.payload, args); !done) {
    return std::unexpected(done.error());
  }
  return ptr<hir_expr>(hir::make<hir_variant_init>(
      source.span, hir_type(source.type), source.variant, std::move(args)));
}

} // namespace cinder::hir
