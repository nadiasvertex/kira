#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "src/parser/ast.h"
#include "src/parser/source_location.h"
#include "src/semantic/checker_facts.h"

/// The control-flow graph the ownership checker (`check_graph`) runs its
/// dataflow over. One `function_cfg` is built per function, lambda or task
/// body, from the typed core (`core::ownership_graphs`), and records — in
/// evaluation order — every event that matters to ownership: each access to
/// a local (read, move, borrow, write, end of scope) and each flow of
/// borrows from one holder to another.
///
/// The model is deliberately small:
///
///   * A **loan** is one borrow of a local: an explicit `&`/`&mut`, the
///     implicit autoref of an argument or receiver, a `slice`/`cell` view
///     made by indexing, or a closure's `&`/`&mut` capture.
///   * A **holder** is any local — a user binding or a compiler temporary —
///     whose value carries loans. `flow_event`s say which loans a holder
///     receives, directly or by copying another holder's.
///   * A loan is **live** wherever some holder carrying it is live (will be
///     used again, or dropped when its drop may read what it borrows:
///     `local_info::drop_reads`). No lifetime annotations are needed: a loan
///     lasts exactly as long as the values that carry it.
///
/// Every access is then checked against the live loans of the local it
/// touches, with one conflict table (`check_ownership`), and moves are
/// tracked by a forward "maybe moved" pass over the same graph.
namespace cinder::semantic::ownership {

using local_id = std::uint32_t;
using loan_id = std::uint32_t;
using block_id = std::uint32_t;

inline constexpr auto k_no_loan = std::numeric_limits<loan_id>::max();
inline constexpr auto k_no_local = std::numeric_limits<local_id>::max();
inline constexpr auto k_no_param = std::numeric_limits<std::uint32_t>::max();

/// What a local stands for — used to choose how a diagnostic describes the
/// value that still holds a borrow.
enum class local_role : std::uint8_t {
  binding,      ///< A parameter or `let`/`var`/pattern binding the user named.
  loop_source,  ///< What a `for` loop iterates; held for the whole loop.
  call_temp,    ///< What a call or aggregate holds while it is evaluated.
  join_temp,    ///< The value an `if`/`match`/block expression produces.
  subject_temp, ///< A `match`/`if let`/destructuring subject.
  return_slot,  ///< The value the function returns.
  parameter_storage, ///< Caller storage a parameter or capture reaches: its
                     ///< tokens are rooted here, and it is live after the
                     ///< body exits, so a borrow stored into it outlives the
                     ///< body's locals.
  spawned_tasks, ///< What tasks started with `spawn()` outside a `crew`
                 ///< borrow: they may still run after this body returns.
  field_path,   ///< A field of an owning local reached through fields only
                ///< (`j.output`, `j.a.b`), tracked so a partial move of it
                ///< is known. Its `parent` is the path one field shorter.
  crew_tasks,   ///< What the tasks spawned into a `crew` borrow; held until
                ///< the crew ends.
  shared_cell,  ///< What the handles of one lock, channel or watch share:
                ///< a call that gives such a handle makes one. Every handle
                ///< carries a loan of it (`loan_info::cell`), so what is
                ///< stored through one is held by all of them. Its `type` is
                ///< the call's, and its `span` the call.
  temporary,    ///< A value that is not a place, stored so it can be
                ///< borrowed (`&make()`, `make().len()`). It is dropped at
                ///< the end of its statement (ch. 17, When drops run).
};

struct local_info {
  std::string name{}; ///< The user's spelling; for a temporary, a description.
  local_role role = local_role::binding;
  type_id type = k_unknown_type;
  source_span span = source_span::dummy();
  /// Moving it transfers ownership, so a later use is a use-after-move.
  /// False for `copy` types (ch. 14) and anything whose type is unknown.
  bool movable = false;
  /// `movable` only because the value is, or holds, a `some A` that does not
  /// promise `copy`, while the type behind it is `copy` (ch. 24).
  bool hides_copy = false;
  /// Owns its value, so a field may be moved out of it: a `let`/`var`
  /// binding, a parameter other than a lent `self`, or a pattern binding that
  /// owns what it binds. A binding that only borrows its value (a lent
  /// `self`, a reference, a loop variable over a collection) does not.
  bool owns = false;
  /// For a `field_path` local, the local it is a field of; `k_no_local`
  /// otherwise.
  local_id parent = k_no_local;
  /// The `field_path` locals one field below this one.
  std::vector<local_id> children{};
  /// Bound whole — by a plain `let`/`var name`, or a parameter that is a
  /// single name — so it owns its value outright. A pattern binding may
  /// instead alias part of its subject (partial moves are not tracked), so
  /// dropping it at scope exit could drop storage something else still owns.
  bool whole = false;
  /// A temporary that a `let` borrows, which ends with the block (ch. 17).
  bool ends_with_block = false;
  /// The declaration that binds it — a `let`/`var` binding pattern, a `var`
  /// statement, or a single-name parameter's pattern — where lowering can
  /// set its drop flag (`hir::compute_drop_schedule`) and find the local
  /// again (`hir::lowerer` declares the same key). A pattern binding is
  /// declared by `pattern_binding::key`, a `<for iterator>` by its `let`'s
  /// `binding_key`, a `<subject>` by its arm's key, a temporary that needs a
  /// drop by the expression whose value it holds. `none` for any other
  /// temporary and for a `field_path` local.
  node_key node = node_key::none;
  /// Bound with `let`, so nothing may change it in place: no `&mut` of it
  /// and no `mut self` call on it, unless the change lands behind a
  /// reference or pointer it holds (ch. 3).
  bool immutable = false;
  /// Immutable because a `match`, `if let`, `while let` or `for` pattern
  /// binds it, rather than a `let`.
  bool by_pattern = false;
  /// A name a pattern gives to a copy of a part it reached through a
  /// reference: changing it would not change the part.
  bool copied_part = false;
  /// A `parameter_storage` local that stands for a capture of the enclosing
  /// function's value rather than for a parameter, or a `binding` that
  /// stands for a value a closure owns in its environment: worded so in
  /// diagnostics.
  bool capture = false;
  /// Dropping the value may read through a borrow it holds: the drop of a
  /// type inside it can (`core::graph_builder::drop_reads`), or the type is
  /// not known. The local's loans then last until it drops, not only until
  /// its last use. For a `field_path`, the same of that part.
  bool drop_reads = false;
  /// With `drop_reads`: still true once every part that has a `field_path`
  /// local of its own has been moved out.
  bool drop_reads_rest = false;
};

/// How a loan was made — used only to word diagnostics.
enum class loan_origin : std::uint8_t {
  borrow,   ///< An explicit `&`/`&mut`, or an argument's implicit autoref.
  receiver, ///< A method receiver's implicit autoref.
  view,     ///< A `slice`/`cell` view made by indexing.
  capture,  ///< A closure's `&`/`&mut` capture-list entry.
  pattern,  ///< A name a pattern gives to a part it cannot move.
  guard,    ///< A match's subject, while the guard of one of its arms runs.
};

struct loan_info {
  local_id root = 0;
  bool is_mut = false;
  /// A two-phase receiver reservation: shared while the call's arguments are
  /// evaluated, but a real `&mut` of the receiver — so it conflicts as a
  /// shared loan and reports as a mutable one.
  bool reserved_mut = false;
  loan_origin origin = loan_origin::borrow;
  /// A `capture` loan a lambda took by the borrow-or-move rule (ch. 16): no
  /// capture list, or a bare `name` entry, rather than `&name`/`&mut name`.
  /// When the closure escapes, the capture moves instead.
  bool implicit = false;
  /// A `capture` loan only: the closure it was taken for
  /// (`core::lambda::closure_key`).
  node_key closure = node_key::none;
  source_span span = source_span::dummy();
  /// A `capture` loan only: the name of the closure the capture was made
  /// for, when a `let` binds it. A value that later carries the loan (the
  /// result of a call the closure was passed to) is not the closure, so a
  /// conflict names the closure by this.
  std::string carrier{};
  /// A token for parameter `param` (`function_cfg::parameters`): what the
  /// caller's argument carries. Its `root` is the parameter's
  /// `parameter_storage` local. An `identity` token is the reference the
  /// argument is (the caller's place it points at); any other token is the
  /// borrows that place, or a by-value argument, holds. Function summaries
  /// are read off which tokens reach the result and each parameter's
  /// storage (`summary_of`).
  std::uint32_t param = k_no_param;
  bool identity = false;
  /// Made by borrowing a place reached through a reference and then a `&`
  /// (`&self.src[i]` with `src: &list[T]`): it borrows what the parameter's
  /// referent points at, not the referent itself. Through a `&mut` in place of
  /// the `&` it depends on the referent as well, which holds that `&mut`.
  bool deep = false;
  /// Of a place reached through a reference or a view: it borrows
  /// what that points at, so it may outlive the variable that holds it
  /// (`access_event::variable_only`).
  bool beyond = false;
  /// Rooted at storage the handles of a lock, channel or watch share: a
  /// `shared_cell`, or a parameter or capture that holds such a handle. A
  /// store reaches it through a `&` of the handle too, and what a
  /// `shared_cell` holds is held by whatever carries the loan.
  bool cell = false;
};

enum class access_kind : std::uint8_t {
  read,          ///< Reads or copies the value; ownership stays put.
  move,          ///< Transfers ownership out of the local.
  borrow_shared, ///< Makes a `&` loan of it.
  borrow_mut,    ///< Makes a `&mut` loan of it.
  write_part,    ///< Writes into it: a field, element, or compound assignment.
  write_whole,   ///< Replaces its whole value (`x = ...`), reinitializing it.
  storage_dead,  ///< Its scope ends; nothing may still borrow it.
};

/// An access to `local`. `exempt` is a loan this access is allowed to
/// coexist with — the reservation a two-phase receiver's activation turns
/// into a real `&mut`.
struct access_event {
  local_id local = 0;
  access_kind kind = access_kind::read;
  source_span span = source_span::dummy();
  loan_id exempt = k_no_loan;
  /// Loans of parts of `local` this access does not touch: the names a
  /// pattern gives to other parts, and the names it goes through itself.
  std::vector<loan_id> apart{};
  /// The access touches only part of `local` (a field, element, or what it
  /// points at). It conflicts with `local`'s loans as usual, but a move does
  /// not move `local` itself, and only a move of `local` itself makes it a
  /// use after move. A part reached through fields alone is also accessed as
  /// its own `field_path` local.
  bool projected = false;
  /// `storage_dead` only: the local holds a reference or a view.
  /// Its variable ends, and what it points at does not, so a loan that is
  /// `loan_info::beyond` it stays good.
  bool variable_only = false;
  /// For a move, the expression whose evaluation moves the value (the
  /// place expression, a struct literal's shorthand field, or the lambda
  /// that captures it): where lowering clears a drop flag.
  node_key node = node_key::none;
  /// A move into a copy of a generic lambda: the copy, which names the uses
  /// that made it and the copy before it.
  const generic_lambda_copy *generic_copy = nullptr;
  /// The read is an invariant's check after a write to a part of the place:
  /// the type that has the invariant.
  std::optional<type_id> invariant_of{};
};

/// Why a value cannot be moved out of a place (ch. 14, Moving out of places).
enum class move_block : std::uint8_t {
  element,       ///< `xs[i]`: the collection still owns it.
  pattern_name,  ///< `a` in `let (a, _) = &o`: the name borrows the part.
  element_call,  ///< `xs.index_at(i)`: it copies the element out. `place` is
                 ///< its type.
  deref,         ///< `*r`: it is behind a pointer or reference.
  through_deref, ///< `h.x` found through `deref()`: only lent by the handle.
  borrowed,      ///< The root only borrows its value (`self`, a reference).
  own_drop,      ///< A field of a type with its own `drop`.
  fill,          ///< `[v; n]` duplicates `v`, which is not `copy`.
  overlapping, ///< A non-`copy` name bound by a pattern whose bindings overlap.
  captured,    ///< A closure's capture: the closure keeps it between calls.
  guard, ///< A name in its arm's guard: the arm takes it once the guard holds.
};

/// A by-value use of a non-`copy` place the rules forbid moving out of.
/// `place` spells the place up to the part that blocks the move; `owner` is
/// the root name, or for `own_drop` the type that implements `drop`.
struct invalid_move_event {
  source_span span = source_span::dummy();
  move_block reason = move_block::element;
  std::string place;
  std::string owner;
};

/// `dest` receives `loans`, plus every loan the `sources` hold right now.
/// With `replace`, whatever `dest` held before is discarded (a whole new
/// value); without it, the loans are added (a field or element store). A
/// value read from behind a parameter's reference (`p.x` with `p: &T`) is
/// stored where that reference points, so it is not the reference: it does
/// not carry the `identity` token of the `strip` storage.
struct flow_event {
  local_id dest = 0;
  std::vector<loan_id> loans;
  std::vector<local_id> sources;
  bool replace = false;
  local_id strip = k_no_local;
  /// The value's type has no `&mut` or mutable view in it, so nothing it
  /// holds can be written through it: `iter(&xs)` holds what `xs` holds, but
  /// only behind the `&`.
  bool read_only = false;
};

/// A store into the storage a value points at, through references: `*r =
/// v`, `r.f = v` with `r` a reference, or what a callee stores through an
/// argument (`function_summary::stores`). The targets are found from the
/// loans the `through` holders carry: the roots of their `&mut` loans, then
/// the roots of those roots' `&mut` loans, `depth` times (one level per
/// reference the written place dereferences), or with `transitive` as far
/// as they reach. Every holder and target receives `loans` plus what the
/// `sources` carry (`strip` as for a flow), except loans rooted at a
/// target: a store never makes storage borrow itself.
struct store_event {
  std::vector<local_id> through;
  std::vector<loan_id> loans;
  std::vector<local_id> sources;
  local_id strip = k_no_local;
  std::uint32_t depth = 0;
  bool transitive = false;
  /// The callee has only a `&` of what `through` holds, so the store reaches
  /// no storage but what the handles of a lock, channel or watch share.
  bool shared = false;
  /// As `flow_event::read_only`, of the value stored.
  bool read_only = false;
  source_span span = source_span::dummy();
};

/// A use of a temporary holder with no access of its own — the point a call
/// runs, or a loop asks its source for the next element. Keeps the holder,
/// and so its loans, live up to here.
struct use_event {
  local_id local = 0;
};

/// A point where scopes end, just before their locals' `storage_dead`
/// accesses — what drop scheduling (`hir::compute_drop_schedule`) reads.
/// `key` names the exit the way `hir::lowerer` does: the key of the block
/// (or function) whose scope closes normally, or of the
/// `return`/`break`/`continue` that leaves early. `groups` holds, per scope
/// ended (innermost first), its `whole` locals that own storage, in reverse
/// declaration order. An early exit also has the temporaries of the statements
/// it leaves: a group for each scope, ahead of the scope's own, of the
/// temporaries of the statements it leaves in that scope. The checker ignores
/// it.
struct scope_exit_event {
  node_key key = node_key::none;
  std::vector<std::vector<local_id>> groups;
  /// The end of a statement or a full expression, which `key` names: `groups`
  /// holds its temporaries, the last made first. A full expression that is a
  /// block has the key of that block's scope too.
  bool temporaries = false;
};

/// An assignment `x = v` or `x.f = v` about to overwrite its target, after
/// `v` has been evaluated — what drop scheduling reads to decide whether the
/// old value must be dropped first. `local` is the target's local or
/// `field_path` local, or `k_no_local` for a place reached through a borrow
/// (`self.f`, `r.f`, `*r`), which always holds a value. `key` is the
/// assignment's. The checker reads it as the drop of the old value.
struct assign_event {
  node_key key = node_key::none;
  local_id local = k_no_local;
};

/// What a `static_write_event` does to the static.
enum class static_write : std::uint8_t {
  assign,     ///< `xs = v`, `xs[i] = v`, `p.x += 1`.
  borrow_mut, ///< `&mut xs`.
  receiver,   ///< `xs.push(4)`: a `mut self` or `&mut` receiver.
  move,       ///< Moving a non-`copy` part out of it (`xs[0]`).
};

/// A write, mutable borrow, or move through a `static`. Statics are frozen
/// data that every function and task shares, so each of these is an error.
/// `name` is the static; `method` is the called method for `receiver`.
struct static_write_event {
  source_span span = source_span::dummy();
  static_write kind = static_write::assign;
  std::string name;
  std::string method;
};

/// A `&mut` borrow of, or a `mut self` call on, a binding made with `let`
/// (ch. 3). Assigning to one is the checker's to reject; these two ways of
/// changing it in place are seen here. `kind` is `borrow_mut` or
/// `receiver`; `method` is the called method for `receiver`; `declared` is
/// where the binding was made.
struct let_write_event {
  source_span span = source_span::dummy();
  static_write kind = static_write::borrow_mut;
  std::string name;
  std::string method;
  source_span declared = source_span::dummy();
  /// A `match`, `if let`, `while let` or `for` pattern bound it.
  bool by_pattern = false;
  /// It is a copy of a part (`local_info::copied_part`).
  bool copied_part = false;
  /// It names part of what a `&` pattern's reference points at, so no `mut`
  /// would let it change.
  bool below_ref = false;
  /// The write is in the guard of the arm whose pattern binds the name.
  bool in_guard = false;
};

/// A write, `&mut`, or `mut self` call that would change something behind a
/// read-only reference: a `&T`, a `*T`, or a shared view (ch. 14). `place`
/// is the place as written, empty when it has no name; `through` is the
/// read-only type it is reached through; `method` is the called method for
/// `receiver`.
struct shared_write_event {
  source_span span = source_span::dummy();
  static_write kind = static_write::assign;
  std::string place;
  std::string method;
  std::string through;
  /// `through` is a raw pointer.
  bool raw_pointer = false;
};

/// A write, `&mut`, or `mut self` call on `name` inside an `async:` or
/// `on(...)` block that only borrows it from the enclosing function
/// (`task_capture`). `method` is the called method for `receiver`.
struct task_capture_write_event {
  source_span span = source_span::dummy();
  static_write kind = static_write::assign;
  std::string name;
  std::string method;
};

/// A borrow of a part of an object with an invariant is made
/// (`function_cfg::guards`). With `if_kept`, a call was given a borrow of the
/// whole object: it counts only when something still holds it.
struct guard_event {
  std::uint32_t guard = 0;
  bool if_kept = false;
};

/// A point where the invariant of an object whose borrows have ended can be
/// checked: between two statements, or after the value a block, a function or
/// a `return` gives. `scope` is the block it is in (`function_cfg::scopes`).
struct check_point_event {
  std::uint32_t point = 0;
  std::uint32_t scope = 0;
  /// After the value of a block that is not the body's: only what the block
  /// declares is checked, since the rest has a later point.
  bool block_value = false;
};

/// A block starts: what an earlier pass through it left open is over.
struct scope_start_event {
  std::uint32_t scope = 0;
};

using event =
    std::variant<access_event, flow_event, store_event, use_event,
                 scope_exit_event,
                 invalid_move_event, assign_event, static_write_event,
                 let_write_event, shared_write_event, task_capture_write_event,
                 guard_event, check_point_event, scope_start_event>;

struct basic_block {
  std::vector<event> events;
  std::vector<block_id> successors;
};

/// A captured value a closure's environment owns: moved in when the lambda
/// is created, so the closure's drop glue drops it.
struct owned_capture {
  std::string name;
  type_id type = k_unknown_type;
  /// Unused: `none`.
  node_key node = node_key::none;
};

/// A value an `async:` or `on(...)` block captures from the enclosing
/// function. The block runs as a task of its own, built as a function whose
/// parameters are these captures. A `moved` capture is one the body
/// consumes: it moves into the task, which owns it as a local of its own
/// graph declared by `node` (its `core::capture`), and drops it there. Any
/// other capture is lent to the task: the task value holds a shared loan of
/// it until it is dropped or awaited.
struct task_capture {
  std::string name;
  type_id type = k_unknown_type;
  bool moved = false;
  node_key node = node_key::none;
  /// The task block.
  source_span span = source_span::dummy();
};

/// What a body is given through one parameter or capture: the local that
/// binds it, the `parameter_storage` local its tokens are rooted at, and the
/// tokens. A parameter whose type carries no borrow has no storage.
struct parameter_tokens {
  local_id local = k_no_local;
  local_id storage = k_no_local;
  loan_id contents = k_no_loan;
  loan_id identity = k_no_loan;
  /// The parameter is a reference: a borrow of its referent is a borrow of
  /// the caller's place, not of the parameter's own storage.
  bool by_reference = false;
};

/// Which part of an argument a summary entry carries: the borrows the
/// argument holds (`contents`), or the place a reference argument points at
/// (`referent`), or both.
inline constexpr std::uint8_t k_contents = 1;
inline constexpr std::uint8_t k_referent = 2;

/// A borrow a callee may store into storage it reaches through parameter
/// `into`: the parts of parameter `from`'s argument. With `from` equal to
/// `into`, what one part of the argument holds goes to another part.
struct stored_borrow {
  std::uint32_t into = 0;
  std::uint32_t from = 0;
  std::uint8_t parts = 0;
  auto operator==(const stored_borrow &) const -> bool = default;
};

/// What a call does with the borrows one argument carries.
struct summary_param {
  /// The parts of the argument the result may carry.
  std::uint8_t result = 0;
  /// The parts a task the callee starts with `spawn()` outside a `crew` may
  /// hold: they may be used until the program ends.
  std::uint8_t escapes = 0;
  /// The parameter is a reference, so the argument has a `referent` part.
  bool by_reference = false;
  auto operator==(const summary_param &) const -> bool = default;
};

/// What a call does with the borrows its arguments carry: which parts of
/// each argument may reach the result, and which parts the callee may store
/// into storage another argument reaches. Inferred from the body
/// (`check_graph`); for a call with no body to infer from, derived from the
/// signature.
struct function_summary {
  std::vector<summary_param> params;
  std::vector<stored_borrow> stores;
  auto operator==(const function_summary &) const -> bool = default;
};

inline constexpr std::uint32_t k_no_scope = 0xffffffffU;

/// A borrow whose end is a place to check an object's invariant
/// (`core::borrow_guard`).
struct guarded_loan {
  loan_id loan = k_no_loan;
  /// The local, or field path, the object is reached from.
  local_id object = k_no_local;
  std::uint32_t id = 0; ///< `core::borrow_guard::id`.
  /// The block the check's name for the object belongs to, or `k_no_scope`
  /// for one the whole body sees.
  std::uint32_t scope = k_no_scope;
  /// The check names the object by an address or a pattern's name, which is
  /// not valid once the value the object was reached through changes.
  bool by_address = false;
  /// Kept while its block starts: a pattern's name is made just before.
  bool made_before_scope = false;
};

/// The summary of each function with a body, by its declaration (a
/// template's, for an instance).
using summary_table =
    std::unordered_map<const ast::func_decl *, function_summary>;

struct function_cfg {
  /// The parameters, in order, receiver first; empty for a lambda or task.
  std::vector<parameter_tokens> parameters;
  /// The captures of a lambda or task body, which are given to it as a
  /// parameter is.
  std::vector<parameter_tokens> captures;
  /// The captures of a lambda body, in order: the local each is borrowed as,
  /// and the `parameter_storage` its tokens are rooted at, or `k_no_local`.
  struct closure_capture {
    local_id root = k_no_local;
    local_id storage = k_no_local;
  };
  std::vector<closure_capture> closure_captures;
  block_id exit = 0;
  local_id return_slot = k_no_local;
  /// The `spawned_tasks` holder, or `k_no_local`.
  local_id spawned = k_no_local;
  /// A function's own graph, not a lambda's or task block's: what it does
  /// with its parameters is its summary.
  bool is_function = false;
  /// The function is a generator or async function: its frame holds every
  /// argument, so each part of each argument may reach the result.
  bool coroutine = false;
  /// The graph is an `async:` or `on(...)` block's.
  bool task_block = false;
  /// Where a lambda's captures move because the closure escapes (ch. 16):
  /// the lambda's span, for the note on a later use of a moved value.
  std::vector<source_span> escaping_lambdas;
  /// The receivers written before a method that takes `self` by value, with
  /// the method's name, for the diagnostics of a move that shows only as a
  /// call.
  struct consumed_receiver {
    source_span span;
    std::string method;
  };
  std::vector<consumed_receiver> consumed_receivers;
  /// The `match` arms (by `match_arm::key`) whose bindings overlap, so
  /// the arm owns the whole subject as a `<subject>` local.
  std::set<node_key> owning_subjects;
  /// Where an owning pattern leaves a droppable part unbound: its `_`
  /// patterns, and its struct patterns whose `..` skips a droppable field.
  std::set<node_key> leftover_drops;
  /// The values that need a drop and are held in a temporary, by the key of
  /// the expression that makes each: one borrowed or read a part of while it
  /// is not a place, one computed and discarded, and an operand that is
  /// finished before a later operand that may leave. Each is a `whole` local
  /// (`local_info::node`), so the exits say where it drops, and lowering gives
  /// each a name.
  std::set<node_key> temporaries;
  /// A temporary that needs a drop, or the end of one, that has no key: a
  /// compiler bug, which lowering reports.
  std::optional<source_span> unnamed_temporary;
  /// The top-level owning patterns whose subject is still owned by the path
  /// where the pattern misses (`let else`, `if let`, `while let`).
  std::set<node_key> unmatched_drops;
  /// The top-level patterns that read a part of a temporary the arm does not
  /// take: the temporary's type has a `drop` of its own, so it stays whole.
  std::set<node_key> lent_subjects;
  /// The droppable values each lambda moves into its environment, in
  /// capture order, keyed by `core::lambda::closure_key`.
  std::map<node_key, std::vector<owned_capture>> owned_captures;
  /// What each `async:` or `on(...)` block captures, in first-reference
  /// order, keyed by the block's expression.
  std::map<node_key, std::vector<task_capture>> task_captures;
  std::vector<local_info> locals;
  std::vector<loan_info> loans;
  /// The borrows to check an invariant after, and the enclosing block of each
  /// block; only when the graph is built for `core::check_borrow_ends`.
  std::vector<guarded_loan> guards;
  std::vector<std::uint32_t> scopes;
  std::vector<basic_block> blocks; ///< `blocks[0]` is the entry.
};

} // namespace cinder::semantic::ownership
