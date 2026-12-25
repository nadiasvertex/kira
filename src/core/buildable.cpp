#include "src/core/buildable.h"

#include <algorithm>
#include <unordered_map>
#include <utility>

namespace cinder::core {
namespace {

using semantic::type_kind;

template <typename T> [[nodiscard]] auto as(const node &from) -> const T & {
  return static_cast<const T &>(from);
}

/// The walk behind `may_suspend` and `may_leave`. `waits_` says whether a
/// suspension counts, `in_loop_` whether the node is in a loop of the
/// expression itself, whose `break` and `continue` do not leave it.
class suspension_scan {
public:
  explicit suspension_scan(bool waits, bool in_loop = false)
      : waits_(waits), in_loop_(in_loop) {}

  [[nodiscard]] auto operator()(const node &at) const -> bool {
    using k = node_kind;
    switch (at.kind) {
    case k::await_expr:
      return waits_ || one(as<await_expr>(at).task);
    case k::return_stmt:
      return true;
    case k::break_stmt:
    case k::continue_stmt:
      return !in_loop_;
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
    case k::while_loop: {
      const auto &loop = as<while_loop>(at);
      const auto inside = suspension_scan(waits_, /*in_loop=*/true);
      return one(loop.condition) || (loop.body != nullptr && inside(*loop.body)) ||
             (loop.step != nullptr && inside(*loop.step));
    }
    case k::contract_check:
      return one(as<contract_check>(at).condition);
    }
    return false;
  }

private:
  bool waits_;
  bool in_loop_;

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
      if (waits_ &&
          (name == "await_par" || name == "await_race" || name == "crew_new" ||
           name == "crew_errors" || name == "task_get" ||
           name == "task_yield")) {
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

/// Reads one function's body, tracking what a wait at each node would have
/// to leave.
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
  };

  const program_facts &facts_;
  const module &module_;
  const function &function_;
  std::vector<emission_gap> &found_;
  context context_{};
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
        auto outer = std::exchange(context_, context{.in_task = task});
    visit(source.body.get());
    context_ = std::move(outer);
  }

  // --- Values ------------------------------------------------------------

  /// Reads the parts of a value or the arguments of a call, in order.
  auto parts(const ptr_vec<expr> &all) -> void {
    for (const auto &one : all) {
      visit(one.get());
    }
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
    for (const auto &arm : source.arms) {
      if (arm.guard != nullptr) {
        conditionally([&] { visit(arm.guard.get()); });
      }
      visit(arm.body.get());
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
    visit(source.condition.get());
    visit(source.body.get());
    visit(source.step.get());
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

auto may_suspend(const node &at) -> bool {
  return suspension_scan(/*waits=*/true)(at);
}

auto may_leave(const node &at) -> bool {
  return suspension_scan(/*waits=*/false)(at);
}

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
