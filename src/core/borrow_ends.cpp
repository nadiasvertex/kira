// The invariant checks where mutable borrows end. See `borrow_ends.h`.

#include "src/core/borrow_ends.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "src/core/children.h"
#include "src/core/ownership.h"
#include "src/semantic/ownership_check.h"

namespace cinder::core {
namespace {

using where = check_points::point::where;

/// A guard with what it is attached to: the place its object is a part of,
/// and, for a pattern's name, the arm and the name's path.
struct attached {
  borrow_guard *guard = nullptr;
  place *of = nullptr;
  match_arm *arm = nullptr;
  const pattern_binding *binding = nullptr;
};

class placer {
public:
  placer(function &fn, const program_facts &facts, const check_points &points)
      : fn_(fn), facts_(facts), points_(points) {
    collect(*fn.body);
  }

  auto place_checks(
      const std::set<std::pair<std::uint32_t, std::uint32_t>> &ends) -> void {
    auto used = std::set<std::uint32_t>{};
    for (const auto &[point, guard] : ends) {
      const auto &at = points_.points[point];
      auto &checks = checks_[at.in][{at.form, at.at}];
      // Two borrows of parts of one object may end together.
      if (std::ranges::none_of(checks, [&](std::uint32_t other) {
            return same_object(*guards_.at(other).guard,
                               *guards_.at(guard).guard);
          })) {
        checks.push_back(guard);
        used.insert(guard);
      }
    }
    // An outer object has a higher id, and its pointer is taken first: the
    // steps to an inner one start from there.
    for (const auto id : used | std::views::reverse) {
      auto &held = guards_.at(id);
      if (held.guard->by == borrow_guard::naming::pointer) {
        const auto &home = points_.holders.at(id);
        holders_[home.in][home.at].push_back(std::move(held.guard->holder));
        hold_address(held);
      }
    }
    for (const auto id : used) {
      if (guards_.at(id).guard->by == borrow_guard::naming::binding) {
        bind_object(guards_.at(id));
      }
    }
    for (auto *at : blocks_) {
      rewrite(*at);
    }
    for (auto &[bindings, name] : late_names_) {
      bindings->push_back(std::move(name));
    }
  }

private:
  function &fn_;
  const program_facts &facts_;
  const check_points &points_;
  std::map<std::uint32_t, attached> guards_;
  std::vector<block *> blocks_;
  /// The checks to add to each block, by where in it.
  using position = std::pair<where, const stmt *>;
  std::unordered_map<const block *, std::map<position, std::vector<std::uint32_t>>>
      checks_;
  std::unordered_map<const block *, std::map<const stmt *, ptr_vec<stmt>>>
      holders_;
  /// The names to add, and the bindings they join. Added last:
  /// until then `attached::binding` points into the same lists.
  std::vector<std::pair<std::vector<pattern_binding> *, pattern_binding>>
      late_names_;

  auto collect(node &at) -> void {
    if (at.kind == node_kind::block) {
      blocks_.push_back(&static_cast<block &>(at));
    } else if (at.kind == node_kind::borrow) {
      auto &lent = static_cast<borrow &>(at);
      for (auto &guard : lent.guards) {
        guards_.emplace(guard->id, attached{.guard = guard.get(), .of = &lent.of});
      }
    } else if (at.kind == node_kind::match_expr) {
      auto &matched = static_cast<match_expr &>(at);
      for (auto &arm : matched.arms) {
        for (auto &alternative : arm.alternatives) {
          for (auto &bound : alternative.bindings) {
            for (auto &guard : bound.guards) {
              guards_.emplace(guard->id, attached{.guard = guard.get(),
                                                  .of = &matched.subject,
                                                  .arm = &arm,
                                                  .binding = &bound});
            }
          }
        }
      }
    }
    for_each_child(at, [this](node &child) { collect(child); });
  }

  /// The object the check of `guard` borrows, when it names it by its place.
  [[nodiscard]] static auto object_of(const borrow_guard &guard)
      -> const place * {
    if (guard.by != borrow_guard::naming::place) {
      return nullptr;
    }
    const auto &checked = static_cast<const block &>(
        *static_cast<const expr_stmt &>(*guard.check).value);
    const auto &self = static_cast<const let &>(*checked.statements.front());
    return &static_cast<const borrow &>(*self.value).of;
  }

  [[nodiscard]] static auto same_object(const borrow_guard &a,
                                        const borrow_guard &b) -> bool {
    const auto *left = object_of(a);
    const auto *right = object_of(b);
    return left != nullptr && right != nullptr &&
           left->root.symbol == right->root.symbol &&
           std::ranges::equal(left->path, right->path,
                              [](const projection &x, const projection &y) {
                                return x.kind == y.kind && x.index == y.index &&
                                       x.name == y.name;
                              });
  }

  auto key() -> node_key { return static_cast<node_key>(fn_.next_key++); }

  template <typename T> auto statement(source_span span) -> std::unique_ptr<T> {
    auto made = std::make_unique<T>(span);
    made->key = key();
    return made;
  }

  /// Makes the place `held` is attached to go through the guard's pointer:
  /// `{ p = &mut <object>; p }`, then the steps after the object.
  auto hold_address(attached &held) -> void {
    auto &of = *held.of;
    auto &guard = *held.guard;
    const auto steps = static_cast<std::ptrdiff_t>(
        std::min(guard.steps, of.path.size()));
    const auto span = guard.check->span;
    auto &hold = static_cast<assign &>(*guard.hold);
    auto &lent = static_cast<borrow &>(*static_cast<cast &>(*hold.value).operand);
    const auto pointer_type = hold.target.root.type;
    auto pointer = place{};
    pointer.root.symbol = hold.target.root.symbol;
    pointer.root.name = hold.target.root.name;
    pointer.root.type = pointer_type;
    lent.of.root = std::move(of.root);
    std::move(of.path.begin(), of.path.begin() + steps,
              std::back_inserter(lent.of.path));
    of.path.erase(of.path.begin(), of.path.begin() + steps);
    auto taken = std::make_unique<block>(span, pointer_type);
    taken->statements.push_back(std::move(guard.hold));
    auto read = std::make_unique<use>(span, pointer_type);
    read->key = key();
    read->from = std::move(pointer);
    taken->result = std::move(read);
    auto step = projection{};
    step.kind = projection::step::deref;
    step.type = guard.type;
    of.path.insert(of.path.begin(), std::move(step));
    of.root = place_root{};
    of.root.kind = place_root::origin::temporary;
    of.root.type = pointer_type;
    of.root.value = std::move(taken);
    // The other guards count their steps from the new root.
    for (auto &[id, other] : guards_) {
      if (other.of == &of && other.guard != &guard &&
          std::cmp_greater_equal(other.guard->steps, steps)) {
        other.guard->steps -= static_cast<std::size_t>(steps) - 1;
      }
    }
  }

  /// Gives the object of a pattern's guard a name of its own in the arm.
  auto bind_object(attached &held) -> void {
    auto &guard = *held.guard;
    auto name = pattern_binding{};
    name.symbol = guard.symbol;
    name.name = "<guarded>";
    name.type = guard.type;
    name.how = pattern_binding::mode::alias;
    name.span = held.binding->span;
    name.key = key();
    const auto steps = guard.steps - held.of->path.size();
    for (const auto &step : held.binding->path | std::views::take(steps)) {
      auto next = projection{};
      next.kind = step.kind;
      next.type = step.type;
      next.name = step.name;
      next.index = step.index;
      name.path.push_back(std::move(next));
    }
    late_names_.emplace_back(&held.arm->alternatives.front().bindings,
                             std::move(name));
  }

  auto add_checks(const std::vector<std::uint32_t> &of, ptr_vec<stmt> &out)
      -> void {
    for (const auto id : of) {
      const auto &check = *guards_.at(id).guard->check;
      auto made = std::make_unique<borrow_end_check>(check.span);
      made->key = key();
      made->check = &check;
      out.push_back(std::move(made));
    }
  }

  /// `let name = value`, and a read of it.
  auto held_value(std::string name, ptr<expr> value, ptr_vec<stmt> &out)
      -> ptr<expr> {
    const auto type = value->type;
    const auto span = value->span;
    auto bound = statement<let>(span);
    bound->symbol = fn_.next_symbol++;
    bound->name = std::move(name);
    bound->type = type;
    bound->value = std::move(value);
    const auto copied = facts_.is_copy(type, fn_.copy_params);
    if (!copied) {
      bound->binding_key = key();
    }
    auto read = std::make_unique<use>(span, type);
    read->key = key();
    read->how = copied ? use::mode::copy : use::mode::move;
    read->from.root.symbol = bound->symbol;
    read->from.root.name = bound->name;
    read->from.root.type = type;
    out.push_back(std::move(bound));
    return read;
  }

  auto rewrite(block &at) -> void {
    const auto checks = checks_.find(&at);
    const auto holders = holders_.find(&at);
    if (checks == checks_.end() && holders == holders_.end()) {
      return;
    }
    auto made = ptr_vec<stmt>{};
    const auto before = [&](const stmt *next) -> void {
      if (checks != checks_.end()) {
        if (const auto found = checks->second.find({where::before, next});
            found != checks->second.end()) {
          add_checks(found->second, made);
        }
      }
      if (holders != holders_.end()) {
        if (const auto found = holders->second.find(next);
            found != holders->second.end()) {
          std::ranges::move(found->second, std::back_inserter(made));
        }
      }
    };
    for (auto &statement : at.statements) {
      before(statement.get());
      if (checks != checks_.end()) {
        if (const auto found =
                checks->second.find({where::returned, statement.get()});
            found != checks->second.end()) {
          made.push_back(checked_return(std::move(statement), found->second));
          continue;
        }
      }
      made.push_back(std::move(statement));
    }
    before(nullptr);
    at.statements = std::move(made);
    if (checks != checks_.end()) {
      if (const auto found = checks->second.find({where::result, nullptr});
          found != checks->second.end()) {
        at.result = checked_value(std::move(at.result), found->second);
      }
    }
  }

  /// `{ let v = value; <checks>; v }`.
  auto checked_value(ptr<expr> value, const std::vector<std::uint32_t> &of)
      -> ptr<expr> {
    auto made = std::make_unique<block>(value->span, value->type);
    if (facts_.types().is_unit(value->type)) {
      auto alone = statement<expr_stmt>(value->span);
      alone->value = std::move(value);
      made->statements.push_back(std::move(alone));
      add_checks(of, made->statements);
      return made;
    }
    auto read = held_value("<checked>", std::move(value), made->statements);
    add_checks(of, made->statements);
    made->result = std::move(read);
    return made;
  }

  /// `return value` as `{ let return = value; <checks>; return return }`,
  /// the shape a return through postconditions has.
  auto checked_return(ptr<stmt> leave, const std::vector<std::uint32_t> &of)
      -> ptr<stmt> {
    const auto span = leave->span;
    auto &jumped = static_cast<jump &>(*leave);
    const auto unit = static_cast<const expr_stmt &>(
                          *guards_.at(of.front()).guard->check)
                          .value->type;
    auto exit = std::make_unique<block>(span, unit);
    jumped.value =
        held_value("return", std::move(jumped.value), exit->statements);
    add_checks(of, exit->statements);
    const auto continues = std::exchange(leave->continues_statement, false);
    exit->statements.push_back(std::move(leave));
    auto made = statement<expr_stmt>(span);
    made->continues_statement = continues;
    made->value = std::move(exit);
    return made;
  }
};

} // namespace

auto check_borrow_ends(function &fn, const program_facts &facts,
                       const semantic::ownership::summary_table *summaries)
    -> void {
  if (!std::exchange(fn.guarded, false)) {
    return;
  }
  auto points = check_points{};
  auto context = graph_context{};
  context.summaries = summaries;
  context.ends = &points;
  auto ends = std::set<std::pair<std::uint32_t, std::uint32_t>>{};
  for (const auto &graph : ownership_graphs(fn, facts, &context)) {
    for (const auto &end : semantic::ownership::borrow_ends_of(
             graph, facts.types(), facts.classes())) {
      ends.emplace(end.point, end.guard);
    }
  }
  if (ends.empty()) {
    return;
  }
  placer(fn, facts, points).place_checks(ends);
}

} // namespace cinder::core
