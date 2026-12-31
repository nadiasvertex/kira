#pragma once

#include <expected>
#include <format>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "src/core/nodes.h"
#include "src/hir/drop_emission.h"
#include "src/hir/drop_schedule.h"
#include "src/hir/lower_core.h"
#include "src/hir/nodes.h"

/// Internal to `lower_core.h`: the lowerer of one core function, one method
/// per core node kind. Split across `lower_core.cpp` (functions),
/// `lower_core_module.cpp` (modules and programs), `lower_core_expr.cpp`
/// (expressions, places, calls), `lower_core_stmt.cpp` (statements and
/// blocks), and one file each for matches, lambdas, contracts and tasks.
namespace cinder::hir {

template <typename T> using core_result = std::expected<T, unsupported>;

/// The name of a core node kind, as an `unsupported` reports it.
[[nodiscard]] auto core_kind_name(core::node_kind kind) -> std::string;

/// Lowers `function` (a non-generic core function of the core module
/// `core_module`) as a function of the HIR module `hir_module`.
[[nodiscard]] auto lower_core_function(const core::function &function,
                                       std::string_view core_module,
                                       std::string_view hir_module,
                                       const core::program_facts &facts,
                                       const lowering_options &options = {})
    -> std::expected<ptr<hir_function>, unsupported>;

/// The HIR name of each module of `input` (see `core_lowering_input`).
[[nodiscard]] auto hir_module_names(const core_lowering_input &input)
    -> std::unordered_map<const core::module *, std::string>;

class core_lowerer {
public:
  core_lowerer(const core::program_facts &facts,
               const lowering_options &options, std::string_view core_module,
               std::string_view hir_module)
      : facts_(facts), options_(options), core_module_(core_module),
        hir_module_(hir_module),
        drops_(facts,
               drop_emitter::environment{
                   .mint = [this]() -> symbol_id { return mint(); },
                   .whole_local = [this](node_key node)
                       -> std::optional<symbol_id> {
                     return whole_local(node);
                   },
                   .function_symbol = [this](std::string_view name)
                       -> symbol_id { return callee_symbol(name); }}) {}

  [[nodiscard]] auto function(const core::function &source)
      -> core_result<ptr<hir_function>>;
  /// A compile-time expression's function (`comptime_program::emit_expression`): no
  /// declaration, its captures as parameters, and the body's result
  /// returned, with nothing dropped.
  [[nodiscard]] auto expression_function(const core::function &source)
      -> core_result<ptr<hir_function>>;
  /// Whether a value of `type` has a reference in it.
  [[nodiscard]] auto holds_reference(type_id type) const -> bool;

  // ---- expressions (lower_core_expr.cpp) ---------------------------------
  [[nodiscard]] auto expr(const core::expr &source)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto literal(const core::literal &source)
      -> core_result<ptr<hir_expr>>;
  /// An operation of the compiler's own, for compile-time code.
  [[nodiscard]] auto host_call(const core::host_call &source)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto use(const core::use &source)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto borrow(const core::borrow &source)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto call(const core::call &source)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto intrinsic_call(const core::call &source)
      -> core_result<ptr<hir_expr>>;
  /// A container operation's receiver as the old lowerer reads it.
  [[nodiscard]] auto receiver_operand(const core::expr &arg)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto primitive(const core::primitive &source)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto cast(const core::cast &source)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto aggregate(const core::aggregate_init &source)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto variant(const core::variant_init &source)
      -> core_result<ptr<hir_expr>>;
  /// An `if`, typed `type` in HIR (see `hir_type_in`): an `hir_if`, or the
  /// `else` alone when every condition is the constant `false`.
  [[nodiscard]] auto if_expr(const core::if_expr &source, type_id type)
      -> core_result<ptr<hir_expr>>;
  /// The place `source` names, as the chain of projections HIR reads and
  /// writes through.
  [[nodiscard]] auto place(const core::place &source, source_span span)
      -> core_result<ptr<hir_expr>>;
  /// The callee reference of a call to a declared function.
  [[nodiscard]] auto function_callee(const core::callee &target,
                                     source_span span) -> ptr<hir_expr>;

  // ---- lambdas (lower_core_lambda.cpp) -----------------------------------
  [[nodiscard]] auto lambda(const core::lambda &source)
      -> core_result<ptr<hir_expr>>;
  /// The drop glue of `closure`, lowered from `source`: the drops of what
  /// its environment owns (`drop_schedule::owned_captures`), or null.
  [[nodiscard]] auto drop_glue(const core::lambda &source,
                               const hir_lambda &closure)
      -> core_result<ptr<hir_lambda>>;

  // ---- matches (lower_core_match.cpp) ------------------------------------
  using place_fn = drop_emitter::place_fn;
  /// A `match`, `if let`, `or else` or `?` (or a `for` over an `option`) as
  /// the `hir_match` the old lowerer builds, typed `type`.
  [[nodiscard]] auto match(const core::match_expr &source, type_id type)
      -> core_result<ptr<hir_match>>;
  /// The subject as the source wrote it: the place without the `deref`s
  /// the elaboration added, read with its key and drop flags.
  [[nodiscard]] auto subject_value(const core::match_expr &source)
      -> core_result<ptr<hir_expr>>;
  /// The type of the subject as the source wrote it.
  [[nodiscard]] auto subject_type(const core::match_expr &source) const
      -> type_id;
  /// One step of the path from a match subject to the part a pattern
  /// tests, as a binding's `path` spells it.
  struct pattern_step {
    core::projection::step kind;
    std::size_t index = 0;
    std::string name;
  };
  /// The `hir_let`s of an arm. Names that copy or name a part are bound where
  /// the pattern held, and what the arm takes out of the subject is taken once
  /// its guard held too: until then the arms after it may still match.
  struct arm_lets {
    ptr_vec<hir_node> names; ///< Bound ahead of the guard.
    ptr_vec<hir_node> taken; ///< The moves, and drops of what no name takes.
    ptr_vec<hir_node> flags; ///< Drop flags, declared once after both.
    /// The local that owns the whole subject for the arm, when one does
    /// (`drop_schedule::owning_subjects`).
    std::optional<symbol_id> owner{};
    /// Whether the subject is read from `owner`, which has it by then.
    std::shared_ptr<bool> from_owner = std::make_shared<bool>(false);
    /// The guard's own symbol for each name bound only after it: it names the
    /// part in place, and takes nothing.
    struct guard_name {
      symbol_id core;
      symbol_id guard;
      symbol_id body;
    };
    bool guarded = false;
    std::vector<guard_name> guard_names{};
    /// An alternative of a `|` after the first binds the first one's symbols.
    bool shares_symbols = false;
    /// Names some alternative copies, which every alternative then copies.
    std::unordered_set<symbol_id> copied{};
  };
  /// The HIR pattern for `test`, the part `part` names. The bindings of
  /// `alternative` at each part are appended to `lets`, with the drops of what
  /// a `_` or `..` leaves.
  [[nodiscard]] auto pattern(const core::pattern_test &test,
                             const place_fn &part,
                             std::vector<pattern_step> &path,
                             const core::pattern_alternative &alternative,
                             std::size_t &next_binding, arm_lets &lets)
      -> core_result<ptr<hir_pattern>>;
  /// Binds `binding`, whose part is `part`.
  auto bind_part(const core::pattern_binding &binding, const place_fn &part,
                 arm_lets &lets) -> core_result<void>;
  /// The part of an alternative that `arm_pattern` lowers: its test, or, in
  /// the head of a loop that takes elements out of an `option`, the test of
  /// the payload.
  using head_fn = std::function<const core::pattern_test &(
      const core::pattern_alternative &)>;
  /// The pattern of `arm`, whatever its position: one pattern, or a `|` that
  /// holds each alternative's bindings. `prefix` is the path from the subject
  /// to the part `part` names.
  [[nodiscard]] auto arm_pattern(const core::match_arm &arm,
                                 const place_fn &part, const head_fn &head,
                                 const std::vector<pattern_step> &prefix,
                                 arm_lets &lets)
      -> core_result<ptr<hir_pattern>>;
  /// Starts the lets of `arm`: a `<subject>` local where the arm owns the
  /// whole subject, `subject`. The place it returns reads the subject, or that
  /// local once it has it.
  [[nodiscard]] auto open_arm(const core::match_arm &arm,
                              const place_fn &subject, arm_lets &lets)
      -> place_fn;
  /// The HIR arm of `arm`, appended to `out`.
  auto arm_into(const core::match_arm &arm, const place_fn &subject,
                type_id body_type, std::vector<hir_match_arm> &out)
      -> core_result<void>;
  /// A destructuring `let` or `let ... else`: the statements it lowers to,
  /// then the rest of the block (the first arm's body) in the same scope.
  /// Returns that block, whose statements the caller lowers next.
  /// `statement` is the key of the statement the `let` is.
  auto let_pattern_into(const core::match_expr &source, node_key statement,
                        ptr_vec<hir_node> &out)
      -> core_result<const core::block *>;
  /// A `while let`, or a `for` loop's test of `next`: the `while_loop`
  /// holding only `source`, which is the statement `statement`.
  auto while_let_into(const core::match_expr &source, node_key statement,
                      ptr_vec<hir_node> &out)
      -> core_result<void>;
  /// A `for` loop's element binding (`match_form::for_element`) and the
  /// loop body, appended to `out`.
  auto for_element_into(const core::match_expr &source,
                        ptr_vec<hir_node> &out) -> core_result<void>;
  /// Where a `for` loop gets each element.
  enum class element_from : std::uint8_t {
    iterator,  ///< Handed over by `next`: a plain loop variable owns it.
    container, ///< It stays in an array or a slice, which keeps it.
    copy,      ///< A copy, or a number the loop counts.
  };
  /// The loop variables of a `for` from `element`, then the body of `arm`.
  /// `prefix` is the path from the match subject to the element, whose test is
  /// `head`.
  auto loop_body_into(const core::match_arm &arm, const place_fn &element,
                      const head_fn &head,
                      const std::vector<pattern_step> &prefix,
                      element_from from, ptr_vec<hir_node> &out)
      -> core_result<void>;

  // ---- statements (lower_core_stmt.cpp) ----------------------------------
  /// `source` as a HIR block of type `type`: a result becomes the trailing
  /// expression statement.
  [[nodiscard]] auto block(const core::block &source, type_id type)
      -> core_result<ptr<hir_block>>;
  /// `block` in a scope the caller opened (the function's body, whose
  /// parameters' scope is the function's).
  [[nodiscard]] auto block_in_scope(const core::block &source, type_id type)
      -> core_result<ptr<hir_block>>;
  /// The statements of `source` and of the blocks a pattern `let` carries
  /// on in, appended to `stmts`; a result becomes the last statement.
  auto statements_into(const core::block &source, type_id type,
                       ptr_vec<hir_node> &stmts) -> core_result<void>;
  /// A `for` loop's block (the loop state, then the loop), appended to
  /// `out` with the drop of the iterator it holds after it.
  auto for_block_into(const core::block &source, ptr_vec<hir_node> &out)
      -> core_result<void>;
  /// Appends the HIR statements for `source`. `tail_type` is set for the
  /// last statement of a block, whose `if` is the block's tail.
  auto stmt_into(const core::stmt &source, ptr_vec<hir_node> &out,
                 std::optional<type_id> tail_type) -> core_result<void>;
  auto let_into(const core::let &source, ptr_vec<hir_node> &out)
      -> core_result<void>;
  auto assign_into(const core::assign &source, ptr_vec<hir_node> &out)
      -> core_result<void>;
  auto expr_stmt_into(const core::expr_stmt &source, ptr_vec<hir_node> &out,
                      std::optional<type_id> tail_type) -> core_result<void>;
  auto while_into(const core::while_loop &source, ptr_vec<hir_node> &out)
      -> core_result<void>;
  auto jump_into(const core::jump &source, ptr_vec<hir_node> &out)
      -> core_result<void>;

  // ---- temporaries (lower_core_stmt.cpp) ---------------------------------
  // Which values wait in a temporary, and where each drops, is the ownership
  // graph's to say (`drop_schedule::temporaries`). Lowering names each one, so
  // that the scheduled drops find it.

  [[nodiscard]] auto is_temporary(node_key key) const -> bool {
    return key != node_key::none && drops_.schedule().temporaries.contains(key);
  }
  /// `let name = value` in `out`, the temporary `key`, and a reference to it.
  auto keep_temporary(node_key key, ptr<hir_expr> value, std::string name,
                      ptr_vec<hir_node> &out) -> ptr<hir_expr>;
  /// `value`, the temporary `key`, as a place: `*{ let t = value; &t }`.
  [[nodiscard]] auto temporary_place(node_key key, ptr<hir_expr> value)
      -> ptr<hir_expr>;
  /// `value` as the full expression `key`: its temporaries drop once it is
  /// evaluated, `{ let r = value; drops; r }`.
  [[nodiscard]] auto full_expression(node_key key, ptr<hir_expr> value)
      -> core_result<ptr<hir_expr>>;
  /// `expr` of a full expression.
  [[nodiscard]] auto full_expr(const core::expr &source)
      -> core_result<ptr<hir_expr>>;
  /// Whether the full expression or statement `key` drops temporaries.
  [[nodiscard]] auto ends_temporaries(node_key key) const -> bool;
  /// Appends the drops of the temporaries of the statement `key`.
  auto end_statement(node_key key, ptr_vec<hir_node> &out)
      -> core_result<void>;
  /// The end of the source statement that `all[at]` is the last part of, if it
  /// is: `first` is the key of its first part.
  auto end_group(const ptr_vec<core::stmt> &all, std::size_t at,
                 node_key &first, ptr_vec<hir_node> &out) -> core_result<void>;
  /// Whether an operand of `source` waits in a temporary for a later one.
  [[nodiscard]] auto holds_operands(const core::expr &source) const -> bool;

  // ---- drops (lower_core_stmt.cpp) ---------------------------------------
  auto push_scope() -> void { scopes_.emplace_back(); }
  auto pop_scope() -> void { scopes_.pop_back(); }
  /// Records `symbol` as the local the binding `key` declares whole, which
  /// is how a scheduled drop names it (`pending_drop::node`).
  auto own(node_key key, symbol_id symbol) -> void {
    scopes_.back().emplace_back(key, symbol);
  }
  [[nodiscard]] auto whole_local(node_key key) const
      -> std::optional<symbol_id>;
  /// The symbol calls name the function `name` by: one per name.
  [[nodiscard]] auto callee_symbol(std::string_view name) -> symbol_id;
  /// `drop_emitter`'s error as this lowering's: the schedule asked for a
  /// drop it cannot make here.
  [[nodiscard]] static auto refuse_drop(const lowering_error &error)
      -> std::unexpected<unsupported> {
    return refuse(std::format("drop: {}", error.message), error.span);
  }

  // ---- contracts (lower_core_contract.cpp) --------------------------------
  auto contract_into(const core::contract_check &source,
                     ptr_vec<hir_node> &out) -> core_result<void>;
  /// Lowers `exit` (`core::exit_block`) as the `return` it stands for: the
  /// value, held in a local across the crew ends and the drops, then bound to `return` for the
  /// checks.
  auto exit_into(const core::block &exit, ptr_vec<hir_node> &out)
      -> core_result<void>;
  /// `return value`, through the postconditions `posts` when there are
  /// any: `let return = value` (the core's `bound`, or a fresh symbol),
  /// the checks, `return return`. A task yields the value instead.
  auto return_through_posts(
      source_span span, ptr<hir_expr> value,
      std::optional<symbol_id> bound,
      const std::vector<const core::contract_check *> &posts,
      ptr_vec<hir_node> &out) -> core_result<void>;
  /// The statements of `source` to lower in order: for the function's
  /// body, trailing postcondition checks are left for `finish_contracts`
  /// (recorded in `tail_posts_`).
  auto tail_contracts(const core::block &source) -> std::size_t;
  /// After the body scope's drops: a body that runs off its end checks the
  /// postconditions last.
  auto finish_contracts(ptr_vec<hir_node> &stmts) -> core_result<void>;
  /// The block checking a type's invariant after a field write (`let self
  /// = &object; <invariant check>`), if `value` is one.
  [[nodiscard]] static auto invariant_block(const core::expr &value)
      -> const core::block *;

  // ---- coroutines (lower_core_task.cpp) ----------------------------------
  /// `if <cancelled> { cancel awaited; drops; <scheduled drops of key>;
  /// return }`: what a coroutine resumed only to be dropped runs where it
  /// was suspended (`key`, a drop schedule key) or before its body.
  [[nodiscard]] auto cancel_check(node_key key, source_span span,
                                  ptr_vec<hir_expr> awaited = {},
                                  ptr_vec<hir_node> drops = {})
      -> core_result<ptr<hir_node>>;
  /// A suspension is a statement in HIR: in a task body, what waits for a
  /// task inside the statement being lowered goes ahead of it, into the
  /// list `hoist_` names. `lowered` runs with a fresh list, which is
  /// returned for the caller to place.
  template <typename F>
  [[nodiscard]] auto hoisting(ptr_vec<hir_node> &hoisted, F &&lowered)
      -> decltype(lowered()) {
    auto *saved = std::exchange(hoist_, in_task_body_ ? &hoisted : nullptr);
    const auto depth = std::exchange(conditional_depth_, 0);
    auto result = lowered();
    hoist_ = saved;
    conditional_depth_ = depth;
    return result;
  }
  /// Whether a suspension at the point being lowered cannot go ahead of
  /// its statement.
  [[nodiscard]] auto cannot_hoist() const -> bool {
    return hoist_ == nullptr || conditional_depth_ > 0 ||
           value_branch_depth_ > 0;
  }
  /// Inserts `hoisted` into `out` at `at`.
  static auto place_hoisted(ptr_vec<hir_node> &hoisted, ptr_vec<hir_node> &out,
                            std::size_t at) -> void;
  /// Whether the value-producing `if` or `match` `source` must be lowered
  /// as statements ahead of the enclosing one: in a task, a branch that
  /// awaits, leaves (`return`, `break`, `continue`, `?`) or runs a crew,
  /// `par` or `race` cannot be compiled as part of an expression.
  [[nodiscard]] auto branch_value_suspends(const core::expr &source,
                                           type_id type) const -> bool;
  /// The value of `branching` (an `if` or `match` lowered by `lower`) as a
  /// `<branch value>` local each branch assigns, ahead of the statement.
  [[nodiscard]] auto suspending_branch_value(
      source_span span, type_id type,
      const std::function<core_result<ptr<hir_expr>>()> &lower)
      -> core_result<ptr<hir_expr>>;
  /// `e?` in a task: `let <try subject> = e; match <try subject>:
  /// <failure> => hand it back, _ => {}` ahead of the statement, which
  /// reads the payload.
  [[nodiscard]] auto try_in_task(const core::match_expr &source, type_id type)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto await_value(const core::await_expr &source)
      -> core_result<ptr<hir_expr>>;
  /// The statements that wait for `task` in a task body: the suspension,
  /// then a cancel check releasing `awaited`.
  auto task_wait_into(ptr_vec<hir_node> &stmts, ptr<hir_expr> task,
                      node_key key, source_span span, bool all,
                      ptr_vec<hir_expr> awaited) -> core_result<void>;
  /// Waits for `task` and reads its result: `await` (which `consumes` the
  /// task) and `get()`.
  [[nodiscard]] auto task_read(node_key key, source_span span,
                               source_span task_span, type_id type,
                               type_id task_type, ptr<hir_expr> task,
                               bool consumes) -> core_result<ptr<hir_expr>>;
  /// Lowers `source`, an operand evaluated after `earlier`. In a task, what
  /// `source` waits for goes ahead of the statement, so the earlier ones are
  /// held ahead of that: operands run in the order they are written.
  /// `in_place` is an earlier one that is read where it is, not copied or
  /// moved.
  [[nodiscard]] auto later_operand(const core::expr &source,
                                   std::vector<ptr<hir_expr> *> earlier,
                                   ptr<hir_expr> *in_place = nullptr)
      -> core_result<ptr<hir_expr>>;
  /// Whether something was placed ahead of the statement since `hoist_` held
  /// `first` statements.
  [[nodiscard]] auto went_ahead(std::size_t first) const -> bool;
  /// Holds `earlier` and `in_place` ahead of what was placed since then.
  auto hold_ahead_of(std::size_t first, std::span<ptr<hir_expr> *const> earlier,
                     ptr<hir_expr> *in_place) -> void;
  /// Evaluates `operand`, the value of `source`, by a statement ahead of the
  /// call, after `in_place` and `earlier`. One that waits for a later operand
  /// (`drop_schedule::temporaries`) is owned by the name it gets.
  auto hold_waiting(const core::expr &source, ptr<hir_expr> &operand,
                    std::span<ptr<hir_expr> *const> earlier,
                    ptr<hir_expr> *in_place) -> void;
  /// Lowers each of `sources` after the ones before it and those in `out`.
  [[nodiscard]] auto operands_into(const ptr_vec<core::expr> &sources,
                                   ptr_vec<hir_expr> &out,
                                   ptr<hir_expr> *callee = nullptr)
      -> core_result<void>;
  /// Evaluates `operand` ahead of the statement, unless reading it later
  /// gives the same.
  auto hold_operand(ptr<hir_expr> &operand) -> void;
  /// Holds the parts of the place `operand` that a later read could change.
  auto hold_in_place(ptr<hir_expr> &operand) -> void;
  /// `let <await result> = value` in `stmts`, and a reference to it.
  [[nodiscard]] auto hold_result(ptr_vec<hir_node> &stmts, ptr<hir_expr> value,
                                 type_id type, source_span span)
      -> ptr<hir_expr>;
  /// `let <await result> = read`, then the cancel of each of `tasks`.
  [[nodiscard]] auto read_then_drop_tasks(ptr_vec<hir_node> &stmts,
                                          ptr<hir_expr> read,
                                          ptr_vec<hir_expr> tasks,
                                          type_id type, source_span span)
      -> ptr<hir_expr>;
  /// `await par` / `await race`.
  [[nodiscard]] auto await_group(const core::call &source)
      -> core_result<ptr<hir_expr>>;
  /// `await on(...)`: spawns the task `on` holds on its pool and waits.
  [[nodiscard]] auto spawn_and_wait(ptr<hir_expr> made, type_id task_type,
                                    std::size_t pool, type_id type,
                                    node_key wait_key, source_span span)
      -> core_result<ptr<hir_expr>>;
  /// `on(ctx, ...)` not awaited: a task that awaits the one it holds.
  /// `<what function@offset>`, a name no other task function of this
  /// function has: the copies of a generic lambda hold the same block.
  [[nodiscard]] auto task_name(std::string_view what, source_span span)
      -> std::string;
  [[nodiscard]] auto on_task(const core::call &source)
      -> core_result<ptr<hir_expr>>;
  /// The task a `task_block` lambda makes: a function of its own, named
  /// `name`, and the call that makes the task. Its parameters are the
  /// locals of `outer` (the enclosing function's locals it may read) that
  /// the body reads, in the order it first reads them. `key` names its
  /// captures and drops in the drop schedule, `start_key` the drops of a
  /// task dropped before it runs; `carried` are tasks it owns that the
  /// schedule does not know of.
  [[nodiscard]] auto task_function(
      node_key key, node_key start_key, std::string name,
      const std::function<core_result<ptr<hir_block>>()> &lower_body,
      type_id declared, type_id task_type, source_span span,
      const std::vector<hir_param> &outer, ptr_vec<hir_expr> carried = {})
      -> core_result<ptr<hir_expr>>;
  /// Makes every borrow and deref of `made` explicit.
  [[nodiscard]] auto explicit_references(hir_function &made)
      -> core_result<void>;
  [[nodiscard]] auto task_block(const core::call &source)
      -> core_result<ptr<hir_expr>>;
  /// A call to the runtime function `name`, typed `result`.
  [[nodiscard]] auto runtime_call(source_span span, std::string_view name,
                                  type_id result, ptr_vec<hir_expr> args)
      -> ptr<hir_expr>;
  /// The crew block `{ let k = crew_new(); body; crew_end(k) }`, if
  /// `source` is one.
  [[nodiscard]] static auto crew_block(const core::expr &source)
      -> const core::block *;
  /// Lowers the crew block `source`: its statements are appended to `out`
  /// and its value (null for `unit`) is returned.
  [[nodiscard]] auto crew_into(const core::block &source, type_id type,
                               ptr_vec<hir_node> &out)
      -> core_result<ptr<hir_expr>>;
  /// Waits for the tasks of the crew `crew` (a suspension in a task, a
  /// blocking join elsewhere), then frees it.
  auto crew_end_into(symbol_id crew, source_span span, ptr_vec<hir_node> &out)
      -> core_result<void>;
  /// `crew_end(k)` before a jump that leaves the crew.
  auto crew_end_call_into(const core::call &source, ptr_vec<hir_node> &out)
      -> core_result<void>;
  [[nodiscard]] auto crew_errors(const core::call &source)
      -> core_result<ptr<hir_expr>>;
  /// The task and crew intrinsics, or nullopt for another.
  /// `await yield`: in a task, a suspension that waits on nothing and then
  /// checks cancellation.
  [[nodiscard]] auto task_yield(const core::call &source)
      -> core_result<ptr<hir_expr>>;
  [[nodiscard]] auto task_intrinsic(const core::call &source)
      -> std::optional<core_result<ptr<hir_expr>>>;
  /// The functions made while lowering this one (task blocks).
  [[nodiscard]] auto take_nested() -> ptr_vec<hir_function> {
    return std::move(nested_);
  }

  // ---- helpers -----------------------------------------------------------
  /// The type table, for the few types lowering interns that checking had
  /// no occasion to (a runtime call's `unit`), as the old lowerer does.
  [[nodiscard]] auto interning_types() const -> semantic::type_table & {
    return facts_.types();
  }
  /// `type` as HIR holds it: an opaque type is the type it stands for.
  [[nodiscard]] auto hir_type(type_id type) const -> type_id;
  /// The type of a block or `if` in statement position: a `unit` one is
  /// untyped in HIR, as the old lowerer leaves it.
  [[nodiscard]] auto hir_type_in_statement(type_id type) const -> type_id;
  [[nodiscard]] auto mint() -> symbol_id { return next_symbol_++; }
  /// A fresh HIR symbol for the core local `symbol`, named `name`.
  auto declare(symbol_id symbol, const std::string &name) -> symbol_id;
  [[nodiscard]] static auto refuse(std::string kind, source_span span)
      -> std::unexpected<unsupported> {
    return std::unexpected(unsupported{.kind = std::move(kind), .span = span});
  }
  [[nodiscard]] static auto refuse(const core::node &node)
      -> std::unexpected<unsupported> {
    return refuse(core_kind_name(node.kind), node.span);
  }

private:
  core::program_facts facts_;
  const lowering_options &options_;
  std::string core_module_;
  std::string hir_module_;
  /// Each core local's HIR symbol.
  std::unordered_map<symbol_id, symbol_id> symbols_;
  /// Each local's name, for the references to it (diagnostics only).
  std::unordered_map<symbol_id, std::string> names_;
  /// The schedule key of each core local a `let` declares
  /// (`let::binding_key`).
  std::unordered_map<symbol_id, node_key> binding_keys_;
  /// The core locals that stand for a part of a match subject (a binding
  /// the elaboration made up): a place rooted at one reads the part.
  std::unordered_map<symbol_id, place_fn> aliases_;
  /// The function's body, whose trailing postcondition checks follow its
  /// scope's drops.
  const core::block *function_body_ = nullptr;
  std::vector<const core::contract_check *> tail_posts_;
  /// The exit block of the `?` being lowered: its value is made after the
  /// crew ends and the drops, as the old lowerer makes it.
  const core::block *try_failure_exit_ = nullptr;
  /// The function runs only while compiling (`core::function::
  /// compile_time`): it may build syntax (`host_call`).
  bool compile_time_ = false;
  /// Lowering an `async def`'s body: a `return` hands over its value with a
  /// `yield` and an `await` suspends.
  bool in_task_body_ = false;
  /// Where a suspension inside the statement being lowered goes
  /// (`hoisting`); null outside a task body.
  ptr_vec<hir_node> *hoist_ = nullptr;
  /// The statements that evaluate the operands of `operands_held_`, the call
  /// or construction being lowered whose operands wait for a later one.
  ptr_vec<hir_node> *operand_statements_ = nullptr;
  const core::expr *operands_held_ = nullptr;
  /// The names `hold_result` and `keep_temporary` made.
  std::unordered_set<symbol_id> held_results_;
  /// How many value-producing `if`/`match` expressions enclose the point
  /// being lowered (`branch_value_suspends`).
  int value_branch_depth_ = 0;
  /// The function's own name, without its type: task functions are named
  /// after it.
  std::string function_name_;
  /// How many task functions have each name so far (`task_name`).
  std::unordered_map<std::string, int> task_names_;
  /// The functions task blocks made.
  ptr_vec<hir_function> nested_;
  /// The crews open at the point being lowered, outermost first: a cancel
  /// check ends each before it returns.
  std::vector<symbol_id> open_crews_;
  /// How many enclosing constructs evaluate the point being lowered
  /// conditionally (the right side of `&&` or `||`, an `elif` condition, a
  /// guard): a suspension there cannot move ahead of the statement.
  int conditional_depth_ = 0;
  /// One symbol per function a call names, as the old lowerer mints them.
  std::unordered_map<std::string, symbol_id> callee_symbols_;
  symbol_id next_symbol_ = 1;
  /// The bindings each open scope declares whole, by their schedule key.
  std::vector<std::vector<std::pair<node_key, symbol_id>>> scopes_;
  drop_emitter drops_;
};

} // namespace cinder::hir
