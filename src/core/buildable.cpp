#include "src/core/buildable.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace cinder::core {
namespace {

using semantic::symbol_id;
using semantic::type_kind;

template <typename T> [[nodiscard]] auto as(const node &from) -> const T & {
  return static_cast<const T &>(from);
}

/// The walk behind `may_suspend`.
class suspension_scan {
public:
  [[nodiscard]] auto operator()(const node &at) const -> bool {
    using k = node_kind;
    switch (at.kind) {
    case k::await_expr:
      return true;
    case k::return_stmt:
    case k::break_stmt:
    case k::continue_stmt:
      // A jump the elaboration made up (a loop's exit) is no source jump.
      return at.key != node_key::none;
    case k::lambda:
    case k::literal:
    case k::value_param:
    case k::function_ref:
    case k::yield_stmt:
      return false;
    case k::host_call:
      return any(as<host_call>(at).args);
    case k::use:
      return in_place(as<use>(at).from);
    case k::borrow:
      return in_place(as<borrow>(at).of);
    case k::call:
      return in_call(as<call>(at));
    case k::primitive:
      return any(as<primitive>(at).operands);
    case k::cast:
      return (*this)(*as<cast>(at).operand);
    case k::tuple_init:
    case k::array_init:
    case k::struct_init:
      return any(as<aggregate_init>(at).elements);
    case k::variant_init:
      return any(as<variant_init>(at).payload);
    case k::block:
      return any(as<block>(at).statements) || one(as<block>(at).result);
    case k::if_expr:
      return one(as<if_expr>(at).condition) ||
             one(as<if_expr>(at).then_branch) ||
             one(as<if_expr>(at).else_branch);
    case k::match_expr: {
      const auto &matched = as<match_expr>(at);
      return matched.form == match_form::try_operator ||
             in_place(matched.subject) ||
             std::ranges::any_of(matched.arms, [&](const auto &arm) -> bool {
               return one(arm.guard) || one(arm.body);
             });
    }
    case k::let:
      return one(as<let>(at).value);
    case k::assign:
      return in_place(as<assign>(at).target) || one(as<assign>(at).value);
    case k::expr_stmt:
      return one(as<expr_stmt>(at).value);
    case k::while_loop:
      return one(as<while_loop>(at).condition) ||
             one(as<while_loop>(at).body) || one(as<while_loop>(at).step);
    case k::contract_check:
      return one(as<contract_check>(at).condition);
    }
    return false;
  }

private:
  template <typename T> [[nodiscard]] auto one(const ptr<T> &at) const -> bool {
    return at != nullptr && (*this)(*at);
  }

  template <typename T>
  [[nodiscard]] auto any(const ptr_vec<T> &all) const -> bool {
    return std::ranges::any_of(all,
                               [&](const auto &at) -> bool { return one(at); });
  }

  [[nodiscard]] auto in_place(const place &at) const -> bool {
    return one(at.root.value) ||
           std::ranges::any_of(at.path, [&](const auto &step) -> bool {
             return one(step.subscript);
           });
  }

  [[nodiscard]] auto in_call(const call &made) const -> bool {
    if (made.target.kind == callee::form::intrinsic) {
      const auto &name = made.target.name;
      if (name == "await_par" || name == "await_race" || name == "crew_new" ||
          name == "crew_errors" || name == "task_get" ||
          name == "task_yield") {
        return true;
      }
      // `on(...)` not awaited makes a task of its own.
      if (name == "on_cpu" || name == "on_io" || name == "task_block") {
        return false;
      }
    }
    return one(made.target.value) || any(made.args);
  }
};

/// Whether some value of the subject's type fails `test`.
[[nodiscard]] auto can_fail(const pattern_test &test) -> bool {
  switch (test.kind) {
  case pattern_test::form::any:
    return false;
  case pattern_test::form::literal:
  case pattern_test::form::range:
  case pattern_test::form::variant:
    return true;
  default:
    return std::ranges::any_of(test.parts, can_fail);
  }
}

template <typename Predicate>
[[nodiscard]] auto any_test(const pattern_test &test, Predicate &&holds)
    -> bool {
  return holds(test) ||
         std::ranges::any_of(test.parts, [&](const auto &part) -> bool {
           return any_test(part, holds);
         });
}

/// Reads one function's body, tracking what a wait or a jump at each node
/// would have to leave.
class body_scan {
public:
  body_scan(const program_facts &facts, const module &owner,
            const function &source, std::vector<emission_gap> &found)
      : facts_(facts), module_(owner), function_(source), found_(found) {}

  auto run() -> void {
    context_.in_task = function_.coroutine == coroutine_kind::task;
    if (context_.in_task) {
      check_task_result(function_.body_type, function_.span);
    }
    visit(function_.body.get());
  }

private:
  /// What surrounds the node being read, in its own lambda.
  struct context {
    /// Inside a task's body, where a wait is a statement of its own that
    /// goes ahead of the one being read.
    bool in_task = false;
    /// Nested expressions that run only sometimes, within one statement.
    int conditional = 0;
    /// Branches of an `if` or a `match` that make a value.
    int value_branches = 0;
    /// Values that need a drop and are finished before the node, but belong
    /// to a value or a call that is not.
    int held = 0;
    /// `held` where the innermost loop starts.
    int held_at_loop = 0;
    /// What this lambda captured.
    std::unordered_set<symbol_id> captures{};
  };

  const program_facts &facts_;
  const module &module_;
  const function &function_;
  std::vector<emission_gap> &found_;
  context context_{};
  /// Names that stand for a part of a value behind a reference.
  std::unordered_set<symbol_id> borrowed_;
  std::unordered_map<type_id, bool> droppable_;
  std::unordered_map<type_id, bool> owns_array_;

  auto report(unbuilt feature, source_span span) -> void {
    const auto known = std::ranges::any_of(found_, [&](const auto &gap) {
      return gap.feature == feature && gap.file_id == module_.file_id &&
             gap.span.start == span.start && gap.span.end == span.end;
    });
    if (known) {
      return; // Another instance of the same template has it.
    }
    found_.push_back(emission_gap{.module = module_.name,
                                  .function = function_.name,
                                  .file_id = module_.file_id,
                                  .span = span,
                                  .construct = {},
                                  .detail = {},
                                  .feature = feature});
  }

  // --- Types -------------------------------------------------------------

  [[nodiscard]] auto needs_drop(type_id type) -> bool {
    const auto stripped = facts_.types().strip_refinement(type);
    if (const auto known = droppable_.find(stripped);
        known != droppable_.end()) {
      return known->second;
    }
    droppable_.emplace(stripped, false);
    const auto answer = computes_drop(stripped);
    droppable_.insert_or_assign(stripped, answer);
    return answer;
  }

  [[nodiscard]] auto computes_drop(type_id type) -> bool {
    const auto &entry = facts_.types().entry(type);
    if (entry.kind == type_kind::builtin_generic_kind &&
        entry.name == "uninit") {
      return false;
    }
    if (facts_.drop_plans().contains(type) ||
        entry.kind == type_kind::fn_kind) {
      return true;
    }
    if (entry.kind == type_kind::array_kind) {
      return entry.array_size != std::uint64_t{0} && needs_drop(entry.result);
    }
    if (entry.kind == type_kind::tuple_kind) {
      const auto members = entry.args;
      return std::ranges::any_of(
          members, [&](type_id member) { return needs_drop(member); });
    }
    if (const auto shape = facts_.shapes().find(type);
        shape != facts_.shapes().end()) {
      return std::ranges::any_of(shape->second.fields, [&](const auto &field) {
        return needs_drop(field.type);
      });
    }
    return false;
  }

  [[nodiscard]] auto is_ref(type_id type) const -> bool {
    return facts_.types().entry(type).kind == type_kind::ref_kind;
  }

  [[nodiscard]] auto is_sum(type_id type) const -> bool {
    const auto shape =
        facts_.shapes().find(facts_.types().strip_refinement(type));
    return shape != facts_.shapes().end() && !shape->second.variants.empty();
  }

  [[nodiscard]] auto behind_reference(const place &at) const -> bool {
    return is_ref(at.root.type) || borrowed_.contains(at.root.symbol) ||
           std::ranges::any_of(at.path, [&](const auto &step) -> bool {
             return step.kind == projection::step::deref || is_ref(step.type);
           });
  }

  /// Whether a value of `type` holds an array whose elements need a drop.
  [[nodiscard]] auto owns_array(type_id type) -> bool {
    const auto stripped = facts_.types().strip_refinement(type);
    if (const auto known = owns_array_.find(stripped);
        known != owns_array_.end()) {
      return known->second;
    }
    owns_array_.emplace(stripped, false); // For a type that holds itself.
    const auto answer = computes_owned_array(stripped);
    owns_array_.insert_or_assign(stripped, answer);
    return answer;
  }

  [[nodiscard]] auto computes_owned_array(type_id stripped) -> bool {
    const auto plan = facts_.drop_plans().find(stripped);
    if (plan == facts_.drop_plans().end()) {
      const auto entry = facts_.types().entry(stripped);
      return (entry.kind == type_kind::array_kind && needs_drop(stripped)) ||
             (entry.kind == type_kind::tuple_kind &&
              std::ranges::any_of(entry.args, [&](type_id member) {
                return owns_array(member);
              }));
    }
    const auto &parts = plan->second;
    return parts.element.has_value() ||
           std::ranges::any_of(
               parts.droppable_fields,
               [&](const auto &field) { return owns_array(field.second); }) ||
           std::ranges::any_of(parts.variant_drops, [&](const auto &variant) {
             return std::ranges::any_of(variant.droppable_payloads,
                                        [&](const auto &payload) {
                                          return owns_array(payload.second);
                                        });
           });
  }

  /// Whether `type` is, or refers to, an array or a slice whose elements need
  /// a drop. A loop over one reads each element into a name of its own.
  [[nodiscard]] auto holds_owned_elements(type_id type) -> bool {
    auto entry = facts_.types().entry(facts_.types().strip_refinement(type));
    while (entry.kind == type_kind::ref_kind) {
      entry = facts_.types().entry(facts_.types().strip_refinement(entry.result));
    }
    if (entry.kind == type_kind::array_kind) {
      return needs_drop(entry.result);
    }
    return entry.kind == type_kind::builtin_generic_kind &&
           (entry.name == "slice" || entry.name == "slice_mut") &&
           entry.args.size() == 1 && needs_drop(entry.args.front());
  }

  /// What a task hands over: `result` is the type its body returns.
  auto check_task_result(type_id result, source_span span) -> void {
    const auto entry = facts_.types().entry(result);
    if (entry.name == "result" && entry.args.size() == 2 &&
        facts_.types().entry(entry.args[1]).name == "never") {
      report(unbuilt::infallible_result_task, span);
    } else if (owns_array(result)) {
      report(unbuilt::owned_array_task_result, span);
    }
  }

  // --- Waits and jumps ---------------------------------------------------

  auto wait(source_span span) -> void {
    if (context_.in_task &&
        (context_.conditional > 0 || context_.value_branches > 0)) {
      report(unbuilt::conditional_wait, span);
    }
  }

  template <typename Body> auto conditionally(Body &&body) -> void {
    ++context_.conditional;
    body();
    --context_.conditional;
  }

  /// Reads a lambda's or a task block's body, where nothing around it
  /// matters.
  auto enter(const lambda &source, bool task) -> void {
    for (const auto &one : source.captures) {
      place_of(one.from);
    }
    if (task) {
      check_task_result(source.return_type, source.span);
    }
    auto inner = context{.in_task = task};
    if (!task) {
      for (const auto &one : source.captures) {
        inner.captures.insert(one.symbol);
      }
    }
    auto outer = std::exchange(context_, std::move(inner));
    visit(source.body.get());
    context_ = std::move(outer);
  }

  // --- Values ------------------------------------------------------------

  /// Reads the parts of a value or the arguments of a call, in order.
  auto parts(const ptr_vec<expr> &all) -> void {
    const auto before = context_.held;
    for (const auto &one : all) {
      visit(one.get());
      if (one != nullptr && holds_droppable(*one)) {
        ++context_.held;
      }
    }
    context_.held = before;
  }

  /// Whether `value` leaves something to drop if what it is part of is never
  /// finished: its own value, or the temporary it borrows.
  [[nodiscard]] auto holds_droppable(const expr &value) -> bool {
    if (needs_drop(value.type)) {
      return true;
    }
    if (value.kind != node_kind::borrow) {
      return false;
    }
    const auto &root = as<borrow>(value).of.root;
    return root.kind == place_root::origin::temporary && needs_drop(root.type);
  }

  auto place_of(const place &at) -> void {
    visit(at.root.value.get());
    for (const auto &step : at.path) {
      visit(step.subscript.get());
    }
  }

  auto visit_call(const call &made) -> void {
    if (made.target.kind == callee::form::intrinsic) {
      const auto &name = made.target.name;
      if (name == "task_block") {
        for (const auto &arg : made.args) {
          if (arg->kind == node_kind::lambda) {
            enter(as<lambda>(*arg), true);
          } else {
            visit(arg.get());
          }
        }
        return;
      }
      if (name == "await_par" || name == "await_race" || name == "task_yield" ||
          name == "crew_new" || name == "crew_errors" ||
          name == "task_get") {
        wait(made.span);
      }
      if (name == "crew_end" && context_.in_task &&
          (context_.conditional > 0 || context_.value_branches > 0)) {
        report(unbuilt::conditional_wait, made.span);
      }
    }
    if (made.target.kind == callee::form::intrinsic &&
        (made.target.name == "task_get" ||
         made.target.name == "generator_next") &&
        !made.args.empty() &&
        made.args.front()->kind == node_kind::borrow &&
        holds_droppable(*made.args.front())) {
      report(unbuilt::unnamed_coroutine, made.span);
    }
    visit(made.target.value.get());
    parts(made.args);
  }

  /// Reads an `if` or a `match` that makes a value, unless it is written as
  /// statements.
  template <typename Body>
  auto value_branches(const expr &source, bool statement, Body &&body) -> void {
    const auto &types = facts_.types();
    const auto suspends = source.key != node_key::none && context_.in_task &&
                          context_.conditional == 0 &&
                          context_.value_branches == 0 &&
                          !types.is_unit(source.type) && may_suspend(source);
    if (statement || suspends) {
      body();
      return;
    }
    ++context_.value_branches;
    body();
    --context_.value_branches;
  }

  /// The next `if` of an `elif` chain, when `otherwise` holds only that.
  [[nodiscard]] static auto chained(const block *otherwise) -> const if_expr * {
    if (otherwise == nullptr || otherwise->key != node_key::none) {
      return nullptr;
    }
    const auto *only = static_cast<const expr *>(nullptr);
    if (otherwise->result != nullptr && otherwise->statements.empty()) {
      only = otherwise->result.get();
    } else if (otherwise->result == nullptr &&
               otherwise->statements.size() == 1 &&
               otherwise->statements.front()->kind == node_kind::expr_stmt) {
      only = as<expr_stmt>(*otherwise->statements.front()).value.get();
    }
    return only != nullptr && only->kind == node_kind::if_expr
               ? &as<if_expr>(*only)
               : nullptr;
  }

  auto visit_if(const if_expr &source) -> void {
    for (const auto *at = &source; at != nullptr;) {
      if (at == &source) {
        visit(at->condition.get());
      } else {
        // A later condition runs only when the earlier ones fail.
        conditionally([&] { visit(at->condition.get()); });
      }
      visit(at->then_branch.get());
      const auto *next = chained(at->else_branch.get());
      if (next == nullptr) {
        visit(at->else_branch.get());
      }
      at = next;
    }
  }

  auto visit_match(const match_expr &source) -> void {
    place_of(source.subject);
    check_patterns(source);
    const auto borrowed = behind_reference(source.subject);
    for (const auto &arm : source.arms) {
      for (const auto &alternative : arm.alternatives) {
        for (const auto &binding : alternative.bindings) {
          if (borrowed && binding.how == pattern_binding::mode::alias) {
            borrowed_.insert(binding.symbol);
          }
        }
      }
      if (arm.guard != nullptr) {
        conditionally([&] { visit(arm.guard.get()); });
      }
      visit(arm.body.get());
    }
  }

  // --- Patterns ----------------------------------------------------------

  /// Whether `alternative` binds a part that needs a drop.
  [[nodiscard]] auto binds_droppable(const pattern_alternative &alternative)
      -> bool {
    return std::ranges::any_of(alternative.bindings, [&](const auto &binding) {
      return needs_drop(binding.type);
    });
  }

  /// Whether `test` skips a part that needs a drop.
  [[nodiscard]] auto skips_droppable(const pattern_test &test) -> bool {
    return any_test(test, [&](const pattern_test &part) -> bool {
      return part.leaves != pattern_test::unbound::none &&
             needs_drop(part.subject_type);
    });
  }

  auto check_patterns(const match_expr &source) -> void {
    const auto tested =
        source.form == match_form::match || source.form == match_form::if_let ||
        source.form == match_form::while_let ||
        (source.form == match_form::let_pattern && source.arms.size() > 1);
    const auto type = source.subject.type();
    const auto owned = needs_drop(type) && !behind_reference(source.subject);
    const auto temporary =
        source.subject.root.kind == place_root::origin::temporary;
    // Whether an arm takes the value apart, which ends the subject. A
    // temporary always ends here.
    const auto consumed =
        temporary || std::ranges::any_of(source.arms, [&](const auto &arm) {
          return std::ranges::any_of(arm.alternatives, [&](const auto &one) {
            return binds_droppable(one);
          });
        });
    if (owned && context_.captures.contains(source.subject.root.symbol) &&
        consumed) {
      report(unbuilt::captured_part, source.span);
      return;
    }
    for (const auto &arm : source.arms) {
      check_alternatives(source, arm, owned && consumed);
      for (const auto &one : arm.alternatives) {
        check_array_tests(one.test, owned);
        if (!owned || !tested) {
          continue;
        }
        if (!is_sum(type) || any_test(one.test, [](const auto &part) {
              return part.kind == pattern_test::form::range;
            })) {
          report(unbuilt::owned_part_test, one.test.span);
          return;
        }
      }
      check_guard(arm, owned && consumed);
      if (arm.guard == nullptr &&
          std::ranges::any_of(arm.alternatives, [](const auto &one) {
            return !can_fail(one.test);
          })) {
        return; // It takes every value, so no later arm is built.
      }
    }
  }

  auto check_alternatives(const match_expr &source, const match_arm &arm,
                          bool consumed) -> void {
    if (arm.alternatives.size() < 2) {
      return;
    }
    const auto binds =
        std::ranges::any_of(arm.alternatives, [](const auto &one) {
          return !one.bindings.empty();
        });
    if (source.form == match_form::let_pattern ||
        (source.form == match_form::while_let && binds)) {
      report(unbuilt::alternatives_outside_match, arm.span);
    } else if (binds && consumed) {
      report(unbuilt::owned_alternatives, arm.span);
    }
  }

  auto check_array_tests(const pattern_test &test, bool owned) -> void {
    if (test.kind == pattern_test::form::array ||
        test.kind == pattern_test::form::tuple) {
      const auto &entry = facts_.types().entry(
          facts_.types().strip_refinement(test.subject_type));
      const auto is_array = entry.kind == type_kind::array_kind;
      if (test.kind == pattern_test::form::array && !is_array) {
        report(unbuilt::sequence_pattern, test.span);
        return;
      }
      if (is_array && entry.array_size != test.parts.size()) {
        report(unbuilt::generic_length_pattern, test.span);
        return;
      }
      if (is_array && owned && needs_drop(entry.result)) {
        report(unbuilt::owned_array_pattern, test.span);
        return;
      }
    }
    const auto inside = owned && test.kind != pattern_test::form::deref;
    for (const auto &part : test.parts) {
      check_array_tests(part, inside);
    }
  }

  auto check_guard(const match_arm &arm, bool consumed) -> void {
    if (arm.guard == nullptr) {
      return;
    }
    for (const auto &one : arm.alternatives) {
      if (binds_droppable(one) || (consumed && skips_droppable(one.test))) {
        report(unbuilt::guard_on_owned_part, arm.guard->span);
        return;
      }
    }
    // An arm whose names are not separate parts holds the whole value.
    if (consumed && arm.key != node_key::none && !arm.disjoint) {
      report(unbuilt::guard_on_owned_part, arm.guard->span);
    }
  }

  // --- The walk ----------------------------------------------------------

  auto visit_block(const block &source) -> void {
    for (const auto &one : source.statements) {
      visit_stmt(*one);
    }
    // The value is the block's last statement.
    const auto conditional = std::exchange(context_.conditional, 0);
    visit(source.result.get());
    context_.conditional = conditional;
  }

  auto visit_stmt(const stmt &source) -> void {
    // A statement in a branch has a place of its own to wait.
    const auto conditional = std::exchange(context_.conditional, 0);
    switch (source.kind) {
    case node_kind::let: {
      const auto &bound = as<let>(source);
      if (bound.name == "<for container>" && holds_owned_elements(bound.type)) {
        report(unbuilt::owned_array_iteration, bound.span);
      }
      visit(bound.value.get());
      break;
    }
    case node_kind::assign:
      visit_assign(as<assign>(source));
      break;
    case node_kind::expr_stmt:
      visit_statement_value(as<expr_stmt>(source).value.get());
      break;
    case node_kind::while_loop:
      visit_loop(as<while_loop>(source));
      break;
    case node_kind::contract_check:
      visit(as<contract_check>(source).condition.get());
      break;
    case node_kind::return_stmt:
    case node_kind::yield_stmt:
      visit(as<jump>(source).value.get());
      break;
    case node_kind::break_stmt:
    case node_kind::continue_stmt:
      if (context_.held > context_.held_at_loop) {
        report(unbuilt::exit_from_value, source.span);
      }
      break;
    default:
      break;
    }
    context_.conditional = conditional;
  }

  /// The write of an array's element would have to drop the value it
  /// replaces. An element of a raw pointer has no value to drop.
  auto visit_assign(const assign &source) -> void {
    place_of(source.target);
    visit(source.value.get());
    auto holder = source.target.root.type;
    for (const auto &step : source.target.path) {
      if (step.kind == projection::step::element &&
          facts_.types().entry(facts_.types().strip_refinement(holder)).kind !=
              type_kind::ptr_kind &&
          needs_drop(source.target.type())) {
        report(unbuilt::owned_element_write, source.span);
        return;
      }
      holder = step.type;
    }
  }

  /// An `if` or a `match` that stands as a statement makes no value.
  auto visit_statement_value(const expr *value) -> void {
    if (value == nullptr) {
      return;
    }
    const auto no_value = facts_.types().is_unit(value->type);
    if (value->kind == node_kind::if_expr && no_value) {
      visit_if(as<if_expr>(*value));
      return;
    }
    if (value->kind == node_kind::match_expr) {
      const auto &matched = as<match_expr>(*value);
      if (no_value || matched.form == match_form::let_pattern ||
          matched.form == match_form::for_element) {
        visit_match(matched);
        return;
      }
    }
    visit(value);
  }

  auto visit_loop(const while_loop &source) -> void {
    const auto outer = std::exchange(context_.held_at_loop, context_.held);
    visit(source.condition.get());
    visit(source.body.get());
    visit(source.step.get());
    context_.held_at_loop = outer;
  }

  auto visit(const expr *source) -> void {
    if (source == nullptr) {
      return;
    }
    using k = node_kind;
    switch (source->kind) {
    case k::use:
      place_of(as<use>(*source).from);
      return;
    case k::borrow:
      place_of(as<borrow>(*source).of);
      return;
    case k::call:
      visit_call(as<call>(*source));
      return;
    case k::primitive: {
      const auto &made = as<primitive>(*source);
      const auto short_circuit = made.binary == ast::binary_op::logical_and ||
                                 made.binary == ast::binary_op::logical_or;
      if (short_circuit && made.operands.size() == 2) {
        visit(made.operands[0].get());
        conditionally([&] { visit(made.operands[1].get()); });
        return;
      }
      parts(made.operands);
      return;
    }
    case k::cast:
      visit(as<cast>(*source).operand.get());
      return;
    case k::tuple_init:
    case k::array_init:
    case k::struct_init:
      parts(as<aggregate_init>(*source).elements);
      return;
    case k::variant_init:
      parts(as<variant_init>(*source).payload);
      return;
    case k::host_call:
      parts(as<host_call>(*source).args);
      return;
    case k::lambda:
      enter(as<lambda>(*source), false);
      return;
    case k::block:
      visit_block(as<block>(*source));
      return;
    case k::if_expr: {
      const auto &branching = as<if_expr>(*source);
      value_branches(branching, branching.tail_statement,
                     [&] { visit_if(branching); });
      return;
    }
    case k::match_expr: {
      const auto &matched = as<match_expr>(*source);
      if (matched.form == match_form::try_operator) {
        wait(matched.span);
        visit_match(matched);
        return;
      }
      value_branches(matched,
                     matched.tail_statement ||
                         matched.form == match_form::let_pattern,
                     [&] { visit_match(matched); });
      return;
    }
    case k::await_expr:
      wait(source->span);
      visit(as<await_expr>(*source).task.get());
      return;
    default:
      return;
    }
  }
};

} // namespace

auto may_suspend(const node &at) -> bool { return suspension_scan{}(at); }

auto find_unbuilt(const emitted_program &program, const program_facts &facts)
    -> std::vector<emission_gap> {
  auto found = std::vector<emission_gap>{};
  for (const auto &owner : program.modules) {
    for (const auto &source : owner->functions) {
      if (source->generic_params.empty() && source->body != nullptr) {
        body_scan(facts, *owner, *source, found).run();
      }
    }
  }
  return found;
}

auto find_unbuilt(const function &source, const program_facts &facts)
    -> std::vector<emission_gap> {
  auto found = std::vector<emission_gap>{};
  if (source.body != nullptr) {
    body_scan(facts, module{}, source, found).run();
  }
  return found;
}

} // namespace cinder::core
