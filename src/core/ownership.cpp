// The ownership graph built from the typed core. See
// `ownership.h`.
//
// The graph records, in evaluation order, every event that matters to
// ownership: each access to a local, each flow of borrows from one holder to
// another, each scope exit and assignment drop scheduling reads, and each
// write or move the rules forbid. The rules are the ones `function_cfg`
// documents; this file only says which core construct makes which event.
//
// Keys. Drop scheduling and HIR lowering name scopes, bindings, moves and
// temporaries by the key the core gives each node (`node::key` and its
// relatives, `semantic::node_key`), so every key recorded here is read off
// the core. A task's moved capture is keyed by `capture::key`.

#include "src/core/ownership.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/core/borrow_ends.h"
#include "src/core/buildable.h"
#include "src/core/shapes.h"
#include "src/parser/op_kinds.h"
#include "src/semantic/ownership_check.h"

namespace cinder::core {
namespace {

using semantic::type_kind;
using semantic::ownership::access_event;
using semantic::ownership::access_kind;
using semantic::ownership::assign_event;
using semantic::ownership::block_id;
using semantic::ownership::flow_event;
using semantic::ownership::function_summary;
using semantic::ownership::guard_event;
using semantic::ownership::k_contents;
using semantic::ownership::k_no_param;
using semantic::ownership::k_referent;
using semantic::ownership::parameter_tokens;
using semantic::ownership::store_event;
using semantic::ownership::stored_borrow;
using semantic::ownership::summary_param;
using semantic::ownership::summary_table;
using semantic::ownership::function_cfg;
using semantic::ownership::invalid_move_event;
using semantic::ownership::k_no_loan;
using semantic::ownership::k_no_local;
using semantic::ownership::let_write_event;
using semantic::ownership::loan_id;
using semantic::ownership::loan_info;
using semantic::ownership::loan_origin;
using semantic::ownership::local_id;
using semantic::ownership::local_info;
using semantic::ownership::local_role;
using semantic::ownership::move_block;
using semantic::ownership::owned_capture;
using semantic::ownership::scope_exit_event;
using semantic::ownership::shared_write_event;
using semantic::ownership::static_write;
using semantic::ownership::static_write_event;
using semantic::ownership::task_capture;
using semantic::ownership::task_capture_write_event;
using semantic::ownership::use_event;

/// The borrows an evaluated expression carries: loans it made itself, plus
/// whatever the `sources` holders carry at this point.
struct value {
  std::vector<loan_id> loans;
  std::vector<local_id> sources;
  /// Read from behind a parameter's reference: the `identity` token of
  /// this storage is not carried (`flow_event::strip`).
  local_id strip = k_no_local;
  /// A borrow's own loan, of the place it borrows: an argument's `referent`
  /// rather than its `contents` (`function_summary`).
  loan_id own = k_no_loan;
  /// A reference that is a parameter's own value, or points behind it:
  /// what it points at does not carry this storage's `identity` token.
  local_id inside_strip = k_no_local;
  /// A reference into what a call's reference result points at: what it
  /// points at holds only what this holder holds (`referent_contents_`).
  local_id inside_from = k_no_local;
  /// The value's type has no `&mut` or mutable view in it
  /// (`flow_event::read_only`): `&c` carries what `c` holds, and nothing is
  /// written through it.
  bool read_only = false;

  [[nodiscard]] static auto from_holder(local_id holder) -> value {
    return value{.loans = {}, .sources = {holder}};
  }

  [[nodiscard]] auto empty() const -> bool {
    return loans.empty() && sources.empty();
  }
};

/// One step of a resolved place: a projection without its subscript.
struct step_info {
  projection::step kind = projection::step::field;
  type_id type = k_unknown_type;
  std::string name;
  /// The position of a variant's payload, and of an element where it is
  /// known, as it is in an array pattern.
  std::optional<std::size_t> index{};
};

/// One step of a place, named as a field path names it: a tuple element
/// by its position (`u.1`).
[[nodiscard]] auto step_of(const projection &step) -> step_info {
  auto index = std::optional<std::size_t>{};
  if (step.kind == projection::step::variant_payload) {
    index = step.index;
  } else if (step.kind == projection::step::element &&
             step.subscript != nullptr &&
             step.subscript->kind == node_kind::literal) {
    const auto &digits =
        static_cast<const literal &>(*step.subscript).spelling;
    auto value = std::size_t{0};
    const auto *end = digits.data() + digits.size();
    if (std::from_chars(digits.data(), end, value).ptr == end) {
      index = value;
    }
  }
  return step_info{.kind = step.kind,
                   .type = step.type,
                   .name = step.kind == projection::step::tuple_element &&
                                   step.name.empty()
                               ? std::to_string(step.index)
                               : step.name,
                   .index = index};
}

/// Whether two places with one root are different storage: their steps part at
/// two fields, two payloads of one variant or two known elements. The steps
/// before that reach the same place in both, since a live loan of either
/// place keeps every reference on the way as it is.
[[nodiscard]] auto are_apart(const std::vector<step_info> &a,
                             const std::vector<step_info> &b) -> bool {
  for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
    if (a[i].kind != b[i].kind) {
      return false;
    }
    switch (a[i].kind) {
    case projection::step::field:
    case projection::step::tuple_element:
      if (a[i].name != b[i].name) {
        return true;
      }
      break;
    case projection::step::variant_payload:
      if (a[i].name != b[i].name) {
        return false;
      }
      if (a[i].index != b[i].index) {
        return true;
      }
      break;
    case projection::step::element:
      if (!a[i].index.has_value() || !b[i].index.has_value()) {
        return false;
      }
      if (*a[i].index != *b[i].index) {
        return true;
      }
      break;
    case projection::step::deref:
      break;
    }
  }
  return false;
}

/// A place with aliases looked through: where it is rooted in this graph,
/// and every step from there.
struct resolved_place {
  enum class root : std::uint8_t {
    local,   ///< A local of this graph (a temporary included).
    capture, ///< A capture of the enclosing lambda or task.
    global,  ///< A reified `static`.
  };
  root kind = root::local;
  local_id local = k_no_local;
  symbol_id capture = semantic::k_invalid_symbol_id;
  std::string name; ///< The root's spelling.
  type_id root_type = k_unknown_type;
  std::vector<step_info> steps;
  /// The root is a temporary holding a user `index`/`deref` result.
  bool projection_temp = false;
  /// That call reads an element (`xs[i]`), not through a handle's `deref`.
  bool projection_indexes = false;
  /// The place is read through a borrow written in the place itself
  /// (`*(&mut s)`): how the source spells what the borrow gives, and the
  /// first step past it. Empty for any other place.
  std::string lent_as;
  std::size_t lent_at = 0;
  /// The type whose `deref`/`index` call made the projection temporary.
  type_id projection_owner = semantic::k_unknown_type;
  /// The place was named through an alias binding: how it is spelled.
  std::string alias_name;
  std::size_t alias_depth = 0; ///< Steps that belong to the alias itself.
  /// The alias may be written through (`pattern_binding::writable`).
  bool alias_writable = true;
  source_span alias_span = source_span::dummy();
  bool alias_by_pattern = false;
  bool alias_below_ref = false; ///< `pattern_binding::below_ref`.
  /// The alias is a name in its arm's guard, which may not change it.
  bool alias_in_guard = false;
  /// The arm moves the part, but only once the guard holds.
  bool alias_taken_later = false;
  /// The loans of the names the place is reached through: the alias's own,
  /// then that of the name it was matched out of, and so on. An access
  /// through a name does not conflict with them.
  std::vector<loan_id> alias_loans;
  /// Holds the alias's own loan; live for as long as the name is used.
  local_id alias_holder = k_no_local;

  [[nodiscard]] auto type() const -> type_id {
    return steps.empty() ? root_type : steps.back().type;
  }

  /// Whether the value is a part of another one or is only lent here, so that
  /// taking it has to be allowed first.
  [[nodiscard]] auto is_part() const -> bool {
    return !steps.empty() || !lent_as.empty();
  }
};

/// What a captured name stands for inside a lambda or task body.
struct capture_info {
  std::string name;
  capture::mode how = capture::mode::copy;
  type_id type = k_unknown_type;
  /// What borrowing the captured place carries (its token and what it
  /// holds), and what reading it carries; `k_no_local` when its type
  /// carries no borrow.
  local_id place = k_no_local;
  local_id contents = k_no_local;
  /// A capture a lambda owns (`copy` or `move`): the value in the closure's
  /// environment, as a local of the body whose storage ends when the body
  /// returns. The closure is not dropped then, but the body cannot tell how
  /// long it lives after the call, so a borrow of what it owns must not
  /// reach the result or a place the caller reads, as a borrow of a local
  /// must not. In a task body, a `copy` capture, which ends with the task (a
  /// moved one is an ordinary local). `k_no_local` for a borrowed capture.
  local_id owned = k_no_local;
  /// What the capture's tokens are rooted at; `k_no_local` when its type
  /// carries no borrow.
  local_id storage = k_no_local;
  /// The captured place as a local of the body, which borrows and changes of
  /// it are checked against: `owned`, or a local whose storage outlives the
  /// body.
  local_id root = k_no_local;
  /// The local it captures, in the enclosing graph, when it is one: what a
  /// write is checked against (`let`, read-only indirections).
  std::optional<local_info> outer;
};

[[nodiscard]] auto base_name(std::string_view name) -> std::string {
  return std::string(name.substr(0, name.find('#')));
}

/// Whether a capture of `made` follows the borrow-or-move rule (ch. 16):
/// the lambda has no capture list, or names it bare, not `&`/`&mut`.
[[nodiscard]] auto follows_escape_rule(const capture &c) -> bool {
  return c.escape_rule;
}

class graph_builder {
public:
  graph_builder(const program_facts &facts,
                std::vector<function_cfg> &out, const graph_builder *outer,
                graph_context &context)
      : facts_(facts), out_(out), outer_(outer), context_(context) {
    if (outer != nullptr) {
      copy_params_ = outer->copy_params_;
      wraps_borrows_ = outer->wraps_borrows_;
    }
  }

  /// The summary a trait method's declared `signature` allows, if it is a
  /// `fn` type.
  [[nodiscard]] auto trait_method_summary(type_id signature) const
      -> std::optional<function_summary> {
    const auto shapes = fn_shapes(signature);
    if (!shapes.has_value()) {
      return std::nullopt;
    }
    return signature_summary(shapes->first, shapes->second,
                             /*coroutine=*/false, /*rigid=*/false,
                             /*rigid_places=*/true, /*trait_method=*/true);
  }

  /// The summary `fn`'s signature allows (`signature_summary`), held
  /// `rigid` in its type parameters or not. `contract` is what the trait method
  /// that `fn` implements allows, for a body whose word is taken: `next` hands
  /// out each element once, so its `&mut T` does not keep the iterator lent,
  /// though it is reached through the `&mut` the iterator holds.
  [[nodiscard]] auto declared_summary(const function &fn, bool rigid,
                                      const function_summary *contract) const
      -> function_summary {
    auto shapes = std::vector<param_shape>{};
    for (const auto &p : fn.params) {
      shapes.push_back(shape_of(p.type));
    }
    auto out = signature_summary(shapes, fn.return_type,
                                 fn.coroutine != coroutine_kind::none, rigid,
                                 rigid);
    for (std::size_t i = 0; contract != nullptr && i < shapes.size(); ++i) {
      if (holds_exclusive(shapes[i].type)) {
        out.params[i].result &= contract->params[i].result;
      }
    }
    return out;
  }

  auto build_function(const function &fn) -> void {
    copy_params_ = fn.copy_params;
    wraps_borrows_ = may_wrap_borrow(fn.bounds);
    begin(fn.key);
    for (const auto &p : fn.params) {
      cfg_.parameters.push_back(
          declare_param(p, static_cast<std::uint32_t>(cfg_.parameters.size())));
    }
    cfg_.coroutine = fn.coroutine != coroutine_kind::none;
    cfg_.is_function = true;
    machine_ = fn.machine;
    in_task_ = fn.coroutine == coroutine_kind::task;
    if (fn.coroutine != coroutine_kind::none && fn.start != node_key::none) {
      // A generator or task dropped before it first runs returns at once.
      cancel_point(fn.start);
    }
    finish(*fn.body);
  }

  auto build_lambda(const lambda &made, bool report_captures) -> void {
    report_captures_ = report_captures;
    begin(made.closure_key);
    for (const auto &c : made.captures) {
      auto info = capture_of(c, made);
      if (c.how == capture::mode::copy || c.how == capture::mode::move) {
        own_capture(info, made.span);
      }
      cfg_.closure_captures.push_back(function_cfg::closure_capture{
          .root = info.root, .storage = info.storage});
      symbols_.insert_or_assign(c.symbol, sym{.kind = sym::form::capture,
                                              .local = k_no_local,
                                              .alias = {},
                                              .capture = std::move(info)});
    }
    for (const auto &p : made.params) {
      static_cast<void>(declare_param(p, k_no_param));
    }
    finish(*made.body);
  }

  /// A task block's body, as the function its task runs: a capture it owns
  /// is a local of its own, keyed by its `core::capture`, and so is its copy
  /// of a `copy` value; any other stays a name of the enclosing function,
  /// which the task only borrows.
  auto build_task(const lambda &made, bool report_captures) -> void {
    report_captures_ = report_captures;
    task_block_ = true;
    in_task_ = true;
    cfg_.task_block = true;
    begin(made.key);
    for (const auto &c : made.captures) {
      if (c.how == capture::mode::move) {
        // The task owns it, and is given it as a function is a parameter.
        const auto local =
            declare(c.from.root.name, c.type, made.span, /*whole=*/true, c.key);
        cfg_.captures.push_back(give_tokens(local, c.from.root.name, c.type,
                                            made.span, k_no_param,
                                            /*capture=*/true));
        cfg_.closure_captures.push_back(function_cfg::closure_capture{
            .root = local, .storage = cfg_.captures.back().storage});
        symbols_.insert_or_assign(c.symbol, sym{.kind = sym::form::local,
                                                .local = local,
                                                .alias = {},
                                                .capture = {}});
        continue;
      }
      auto info = capture_of(c, made);
      if (c.how == capture::mode::copy) {
        own_capture(info, made.span);
      }
      cfg_.closure_captures.push_back(function_cfg::closure_capture{
          .root = info.root, .storage = info.storage});
      symbols_.insert_or_assign(c.symbol, sym{.kind = sym::form::capture,
                                              .local = k_no_local,
                                              .alias = {},
                                              .capture = std::move(info)});
    }
    if (made.task_start != node_key::none) {
      // A task dropped before it first runs returns at once.
      cancel_point(made.task_start);
    }
    finish(*made.body);
  }

private:
  struct sym {
    enum class form : std::uint8_t { local, alias, capture };
    form kind = form::local;
    local_id local = k_no_local;
    resolved_place alias;
    capture_info capture;
  };

  struct scope {
    node_key key = node_key::none;
    std::vector<local_id> owned{};
    bool is_loop = false;
    block_id continue_target = 0;
    block_id break_target = 0;
    /// How many `temporaries_` frames were open when the scope was.
    std::size_t temporary_depth = 0;
  };

  struct temporary_frame {
    node_key key = node_key::none;
    std::vector<local_id> temps;
  };

  program_facts facts_;
  /// The parameters that the function (`function::copy_params`) and the
  /// enclosing `static_if` arms know are `copy`.
  std::vector<type_id> copy_params_;
  /// Something known here of a type parameter lets a value of it be made
  /// from a borrow (`may_wrap_borrow`).
  bool wraps_borrows_ = false;
  std::vector<function_cfg> &out_;
  const graph_builder *outer_;
  graph_context &context_;
  /// What `yield` hands out: live after the body exits, like the result.
  local_id yield_slot_ = k_no_local;
  /// The `parameter_storage` of each parameter or owned capture's local.
  std::unordered_map<local_id, local_id> storage_of_;
  /// For a call's reference result, the temporary a place reads it through,
  /// and a `let` of a shared borrow: a holder of what the place it points at may hold, which is
  /// what the arguments that reach it hold.
  std::unordered_map<local_id, local_id> referent_contents_;
  /// The storages a token lets the body write through.
  std::vector<local_id> writable_storages_;
  /// The body is `machine` code, whose raw-pointer writes the graph does
  /// not follow (`raw_store`).
  bool machine_ = false;
  bool report_captures_ = true;
  bool task_block_ = false;
  bool in_task_ = false;
  function_cfg cfg_;
  std::vector<scope> scopes_;
  std::unordered_map<symbol_id, sym> symbols_;
  block_id current_ = 0;
  block_id exit_ = 0;
  local_id return_slot_ = 0;
  /// Each incoming loan points to the caller's storage, which stays live
  /// after this graph exits even if its parameter binding is reassigned.
  std::vector<local_id> parameter_storage_;
  std::map<std::pair<local_id, std::string>, local_id> field_paths_;
  std::vector<temporary_frame> temporaries_;
  /// The values that `keep_with_let` found.
  std::unordered_set<const expr *> kept_with_let_;
  /// A part of a place that a name stands for, by the place's root.
  struct named_part {
    loan_id loan = k_no_loan;
    std::vector<step_info> steps;
  };
  std::unordered_map<local_id, std::vector<named_part>> named_parts_;
  /// The `crew_tasks` holder of each open crew, by the crew's symbol.
  std::unordered_map<symbol_id, local_id> crews_;
  /// For each generic lambda already bound in this graph, the loans its
  /// first copy took: the later copies carry them instead of borrowing again.
  std::unordered_map<node_key, std::vector<loan_id>> generic_loans_;
  /// Each local, and a local whose value it was given (`note_drop_reads`).
  std::vector<std::pair<local_id, local_id>> drop_reads_from_;
  /// The temporary that holds each `user index/deref` result root.
  /// While an `index_set` call's receiver is checked.
  bool storing_ = false;
  /// While a borrow made for an invariant's check is read: its type.
  std::optional<type_id> checked_invariant_;
  // Set only when `graph_context::ends` is (`check_borrow_ends`).
  /// A block whose statements are being read.
  struct open_block {
    const block *at = nullptr;
    /// The statement being read, or null for the result.
    const stmt *current = nullptr;
    /// Lowering knows the block by its shape, so nothing is added to it.
    bool fixed = false;
    /// A `return` that checks something first: it takes checks, and no names.
    bool exit = false;
  };
  std::vector<open_block> open_blocks_;
  std::unordered_map<const block *, std::uint32_t> block_scopes_;
  /// The block each name is declared in; a parameter or capture has none.
  std::unordered_map<symbol_id, std::uint32_t> declared_in_;
  /// The guards of borrows of a whole object, by the borrow.
  std::unordered_map<const borrow *, std::vector<std::uint32_t>> whole_guards_;
  /// The block whose result is the body's.
  const block *body_ = nullptr;
  /// The next block known to be `open_block::fixed` by what holds it.
  const block *fixed_block_ = nullptr;
  /// While an index call's inserted `&` receiver is borrowed: the access
  /// is reported as a read of the collection.
  bool index_read_ = false;
  /// While a call's `&mut` receiver is evaluated: the call's method.
  std::string receiver_of_;
  std::set<local_id> projection_temps_;
  /// The subset whose call reads a `static` (`nested[0]`).
  std::set<local_id> projection_statics_;
  /// The subset whose call reads an element (`indexes`).
  std::set<local_id> projection_elements_;

  // ------------------------------------------------------------------
  //  Graph primitives.
  // ------------------------------------------------------------------

  auto begin(node_key key) -> void {
    current_ = new_block();
    exit_ = new_block();
    return_slot_ = new_local("the returned value", local_role::return_slot,
                             k_unknown_type, source_span::dummy(), false);
    cfg_.exit = exit_;
    cfg_.return_slot = return_slot_;
    push_scope(key);
  }

  auto finish(const block &body) -> void {
    // The body is a scope of its own inside the parameters' scope, keyed as
    // lowering keys the body block.
    if (body.key != node_key::none && body.key != scopes_.back().key) {
      push_scope(body.key);
    }
    body_ = &body;
    auto tail = eval_block(body);
    flow(return_slot_, tail, /*replace=*/true);
    for (auto i = scopes_.size(); i > 0; --i) {
      mark_scope_exit(scopes_[i - 1]);
    }
    leave_scopes(0);
    scopes_.clear();
    goto_block(exit_);
    current_ = exit_;
    emit(use_event{.local = return_slot_});
    if (yield_slot_ != k_no_local) {
      emit(use_event{.local = yield_slot_});
    }
    if (cfg_.spawned != k_no_local) {
      emit(use_event{.local = cfg_.spawned});
    }
    for (const auto storage : parameter_storage_) {
      emit(use_event{.local = storage});
    }
    settle_drop_reads();
    out_.push_back(std::move(cfg_));
  }

  auto cancel_point(node_key key) -> void {
    const auto early = new_block();
    const auto rest = new_block();
    fork(rest, early);
    current_ = early;
    emit_return(value{}, key);
    current_ = rest;
  }

  auto new_block() -> block_id {
    cfg_.blocks.emplace_back();
    return static_cast<block_id>(cfg_.blocks.size() - 1);
  }

  auto emit(semantic::ownership::event e) -> void {
    if (const auto *a = std::get_if<access_event>(&e);
        a != nullptr && a->kind == access_kind::borrow_mut) {
      // Another value may be stored there: only the type says what.
      mark_drop_reads(root_of(a->local));
    }
    cfg_.blocks[current_].events.push_back(std::move(e));
  }

  auto goto_block(block_id target) -> void {
    cfg_.blocks[current_].successors.push_back(target);
  }

  auto fork(block_id a, block_id b) -> void {
    goto_block(a);
    goto_block(b);
  }

  auto start_unreachable() -> void { current_ = new_block(); }

  auto new_local(std::string name, local_role role, type_id type,
                 source_span span, bool movable) -> local_id {
    cfg_.locals.push_back(local_info{.name = std::move(name),
                                     .role = role,
                                     .type = type,
                                     .span = span,
                                     .movable = movable});
    return static_cast<local_id>(cfg_.locals.size() - 1);
  }

  auto new_temp(local_role role) -> local_id {
    const auto temp = new_local({}, role, k_unknown_type, source_span::dummy(),
                                false);
    flow(temp, value{}, /*replace=*/true);
    return temp;
  }

  auto new_loan(local_id root, bool is_mut, loan_origin origin,
                source_span span) -> loan_id {
    cfg_.loans.push_back(loan_info{
        .root = root, .is_mut = is_mut, .origin = origin, .span = span});
    return static_cast<loan_id>(cfg_.loans.size() - 1);
  }

  auto access(local_id local, access_kind kind, source_span span,
              loan_id exempt = k_no_loan, bool projected = false,
              node_key node = node_key::none,
              const semantic::generic_lambda_copy *generic_copy = nullptr)
      -> void {
    emit(access_event{.local = local,
                      .kind = kind,
                      .span = span,
                      .exempt = exempt,
                      .projected = projected,
                      .node = node,
                      .generic_copy = generic_copy});
  }

  auto flow(local_id dest, const value &v, bool replace,
            bool read_only = false) -> void {
    if (!replace && v.empty()) {
      return;
    }
    emit(flow_event{.dest = dest,
                    .loans = v.loans,
                    .sources = v.sources,
                    .replace = replace,
                    .strip = v.strip,
                    .read_only = read_only || v.read_only});
  }

  auto stash(local_id temp, const value &v) -> void {
    flow(temp, v, /*replace=*/false);
  }

  /// What the place a reference `v` points at may hold: all that `v` carries
  /// but the borrow of the place itself.
  [[nodiscard]] static auto inside_of(const value &v) -> value {
    if (v.inside_from != k_no_local) {
      auto inside = value::from_holder(v.inside_from);
      inside.read_only = v.read_only;
      return inside;
    }
    auto inside = value{.loans = {}, .sources = v.sources,
                        .strip = v.inside_strip, .read_only = v.read_only};
    std::ranges::copy_if(v.loans, std::back_inserter(inside.loans),
                         [&](loan_id loan) { return loan != v.own; });
    return inside;
  }

  auto bind_value(local_id local, const value &v) -> void {
    const auto type = cfg_.locals[local].type;
    flow(local, bears(type) ? v : value{}, /*replace=*/true);
  }

  // ------------------------------------------------------------------
  //  Types.
  // ------------------------------------------------------------------

  [[nodiscard]] auto known(type_id type) const -> bool {
    return !facts_.types().is_unknown(type);
  }

  [[nodiscard]] auto kind_of(type_id type) const -> std::optional<type_kind> {
    if (!known(type)) {
      return std::nullopt;
    }
    return facts_.types().entry(type).kind;
  }

  /// The checker classified `type` (`type_classes::classified_types`).
  [[nodiscard]] auto classified(type_id type) const -> bool {
    return static_cast<std::size_t>(type) <
           facts_.classes().classified_types;
  }

  enum class bearing : std::uint8_t { any, own, mut };

  /// Whether `type` bears in the sense of `which` (the sets in
  /// `type_classes`). A type interned after the checker classified
  /// the table (the emitter makes `&fn(T) -> U` for a call through a held
  /// closure) is read from its structure; a struct or sum among them is
  /// held to bear, since its fields need the checker's substitution.
  [[nodiscard]] auto bears_as(type_id type, bearing which) const -> bool {
    if (!known(type)) {
      return true;
    }
    if (classified(type)) {
      const auto &set =
          which == bearing::any   ? facts_.classes().borrow_bearing_types
          : which == bearing::own ? facts_.classes().own_borrow_bearing_types
                                  : facts_.classes().mut_bearing_types;
      return set.contains(type);
    }
    const auto &e = facts_.types().entry(type);
    switch (e.kind) {
    case type_kind::type_param_kind:
      return which != bearing::own;
    case type_kind::ref_kind:
      // Nothing is written through a `&` (ch. 14).
      return which != bearing::mut || e.is_mut;
    case type_kind::fn_kind:
    case type_kind::param_app_kind:
    case type_kind::struct_kind:
    case type_kind::sum_kind:
      return true;
    default:
      break;
    }
    if (facts_.types().bears_as_view(type)) {
      return which != bearing::mut || facts_.types().is_mut_view(type);
    }
    if (e.kind == type_kind::builtin_generic_kind &&
        (e.name == "generator" || e.name == "task")) {
      return true;
    }
    return (e.result != k_unknown_type && bears_as(e.result, which)) ||
           std::ranges::any_of(e.args, [&](type_id arg) {
             return bears_as(arg, which);
           });
  }

  [[nodiscard]] auto bears(type_id type) const -> bool {
    return bears_as(type, bearing::any);
  }

  /// A value of `type` holds a handle to a lock, channel or watch that can
  /// hold a borrow (`type_classes::cell_types`).
  [[nodiscard]] auto holds_cell(type_id type) const -> bool {
    if (!known(type)) {
      return false;
    }
    if (classified(type)) {
      return facts_.classes().cell_types.contains(type);
    }
    const auto &e = facts_.types().entry(type);
    if (e.kind == type_kind::struct_kind && e.module_name == "std.sync") {
      return std::ranges::any_of(e.args,
                                 [&](type_id arg) { return bears(arg); });
    }
    return (e.result != k_unknown_type && holds_cell(e.result)) ||
           std::ranges::any_of(e.args, [&](type_id arg) {
             return holds_cell(arg);
           });
  }

  /// `type` is a `&`, through which only a lock, channel or watch changes.
  [[nodiscard]] auto is_shared_reference(type_id type) const -> bool {
    return kind_of(type) == type_kind::ref_kind &&
           !facts_.types().entry(type).is_mut;
  }

  /// A value of `type` may hold a `&mut` or `mut` view, so a callee given
  /// it may store a borrow where it points. A `copy` value holds neither
  /// (ch. 14), so neither does a type parameter bounded by `copy`, or one
  /// a `static if` arm narrowed to `copy`.
  [[nodiscard]] auto mut_bears(type_id type) const -> bool {
    if (known(type) && facts_.is_copy(type, copy_params_)) {
      return false;
    }
    return bears_as(type, bearing::mut);
  }

  /// `type` itself is or holds a reference or view, apart from what its
  /// type parameters stand for.
  [[nodiscard]] auto own_bears(type_id type) const -> bool {
    if (is_type_variable(type)) {
      return false;
    }
    return bears_as(type, bearing::own);
  }

  /// An implicit generic's parameter type (`def first(a, b)`): a type
  /// variable that stands for one of its type parameters.
  [[nodiscard]] auto is_type_variable(type_id type) const -> bool {
    return !known(type) && type != k_unknown_type &&
           facts_.types().entry(type).kind == type_kind::type_var_kind;
  }

  /// A type a signature says nothing more about: unknown, or an
  /// application of an abstract higher-kinded parameter.
  [[nodiscard]] auto opaque(type_id type) const -> bool {
    return !known(type) && !is_type_variable(type);
  }

  /// The type parameter an associated type is of (`T` for `T.item`), and
  /// any other type itself. What `T`'s impl hands out as an `item` may be
  /// what a `T` holds, and the other way round. One of a `&T` may hold that
  /// too.
  [[nodiscard]] auto subject_of(type_id type) const -> type_id {
    while (facts_.types().entry(type).trait != nullptr) {
      type = referent(facts_.types().entry(type).result);
    }
    return type;
  }

  /// Whether `type` mentions an associated type of a type parameter.
  [[nodiscard]] auto mentions_projection(type_id type) const -> bool {
    auto pending = std::vector<type_id>{type};
    while (!pending.empty()) {
      const auto &e = facts_.types().entry(pending.back());
      pending.pop_back();
      if (e.trait != nullptr) {
        return true;
      }
      if (e.result != k_unknown_type) {
        pending.push_back(e.result);
      }
      pending.insert(pending.end(), e.args.begin(), e.args.end());
    }
    return false;
  }

  /// The type parameters `type` is made of, or `nullopt` when it is
  /// opaque somewhere (`opaque`).
  [[nodiscard]] auto type_params_of(type_id type) const
      -> std::optional<std::set<type_id>> {
    auto out = std::set<type_id>{};
    auto pending = std::vector<type_id>{type};
    while (!pending.empty()) {
      const auto at = pending.back();
      pending.pop_back();
      if (opaque(at)) {
        return std::nullopt;
      }
      const auto &e = facts_.types().entry(at);
      if (e.kind == type_kind::type_param_kind ||
          e.kind == type_kind::type_var_kind) {
        out.insert(subject_of(at));
        pending.insert(pending.end(), e.args.begin(), e.args.end());
        continue;
      }
      if (e.kind == type_kind::existential_kind) {
        return std::nullopt;
      }
      if (e.result != k_unknown_type) {
        pending.push_back(e.result);
      }
      pending.insert(pending.end(), e.args.begin(), e.args.end());
    }
    return out;
  }

  /// Whether a value of `holder` may hold the borrows a value of `from`
  /// holds. A holder whose own type holds no reference or view holds only
  /// what arrived in its type parameters, so it may hold them only from a
  /// value whose type mentions one of those parameters (or a callable or
  /// coroutine, which may hold anything).
  [[nodiscard]] auto may_hold_from(type_id holder, type_id from) const
      -> bool {
    if (own_bears(holder)) {
      return true;
    }
    const auto params = type_params_of(holder);
    if (!params.has_value()) {
      return true;
    }
    auto pending = std::vector<type_id>{from};
    auto seen = std::set<type_id>{};
    while (!pending.empty()) {
      const auto at = pending.back();
      pending.pop_back();
      if (!seen.insert(at).second) {
        continue;
      }
      if (opaque(at)) {
        return true;
      }
      const auto &e = facts_.types().entry(at);
      if (e.kind == type_kind::type_param_kind ||
          e.kind == type_kind::type_var_kind) {
        if (params->contains(subject_of(at))) {
          return true;
        }
        pending.insert(pending.end(), e.args.begin(), e.args.end());
        continue;
      }
      if (e.kind == type_kind::fn_kind ||
          e.kind == type_kind::existential_kind ||
          (e.kind == type_kind::builtin_generic_kind &&
           (e.name == "generator" || e.name == "task"))) {
        return true;
      }
      if (e.result != k_unknown_type) {
        pending.push_back(e.result);
      }
      pending.insert(pending.end(), e.args.begin(), e.args.end());
    }
    return false;
  }

  /// Whether a value of `holder` may hold a borrow of a place of type
  /// `place` or of a part of one (`type_classes::pointee_types`).
  [[nodiscard]] auto may_point_into(type_id holder, type_id place) const
      -> bool {
    if (is_type_variable(holder)) {
      return false;
    }
    if (opaque(holder) || opaque(place)) {
      return true;
    }
    const auto pointees = facts_.classes().pointee_types.find(holder);
    if (pointees == facts_.classes().pointee_types.end()) {
      return own_bears(holder);
    }
    const auto parts = facts_.classes().owned_components.find(place);
    if (parts == facts_.classes().owned_components.end()) {
      return true;
    }
    const auto &within = parts->second;
    if (std::ranges::binary_search(within, k_unknown_type)) {
      return true;
    }
    return std::ranges::any_of(pointees->second, [&](type_id pointee) {
      return pointee == k_unknown_type ||
             std::ranges::binary_search(within, pointee);
    });
  }

  [[nodiscard]] auto referent(type_id type) const -> type_id {
    while (kind_of(type) == type_kind::ref_kind) {
      type = facts_.types().entry(type).result;
    }
    return type;
  }

  [[nodiscard]] auto movable(type_id type) const -> bool {
    return known(type) && !facts_.is_copy(type, copy_params_);
  }

  /// Whether taking the value of `e` leaves its place without one.
  [[nodiscard]] auto moves(const expr &e) const -> bool {
    return e.hides_copy() || movable(e.type);
  }

  /// Whether `b` takes its part out of the subject.
  [[nodiscard]] static auto takes_part(const pattern_binding &b) -> bool {
    return b.how == pattern_binding::mode::move;
  }

  /// Whether a binding of `m` takes a part whose type hides that it copies.
  [[nodiscard]] static auto hides_copy(const match_expr &m) -> bool {
    return std::ranges::any_of(m.arms, [](const match_arm &arm) -> bool {
      return std::ranges::any_of(
          arm.alternatives, [](const pattern_alternative &alt) -> bool {
            return std::ranges::any_of(alt.bindings,
                                       &pattern_binding::hides_copy);
          });
    });
  }

  [[nodiscard]] auto droppable(type_id type) const -> bool {
    return facts_.drop_plans().contains(type);
  }

  [[nodiscard]] auto has_own_drop(type_id type) const -> bool {
    const auto it = facts_.drop_plans().find(type);
    return it != facts_.drop_plans().end() &&
           it->second.own_drop.has_value();
  }

  /// Whether dropping a value of `type` may read through a borrow the value
  /// holds: some type it owns has a `drop` that can. A type whose drop only
  /// releases what it owns (a `list[&t]`) does not read the references.
  ///
  /// A `drop` written outside the standard library may read whatever its type
  /// holds, a type parameter included. One in the standard library reads the
  /// references its own fields hold, and drops the values of its type
  /// arguments. A callable or coroutine may own anything, and so may what a
  /// type parameter stands for.
  [[nodiscard]] auto drop_reads(type_id type) const -> bool {
    if (const auto found = context_.drop_reads.find(type);
        found != context_.drop_reads.end()) {
      return found->second;
    }
    auto pending = std::vector<type_id>{type};
    auto seen = std::set<type_id>{};
    auto reads = false;
    while (!pending.empty() && !reads) {
      const auto at = facts_.types().strip_refinement(pending.back());
      pending.pop_back();
      if (!seen.insert(at).second) {
        continue;
      }
      if (!known(at)) {
        reads = true;
        break;
      }
      const auto &e = facts_.types().entry(at);
      switch (e.kind) {
      case type_kind::type_param_kind:
      case type_kind::param_app_kind:
        reads = bears(at) && !facts_.is_copy(at, copy_params_);
        break;
      case type_kind::fn_kind:
        reads = true;
        break;
      case type_kind::existential_kind:
        pending.push_back(e.result);
        break;
      case type_kind::array_kind:
        pending.push_back(e.result);
        break;
      case type_kind::tuple_kind:
        pending.insert(pending.end(), e.args.begin(), e.args.end());
        break;
      case type_kind::builtin_generic_kind:
        if (e.name == "generator" || e.name == "task") {
          reads = true;
        } else if (e.name == "option" || e.name == "result") {
          pending.insert(pending.end(), e.args.begin(), e.args.end());
        }
        break;
      case type_kind::struct_kind:
      case type_kind::sum_kind: {
        const auto parts = parts_of(at);
        pending.insert(pending.end(), parts.begin(), parts.end());
        const auto plan = facts_.drop_plans().find(at);
        if (plan == facts_.drop_plans().end() ||
            !plan->second.own_drop.has_value()) {
          break;
        }
        const auto &owner = plan->second.own_drop->owner_module;
        if (owner == "std" || owner.starts_with("std.")) {
          reads = holds_reference(at);
          pending.insert(pending.end(), e.args.begin(), e.args.end());
        } else {
          reads = bears(at);
        }
        break;
      }
      default:
        break;
      }
    }
    context_.drop_reads.emplace(type, reads);
    return reads;
  }

  /// The types of a struct's fields or of a sum's payloads.
  [[nodiscard]] auto parts_of(type_id type) const -> std::vector<type_id> {
    auto out = std::vector<type_id>{};
    for (const auto *shapes : {&facts_.shapes(), &facts_.open_shapes()}) {
      const auto found = shapes->find(type);
      if (found == shapes->end()) {
        continue;
      }
      for (const auto &field : found->second.fields) {
        out.push_back(field.type);
      }
      for (const auto &variant : found->second.variants) {
        out.insert(out.end(), variant.payload.begin(), variant.payload.end());
      }
    }
    return out;
  }

  /// Whether a value of `type` holds a reference or view itself, in its
  /// fields, payloads or elements, and not behind a raw pointer.
  [[nodiscard]] auto holds_reference(type_id type) const -> bool {
    auto pending = std::vector<type_id>{type};
    auto seen = std::set<type_id>{};
    while (!pending.empty()) {
      const auto at = facts_.types().strip_refinement(pending.back());
      pending.pop_back();
      if (!seen.insert(at).second) {
        continue;
      }
      const auto kind = kind_of(at);
      if (kind == type_kind::ref_kind || kind == type_kind::fn_kind ||
          facts_.types().bears_as_view(at)) {
        return true;
      }
      const auto parts = parts_of(at);
      pending.insert(pending.end(), parts.begin(), parts.end());
      if (kind == type_kind::tuple_kind || kind == type_kind::array_kind ||
          kind == type_kind::builtin_generic_kind) {
        const auto &e = facts_.types().entry(at);
        pending.insert(pending.end(), e.args.begin(), e.args.end());
        if (e.result != k_unknown_type) {
          pending.push_back(e.result);
        }
      }
    }
    return false;
  }

  /// Whether dropping the value of `e` may read a borrow it holds. A closure
  /// written here is known better than its type: its drop drops the values
  /// it owns, and does not read what it only borrows. `from` receives the
  /// locals whose values `e` takes.
  auto value_drop_reads(const expr &e, std::vector<local_id> &from) const
      -> bool {
    if (!drop_reads(e.type)) {
      return false;
    }
    const auto any = [&](const std::vector<ptr<expr>> &parts) -> bool {
      auto reads = false;
      for (const auto &part : parts) {
        reads = value_drop_reads(*part, from) || reads;
      }
      return reads;
    };
    switch (e.kind) {
    case node_kind::use: {
      const auto local = whole_local(static_cast<const use &>(e).from);
      if (local == k_no_local) {
        return true;
      }
      from.push_back(local);
      return false;
    }
    case node_kind::lambda: {
      auto reads = false;
      for (const auto &c : static_cast<const lambda &>(e).captures) {
        if (c.how != capture::mode::move || !drop_reads(c.type)) {
          continue;
        }
        const auto local = whole_local(c.from);
        if (local == k_no_local) {
          reads = true;
        } else {
          from.push_back(local);
        }
      }
      return reads;
    }
    case node_kind::tuple_init:
    case node_kind::array_init:
    case node_kind::struct_init:
      return has_own_drop(e.type) ||
             any(static_cast<const aggregate_init &>(e).elements);
    case node_kind::variant_init:
      return has_own_drop(e.type) ||
             any(static_cast<const variant_init &>(e).payload);
    default:
      return true;
    }
  }

  /// The binding `p` names, when it is the whole of a local of this graph
  /// that drops its own value.
  [[nodiscard]] auto whole_local(const place &p) const -> local_id {
    if (p.root.kind != place_root::origin::local || !p.path.empty()) {
      return k_no_local;
    }
    const auto found = symbols_.find(p.root.symbol);
    if (found == symbols_.end() || found->second.kind != sym::form::local ||
        !cfg_.locals[found->second.local].whole) {
      return k_no_local;
    }
    return found->second.local;
  }

  [[nodiscard]] auto root_of(local_id local) const -> local_id {
    while (cfg_.locals[local].parent != k_no_local) {
      local = cfg_.locals[local].parent;
    }
    return local;
  }

  /// `local` may hold any value of its type.
  auto mark_drop_reads(local_id local) -> void {
    if (cfg_.locals[local].whole) {
      cfg_.locals[local].drop_reads = drop_reads(cfg_.locals[local].type);
    }
  }

  /// `local` is given the value of `e`.
  auto note_drop_reads(local_id local, const expr &e) -> void {
    auto from = std::vector<local_id>{};
    if (value_drop_reads(e, from)) {
      mark_drop_reads(local);
    }
    for (const auto source : from) {
      drop_reads_from_.emplace_back(local, source);
    }
  }

  /// Settles what each local's drop may read once every value given to it is
  /// known, and what is left of it when its parts have been moved out.
  auto settle_drop_reads() -> void {
    for (auto changed = true; changed;) {
      changed = false;
      for (const auto &[local, source] : drop_reads_from_) {
        if (cfg_.locals[source].drop_reads && !cfg_.locals[local].drop_reads) {
          mark_drop_reads(local);
          changed = cfg_.locals[local].drop_reads || changed;
        }
      }
    }
    for (auto &info : cfg_.locals) {
      if (info.role == local_role::field_path) {
        info.drop_reads = drop_reads(info.type);
      }
      if (info.drop_reads) {
        info.drop_reads_rest = drop_reads_beside(info);
      }
    }
  }

  /// Whether a part of `info`'s value with no `field_path` local, or a `drop`
  /// of its type's own, may read a borrow.
  [[nodiscard]] auto drop_reads_beside(const local_info &info) const -> bool {
    if (info.children.empty() || has_own_drop(info.type)) {
      return true;
    }
    auto parts = std::vector<std::pair<std::string, type_id>>{};
    if (kind_of(info.type) == type_kind::tuple_kind) {
      const auto &members = facts_.types().entry(info.type).args;
      for (std::size_t i = 0; i < members.size(); ++i) {
        parts.emplace_back(std::to_string(i), members[i]);
      }
    } else {
      for (const auto *shapes : {&facts_.shapes(), &facts_.open_shapes()}) {
        if (const auto found = shapes->find(info.type);
            found != shapes->end()) {
          for (const auto &field : found->second.fields) {
            parts.emplace_back(field.name, field.type);
          }
        }
      }
    }
    return parts.empty() ||
           std::ranges::any_of(parts, [&](const auto &part) -> bool {
             const auto name = std::format("{}.{}", info.name, part.first);
             return drop_reads(part.second) &&
                    std::ranges::none_of(info.children, [&](local_id child) {
                      return cfg_.locals[child].name == name;
                    });
           });
  }

  /// A value of `type` holds what it stands for: it is not a reference, a raw
  /// pointer or a view, which only point at storage owned elsewhere. The
  /// variable of one ends with its scope, and what it points at does not.
  [[nodiscard]] auto owns_storage(type_id type) const -> bool {
    if (kind_of(type) == type_kind::ref_kind ||
        kind_of(type) == type_kind::ptr_kind) {
      return false;
    }
    return !facts_.types().is_view(referent(type));
  }

  /// Whether what a call gives a `holder` may be reached through a `&mut` or
  /// mutable view that a lent value of type `from` holds (`h.view[a..b]` of a
  /// `h: &mut t`). It is good for only as long as nothing else uses that
  /// `&mut`, so it keeps the value lent, though it does not point at a part of
  /// it. A `T` of `from` is not one: a value behind one is moved out.
  [[nodiscard]] auto may_reborrow(type_id holder, type_id from) const -> bool {
    return own_bears(holder) && holds_exclusive(from);
  }

  /// Whether a value of `type` holds a `&mut` or mutable view that is stated
  /// in its type: not one behind a `&` or a raw pointer, which do not depend
  /// on what holds them, nor one a closure captures.
  [[nodiscard]] auto holds_exclusive(type_id type) const -> bool {
    auto pending = std::vector<type_id>{type};
    auto seen = std::set<type_id>{};
    while (!pending.empty()) {
      const auto at = facts_.types().strip_refinement(pending.back());
      pending.pop_back();
      if (!known(at) || !seen.insert(at).second) {
        continue;
      }
      const auto &e = facts_.types().entry(at);
      if (facts_.types().is_mut_view(at) ||
          (e.kind == type_kind::ref_kind && e.is_mut)) {
        return true;
      }
      const auto parts = parts_of(at);
      pending.insert(pending.end(), parts.begin(), parts.end());
      if (e.kind == type_kind::tuple_kind || e.kind == type_kind::array_kind ||
          e.kind == type_kind::builtin_generic_kind) {
        pending.insert(pending.end(), e.args.begin(), e.args.end());
        if (e.result != k_unknown_type) {
          pending.push_back(e.result);
        }
      }
    }
    return false;
  }

  // ------------------------------------------------------------------
  //  Scopes and names.
  // ------------------------------------------------------------------

  auto push_scope(node_key key) -> void {
    scopes_.push_back(
        scope{.key = key, .temporary_depth = temporaries_.size()});
  }

  /// Ends the storage of what is inside the scope at `depth` and of the scope
  /// itself, innermost first (ch. 17, Early exits): the temporaries of the
  /// statements inside a scope, then the scope's names. The scopes and the
  /// frames stay open: this is one path that leaves them.
  auto leave_scopes(std::size_t depth) -> void {
    for (auto i = scopes_.size(); i > depth; --i) {
      for (const auto temp : temporaries_in(i - 1)) {
        access(temp, access_kind::storage_dead, cfg_.locals[temp].span);
      }
      for (const auto local : std::views::reverse(scopes_[i - 1].owned)) {
        emit(access_event{.local = local,
                          .kind = access_kind::storage_dead,
                          .span = cfg_.locals[local].span,
                          .variable_only =
                              !owns_storage(cfg_.locals[local].type)});
      }
    }
  }

  /// The temporaries of the statements inside the scope at `index` and
  /// outside the scope it holds, the last made first.
  [[nodiscard]] auto temporaries_in(std::size_t index) const
      -> std::vector<local_id> {
    const auto inner = index + 1 < scopes_.size()
                           ? scopes_[index + 1].temporary_depth
                           : temporaries_.size();
    auto out = std::vector<local_id>{};
    for (auto i = inner; i > scopes_[index].temporary_depth; --i) {
      const auto &temps = temporaries_[i - 1].temps;
      out.insert(out.end(), temps.rbegin(), temps.rend());
    }
    return out;
  }

  [[nodiscard]] auto whole_only(std::vector<local_id> locals) const
      -> std::vector<local_id> {
    std::erase_if(locals,
                  [&](local_id local) { return !cfg_.locals[local].whole; });
    return locals;
  }

  [[nodiscard]] auto exit_group(const scope &s) const -> std::vector<local_id> {
    auto group = std::vector<local_id>{};
    for (const auto local : std::views::reverse(s.owned)) {
      if (cfg_.locals[local].whole) {
        group.push_back(local);
      }
    }
    return group;
  }

  auto mark_scope_exit(const scope &s) -> void {
    if (s.key != node_key::none) {
      emit(scope_exit_event{.key = s.key, .groups = {exit_group(s)}});
    }
  }

  auto mark_jump(node_key jump, std::size_t depth) -> void {
    auto event = scope_exit_event{.key = jump, .groups = {}};
    for (auto i = scopes_.size(); i > depth; --i) {
      event.groups.push_back(whole_only(temporaries_in(i - 1)));
      event.groups.push_back(exit_group(scopes_[i - 1]));
    }
    emit(std::move(event));
  }

  auto pop_scope() -> void {
    mark_scope_exit(scopes_.back());
    leave_scopes(scopes_.size() - 1);
    scopes_.pop_back();
  }

  /// Declares a local. A `whole` one owns its value outright and is
  /// dropped with its scope; `node` is its drop schedule key.
  auto declare(std::string_view name, type_id type, source_span span,
               bool whole, node_key node, bool owned_binding = false)
      -> local_id {
    const auto spelled = base_name(name);
    const auto local =
        new_local(spelled, local_role::binding, type, span, movable(type));
    auto &info = cfg_.locals[local];
    info.whole = whole;
    info.node = node;
    info.drop_reads = (whole || owned_binding) && drop_reads(type);
    const auto owned = owns_storage(type);
    info.owns = (whole || owned_binding) && owned &&
                kind_of(type) != type_kind::ptr_kind;
    scopes_.back().owned.push_back(local);
    return local;
  }

  auto declare_param(const param &p, std::uint32_t index) -> parameter_tokens {
    const auto local = declare(p.name, p.type, p.span, /*whole=*/true,
                               p.key);
    symbols_.insert_or_assign(p.symbol, sym{.kind = sym::form::local,
                                            .local = local,
                                            .alias = {},
                                            .capture = {}});
    return give_tokens(local, p.name, p.type, p.span, index,
                       /*capture=*/false);
  }

  /// Gives `local`, a parameter or a capture the body owns, what the caller
  /// passes: a `contents` token for the borrows the value holds and, for a
  /// reference, an `identity` token for the place it points at. Both are
  /// rooted at a `parameter_storage` local that is live after the body
  /// exits, so a borrow stored where the value points outlives the body.
  auto give_tokens(local_id local, std::string_view name, type_id type,
                   source_span span, std::uint32_t index, bool capture)
      -> parameter_tokens {
    auto out = parameter_tokens{.local = local,
                                .storage = k_no_local,
                                .contents = k_no_loan,
                                .identity = k_no_loan,
                                .by_reference =
                                    kind_of(type) == type_kind::ref_kind};
    if (!bears(type)) {
      return out;
    }
    out.storage = new_storage(name, type, span, capture);
    storage_of_.insert_or_assign(local, out.storage);
    auto given = value{};
    if (out.by_reference) {
      out.identity = new_token(out.storage, facts_.types().entry(type).is_mut,
                               index, /*identity=*/true, span);
      given.loans.push_back(out.identity);
    }
    // Nothing but a lock, channel or watch is written through a `&`
    // (ch. 14), so what a shared reference's referent holds is read only.
    const auto writable =
        !out.by_reference || facts_.types().entry(type).is_mut;
    out.contents = new_token(out.storage,
                             writable && mut_bears(referent_once(type)), index,
                             /*identity=*/false, span, holds_cell(type));
    given.loans.push_back(out.contents);
    flow(local, given, /*replace=*/true);
    return out;
  }

  auto new_storage(std::string_view name, type_id type, source_span span,
                   bool capture) -> local_id {
    const auto storage = new_local(base_name(name),
                                   local_role::parameter_storage, type, span,
                                   false);
    cfg_.locals[storage].capture = capture;
    parameter_storage_.push_back(storage);
    return storage;
  }

  auto new_token(local_id storage, bool is_mut, std::uint32_t index,
                 bool identity, source_span span, bool cell = false)
      -> loan_id {
    const auto token = new_loan(storage, is_mut, loan_origin::borrow, span);
    cfg_.loans[token].cell = cell;
    if ((is_mut || cell) && std::ranges::find(writable_storages_, storage) ==
                      writable_storages_.end()) {
      writable_storages_.push_back(storage);
    }
    cfg_.loans[token].param = index;
    cfg_.loans[token].identity = identity;
    return token;
  }

  /// What a reference type points at; any other type itself.
  [[nodiscard]] auto referent_once(type_id type) const -> type_id {
    return kind_of(type) == type_kind::ref_kind
               ? facts_.types().entry(type).result
               : type;
  }

  /// A capture of the lambda or task `made`. One whose type carries a
  /// borrow is given tokens as a parameter is: borrowing the captured place
  /// carries its `identity` token (mutable when the closure may write it)
  /// and what it holds; reading it carries what it holds.
  auto capture_of(const capture &c, const lambda &made) -> capture_info {
    auto info = capture_info{.name = base_name(c.from.root.name),
                             .how = c.how,
                             .type = c.type,
                             .place = k_no_local,
                             .contents = k_no_local,
                             .owned = k_no_local,
                             .storage = k_no_local,
                             .root = k_no_local,
                             .outer = std::nullopt};
    if (outer_ != nullptr) {
      info.outer = outer_->local_info_of(c.from.root.symbol);
    }
    info.root =
        new_local(info.name, local_role::binding, c.type, made.span, false);
    if (!bears(c.type)) {
      return info;
    }
    const auto storage = new_storage(info.name, c.type, made.span,
                                     /*capture=*/true);
    const auto identity =
        new_token(storage, c.how != capture::mode::borrow, k_no_param,
                  /*identity=*/true, made.span);
    const auto contents = new_token(storage, mut_bears(c.type), k_no_param,
                                    /*identity=*/false, made.span,
                                    holds_cell(c.type));
    info.storage = storage;
    info.contents = new_local(info.name, local_role::binding, c.type,
                              made.span, false);
    flow(info.contents, value{.loans = {contents}, .sources = {}},
         /*replace=*/true);
    info.place = new_local(info.name, local_role::binding, c.type, made.span,
                           false);
    flow(info.place, value{.loans = {identity, contents}, .sources = {}},
         /*replace=*/true);
    return info;
  }

  /// Makes the captured value `info` a local of the closure's or task's body,
  /// if its type owns storage. A reference or view only points at storage
  /// owned elsewhere, as a parameter of one does.
  auto own_capture(capture_info &info, source_span span) -> void {
    // Not `whole`: the body never drops it, so it is in no exit group, but
    // its storage ends with the body's outermost scope.
    info.owned =
        new_local(info.name, local_role::binding, info.type, span, false);
    cfg_.locals[info.owned].capture = true;
    scopes_.back().owned.push_back(info.owned);
    info.root = info.owned;
  }

  /// The local `symbol` names in this graph, or what the capture it names
  /// was taken from.
  [[nodiscard]] auto local_info_of(symbol_id symbol) const
      -> std::optional<local_info> {
    const auto found = symbols_.find(symbol);
    if (found == symbols_.end()) {
      return std::nullopt;
    }
    switch (found->second.kind) {
    case sym::form::local:
      return cfg_.locals[found->second.local];
    case sym::form::alias:
      if (found->second.alias.kind == resolved_place::root::local) {
        return cfg_.locals[found->second.alias.local];
      }
      return std::nullopt;
    case sym::form::capture:
      return found->second.capture.outer;
    }
    return std::nullopt;
  }

  auto field_path_local(local_id root, std::span<const step_info> steps)
      -> local_id {
    auto parent = root;
    for (const auto &step : steps) {
      const auto key = std::pair{parent, step.name};
      auto it = field_paths_.find(key);
      if (it == field_paths_.end()) {
        const auto path = new_local(
            std::format("{}.{}", cfg_.locals[parent].name, step.name),
            local_role::field_path, step.type, cfg_.locals[root].span,
            /*movable=*/movable(step.type));
        cfg_.locals[path].parent = parent;
        cfg_.locals[parent].children.push_back(path);
        it = field_paths_.emplace(key, path).first;
      }
      parent = it->second;
    }
    return parent;
  }

  // ------------------------------------------------------------------
  //  Places.
  // ------------------------------------------------------------------

  /// Resolves `p`, evaluating its root value (a temporary) and its
  /// subscripts. `held` receives what a temporary root's value carries.
  auto resolve(const place &p, bool hold_root_temporary = true)
      -> resolved_place {
    // `*&v` is `v`: a value passed where a reference was coerced back.
    if (p.root.kind == place_root::origin::temporary &&
        p.root.value != nullptr && p.root.value->kind == node_kind::borrow &&
        !p.path.empty() && p.path.front().kind == projection::step::deref) {
      const auto &lent = static_cast<const borrow &>(*p.root.value);
      // A fresh value that is only lent stays with the statement: what takes
      // the place, such as a match, does not own it.
      auto out = resolve(lent.of);
      if (lent.is_mut) {
        static_cast<void>(check_write(out, static_write::borrow_mut, lent.span,
                                      {}, /*projected_only=*/false));
      }
      out.lent_as = std::format("*(&{}{})", lent.is_mut ? "mut " : "",
                                place_spelling(lent.of));
      out.lent_at = out.steps.size();
      for (std::size_t i = 1; i < p.path.size(); ++i) {
        const auto &step = p.path[i];
        if (step.subscript != nullptr) {
          static_cast<void>(eval(*step.subscript));
        }
        out.steps.push_back(
            step_of(step));
      }
      return out;
    }
    auto out = resolved_place{};
    switch (p.root.kind) {
    case place_root::origin::global:
      out.kind = resolved_place::root::global;
      out.name = static_spelling(p.root.name);
      out.root_type = p.root.type;
      break;
    case place_root::origin::temporary: {
      out.kind = resolved_place::root::local;
      out.root_type = p.root.type;
      out.local = hold_root(*p.root.value, p.path.empty(), hold_root_temporary);
      out.name = cfg_.locals[out.local].name;
      if (cfg_.locals[out.local].role == local_role::temporary &&
          p.root.value->kind == node_kind::call) {
        // `make_guarded().inner`: the call, as the source spells it.
        const auto &called = static_cast<const call &>(*p.root.value);
        out.name = called.args.empty()
                       ? std::format("{}()", method_spelling(called.target))
                       : callee_spelling(called);
      }
      out.projection_temp = projection_temps_.contains(out.local);
      if (out.projection_temp) {
        out.projection_indexes = projection_elements_.contains(out.local);
        // An element is named by what it indexes (`xs`, not `at_ref(…)`).
        const auto &called = static_cast<const call &>(*p.root.value);
        if (!called.args.empty()) {
          out.projection_owner = referent(called.args.front()->type);
        }
        if (auto indexed = indexed_spelling(called);
            indexes(called) && !indexed.empty()) {
          out.name = std::move(indexed);
        }
      }
      break;
    }
    case place_root::origin::local: {
      const auto found = symbols_.find(p.root.symbol);
      if (found == symbols_.end()) {
        // A name this graph does not know: treat it as a local of its own,
        // so the rest of the graph stays sound.
        out.kind = resolved_place::root::local;
        out.root_type = p.root.type;
        out.local = declare(p.root.name, p.root.type, source_span::dummy(),
                            false, node_key::none);
        symbols_.insert_or_assign(p.root.symbol,
                                  sym{.kind = sym::form::local,
                                      .local = out.local,
                                      .alias = {},
                                      .capture = {}});
        out.name = cfg_.locals[out.local].name;
        break;
      }
      const auto &entry = found->second;
      switch (entry.kind) {
      case sym::form::local:
        out.kind = resolved_place::root::local;
        out.local = entry.local;
        out.root_type = cfg_.locals[entry.local].type;
        out.name = cfg_.locals[entry.local].name;
        break;
      case sym::form::alias: {
        const auto writable = entry.alias.alias_writable;
        const auto span = entry.alias.alias_span;
        const auto by_pattern = entry.alias.alias_by_pattern;
        const auto below_ref = entry.alias.alias_below_ref;
        out = entry.alias;
        out.alias_name = base_name(p.root.name);
        out.alias_depth = out.steps.size();
        out.alias_writable = writable;
        out.alias_span = span;
        out.alias_by_pattern = by_pattern;
        out.alias_below_ref = below_ref;
        if (out.alias_holder != k_no_local) {
          emit(use_event{.local = out.alias_holder});
        }
        break;
      }
      case sym::form::capture:
        out.kind = resolved_place::root::capture;
        out.capture = p.root.symbol;
        out.local = entry.capture.root;
        out.root_type = entry.capture.type;
        out.name = entry.capture.name;
        break;
      }
      break;
    }
    }
    for (const auto &step : p.path) {
      if (step.subscript != nullptr) {
        static_cast<void>(eval(*step.subscript));
      }
      out.steps.push_back(
          step_of(step));
    }
    return out;
  }

  /// The local a place is rooted at, found without evaluating it:
  /// `k_no_local` for a temporary, a capture or a global.
  [[nodiscard]] auto local_of(const place &p) const -> local_id {
    if (p.root.kind != place_root::origin::local) {
      return k_no_local;
    }
    const auto found = symbols_.find(p.root.symbol);
    if (found == symbols_.end()) {
      return k_no_local;
    }
    const auto &entry = found->second;
    if (entry.kind == sym::form::local) {
      return entry.local;
    }
    if (entry.kind == sym::form::alias &&
        entry.alias.kind == resolved_place::root::local) {
      return entry.alias.local;
    }
    return k_no_local;
  }

  /// Evaluates a temporary root and holds it in a local. A borrowed value
  /// that is not a place, or one a field is read from, is a temporary of
  /// the innermost statement (`hold_temporary`); a user `index`/`deref`
  /// result is a reference the place reads through. A match's subject has the
  /// match as its owner instead (`hold` is false), unless only a part of a
  /// value that needs a drop is matched (`whole` is false).
  auto hold_root(const expr &root_value, bool whole, bool hold) -> local_id {
    const auto v = eval(root_value);
    if (const auto *called = projection_call(root_value)) {
      const auto temp = new_local(callee_spelling(*called),
                                  local_role::call_temp, root_value.type,
                                  root_value.span, false);
      flow(temp, v, /*replace=*/true);
      if (v.loans.empty() && v.sources.size() == 1) {
        if (const auto inner = referent_contents_.find(v.sources.front());
            inner != referent_contents_.end()) {
          referent_contents_.insert_or_assign(temp, inner->second);
        }
      }
      projection_temps_.insert(temp);
      if (!called->args.empty() &&
          called->args.front()->kind == node_kind::borrow &&
          static_cast<const borrow &>(*called->args.front()).of.root.kind ==
              place_root::origin::global) {
        projection_statics_.insert(temp);
      }
      if (indexes(*called)) {
        projection_elements_.insert(temp);
      }
      return temp;
    }
    if (!hold && (whole || !droppable(root_value.type))) {
      const auto temp = new_temp(local_role::subject_temp);
      cfg_.locals[temp].type = root_value.type;
      cfg_.locals[temp].span = root_value.span;
      flow(temp, v, /*replace=*/true);
      return temp;
    }
    return hold_temporary(root_value, v);
  }

  /// What an index call indexes, as the source spells it; empty when its
  /// receiver is not a place.
  [[nodiscard]] auto indexed_spelling(const call &called) const
      -> std::string {
    if (called.args.empty()) {
      return {};
    }
    const auto &receiver = *called.args.front();
    if (receiver.kind == node_kind::borrow) {
      return place_spelling(static_cast<const borrow &>(receiver).of);
    }
    if (receiver.kind == node_kind::use) {
      // A reference passed as it is (`xs: &list`).
      return place_spelling(static_cast<const use &>(receiver).from);
    }
    return {};
  }

  /// How the source spells `p`, for a diagnostic: `xs`, `self.items`,
  /// `xs[…]`; a call's result as `name(…)`.
  [[nodiscard]] auto place_spelling(const place &p) const -> std::string {
    auto out = std::string{};
    switch (p.root.kind) {
    case place_root::origin::global:
      out = static_spelling(p.root.name);
      break;
    case place_root::origin::local:
      out = base_name(p.root.name);
      break;
    case place_root::origin::temporary:
      if (p.root.value == nullptr) {
        out = "temporary";
      } else if (p.root.value->kind == node_kind::borrow) {
        out = place_spelling(static_cast<const borrow &>(*p.root.value).of);
      } else if (p.root.value->kind == node_kind::call &&
                 makes_view(static_cast<const call &>(*p.root.value))) {
        out = indexed_spelling(static_cast<const call &>(*p.root.value)) +
              "[…]";
      } else if (const auto *called = projection_call(*p.root.value);
                 called != nullptr && indexes(*called) &&
                 !indexed_spelling(*called).empty()) {
        out = indexed_spelling(*called) + "[…]";
      } else if (p.root.value->kind == node_kind::call) {
        out = callee_spelling(static_cast<const call &>(*p.root.value));
      } else {
        out = "temporary";
      }
      break;
    }
    for (const auto &step : p.path) {
      if (step.kind == projection::step::field ||
          step.kind == projection::step::tuple_element) {
        out += '.';
        out += step_of(step).name;
      } else if (step.kind == projection::step::element) {
        out += "[…]";
      }
    }
    return out;
  }

  /// The call a temporary root holds when a place reads through its
  /// result: an `index`/`deref` call's `&T`, followed by a `deref` step.
  [[nodiscard]] auto projection_call(const expr &root_value) const
      -> const call * {
    if (root_value.kind != node_kind::call ||
        kind_of(root_value.type) != type_kind::ref_kind) {
      return nullptr;
    }
    return &static_cast<const call &>(root_value);
  }

  /// How the source spells a method or function: `push` for
  /// `list::push$list_int64_`.
  [[nodiscard]] static auto method_spelling(const callee &target)
      -> std::string {
    const auto *decl =
        target.instance_of != nullptr ? target.instance_of : target.decl;
    auto name = decl != nullptr ? decl->name : target.name;
    if (const auto at = name.rfind("::"); at != std::string::npos) {
      name = name.substr(at + 2);
    }
    return name.substr(0, name.find('$'));
  }

  /// How the source spells the reified static `name`.
  [[nodiscard]] auto static_spelling(const std::string &name) const
      -> std::string {
    for (const auto &[decl, def] : facts_.static_globals()) {
      if (def.name == name && decl != nullptr) {
        return decl->name;
      }
    }
    return name;
  }

  [[nodiscard]] auto callee_spelling(const call &c) const -> std::string {
    if (!c.args.empty() && c.args.front()->kind == node_kind::borrow) {
      const auto &b = static_cast<const borrow &>(*c.args.front());
      if (b.of.root.kind == place_root::origin::local) {
        return base_name(b.of.root.name);
      }
      if (b.of.root.kind == place_root::origin::global) {
        return static_spelling(b.of.root.name);
      }
    }
    if (c.target.kind == callee::form::intrinsic &&
        c.target.name.starts_with("range_view")) {
      // `ys[a..b]` of a view, which is passed by value.
      if (auto indexed = indexed_spelling(c); !indexed.empty()) {
        return indexed;
      }
    }
    return std::format("{}(…)", method_spelling(c.target));
  }

  /// Whether `r` is reached through a reference it dereferences.
  [[nodiscard]] auto reborrows(const resolved_place &r) const -> bool {
    return reference_derefs(r) > 0;
  }

  /// How many references `r` dereferences on the way to its place.
  [[nodiscard]] auto reference_derefs(const resolved_place &r) const
      -> std::size_t {
    auto count = std::size_t{0};
    for (std::size_t i = 0; i < r.steps.size(); ++i) {
      if (r.steps[i].kind == projection::step::deref &&
          kind_of(type_before(r, i)) == type_kind::ref_kind) {
        ++count;
      }
    }
    return count;
  }

  /// Whether `r` is reached through a `&` that the first reference on the way
  /// leads to. A `&` is `copy`, so a borrow through it does not depend on what
  /// holds it; one through a `&mut` lasts only while that `&mut` is not used.
  [[nodiscard]] auto through_inner_shared(const resolved_place &r) const
      -> bool {
    auto first = true;
    for (std::size_t i = 0; i < r.steps.size(); ++i) {
      const auto before = type_before(r, i);
      if (r.steps[i].kind != projection::step::deref ||
          kind_of(before) != type_kind::ref_kind) {
        continue;
      }
      if (!std::exchange(first, false) && is_shared_reference(before)) {
        return true;
      }
    }
    return false;
  }

  /// Whether `c` calls a method of `trait`, one of the standard traits
  /// `bound_table` names. A module's own trait is not one of them, whatever
  /// its name and its methods' names are.
  [[nodiscard]] static auto calls_trait(const call &c,
                                        const ast::trait_decl *trait) -> bool {
    return trait != nullptr && c.target.trait == trait;
  }

  /// Whether `c` is `xs[i]` read through `index` or `index_ref`.
  [[nodiscard]] auto reads_element(const call &c) const -> bool {
    if (facts_.types().is_view(c.type)) {
      return false; // `xs[a..b]` makes a view, which borrows `xs`.
    }
    const auto &bounds = facts_.bounds();
    return calls_trait(c, bounds.index) || calls_trait(c, bounds.index_ref);
  }

  /// Whether `c` calls an `index` impl's `index_at` that may hand out an
  /// element its collection still owns. A `machine` impl reads the element with
  /// a raw read, as `list` does, and an impl behind a bound may be one. `xs[i]`
  /// reads an element that is not `copy` through `at_ref` instead.
  [[nodiscard]] auto duplicates_element(const call &c) const -> bool {
    if (!calls_trait(c, facts_.bounds().index) || !movable(c.type)) {
      return false;
    }
    const auto *decl = signature_decl(c.target);
    return c.target.kind == callee::form::trait_method || decl == nullptr ||
           decl->modifiers.is_machine;
  }

  /// Whether a place reading through `c`'s result reads an element of a
  /// collection, rather than through a handle's `deref`.
  [[nodiscard]] auto indexes(const call &c) const -> bool {
    const auto &bounds = facts_.bounds();
    return !calls_trait(c, bounds.deref) && !calls_trait(c, bounds.deref_mut);
  }

  /// Notes the temporaries that live as long as the names of a `let` whose
  /// value is `value` (ch. 17, Temporaries): what `&make()` borrows, whole or
  /// a part of it, and what an index, a range index or a `*` in the borrowed
  /// place goes through. What another call borrows ends with the statement.
  auto keep_with_let(const expr &value) -> void {
    if (value.kind == node_kind::call) {
      const auto &c = static_cast<const call &>(value);
      if (c.borrows_part && !c.args.empty()) {
        keep_with_let(*c.args.front()); // `&make()[0]`
      }
      return;
    }
    if (value.kind != node_kind::borrow) {
      return;
    }
    const auto &p = static_cast<const borrow &>(value).of;
    if (p.root.kind != place_root::origin::temporary ||
        p.root.value == nullptr) {
      return;
    }
    const auto &held = *p.root.value;
    if (held.kind == node_kind::borrow && !p.path.empty() &&
        p.path.front().kind == projection::step::deref) {
      keep_with_let(held); // `*&v` is `v`.
      return;
    }
    kept_with_let_.insert(&held);
    if (held.kind != node_kind::call) {
      return;
    }
    const auto &c = static_cast<const call &>(held);
    if (!c.args.empty() && (p.root.accessor || c.borrows_part || makes_view(c))) {
      keep_with_let(*c.args.front());
    }
  }

  /// Whether `c` is `xs[a..b]`.
  [[nodiscard]] static auto makes_view(const call &c) -> bool {
    return c.target.kind == callee::form::intrinsic &&
           c.target.name.starts_with("range_view");
  }

  /// Holds the value of `held_expr` in a temporary of the innermost statement
  /// or full expression, or of the block when it is kept with a `let`'s names. One that needs a drop is `whole`, as a binding is, so
  /// each way out of the statement says whether it drops there.
  auto hold_temporary(const expr &held_expr, const value &held) -> local_id {
    const auto owned = droppable(held_expr.type);
    const auto temp =
        new_local("temporary", local_role::temporary, held_expr.type,
                  held_expr.span, owned && movable(held_expr.type));
    flow(temp, held, /*replace=*/true);
    const auto kept = kept_with_let_.contains(&held_expr);
    cfg_.locals[temp].ends_with_block = kept;
    if (kept) {
      scopes_.back().owned.push_back(temp);
    } else {
      if (temporaries_.empty()) {
        temporaries_.emplace_back();
      }
      temporaries_.back().temps.push_back(temp);
    }
    cfg_.locals[temp].drop_reads = drop_reads(held_expr.type);
    if (owned) {
      cfg_.locals[temp].whole = true;
      cfg_.locals[temp].node = held_expr.key;
      cfg_.temporaries.insert(held_expr.key);
      if (held_expr.key == node_key::none ||
          (!kept && temporaries_.back().key == node_key::none)) {
        cfg_.unnamed_temporary = held_expr.span;
      }
      if (cfg_.locals[temp].drop_reads) {
        cfg_.locals[temp].drop_reads = false;
        note_drop_reads(temp, held_expr);
      }
    }
    return temp;
  }

  /// Whether evaluating `later` may leave the expression it is an operand
  /// of, or suspend the task it runs in: what is finished before it then
  /// needs an owner of its own.
  [[nodiscard]] auto leaves(const expr &later) const -> bool {
    return in_task_ ? may_suspend(later) : may_leave(later);
  }

  /// The operands of one call or construction, evaluated in order.
  struct operand_list {
    std::span<const ptr<expr>> all;
    std::vector<local_id> held{};
    std::vector<source_span> spans{};
    /// How many operands there are up to the last that `leaves`, once asked.
    std::optional<std::size_t> until_last_leaves{};
  };

  /// Notes that operand `index` of `list` was evaluated to `v`. One that
  /// needs a drop waits in a temporary when a later one may leave.
  auto operand_done(operand_list &list, std::size_t index, const value &v)
      -> void {
    const auto &done = *list.all[index];
    if (!droppable(done.type)) {
      return;
    }
    if (!list.until_last_leaves.has_value()) {
      auto until = list.all.size();
      while (until > index + 1 && !leaves(*list.all[until - 1])) {
        --until;
      }
      list.until_last_leaves = until;
    }
    if (index + 1 >= *list.until_last_leaves) {
      return;
    }
    list.held.push_back(hold_temporary(done, v));
    list.spans.push_back(done.span);
  }

  /// The call or construction takes the operands that waited for it.
  auto take_operands(const operand_list &list) -> void {
    for (std::size_t i = 0; i < list.held.size(); ++i) {
      access(list.held[i], access_kind::move, list.spans[i]);
    }
  }

  auto open_temporaries(node_key key) -> void {
    temporaries_.push_back(temporary_frame{.key = key, .temps = {}});
  }

  auto close_temporaries(const value &produced = {}) -> value {
    auto result = produced;
    if (!temporaries_.back().temps.empty() && !produced.empty()) {
      const auto hold = new_temp(local_role::join_temp);
      flow(hold, produced, /*replace=*/true);
      result = value::from_holder(hold);
    }
    const auto &made = temporaries_.back().temps;
    if (auto owned = whole_only({made.rbegin(), made.rend()}); !owned.empty()) {
      emit(scope_exit_event{.key = temporaries_.back().key,
                            .groups = {std::move(owned)},
                            .temporaries = true});
    }
    for (const auto temp : std::views::reverse(temporaries_.back().temps)) {
      access(temp, access_kind::storage_dead, cfg_.locals[temp].span);
    }
    temporaries_.pop_back();
    return result;
  }

  auto eval_full(const expr &e) -> value {
    open_temporaries(e.key);
    return close_temporaries(eval(e));
  }

  /// The field-path prefix of `r`'s steps: those before any `deref`,
  /// element or variant payload.
  [[nodiscard]] static auto field_prefix(const resolved_place &r)
      -> std::size_t {
    auto count = std::size_t{0};
    for (const auto &step : r.steps) {
      if (step.kind != projection::step::field &&
          step.kind != projection::step::tuple_element) {
        break;
      }
      ++count;
    }
    return count;
  }

  /// The local an access to `r` touches: its deepest field path.
  auto target_of(const resolved_place &r) -> local_id {
    const auto prefix = field_prefix(r);
    if (prefix == 0) {
      return r.local;
    }
    return field_path_local(
        r.local, std::span<const step_info>(r.steps.data(), prefix));
  }

  /// The loans of names patterns bind that an access to `r` does not touch:
  /// the names `r` is reached through, and the names of other parts.
  [[nodiscard]] auto loans_apart(const resolved_place &r) const
      -> std::vector<loan_id> {
    auto out = r.alias_loans;
    const auto named = named_parts_.find(r.local);
    if (named == named_parts_.end()) {
      return out;
    }
    for (const auto &part : named->second) {
      if (are_apart(part.steps, r.steps)) {
        out.push_back(part.loan);
      }
    }
    return out;
  }

  /// Whether `r` is reached through a reference or a view, so that it is not
  /// a part of the variable it starts at.
  [[nodiscard]] auto is_beyond(const resolved_place &r) const -> bool {
    for (std::size_t i = 0; i < r.steps.size(); ++i) {
      if (!owns_storage(type_before(r, i))) {
        return true;
      }
    }
    return false;
  }

  /// A shared loan of `r` for a name a pattern binds, or for a match whose
  /// guard is running, and the local that holds it.
  auto lend_part(const resolved_place &r, std::string name, type_id type,
                 loan_origin origin, local_role role, source_span span)
      -> std::pair<loan_id, local_id> {
    const auto loan = new_loan(target_of(r), false, origin, span);
    cfg_.loans[loan].beyond = is_beyond(r);
    named_parts_[r.local].push_back({.loan = loan, .steps = r.steps});
    const auto holder = new_local(std::move(name), role, type, span, false);
    flow(holder, value{.loans = {loan}, .sources = {}}, /*replace=*/true);
    return {loan, holder};
  }

  /// Accesses the local place `r`. A part reached through fields alone is
  /// its own `field_path` local; any other part is a projected access to
  /// the deepest one. The root stays live, since it holds the borrows.
  auto access_place(const resolved_place &r, access_kind kind,
                    source_span span, node_key node = node_key::none,
                    loan_id exempt = k_no_loan,
                    const semantic::generic_lambda_copy *generic_copy =
                        nullptr) -> local_id {
    const auto target = target_of(r);
    const auto projected = field_prefix(r) < r.steps.size();
    emit(access_event{.local = target,
                      .kind = kind,
                      .span = span,
                      .exempt = exempt,
                      .apart = loans_apart(r),
                      .projected = projected,
                      .node = node,
                      .generic_copy = generic_copy,
                      .invariant_of =
                          std::exchange(checked_invariant_, std::nullopt)});
    if (target != r.local) {
      emit(use_event{.local = r.local});
    }
    return target;
  }

  [[nodiscard]] auto spell(const resolved_place &r, std::size_t count) const
      -> std::string {
    auto out = std::string{};
    auto from = std::size_t{0};
    if (!r.alias_name.empty() && count >= r.alias_depth) {
      out = r.alias_name;
      from = r.alias_depth;
    } else {
      out = r.name;
    }
    for (auto i = from; i < count && i < r.steps.size(); ++i) {
      const auto &step = r.steps[i];
      switch (step.kind) {
      case projection::step::field:
      case projection::step::tuple_element:
        out += '.';
        out += step.name;
        break;
      case projection::step::element:
        out += "[…]";
        break;
      case projection::step::deref: {
        const auto next = i + 1 < count && i + 1 < r.steps.size()
                              ? std::optional(r.steps[i + 1].kind)
                              : std::nullopt;
        if (!next.has_value() || *next == projection::step::deref ||
            *next == projection::step::element) {
          // `xs[0]` reads through `*at_ref(xs, 0)`, which the source does
          // not spell; `*h` through `deref` it does.
          if (!(r.projection_temp && i == 0 && r.projection_indexes)) {
            out.insert(0, "*");
          }
        }
        break;
      }
      case projection::step::variant_payload:
        break;
      }
    }
    return out;
  }

  [[nodiscard]] auto type_before(const resolved_place &r, std::size_t i) const
      -> type_id {
    return i == 0 ? r.root_type : r.steps[i - 1].type;
  }

  /// `taken`, what a move of `r` empties, has a type that hides that it
  /// copies, so it was not declared as one that can move. A temporary is used
  /// once, whatever its type.
  auto track_moves(const resolved_place &r, local_id taken) -> void {
    if (cfg_.locals[r.local].role == local_role::binding) {
      auto &info = cfg_.locals[taken];
      info.hides_copy = info.hides_copy || !info.movable;
      info.movable = true;
    }
  }

  /// Why the part of `r` that its steps reach cannot be moved out, if it
  /// cannot (ch. 14, Moving out of places).
  [[nodiscard]] auto move_blocker(const resolved_place &r,
                                  source_span span) const
      -> std::optional<invalid_move_event> {
    const auto whole = spell(r, r.steps.size());
    // A raw read (`p[i]`, `*p`) is a bitwise copy whose ownership is the
    // `machine` code's to track, however `p` was reached (ch. 38, Raw
    // memory and ownership).
    for (auto i = r.lent_at; i < r.steps.size(); ++i) {
      if ((r.steps[i].kind == projection::step::deref ||
           r.steps[i].kind == projection::step::element) &&
          kind_of(type_before(r, i)) == type_kind::ptr_kind) {
        return std::nullopt;
      }
    }
    for (std::size_t i = 0; i < r.steps.size(); ++i) {
      const auto &step = r.steps[i];
      if (step.kind == projection::step::field ||
          step.kind == projection::step::tuple_element ||
          step.kind == projection::step::variant_payload) {
        continue;
      }
      if (step.kind == projection::step::deref && i == 0 && r.projection_temp) {
        if (r.projection_indexes) {
          return invalid_move_event{.span = span,
                                    .reason = move_block::element,
                                    .place = whole,
                                    .owner = r.name};
        }
        return invalid_move_event{.span = span,
                                  .reason = move_block::through_deref,
                                  .place = whole,
                                  .owner = facts_.types().display(
                                      known(r.projection_owner)
                                          ? r.projection_owner
                                          : referent(r.root_type))};
      }
      if (step.kind == projection::step::element) {
        return invalid_move_event{.span = span,
                                  .reason = move_block::element,
                                  .place = whole,
                                  .owner = spell(r, i)};
      }
      // A `deref` of a reference: reached through it, the value belongs to
      // whoever lent it. A part reached through it (`self.f`, `r.f`) is a
      // part of a borrowed value.
      const auto next = i + 1 < r.steps.size()
                            ? std::optional(r.steps[i + 1].kind)
                            : std::nullopt;
      if (next.has_value() && *next != projection::step::deref &&
          *next != projection::step::element) {
        return invalid_move_event{.span = span,
                                  .reason = move_block::borrowed,
                                  .place = whole,
                                  .owner = spell(r, i)};
      }
      return invalid_move_event{.span = span,
                                .reason = move_block::deref,
                                .place = whole,
                                .owner = spell(r, i)};
    }
    // The place is one a move may leave from, but the name was given to it
    // through a reference (`let (a, _) = &o`), so it only borrows it.
    if (!r.alias_name.empty() && !r.alias_taken_later) {
      return invalid_move_event{.span = span,
                                .reason = move_block::pattern_name,
                                .place = whole,
                                .owner = r.alias_name};
    }
    // `*(&mut s)`: the owner of `s` may give it away, and a borrow may not.
    if (!r.lent_as.empty()) {
      return invalid_move_event{.span = span,
                                .reason = move_block::deref,
                                .place = r.lent_as,
                                .owner = "<borrow>"};
    }
    if (r.kind == resolved_place::root::local && !r.steps.empty()) {
      const auto &root = cfg_.locals[r.local];
      const auto temporary = root.role != local_role::binding;
      if (!temporary && !root.owns) {
        return invalid_move_event{.span = span,
                                  .reason = move_block::borrowed,
                                  .place = whole,
                                  .owner = root.name};
      }
    }
    auto type = r.root_type;
    for (std::size_t i = 0; i < r.steps.size(); ++i) {
      if (has_own_drop(type)) {
        return invalid_move_event{.span = span,
                                  .reason = move_block::own_drop,
                                  .place = spell(r, i + 1),
                                  .owner = facts_.types().display(type)};
      }
      type = r.steps[i].type;
    }
    return std::nullopt;
  }

  /// Reads or moves the place `p` by value. A move of a part that may not
  /// move is reported and read instead.
  auto use_place(const place &p, bool moving, source_span span,
                 node_key node, bool hides_copy) -> value {
    auto r = resolve(p);
    moving = hides_copy || (moving && movable(r.type()));
    if (r.kind == resolved_place::root::global) {
      if (moving && !r.steps.empty() && report_captures_) {
        emit(static_write_event{.span = span,
                                .kind = static_write::move,
                                .name = r.name,
                                .method = {}});
      }
      return {};
    }
    if (r.kind == resolved_place::root::capture) {
      if (moving && report_captures_) {
        emit(invalid_move_event{.span = span,
                                .reason = move_block::captured,
                                .place = spell(r, r.steps.size()),
                                .owner = r.name});
      }
      access_place(r, access_kind::read, span);
      return captured_value(r, /*borrowed=*/false);
    }
    if (moving && r.projection_temp && projection_statics_.contains(r.local)) {
      if (report_captures_) {
        emit(static_write_event{.span = span,
                                .kind = static_write::move,
                                .name = r.name,
                                .method = {}});
      }
      return {};
    }
    if (moving && r.alias_taken_later) {
      emit(guard_move(r, span));
      moving = false;
    }
    if (moving && (r.is_part() || !r.alias_name.empty())) {
      if (auto blocked = move_blocker(r, span)) {
        emit(std::move(*blocked));
        moving = false;
      } else if (field_prefix(r) < r.steps.size()) {
        // Out of a variant payload or through a raw pointer: a move of
        // part of the local that is not tracked by path.
        access_place(r, access_kind::read, span);
        if (!bears(r.type())) {
          return {};
        }
        // As for a read below: a part behind a parameter's reference is
        // not that reference.
        return value{.loans = {},
                     .sources = {r.local},
                     .strip = derefs_root(r) ? storage_of(r.local) : k_no_local,
                     .own = k_no_loan,
                     .inside_strip = derefs_root(r) ? storage_of(r.local)
                                                    : k_no_local};
      }
    }
    const auto accessed = access_place(
        r, moving ? access_kind::move : access_kind::read, span, node);
    if (moving && hides_copy) {
      track_moves(r, accessed);
    }
    if (!bears(r.type())) {
      return {};
    }
    // A part read from behind a parameter's reference is stored where the
    // reference points, so it is not that reference.
    // Nor does what such a part points at: a value never points at the
    // place that holds it.
    // What a call's reference result points at holds only what the
    // arguments that reach it hold, not the borrows the reference is.
    const auto inner = referent_contents_.find(r.local);
    if (inner != referent_contents_.end() && derefs_root(r)) {
      return value::from_holder(inner->second);
    }
    return value{.loans = {},
                 .sources = {r.local},
                 .strip = derefs_root(r) ? storage_of(r.local) : k_no_local,
                 .own = k_no_loan,
                 .inside_strip = r.steps.empty() || derefs_root(r)
                                     ? storage_of(r.local)
                                     : k_no_local,
                 .inside_from = inner != referent_contents_.end() &&
                                        r.steps.empty()
                                    ? inner->second
                                    : k_no_local};
  }

  [[nodiscard]] auto guard_move(const resolved_place &r, source_span span) const
      -> invalid_move_event {
    return {.span = span,
            .reason = move_block::guard,
            .place = spell(r, r.steps.size()),
            .owner = r.alias_name};
  }

  /// The `parameter_storage` of a parameter or owned capture's local.
  [[nodiscard]] auto storage_of(local_id local) const -> local_id {
    const auto found = storage_of_.find(local);
    return found != storage_of_.end() ? found->second : k_no_local;
  }

  /// Whether `r`'s first step dereferences its root's own reference.
  [[nodiscard]] auto derefs_root(const resolved_place &r) const -> bool {
    return !r.steps.empty() && r.steps.front().kind == projection::step::deref &&
           kind_of(r.root_type) == type_kind::ref_kind;
  }

  /// What a capture's place carries in a lambda or task body: borrowed,
  /// its token and what it holds; read, what it holds.
  [[nodiscard]] auto captured_value(const resolved_place &r,
                                    bool borrowed) const -> value {
    const auto found = symbols_.find(r.capture);
    if (found == symbols_.end() || !bears(r.type())) {
      return {};
    }
    const auto &info = found->second.capture;
    const auto holder = borrowed ? info.place : info.contents;
    if (holder == k_no_local) {
      return {};
    }
    return value{.loans = {}, .sources = {holder}};
  }

  // ------------------------------------------------------------------
  //  Writes the rules forbid.
  // ------------------------------------------------------------------

  [[nodiscard]] auto indirect(type_id type) const -> bool {
    const auto kind = kind_of(type);
    return kind == type_kind::ref_kind || kind == type_kind::ptr_kind ||
           (known(type) && facts_.types().is_view(type));
  }

  /// Whether changing `r` changes what its root holds behind a reference,
  /// pointer or view rather than the root itself. `through_place` counts
  /// the place's own type too: a method receiver is reached through it.
  [[nodiscard]] auto through_indirection(const resolved_place &r,
                                         bool through_place) const -> bool {
    // `&mut r` with no steps lends the reference `r` holds, not what it
    // points at.
    if ((through_place || !r.steps.empty()) && indirect(r.root_type)) {
      return true;
    }
    for (std::size_t i = 0; i < r.steps.size(); ++i) {
      if (r.steps[i].kind == projection::step::deref ||
          ((through_place || i + 1 < r.steps.size()) &&
           indirect(r.steps[i].type))) {
        return true;
      }
    }
    return false;
  }

  /// The read-only indirection a change of `r` would write through, if
  /// any: a `&T`, a `*T`, or a shared view.
  [[nodiscard]] auto shared_indirection(const resolved_place &r,
                                        bool through_place) const
      -> std::optional<type_id> {
    auto shared = std::optional<type_id>{};
    const auto cross = [&](type_id type) -> void {
      if (!known(type)) {
        return;
      }
      const auto &entry = facts_.types().entry(type);
      if (entry.kind == type_kind::ptr_kind) {
        // What a raw pointer points at is storage of its own, so its type
        // alone says whether it may be written.
        shared = entry.is_mut ? std::nullopt : std::optional<type_id>{type};
      } else if (entry.kind == type_kind::ref_kind) {
        if (!entry.is_mut && !shared.has_value()) {
          shared = type;
        }
      } else if (facts_.types().is_view(type) &&
                 !facts_.types().is_mut_view(type) && !shared.has_value()) {
        shared = type;
      }
    };
    if (through_place || !r.steps.empty()) {
      cross(r.root_type);
    }
    for (std::size_t i = 0; i < r.steps.size(); ++i) {
      if (through_place || i + 1 < r.steps.size()) {
        cross(r.steps[i].type);
      }
    }
    return shared;
  }

  /// How the source spells the place a write changes: a method receiver
  /// without the `*` its autoref inserted (`v.push(1)`), and an element an
  /// `index_set` call stores into as `v[…]`.
  [[nodiscard]] auto written_spelling(const resolved_place &r,
                                      static_write kind) const
      -> std::string {
    auto count = r.steps.size();
    if (kind == static_write::receiver || storing_) {
      while (count > 0 && r.steps[count - 1].kind == projection::step::deref) {
        --count;
      }
    }
    auto out = spell(r, count);
    if (storing_) {
      out += "[…]";
    }
    return out;
  }

  /// Whether the source has no name for what `r` starts at, such as an
  /// `if` or a call's result: `*(if c: p else: q)`, `get(p)[0] += 1`.
  [[nodiscard]] auto is_unnamed(const resolved_place &r) const -> bool {
    return r.kind == resolved_place::root::local &&
           (r.name == "<compound place>" ||
            (cfg_.locals[r.local].role == local_role::temporary &&
             r.name == cfg_.locals[r.local].name));
  }

  /// Rejects `kind` on `r` when it changes something behind a read-only
  /// reference, raw pointer or view. Whether it did.
  auto reject_shared_write(const resolved_place &r, static_write kind,
                           source_span span, std::string_view method) -> bool {
    const auto shared =
        shared_indirection(r, /*through_place=*/kind == static_write::receiver);
    if (!shared.has_value()) {
      return false;
    }
    emit(shared_write_event{
        .span = span,
        .kind = kind,
        .place = is_unnamed(r) ? std::string{} : written_spelling(r, kind),
        .method = std::string(method),
        .through = facts_.types().display(*shared),
        .raw_pointer = kind_of(*shared) == type_kind::ptr_kind});
    return true;
  }

  /// Rejects `kind` on `r`, rooted at `info`, when it changes something
  /// behind a read-only reference, or `info` itself when it is a `let`.
  auto reject_place_write(const local_info &info, const resolved_place &r,
                          static_write kind, source_span span,
                          std::string_view method = {}) -> void {
    if (!report_captures_) {
      return;
    }
    if (reject_shared_write(r, kind, span, method)) {
      return;
    }
    // The checker rejects an assignment to a binding that cannot change,
    // except to a name whose part may not have had a type yet.
    if ((kind == static_write::assign && !info.copied_part) ||
        !info.immutable ||
        through_indirection(r, kind == static_write::receiver)) {
      return;
    }
    emit(let_write_event{.span = span,
                         .kind = kind,
                         .name = info.name,
                         .method = std::string(method),
                         .declared = info.span,
                         .by_pattern = info.by_pattern,
                         .copied_part = info.copied_part,
                         .below_ref = false,
                         .in_guard = false});
  }

  auto reject_alias_write(const resolved_place &r, static_write kind,
                          source_span span, std::string_view method) -> void {
    if (!report_captures_) {
      return;
    }
    if (reject_shared_write(r, kind, span, method)) {
      return;
    }
    emit(let_write_event{.span = span,
                         .kind = kind,
                         .name = r.alias_name,
                         .method = std::string(method),
                         .declared = r.alias_span,
                         .by_pattern = r.alias_by_pattern,
                         .copied_part = false,
                         .below_ref = r.alias_below_ref,
                         .in_guard = r.alias_in_guard});
  }

  /// The checks a write, `&mut` or `mut self` call on `r` gets before it
  /// is recorded: a `static`, a capture a task only borrows, a capture's
  /// own rules, and the place's. False when the write has no local.
  auto check_write(const resolved_place &r, static_write kind,
                   source_span span, std::string_view method,
                   bool projected_only) -> bool {
    switch (r.kind) {
    case resolved_place::root::global:
      if (report_captures_) {
        emit(static_write_event{.span = span,
                                .kind = kind,
                                .name = r.name,
                                .method = std::string(method)});
      }
      return false;
    case resolved_place::root::capture: {
      const auto &entry = symbols_.at(r.capture).capture;
      if (task_block_ && entry.how != capture::mode::move) {
        if (report_captures_) {
          emit(task_capture_write_event{.span = span,
                                        .kind = kind,
                                        .name = entry.name,
                                        .method = std::string(method)});
        }
        return false;
      }
      if (entry.outer.has_value() && (!projected_only || !r.steps.empty() ||
                                      entry.outer->copied_part)) {
        reject_place_write(*entry.outer, r, kind, span, method);
      } else if (!entry.outer.has_value() && report_captures_) {
        static_cast<void>(reject_shared_write(r, kind, span, method));
      }
      return false;
    }
    case resolved_place::root::local:
      if (!r.alias_name.empty() && !r.alias_writable &&
          kind != static_write::assign) {
        // Through a name a pattern binds that may not change: the part of
        // the subject it names (ch. 3).
        reject_alias_write(r, kind, span, method);
        return true;
      }
      if (!projected_only || !r.steps.empty() ||
          cfg_.locals[r.local].copied_part) {
        reject_place_write(cfg_.locals[r.local], r, kind, span, method);
      }
      return true;
    }
    return false;
  }

  // ------------------------------------------------------------------
  //  Expressions.
  // ------------------------------------------------------------------

  auto eval_opt(const expr *e) -> value {
    return e != nullptr ? eval(*e) : value{};
  }

  /// The value of an expression whose parts were stashed in `temp`.
  auto compound_result(const expr &e, local_id temp) -> value {
    emit(use_event{.local = temp});
    return bears(e.type) ? value::from_holder(temp) : value{};
  }

  auto eval(const expr &e) -> value {
    auto result = eval_parts(e);
    if (!bears(e.type)) {
      return {};
    }
    result.read_only = result.read_only || !mut_bears(e.type);
    return result;
  }

  auto eval_parts(const expr &e) -> value {
    switch (e.kind) {
    case node_kind::literal:
    case node_kind::function_ref:
      return {};
    case node_kind::use: {
      const auto &u = static_cast<const use &>(e);
      if (u.from.root.kind == place_root::origin::temporary &&
          u.from.path.empty() && u.from.root.value != nullptr) {
        return eval(*u.from.root.value); // The value itself, held nowhere.
      }
      return use_place(u.from, u.how == use::mode::move, e.span, e.key,
                       e.hides_copy());
    }
    case node_kind::borrow:
      return eval_borrow(static_cast<const borrow &>(e), loan_origin::borrow);
    case node_kind::call:
      return eval_call(static_cast<const call &>(e));
    case node_kind::primitive: {
      const auto &prim = static_cast<const primitive &>(e);
      const auto temp = new_temp(local_role::call_temp);
      const auto short_circuits =
          prim.binary == ast::binary_op::logical_and ||
          prim.binary == ast::binary_op::logical_or;
      for (std::size_t i = 0; i < prim.operands.size(); ++i) {
        if (short_circuits && i == 1) {
          // The right side runs only sometimes, so what it moves is moved on
          // one path.
          const auto right = new_block();
          const auto done = new_block();
          fork(right, done);
          current_ = right;
          stash(temp, eval_full(*prim.operands[i]));
          goto_block(done);
          current_ = done;
        } else {
          stash(temp, eval(*prim.operands[i]));
        }
      }
      return compound_result(e, temp);
    }
    case node_kind::cast:
      return eval_opt(static_cast<const cast &>(e).operand.get());
    case node_kind::tuple_init:
    case node_kind::array_init:
    case node_kind::struct_init: {
      const auto &agg = static_cast<const aggregate_init &>(e);
      const auto temp = new_temp(local_role::call_temp);
      auto operands = operand_list{.all = agg.elements};
      for (std::size_t i = 0; i < agg.elements.size(); ++i) {
        const auto &element = agg.elements[i];
        if (((agg.repeat.has_value() && *agg.repeat != 1) ||
             agg.count != nullptr) &&
            moves(*element)) {
          emit(invalid_move_event{
              .span = element->span,
              .reason = move_block::fill,
              .place = {},
              .owner = facts_.types().display(
                  element->hides_copy() ? element->opaque : element->type)});
        }
        const auto part = eval(*element);
        operand_done(operands, i, part);
        stash(temp, part);
      }
      take_operands(operands);
      return compound_result(e, temp);
    }
    case node_kind::variant_init: {
      const auto &v = static_cast<const variant_init &>(e);
      const auto temp = new_temp(local_role::call_temp);
      auto operands = operand_list{.all = v.payload};
      for (std::size_t i = 0; i < v.payload.size(); ++i) {
        const auto part = eval(*v.payload[i]);
        operand_done(operands, i, part);
        stash(temp, part);
      }
      take_operands(operands);
      return compound_result(e, temp);
    }
    case node_kind::lambda:
      return eval_lambda(static_cast<const lambda &>(e), nullptr);
    case node_kind::block: {
      const auto &b = static_cast<const block &>(e);
      push_scope(b.key);
      auto tail = eval_block(b);
      const auto join = new_temp(local_role::join_temp);
      flow(join, tail, /*replace=*/true);
      pop_scope();
      if (in_task_ && b.key != node_key::none && is_crew_block(b)) {
        // A task waits for the crew's tasks after its body, and may be
        // cancelled while it does; lowering keys that check by the block.
        cancel_point(b.key);
      }
      return value::from_holder(join);
    }
    case node_kind::if_expr:
      return eval_if(static_cast<const if_expr &>(e));
    case node_kind::match_expr:
      return eval_match(static_cast<const match_expr &>(e));
    case node_kind::await_expr: {
      const auto &a = static_cast<const await_expr &>(e);
      auto result = eval_opt(a.task.get());
      if (in_task_ && e.key != node_key::none) {
        // Dropping the task while it waits here resumes it only to return.
        cancel_point(e.key);
      }
      return result;
    }
    case node_kind::host_call: {
      const auto &h = static_cast<const host_call &>(e);
      const auto temp = new_temp(local_role::call_temp);
      for (const auto &arg : h.args) {
        stash(temp, eval(*arg));
      }
      return compound_result(e, temp);
    }
    default:
      return {};
    }
  }

  /// A borrow of a place, or of a value that is not one, which is then a
  /// temporary of its statement.
  auto eval_borrow(const borrow &b, loan_origin origin,
                   std::string_view method = {}, loan_id exempt = k_no_loan,
                   bool reserve = false, bool assigns = false) -> value {
    if (facts_.types().is_view(referent(b.type)) && origin == loan_origin::borrow) {
      origin = loan_origin::view;
    }
    // `&mut xs[a..b]` is the view the range call makes: the reference
    // carries the view's borrow of `xs`, and lives as long as it does.
    if (b.of.root.kind == place_root::origin::temporary && b.of.path.empty() &&
        b.of.root.value != nullptr &&
        b.of.root.value->kind == node_kind::call &&
        facts_.types().is_view(b.of.root.value->type)) {
      return eval(*b.of.root.value);
    }
    auto r = resolve(b.of);
    const auto is_mut = b.is_mut && !reserve;
    if (b.is_mut) {
      // `xs[i] = v` through `index_set` is an assignment to `xs[i]`.
      const auto storing = std::exchange(storing_, assigns);
      const auto kind = assigns ? static_write::assign
                        : origin == loan_origin::receiver
                            ? static_write::receiver
                            : static_write::borrow_mut;
      const auto checked_write =
          check_write(r, kind, b.span, assigns ? std::string_view{} : method,
                      /*projected_only=*/false);
      storing_ = storing;
      if (!checked_write && r.kind != resolved_place::root::capture) {
        return {};
      }
    } else if (r.kind != resolved_place::root::local &&
               r.kind != resolved_place::root::capture) {
      return {};
    }
    // A capture is borrowed as the local that stands for it, with what the
    // capture holds.
    auto captured = value{};
    if (r.kind == resolved_place::root::capture) {
      captured = captured_value(r, /*borrowed=*/true);
      r.kind = resolved_place::root::local;
    }
    if (b.for_invariant) {
      checked_invariant_ = r.type();
    }
    // `xs[0]` reads `xs`, though the index call borrows it to do so.
    const auto target = access_place(
        r,
        is_mut                       ? access_kind::borrow_mut
        : std::exchange(index_read_, false) ? access_kind::read
                                     : access_kind::borrow_shared,
        b.span, node_key::none, exempt);
    auto result = value{};
    result.read_only = !b.is_mut;
    const auto loan = new_loan(target, is_mut, origin, b.span);
    cfg_.loans[loan].beyond = is_beyond(r);
    cfg_.loans[loan].reserved_mut = reserve;
    const auto through = reference_derefs(r);
    // Through a second reference (`&self.src[i]` with `src: &list[T]`), the
    // place is one the root's referent points at, not part of the referent.
    cfg_.loans[loan].deep = through_inner_shared(r);
    result.loans.push_back(loan);
    result.own = loan;
    if (is_mut) {
      open_guards(b, r, loan);
    }
    // A borrow of a place reached through a reference (`&(*h.deref()).x`)
    // also carries what that reference borrows.
    if (!captured.empty()) {
      std::ranges::copy(captured.loans, std::back_inserter(result.loans));
      std::ranges::copy(captured.sources, std::back_inserter(result.sources));
    } else if (bears(r.type()) || through > 0) {
      result.sources.push_back(r.local);
    }
    if (derefs_root(r)) {
      result.inside_strip = storage_of(r.local);
      if (through > 1) {
        result.strip = result.inside_strip;
      }
      if (const auto inner = referent_contents_.find(r.local);
          inner != referent_contents_.end() && through == 1) {
        result.inside_from = inner->second;
      }
    }
    return result;
  }

  // ------------------------------------------------------------------
  //  Where borrows end.
  // ------------------------------------------------------------------

  /// Records that `loan` borrows the place `r` for `guard`, and returns the
  /// guard's number in this graph. `below` is how many steps of `r` are below
  /// the guarded object.
  auto add_guard(const borrow_guard &guard, resolved_place r,
                 std::size_t below, loan_id loan, std::uint32_t scope)
      -> std::uint32_t {
    r.steps.resize(r.steps.size() - below);
    using naming = borrow_guard::naming;
    cfg_.guards.push_back(semantic::ownership::guarded_loan{
        .loan = loan,
        .object = target_of(r),
        .id = guard.id,
        .scope = scope,
        .by_address = guard.by != naming::place,
        .made_before_scope = guard.by == naming::binding});
    return static_cast<std::uint32_t>(cfg_.guards.size() - 1);
  }

  /// The block a guard's own name for its object belongs to.
  [[nodiscard]] auto scope_of_place(const place &p) const -> std::uint32_t {
    const auto found = declared_in_.find(p.root.symbol);
    return found != declared_in_.end() ? found->second
                                       : semantic::ownership::k_no_scope;
  }

  /// The guards of `b`, whose place is `r`, start to wait for `loan`.
  auto open_guards(const borrow &b, const resolved_place &r, loan_id loan)
      -> void {
    if (context_.ends == nullptr) {
      return;
    }
    for (const auto &guard : b.guards) {
      auto scope = semantic::ownership::k_no_scope;
      if (guard->by == borrow_guard::naming::place) {
        scope = scope_of_place(b.of);
      } else {
        scope = pointer_scope(*guard);
      }
      const auto below = b.of.path.size() - guard->steps;
      const auto added = add_guard(*guard, r, below, loan, scope);
      if (below == 0) {
        whole_guards_[&b].push_back(added);
      } else {
        emit(guard_event{.guard = added, .if_kept = false});
      }
    }
  }

  /// The block that declares the pointer of `guard`: the nearest one that can
  /// take it, ahead of the statement being read.
  auto pointer_scope(const borrow_guard &guard) -> std::uint32_t {
    const auto home =
        std::ranges::find_if(open_blocks_ | std::views::reverse,
                             [](const open_block &at) { return !at.fixed && !at.exit; });
    context_.ends->holders.insert_or_assign(
        guard.id,
        check_points::point{.in = home->at,
                            .at = home->current,
                            .form = check_points::point::where::before});
    return scope_of_block(*home->at);
  }

  [[nodiscard]] auto scope_of_block(const block &b) -> std::uint32_t {
    const auto [at, added] = block_scopes_.try_emplace(
        &b, static_cast<std::uint32_t>(cfg_.scopes.size()));
    if (added) {
      cfg_.scopes.push_back(open_blocks_.empty()
                                ? semantic::ownership::k_no_scope
                                : block_scopes_.at(open_blocks_.back().at));
    }
    return at->second;
  }

  auto check_point(const stmt *at, check_points::point::where form,
                   bool block_value = false) -> void {
    if (context_.ends == nullptr || open_blocks_.back().fixed) {
      return;
    }
    auto &points = context_.ends->points;
    const auto &in = *open_blocks_.back().at;
    emit(semantic::ownership::check_point_event{
        .point = static_cast<std::uint32_t>(points.size()),
        .scope = scope_of_block(in),
        .block_value = block_value});
    points.push_back(check_points::point{.in = &in, .at = at, .form = form});
  }

  /// `b` is an arm lowering knows by its shape: `?`'s and `or else`'s two,
  /// and the one a loop leaves by.
  [[nodiscard]] static auto is_fixed_arm(const match_expr &m, std::size_t arm)
      -> bool {
    switch (m.form) {
    case match_form::try_operator:
    case match_form::or_else:
      return true;
    case match_form::while_let:
    case match_form::for_next:
    case match_form::for_option:
      return arm > 0;
    default:
      return false;
    }
  }

  // ------------------------------------------------------------------
  //  Calls.
  // ------------------------------------------------------------------

  [[nodiscard]] auto signature_decl(const callee &target) const
      -> const ast::func_decl * {
    return target.instance_of != nullptr ? target.instance_of : target.decl;
  }

  /// One parameter as a summary sees it: a reference, with the type it
  /// points at, or a value of `type`.
  struct param_shape {
    type_id type = k_unknown_type;
    bool by_reference = false;
    bool mut_reference = false;
  };

  [[nodiscard]] auto shape_of(type_id type) const -> param_shape {
    if (kind_of(type) == type_kind::ref_kind) {
      const auto &e = facts_.types().entry(type);
      return param_shape{
          .type = e.result, .by_reference = true, .mut_reference = e.is_mut};
    }
    return param_shape{.type = type, .by_reference = false,
                       .mut_reference = false};
  }

  /// The parameters and result of `fn_type`, receiver first.
  [[nodiscard]] auto fn_shapes(type_id fn_type) const
      -> std::optional<std::pair<std::vector<param_shape>, type_id>> {
    if (kind_of(fn_type) == type_kind::ref_kind) {
      fn_type = facts_.types().entry(fn_type).result;
    }
    if (kind_of(fn_type) != type_kind::fn_kind) {
      return std::nullopt;
    }
    const auto &e = facts_.types().entry(fn_type);
    auto shapes = std::vector<param_shape>{};
    for (const auto arg : e.args) {
      shapes.push_back(shape_of(arg));
    }
    return std::pair{std::move(shapes), e.result};
  }

  /// The parameters and result `target`'s declaration states, in its own
  /// type parameters, receiver first.
  [[nodiscard]] auto declared_shapes(const callee &target) const
      -> std::optional<std::pair<std::vector<param_shape>, type_id>> {
    if (!target.declared.has_value()) {
      return std::nullopt;
    }
    const auto receiver = target.receiver;
    auto shapes = std::vector<param_shape>{};
    for (std::size_t i = 0; i < target.declared->params.size(); ++i) {
      const auto type = target.declared->params[i];
      auto shape = shape_of(type);
      if (i == 0 && !shape.by_reference &&
          (receiver == receiver_mode::shared ||
           receiver == receiver_mode::exclusive)) {
        // A lent receiver is passed by reference.
        shape = param_shape{.type = type,
                            .by_reference = true,
                            .mut_reference =
                                receiver == receiver_mode::exclusive};
      }
      shapes.push_back(shape);
    }
    return std::pair{std::move(shapes), target.declared->result};
  }

  /// Whether `type` mentions a type parameter, or is opaque somewhere.
  [[nodiscard]] auto mentions_params(type_id type) const -> bool {
    const auto params = type_params_of(type);
    return !params.has_value() || !params->empty();
  }

  /// The summary a signature allows: what any body with these types could
  /// do with its arguments' borrows. Nothing but
  /// what the handles of a lock, channel
  /// or watch share is written through a `&` (ch. 14, ch. 29), and a
  /// coroutine's frame holds every argument for as long as the
  /// result lives. Otherwise a result, or an argument a store may reach,
  /// may receive what another argument holds when its type can hold it
  /// (`may_hold_from`), and the place a reference argument points at when
  /// its type can point there (`may_point_into`).
  ///
  /// `rigid`: the body is known to be parametric in its type parameters,
  /// so a `T` holds only what arrived as a `T`. That holds for a function
  /// value, whose type is exact where it was made. A body that may call
  /// through a bound can make a `T` from anything (`T.from(&n)`), so for
  /// it a type parameter may hold and point at anything.
  ///
  /// `rigid_places`: a `T` still cannot point at the place a reference
  /// argument names. That holds for a trait method called through a bound:
  /// its trait's parameters are fixed by the impl before the call, and an
  /// impl that returns a borrow of its receiver is rejected
  /// (`check_trait_fit`).
  ///
  /// A result typed by an associated type is the exception: an impl may set
  /// `output = slice[T]` and return a view of its receiver, so such a result
  /// may point at every reference argument. A store into an argument of such
  /// a type may too, except in a trait's own method (`trait_method`), whose
  /// impls may not make one.
  ///
  /// What an argument holds may be reached through a `&mut` or mutable view in
  /// a place that is lent, which then stays lent (`may_reborrow`).
  [[nodiscard]] auto signature_summary(const std::vector<param_shape> &params,
                                       type_id result, bool coroutine,
                                       bool rigid, bool rigid_places,
                                       bool trait_method = false) const
      -> function_summary {
    const auto projected = mentions_projection(result);
    const auto holds = [&](type_id holder, type_id from) {
      return (!rigid && (mentions_params(holder) || mentions_params(from))) ||
             may_hold_from(holder, from);
    };
    const auto points = [&](type_id holder, type_id place) {
      return (!rigid_places &&
              (mentions_params(holder) || mentions_params(place))) ||
             may_point_into(holder, place);
    };
    auto out = function_summary{};
    const auto result_bears = coroutine || bears(result);
    const auto result_owns = coroutine || projected || own_bears(result) ||
                             (!rigid_places && mentions_params(result));
    const auto param_bears = [&](const param_shape &p) {
      return p.by_reference || bears(p.type);
    };
    for (const auto &p : params) {
      auto summarized = summary_param{};
      summarized.by_reference = p.by_reference;
      if (result_bears && param_bears(p)) {
        const auto contents = coroutine || holds(result, p.type);
        const auto referent =
            p.by_reference && result_owns &&
            (coroutine || projected || points(result, p.type) ||
             (contents && may_reborrow(result, p.type)));
        summarized.result = static_cast<std::uint8_t>(
            (contents ? k_contents : 0) | (referent ? k_referent : 0));
      }
      out.params.push_back(summarized);
    }
    for (std::size_t i = 0; i < params.size(); ++i) {
      if (!holds_cell(params[i].type) &&
          (params[i].by_reference ? !params[i].mut_reference
                                  : !mut_bears(params[i].type))) {
        continue;
      }
      for (std::size_t j = 0; j < params.size(); ++j) {
        if (j == i || !param_bears(params[j])) {
          continue;
        }
        const auto contents = holds(params[i].type, params[j].type);
        const auto referent =
            params[j].by_reference &&
            ((!trait_method && mentions_projection(params[i].type)) ||
             points(params[i].type, params[j].type) ||
             (contents && may_reborrow(params[i].type, params[j].type)));
        if (!referent && !contents) {
          continue;
        }
        out.stores.push_back(stored_borrow{
            .into = static_cast<std::uint32_t>(i),
            .from = static_cast<std::uint32_t>(j),
            .parts = static_cast<std::uint8_t>((contents ? k_contents : 0) |
                                               (referent ? k_referent : 0))});
      }
    }
    return out;
  }

  /// Whether `bounds` let a value of a type parameter be made from a borrow
  /// of something else: `T: from[&int32]`, or a trait with a method that
  /// takes an `option[&int32]`. A method's own `&` parameter does not count:
  /// what it returns or stores may not borrow it (`check_trait_fit`).
  [[nodiscard]] auto may_wrap_borrow(std::span<const bound> bounds) const
      -> bool {
    const auto carries = [&](type_id type) -> bool {
      return type != k_unknown_type &&
             (own_bears(type) || mentions_projection(type));
    };
    auto seen = std::set<const void *>{};
    auto pending = std::vector<const bound *>{};
    const auto queue = [&](std::span<const bound> more) -> void {
      for (const auto &b : more) {
        pending.push_back(&b);
      }
    };
    queue(bounds);
    while (!pending.empty()) {
      const auto &at = *pending.back();
      pending.pop_back();
      if (std::ranges::any_of(at.args, carries)) {
        return true;
      }
      const auto *declared = at.trait != nullptr
                                 ? static_cast<const void *>(at.trait)
                                 : static_cast<const void *>(at.concept_decl);
      if (declared == nullptr || !seen.insert(declared).second) {
        continue;
      }
      if (const auto concept_ = facts_.bounds().concepts.find(at.concept_decl);
          concept_ != facts_.bounds().concepts.end()) {
        queue(concept_->second.constraints);
      }
      if (const auto trait = facts_.bounds().traits.find(at.trait);
          trait != facts_.bounds().traits.end()) {
        queue(trait->second.required);
        queue(trait->second.assoc_bounds);
      }
      if (at.trait == nullptr) {
        continue;
      }
      for (const auto &item : at.trait->items) {
        const auto *method =
            dynamic_cast<const ast::func_decl *>(item.get());
        const auto found = facts_.trait_method_signatures().find(method);
        if (method == nullptr ||
            found == facts_.trait_method_signatures().end()) {
          continue;
        }
        const auto shapes = fn_shapes(found->second.signature);
        if (!shapes.has_value() ||
            std::ranges::any_of(shapes->first, [&](const param_shape &p) {
              return carries(p.type);
            })) {
          return true;
        }
      }
    }
    return false;
  }

  /// Takes out of `out`, the summary of a call to a declared function, each
  /// borrow of an argument's place that the types of this call rule out. A
  /// generic function's summary holds for every type its parameters stand
  /// for, so a result `C.output` may be a view of a `&C`. Where this call
  /// solves it to a type that cannot point there, nothing is lent.
  auto hold_to_types(const call &c, function_summary &out) const -> void {
    const auto *decl = signature_decl(c.target);
    if (c.target.kind != callee::form::function || decl == nullptr ||
        decl->modifiers.is_async || decl->modifiers.is_generator ||
        out.params.size() != c.args.size()) {
      return;
    }
    const auto declared = declared_shapes(c.target);
    if (!declared.has_value() || declared->first.size() != c.args.size()) {
      return;
    }
    // Only a type the callee's caller chose says more here than it did there.
    const auto cannot_point = [&](type_id stated, type_id holder,
                                  std::size_t from) -> bool {
      return mentions_projection(stated) && known(holder) &&
             type_params_of(holder).has_value() &&
             !mentions_projection(holder) &&
             (!wraps_borrows_ || !mentions_params(holder)) &&
             !may_point_into(holder, shape_of(c.args[from]->type).type) &&
             !may_reborrow(holder, shape_of(c.args[from]->type).type);
    };
    const auto held = static_cast<std::uint8_t>(~unsigned{k_referent});
    for (std::size_t i = 0; i < out.params.size(); ++i) {
      if ((out.params[i].result & k_referent) != 0 &&
          out.params[i].by_reference &&
          cannot_point(declared->second, c.type, i)) {
        out.params[i].result &= held;
      }
    }
    for (auto &stored : out.stores) {
      if ((stored.parts & k_referent) != 0 &&
          out.params[stored.from].by_reference &&
          cannot_point(declared->first[stored.into].type,
                       shape_of(c.args[stored.into]->type).type,
                       stored.from)) {
        stored.parts &= held;
      }
    }
    std::erase_if(out.stores,
                  [](const stored_borrow &s) { return s.parts == 0; });
  }

  /// The environment of a call through a function value: whatever the
  /// closure holds, which its body may hand back or store, and store into.
  /// A closure held in a place is called through a borrow of it, and the
  /// body reaches what the closure holds, not the place it is held in.
  [[nodiscard]] auto environment_shape(type_id value) const -> param_shape {
    if (kind_of(value) == type_kind::ref_kind) {
      return param_shape{.type = facts_.types().entry(value).result,
                         .by_reference = true,
                         .mut_reference = true};
    }
    return param_shape{.type = value, .by_reference = false,
                       .mut_reference = true};
  }

  /// Adds to `out`, the summary of a call to a body the graph does not know,
  /// a move of what an argument holds from one part of it to another. The
  /// arguments start at `offset`, after a function value's environment.
  auto add_self_stores(const call &c, std::size_t offset,
                       function_summary &out) const -> void {
    for (std::size_t i = 0; i < c.args.size(); ++i) {
      const auto type = c.args[i]->type;
      if (holds_cell(type) ||
          (!is_shared_reference(type) && mut_bears(referent_once(type)))) {
        const auto at = static_cast<std::uint32_t>(offset + i);
        out.stores.push_back(
            stored_borrow{.into = at, .from = at, .parts = k_contents});
      }
    }
  }

  /// Adds to `out`, the summary of a call through a bound, what the impl may
  /// store in a handle to a lock, channel or watch it is given by `&`. The
  /// trait's signature does not say that `self` is one.
  auto add_cell_stores(const call &c, function_summary &out) const -> void {
    for (std::size_t i = 0; i < c.args.size(); ++i) {
      if (!is_shared_reference(c.args[i]->type) ||
          !holds_cell(c.args[i]->type)) {
        continue;
      }
      for (std::size_t j = 0; j < c.args.size(); ++j) {
        if (i != j && bears(c.args[j]->type)) {
          out.stores.push_back(stored_borrow{
              .into = static_cast<std::uint32_t>(i),
              .from = static_cast<std::uint32_t>(j),
              .parts = static_cast<std::uint8_t>(k_contents | k_referent)});
        }
      }
    }
  }

  /// The summary a call applies, with one parameter per operand (a
  /// function value's environment first, then the arguments): the callee's
  /// inferred summary, or else the one its signature allows.
  auto call_summary(const call &c) -> function_summary {
    const auto value_call = c.target.value != nullptr;
    const auto arity = c.args.size() + (value_call ? 1 : 0);
    const auto *decl = c.target.kind == callee::form::function
                           ? signature_decl(c.target)
                           : nullptr;
    // An instance's own summary when it has one (its template was not
    // built), else its template's.
    for (const auto *key : {c.target.kind == callee::form::function
                                ? c.target.decl
                                : nullptr,
                            decl}) {
      if (key == nullptr || context_.summaries == nullptr) {
        continue;
      }
      if (context_.ensure) {
        context_.ensure(key);
      }
      // Consulted even when absent: an instance may add it later.
      context_.consulted.insert(key);
      if (const auto found = context_.summaries->find(key);
          found != context_.summaries->end()) {
        if (found->second.params.size() == arity) {
          return found->second;
        }
      }
    }
    const auto coroutine =
        decl != nullptr && (decl->modifiers.is_async ||
                            decl->modifiers.is_generator);
    if (decl != nullptr) {
      if (auto shapes = declared_shapes(c.target);
          shapes.has_value() && shapes->first.size() == arity) {
        // A function with no summary was not built. Were it generic, each
        // instance the program runs would be built and stand for it, so it
        // has none, and its type parameters are as its signature says.
        if (context_.signature_summaries != nullptr) {
          context_.signature_summaries->insert(decl);
        }
        return signature_summary(shapes->first, shapes->second, coroutine,
                                 /*rigid=*/true, /*rigid_places=*/true);
      }
    }
    auto shapes = fn_shapes(c.target.signature);
    if (!shapes.has_value() && value_call) {
      shapes = fn_shapes(c.target.value->type);
    }
    if (shapes.has_value() && value_call) {
      shapes->first.insert(shapes->first.begin(),
                           environment_shape(c.target.value->type));
    }
    if (c.target.kind == callee::form::trait_method) {
      // The impl a call through a bound reaches is held to the trait's own
      // signature (`check_trait_fit`). Read there and not at the call's
      // types, a result says whether it is the receiver's type (`self`) or
      // whatever the impl chose (`self.item`).
      const auto &declared = facts_.trait_method_signatures();
      if (const auto found = declared.find(c.target.decl);
          found != declared.end()) {
        if (auto out = trait_method_summary(found->second.signature);
            out.has_value() && out->params.size() == arity) {
          if (!bears(c.type)) {
            for (auto &param : out->params) {
              param.result = 0;
            }
          }
          if (context_.trait_default) {
            // What an impl stores where an argument points is in the check of
            // that impl's own copy of the body, and so is what a result borrows
            // when the impl chooses its type.
            out->stores.clear();
            const auto &made = facts_.types().entry(found->second.signature);
            if (kind_of(made.result) != type_kind::ref_kind &&
                mentions_params(made.result)) {
              for (auto &param : out->params) {
                param.result = 0;
              }
            }
            return *std::move(out);
          }
          add_cell_stores(c, *out);
          add_self_stores(c, 0, *out);
          return *std::move(out);
        }
      }
    }
    if (shapes.has_value() && shapes->first.size() == arity) {
      // A call through a bound reaches an impl the caller does not know.
      auto out = signature_summary(
          shapes->first, shapes->second, coroutine,
          /*rigid=*/c.target.kind != callee::form::trait_method,
          /*rigid_places=*/true);
      if (value_call) {
        // A closure keeps nothing it is given: its body may not store an
        // argument in what it captures (`ownership_check`).
        std::erase_if(out.stores,
                      [](const stored_borrow &s) { return s.into == 0; });
        // Neither its result nor what it stores borrows a value it owns,
        // only what it borrows itself: checked where the closure is written.
        const auto held = static_cast<std::uint8_t>(~unsigned{k_referent});
        out.params.front().result &= held;
        for (auto &stored : out.stores) {
          if (stored.from == 0) {
            stored.parts &= held;
          }
        }
      }
      add_self_stores(c, value_call ? 1 : 0, out);
      return out;
    }
    // No signature to read: anything may reach anything.
    auto fallback = std::vector<param_shape>{};
    if (value_call) {
      fallback.push_back(environment_shape(c.target.value->type));
    }
    for (const auto &arg : c.args) {
      fallback.push_back(shape_of(arg->type));
    }
    return signature_summary(fallback, c.type, /*coroutine=*/true,
                             /*rigid=*/false, /*rigid_places=*/false);
  }

  /// The holder of what tasks started with `spawn()` outside a `crew`
  /// borrow, made on first use.
  auto spawned_holder() -> local_id {
    if (cfg_.spawned == k_no_local) {
      cfg_.spawned = new_local("a task started with `spawn()`",
                               local_role::spawned_tasks, k_unknown_type,
                               source_span::dummy(), false);
    }
    return cfg_.spawned;
  }

  [[nodiscard]] static auto intrinsic_named(const call &c,
                                            std::string_view name) -> bool {
    return c.target.kind == callee::form::intrinsic && c.target.name == name;
  }

  /// Whether `b` is a `crew` block: `{ let k = crew_new(); body; crew_end(k) }`.
  [[nodiscard]] static auto is_crew_block(const block &b) -> bool {
    if (b.statements.size() != 3 ||
        b.statements.front()->kind != node_kind::let) {
      return false;
    }
    const auto &bound = static_cast<const let &>(*b.statements.front());
    return bound.value != nullptr && bound.value->kind == node_kind::call &&
           intrinsic_named(static_cast<const call &>(*bound.value),
                           "crew_new");
  }

  /// The symbol of the crew a crew intrinsic's first argument borrows.
  [[nodiscard]] static auto crew_symbol(const call &c)
      -> std::optional<symbol_id> {
    if (c.args.empty() || c.args.front()->kind != node_kind::borrow) {
      return std::nullopt;
    }
    const auto &b = static_cast<const borrow &>(*c.args.front());
    if (b.of.root.kind != place_root::origin::local) {
      return std::nullopt;
    }
    return b.of.root.symbol;
  }

  /// `loan` is the borrow that argument `index` of `c` makes. When it is of a
  /// variable that is a `&mut` or a view, and nothing the call gives can point
  /// at a value of that type, what the call gives points past the variable, and
  /// may outlive it (`loan_info::beyond`): `sm[a..b]` of a mutable view `sm`.
  auto note_beyond(const call &c, std::size_t index, loan_id loan) -> void {
    const auto place = shape_of(c.args[index]->type).type;
    if (loan == k_no_loan || owns_storage(place) || wraps_borrows_) {
      return;
    }
    auto points = may_point_into(c.type, place);
    for (std::size_t i = 0; i < c.args.size(); ++i) {
      points = points || (i != index &&
                          may_point_into(shape_of(c.args[i]->type).type, place));
    }
    cfg_.loans[loan].beyond = cfg_.loans[loan].beyond || !points;
  }

  /// A call: the callee value, then each argument in order (the receiver
  /// first), then the call itself. Every borrow made along the way is held
  /// by a temporary until the call runs. A two-phase `&mut` receiver is
  /// only a shared reservation while the arguments run, and is activated as
  /// a real `&mut` when the call does. The callee's summary then says which
  /// parts of each argument reach the result, and which are stored where
  /// another argument points.
  auto eval_call(const call &c) -> value {
    if (intrinsic_named(c, "task_block") && c.args.size() == 1 &&
        c.args.front()->kind == node_kind::lambda) {
      return eval_task_block(static_cast<const lambda &>(*c.args.front()));
    }
    if (duplicates_element(c)) {
      const auto indexed = indexed_spelling(c);
      emit(invalid_move_event{
          .span = c.span,
          .reason = move_block::element_call,
          .place = facts_.types().display(c.type),
          .owner = indexed.empty() ? std::string("the collection") : indexed});
    }
    const auto result = new_temp(local_role::call_temp);
    // A raw pointer carries no borrow: what it points at is the `machine`
    // code's to account for (ch. 38, Raw memory and ownership).
    const auto raw_result = kind_of(c.type) == type_kind::ptr_kind;
    // A call made to reach another call's receiver (`ys[0].push(5)` calls
    // `at_mut` for `push`) is reported as that call.
    const auto via = std::exchange(receiver_of_, {});
    const auto method = !via.empty() && kind_of(c.type) == type_kind::ref_kind
                            ? via
                            : method_spelling(c.target);
    // `v[i] = x` through an `index_set` impl.
    const auto stores = calls_trait(c, facts_.bounds().index_set);
    auto summary = call_summary(c);
    hold_to_types(c, summary);
    const auto offset = c.target.value != nullptr ? std::size_t{1} : 0;
    // Each operand's borrows: all of them (`top`), and, for a reference
    // parameter, those of what it points at (`rest`), without the borrow
    // of the place itself.
    struct operand {
      local_id top = k_no_local;
      local_id rest = k_no_local;
    };
    auto operands = std::vector<operand>(summary.params.size());
    const auto hold = [&](std::size_t index, const value &v) -> void {
      if (index >= operands.size()) {
        return;
      }
      auto &o = operands[index];
      if (o.top == k_no_local) {
        o.top = new_temp(local_role::call_temp);
        o.rest = summary.params[index].by_reference
                     ? new_temp(local_role::call_temp)
                     : o.top;
      }
      stash(o.top, v);
      if (o.rest != o.top) {
        stash(o.rest, inside_of(v));
      }
    };
    if (c.target.value != nullptr) {
      const auto called = eval(*c.target.value);
      hold(0, called);
      if (droppable(c.target.value->type)) {
        // A call does not consume the closure, so one with no name is a
        // temporary.
        static_cast<void>(hold_temporary(*c.target.value, called));
      }
    }
    auto waiting = operand_list{.all = c.args};
    const auto crew = intrinsic_named(c, "crew_spawn") ? crew_symbol(c)
                                                       : std::nullopt;
    struct activation {
      const borrow *receiver = nullptr;
      loan_id reservation = k_no_loan;
      std::size_t index = 0;
      bool stores = false; ///< `v[i] = x`: the activation writes `v`.
    };
    auto pending = std::optional<activation>{};
    // The task a crew is handed, as its argument evaluated.
    auto spawned = std::optional<value>{};
    for (std::size_t i = 0; i < c.args.size(); ++i) {
      const auto &arg = *c.args[i];
      const auto index = offset + i;
      const auto is_receiver = i == 0 && c.target.receiver != receiver_mode::none;
      if (arg.kind == node_kind::borrow) {
        const auto &b = static_cast<const borrow &>(arg);
        const auto origin = is_receiver && b.inserted ? loan_origin::receiver
                                                      : loan_origin::borrow;
        // `v[i] = x` evaluates `x` before it stores: the store's `&mut v`
        // is reserved while it does, as a two-phase receiver is.
        if (b.is_mut && (b.two_phase || (is_receiver && stores)) &&
            b.of.root.kind != place_root::origin::temporary) {
          receiver_of_ = is_receiver ? method : std::string{};
          auto reserved = eval_borrow(b, origin, method, k_no_loan,
                                      /*reserve=*/true, is_receiver && stores);
          receiver_of_.clear();
          if (!reserved.loans.empty() && reserved.own != k_no_loan) {
            pending = activation{.receiver = &b,
                                 .reservation = reserved.own,
                                 .index = index,
                                 .stores = is_receiver && stores};
          }
          note_beyond(c, i, reserved.own);
          hold(index, reserved);
          continue;
        }
        receiver_of_ = is_receiver && b.is_mut ? method : std::string{};
        // `xs[0]` reads `xs`, though the index call borrows it to do so.
        index_read_ = i == 0 && !b.is_mut && reads_element(c);
        auto lent = eval_borrow(b, origin, method, k_no_loan, false,
                                is_receiver && stores);
        index_read_ = false;
        receiver_of_.clear();
        note_beyond(c, i, lent.own);
        hold(index, lent);
        continue;
      }
      if (is_receiver && c.target.receiver == receiver_mode::consuming &&
          c.key != node_key::none && moves(arg)) {
        cfg_.consumed_receivers.push_back(
            {.span = arg.span, .method = method_spelling(c.target)});
      }
      auto passed = eval(arg);
      if (crew.has_value() && i == 1) {
        // A task spawned into a crew holds what it borrows until the crew
        // ends, not through the handle `spawn` returns (ch. 28).
        if (const auto found = crews_.find(*crew); found != crews_.end()) {
          stash(found->second, passed);
        }
        spawned = passed;
      }
      operand_done(waiting, i, passed);
      hold(index, passed);
    }
    take_operands(waiting);
    if (pending.has_value()) {
      // The reservation becomes the `&mut` the call takes.
      auto r = resolve(pending->receiver->of, /*hold_root_temporary=*/false);
      auto captured = value{};
      if (r.kind == resolved_place::root::capture) {
        captured = captured_value(r, /*borrowed=*/true);
        r.kind = resolved_place::root::local;
      }
      if (r.kind == resolved_place::root::local) {
        const auto target = access_place(
            r,
            pending->stores ? access_kind::write_part : access_kind::borrow_mut,
            pending->receiver->span, node_key::none, pending->reservation);
        auto activated = value{};
        activated.own = new_loan(target, true, loan_origin::receiver,
                                 pending->receiver->span);
        cfg_.loans[activated.own].beyond = is_beyond(r);
        note_beyond(c, pending->index - offset, activated.own);
        activated.loans.push_back(activated.own);
        open_guards(*pending->receiver, r, activated.own);
        if (!captured.empty()) {
          activated.sources = captured.sources;
        } else if (bears(r.type()) || reborrows(r)) {
          activated.sources.push_back(r.local);
        }
        if (derefs_root(r)) {
          activated.inside_strip = storage_of(r.local);
          if (reference_derefs(r) > 1) {
            activated.strip = activated.inside_strip;
          }
        }
        hold(pending->index, activated);
      }
    }
    // The crew intrinsics account for their tasks' borrows themselves.
    if (!c.target.name.starts_with("crew_") ||
        c.target.kind != callee::form::intrinsic) {
      apply_summary(c, summary, operands, raw_result, result);
    }
    task_result_borrows(c, operands, spawned, result);
    if (holds_cell(c.type)) {
      share_cell(c, result);
    }
    // An intrinsic in `machine` code may write a value it is given through
    // a raw pointer (`ptr_write(p, x)`).
    if (machine_ && c.target.kind == callee::form::intrinsic &&
        !c.target.name.starts_with("crew_") &&
        !c.target.name.starts_with("task_")) {
      for (std::size_t index = 0; index < operands.size(); ++index) {
        if (operands[index].top != k_no_local &&
            !summary.params[index].by_reference) {
          raw_store(value::from_holder(operands[index].top));
        }
      }
    }
    for (const auto &o : operands) {
      if (o.top != k_no_local) {
        emit(use_event{.local = o.top});
      }
      if (o.rest != o.top) {
        emit(use_event{.local = o.rest});
      }
    }
    for (const auto &arg : c.args) {
      if (arg->kind != node_kind::borrow) {
        continue;
      }
      if (const auto whole =
              whole_guards_.find(static_cast<const borrow *>(arg.get()));
          whole != whole_guards_.end()) {
        for (const auto guard : whole->second) {
          emit(guard_event{.guard = guard, .if_kept = true});
        }
      }
    }
    if (intrinsic_named(c, "crew_end")) {
      if (const auto symbol = crew_symbol(c).or_else([&] {
            return c.args.empty() || c.args.front()->kind != node_kind::use
                       ? std::optional<symbol_id>{}
                       : std::optional<symbol_id>{
                             static_cast<const use &>(*c.args.front())
                                 .from.root.symbol};
          })) {
        if (const auto found = crews_.find(*symbol); found != crews_.end()) {
          emit(use_event{.local = found->second});
        }
      }
    }
    if (in_task_ && c.key != node_key::none &&
        (intrinsic_named(c, "task_get") || intrinsic_named(c, "task_yield") ||
         intrinsic_named(c, "crew_errors") || intrinsic_named(c, "await_par") ||
         intrinsic_named(c, "await_race"))) {
      // A task waits here, and may be cancelled while it does.
      cancel_point(c.key);
    }
    auto returned = compound_result(c, result);
    if (facts_.types().is_never(c.type)) {
      // The call does not return, so what it moved, and what the operation it
      // is an operand of would move, is moved on no path that goes on.
      start_unreachable();
    }
    return returned;
  }

  /// The result of `c` holds a handle to a lock, channel or watch, which the
  /// call may have made: what is stored through the handle, or through any
  /// other made from it, is in storage they all share. A handle that `c` was
  /// given brings its own `shared_cell`, made earlier, as well.
  auto share_cell(const call &c, local_id result) -> void {
    const auto cell =
        new_local({}, local_role::shared_cell, c.type, c.span, false);
    // Never replaced: in a loop, a handle made in an earlier turn may live.
    flow(cell, value::from_holder(result), /*replace=*/false);
    const auto loan = new_loan(cell, false, loan_origin::borrow, c.span);
    cfg_.loans[loan].cell = true;
    stash(result, value{.loans = {loan}, .sources = {}});
  }

  /// What reading a task's result borrows (ch. 28). `t.get()` gives a `&`
  /// of the result `t` keeps, so it borrows `t` and what `t` holds.
  /// `c.errors()` gives borrows of errors the crew's tasks keep until the
  /// crew ends, so it borrows `c` and what the tasks borrow. A crew's handle
  /// holds nothing of what its task borrows, which the crew holds instead;
  /// but a result that can borrow may point at it, and the handle can
  /// outlive the crew, so then the handle holds it too.
  template <typename Operands>
  auto task_result_borrows(const call &c, const Operands &operands,
                           const std::optional<value> &spawned,
                           local_id result) -> void {
    if (operands.empty() || operands.front().top == k_no_local) {
      return;
    }
    const auto &task = operands.front();
    if (intrinsic_named(c, "task_get")) {
      stash(result, value{.loans = {}, .sources = {task.top, task.rest}});
      const auto inner = new_temp(local_role::call_temp);
      stash(inner, value::from_holder(task.rest));
      referent_contents_.insert_or_assign(result, inner);
      return;
    }
    if (intrinsic_named(c, "crew_errors")) {
      auto sources = std::vector<local_id>{task.top};
      if (const auto crew = crew_symbol(c)) {
        if (const auto found = crews_.find(*crew); found != crews_.end()) {
          sources.push_back(found->second);
        }
      }
      stash(result, value{.loans = {}, .sources = std::move(sources)});
      return;
    }
    if (intrinsic_named(c, "crew_spawn") && spawned.has_value()) {
      const auto &handle = facts_.types().entry(c.type);
      if (handle.kind == type_kind::builtin_generic_kind &&
          std::ranges::any_of(handle.args | std::views::take(2),
                              [&](type_id arg) { return bears(arg); })) {
        stash(result, *spawned);
      }
    }
  }

  template <typename Operands>
  auto apply_summary(const call &c, const function_summary &summary,
                     const Operands &operands, bool raw_result, local_id result)
      -> void {
    const auto parts = [&](std::size_t index, std::uint8_t which) {
      auto sources = std::vector<local_id>{};
      const auto &o = operands[index];
      if (o.top == k_no_local) {
        return sources;
      }
      if ((which & k_contents) != 0) {
        sources.push_back(o.rest);
      }
      if ((which & k_referent) != 0 && o.top != o.rest) {
        sources.push_back(o.top);
      }
      return sources;
    };
    // A summary speaks of what the arguments held before the call, so a move
    // within one argument comes before anything another one adds to it.
    auto ordered = summary.stores;
    std::ranges::stable_partition(ordered, [](const stored_borrow &s) {
      return s.into == s.from;
    });
    for (const auto &stored : ordered) {
      if (stored.into >= operands.size() || stored.from >= operands.size() ||
          operands[stored.into].top == k_no_local) {
        continue;
      }
      auto sources = parts(stored.from, stored.parts);
      if (sources.empty()) {
        continue;
      }
      const auto offset = c.target.value != nullptr ? std::size_t{1} : 0;
      emit(store_event{
          .through = {operands[stored.into].top},
          .loans = {},
          .sources = std::move(sources),
          .depth = 0,
          .transitive = true,
          .shared = stored.into >= offset &&
                    is_shared_reference(c.args[stored.into - offset]->type),
          .span = c.span});
    }
    if (!raw_result && kind_of(c.type) == type_kind::ref_kind) {
      // A result `&T` points into an argument's referent, whose parts hold
      // what the argument holds, or into something an argument holds,
      // whose parts are reached from there too.
      auto inside = value{};
      for (std::size_t j = 0; j < summary.params.size(); ++j) {
        if (summary.params[j].result != 0 &&
            operands[j].top != k_no_local) {
          inside.sources.push_back(operands[j].rest);
        }
      }
      const auto inner = new_temp(local_role::call_temp);
      stash(inner, inside);
      referent_contents_.insert_or_assign(result, inner);
    }
    for (std::size_t j = 0; j < summary.params.size(); ++j) {
      if (!raw_result && summary.params[j].result != 0) {
        flow(result,
             value{.loans = {}, .sources = parts(j, summary.params[j].result)},
             /*replace=*/false,
             /*read_only=*/!bears_as(c.type, bearing::mut));
      }
      if (summary.params[j].escapes != 0) {
        stash(spawned_holder(),
              value{.loans = {},
                    .sources = parts(j, summary.params[j].escapes),
});
      }
    }
    if (intrinsic_named(c, "task_spawn") && !operands.empty() &&
        operands.front().top != k_no_local) {
      // A task started outside a `crew` runs until it finishes or the
      // program ends (ch. 28): what it holds must last that long.
      stash(spawned_holder(), value{.loans = {},
                                    .sources = {operands.front().rest},
        });
    }
  }

  // ------------------------------------------------------------------
  //  Lambdas and tasks.
  // ------------------------------------------------------------------

  /// A lambda: its body is a graph of its own; here, what creating it does
  /// to this graph's locals. A borrowed capture borrows for as long as the
  /// closure lives; a moved one moves in, and one the closure must drop is
  /// recorded for its drop glue. A later copy of a generic lambda carries
  /// the first copy's loans instead of borrowing again.
  auto eval_lambda(const lambda &made, const std::string *bound_to) -> value {
    const auto generic =
        made.copy_of.has_value() ? made.copy_of->generic : node_key::none;
    const auto later_copy =
        generic != node_key::none && generic_loans_.contains(generic);
    if (made.closure_key != node_key::none) {
      context_.lambdas.insert_or_assign(made.closure_key, &made);
    }
    {
      auto nested = graph_builder(facts_, out_, this, context_);
      nested.build_lambda(made, report_captures_ && !later_copy);
    }
    const auto stores = capture_stores(made);
    // What each capture lends the closure: its own loan and what it holds.
    auto lent = std::vector<value>(made.captures.size());
    auto result = value{};
    auto loans = std::vector<loan_id>{};
    for (std::size_t i = 0; i < made.captures.size(); ++i) {
      const auto &c = made.captures[i];
      auto r = resolve(c.from);
      const auto span = made.span;
      const auto taken = c.hides_copy || movable(c.type);
      if (r.kind == resolved_place::root::local && bears(c.type)) {
        lent[i].sources.push_back(r.local);
      }
      switch (c.how) {
      case capture::mode::copy:
        if (r.kind == resolved_place::root::local) {
          access_place(r, access_kind::read, span);
          if (bears(c.type)) {
            result.sources.push_back(r.local);
          }
        }
        break;
      case capture::mode::move:
        if (r.kind == resolved_place::root::capture) {
          if (report_captures_ && !later_copy && taken && !task_block_) {
            emit(invalid_move_event{.span = span,
                                    .reason = move_block::captured,
                                    .place = r.name,
                                    .owner = r.name});
          }
          break;
        }
        if (r.kind != resolved_place::root::local) {
          break;
        }
        if (taken && r.alias_taken_later) {
          emit(guard_move(r, span));
          break;
        }
        if (taken && (r.is_part() || !r.alias_name.empty())) {
          // A name for a value, or a part of one, that stays where it is.
          if (auto blocked = move_blocker(r, span)) {
            if (report_captures_ && !later_copy) {
              emit(std::move(*blocked));
            }
            break;
          }
        }
        if (const auto accessed = access_place(
                r, taken ? access_kind::move : access_kind::read, span,
                made.closure_key, k_no_loan,
                made.copy_of.has_value() ? &*made.copy_of : nullptr);
            taken && c.hides_copy) {
          track_moves(r, accessed);
        }
        if (c.escapes) {
          cfg_.escaping_lambdas.push_back(span);
        }
        if (movable(c.type) && droppable(c.type)) {
          cfg_.owned_captures[made.closure_key].push_back(owned_capture{
              .name = c.from.root.name, .type = c.type,
              .node = node_key::none});
        }
        if (bears(c.type)) {
          result.sources.push_back(r.local);
        }
        break;
      case capture::mode::borrow:
      case capture::mode::borrow_mut: {
        const auto is_mut = c.how == capture::mode::borrow_mut;
        if (is_mut) {
          if (!check_write(r, static_write::borrow_mut, span, {},
                           /*projected_only=*/!made.capture_list)) {
            break;
          }
        } else if (r.kind != resolved_place::root::local &&
                   r.kind != resolved_place::root::capture) {
          break;
        }
        if (later_copy) {
          break;
        }
        // What an enclosing closure holds is borrowed as the local that
        // stands for it, with what the capture holds.
        auto held = value{};
        if (r.kind == resolved_place::root::capture) {
          held = captured_value(r, /*borrowed=*/true);
          r.kind = resolved_place::root::local;
        }
        const auto target =
            access_place(r, is_mut ? access_kind::borrow_mut
                                   : access_kind::borrow_shared,
                         span);
        const auto loan = new_loan(target, is_mut, loan_origin::capture, span);
        cfg_.loans[loan].beyond = is_beyond(r);
        cfg_.loans[loan].implicit = follows_escape_rule(c);
        cfg_.loans[loan].closure = made.closure_key;
        if (bound_to != nullptr) {
          cfg_.loans[loan].carrier = *bound_to;
        }
        loans.push_back(loan);
        lent[i].loans.push_back(loan);
        if (!held.empty()) {
          std::ranges::copy(held.sources, std::back_inserter(result.sources));
          std::ranges::copy(held.sources,
                            std::back_inserter(lent[i].sources));
        } else if (bears(c.type)) {
          result.sources.push_back(r.local);
        }
        break;
      }
      }
    }
    if (generic != node_key::none) {
      if (later_copy) {
        const auto &first = generic_loans_.at(generic);
        loans.insert(loans.end(), first.begin(), first.end());
      } else {
        generic_loans_.insert_or_assign(generic, loans);
      }
    }
    result.loans.insert(result.loans.end(), loans.begin(), loans.end());
    // A call of the closure may store one capture's borrows in another. The
    // graph does not follow which calls run it, so it does when it is made.
    store_between_captures(stores, lent, made.span);
    return result;
  }

  /// The stores a closure's or task's body makes from one capture into
  /// another (`capture_stores`), where `lent` is what each capture lends it.
  auto store_between_captures(const std::vector<stored_borrow> &stores,
                              const std::vector<value> &lent, source_span span)
      -> void {
    for (const auto &stored : stores) {
      const auto &into = lent[stored.into];
      const auto &from = lent[stored.from];
      auto part = value{.loans = {}, .sources = from.sources};
      if ((stored.parts & k_referent) != 0) {
        part.loans = from.loans;
      }
      if (into.empty() || part.empty()) {
        continue;
      }
      const auto target = new_temp(local_role::call_temp);
      flow(target, into, /*replace=*/true);
      emit(store_event{.through = {target},
                       .loans = std::move(part.loans),
                       .sources = std::move(part.sources),
                       .depth = 0,
                       .transitive = true,
                       .span = span});
    }
  }

  /// The borrows the body of `made`, whose graph was built last, stores from
  /// one of its captures into another.
  [[nodiscard]] auto capture_stores(const lambda &made) const
      -> std::vector<semantic::ownership::stored_borrow> {
    const auto stores_into = [&](const capture &c) -> bool {
      return bears(c.type) &&
             (c.how == capture::mode::borrow_mut || mut_bears(c.type) ||
              holds_cell(c.type));
    };
    if (std::ranges::none_of(made.captures, stores_into)) {
      return {};
    }
    // Its diagnostics are reported where the graph itself is checked.
    auto unreported = diagnostic_bag{};
    return semantic::ownership::check_graph(out_.back(), facts_.types(),
                                            facts_.classes(), unreported,
                                            file_id_type{})
        .capture_stores;
  }

  /// An `async:` or `on(...)` block: its body runs as a task of its own. A
  /// capture it owns moves in; any other is lent to it, and the task value
  /// holds a shared loan of each one that is not `copy`.
  auto eval_task_block(const lambda &made) -> value {
    if (made.key != node_key::none) {
      context_.lambdas.insert_or_assign(made.key, &made);
    }
    {
      auto nested = graph_builder(facts_, out_, this, context_);
      nested.build_task(made, report_captures_);
    }
    const auto stores = capture_stores(made);
    auto lent = std::vector<value>(made.captures.size());
    auto result = value{};
    auto records = std::vector<task_capture>{};
    for (std::size_t i = 0; i < made.captures.size(); ++i) {
      const auto &c = made.captures[i];
      auto r = resolve(c.from);
      records.push_back(task_capture{.name = c.from.root.name,
                                     .type = c.type,
                                     .moved = c.how == capture::mode::move,
                                     .node = c.key,
                                     .span = made.span});
      if (r.kind != resolved_place::root::local) {
        continue;
      }
      if (c.how == capture::mode::move) {
        if (r.alias_taken_later) {
          emit(guard_move(r, made.span));
          continue;
        }
        if (auto blocked = r.is_part() ? move_blocker(r, made.span)
                                       : std::nullopt) {
          emit(std::move(*blocked));
          continue;
        }
        const auto accessed =
            access_place(r, access_kind::move, made.span, made.key);
        if (c.hides_copy) {
          track_moves(r, accessed);
        }
      } else if (c.hides_copy || movable(c.type)) {
        const auto target =
            access_place(r, access_kind::borrow_shared, made.span);
        const auto loan =
            new_loan(target, false, loan_origin::capture, made.span);
        result.loans.push_back(loan);
        lent[i].loans.push_back(loan);
      } else {
        access_place(r, access_kind::read, made.span);
      }
      if (bears(c.type)) {
        result.sources.push_back(r.local);
        lent[i].sources.push_back(r.local);
      }
    }
    if (made.key != node_key::none) {
      cfg_.task_captures[made.key] = std::move(records);
    }
    if (result.empty()) {
      return result;
    }
    const auto task = new_temp(local_role::call_temp);
    flow(task, result, /*replace=*/true);
    // The task runs later, but the graph does not follow when, so what its
    // body stores is stored when the task is made.
    store_between_captures(stores, lent, made.span);
    return value::from_holder(task);
  }

  // ------------------------------------------------------------------
  //  Control flow.
  // ------------------------------------------------------------------

  auto emit_return(const value &returned, node_key jump) -> void {
    flow(return_slot_, returned, /*replace=*/true);
    if (jump != node_key::none) {
      mark_jump(jump, 0);
    }
    leave_scopes(0);
    goto_block(exit_);
  }

  auto eval_if(const if_expr &e) -> value {
    if (e.condition != nullptr) {
      static_cast<void>(eval_full(*e.condition));
    }
    const auto join = new_temp(local_role::join_temp);
    const auto end = new_block();
    const auto then = new_block();
    const auto otherwise = new_block();
    fork(then, otherwise);
    // A `static_if` arm reads `copy` from its facts: a value of a parameter
    // it knows is `copy` is not moved.
    const auto under = [&](const arm_facts *facts, const block &arm) -> value {
      const auto saved = copy_params_.size();
      const auto saved_wraps = wraps_borrows_;
      if (facts != nullptr) {
        copy_params_.insert(copy_params_.end(), facts->copy_params.begin(),
                            facts->copy_params.end());
        wraps_borrows_ = wraps_borrows_ || may_wrap_borrow(facts->bounds);
      }
      auto result = eval_branch(arm);
      copy_params_.resize(saved);
      wraps_borrows_ = saved_wraps;
      return result;
    };
    const auto *arms = e.static_if.has_value() ? &*e.static_if : nullptr;
    current_ = then;
    flow(join, under(arms != nullptr ? &arms->then_facts : nullptr, *e.then_branch),
         /*replace=*/true);
    goto_block(end);
    current_ = otherwise;
    if (e.else_branch != nullptr) {
      flow(join, under(arms != nullptr ? &arms->else_facts : nullptr, *e.else_branch),
           /*replace=*/true);
    }
    goto_block(end);
    current_ = end;
    return value::from_holder(join);
  }

  auto eval_branch(const block &b) -> value {
    push_scope(b.key);
    auto tail = eval_block(b);
    const auto join = new_temp(local_role::join_temp);
    flow(join, tail, /*replace=*/true);
    pop_scope();
    return value::from_holder(join);
  }

  /// Whether a `|` stands anywhere in `test`.
  [[nodiscard]] static auto tests_alternatives(const pattern_test &test)
      -> bool {
    return test.kind == pattern_test::form::any_of ||
           std::ranges::any_of(test.parts, tests_alternatives);
  }

  /// Whether an arm's bindings are disjoint parts of the subject, as
  /// written: no `as` alias, `|`, `&` or array pattern.
  [[nodiscard]] static auto disjoint(const match_arm &arm) -> bool {
    if (arm.key != node_key::none) {
      return arm.disjoint;
    }
    return std::ranges::all_of(arm.alternatives, [](const auto &alt) {
      return disjoint_test(alt.test);
    });
  }

  [[nodiscard]] static auto disjoint_test(const pattern_test &test) -> bool {
    if (test.key != node_key::none) {
      return test.disjoint;
    }
    return std::ranges::all_of(test.parts, &disjoint_test);
  }

  /// Records the parts of an owned pattern that nothing binds but that still
  /// need a drop: a `_` or a `|` at a droppable position, and the droppable
  /// fields a struct pattern's `..` skips.
  auto record_leftovers(const pattern_test &test) -> void {
    // What a reference points at has another owner, which drops all of it.
    if (test.kind == pattern_test::form::deref) {
      return;
    }
    // The parts of an `any_of` test the same value, which it leaves whole.
    if (test.kind != pattern_test::form::any_of) {
      for (const auto &part : test.parts) {
        record_leftovers(part);
      }
    }
    if (test.key == node_key::none) {
      return;
    }
    switch (test.leaves) {
    case pattern_test::unbound::none:
      return;
    case pattern_test::unbound::whole:
      if (droppable(test.subject_type)) {
        cfg_.leftover_drops.insert(test.key);
      }
      return;
    case pattern_test::unbound::unnamed_fields: {
      const auto plan = facts_.drop_plans().find(test.subject_type);
      if (plan == facts_.drop_plans().end()) {
        return;
      }
      for (const auto &[name, type] : plan->second.droppable_fields) {
        if (!std::ranges::contains(test.named_fields, name)) {
          cfg_.leftover_drops.insert(test.key);
          return;
        }
      }
      return;
    }
    }
  }

  /// The type of a match's subject as written: without the `deref` steps
  /// the elaboration added.
  [[nodiscard]] static auto source_subject_type(const match_expr &m)
      -> type_id {
    const auto &path = m.subject.path;
    if (m.subject_derefs == 0 || m.subject_derefs > path.size()) {
      return m.subject.type();
    }
    const auto kept = path.size() - m.subject_derefs;
    return kept == 0 ? m.subject.root.type : path[kept - 1].type;
  }

  /// Whether matching hands the match the subject's value to own: its type
  /// is a value rather than a reference or view, and it is a fresh value,
  /// or a local or a field of one that some binding moves out of — not
  /// `self`, a capture or a global. A fresh value is owned even when no
  /// binding moves (`let _ = make()`), so the match drops it.
  [[nodiscard]] auto match_owns_subject(const match_expr &m,
                                        const resolved_place &subject,
                                        bool moves) const -> bool {
    const auto type = source_subject_type(m);
    if (!known(type) || type == semantic::k_error_type ||
        kind_of(type) == type_kind::ref_kind ||
        facts_.types().is_view(type)) {
      return false;
    }
    if (subject.kind != resolved_place::root::local) {
      return false;
    }
    const auto &root = cfg_.locals[subject.local];
    if (root.role != local_role::binding) {
      // A call result, constructor or literal is a fresh value, and so is a
      // field of one. What it lends, as in `*guard`, has another owner.
      return field_prefix(subject) == subject.steps.size();
    }
    return moves && subject.alias_name.empty();
  }

  auto eval_match(const match_expr &m) -> value {
    auto moves = false;
    auto names_parts = false;
    for (const auto &arm : m.arms) {
      for (const auto &alt : arm.alternatives) {
        for (const auto &b : alt.bindings) {
          moves = moves || takes_part(b);
          names_parts = names_parts || b.how == pattern_binding::mode::alias;
        }
      }
    }
    // A destructuring `let`'s temporaries end with its statement, before
    // the rest of the block its arm holds.
    const auto let_like = m.form == match_form::let_pattern;
    if (let_like) {
      open_temporaries(temporaries_.empty() ? node_key::none
                                            : temporaries_.back().key);
      if (m.subject.root.kind == place_root::origin::temporary &&
          m.subject.root.value != nullptr) {
        keep_with_let(*m.subject.root.value);
      }
    }
    auto subject = resolve(m.subject, /*hold_root_temporary=*/false);
    auto subject_value = value{};
    // A part of a temporary that no arm takes still goes to the match, which
    // drops it, unless the temporary's type has a `drop` of its own.
    const auto of_temporary =
        subject.kind == resolved_place::root::local &&
        cfg_.locals[subject.local].role != local_role::binding &&
        !subject.steps.empty() && movable(subject.type());
    const auto stays =
        of_temporary && !moves && move_blocker(subject, m.span).has_value();
    if (stays && !m.arms.empty()) {
      cfg_.lent_subjects.insert(m.arms.front().key);
    }
    const auto owns = !stays && match_owns_subject(m, subject, moves);
    if (subject.kind == resolved_place::root::local) {
      const auto movable_subject =
          moves && (movable(subject.type()) || hides_copy(m));
      if (movable_subject && subject.is_part()) {
        if (auto blocked = move_blocker(subject, m.span)) {
          emit(std::move(*blocked));
        }
      }
      const auto taken = (movable_subject || (of_temporary && owns)) &&
                         field_prefix(subject) == subject.steps.size();
      const auto accessed = access_place(
          subject, taken ? access_kind::move : access_kind::read, m.span,
          m.subject_key);
      if (taken && hides_copy(m)) {
        track_moves(subject, accessed);
      }
      if (bears(subject.type())) {
        subject_value.sources.push_back(subject.local);
      }
    } else if (subject.kind == resolved_place::root::capture) {
      if (moves && report_captures_ &&
          (movable(subject.type()) || hides_copy(m))) {
        emit(invalid_move_event{.span = m.span,
                                .reason = move_block::captured,
                                .place = spell(subject, subject.steps.size()),
                                .owner = subject.name});
      }
      access_place(subject, access_kind::read, m.span);
      subject_value = captured_value(subject, /*borrowed=*/false);
    } else if (subject.kind == resolved_place::root::global && moves &&
               (movable(subject.type()) || hides_copy(m)) &&
               report_captures_) {
      emit(static_write_event{.span = m.span,
                              .kind = static_write::move,
                              .name = subject.name,
                              .method = {}});
    }
    // `let {s, ..} = &make()`: the names borrow a value that lives in the
    // block, before them.
    const auto lends_temporary =
        let_like && names_parts && !owns &&
        subject.kind == resolved_place::root::local &&
        cfg_.locals[subject.local].role == local_role::temporary &&
        kind_of(source_subject_type(m)) == type_kind::ref_kind;
    if (lends_temporary) {
      subject_value.loans.push_back(new_loan(subject.local, /*is_mut=*/false,
                                             loan_origin::borrow, m.span));
    }
    if (let_like) {
      subject_value = close_temporaries(subject_value);
    }
    const auto held = new_temp(local_role::subject_temp);
    flow(held, subject_value, /*replace=*/true);
    if (let_like && owns && drop_reads(source_subject_type(m))) {
      // The parts no name takes, or the whole value when the pattern misses,
      // drop here, after the statement's temporaries.
      emit(use_event{.local = held});
    }

    const auto join = new_temp(local_role::join_temp);
    const auto end = new_block();
    auto let_owned = std::vector<local_id>{};
    for (std::size_t i = 0; i < m.arms.size(); ++i) {
      const auto &arm = m.arms[i];
      const auto is_last = i + 1 == m.arms.size();
      const auto body = new_block();
      const auto next = is_last ? end : new_block();
      if (is_last) {
        goto_block(body);
      } else {
        fork(body, next);
      }
      current_ = body;
      // A destructuring `let`'s arm holds the rest of its block, which is
      // still the block's scope: its bindings end with the block's other
      // names, in reverse order. They join the block's scope once the
      // match is built, so an `else` arm, which runs without them, does
      // not see them.
      const auto let_arm = let_like && i == 0;
      if (arm.guard != nullptr) {
        // What the guard changes, neither this arm's names nor the tests of
        // the arms after it would see.
        const auto lent = subject.kind != resolved_place::root::global;
        const auto matched =
            lent ? lend_part(subject, {}, k_unknown_type, loan_origin::guard,
                             local_role::subject_temp, m.span)
                       .second
                 : k_no_local;
        eval_guard(m, arm, subject, held, owns);
        if (lent) {
          emit(use_event{.local = matched});
          emit(use_event{.local = subject.local});
        }
        const auto guarded = new_block();
        fork(guarded, next);
        current_ = guarded;
      }
      push_scope(let_arm ? node_key::none : arm.body->key);
      if (context_.ends != nullptr) {
        if (let_arm) {
          // It holds the rest of the block, and is one scope with it.
          block_scopes_.insert_or_assign(
              arm.body.get(), scope_of_block(*open_blocks_.back().at));
        }
        const auto scope = scope_of_block(*arm.body);
        for (const auto &alternative : arm.alternatives) {
          for (const auto &b : alternative.bindings) {
            declared_in_.insert_or_assign(b.symbol, scope);
          }
        }
        fixed_block_ = is_fixed_arm(m, i) ? arm.body.get() : fixed_block_;
      }
      bind_arm(m, arm, subject, held, owns, lends_temporary);
      auto tail = eval_arm_body(*arm.body);
      flow(join, tail, /*replace=*/true);
      if (let_arm) {
        let_owned = std::move(scopes_.back().owned);
        scopes_.pop_back();
      } else {
        pop_scope();
      }
      goto_block(end);
      current_ = next;
    }
    if (m.arms.empty()) {
      goto_block(end);
    }
    current_ = end;
    if (!scopes_.empty()) {
      auto &owner = scopes_.back().owned;
      owner.insert(owner.end(), let_owned.begin(), let_owned.end());
    }
    // `or else`: the failure path drops what the operand held there.
    if (m.form == match_form::or_else && m.key != node_key::none &&
        droppable(source_subject_type(m))) {
      cfg_.unmatched_drops.insert(m.key);
    }
    return value::from_holder(join);
  }

  /// An arm body: its statements in the arm's scope, and a value written
  /// as an expression is a full expression of its own.
  auto eval_arm_body(const block &b) -> value {
    if (context_.ends == nullptr && b.statements.empty() &&
        b.result != nullptr && b.key == node_key::none) {
      return eval_full(*b.result);
    }
    return eval_block(b);
  }

  /// Evaluates an arm's guard. The guard sees the names the pattern binds,
  /// but the arm takes nothing until the guard holds: a name it will take
  /// stands for the part of the subject, which the guard may read. A subject
  /// the match owns has no other owner here, so a jump out of the guard drops
  /// it whole.
  auto eval_guard(const match_expr &m, const match_arm &arm,
                  const resolved_place &subject, local_id held, bool owns)
      -> void {
    push_scope(node_key::none);
    auto whole = subject;
    if (owns) {
      const auto type = source_subject_type(m);
      const auto owner =
          declare("<subject>", type, arm.span, droppable(type), arm.guard->key);
      bind_value(owner, value::from_holder(held));
      whole = resolved_place{};
      whole.local = owner;
      whole.name = cfg_.locals[owner].name;
      whole.root_type = type;
    }
    const auto &alt = arm.alternatives.front();
    for (const auto &b : alt.bindings) {
      if (b.how == pattern_binding::mode::copy) {
        declare_name(m, b, subject, held, /*whole=*/false, /*owned=*/false);
      } else {
        name_part(m, b, part_of(takes_part(b) ? whole : subject, b),
                  /*in_guard=*/true);
      }
    }
    static_cast<void>(eval_full(*arm.guard));
    if (owns) {
      access(whole.local, access_kind::move, arm.span);
    }
    pop_scope();
  }

  /// The part of `subject` that `b` names.
  [[nodiscard]] static auto part_of(resolved_place subject,
                                    const pattern_binding &b)
      -> resolved_place {
    for (const auto &step : b.path) {
      subject.steps.push_back(step_of(step));
    }
    return subject;
  }

  /// `part` of a subject the match takes. What a reference in the subject
  /// points at is not taken, and the reference is in `held` from here on, so
  /// a part behind one is reached from there and not from the moved value.
  [[nodiscard]] auto without_moved_owner(resolved_place part, local_id held)
      -> resolved_place {
    const auto through =
        std::ranges::find(part.steps, projection::step::deref, &step_info::kind);
    if (part.kind != resolved_place::root::local ||
        through == part.steps.end()) {
      return part;
    }
    const auto reference = new_temp(local_role::subject_temp);
    const auto type = through == part.steps.begin()
                          ? part.root_type
                          : std::prev(through)->type;
    cfg_.locals[reference].type = type;
    flow(reference, value::from_holder(held), /*replace=*/true);
    part.local = reference;
    part.root_type = type;
    part.steps.erase(part.steps.begin(), through);
    return part;
  }

  /// `b` as another name for `part` of the subject, which it borrows: the
  /// part cannot be changed or moved but through the name, for as long as the
  /// name is used.
  auto name_part(const match_expr &m, const pattern_binding &b,
                 resolved_place part, bool in_guard) -> void {
    auto aliased = std::move(part);
    aliased.alias_name.clear();
    aliased.alias_writable = b.writable && !in_guard;
    aliased.alias_span = b.span;
    aliased.alias_by_pattern = m.form != match_form::let_pattern;
    aliased.alias_below_ref = b.below_ref;
    aliased.alias_in_guard = in_guard;
    aliased.alias_taken_later = in_guard && takes_part(b);
    if (aliased.kind != resolved_place::root::global) {
      const auto [loan, holder] =
          lend_part(aliased, base_name(b.name), b.type, loan_origin::pattern,
                    local_role::binding, b.span);
      aliased.alias_loans.push_back(loan);
      aliased.alias_holder = holder;
      if (context_.ends != nullptr && !in_guard) {
        const auto total = m.subject.path.size() + b.path.size();
        for (const auto &guard : b.guards) {
          const auto scope =
              guard->by == borrow_guard::naming::place
                  ? scope_of_place(m.subject)
                  : guard->by == borrow_guard::naming::binding
                        ? declared_in_.at(b.symbol)
                        : pointer_scope(*guard);
          emit(guard_event{.guard = add_guard(*guard, aliased,
                                              total - guard->steps, loan,
                                              scope),
                           .if_kept = false});
        }
      }
    }
    symbols_.insert_or_assign(b.symbol, sym{.kind = sym::form::alias,
                                            .local = k_no_local,
                                            .alias = std::move(aliased),
                                            .capture = {}});
  }

  /// `b` as a local of its own.
  auto declare_name(const match_expr &m, const pattern_binding &b,
                    const resolved_place &subject, local_id held, bool whole,
                    bool owned) -> void {
    const auto local = declare(b.name, b.type, b.span, whole, b.key, owned);
    cfg_.locals[local].immutable = !b.writable;
    cfg_.locals[local].by_pattern =
        m.form != match_form::let_pattern || b.below_ref;
    const auto is_ref = [&](type_id type) -> bool {
      return kind_of(type) == type_kind::ref_kind;
    };
    cfg_.locals[local].copied_part =
        b.how == pattern_binding::mode::copy &&
        // `match &mut h` resolves to `h` itself, so the place as written is
        // asked too.
        (is_ref(m.subject.root.type) || is_ref(subject.root_type) ||
         std::ranges::any_of(subject.steps, is_ref, &step_info::type) ||
         std::ranges::any_of(b.path, is_ref, &projection::type));
    symbols_.insert_or_assign(b.symbol, sym{.kind = sym::form::local,
                                            .local = local,
                                            .alias = {},
                                            .capture = {}});
    bind_value(local, value::from_holder(held));
  }

  /// Declares an arm's bindings. Bindings that move parts of an owned
  /// subject own them; an arm whose bindings overlap owns the whole subject
  /// instead, and may bind only copies besides.
  auto bind_arm(const match_expr &m, const match_arm &arm,
                const resolved_place &subject, local_id held, bool owns,
                bool lends_temporary) -> void {
    if (arm.alternatives.empty()) {
      return;
    }
    const auto &alt = arm.alternatives.front();
    const auto takes_any = std::ranges::any_of(alt.bindings, takes_part);
    // An arm with a `|` that takes nothing keeps the subject whole until its
    // body has run.
    const auto is_disjoint =
        disjoint(arm) &&
        (takes_any ||
         std::ranges::none_of(arm.alternatives, [](const auto &a) {
           return tests_alternatives(a.test);
         }));
    const auto owned = owns && is_disjoint;
    if (owned) {
      for (const auto &a : arm.alternatives) {
        record_leftovers(a.test);
      }
    }
    if (owns && arm.key != node_key::none &&
        droppable(source_subject_type(m))) {
      cfg_.unmatched_drops.insert(arm.key);
    }
    // An alias of the whole value (`@some(_) as whole`) owns it; without
    // one, a `<subject>` local does.
    const auto is_owner = [&](const pattern_binding &b) -> bool {
      return !is_disjoint && takes_part(b) && b.path.empty();
    };
    const auto has_owner = std::ranges::any_of(alt.bindings, is_owner);
    const auto owns_whole = owns && !is_disjoint && !has_owner &&
                            droppable(source_subject_type(m)) &&
                            arm.key != node_key::none;
    if (owns_whole) {
      cfg_.owning_subjects.insert(arm.key);
      const auto whole = declare("<subject>", source_subject_type(m), arm.span,
                                 /*whole=*/true, arm.key);
      bind_value(whole, value::from_holder(held));
    }
    auto whole_is_taken = false;
    for (const auto &b : alt.bindings) {
      if (b.how == pattern_binding::mode::alias) {
        name_part(m, b,
                  takes_any && owns
                      ? without_moved_owner(part_of(subject, b), held)
                      : part_of(subject, b),
                  /*in_guard=*/false);
        if (lends_temporary) {
          stash(symbols_.at(b.symbol).alias.alias_holder,
                value::from_holder(held));
        }
        continue;
      }
      // An alias of the whole value (`@some(_) as whole`) owns it, but two
      // names for it (`a as b`) cannot.
      const auto takes =
          !is_disjoint && takes_part(b) && (b.hides_copy || movable(b.type));
      const auto takes_again =
          takes && (!b.path.empty() || std::exchange(whole_is_taken, true));
      if (takes_again) {
        emit(invalid_move_event{.span = b.span,
                                .reason = move_block::overlapping,
                                .place = b.name,
                                .owner = {}});
      }
      const auto whole = (owned && droppable(b.type)) || (owns && is_owner(b));
      declare_name(m, b, subject, held, whole, owned);
    }
  }

  auto eval_loop(const while_loop &loop) -> void {
    const auto head = new_block();
    goto_block(head);
    current_ = head;
    const auto depth = temporaries_.size();
    if (loop.condition != nullptr) {
      static_cast<void>(eval_full(*loop.condition));
    }
    const auto body = new_block();
    const auto exit = new_block();
    // A loop with no condition (`while let`, a `for` over an iterator)
    // leaves only through a `break`.
    if (loop.condition != nullptr) {
      fork(body, exit);
    } else {
      goto_block(body);
    }
    current_ = body;
    const auto step = loop.step != nullptr ? new_block() : head;
    scopes_.push_back(scope{.key = loop.body->key,
                            .owned = {},
                            .is_loop = true,
                            .continue_target = step,
                            .break_target = exit,
                            .temporary_depth = depth});
    if (loop_match(loop) != nullptr) {
      fixed_block_ = loop.body.get();
    }
    static_cast<void>(eval_block(*loop.body));
    pop_scope();
    if (loop.step != nullptr) {
      fixed_block_ = loop.step.get();
      goto_block(step);
      current_ = step;
      push_scope(loop.step->key);
      static_cast<void>(eval_block(*loop.step));
      pop_scope();
    }
    goto_block(head);
    current_ = exit;
  }

  // ------------------------------------------------------------------
  //  Statements.
  // ------------------------------------------------------------------

  /// Lowers a block's statements and result in the current scope.
  auto eval_block(const block &b) -> value {
    if (context_.ends == nullptr) {
      return eval_statements(b);
    }
    const auto scope = scope_of_block(b);
    const auto continues =
        !open_blocks_.empty() &&
        block_scopes_.at(open_blocks_.back().at) == scope;
    open_blocks_.push_back(open_block{
        .at = &b,
        .current = nullptr,
        .fixed = fixed_block_ == &b || is_for_block(b) || is_crew_block(b),
        .exit = exit_block(&b) != nullptr});
    if (!continues) {
      emit(semantic::ownership::scope_start_event{.scope = scope});
    }
    if (body_ == &b) {
      // A destructuring `let`'s arm holds the rest of the body.
      if (const auto *rest = rest_of(b); rest != nullptr) {
        body_ = rest;
      }
    }
    auto out = eval_statements(b);
    if (b.result != nullptr && rest_of(b) == nullptr) {
      const auto held = new_temp(local_role::join_temp);
      flow(held, out, /*replace=*/true);
      check_point(nullptr, check_points::point::where::result,
                  /*block_value=*/body_ != &b);
      emit(use_event{.local = held});
    }
    open_blocks_.pop_back();
    return out;
  }

  /// The block that holds what follows the destructuring `let` which ends
  /// `b`, if one does.
  [[nodiscard]] static auto rest_of(const block &b) -> const block * {
    const auto *last = b.result.get();
    if (last == nullptr && !b.statements.empty() &&
        b.statements.back()->kind == node_kind::expr_stmt) {
      last = static_cast<const expr_stmt &>(*b.statements.back()).value.get();
    }
    if (last == nullptr || last->kind != node_kind::match_expr) {
      return nullptr;
    }
    const auto &matched = static_cast<const match_expr &>(*last);
    return matched.form == match_form::let_pattern && !matched.arms.empty()
               ? matched.arms.front().body.get()
               : nullptr;
  }

  auto eval_statements(const block &b) -> value {
    auto open = false;
    for (const auto &s : b.statements) {
      if (!s->continues_statement || !open) {
        if (open) {
          static_cast<void>(close_temporaries());
        }
        if (context_.ends != nullptr) {
          check_point(s.get(), check_points::point::where::before);
          open_blocks_.back().current = s.get();
        }
        open_temporaries(s->key);
        open = true;
      }
      eval_stmt(*s);
    }
    if (open) {
      static_cast<void>(close_temporaries());
    }
    if (context_.ends != nullptr) {
      check_point(nullptr, check_points::point::where::before);
      open_blocks_.back().current = nullptr;
    }
    if (b.result == nullptr) {
      return {};
    }
    return eval_full(*b.result);
  }

  auto eval_stmt(const stmt &s) -> void {
    switch (s.kind) {
    case node_kind::let:
      eval_let(static_cast<const let &>(s));
      return;
    case node_kind::assign:
      eval_assign(static_cast<const assign &>(s));
      return;
    case node_kind::expr_stmt: {
      const auto &e = *static_cast<const expr_stmt &>(s).value;
      auto v = eval(e);
      if (droppable(e.type) ||
          (e.kind != node_kind::use && e.kind != node_kind::block &&
           e.kind != node_kind::if_expr && e.kind != node_kind::match_expr &&
           e.kind != node_kind::lambda)) {
        // A value computed and discarded is a temporary of its statement.
        static_cast<void>(hold_temporary(e, v));
      }
      return;
    }
    case node_kind::while_loop:
      eval_loop(static_cast<const while_loop &>(s));
      return;
    case node_kind::return_stmt: {
      const auto &j = static_cast<const jump &>(s);
      auto v = j.value != nullptr ? eval_full(*j.value) : value{};
      if (context_.ends != nullptr && j.value != nullptr) {
        flow(return_slot_, v, /*replace=*/true);
        return_point(j);
      }
      emit_return(v, s.key);
      start_unreachable();
      return;
    }
    case node_kind::break_stmt:
    case node_kind::continue_stmt: {
      const auto is_break = s.kind == node_kind::break_stmt;
      for (auto i = scopes_.size(); i > 0; --i) {
        if (scopes_[i - 1].is_loop) {
          if (s.key != node_key::none) {
            mark_jump(s.key, i - 1);
          }
          leave_scopes(i - 1);
          goto_block(is_break ? scopes_[i - 1].break_target
                              : scopes_[i - 1].continue_target);
          break;
        }
      }
      start_unreachable();
      return;
    }
    case node_kind::yield_stmt: {
      const auto &j = static_cast<const jump &>(s);
      if (j.value != nullptr) {
        // A yielded value outlives the body's locals, as a returned one
        // does.
        const auto yielded = eval_full(*j.value);
        if (yield_slot_ == k_no_local) {
          yield_slot_ = new_local("the yielded value", local_role::return_slot,
                                  k_unknown_type, source_span::dummy(), false);
        }
        flow(yield_slot_, yielded, /*replace=*/false);
      }
      if (j.suspension != node_key::none) {
        // Dropping the generator while it is suspended here resumes it
        // only to return.
        cancel_point(j.suspension);
      }
      return;
    }
    case node_kind::contract_check: {
      const auto &check = static_cast<const contract_check &>(s);
      if (check.condition != nullptr) {
        static_cast<void>(eval_full(*check.condition));
      }
      return;
    }
    case node_kind::borrow_end_check:
      eval_stmt(*static_cast<const borrow_end_check &>(s).check);
      return;
    default:
      return;
    }
  }

  /// After the value of `leave`, a statement of the innermost block.
  auto return_point(const jump &leave) -> void {
    auto &points = context_.ends->points;
    const auto &in = *open_blocks_.back().at;
    emit(semantic::ownership::check_point_event{
        .point = static_cast<std::uint32_t>(points.size()),
        .scope = scope_of_block(in)});
    points.push_back(
        check_points::point{.in = &in,
                            .at = &leave,
                            .form = check_points::point::where::returned});
  }

  /// A `for` loop calls `into_iter` itself, so an error about the value it
  /// took names the loop's move and no method.
  auto forget_loop_receiver(const call &made) -> void {
    if (made.args.empty() || cfg_.consumed_receivers.empty()) {
      return;
    }
    const auto &last = cfg_.consumed_receivers.back();
    if (last.span == made.args.front()->span) {
      cfg_.consumed_receivers.pop_back();
    }
  }

  auto eval_let(const let &l) -> void {
    auto v = value{};
    const std::string spelled = base_name(l.name);
    if (l.value != nullptr) {
      if (l.value->kind == node_kind::lambda) {
        v = eval_lambda(static_cast<const lambda &>(*l.value), &spelled);
      } else {
        if (!l.part_of_statement) {
          keep_with_let(*l.value);
        }
        v = eval(*l.value);
        // The loop's own call has the span of the loop, which a call written
        // in its head does not.
        if (spelled == "<for iterator>" &&
            l.value->kind == node_kind::call && l.value->span == l.span) {
          forget_loop_receiver(static_cast<const call &>(*l.value));
        }
      }
    }
    const auto local = declare(l.name, l.type, l.span, /*whole=*/true,
                               l.binding_key);
    cfg_.locals[local].immutable = !l.is_mut;
    if (context_.ends != nullptr) {
      declared_in_.insert_or_assign(l.symbol,
                                    scope_of_block(*open_blocks_.back().at));
    }
    if (l.value != nullptr && cfg_.locals[local].drop_reads) {
      cfg_.locals[local].drop_reads = false;
      note_drop_reads(local, *l.value);
    }
    if (spelled == "<for iterator>" || spelled == "<for container>") {
      // What a `for` loop iterates, held for the whole loop.
      cfg_.locals[local].role = local_role::loop_source;
    }
    symbols_.insert_or_assign(l.symbol, sym{.kind = sym::form::local,
                                            .local = local,
                                            .alias = {},
                                            .capture = {}});
    if (l.value != nullptr && l.value->kind == node_kind::call &&
        intrinsic_named(static_cast<const call &>(*l.value), "crew_new")) {
      // What the tasks spawned into the crew borrow, held until it ends.
      crews_.insert_or_assign(l.symbol, new_temp(local_role::crew_tasks));
    }
    if (l.value != nullptr) {
      bind_value(local, v);
      if (!l.is_mut && v.own != k_no_loan && is_shared_reference(l.type)) {
        // `let r = &v`: what `*r` holds is what `v` holds, and nothing
        // changes it while `r` borrows it.
        const auto inner = new_temp(local_role::call_temp);
        stash(inner, inside_of(v));
        referent_contents_.insert_or_assign(local, inner);
      }
    }
  }

  auto eval_assign(const assign &a) -> void {
    auto v = eval_opt(a.value.get());
    // The value waits for the target's subscripts, which run after it.
    const auto waits =
        a.value != nullptr && droppable(a.value->type) &&
        std::ranges::any_of(a.target.path, [&](const projection &step) {
          return step.subscript != nullptr && leaves(*step.subscript);
        });
    const auto waiting =
        waits ? hold_temporary(*a.value, v) : k_no_local;
    auto r = resolve(a.target);
    if (waits) {
      access(waiting, access_kind::move, a.value->span);
    }
    // A target reached through a raw pointer is the `machine` code's to
    // drop.
    const auto drops_old =
        !a.compound &&
        std::ranges::none_of(
            std::views::iota(std::size_t{0}, r.steps.size()),
            [&](std::size_t i) {
              return kind_of(type_before(r, i)) == type_kind::ptr_kind;
            });
    if (!check_write(r, static_write::assign, a.span, {},
                     /*projected_only=*/true)) {
      if (r.kind == resolved_place::root::capture) {
        // Nothing moves out of a capture, so it always holds a value.
        if (drops_old) {
          emit(assign_event{.key = a.key, .local = k_no_local});
        }
        access_place(r,
                     r.steps.empty() ? access_kind::write_whole
                                     : access_kind::write_part,
                     a.span);
        store_into_capture(r, v, a.span);
      }
      return;
    }
    if (a.value != nullptr && cfg_.locals[r.local].whole) {
      note_drop_reads(r.local, *a.value);
    }
    if (r.steps.empty()) {
      emit(assign_event{.key = a.key, .local = r.local});
      access(r.local, access_kind::write_whole, a.span);
      bind_value(r.local, v);
      return;
    }
    const auto prefix = field_prefix(r);
    const auto fields_only = prefix == r.steps.size();
    // A field of a local that owns its value is tracked by path; one reached
    // through a reference holds a value.
    if (drops_old) {
      emit(assign_event{.key = a.key,
                        .local = fields_only && cfg_.locals[r.local].owns
                                     ? target_of(r)
                                     : k_no_local});
    }
    if (fields_only) {
      access_place(r, a.compound ? access_kind::read : access_kind::write_whole,
                   a.span);
      if (a.compound) {
        access_place(r, access_kind::write_part, a.span);
      }
    } else {
      access_place(r, access_kind::write_part, a.span);
    }
    flow(r.local, v, /*replace=*/false);
    if (std::ranges::any_of(
            std::views::iota(std::size_t{0}, r.steps.size()),
            [&](std::size_t i) {
              return kind_of(type_before(r, i)) == type_kind::ptr_kind;
            })) {
      raw_store(v);
    }
    const auto derefs = reference_derefs(r);
    if (derefs > 0 && !v.empty()) {
      // A store through a reference reaches the storage it points at, one
      // level per reference the place dereferences.
      emit(store_event{.through = {r.local},
                       .loans = v.loans,
                       .sources = v.sources,
                       .strip = v.strip,
                       .depth = static_cast<std::uint32_t>(derefs),
                       .transitive = false,
                       .read_only = v.read_only,
                       .span = a.span});
    }
  }

  /// A write through a raw pointer: the graph does not know where the
  /// pointer points, so the value may land anywhere the body can write,
  /// which is every storage it was given a mutable way into.
  auto raw_store(const value &v) -> void {
    if (v.empty()) {
      return;
    }
    for (const auto storage : writable_storages_) {
      flow(storage, v, /*replace=*/false);
    }
  }

  /// A store into a captured place reaches the captured storage.
  auto store_into_capture(const resolved_place &r, const value &v,
                          source_span span) -> void {
    const auto place = captured_value(r, /*borrowed=*/true);
    if (place.sources.empty() || v.empty()) {
      return;
    }
    emit(store_event{.through = place.sources,
                     .loans = v.loans,
                     .sources = v.sources,
                     .strip = v.strip,
                     .depth = 0,
                     .transitive = true,
                     .read_only = v.read_only,
                     .span = span});
  }
};

} // namespace

auto ownership_graphs(const function &fn, const program_facts &facts,
                      graph_context *context) -> std::vector<function_cfg> {
  auto out = std::vector<function_cfg>{};
  if (fn.body == nullptr) {
    return out;
  }
  auto own = graph_context{};
  auto builder =
      graph_builder(facts, out, nullptr, context != nullptr ? *context : own);
  builder.build_function(fn);
  // The function's own graph first.
  std::ranges::rotate(out, out.end() - 1);
  return out;
}

namespace {

/// Reports a diagnostic found in a derived method at the `deriving` clause
/// that made it.
auto relocate(diagnostic d, source_span origin) -> diagnostic {
  for (auto &label : d.labels) {
    label.span = origin;
  }
  d.with_note("the method was generated by this type's `deriving` clause");
  return d;
}

} // namespace

namespace {

using semantic::ownership::graph_result;

/// One function the summaries are inferred for and the rules checked on.
struct unit {
  function *fn = nullptr;
  file_id_type file = 0;
  /// Its diagnostics are reported: its module is not skipped, and its file
  /// has no errors yet.
  bool report = false;
  /// A trait's default body, which every impl's copy is checked again for.
  bool trait_default = false;
};

/// Adds what `from` lets reach anything to `into`.
auto join_summary(function_summary &into, const function_summary &from)
    -> void {
  if (into.params.size() < from.params.size()) {
    into.params.resize(from.params.size());
  }
  for (std::size_t j = 0; j < from.params.size(); ++j) {
    into.params[j].result |= from.params[j].result;
    into.params[j].escapes |= from.params[j].escapes;
    into.params[j].by_reference = from.params[j].by_reference;
  }
  for (const auto &stored : from.stores) {
    const auto at = std::ranges::find_if(into.stores, [&](const auto &s) {
      return s.into == stored.into && s.from == stored.from;
    });
    if (at != into.stores.end()) {
      at->parts |= stored.parts;
    } else {
      into.stores.push_back(stored);
    }
  }
  std::ranges::sort(into.stores, [](const auto &a, const auto &b) {
    return std::pair{a.into, a.from} < std::pair{b.into, b.from};
  });
}

/// The summary `fn`'s signature allows.
auto declared_summary(const function &fn, const program_facts &facts,
                      bool rigid,
                      const function_summary *contract = nullptr)
    -> function_summary {
  auto scratch = std::vector<function_cfg>{};
  auto context = graph_context{};
  return graph_builder(facts, scratch, nullptr, context)
      .declared_summary(fn, rigid, contract);
}

/// The method of a trait that `fn` implements, and the summary its signature
/// allows.
struct trait_contract {
  std::string trait_name;
  function_summary allowed;
};

auto trait_contract_of(const function &fn, const program_facts &facts)
    -> std::optional<trait_contract> {
  const auto method = facts.impl_trait_methods().find(fn.decl);
  if (fn.decl == nullptr || method == facts.impl_trait_methods().end()) {
    return std::nullopt;
  }
  const auto signature = facts.trait_method_signatures().find(method->second);
  if (signature == facts.trait_method_signatures().end()) {
    return std::nullopt;
  }
  auto scratch = std::vector<function_cfg>{};
  auto context = graph_context{};
  auto allowed = graph_builder(facts, scratch, nullptr, context)
                     .trait_method_summary(signature->second.signature);
  if (!allowed.has_value() || allowed->params.size() != fn.params.size()) {
    return std::nullopt;
  }
  return trait_contract{.trait_name = signature->second.trait_name,
                        .allowed = *std::move(allowed)};
}

/// What a body shows its summary to be. A `machine` body moves memory
/// through raw pointers, which its graph does not follow, so it is held to
/// what its signature allows as well. That memory is typed: moving `T`
/// values between places of `T` moves what they hold, and the summary is
/// rigid in `T`. A value the body writes through a raw pointer is in the
/// graph (`raw_store`), whatever bound call made it.
auto inferred_summary(const unit &u, function_summary out,
                      const program_facts &facts) -> function_summary {
  if (u.fn->machine) {
    const auto contract = trait_contract_of(*u.fn, facts);
    join_summary(out, declared_summary(*u.fn, facts, /*rigid=*/true,
                                       contract.has_value() ? &contract->allowed
                                                            : nullptr));
  }
  return out;
}

/// What checking a unit's graphs found the last time the fixed point
/// built them. A unit is rebuilt whenever a summary it consulted grows, so
/// at the fixed point these are what the final summaries give.
struct unit_outcome {
  diagnostic_bag diagnostics = diagnostic_bag();
  std::set<node_key> escaping;
};

/// Infers every unit's summary: the least fixed point, starting from
/// summaries that let nothing reach anything and rechecking a function's
/// callers whenever its summary grows. `outcomes` holds each unit's
/// diagnostics and escaping closures under the final summaries.
///
/// Callees are inferred before their callers where the calls allow it: a
/// call asks for its callee (`graph_context::ensure`) before reading its
/// summary, so most units are built once. A unit whose callee grows later,
/// through recursion or an instance standing for its template, is queued
/// again.
class summary_inference {
public:
  summary_inference(const std::vector<unit> &units,
                    const program_facts &facts)
      : outcomes(units.size()), units_(units), facts_(facts),
        pending_(units.size(), true), active_(units.size(), false) {
    for (std::size_t i = 0; i < units_.size(); ++i) {
      const auto *decl = units_[i].fn->decl;
      if (decl == nullptr) {
        continue;
      }
      unit_of_.try_emplace(decl, i);
      table.insert_or_assign(decl, bottom(units_[i]));
      if (const auto *tmpl = units_[i].fn->template_decl; tmpl != nullptr) {
        instances_of_[tmpl].push_back(i);
      }
    }
  }

  /// Infers again the summaries of `changed`, whose graphs changed, and of
  /// every unit that read one of them, directly or through other callers.
  /// Their summaries start again from the bottom, so a summary that a
  /// change made smaller is smaller; the rest keep theirs.
  auto reset(const std::vector<std::size_t> &changed) -> void {
    auto work = changed;
    auto seen = std::set<std::size_t>(changed.begin(), changed.end());
    auto templates = std::set<const ast::func_decl *>{};
    const auto visit = [&](const ast::func_decl *decl) {
      for (const auto caller : dependents_[decl]) {
        if (seen.insert(caller).second) {
          work.push_back(caller);
        }
      }
    };
    while (!work.empty()) {
      const auto at = work.back();
      work.pop_back();
      const auto *decl = units_[at].fn->decl;
      if (decl == nullptr) {
        continue;
      }
      visit(decl);
      // An unbuilt template's summary is the union of its instances', so
      // each of them is inferred again with it.
      if (const auto *tmpl = units_[at].fn->template_decl;
          tmpl != nullptr && !unit_of_.contains(tmpl) &&
          templates.insert(tmpl).second) {
        visit(tmpl);
        for (const auto instance : instances_of_[tmpl]) {
          if (seen.insert(instance).second) {
            work.push_back(instance);
          }
        }
      }
    }
    for (const auto *decl : templates) {
      table.erase(decl);
    }
    for (const auto at : seen) {
      if (const auto *decl = units_[at].fn->decl; decl != nullptr) {
        table.insert_or_assign(decl, bottom(units_[at]));
      }
      pending_[at] = true;
    }
  }

  /// Builds every pending unit and every unit queued by a growth, until
  /// no summary grows.
  auto run() -> void {
    for (std::size_t i = 0; i < units_.size(); ++i) {
      if (pending_[i]) {
        process(i);
      }
    }
    while (!queue_.empty()) {
      const auto at = queue_.back();
      queue_.pop_back();
      if (pending_[at]) {
        process(at);
      }
    }
  }

  summary_table table;
  std::vector<unit_outcome> outcomes;
  /// The callees met only by their signature (`graph_context`).
  std::set<const ast::func_decl *> signature_summaries;

private:
  [[nodiscard]] auto bottom(const unit &u) const -> function_summary {
    auto out = function_summary{};
    for (const auto &p :
         declared_summary(*u.fn, facts_, /*rigid=*/true).params) {
      out.params.push_back(summary_param{
          .result = 0, .escapes = 0, .by_reference = p.by_reference});
    }
    return out;
  }

  auto ensure(const ast::func_decl *decl) -> void {
    if (const auto found = unit_of_.find(decl);
        found != unit_of_.end() && pending_[found->second] &&
        !active_[found->second]) {
      process(found->second);
    }
  }

  auto process(std::size_t at) -> void {
    pending_[at] = false;
    active_[at] = true;
    const auto &u = units_[at];
    auto context = graph_context{
        .summaries = &table, .consulted = {}, .lambdas = {},
        .ensure = [this](const ast::func_decl *decl) { ensure(decl); },
        .signature_summaries = &signature_summaries,
        .trait_default = u.trait_default};
    const auto graphs = ownership_graphs(*u.fn, facts_, &context);
    active_[at] = false;
    for (const auto *callee : context.consulted) {
      dependents_[callee].insert(at);
    }
    auto &outcome = outcomes[at];
    outcome.diagnostics = diagnostic_bag();
    outcome.escaping.clear();
    auto own = function_summary{};
    for (std::size_t g = 0; g < graphs.size(); ++g) {
      auto found = semantic::ownership::check_graph(
          graphs[g], facts_.types(), facts_.classes(), outcome.diagnostics,
          u.file);
      outcome.escaping.insert(found.escaping.begin(), found.escaping.end());
      if (g == 0) {
        own = std::move(found.summary);
      }
    }
    if (graphs.empty() || u.fn->decl == nullptr) {
      return;
    }
    auto summary = inferred_summary(u, std::move(own), facts_);
    auto &known = table.at(u.fn->decl);
    auto grown = known;
    join_summary(grown, summary);
    if (grown == known) {
      return;
    }
    known = std::move(grown);
    auto grew = std::vector<const ast::func_decl *>{u.fn->decl};
    // An instance of a template the emitter did not build stands for it: a
    // call in another template names the template.
    if (const auto *tmpl = u.fn->template_decl;
        tmpl != nullptr && !unit_of_.contains(tmpl)) {
      auto &shared = table[tmpl];
      auto widened = shared;
      join_summary(widened, summary);
      if (widened != shared) {
        shared = std::move(widened);
        grew.push_back(tmpl);
      }
    }
    for (const auto *decl : grew) {
      for (const auto caller : dependents_[decl]) {
        if (!pending_[caller]) {
          pending_[caller] = true;
          queue_.push_back(caller);
        }
      }
    }
  }

  const std::vector<unit> &units_;
  program_facts facts_;
  std::unordered_map<const ast::func_decl *, std::size_t> unit_of_;
  /// The units that are instances of each template, by its declaration.
  std::unordered_map<const ast::func_decl *, std::vector<std::size_t>>
      instances_of_;
  std::unordered_map<const ast::func_decl *, std::set<std::size_t>>
      dependents_;
  std::vector<bool> pending_;
  std::vector<bool> active_;
  std::vector<std::size_t> queue_;
};

/// Makes the borrow-or-move captures of each escaping closure moves
/// (ch. 16), and of every other copy of a generic lambda it is a copy of.
/// The core is the program's own, which `check_ownership` may change;
/// lowering reads the new modes. Returns whether any capture changed.
auto move_escaping_captures(const std::set<node_key> &escaping,
                            const graph_context &context) -> bool {
  // The generic lambdas an escaping closure is a copy of, by the key of the
  // lambda as written (`lambda::copy_of`), which its copies share.
  auto escaping_generics = std::set<node_key>{};
  for (const auto closure : escaping) {
    if (const auto found = context.lambdas.find(closure);
        found != context.lambdas.end() && found->second->copy_of.has_value()) {
      escaping_generics.insert(found->second->copy_of->generic);
    }
  }
  auto changed = false;
  for (const auto &[closure, lambda_node] : context.lambdas) {
    if (!escaping.contains(closure) &&
        !(lambda_node->copy_of.has_value() &&
          escaping_generics.contains(lambda_node->copy_of->generic))) {
      continue;
    }
    // The lambda is a node of the program `check_ownership` was given to
    // change; the graphs only read it.
    auto &made = const_cast<lambda &>(*lambda_node);
    for (auto &c : made.captures) {
      if ((c.how == capture::mode::borrow ||
           c.how == capture::mode::borrow_mut) &&
          follows_escape_rule(c)) {
        c.how = capture::mode::move;
        c.escapes = true;
        changed = true;
      }
    }
  }
  return changed;
}

/// How each capture of a template's lambdas and task blocks is taken, by
/// where the lambda is written and the captured name.
using capture_modes =
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::string>,
             std::pair<capture::mode, bool>>;

[[nodiscard]] auto capture_place(const lambda &made, const capture &c)
    -> capture_modes::key_type {
  return {made.span.start, made.span.end, base_name(c.from.root.name)};
}

/// Every lambda and task block of `fn`.
[[nodiscard]] auto lambdas_of(const function &fn, const program_facts &facts)
    -> std::unordered_map<node_key, const lambda *> {
  auto context = graph_context{};
  static_cast<void>(ownership_graphs(fn, facts, &context));
  return std::move(context.lambdas);
}

/// Gives each instance's captures the modes of its template, whose body is
/// what the check read. The template borrows a captured value of type `T`
/// unless a bound says it is `copy`, and moves it if the closure escapes. An
/// instance with a `copy` type for `T` would copy the value instead, and none
/// would know of the escape. Returns the instances that changed.
auto share_capture_modes(const std::vector<module *> &modules,
                         const program_facts &facts)
    -> std::set<const function *> {
  auto templates = std::unordered_map<const function *, capture_modes>{};
  auto changed = std::set<const function *>{};
  for (auto *module : modules) {
    for (const auto &held : module->functions) {
      const auto *tmpl = held->instance_of;
      if (held->body == nullptr || tmpl == nullptr || !held->has_captures ||
          tmpl->checked_per_instance || tmpl->ownership_per_instance) {
        continue;
      }
      auto [found, added] = templates.try_emplace(tmpl);
      if (added) {
        for (const auto &[key, made] : lambdas_of(*tmpl, facts)) {
          for (const auto &c : made->captures) {
            // The copies of a generic lambda share a place and their modes.
            found->second.insert_or_assign(capture_place(*made, c),
                                           std::pair{c.how, c.escapes});
          }
        }
      }
      for (const auto &[key, made] : lambdas_of(*held, facts)) {
        // The instance is a function of the program `check_ownership` was
        // given to change; the graphs only read it.
        for (auto &c : const_cast<lambda &>(*made).captures) {
          const auto mode = found->second.find(capture_place(*made, c));
          if (mode == found->second.end()) {
            continue;
          }
          const auto [how, escapes] = mode->second;
          const auto borrows = how == capture::mode::borrow ||
                               how == capture::mode::borrow_mut;
          if ((borrows && c.how == capture::mode::copy) ||
              (escapes && !c.escapes)) {
            c.how = how;
            c.escapes = escapes;
            changed.insert(held.get());
          }
        }
      }
    }
  }
  return changed;
}

[[nodiscard]] auto shared_reference(type_id type, const program_facts &facts)
    -> bool {
  if (facts.types().is_unknown(type)) {
    return false;
  }
  const auto &e = facts.types().entry(type);
  return e.kind == type_kind::ref_kind && !e.is_mut;
}

/// Whether the impl method `fn`'s summary stays within what its trait's
/// signature lets a call through a bound assume; reports it if not.
auto check_trait_fit(const unit &u, const function_summary &summary,
                     const program_facts &facts, diagnostic_bag &diag)
    -> void {
  const auto contract = trait_contract_of(*u.fn, facts);
  if (!contract.has_value() ||
      contract->allowed.params.size() != summary.params.size()) {
    return;
  }
  const auto &allowed = contract->allowed;
  // A part of an argument the trait passes by value is all of it.
  const auto fits = [&](std::size_t j, std::uint8_t parts,
                        std::uint8_t permitted) {
    if (!allowed.params[j].by_reference && permitted != 0) {
      return true;
    }
    return (parts & ~permitted) == 0;
  };
  const auto name = [&](std::size_t j) -> std::string {
    return j < u.fn->params.size() ? base_name(u.fn->params[j].name)
                                   : std::string("an argument");
  };
  auto problem = std::optional<std::string>{};
  for (std::size_t j = 0; j < summary.params.size() && !problem; ++j) {
    if (!fits(j, summary.params[j].result, allowed.params[j].result)) {
      problem = std::format(
          "`{}` returns a borrow of what `{}` points at, but the signature in "
          "trait `{}` lets the result borrow only what `{}` holds",
          u.fn->declared_name, name(j), contract->trait_name, name(j));
    } else if (!fits(j, summary.params[j].escapes,
                     allowed.params[j].escapes)) {
      problem = std::format(
          "`{}` starts a task with `spawn()` that borrows `{}`, which the "
          "signature in trait `{}` does not allow",
          u.fn->declared_name, name(j), contract->trait_name);
    }
  }
  for (const auto &stored : summary.stores) {
    if (problem.has_value()) {
      break;
    }
    // Only a lock, channel or watch changes through a `&`. A template that
    // calls through a bound does not see that store; an instance whose
    // types hold such a handle is checked on its own (`check_ownership`).
    // A call through a bound takes it that `self` may store what it holds in
    // another part of itself (`add_self_stores`).
    if (stored.into == stored.from) {
      continue;
    }
    if (stored.into < u.fn->params.size() &&
        shared_reference(u.fn->params[stored.into].type, facts)) {
      continue;
    }
    const auto permitted = std::ranges::find_if(
        allowed.stores, [&](const auto &s) {
          return s.into == stored.into && s.from == stored.from;
        });
    if (!fits(stored.from, stored.parts,
              permitted != allowed.stores.end() ? permitted->parts
                                                 : std::uint8_t{0})) {
      problem = std::format(
          "`{}` stores a borrow from `{}` where `{}` points, which the "
          "signature in trait `{}` does not allow",
          u.fn->declared_name, name(stored.from), name(stored.into),
          contract->trait_name);
    }
  }
  if (!problem.has_value()) {
    return;
  }
  auto d = diagnostic(diagnostic_level::error, *problem, u.file);
  d.with_label(u.fn->span, "the method is declared here");
  d.with_note(std::format(
      "code generic over `{0}` calls this method through a bound (`where T: "
      "{0}`), and knows only the trait's signature: a result typed by a type "
      "parameter borrows only what the arguments hold, never the arguments "
      "themselves",
      contract->trait_name));
  d.with_help("return a value the arguments hold, or a copy, rather than a "
              "borrow of the argument itself");
  diag.emit(d);
}

/// Whether the body of `fn` has a handle to a lock, channel or watch that can
/// hold a borrow.
auto uses_cells(const function &fn, const program_facts &facts) -> bool {
  auto context = graph_context{};
  return std::ranges::any_of(
      ownership_graphs(fn, facts, &context), [](const function_cfg &cfg) {
        return std::ranges::any_of(
            cfg.loans, [](const loan_info &loan) { return loan.cell; });
      });
}

} // namespace

auto settle_escaping_captures(function &fn, const program_facts &facts)
    -> void {
  if (!fn.has_captures) {
    return;
  }
  for (;;) {
    auto context = graph_context{};
    const auto graphs = ownership_graphs(fn, facts, &context);
    auto escaping = std::set<node_key>{};
    // What is wrong with the function is reported by `check_ownership`.
    auto unreported = diagnostic_bag{};
    for (const auto &graph : graphs) {
      const auto found = semantic::ownership::check_graph(
          graph, facts.types(), facts.classes(), unreported, file_id_type{0});
      escaping.insert(found.escaping.begin(), found.escaping.end());
    }
    if (!move_escaping_captures(escaping, context)) {
      return;
    }
  }
}

auto check_ownership(emitted_program &program,
                     const program_facts &facts, diagnostic_bag &diag,
                     std::vector<bool> &file_has_errors,
                     unsigned skip_from_fileid) -> summary_table {
  // Each declaration is checked once: as its template when it has one. An
  // instance has the template's body with its parameters substituted. An
  // implicit generic is the exception (`function::ownership_per_instance`).
  auto units = std::vector<unit>{};
  // The `static def`s are checked with the run-time functions: a `str` one
  // returns must not borrow what its body drops, wherever the body runs.
  auto checked_modules = std::vector<module *>{};
  auto default_modules = std::set<const module *>{};
  for (const auto &module : program.trait_default_modules) {
    default_modules.insert(module.get());
  }
  // A trait's default bodies go first, so that a mistake in one is reported
  // for the trait and not for the types that use it.
  for (const auto *list : {&program.trait_default_modules, &program.modules,
                           &program.compile_time_modules}) {
    for (const auto &module : *list) {
      checked_modules.push_back(module.get());
    }
  }
  for (auto *module : checked_modules) {
    const auto file = module->file_id.value_or(file_id_type{0});
    const auto report =
        module->file_id.has_value() &&
        static_cast<unsigned>(file) < skip_from_fileid &&
        !(static_cast<std::size_t>(file) < file_has_errors.size() &&
          file_has_errors[static_cast<std::size_t>(file)]);
    for (const auto &held : module->functions) {
      if (held->body == nullptr) {
        continue;
      }
      // An implicit generic is checked per instance (chapter 4): its
      // template is inferred, for the calls that name it, but not reported,
      // and each instance is checked on its own.
      const auto per_instance = [](const function &f) -> bool {
        return f.checked_per_instance || f.ownership_per_instance;
      };
      if (held->instance_of != nullptr && !per_instance(*held->instance_of)) {
        continue;
      }
      units.push_back(unit{.fn = held.get(),
                           .file = file,
                           .report = report && !per_instance(*held),
                           .trait_default = default_modules.contains(module)});
    }
    // A lambda that a static holds has a body to check.
    for (const auto &global : module->statics) {
      if (global.value() != nullptr) {
        units.push_back(
            unit{.fn = global.init.get(), .file = file, .report = report});
      }
    }
  }
  static_cast<void>(share_capture_modes(checked_modules, facts));
  // A template cannot see that a type parameter stands for a handle to a
  // lock, channel or watch, whose clones share what one of them stores. An
  // instance that has one is checked too, for what its template missed.
  auto instances = std::set<const function *>{};
  if (std::ranges::any_of(facts.classes().cell_types, [&](type_id type) {
        return facts.shapes().contains(type);
      })) {
    for (auto *module : checked_modules) {
      const auto file = module->file_id.value_or(file_id_type{0});
      const auto report =
          module->file_id.has_value() &&
          static_cast<unsigned>(file) < skip_from_fileid &&
          !(static_cast<std::size_t>(file) < file_has_errors.size() &&
            file_has_errors[static_cast<std::size_t>(file)]);
      for (const auto &held : module->functions) {
        if (held->body == nullptr || held->instance_of == nullptr ||
            held->instance_of->checked_per_instance ||
            held->instance_of->ownership_per_instance ||
            !uses_cells(*held, facts)) {
          continue;
        }
        instances.insert(held.get());
        units.push_back(
            unit{.fn = held.get(), .file = file, .report = report});
      }
    }
  }
  auto inference = summary_inference(units, facts);
  inference.run();
  // A closure that escapes moves what it would borrow (ch. 16). Changing
  // its captures changes its function's graphs, so that function's summary
  // and its callers' are inferred again.
  for (;;) {
    auto changed = std::vector<std::size_t>{};
    for (std::size_t i = 0; i < units.size(); ++i) {
      if (inference.outcomes[i].escaping.empty()) {
        continue;
      }
      auto context = graph_context{.summaries = &inference.table,
                                   .consulted = {}, .lambdas = {},
                                   .ensure = {},
                                   .trait_default = units[i].trait_default};
      static_cast<void>(ownership_graphs(*units[i].fn, facts, &context));
      if (move_escaping_captures(inference.outcomes[i].escaping, context)) {
        changed.push_back(i);
      }
    }
    if (changed.empty()) {
      break;
    }
    const auto shared = share_capture_modes(checked_modules, facts);
    for (std::size_t i = 0; i < units.size(); ++i) {
      if (shared.contains(units[i].fn) &&
          !std::ranges::contains(changed, i)) {
        changed.push_back(i);
      }
    }
    inference.reset(changed);
    inference.run();
  }
  auto &table = inference.table;
  auto &outcomes = inference.outcomes;
  program.signature_summaries.clear();
  for (const auto *decl : inference.signature_summaries) {
    program.signature_summaries.push_back(decl->name);
  }
  std::ranges::sort(program.signature_summaries);
  auto seen = std::set<std::tuple<file_id_type, std::string, std::uint32_t>>{};
  // The program's blocks an error in the library was laid at already.
  auto blamed = std::set<std::tuple<file_id_type, std::uint32_t, std::string>>{};
  // The templates with errors, which their instances would repeat.
  auto rejected = std::set<const function *>{};
  for (std::size_t i = 0; i < units.size(); ++i) {
    const auto &u = units[i];
    if (!u.report ||
        (instances.contains(u.fn) && rejected.contains(u.fn->instance_of))) {
      continue;
    }
    const auto errors_before = diag.error_count();
    auto &local = outcomes[i].diagnostics;
    if (u.fn->decl != nullptr) {
      if (const auto found = table.find(u.fn->decl); found != table.end()) {
        check_trait_fit(u, found->second, facts, local);
      }
    }
    for (auto &d : local.diagnostics()) {
      const auto start = d.labels.empty() ? 0U : d.labels.front().span.start;
      if (!seen.emplace(u.file, d.message, start).second) {
        continue;
      }
      auto placed = u.fn->derived_from.has_value()
                        ? relocate(std::move(d), *u.fn->derived_from)
                        : d;
      if (const auto *cause = semantic::find_override(
              placed, facts.overrides(), /*untouched_code=*/false)) {
        if (!blamed.emplace(cause->program_file, cause->block.start,
                            cause->method)
                 .second) {
          continue;
        }
        placed = semantic::explain_override(placed, *cause);
      }
      diag.emit(semantic::with_instantiation_notes(
          placed, facts.sites_of(u.fn->decl)));
    }
    if (diag.error_count() > errors_before) {
      rejected.insert(u.fn);
    }
    if (diag.error_count() > errors_before &&
        static_cast<std::size_t>(u.file) < file_has_errors.size()) {
      file_has_errors[static_cast<std::size_t>(u.file)] = true;
    }
  }
  if (diag.error_count() == 0) {
    for (auto *list : {&program.modules, &program.compile_time_modules}) {
      for (const auto &module : *list) {
        for (const auto &held : module->functions) {
          check_borrow_ends(*held, facts, &table);
        }
        for (const auto &global : module->statics) {
          if (global.init != nullptr) {
            check_borrow_ends(*global.init, facts, &table);
          }
        }
      }
    }
    for (const auto &held : program.held_errors) {
      diag.emit(held);
      if (static_cast<std::size_t>(held.file_id) < file_has_errors.size()) {
        file_has_errors[static_cast<std::size_t>(held.file_id)] = true;
      }
    }
  }
  return std::move(table);
}

} // namespace cinder::core
