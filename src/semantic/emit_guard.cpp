// The invariant checks made where a mutable borrow ends (ch. 34; spec/
// specification/05-implementation/70-the-typed-core.md).
//
// A `&mut` borrow of a part of an object lets the object change for as long as
// the borrow lives, so the object's invariant is checked where it ends. Only
// the ownership graph knows where that is. Here each borrow is given the
// checks of the objects around it (`borrow_guard`), and
// `core::check_borrow_ends` places them.

#include <algorithm>
#include <cstdint>
#include <ranges>
#include <span>
#include <utility>

#include "src/core/children.h"
#include "src/core/keys.h"
#include "src/semantic/emit_builder.h"

namespace cinder::core {

using semantic::type_kind;

namespace {

/// Whether a step leads to the same storage however often it is followed.
[[nodiscard]] auto is_steady(const projection &step) -> bool {
  return step.kind == projection::step::field ||
         step.kind == projection::step::tuple_element ||
         step.kind == projection::step::deref;
}

[[nodiscard]] auto step_copy(const projection &step) -> projection {
  auto copy = projection{};
  copy.kind = step.kind;
  copy.type = step.type;
  copy.name = step.name;
  copy.index = step.index;
  return copy;
}

} // namespace

auto body_builder::finish(function &made) -> result<void> {
  CORE_CHECK(guard_borrows(made));
  complete_keys(made, next_key_);
  made.next_key = next_key_;
  made.next_symbol = next_symbol_;
  return {};
}

auto body_builder::guard_borrows(function &made) -> result<void> {
  // A template is not lowered, and its instances have guards of their own.
  if (!contract_checks_ || !made.generic_params.empty() ||
      made.body == nullptr) {
    return {};
  }
  push_scope();
  auto next = std::uint32_t{0};
  auto done = guard_node(*made.body, next);
  pop_scope();
  made.guarded = next > 0;
  return done;
}

auto body_builder::guard_node(node &at, std::uint32_t &next) -> result<void> {
  auto done = result<void>{};
  for_each_child(at, [&](node &child) {
    if (done.has_value()) {
      done = guard_node(child, next);
    }
  });
  CORE_CHECK(std::move(done));
  if (at.kind == node_kind::borrow) {
    auto &lent = static_cast<borrow &>(at);
    if (lent.is_mut && !lent.checked) {
      CORE_TRY(guards, guards_of(lent.of, {}, /*whole=*/true, at.span, next));
      lent.guards = std::move(guards);
    }
    return {};
  }
  if (at.kind != node_kind::match_expr) {
    return {};
  }
  auto &matched = static_cast<match_expr &>(at);
  for (auto &arm : matched.arms) {
    // The names of a `|` pattern stand for a different part in each
    // alternative, and the ownership graph reads them from the first.
    if (arm.alternatives.size() != 1) {
      continue;
    }
    for (auto &bound : arm.alternatives.front().bindings) {
      if (bound.how == pattern_binding::mode::alias && bound.writable) {
        CORE_TRY(guards, guards_of(matched.subject, bound.path,
                                   /*whole=*/false, bound.span, next));
        bound.guards = std::move(guards);
      }
    }
  }
  return {};
}

auto body_builder::guards_of(const place &p, std::span<const projection> rest,
                             bool whole, source_span span,
                             std::uint32_t &next)
    -> result<ptr_vec<borrow_guard>> {
  using naming = borrow_guard::naming;
  auto out = ptr_vec<borrow_guard>{};
  // A `static` never changes, and a value of a statement's own is gone when
  // the statement ends.
  if (p.root.kind == place_root::origin::global ||
      (p.root.kind == place_root::origin::temporary &&
       !is_ref(p.root.type))) {
    return out;
  }
  const auto total = p.path.size() + rest.size();
  for (auto steps = total + (whole ? 1 : 0); steps-- > 0;) {
    const auto type = steps > p.path.size()
                          ? rest[steps - p.path.size() - 1].type
                          : type_after(p, steps);
    if (invariant_of(type) == nullptr) {
      continue;
    }
    const auto in_subject = std::min(steps, p.path.size());
    const auto steady =
        p.root.kind == place_root::origin::local &&
        std::ranges::all_of(p.path | std::views::take(in_subject),
                            is_steady) &&
        std::ranges::all_of(rest.first(steps - in_subject), is_steady);
    const auto by = steady ? naming::place
                    : !rest.empty() && steps >= p.path.size()
                        ? naming::binding
                        : naming::pointer;
    CORE_TRY(guard, guard_of(by, p, rest, steps, type, span));
    guard->id = next++;
    out.push_back(std::move(guard));
  }
  return out;
}

auto body_builder::guard_of(borrow_guard::naming by, const place &p,
                            std::span<const projection> rest,
                            std::size_t steps, type_id type, source_span span)
    -> result<ptr<borrow_guard>> {
  auto guard = std::make_unique<borrow_guard>();
  guard->by = by;
  guard->steps = steps;
  guard->type = type;
  auto object = place{};
  auto pointer = ptr<let>{};
  const auto null = [&]() -> ptr<expr> {
    auto made = make_node<cast>(span, src_.types.ptr_to(type, true));
    made->operand = int_literal(0, src_.types.usize_type(), span);
    return made;
  };
  switch (by) {
  case borrow_guard::naming::place: {
    const auto in_subject = std::min(steps, p.path.size());
    object = pure_copy(p, in_subject);
    for (const auto &step : rest.first(steps - in_subject)) {
      object.path.push_back(step_copy(step));
    }
    break;
  }
  case borrow_guard::naming::binding:
    guard->symbol = mint();
    object.root.symbol = guard->symbol;
    object.root.name = "<guarded>";
    object.root.type = type;
    break;
  case borrow_guard::naming::pointer: {
    pointer = let_of("<guarded>", src_.types.ptr_to(type, true), true, null(),
                     span);
    object = place_from_value(read_local(*pointer, span));
    auto step = projection{};
    step.kind = projection::step::deref;
    step.type = type;
    object.path.push_back(std::move(step));
    auto address = make_node<cast>(span, pointer->type);
    auto lent = make_node<borrow>(span, src_.types.ref_to(type, true));
    lent->is_mut = true;
    address->operand = std::move(lent);
    auto hold = make_node<assign>(span);
    hold->target = place_from_value(read_local(*pointer, span));
    hold->value = std::move(address);
    guard->hold = std::move(hold);
    break;
  }
  }
  auto objects = std::vector<place>{};
  objects.push_back(std::move(object));
  auto checks = ptr_vec<stmt>{};
  CORE_CHECK(invariant_checks_into(std::move(objects), span, checks));
  if (pointer == nullptr) {
    guard->check = std::move(checks.front());
    return guard;
  }
  // `if p != null: <check>; p = null`: a path that did not make the borrow
  // has nothing to check.
  auto held = make_node<primitive>(span, src_.types.bool_type());
  held->binary = ast::binary_op::bang_eq;
  held->operands.push_back(read_local(*pointer, span));
  held->operands.push_back(null());
  auto done = make_node<assign>(span);
  done->target = place_from_value(read_local(*pointer, span));
  done->value = null();
  auto test = make_node<if_expr>(span, unit_type());
  test->condition = std::move(held);
  test->then_branch = make_node<block>(span, unit_type());
  test->then_branch->statements.push_back(std::move(checks.front()));
  test->then_branch->statements.push_back(std::move(done));
  guard->check = expr_stmt_of(std::move(test), span);
  guard->holder = std::move(pointer);
  return guard;
}

} // namespace cinder::core
