#include <algorithm>
#include <format>
#include <functional>
#include <iterator>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "src/semantic/emit_builder.h"
#include "src/core/keys.h"
#include "src/parser/ast_traversal.h"
#include "src/parser/text_escape.h"
#include "src/util/integer_literal.h"

/// Statements, blocks, functions and statics.
namespace cinder::core {

using semantic::type_kind;

namespace {

/// Marks a block's tail `if` or `match` statement (`if_expr::tail_statement`).
auto mark_tail_statement(expr &value) -> void {
  if (value.kind == node_kind::if_expr) {
    static_cast<if_expr &>(value).tail_statement = true;
  } else if (value.kind == node_kind::match_expr) {
    static_cast<match_expr &>(value).tail_statement = true;
  }
}

[[nodiscard]] auto compound_operator(ast::assign_op op)
    -> std::optional<ast::binary_op> {
  using a = ast::assign_op;
  using b = ast::binary_op;
  switch (op) {
  case a::add_assign: return b::add;
  case a::sub_assign: return b::sub;
  case a::mul_assign: return b::mul;
  case a::div_assign: return b::div;
  case a::mod_assign: return b::mod;
  case a::and_assign: return b::bit_and;
  case a::or_assign: return b::bit_or;
  case a::xor_assign: return b::bit_xor;
  case a::shl_assign: return b::shl;
  case a::shr_assign: return b::shr;
  case a::add_wrap_assign: return b::add_wrap;
  case a::sub_wrap_assign: return b::sub_wrap;
  case a::mul_wrap_assign: return b::mul_wrap;
  case a::add_sat_assign: return b::add_sat;
  case a::sub_sat_assign: return b::sub_sat;
  case a::mul_sat_assign: return b::mul_sat;
  case a::assign: return std::nullopt;
  }
  return std::nullopt;
}

} // namespace

auto body_builder::is_pattern_let(const ast::node &node) -> bool {
  if (node.kind != ast::node_kind::let_stmt) {
    return false;
  }
  const auto &let_ast = ast::cast<const ast::let_stmt>(node);
  return !let_ast.else_body.empty() ||
         (let_ast.pattern != nullptr &&
          let_ast.pattern->kind != ast::node_kind::binding_pattern);
}

auto body_builder::expr_stmt_of(ptr<expr> value, source_span span)
    -> ptr<stmt> {
  auto made = make_node<expr_stmt>(span);
  made->value = std::move(value);
  return made;
}

auto body_builder::block_of(const std::vector<ast::ptr<ast::node>> &stmts,
                            source_span span, type_id type)
    -> result<ptr<block>> {
  return block_from(stmts, span, type, &stmts);
}

namespace {

/// Marks the core statements `out[first..]`, made from the one AST
/// statement `node`: every one after the first continues it, and the one
/// that plays its role for drops carries `key`, the statement's (a jump, the
/// assignment of an `assign_stmt`, else the first).
auto stamp_statement(const ast::node &node, node_key key, ptr_vec<stmt> &out,
                     std::size_t first) -> void {
  if (first >= out.size()) {
    return;
  }
  for (auto i = first + 1; i < out.size(); ++i) {
    out[i]->continues_statement = true;
  }
  const auto role = [&]() -> node_kind {
    switch (node.kind) {
    case ast::node_kind::return_stmt: return node_kind::return_stmt;
    case ast::node_kind::break_stmt: return node_kind::break_stmt;
    case ast::node_kind::continue_stmt: return node_kind::continue_stmt;
    case ast::node_kind::assign_stmt: return node_kind::assign;
    default: return node_kind::literal;
    }
  }();
  auto *carrier = out[first].get();
  if (role != node_kind::literal) {
    for (auto i = first; i < out.size(); ++i) {
      if (out[i]->kind == role) {
        carrier = out[i].get();
        break;
      }
    }
  }
  if (carrier->key == node_key::none) {
    carrier->key = key;
  }
}

} // namespace

auto body_builder::key_of(const void *source) -> node_key {
  if (source == nullptr) {
    return node_key::none;
  }
  for (const auto &frame : key_frames_ | std::views::reverse) {
    if (const auto found = frame.find(source); found != frame.end()) {
      return found->second;
    }
  }
  const auto key = fresh_key();
  key_frames_.back().emplace(source, key);
  return key;
}

auto body_builder::fresh_key() -> node_key {
  return static_cast<node_key>(next_key_++);
}

auto body_builder::block_from(std::span<const ast::ptr<ast::node>> stmts,
                              source_span span, type_id type, const void *key)
    -> result<ptr<block>> {
  push_scope();
  auto made = make_node<block>(span, type);
  made->key = key_of(key);
  const auto valued = !src_.types.is_unit(type);
  auto last = std::optional<std::size_t>{};
  for (std::size_t i = stmts.size(); i-- > 0;) {
    if (stmts[i] != nullptr) {
      last = i;
      break;
    }
  }
  const auto built = [&]() -> result<void> {
    for (std::size_t i = 0; i < stmts.size(); ++i) {
      if (stmts[i] == nullptr) {
        continue;
      }
      const auto &node = *stmts[i];
      if (node.has_error) {
        return fail("error node", "the statement carries a parse error",
                    node.span);
      }
      if (is_pattern_let(node)) {
        const auto rest =
            stmts.subspan(i + 1);
        CORE_TRY(matched,
                 let_pattern_of(ast::cast<const ast::let_stmt>(node), rest,
                                span, type, key));
        if (valued) {
          if (matched->key == node_key::none) {
            matched->key = key_of(&node);
          }
          made->result = std::move(matched);
        } else {
          made->statements.push_back(expr_stmt_of(std::move(matched), node.span));
          made->statements.back()->key = key_of(&node);
        }
        return {};
      }
      if (valued && last == i) {
        if (node.kind == ast::node_kind::expr_stmt) {
          const auto &tail = ast::cast<const ast::expr_stmt>(node);
          if (tail.expr != nullptr &&
              tail.expr->kind != ast::node_kind::yield_expr) {
            CORE_TRY(value, value_as(*tail.expr, type));
            made->result = std::move(value);
            return {};
          }
        }
        if (node.kind == ast::node_kind::if_stmt) {
          const auto &tail = ast::cast<const ast::if_stmt>(node);
          if (tail.branches.empty()) {
            return fail("if_stmt", "no branches", node.span);
          }
          CORE_TRY(value,
                   if_of(tail.branches, tail.else_body, 0, node.span, type));
          value->key = key_of(&node);
          mark_tail_statement(*value);
          made->result = std::move(value);
          return {};
        }
        if (node.kind == ast::node_kind::static_decl) {
          if (auto tail = static_tail_of(
                  ast::cast<const ast::static_decl>(node), type)) {
            CORE_TRY(value, std::move(*tail));
            made->result = std::move(value);
            return {};
          }
        }
        if (node.kind == ast::node_kind::match_stmt) {
          const auto &tail = ast::cast<const ast::match_stmt>(node);
          if (tail.subject == nullptr) {
            return fail("match_stmt", "no subject", node.span);
          }
          CORE_TRY(value, match_of(*tail.subject, tail.arms, node.span, type));
          value->key = key_of(&node);
          mark_tail_statement(*value);
          made->result = std::move(value);
          return {};
        }
      }
      const auto first = made->statements.size();
      CORE_CHECK(stmt_into(node, made->statements));
      stamp_statement(node, key_of(&node), made->statements, first);
    }
    return {};
  }();
  pop_scope();
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return made;
}

auto body_builder::if_of(const std::vector<ast::if_branch> &branches,
                         const std::vector<ast::ptr<ast::node>> &else_body,
                         std::size_t index, source_span span, type_id type)
    -> result<ptr<expr>> {
  const auto &branch = branches[index];
  if (branch.let_pattern != nullptr) {
    return if_let_of(branches, else_body, index, span, type);
  }
  if (branch.condition == nullptr) {
    return fail("if_stmt", "a branch has no condition", branch.span);
  }
  CORE_TRY(condition, value_as(*branch.condition, src_.types.bool_type()));
  CORE_TRY(then_branch, block_of(branch.body, branch.span, type));
  auto made = make_node<if_expr>(span, type);
  made->condition = std::move(condition);
  made->then_branch = std::move(then_branch);
  if (index + 1 < branches.size()) {
    CORE_TRY(rest, if_of(branches, else_body, index + 1, span, type));
    auto wrapper = make_node<block>(span, type);
    if (src_.types.is_unit(type)) {
      wrapper->statements.push_back(expr_stmt_of(std::move(rest), span));
    } else {
      wrapper->result = std::move(rest);
    }
    made->else_branch = std::move(wrapper);
  } else if (!else_body.empty()) {
    CORE_TRY(fallback, block_of(else_body, span, type));
    made->else_branch = std::move(fallback);
  }
  return ptr<expr>(std::move(made));
}

namespace {

/// A read of a whole local, or null.
[[nodiscard]] auto whole_local(const expr &source) -> const use * {
  if (source.kind != node_kind::use) {
    return nullptr;
  }
  const auto &read = static_cast<const use &>(source);
  return read.from.root.kind == place_root::origin::local &&
                 read.from.path.empty()
             ? &read
             : nullptr;
}

/// Whether evaluating `source` runs no call and no statement, so that it
/// changes no local and no storage. Null changes nothing.
[[nodiscard]] auto changes_nothing(const expr *source) -> bool {
  if (source == nullptr) {
    return true;
  }
  switch (source->kind) {
  case node_kind::literal:
  case node_kind::function_ref:
    return true;
  case node_kind::use: {
    const auto &read = static_cast<const use &>(*source).from;
    return changes_nothing(read.root.value.get()) &&
           std::ranges::all_of(read.path, [](const projection &step) {
             return changes_nothing(step.subscript.get());
           });
  }
  case node_kind::cast:
    return changes_nothing(static_cast<const cast &>(*source).operand.get());
  case node_kind::primitive:
    return std::ranges::all_of(
        static_cast<const primitive &>(*source).operands,
        [](const auto &operand) { return changes_nothing(operand.get()); });
  default:
    return false;
  }
}

/// A copy of `subscript`, a literal or a read of a whole local.
[[nodiscard]] auto copy_fixed(const expr &subscript) -> ptr<expr> {
  if (subscript.kind == node_kind::literal) {
    const auto &lit = static_cast<const literal &>(subscript);
    auto made = make_node<literal>(lit.span, lit.type);
    made->token = lit.token;
    made->spelling = lit.spelling;
    return made;
  }
  const auto &read = static_cast<const use &>(subscript);
  auto made = make_node<use>(read.span, read.type);
  made->from.root.kind = read.from.root.kind;
  made->from.root.symbol = read.from.root.symbol;
  made->from.root.name = read.from.root.name;
  made->from.root.type = read.from.root.type;
  made->how = read.how;
  return made;
}

} // namespace

auto body_builder::is_fixed(const expr &source) const -> bool {
  if (source.kind == node_kind::literal) {
    return true;
  }
  const auto *read = whole_local(source);
  return read != nullptr &&
         std::ranges::any_of(scopes_, [&](const auto &scope) {
           return std::ranges::any_of(scope, [&](const auto &entry) {
             return entry.second.symbol == read->from.root.symbol &&
                    !entry.second.writable;
           });
         });
}

auto body_builder::bind_part(std::string name, ptr<expr> value,
                             source_span span, ptr_vec<stmt> &out) -> place {
  const auto type = value->type;
  auto bound = let_of(std::move(name), type, false, std::move(value), span);
  bound->part_of_statement = true;
  if (!is_copy(type)) {
    // A key of its own, so that it is dropped when the statement is left
    // before the value is used.
    bound->binding_key = fresh_key();
  }
  auto read = place{};
  read.root.kind = place_root::origin::local;
  read.root.symbol = bound->symbol;
  read.root.name = bound->name;
  read.root.type = type;
  out.push_back(std::move(bound));
  return read;
}

auto body_builder::bind_operand(ptr<expr> &operand, bool locals_change,
                                ptr_vec<stmt> &out) -> void {
  if (is_fixed(*operand) ||
      (!locals_change && whole_local(*operand) != nullptr)) {
    return;
  }
  const auto span = operand->span;
  operand = use_of(bind_part("<compound index>", std::move(operand), span, out),
                   span);
}

auto body_builder::accessor_receiver(const place &p) -> place * {
  if (p.root.kind != place_root::origin::temporary || !p.root.accessor) {
    return nullptr;
  }
  auto &receiver = *static_cast<call &>(*p.root.value).args.front();
  switch (receiver.kind) {
  case node_kind::borrow:
    return &static_cast<borrow &>(receiver).of;
  case node_kind::use:
    return &static_cast<use &>(receiver).from;
  default:
    return nullptr;
  }
}

auto body_builder::bind_impure_parts(place &target, bool locals_change,
                                     source_span span, ptr_vec<stmt> &out)
    -> void {
  if (target.root.kind == place_root::origin::temporary) {
    if (target.root.accessor) {
      auto &args = static_cast<call &>(*target.root.value).args;
      if (auto *receiver = accessor_receiver(target)) {
        bind_impure_parts(*receiver, locals_change, span, out);
      } else {
        bind_operand(args.front(), locals_change, out);
      }
      for (auto &key : args | std::views::drop(1)) {
        bind_operand(key, locals_change, out);
      }
    } else {
      bind_root(target, span, out);
    }
  }
  for (auto &step : target.path) {
    if (step.kind == projection::step::element && step.subscript != nullptr) {
      bind_operand(step.subscript, locals_change, out);
    }
  }
}

auto body_builder::bind_root(place &target, source_span span,
                             ptr_vec<stmt> &out) -> void {
  auto value = std::move(target.root.value);
  if (is_ref(value->type) || is_copy(value->type) ||
      src_.types.is_view(value->type)) {
    target.root = bind_part("<compound place>", std::move(value), span, out).root;
    return;
  }
  // A value of its own stays a temporary, which is dropped at the end of the
  // statement, and the place is reached through a borrow of it.
  const auto type = value->type;
  auto lent = make_node<borrow>(value->span, src_.types.ref_to(type, true));
  lent->of = temporary(std::move(value));
  lent->is_mut = true;
  target.root = bind_part("<compound place>", std::move(lent), span, out).root;
  auto step = projection{};
  step.kind = projection::step::deref;
  step.type = type;
  target.path.insert(target.path.begin(), std::move(step));
}

auto body_builder::fix_target(place &target, bool whole, ptr<expr> &value,
                              source_span span, ptr_vec<stmt> &out)
    -> std::vector<place> {
  bind_impure_parts(target, !changes_nothing(value.get()), span, out);
  auto checked = std::vector<place>{};
  if (target.root.kind != place_root::origin::temporary) {
    bind_accessors(target, whole, span, out, checked);
    return checked;
  }
  // The value may read what the accessor borrows mutably (`ps[0].x =
  // ps[1].x`), or move the element it would reach (`ps[0].x = grow(&mut
  // ps)`), so it is evaluated before the accessor is called.
  bind_value(value, out);
  bind_accessors(target, whole, span, out, checked);
  return checked;
}

auto body_builder::bind_value(ptr<expr> &value, ptr_vec<stmt> &out) -> void {
  if (value->kind == node_kind::literal || whole_local(*value) != nullptr) {
    return;
  }
  const auto span = value->span;
  value =
      use_of(bind_part("<assigned value>", std::move(value), span, out), span);
}

auto body_builder::read_copy(const place &p) -> result<std::optional<place>> {
  if (p.root.kind != place_root::origin::temporary) {
    return std::optional(pure_copy(p));
  }
  if (!p.root.accessor) {
    return std::optional<place>{};
  }
  const auto &accessor = static_cast<const call &>(*p.root.value);
  const auto &receiver = *accessor.args.front();
  const auto *from =
      receiver.kind == node_kind::borrow
          ? &static_cast<const borrow &>(receiver).of
      : receiver.kind == node_kind::use ? &static_cast<const use &>(receiver).from
                                        : nullptr;
  if (from == nullptr ||
      std::ranges::any_of(accessor.args | std::views::drop(1),
                          [&](const auto &key) -> bool {
                            return !is_copy(key->type) ||
                                   (key->kind != node_kind::literal &&
                                    whole_local(*key) == nullptr);
                          })) {
    return std::optional<place>{};
  }
  auto target = callee{};
  if (accessor.target.kind == callee::form::intrinsic) {
    // A range of a builtin sequence: the same view, only for reading.
    auto params = src_.types.entry(accessor.target.signature).args;
    params.front() =
        src_.types.ref_to(src_.types.entry(params.front()).result, false);
    target.kind = callee::form::intrinsic;
    target.name = accessor.target.name;
    target.signature = src_.types.fn_of(
        std::move(params),
        src_.types.builtin_generic(
            "slice", {src_.types.entry(accessor.type).args.front()}));
  } else {
    const auto reads = accessor_reads_.find(&accessor);
    if (reads == accessor_reads_.end()) {
      return std::optional<place>{};
    }
    CORE_TRY(named, callee_of(reads->second, accessor.span));
    target = std::move(named);
  }
  const auto params = src_.types.entry(target.signature).args;
  if (params.size() != accessor.args.size()) {
    return std::optional<place>{};
  }
  for (std::size_t i = 1; i < params.size(); ++i) {
    if (!same_here(params[i], accessor.args[i]->type)) {
      return std::optional<place>{};
    }
  }
  CORE_TRY(source, read_copy(*from));
  if (!source.has_value()) {
    return source;
  }
  auto args = ptr_vec<expr>{};
  CORE_TRY(lent, lend(*std::move(source), 0, params.front(), accessor.span));
  args.push_back(std::move(lent));
  for (const auto &key : accessor.args | std::views::drop(1)) {
    args.push_back(copy_fixed(*key));
  }
  auto copy =
      accessed(direct_call(std::move(target), std::move(args), accessor.span));
  copy_steps(p, p.path.size(), copy);
  return std::optional(std::move(copy));
}

auto body_builder::bind_accessors(place &target, bool whole, source_span span,
                                  ptr_vec<stmt> &out,
                                  std::vector<place> &checked) -> void {
  // The places that hold the receiver are copied before the accessor's call,
  // which has the receiver in it, moves into its `let`.
  auto outside = std::vector<place>{};
  if (auto *receiver = accessor_receiver(target);
      receiver != nullptr && inside_invariant(*receiver, /*whole=*/true)) {
    mark_checked(*static_cast<call &>(*target.root.value).args.front());
    bind_accessors(*receiver, /*whole=*/true, span, out, outside);
  }
  if (target.root.kind == place_root::origin::temporary) {
    bind_root(target, span, out);
  }
  for (auto steps = target.path.size() + (whole ? 1 : 0); steps-- > 0;) {
    if (invariant_of(type_after(target, steps)) != nullptr) {
      checked.push_back(pure_copy(target, steps));
    }
  }
  std::ranges::move(outside, std::back_inserter(checked));
}

auto body_builder::mark_checked(expr &receiver) -> void {
  if (receiver.kind == node_kind::borrow) {
    static_cast<borrow &>(receiver).checked = true;
  }
}

auto body_builder::pure_copy(const place &p) -> place {
  return pure_copy(p, p.path.size());
}

auto body_builder::pure_copy(const place &p, std::size_t steps) -> place {
  auto copy = place{};
  copy.root.kind = p.root.kind;
  copy.root.symbol = p.root.symbol;
  copy.root.name = p.root.name;
  copy.root.module = p.root.module;
  copy.root.type = p.root.type;
  copy_steps(p, steps, copy);
  return copy;
}

auto body_builder::copy_steps(const place &p, std::size_t steps, place &copy)
    -> void {
  for (const auto &step : p.path | std::views::take(steps)) {
    auto next = projection{};
    next.kind = step.kind;
    next.type = step.type;
    next.name = step.name;
    next.index = step.index;
    next.in_bounds = step.in_bounds;
    if (step.subscript != nullptr) {
      next.subscript = copy_fixed(*step.subscript);
    }
    copy.path.push_back(std::move(next));
  }
}

auto body_builder::replaces_owned(const place &target) const -> bool {
  auto before = target.root.type;
  for (const auto &step : target.path) {
    if (src_.types.entry(before).kind == type_kind::ptr_kind) {
      return false;
    }
    before = step.type;
  }
  return !is_copy(target.type());
}

auto body_builder::assign_into(const ast::assign_stmt &assign,
                               ptr_vec<stmt> &out) -> result<void> {
  if (assign.target == nullptr || assign.value == nullptr) {
    return fail("assign_stmt", "no target or value", assign.span);
  }
  const auto compound = assign.op != ast::assign_op::assign;
  if (assign.target->kind == ast::node_kind::index_expr) {
    const auto &index = ast::cast<const ast::index_expr>(*assign.target);
    // The checker records `set_at` for `v[i] op= x` only when no `index_mut`
    // impl updates the element in place.
    if (const auto found = index_callee(index, &semantic::place_record::set_at);
        found.has_value()) {
      if (index.object == nullptr || index.key() == nullptr) {
        return fail("index_expr", "no object or key", assign.span);
      }
      return index_set_into(assign, index, *found, out);
    }
  }
  CORE_TRY(target, place_of(*assign.target, place_access::mutate));
  const auto target_type = target.type();
  auto made = make_node<core::assign>(assign.span);
  auto value = ptr<expr>{};
  auto apply = std::optional<compound_operation>{};
  if (compound) {
    CORE_TRY(operation, compound_operation_of(assign, target_type));
    value = std::move(operation.operand);
    apply = std::move(operation);
  } else {
    CORE_TRY(assigned, value_as(*assign.value, target_type));
    value = std::move(assigned);
  }
  if (apply.has_value() && apply->method.has_value() &&
      target.root.kind == place_root::origin::temporary) {
    // The method borrows the old value, and its other operand may borrow the
    // same collection (`ps[0].name += ps[1].name`). So the old value is read
    // through a shared borrow, and what is left is the store of the result.
    bind_impure_parts(target, /*locals_change=*/true, assign.span, out);
    CORE_TRY(current, read_copy(target));
    if (current.has_value()) {
      bind_value(value, out);
      CORE_TRY(combined, compound_value(assign, *std::move(apply),
                                        *std::move(current), std::move(value)));
      value = std::move(combined);
      apply.reset();
    }
  }
  // Checking an invariant, reading the old value and dropping it each name
  // the target again. An accessor's borrow must not be held while the value
  // is evaluated, whether or not the target is named again.
  auto checked = std::vector<place>{};
  if (compound || inside_invariant(target, /*whole=*/false) || replaces_owned(target) ||
      (target.root.kind == place_root::origin::temporary &&
       !changes_nothing(value.get()))) {
    checked = fix_target(target, /*whole=*/false, value, assign.span, out);
  }
  if (apply.has_value()) {
    made->compound = !apply->method.has_value();
    CORE_TRY(combined, compound_value(assign, *std::move(apply),
                                      pure_copy(target), std::move(value)));
    value = std::move(combined);
  }
  made->target = std::move(target);
  made->value = std::move(value);
  out.push_back(std::move(made));
  return invariant_checks_into(std::move(checked), assign.span, out);
}

auto body_builder::compound_operation_of(const ast::assign_stmt &assign,
                                         type_id target_type)
    -> result<compound_operation> {
  if (const auto found = src_.settled(src_.compound_dispatches, &assign);
      found.has_value()) {
    CORE_TRY(method, callee_of(*found, assign.span));
    const auto params = src_.types.entry(method.signature).args;
    if (params.size() != 2) {
      return fail("missing record: compound_dispatches",
                  std::format("`{}` does not take two parameters", method.name),
                  assign.span);
    }
    CORE_TRY(operand, operand_argument(*assign.value, params[1]));
    return compound_operation{.type = target_type,
                              .binary = ast::binary_op::add,
                              .method = std::move(method),
                              .operand = std::move(operand)};
  }
  const auto op = compound_operator(assign.op);
  const auto kind = src_.types.entry(target_type).kind;
  // A parameter whose domain is only numbers uses the builtin operator.
  if (!op.has_value() ||
      (kind != type_kind::builtin_kind && kind != type_kind::ptr_kind &&
       !scalar_domain(target_type))) {
    return fail("compound assignment",
                std::format("compound assignment to a `{}`",
                            src_.types.display(target_type)),
                assign.span);
  }
  const auto shift = *op == ast::binary_op::shl || *op == ast::binary_op::shr;
  CORE_TRY(value_type, type_of(*assign.value));
  CORE_TRY(operand, value_as(*assign.value,
                             shift ? strip_refs(value_type) : target_type));
  operand->opaque = k_unknown_type; // As in `lent_operand`.
  return compound_operation{.type = target_type,
                            .binary = *op,
                            .method = std::nullopt,
                            .operand = std::move(operand)};
}

auto body_builder::compound_value(const ast::assign_stmt &assign,
                                  compound_operation operation, place current,
                                  ptr<expr> operand) -> result<ptr<expr>> {
  if (!operation.method.has_value()) {
    auto combined = make_node<primitive>(assign.span, operation.type);
    combined->binary = operation.binary;
    combined->operands.push_back(use_of(std::move(current), assign.span));
    combined->operands.push_back(std::move(operand));
    return ptr<expr>(std::move(combined));
  }
  const auto param = src_.types.entry(operation.method->signature).args[0];
  CORE_TRY(record, lending_at(*assign.target));
  auto args = ptr_vec<expr>{};
  CORE_TRY(lhs, lend_place(std::move(current), record, param,
                           assign.target->span));
  if (lhs->key == node_key::none && lhs->kind == node_kind::borrow) {
    lhs->key = key_of(assign.target.get());
  }
  args.push_back(std::move(lhs));
  args.push_back(std::move(operand));
  return exactly(direct_call(*std::move(operation.method), std::move(args),
                             assign.span),
                 operation.type);
}

auto body_builder::index_set_into(const ast::assign_stmt &assign,
                                  const ast::index_expr &index,
                                  const semantic::resolved_callee &set_at,
                                  ptr_vec<stmt> &out) -> result<void> {
  // `v[i] op= x` is `v.set_at(i, v[i] op x)`, with `v`'s place and `i`
  // evaluated once.
  const auto compound = assign.op != ast::assign_op::assign;
  CORE_TRY(type, type_of(index));
  CORE_TRY(store, callee_of(set_at, assign.span));
  const auto params = src_.types.entry(store.signature).args;
  if (params.size() != 3) {
    return fail("missing record: places",
                std::format("`{}` does not take three parameters", store.name),
                assign.span);
  }
  CORE_TRY(object, place_of(*index.object, place_access::mutate));
  CORE_TRY(lending, lending_at(*index.object));
  CORE_TRY(key, argument(*index.key(), params[1], std::nullopt));
  auto operation = std::optional<compound_operation>{};
  auto operand = ptr<expr>{};
  if (compound) {
    CORE_TRY(applied, compound_operation_of(assign, type));
    operand = std::move(applied.operand);
    operation = std::move(applied);
  } else {
    CORE_TRY(assigned, argument(*assign.value, params[2], std::nullopt));
    operand = std::move(assigned);
  }
  const auto named_again = compound || inside_invariant(object, /*whole=*/true);
  // The new value of the element, from the one read out of `from`.
  const auto changed_in = [&](place from) -> result<ptr<expr>> {
    const auto read = [&](const semantic::resolved_callee &resolved)
        -> result<ptr<expr>> {
      CORE_TRY(target, callee_of(resolved, index.span));
      const auto reads = src_.types.entry(target.signature).args;
      if (reads.size() != 2 || !same_here(reads[1], params[1])) {
        return fail("missing record: places",
                    std::format("`{}` does not take the key `{}` takes",
                                target.name, store.name),
                    index.span);
      }
      auto args = ptr_vec<expr>{};
      CORE_TRY(receiver, lend_place(std::move(from), lending, reads[0],
                                    index.object->span));
      args.push_back(std::move(receiver));
      args.push_back(copy_fixed(*key));
      auto called = direct_call(std::move(target), std::move(args), index.span);
      called->key = key_of(&index);
      return called;
    };
    CORE_TRY(current, element_read(index, type, read));
    if (!current.has_value()) {
      return fail("missing record: places",
                  "an element changed through `set_at` with no way to read it",
                  index.span);
    }
    return compound_value(assign, *std::move(operation), *std::move(current),
                          std::move(operand));
  };
  auto checked = std::vector<place>{};
  if (named_again) {
    const auto locals_change = !changes_nothing(operand.get());
    bind_impure_parts(object, locals_change, assign.span, out);
    bind_operand(key, locals_change, out);
    if (operation.has_value() && operation->method.has_value() &&
        object.root.kind == place_root::origin::temporary) {
      // As in `assign_into`: the other operand may borrow what the object's
      // accessor would borrow mutably.
      CORE_TRY(readable, read_copy(object));
      if (readable.has_value()) {
        bind_value(operand, out);
        CORE_TRY(changed, changed_in(*std::move(readable)));
        operand = std::move(changed);
        operation.reset();
      }
    }
    checked = fix_target(object, /*whole=*/true, operand, assign.span, out);
  }
  auto value = ptr<expr>{};
  if (operation.has_value()) {
    CORE_TRY(changed, changed_in(pure_copy(object)));
    value = std::move(changed);
  } else {
    value = std::move(operand);
  }
  if (named_again) {
    // The new value is complete before `set_at` borrows the collection.
    value = use_of(
        bind_part("<assigned value>", std::move(value), assign.span, out),
        assign.span);
  }
  auto args = ptr_vec<expr>{};
  CORE_TRY(receiver, lend_place(std::move(object), lending, params[0],
                                index.object->span));
  if (receiver->key == node_key::none && receiver->kind == node_kind::borrow) {
    receiver->key = key_of(index.object.get());
  }
  mark_checked(*receiver);
  args.push_back(std::move(receiver));
  args.push_back(std::move(key));
  CORE_TRY(passed, exactly(std::move(value), params[2]));
  args.push_back(std::move(passed));
  out.push_back(expr_stmt_of(
      direct_call(std::move(store), std::move(args), assign.span),
      assign.span));
  return invariant_checks_into(std::move(checked), assign.span, out);
}

auto body_builder::stmt_into(const ast::node &node, ptr_vec<stmt> &out)
    -> result<void> {
  if (node.has_error) {
    return fail("error node", "the statement carries a parse error", node.span);
  }
  switch (node.kind) {
  case ast::node_kind::let_stmt: {
    const auto &let_ast = ast::cast<const ast::let_stmt>(node);
    if (let_ast.initializer == nullptr || let_ast.pattern == nullptr) {
      return fail("let_stmt", "no pattern or initializer", node.span);
    }
    const auto function = src_.function_lambdas.find(let_ast.initializer.get());
    if (const auto *written =
            function != src_.function_lambdas.end()
                ? function->second
                : ast::as<const ast::lambda_expr>(let_ast.initializer.get());
        written != nullptr && src_.generic_lambda_instances.contains(written)) {
      return generic_lambda_let(let_ast, *written, out);
    }
    if (is_pattern_let(node)) {
      return fail_unbuilt(unbuilt::destructuring_in_spliced_code, node.span);
    }
    const auto &binding =
        ast::cast<const ast::binding_pattern>(*let_ast.pattern);
    auto value = ptr<expr>{};
    auto type = k_unknown_type;
    if (src_.node_types.contains(let_ast.pattern.get())) {
      CORE_TRY(declared, type_of(*let_ast.pattern));
      type = declared;
      CORE_TRY(init, value_as(*let_ast.initializer, type));
      value = std::move(init);
    } else {
      CORE_TRY(init, value_of(*let_ast.initializer));
      type = init->type;
      value = std::move(init);
    }
    auto made = make_node<let>(node.span);
    made->name = binding.name;
    made->type = type;
    made->is_mut = binding.is_mut;
    made->symbol = declare(binding.name, type, binding.is_mut);
    scopes_.back().at(binding.name).hides_copy = value->hides_copy();
    made->value = std::move(value);
    made->key = key_of(&node);
    made->binding_key = key_of(let_ast.pattern.get());
    out.push_back(std::move(made));
    return {};
  }
  case ast::node_kind::var_stmt: {
    const auto &var = ast::cast<const ast::var_stmt>(node);
    if (var.initializer == nullptr) {
      return fail("var_stmt", "no initializer", node.span);
    }
    auto value = ptr<expr>{};
    auto type = k_unknown_type;
    if (src_.node_types.contains(&var)) {
      CORE_TRY(declared, type_of(var));
      type = declared;
      CORE_TRY(init, value_as(*var.initializer, type));
      value = std::move(init);
    } else {
      CORE_TRY(init, value_of(*var.initializer));
      type = init->type;
      value = std::move(init);
    }
    auto made = make_node<let>(node.span);
    made->name = var.name;
    made->type = type;
    made->is_mut = true;
    made->symbol = declare(var.name, type, true);
    scopes_.back().at(var.name).hides_copy = value->hides_copy();
    made->value = std::move(value);
    made->key = key_of(&node);
    made->binding_key = key_of(&node);
    out.push_back(std::move(made));
    return {};
  }
  case ast::node_kind::expr_stmt: {
    const auto &statement = ast::cast<const ast::expr_stmt>(node);
    if (statement.expr == nullptr) {
      return fail("expr_stmt", "no expression", node.span);
    }
    if (const auto *yielded =
            ast::as<const ast::yield_expr>(statement.expr.get());
        yielded != nullptr) {
      auto made = make_node<jump>(node_kind::yield_stmt, node.span);
      made->suspension = key_of(yielded);
      if (yielded->value != nullptr) {
        CORE_TRY(value, value_as(*yielded->value, yield_type_));
        made->value = std::move(value);
      } else {
        // `yield` alone hands out `unit`.
        auto nothing = make_node<literal>(node.span, unit_type());
        nothing->token = token_kind::kw_unit;
        nothing->spelling = "unit";
        made->value = std::move(nothing);
      }
      out.push_back(std::move(made));
      return {};
    }
    CORE_TRY(value, value_of(*statement.expr));
    out.push_back(expr_stmt_of(std::move(value), node.span));
    return {};
  }
  case ast::node_kind::return_stmt: {
    const auto &ret = ast::cast<const ast::return_stmt>(node);
    auto value = ptr<expr>{};
    if (ret.value != nullptr) {
      CORE_TRY(returned, value_as(*ret.value, body_type_));
      value = std::move(returned);
    }
    CORE_TRY(made, return_of(std::move(value), node.span, &node));
    out.push_back(std::move(made));
    return {};
  }
  case ast::node_kind::break_stmt:
    crew_exits_into(true, node.span, out);
    out.push_back(make_node<jump>(node_kind::break_stmt, node.span));
    out.back()->key = key_of(&node);
    return {};
  case ast::node_kind::continue_stmt:
    crew_exits_into(true, node.span, out);
    out.push_back(make_node<jump>(node_kind::continue_stmt, node.span));
    out.back()->key = key_of(&node);
    return {};
  case ast::node_kind::crew_stmt: {
    const auto &crew = ast::cast<const ast::crew_stmt>(node);
    CORE_TRY(type, type_of(node));
    CORE_TRY(made, crew_of(&node, crew.name, crew.body, node.span, unit_type()));
    // `never` when the body always leaves, so nothing after it is needed.
    made->type = type;
    out.push_back(expr_stmt_of(std::move(made), node.span));
    return {};
  }
  case ast::node_kind::if_stmt: {
    const auto &if_ast = ast::cast<const ast::if_stmt>(node);
    if (if_ast.branches.empty()) {
      return fail("if_stmt", "no branches", node.span);
    }
    CORE_TRY(value,
             if_of(if_ast.branches, if_ast.else_body, 0, node.span, unit_type()));
    out.push_back(expr_stmt_of(std::move(value), node.span));
    return {};
  }
  case ast::node_kind::match_stmt: {
    const auto &match_ast = ast::cast<const ast::match_stmt>(node);
    if (match_ast.subject == nullptr) {
      return fail("match_stmt", "no subject", node.span);
    }
    CORE_TRY(value,
             match_of(*match_ast.subject, match_ast.arms, node.span, unit_type()));
    out.push_back(expr_stmt_of(std::move(value), node.span));
    return {};
  }
  case ast::node_kind::assign_stmt:
    return assign_into(ast::cast<const ast::assign_stmt>(node), out);
  case ast::node_kind::while_stmt: {
    const auto &loop = ast::cast<const ast::while_stmt>(node);
    if (loop.let_pattern != nullptr || loop.let_expr != nullptr) {
      if (loop.let_pattern == nullptr || loop.let_expr == nullptr) {
        return fail("while_stmt", "`while let` is incomplete", node.span);
      }
      const auto outside =
          std::exchange(crews_outside_loop_, open_crews_.size());
      auto made = while_let_of(loop);
      crews_outside_loop_ = outside;
      if (!made.has_value()) {
        return std::unexpected(made.error());
      }
      out.push_back(std::move(*made));
      return {};
    }
    if (loop.condition == nullptr) {
      return fail("while_stmt", "no condition", node.span);
    }
    CORE_TRY(condition, value_as(*loop.condition, src_.types.bool_type()));
    const auto outside =
        std::exchange(crews_outside_loop_, open_crews_.size());
    auto body = block_of(loop.body, node.span, unit_type());
    crews_outside_loop_ = outside;
    if (!body.has_value()) {
      return std::unexpected(body.error());
    }
    auto made = make_node<while_loop>(node.span);
    made->condition = std::move(condition);
    made->body = std::move(*body);
    out.push_back(std::move(made));
    return {};
  }
  case ast::node_kind::for_stmt: {
    const auto outside =
        std::exchange(crews_outside_loop_, open_crews_.size());
    auto made = for_of(ast::cast<const ast::for_stmt>(node));
    crews_outside_loop_ = outside;
    if (!made.has_value()) {
      return std::unexpected(made.error());
    }
    out.push_back(std::move(*made));
    return {};
  }
  case ast::node_kind::scope_stmt: {
    const auto &scope = ast::cast<const ast::scope_stmt>(node);
    CORE_TRY(body, block_of(scope.body, node.span, unit_type()));
    out.push_back(expr_stmt_of(std::move(body), node.span));
    return {};
  }
  case ast::node_kind::splice_stmt: {
    const auto found = src_.settled(src_.spliced_fragments, &node);
    if (!found.has_value() || (*found) == nullptr) {
      return fail("missing record: spliced_fragments", "an unresolved splice",
                  node.span);
    }
    if (const auto *fragment = ast::as<const ast::expr>((*found))) {
      CORE_TRY(value, value_of(*fragment));
      out.push_back(expr_stmt_of(std::move(value), node.span));
      return {};
    }
    if (is_pattern_let(*(*found))) {
      return fail_unbuilt(unbuilt::destructuring_in_spliced_code, node.span);
    }
    return stmt_into(**found, out);
  }
  case ast::node_kind::static_decl:
    return static_decl_into(ast::cast<const ast::static_decl>(node), out);
  case ast::node_kind::asm_stmt:
    return fail_unbuilt(unbuilt::asm_block, node.span);
  case ast::node_kind::use_decl:
    return {}; // it only names things, which the checker looked up
  default:
    return fail(kind_name(node.kind), "a statement with no core form",
                node.span);
  }
}

// ==========================================================================
//  Functions and statics
// ==========================================================================

auto body_builder::function_of(const ast::func_decl &decl, std::string name,
                               std::string module) -> result<ptr<function>> {
  if (decl.has_error) {
    return fail("error node", "the declaration carries a parse error",
                decl.span);
  }
  CORE_TRY(sig, signature_of(decl));
  built_source_ = {decl.body_expr.get()};
  for (const auto &item : decl.body_stmts) {
    built_source_.push_back(item.get());
  }
  for (const auto &contract : decl.contracts) {
    built_source_.push_back(contract.condition.get());
  }
  post_contracts_.clear();
  for (const auto &contract : decl.contracts) {
    if (!contract_checks_) {
      break;
    }
    if (contract.condition == nullptr ||
        src_.elided_contracts.contains(&contract)) {
      continue;
    }
    // A generator's `pre` is checked once, at the top of its body, before
    // the check that it was dropped before it first ran.
    if (sig.coroutine == coroutine_kind::task ||
        (sig.coroutine == coroutine_kind::generator && !contract.is_pre)) {
      return fail("contract", "a condition on a task or a generator's end",
                  contract.span);
    }
    if (!contract.is_pre) {
      post_contracts_.push_back(&contract);
    }
  }
  auto made = make_node<function>();
  made->name = std::move(name);
  made->module = std::move(module);
  module_name_ = made->module;
  decl_ = &decl;
  made->span = decl.span;
  made->declared_name = decl.name;
  made->decl = &decl;
  made->expression_body = decl.body_expr != nullptr;
  made->machine = decl.modifiers.is_machine;
  made->key = key_of(&decl);
  if (sig.coroutine != coroutine_kind::none) {
    // The modifiers' address is a key no other exit uses.
    made->start = key_of(&decl.modifiers);
  }
  made->return_type = sig.result;
  made->body_type = sig.body;
  made->yield_type = sig.yield_type;
  made->coroutine = sig.coroutine;
  made->receiver = sig.receiver;
  made->generic_params = generic_params_;
  made->domains = domains_;
  made->copy_params = copy_params_;
  // A module-level `static def` (or an instance of one); `is_static` alone
  // also marks a static method, which runs like any other function.
  made->compile_time =
      compile_time_ ||
      src_.comptime_only_functions.contains(&decl);
  body_type_ = sig.body;
  yield_type_ = sig.yield_type;
  push_scope();
  // A destructuring parameter is a parameter of its own, named `<param i>`
  // as the old lowerer names it, whose pattern binds at the top of the body.
  auto destructured = std::vector<std::size_t>{};
  for (std::size_t i = 0; i < decl.params.size(); ++i) {
    const auto *pattern = decl.params[i].pattern.get();
    const auto *binding = ast::as<const ast::binding_pattern>(pattern);
    const auto param_name =
        binding != nullptr ? binding->name : std::format("<param {}>", i);
    if (binding == nullptr) {
      destructured.push_back(i);
    }
    made->params.push_back(param{.symbol = declare(param_name, sig.params[i], true),
                                 .name = param_name,
                                 .type = sig.params[i],
                                 .key = key_of(pattern),
                                 .span = decl.params[i].span});
  }
  const auto plain_body = [&]() -> result<ptr<block>> {
    auto built = [&]() -> result<ptr<block>> {
      if (decl.body_expr != nullptr) {
        CORE_TRY(value, value_as(*decl.body_expr, sig.body));
        auto wrapper = make_node<block>(decl.body_expr->span, sig.body);
        wrapper->result = std::move(value);
        return wrapper;
      }
      return block_of(decl.body_stmts, decl.span, sig.body);
    }();
    if (built.has_value()) {
      if (auto checked = contracts_into(decl, **built); !checked.has_value()) {
        return std::unexpected(checked.error());
      }
    }
    return built;
  };
  auto patterns = std::vector<const ast::node *>{};
  for (const auto &written : decl.params) {
    patterns.push_back(written.pattern.get());
  }
  auto body = destructured_body(made->params, patterns, destructured,
                                sig.body, plain_body);
  pop_scope();
  if (!body.has_value()) {
    return std::unexpected(body.error());
  }
  made->body = std::move(*body);
  made->has_captures = has_captures_;
  return made;
}

auto body_builder::destructured_body(
    const std::vector<param> &params, const std::vector<const ast::node *> &written,
    std::span<const std::size_t> destructured, type_id body_type,
    const std::function<result<ptr<block>>()> &body) -> result<ptr<block>> {
  if (destructured.empty()) {
    return body();
  }
  // The first is a pattern `let` of the parameter whose arm holds the rest
  // of the body: the next destructuring parameter's, then the body.
  const auto i = destructured.front();
  const auto &pattern = *written[i];
  const auto span = pattern.span;
  auto subject = place{};
  subject.root.kind = place_root::origin::local;
  subject.root.symbol = params[i].symbol;
  subject.root.name = params[i].name;
  subject.root.type = params[i].type;
  auto context = binding_context{};
  context.subject_access = access_of(subject);
  context.subject_type = subject.type();
  context.parameter = true;
  CORE_TRY(alternatives, alternatives_of(pattern, subject.type(), context));
  CORE_TRY(arm, arm_of(
                    std::move(alternatives), nullptr,
                    [&]() {
                      return destructured_body(params, written,
                                               destructured.subspan(1),
                                               body_type, body);
                    },
                    span, &pattern));
  auto matched = make_node<match_expr>(span, body_type);
  matched->subject = std::move(subject);
  matched->form = match_form::let_pattern;
  // The rest of the body is still the body's scope.
  auto outer = make_node<block>(arm.body->span, body_type);
  outer->key = arm.body->key;
  matched->arms.push_back(std::move(arm));
  if (src_.types.is_unit(body_type)) {
    outer->statements.push_back(expr_stmt_of(std::move(matched), span));
  } else {
    outer->result = std::move(matched);
  }
  return outer;
}

auto spell_integer_bits(std::string_view type_name, unsigned __int128 bits)
    -> std::string {
  return type_name == "int128" || type_name == "uint128"
             ? util::format_wide_decimal(bits)
             : std::to_string(static_cast<std::uint64_t>(bits));
}

auto body_builder::reified(const semantic::reified_value &value,
                           source_span span) -> result<ptr<expr>> {
  using shape = semantic::reified_value::shape;
  CORE_TRY(type, settle(value.type, span));
  auto parts = ptr_vec<expr>{};
  for (const auto &part : value.parts) {
    CORE_TRY(built, reified(part, span));
    parts.push_back(std::move(built));
  }
  switch (value.kind) {
  case shape::scalar: {
    if (value.leaf.kind == comptime::value_kind::function) {
      if (const auto *lambda =
              ast::as<const ast::lambda_expr>(value.leaf.function)) {
        return lambda_of(*lambda);
      }
      return function_ref_of(
          semantic::resolved_callee{
              .decl = ast::as<const ast::func_decl>(value.leaf.function),
              .owner_module = value.leaf.type_name,
              .impl_target_type = "",
              .receiver = nullptr},
          span);
    }
    // A `string` is built from its text, a `str` literal, by the join
    // interpolation uses: each read gets a block of its own.
    if (src_.types.is_owned_string(type)) {
      const auto str = src_.fmt_types.str_type;
      auto args = ptr_vec<expr>{};
      for (const auto &written : {std::string_view(value.leaf.string),
                                  std::string_view{}}) {
        auto lit = make_node<literal>(span, str);
        lit->token = token_kind::string_lit;
        lit->spelling = encode_string_literal(written);
        args.push_back(std::move(lit));
      }
      return intrinsic_call("rt_str_concat", type, std::move(args), {}, span);
    }
    auto lit = make_node<literal>(span, type);
    switch (value.leaf.kind) {
    case comptime::value_kind::integer: {
      const auto base = src_.types.strip_refinement(type);
      const auto &name = src_.types.entry(base).name;
      // An integer of a float type is a literal leaf the program solved as
      // a float after its value was computed (`static for k in [-1, 2]`
      // with `k * 0.5`): it is spelled as the float, since a negative one's
      // bits would read back as a large positive number.
      if (src_.types.is_float(base)) {
        lit->token = token_kind::float_lit;
        lit->spelling =
            std::format("{}", static_cast<double>(value.leaf.integer));
        break;
      }
      // A `char` is its scalar value, which a `char_lit` spells as an
      // escape so any value reads back.
      if (name == "char") {
        lit->token = token_kind::char_lit;
        lit->spelling = std::format(
            "'\\u{{{:x}}}'", static_cast<std::uint32_t>(value.leaf.integer));
        break;
      }
      lit->token = token_kind::int_lit;
      lit->spelling = spell_integer_bits(
          name, static_cast<unsigned __int128>(value.leaf.integer));
      break;
    }
    case comptime::value_kind::floating:
      // The shortest spelling that reads back as the same `double`.
      lit->token = token_kind::float_lit;
      lit->spelling = std::format("{}", value.leaf.floating);
      break;
    case comptime::value_kind::boolean:
      lit->token = value.leaf.boolean ? token_kind::kw_true : token_kind::kw_false;
      lit->spelling = value.leaf.boolean ? "true" : "false";
      break;
    case comptime::value_kind::unit:
      lit->token = token_kind::kw_unit;
      lit->spelling = "unit";
      break;
    default:
      lit->token = token_kind::string_lit;
      lit->spelling = encode_string_literal(value.leaf.string);
      break;
    }
    return ptr<expr>(std::move(lit));
  }
  case shape::array: {
    auto made = make_node<aggregate_init>(node_kind::array_init, span, type);
    made->elements = std::move(parts);
    return ptr<expr>(std::move(made));
  }
  case shape::tuple: {
    auto made = make_node<aggregate_init>(node_kind::tuple_init, span, type);
    made->elements = std::move(parts);
    return ptr<expr>(std::move(made));
  }
  case shape::structure: {
    auto made = make_node<aggregate_init>(node_kind::struct_init, span, type);
    made->elements = std::move(parts);
    made->field_names = value.names;
    const auto *shape = find_shape(src_, type);
    if (shape == nullptr) {
      return fail("missing record: shapes",
                  std::format("no shape for `{}`", src_.types.display(type)),
                  span);
    }
    for (const auto &name : value.names) {
      const auto &fields = shape->fields;
      const auto field =
          std::ranges::find(fields, name, &semantic::field_shape::name);
      if (field == fields.end()) {
        return fail("missing record: shapes",
                    std::format("`{}` has no field `{}`",
                                src_.types.display(type), name),
                    span);
      }
      made->field_indices.push_back(
          static_cast<std::size_t>(field - fields.begin()));
    }
    return ptr<expr>(std::move(made));
  }
  case shape::variant: {
    if (value.names.empty()) {
      return fail("missing record: static_global_defs",
                  "a reified variant with no name", span);
    }
    CORE_TRY(index, variant_index(type, value.names.front(), span));
    auto made = make_node<variant_init>(span, type);
    made->variant = value.names.front();
    made->variant_index = index;
    made->payload = std::move(parts);
    return ptr<expr>(std::move(made));
  }
  case shape::reference: {
    auto lent = make_node<borrow>(span, type);
    lent->of.root.kind = place_root::origin::global;
    lent->of.root.name = value.names.front();
    lent->of.root.module = value.names.back();
    lent->of.root.type = src_.types.entry(type).result;
    return ptr<expr>(std::move(lent));
  }
  case shape::collection:
    break;
  }
  const auto conversion =
      src_.settled(src_.array_literal_conversions, value.conversion);
  if (!conversion.has_value()) {
    return fail("missing record: array_literal_conversions",
                "a reified collection with no `from_array`", span);
  }
  CORE_TRY(array_type, settle((*conversion).array_type, span));
  CORE_TRY(target, callee_of((*conversion).callee, span));
  const auto params = src_.types.entry(target.signature).args;
  if (params.size() != 1) {
    return fail("missing record: array_literal_conversions",
                "the conversion does not take one parameter", span);
  }
  auto inner = make_node<aggregate_init>(node_kind::array_init, span, array_type);
  inner->elements = std::move(parts);
  auto args = ptr_vec<expr>{};
  CORE_TRY(converted, exactly(std::move(inner), params[0]));
  args.push_back(std::move(converted));
  return direct_call(std::move(target), std::move(args), span);
}

namespace {

/// The implicit generic signature of `decl`, if it is one.
[[nodiscard]] auto src_implicit(const emit_source &source,
                                const ast::func_decl &decl)
    -> const semantic::implicit_signature * {
  const auto found = source.implicit_signatures.find(&decl);
  return found == source.implicit_signatures.end() ? nullptr : &found->second;
}

/// Whether the body of `decl` uses a function that is checked per instance,
/// or a template that does and cannot say what it returns.
/// What that function returns is known only for the types it is called with,
/// so `decl` is checked per instance too (chapter 4, "Uses that imply no
/// bound").
[[nodiscard]] auto uses_per_instance(const emit_source &source,
                                     const ast::func_decl &decl) -> bool {
  auto found = source.has_unsaid_call && source.has_unsaid_call(decl);
  const auto check = [&](const auto &records, const auto *node) -> void {
    if (node == nullptr) {
      return;
    }
    const auto record = records.find(node);
    if (record == records.end() || record->second.decl == nullptr) {
      return;
    }
    const auto *signature = src_implicit(source, *record->second.decl);
    found = found || (signature != nullptr && signature->per_instance);
  };
  ast::walk(decl, [&](const ast::node &node) -> bool {
    check(source.resolved_callees, ast::as<const ast::call_expr>(&node));
    check(source.resolved_fn_values, &node);
    return !found;
  });
  return found;
}

} // namespace

auto build_function(const emit_source &source,
                    const template_table &templates,
                    const ast::func_decl &decl, std::string name,
                    std::string module, std::vector<type_id> generic_params,
                    const declared_bounds &stated, const emit_options &options)
    -> result<ptr<function>> {
  auto builder = body_builder(source);
  builder.contract_checks_ = options.contract_checks;
  builder.compile_time_ = options.compile_time;
  builder.open_generic_params(std::move(generic_params), &templates);
  builder.state_bounds(stated);
  if (const auto found = src_implicit(source, decl); found != nullptr) {
    for (const auto &[leaf, param] : found->open_params) {
      const auto settled = source.settle_type(leaf);
      // A leaf a later default answered (`x + 1` ties `x` to the literal,
      // which defaults to `int32`) no longer stands for the parameter, and
      // the body's types read through it would be the default's. A function
      // checked against its bounds has its leaves bound to the parameters.
      if (settled == param) {
        builder.implicit_leaves_.params.insert_or_assign(leaf, param);
        continue;
      }
      if (source.types.entry(settled).kind != type_kind::type_var_kind) {
        return std::unexpected(failure{
            .construct = "implicit generic (checked per instance): implicit "
                         "parameter defaulted (deferred to instances)",
            .detail = std::format("`{}` was settled to `{}` by a default after "
                                  "its body was probed",
                                  source.types.display(param),
                                  source.types.display(settled)),
            .span = decl.span,
            .per_instance = true});
      }
      builder.implicit_leaves_.params.insert_or_assign(settled, param);
    }
    // A body with a use no bound describes is checked per instance only
    // (chapter 4, "Uses that imply no bound"), and its template may need
    // what only an instance has. One checked against its bounds builds like
    // any template.
    auto built = builder.function_of(decl, std::move(name), std::move(module));
    if (built.has_value()) {
      CORE_CHECK(builder.finish(**built));
    }
    if (!built.has_value() && !builder.generic_params_.empty() &&
        found->per_instance) {
      built.error().construct = std::format(
          "implicit generic (checked per instance): {}",
          built.error().construct);
      built.error().per_instance = true;
    }
    return built;
  }
  auto built = builder.function_of(decl, std::move(name), std::move(module));
  if (built.has_value()) {
    CORE_CHECK(builder.finish(**built));
  }
  if (!built.has_value() && !builder.generic_params_.empty() &&
      uses_per_instance(source, decl)) {
    built.error().construct =
        std::format("uses a function checked per instance: {}",
                    built.error().construct);
    built.error().per_instance = true;
  }
  return built;
}

auto build_expression_function(const emit_source &source,
                               const ast::expr &expr,
                               std::span<const expression_capture> captures,
                               std::string name, std::string module)
    -> result<ptr<function>> {
  auto builder = body_builder(source);
  builder.compile_time_ = true;
  builder.fresh_static_reads_ = true;
  builder.built_source_ = {&expr};
  CORE_TRY(type, builder.type_of(expr));
  auto made = make_node<function>();
  made->name = std::move(name);
  made->module = std::move(module);
  builder.module_name_ = made->module;
  made->span = expr.span;
  made->declared_name = made->name;
  made->return_type = type;
  made->body_type = type;
  made->compile_time = true;
  // The drop schedule names the parameters by their keys, and drops them
  // after the value is worked out.
  made->key = builder.key_of(made.get());
  builder.body_type_ = type;
  builder.push_scope();
  for (const auto &capture : captures) {
    CORE_TRY(param_type, builder.settle(capture.type, expr.span));
    made->params.push_back(
        param{.symbol = builder.declare(capture.name, param_type, true),
              .name = capture.name,
              .type = param_type,
              .key = builder.key_of(&capture),
              .span = expr.span});
  }
  auto value = builder.value_as(expr, type);
  builder.pop_scope();
  if (!value.has_value()) {
    return std::unexpected(value.error());
  }
  auto body = make_node<block>(expr.span, type);
  body->result = std::move(*value);
  made->body = std::move(body);
  made->has_captures = builder.has_captures_;
  CORE_CHECK(builder.finish(*made));
  return made;
}

auto build_intrinsic_signature(const emit_source &source,
                               const ast::func_decl &decl,
                               std::vector<type_id> generic_params)
    -> result<type_id> {
  auto builder = body_builder(source);
  builder.open_generic_params(std::move(generic_params), nullptr);
  CORE_TRY(sig, builder.signature_of(decl));
  return sig.fn_type;
}

auto build_static_value(const emit_source &source,
                        const semantic::static_global_def &def,
                        std::string module, source_span span,
                        const emit_options &options) -> result<ptr<function>> {
  auto builder = body_builder(source);
  builder.contract_checks_ = options.contract_checks;
  builder.compile_time_ = options.compile_time;
  CORE_TRY(type, builder.settle(def.type, span));
  auto made = make_node<function>();
  made->name = def.name;
  made->module = std::move(module);
  builder.module_name_ = made->module;
  made->span = span;
  made->declared_name = made->name;
  made->return_type = type;
  made->body_type = type;
  made->compile_time = options.compile_time;
  made->key = builder.key_of(made.get());
  builder.body_type_ = type;
  builder.push_scope();
  auto value = builder.reified(def.value, span);
  builder.pop_scope();
  if (!value.has_value()) {
    return std::unexpected(value.error());
  }
  auto body = make_node<block>(span, type);
  body->result = std::move(*value);
  made->body = std::move(body);
  made->has_captures = builder.has_captures_;
  CORE_CHECK(builder.finish(*made));
  return made;
}

} // namespace cinder::core
