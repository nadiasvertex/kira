#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/core/bounds.h"
#include "src/parser/op_kinds.h"
#include "src/parser/source_location.h"
#include "src/parser/token.h"
#include "src/semantic/checker_facts.h"
#include "src/semantic/ids.h"
#include "src/semantic/receiver.h"
#include "src/semantic/type_table.h"

/// The typed core: the one program the checker hands to every later stage
/// (`spec/unified-checker-plan.md`). Nothing in it is implicit.
///
///   * Every expression has a settled type. A generic function keeps its type
///     and value parameters; an instance is the same tree with them replaced.
///   * Every call names its target (`callee`).
///   * Every read, write, borrow, copy and move names a `place` and says which
///     of those it is (`access`). There is no implicit borrow or dereference.
///   * Operators, method calls, conversions, default arguments and `for`
///     loops over iterators are calls.
///   * A `match` arm is a test over the subject's shape plus a list of
///     bindings, each a projection of the subject's place.
///
/// The core does not say where values are dropped: the ownership check decides
/// that from the core. It does not fix a layout: HIR lowering does.
///
/// Two checks read the core and nothing else: the core verifier
/// (`src/core/verify.h`), which re-checks every rule above without inference,
/// and the ownership check.
namespace cinder::ast {
struct func_decl;
} // namespace cinder::ast

namespace cinder::core {

using semantic::k_unknown_type;
using semantic::node_key;
using semantic::receiver_mode;
using semantic::symbol_id;
using semantic::type_id;

template <typename T> using ptr = std::unique_ptr<T>;
template <typename T> using ptr_vec = std::vector<ptr<T>>;

enum class node_kind : std::uint8_t {
  // expressions
  literal,
  use,        ///< Read a place by value: a copy or a move.
  borrow,     ///< `&place` / `&mut place`, written or inserted.
  call,
  function_ref, ///< A declared function used as a value.
  primitive,  ///< A builtin scalar operator; never a user impl.
  cast,
  tuple_init,
  array_init,
  struct_init,
  variant_init,
  lambda,
  block,
  if_expr,
  match_expr,
  await_expr,
  host_call, ///< An operation only the compiler performs (compile-time code).
  value_param, ///< A template's value parameter (`n` of `[n: usize]`), read.
  // statements
  let,
  assign,     ///< Write a value into a place.
  expr_stmt,
  while_loop,
  break_stmt,
  continue_stmt,
  return_stmt,
  yield_stmt,
  contract_check,
  borrow_end_check, ///< An invariant checked where a borrow ended.
};

/// Common base. `span` is the source the node came from, which diagnostics
/// name. Generated code keeps the span of the quote in `span` and the splice
/// that produced it in `expansion`, so a diagnostic can name both.
struct node {
  node_kind kind;
  source_span span;
  std::optional<source_span> expansion;
  /// The name the ownership graph and the drop schedule know this node by
  /// (`semantic::node_key`), given when the node is built; `none` for a node
  /// they do not name. A block that is a scope, a statement (the end of its
  /// temporaries), an assignment, a jump, a call and an expression that moves
  /// a value each have one. When one source construct becomes several core
  /// nodes, they share a key where they play one role for drops: the block a
  /// destructuring `let`'s arm holds is the scope of the block the `let` is
  /// in, so it has that block's key. Every copy of a body (an unrolled
  /// `static for` iteration, a copy of a generic lambda) is built anew, so
  /// its keys are its own.
  node_key key = node_key::none;
  /// Statements only. Set on every statement after the first that came from
  /// one source statement (a `for` loop's state `let` and its loop, the
  /// `let`s that hold the parts of a compound assignment's place). A
  /// temporary lives to the end of its source statement: the end of the last
  /// core statement so marked.
  bool continues_statement = false;

  node(node_kind k, source_span s) : kind(k), span(s) {}
  virtual ~node() = default;
  node(const node &) = delete;
  auto operator=(const node &) -> node & = delete;
  node(node &&) = default;
  auto operator=(node &&) -> node & = default;
};

/// A value-position node. `type` is never unknown or an error type.
///
/// An expression diverges when control never leaves it normally:
///
///   * an expression of type `never`;
///   * a block whose result diverges, or which has no result and ends in a
///     `return`, `break` or `continue`, or in a statement whose expression
///     diverges;
///   * an `if` with an `else`, or a `match`, whose every branch diverges;
///   * a block that ends in a `while_loop` with no condition, or the literal
///     `true` as its condition, and no `break` of that loop.
///
/// The type of a diverging expression is not compared with anything.
struct expr : node {
  type_id type = k_unknown_type;
  /// The type the source knows the value by, when that is, or holds, a `some
  /// A` that hides a `copy` type without promising `copy`. The value is
  /// copied, as `type` allows, but the ownership check treats it as one that
  /// moves (ch. 24).
  type_id opaque = k_unknown_type;
  [[nodiscard]] auto hides_copy() const -> bool {
    return opaque != k_unknown_type;
  }
  expr(node_kind k, source_span s, type_id t) : node(k, s), type(t) {}
};

struct stmt : node {
  using node::node;
};

// ==========================================================================
//  Places
// ==========================================================================

/// One step from a place to a part of it. `type` is the type of the place
/// after the step.
struct projection {
  enum class step : std::uint8_t {
    field,           ///< `.name` of a struct; `index` is the field's position.
    tuple_element,   ///< `.N` of a tuple.
    variant_payload, ///< Payload `index` of variant `name`, after a test.
    deref,           ///< `*` of a `&T`, `&mut T`, `*T` or `*mut T`.
    element,         ///< `[i]` of an array, slice, `str`, raw pointer or
                     ///< `uninit` buffer: a builtin element.
  };
  step kind;
  type_id type = k_unknown_type;
  std::string name;
  std::size_t index = 0;
  /// `element` only: the index. Evaluated once, before the access.
  ptr<expr> subscript;
  /// `element` only: the checker proved the index is in bounds.
  bool in_bounds = false;
};

/// Where a place starts.
struct place_root {
  enum class origin : std::uint8_t {
    local,     ///< A parameter, binding, or capture, named by `symbol`.
               ///< Symbols are unique within one function, lambdas included.
    global,    ///< A reified `static`, named by `name` in `module`.
    temporary, ///< The value of `value`, held until the statement ends.
               ///< It may be written and mutably borrowed.
  };
  origin kind = origin::local;
  symbol_id symbol = semantic::k_invalid_symbol_id;
  std::string name;
  std::string module;
  ptr<expr> value;
  type_id type = k_unknown_type;
  /// `temporary` only: `value` is a call the emitter made to reach a part of
  /// its first argument (`at_mut`, `deref_mut`). An assignment to the part
  /// makes it after the assigned value is evaluated, just before the write.
  bool accessor = false;
};

/// A storage location: a root and the steps from it. Indexing a user
/// collection and dereferencing a user type are not steps: they are calls to
/// the `index`/`deref` impl whose `&T` result is a `temporary` root followed by
/// a `deref` step.
struct place {
  place_root root;
  std::vector<projection> path;

  [[nodiscard]] auto type() const -> type_id {
    return path.empty() ? root.type : path.back().type;
  }
};

/// Whether a place may be written, and why not if it may not. Computed once
/// by the elaborator (`place_mutability` in the plan's phase 4) and checked
/// again by the verifier from the root and path alone.
enum class writability : std::uint8_t {
  writable,
  immutable_binding, ///< Rooted at a `let`, or a by-value pattern binding.
  behind_shared_ref, ///< Reached through a `&T`, a `*T`, or a shared view.
  static_value,      ///< Rooted at a `static`.
};

// ==========================================================================
//  Expressions
// ==========================================================================

struct literal : expr {
  token_kind token;
  std::string spelling;
  literal(source_span s, type_id t) : expr(node_kind::literal, s, t) {}
};

/// Reads a place by value.
struct use : expr {
  enum class mode : std::uint8_t {
    copy, ///< The type is `copy`; the place keeps its value.
    move, ///< The place is left without a value.
  };
  place from;
  mode how = mode::copy;
  use(source_span s, type_id t) : expr(node_kind::use, s, t) {}
};

/// An object whose type has an `invariant` and that holds a place a `&mut`
/// borrow, or a name a pattern gives to a part, may change. The invariant is
/// checked where that borrow ends (`core::check_borrow_ends`), which only the
/// ownership graph knows, so the emitter attaches the check to the borrow and
/// the pass places it.
struct borrow_guard {
  /// How the check names the object.
  enum class naming : std::uint8_t {
    place,   ///< By its place: a local, and fields and references from it.
    pointer, ///< By a raw pointer `holder` declares and `hold` sets when the
             ///< borrow is made: the place has an index in it, or a call.
    binding, ///< By a name `symbol` that the pattern binds as well.
  };
  naming by = naming::place;
  /// Unique in the function. An inner object has a lower one.
  std::uint32_t id = 0;
  /// How many steps of the borrowed place (a pattern's subject, then the
  /// binding's path) lead to the object.
  std::size_t steps = 0;
  /// The object's type.
  type_id type = k_unknown_type;
  /// The check, which every place that needs it refers to.
  ptr<stmt> check;
  /// `pointer` only: `let p = null`, and `p = &mut <object>` with the place
  /// left for the pass to fill in.
  ptr<stmt> holder;
  ptr<stmt> hold;
  /// `binding` only.
  symbol_id symbol = semantic::k_invalid_symbol_id;
};

/// Borrows a place. `type` is `&T` or `&mut T`, or a view type for a range.
struct borrow : expr {
  place of;
  bool is_mut = false;
  /// The source did not write `&`: an argument to a reference parameter, a
  /// method receiver, a closure capture, or a `for` loop's source.
  bool inserted = false;
  /// A `&mut` receiver or argument that is not active until the call
  /// starts, so the other arguments may still read the place.
  bool two_phase = false;
  /// `&mut` only: the statement that makes the borrow checks the objects
  /// around it itself (an assignment through `at_mut` or `index_set`).
  bool checked = false;
  /// `&` only: the `self` of an invariant check made after a write to a part
  /// of the place (ch. 34).
  bool for_invariant = false;
  /// `&mut` only: the objects to check where the borrow ends. One that is the
  /// borrowed place itself is checked only when a call it is passed to gives
  /// the borrow, or a part of it, back.
  ptr_vec<borrow_guard> guards;
  borrow(source_span s, type_id t) : expr(node_kind::borrow, s, t) {}
};

/// What a call calls.
struct callee {
  enum class form : std::uint8_t {
    function,  ///< A declared function or method, or an instance of one.
    value,     ///< A closure or function value: `value` has the signature's
               ///< `fn` type, or a `&` of it. A call does not consume a
               ///< closure, so one held in a place is called through an
               ///< inserted borrow of that place.
    intrinsic, ///< A compiler intrinsic or host call named by `name`.
    /// A trait method reached through a bound on a parameter of the
    /// enclosing template (`x.next()` with `I: iterator[T]`, `T.zero()`).
    /// `decl` is the trait's method declaration; there is no core function
    /// for it, and each instance calls the impl the bound stands for.
    /// `generic_args` are the method's own arguments, and `signature` is the
    /// trait's signature for it (`program_facts::trait_method_signatures`)
    /// with `Self`, the trait's parameters and the method's own replaced by
    /// `self_type`, `trait_args` and `generic_args`. Appears only in a
    /// function with `generic_params` (verifier rule C9).
    trait_method,
  };
  form kind = form::function;
  /// `function`: the declaration, and the template it was instantiated from
  /// when it is an instance.
  const ast::func_decl *decl = nullptr;
  const ast::func_decl *instance_of = nullptr;
  std::string name;
  std::string owner_module;
  /// The type an associated function or method was resolved on; empty for a
  /// free function.
  std::string impl_target;
  /// The trait whose method this implements; null otherwise.
  const ast::trait_decl *trait = nullptr;
  /// The type and value arguments the call was solved with, in the
  /// template's parameter order. Empty for a non-generic callee. Inside a
  /// template, a callee that is itself a template (`instance_of` null) has
  /// them written in the caller's own parameters.
  std::vector<type_id> generic_args;
  type_id signature = k_unknown_type; ///< The callee's `fn` type, substituted.
  receiver_mode receiver = receiver_mode::none;
  ptr<expr> value;
  /// `trait_method` only: the type the bound is on (`Self`).
  type_id self_type = k_unknown_type;
  /// `trait_method` only: the trait's arguments, from the bound.
  std::vector<type_id> trait_args;
  /// `function`: the parameter and result types the declaration states, in
  /// the declaration's own type parameters (the template's, for an
  /// instance), with no receiver made a reference. What a caller may assume
  /// of a body it has not seen. Absent when the declaration states no result
  /// and the checker inferred none.
  struct declared_signature {
    std::vector<type_id> params;
    type_id result = k_unknown_type;
  };
  std::optional<declared_signature> declared;
};

/// A call. `args` has one entry per parameter, in parameter order, with the
/// receiver first: defaults are filled in, and an argument to a reference
/// parameter is a `borrow`.
struct call : expr {
  callee target;
  ptr_vec<expr> args;
  /// `on_cpu`/`on_io` only: the drop schedule's key for the wrapper task
  /// that runs the sender on the pool (the `on` expression's context).
  node_key context_key = node_key::none;
  /// The source writes the call as `&xs[i]` or `&xs[a..b]`, a borrow of a
  /// part of the first argument.
  bool borrows_part = false;
  call(source_span s, type_id t) : expr(node_kind::call, s, t) {}
};

/// A declared function named in value position: bound, passed or returned
/// without being called. `type` is the target's signature.
struct function_ref : expr {
  callee target;
  function_ref(source_span s, type_id t)
      : expr(node_kind::function_ref, s, t) {}
};

/// A builtin operator on scalars, or a comparison of raw pointers.
struct primitive : expr {
  std::optional<ast::binary_op> binary;
  std::optional<ast::unary_op> unary;
  ptr_vec<expr> operands;
  primitive(source_span s, type_id t) : expr(node_kind::primitive, s, t) {}
};

struct cast : expr {
  ptr<expr> operand;
  cast(source_span s, type_id t) : expr(node_kind::cast, s, t) {}
};

/// Tuple, array and struct construction. `elements` are evaluated in order.
/// A tuple's and an array's are in member order. A struct's are in source
/// order: `elements[i]` initializes the field named `field_names[i]`, whose
/// position in the declaration is `field_indices[i]`.
struct aggregate_init : expr {
  ptr_vec<expr> elements;
  std::vector<std::string> field_names;   ///< `struct_init` only.
  std::vector<std::size_t> field_indices; ///< `struct_init` only.
  /// `array_init` only: `[value; count]`.
  std::optional<std::uint64_t> repeat;
  /// `array_init` only: `[value; n]` in a template whose array length is
  /// its value parameter `n`. The length read (a `value_param`); `repeat`
  /// is then empty and `elements` holds the one value.
  ptr<expr> count;
  aggregate_init(node_kind k, source_span s, type_id t) : expr(k, s, t) {}
};

struct variant_init : expr {
  std::string variant;
  std::size_t variant_index = 0;
  ptr_vec<expr> payload;
  variant_init(source_span s, type_id t)
      : expr(node_kind::variant_init, s, t) {}
};

/// A sequence of statements with an optional value.
struct block : expr {
  ptr_vec<stmt> statements;
  ptr<expr> result;
  block(source_span s, type_id t) : expr(node_kind::block, s, t) {}
};

/// One parameter of a function or lambda.
struct param {
  symbol_id symbol = semantic::k_invalid_symbol_id;
  std::string name{};
  type_id type = k_unknown_type;
  /// The drop schedule's key for the parameter (`pending_drop::node`, drop
  /// flags), as `node::key` is for a node.
  node_key key = node_key::none;
  /// Where the parameter is written; the function's span when synthesized.
  source_span span{};
};

/// How a closure holds one value from its environment. A `copy` or `move`
/// capture is the closure's own value and may be written. Inside the body
/// `symbol` is a local of type `type`, which is the type of `from` in every
/// mode: a borrowed capture names the captured place, as an `alias` pattern
/// binding does. The body may root a local place only at its own parameters,
/// captures and bindings.
struct capture {
  enum class mode : std::uint8_t { copy, move, borrow, borrow_mut };
  symbol_id symbol = semantic::k_invalid_symbol_id; ///< Name inside the body.
  place from;
  /// How the capture is taken. In an instance of a generic function this is
  /// what its template decided, once `core::check_ownership` has run: a value
  /// of type `T` that the template borrows is borrowed though `T` is a `copy`
  /// type here.
  mode how = mode::borrow;
  type_id type = k_unknown_type;
  /// The capture follows the borrow-or-move rule and the closure escapes,
  /// so it moves (ch. 16): set by the ownership check
  /// (`core::check_ownership`), which finds the escape.
  bool escapes = false;
  /// The capture follows the borrow-or-move rule (ch. 16): the lambda has no
  /// capture list, or its list names the value bare (`[x]`, not `[&x]`). A
  /// borrowed capture that follows it moves when the closure escapes.
  bool escape_rule = true;
  /// As `expr::hides_copy()`, for the captured value.
  bool hides_copy = false;
  /// A task block's capture only: the drop schedule's key for the local the
  /// task owns a moved capture as (`task_capture::node`).
  node_key key = node_key::none;
};

struct lambda : expr {
  std::vector<param> params;
  std::vector<capture> captures;
  type_id return_type = k_unknown_type;
  /// The body. A lambda written `=> value` has a body with no statements
  /// and no `key`, whose result is the value.
  ptr<block> body;
  /// `captures` are the source's capture list, in its order (a generic
  /// lambda's name in it stands for one capture per copy). Otherwise they
  /// are what the body uses, in the order it first uses them.
  bool capture_list = false;
  /// The key the drop schedule names this closure by: what its drop glue
  /// drops (`owned_captures`), and the scope of its parameters. The same as
  /// `key`, except for a copy of a generic lambda, which has no `key` of its
  /// own.
  node_key closure_key = node_key::none;
  /// The lambda as written (an `ast::lambda_expr`), as an opaque handle: a
  /// `static let` that holds the closure names it by this. Null for a task
  /// block's body.
  const void *written = nullptr;
  /// A copy of a generic lambda: the key of the lambda as written, which
  /// every copy made for it in one body shares, and the uses that asked for
  /// this copy and the one before it.
  std::optional<semantic::generic_lambda_copy> copy_of;
  /// A task block's body only: the drop schedule's key for the check that a
  /// task dropped before its body first runs returns at once.
  node_key task_start = node_key::none;
  lambda(source_span s, type_id t) : expr(node_kind::lambda, s, t) {}
};

/// What one arm of a `static_if` may assume of the template's parameters:
/// a narrower domain (`function::domains`), the parameters it knows are
/// `copy`, and the bounds its condition establishes (`implements[T, Tr]()`
/// gives the taken arm `T: Tr`).
struct arm_facts {
  std::vector<generic_domain> domains;
  std::vector<type_id> copy_params;
  std::vector<bound> bounds;
};

/// The arms of a template's `static if` that only an instance decides.
struct static_arms {
  arm_facts then_facts;
  arm_facts else_facts;
};

struct if_expr : expr {
  ptr<expr> condition;
  ptr<block> then_branch;
  ptr<block> else_branch; ///< Null when there is no `else`.
  /// A block's tail `if` statement: its value is the block's, but its
  /// branches are statement lists like any statement's, not value branches.
  bool tail_statement = false;
  /// Set for a `static_if`: a template's `static if` whose condition only an
  /// instance decides. It has no `condition`; each instance holds only the
  /// arm it takes. The template holds both, each under the facts its
  /// condition gives it, and the ownership check treats them as a two-way
  /// branch. Lowering never meets one, as it builds only instances.
  std::optional<static_arms> static_if;
  if_expr(source_span s, type_id t) : expr(node_kind::if_expr, s, t) {}
};

// ==========================================================================
//  Patterns
// ==========================================================================

/// A structural test of a value. It binds no names.
struct pattern_test {
  enum class form : std::uint8_t {
    any,     ///< Matches everything.
    literal, ///< Equal to `low`.
    range,   ///< Between `low` and `high`; one of them may be absent.
    variant, ///< Is variant `variant_index`; `parts` test its payloads.
    tuple,   ///< `parts` test the elements.
    record,  ///< `parts` test the fields named by `field_indices`.
    array,   ///< `parts` test the elements. A list or slice has as many.
    deref,   ///< `parts[0]` tests the value a reference points at.
    any_of,  ///< One of `parts`, each a test of this same value, holds.
  };
  form kind = form::any;
  source_span span;
  type_id subject_type = k_unknown_type;
  ptr<literal> low;
  ptr<literal> high;
  bool high_inclusive = false;
  std::size_t variant_index = 0;
  std::vector<std::size_t> field_indices;
  std::vector<pattern_test> parts;
  /// The key of a test written in the source; `none` for a test the
  /// elaboration made up (`or else`, `?`, a `for` loop's `@some`). The drop
  /// schedule names a `_` or a `..` that leaves a part to drop by it
  /// (`leftover_drops`), as `node::key` names a node.
  node_key key = node_key::none;
  /// A written test only: the names its pattern binds are disjoint parts of
  /// the subject (no `as` alias, no `|` that binds names, and no array
  /// pattern on a list or a slice, inside it). A made-up test's bindings are
  /// disjoint when its parts' are.
  bool disjoint = true;
  /// What a written pattern leaves unbound, which the drop of an owned
  /// subject still drops: the whole part (`_` or a `|`), or the fields a struct
  /// pattern's `..` skips (those not in `named_fields`).
  enum class unbound : std::uint8_t { none, whole, unnamed_fields };
  unbound leaves = unbound::none;
  /// `unnamed_fields` only: the fields the struct pattern names.
  std::vector<std::string> named_fields;
};

/// One name a pattern binds: a part of the subject's place. `type` is the
/// type of that part in every mode. An `alias` binding is not a new value:
/// a place rooted at it is the part itself, so a write to it writes the
/// subject.
struct pattern_binding {
  enum class mode : std::uint8_t {
    /// The part is `copy`, and the name has a value of its own.
    copy,
    move,  ///< The part moves out of the subject.
    /// The part is not `copy` and cannot be moved (verifier rule A2): it is
    /// behind a reference, an element, or part of a static. The name is that
    /// part, and borrows it: the ownership check rejects a change of the part
    /// while the name is in use. An instance keeps the mode of its template,
    /// so a part of type `T` is an alias even where `T` is a `copy` type.
    alias,
  };
  symbol_id symbol = semantic::k_invalid_symbol_id;
  std::string name;
  type_id type = k_unknown_type;
  /// Steps from the subject's place to the bound part.
  std::vector<projection> path;
  mode how = mode::copy;
  /// The name may be assigned through: declared `mut`, or an `alias` of a
  /// part reached through `&mut`.
  bool writable = false;
  /// The name is written below a `&` pattern, so it only reads what the
  /// reference points at.
  bool below_ref = false;
  /// As `expr::hides_copy()`, for the part the name takes, which is then a
  /// `move`.
  bool hides_copy = false;
  /// A writable `alias` only: the objects to check once the name is not used
  /// any more.
  ptr_vec<borrow_guard> guards;
  source_span span;
  /// The drop schedule's key for the binding, as `node::key` is for a node.
  /// Bindings of one name in the alternatives of a `|` share it.
  node_key key = node_key::none;
};

/// One way an arm can match. An or-pattern has several; each binds the same
/// names at the same types.
struct pattern_alternative {
  pattern_test test;
  std::vector<pattern_binding> bindings;
};

struct match_arm {
  std::vector<pattern_alternative> alternatives;
  ptr<expr> guard; ///< Null when there is none.
  ptr<block> body;
  source_span span;
  /// The key of an arm whose pattern is written in the source (a whole `|`
  /// pattern): of a `match` arm, an `if let`, a `while let` or a pattern
  /// `let`. The drop schedule names by it whether the arm owns the subject
  /// (`owning_subjects`) and whether a miss still owns it
  /// (`unmatched_drops`). `none` for an arm the elaboration made up: the
  /// `else` of those forms, and the arms of `or else`, `?` and `for`.
  node_key key = node_key::none;
  /// An arm with a `key` only: the names its written pattern binds are
  /// disjoint parts of the subject, as `pattern_test::disjoint`. A made-up
  /// arm's bindings are disjoint when its tests' are.
  bool disjoint = true;
};

/// The source form a `match_expr` was elaborated from. No rule of the core
/// depends on it; HIR lowering reproduces each form's shape (a `let ...
/// else`, a `while let`, a `for` loop's element) for the stages after it.
enum class match_form : std::uint8_t {
  match,
  if_let,
  /// The test of a `while let`: the only statement of an unconditional
  /// loop's body, whose second arm is a `break`.
  while_let,
  /// A destructuring `let` or a `let ... else`. The first arm's body is the
  /// rest of the enclosing block, the same scope (its `key` is that
  /// block's); the second, if any, is the `else`.
  let_pattern,
  or_else,
  try_operator,
  /// A `for` loop's binding of the element at the current index (a range,
  /// an array, a slice or a `str`): one arm that always matches.
  for_element,
  /// A `for` loop's test of what `next` returned, as `while_let`.
  for_next,
  /// A `for` loop over an `option`: the body runs on `@some`.
  for_option,
};

/// `match`, `if let`, `while let`'s test, `let ... else`, and a destructuring
/// `let` all elaborate to this. `subject` is evaluated once.
struct match_expr : expr {
  place subject;
  std::vector<match_arm> arms;
  match_form form = match_form::match;
  /// The key of the subject expression as written: the drop schedule's key
  /// for a move of the subject and for the end of its temporaries. A subject
  /// that is a temporary has it as its value's `key`. `none` for a subject
  /// the elaboration made up.
  node_key subject_key = node_key::none;
  /// How many `deref` steps at the end of `subject` the elaboration added
  /// to reach a value that is not a reference: the source subject is the
  /// place without them.
  std::size_t subject_derefs = 0;
  /// A block's tail `match` statement, as for `if_expr::tail_statement`.
  bool tail_statement = false;
  match_expr(source_span s, type_id t) : expr(node_kind::match_expr, s, t) {}
};

struct await_expr : expr {
  ptr<expr> task;
  await_expr(source_span s, type_id t) : expr(node_kind::await_expr, s, t) {}
};

/// An operation the compiler performs for compile-time code, which has no
/// run-time form: building quoted syntax. Only the compile-time VM runs
/// one. `operation` is `quote` (a quote, whose `args` are the values of
/// its eager splices in source order), `static` (the syntax a `static`
/// holds), or `expr.<builder>` (a fragment builder, whose `args` are the
/// call's arguments). `subject` is the syntax the operation is about: the
/// quote, or the static's fragment; null for a builder. It is an opaque
/// handle the host reads, not a key: every copy of a body that holds a
/// quote names the same syntax, and what differs between copies is in
/// `args`.
struct host_call : expr {
  std::string operation;
  const void *subject = nullptr;
  ptr_vec<expr> args;
  host_call(source_span s, type_id t) : expr(node_kind::host_call, s, t) {}
};

/// Reads a value parameter of the template being built (`n` in
/// `def cap[n: usize]() -> usize: return n`). `param` is the parameter, one
/// of the function's `generic_params`; `type` is its value type. Only a
/// template holds one: an instance reads the constant its argument fixed,
/// as a literal.
struct value_param : expr {
  type_id param = k_unknown_type;
  std::string name;
  value_param(source_span s, type_id t) : expr(node_kind::value_param, s, t) {}
};

// ==========================================================================
//  Statements
// ==========================================================================

/// Introduces one local and gives it a value. A destructuring `let` is a
/// `match_expr` with one arm.
struct let : stmt {
  symbol_id symbol = semantic::k_invalid_symbol_id;
  std::string name;
  type_id type = k_unknown_type;
  bool is_mut = false;
  ptr<expr> value; ///< Null for a declaration assigned later.
  /// The drop schedule's key for the local (`pending_drop::node`): the
  /// binding of a `let` or `var`, or the iterator a `for` loop holds. `none`
  /// for a local the schedule does not name.
  node_key binding_key = node_key::none;
  /// Holds a part of a statement the emitter took apart (`xs[i] op= v`), and
  /// binds no name of the source: a temporary its value borrows ends with the
  /// statement.
  bool part_of_statement = false;
  explicit let(source_span s) : stmt(node_kind::let, s) {}
};

/// Writes `value` into `target`. An assignment through a user `index_set`
/// impl is a call. A compound assignment `p op= v` is elaborated to
/// `p = p op v` with `p` evaluated once. A write that names its place again (a
/// compound one, one checked against an invariant, or one that drops the old
/// value) first binds by a `let` each part of the place that is not fixed (a
/// subscript that is not a literal or an unchanging local, a temporary root),
/// and every use of the place reads those locals.
struct assign : stmt {
  place target;
  ptr<expr> value;
  /// Written `a op= b` and spelled `a = a op b`. The target is a scalar or a
  /// pointer, so the write neither drops the old value nor sets drop flags.
  bool compound = false;
  explicit assign(source_span s) : stmt(node_kind::assign, s) {}
};

struct expr_stmt : stmt {
  ptr<expr> value;
  explicit expr_stmt(source_span s) : stmt(node_kind::expr_stmt, s) {}
};

/// Every loop. A `for` over a range, a collection or an iterator is a `let`
/// of its state followed by this.
///
/// The block holding a `for` loop's state and its `while_loop` has a key of
/// its own: the scope the iterator the loop holds is dropped at the end of,
/// which the iterator's `let` names as its `binding_key` too.
struct while_loop : stmt {
  ptr<expr> condition; ///< Null for an unconditional loop.
  ptr<block> body;
  ptr<block> step; ///< Run after the body and on `continue`; may be null.
  explicit while_loop(source_span s) : stmt(node_kind::while_loop, s) {}
};

struct jump : stmt {
  ptr<expr> value; ///< `return`'s and `yield`'s value; null otherwise.
  /// `yield_stmt` only: the drop schedule's key for what a generator dropped
  /// while suspended there drops before it returns (`exits`). `key` is the
  /// statement's, as for any statement.
  node_key suspension = node_key::none;
  jump(node_kind k, source_span s) : stmt(k, s) {}
};

/// A `pre`, `post` or `invariant` the checker could not prove.
struct contract_check : stmt {
  /// Which clause it checks, which the failure reports.
  enum class clause : std::uint8_t { pre, post, invariant };
  ptr<expr> condition;
  std::string message;
  clause kind = clause::pre;
  explicit contract_check(source_span s)
      : stmt(node_kind::contract_check, s) {}
};

// ==========================================================================
//  Items
// ==========================================================================

enum class coroutine_kind : std::uint8_t { none, generator, task };

/// The check of a `borrow_guard`, where the borrow it belongs to has ended.
/// One borrow may end in several places, and each refers to the one check.
struct borrow_end_check : stmt {
  const stmt *check = nullptr;
  explicit borrow_end_check(source_span s)
      : stmt(node_kind::borrow_end_check, s) {}
};

/// One function, method, generated impl method, or instance.
struct function {
  std::string name;
  std::string module;
  source_span span;
  /// The name the declaration is written with: `from` for `wrapper::from`.
  std::string declared_name;
  const ast::func_decl *decl = nullptr;
  /// The template this is an instance of; null for a template or an ordinary
  /// function.
  const function *instance_of = nullptr;
  /// The type and value parameters still open in this body. Empty for an
  /// ordinary function and for an instance.
  std::vector<type_id> generic_params;
  /// The generic parameters that a category bound (`T: integer`) limits to
  /// a finite set of builtin types, with that set. What the body may do with
  /// such a `T` beyond its trait bounds is what every member allows: a
  /// literal, a cast or a builtin operator typed `T` (rules E1 to E3). A
  /// `static_if` arm narrows it further (`static_if::narrowed`).
  std::vector<generic_domain> domains;
  /// The generic parameters that copy here because of what this declaration
  /// says of them, beyond those that copy in every body
  /// (`type_classes::copy_type_params`): a method's `where T: copy`, with `T`
  /// its block's, or the parts of a `where option[T]: copy`.
  std::vector<type_id> copy_params;
  /// The bounds of `generic_params`, one per term: their inline bounds, the
  /// `where` clause, and those of the enclosing generic block. What the body
  /// may assume of them (rule B2), and what a call must meet (rule B1).
  /// Empty for an ordinary function and for an instance.
  std::vector<bound> bounds;
  std::vector<param> params;
  /// The type a caller sees: `generator[T]` for a `generator def`, the task
  /// type for an async function.
  type_id return_type = k_unknown_type;
  /// What `return` takes inside the body. Equal to `return_type` except in a
  /// coroutine: `unit` in a generator, the awaited type in a task.
  type_id body_type = k_unknown_type;
  /// `generator` only: what `yield` takes.
  type_id yield_type = k_unknown_type;
  receiver_mode receiver = receiver_mode::none;
  coroutine_kind coroutine = coroutine_kind::none;
  /// Produced by a `deriving` clause or an item splice.
  bool generated = false;
  /// Produced by a `deriving` clause: the clause, which the method's
  /// diagnostics point at, since its own spans are in the standard library.
  std::optional<source_span> derived_from;
  /// An instance: the generic declaration it was made from, whether or not
  /// that template was built (`instance_of`).
  const ast::func_decl *template_decl = nullptr;
  /// An implicit generic's template whose body has a use no bound
  /// describes (`def name(p): p.name`). Chapter 4 checks such a function
  /// once per argument type, never on its own, so its template states no
  /// bounds and the verifier's bound rules skip it. It implies
  /// `ownership_per_instance`.
  bool checked_per_instance = false;
  /// Any implicit generic's template (`def dup(x): (x, x)`). Chapter 4
  /// infers no `copy` bound, so a parameter is copied or moved as each
  /// argument type allows: the ownership check reports on the instances
  /// and not on this body, which still gives the summary a call to the
  /// template reads.
  bool ownership_per_instance = false;
  /// The function runs only on the compile-time VM: a module-level `static
  /// def` (not a static method), the function made of a compile-time
  /// expression, or one emitted on demand for compile-time code. Only such a
  /// function may hold a `host_call`.
  bool compile_time = false;
  /// The body is written as an expression (`def f() -> T: value`): the
  /// function returns it with no drops of its parameters.
  bool expression_body = false;
  /// Declared `machine`: the body moves memory through raw pointers, which
  /// the ownership graph does not follow.
  bool machine = false;
  /// The body holds a lambda or task block that captures something.
  bool has_captures = false;
  /// The drop schedule's key for the scope of the parameters, which ends
  /// after the body's own.
  node_key key = node_key::none;
  /// A coroutine only: the drop schedule's key for the check that a
  /// coroutine dropped before its body first runs returns at once.
  node_key start = node_key::none;
  ptr<block> body;
  /// The body has `borrow_guard`s that `core::check_borrow_ends` has not
  /// placed yet, and the first key and symbol it may use for what it adds.
  bool guarded = false;
  std::uint32_t next_key = 0;
  symbol_id next_symbol = 0;
};

struct static_global {
  std::string name;
  std::string module;
  type_id type = k_unknown_type;
  /// Gives the value: a function of no parameters whose body is one
  /// expression. A lambda in it has a body, which is checked and lowered like
  /// that of any other function's.
  ptr<function> init;

  /// The expression; null when there is none.
  [[nodiscard]] auto value() const -> const expr * {
    return init != nullptr && init->body != nullptr ? init->body->result.get()
                                                    : nullptr;
  }
};

/// An `intrinsic def`: a function the runtime supplies. An `intrinsic` callee
/// names either one of these or an operation of the compiler's own
/// (`src/core/intrinsics.h`).
struct intrinsic_decl {
  std::string name;
  /// The declared `fn` type. For a generic declaration it mentions the
  /// declaration's parameters, and a call's signature is an instance of it.
  type_id signature = k_unknown_type;
  bool generic = false;
};

/// One module's functions and statics. Type declarations, impl tables and
/// trait bounds stay in the session's type table and method table; the core
/// refers to them by `type_id` and by `callee`.
struct module {
  std::string name;
  std::optional<file_id_type> file_id;
  std::vector<ptr<function>> functions;
  std::vector<static_global> statics;
  /// The `intrinsic def`s this module declares.
  std::vector<intrinsic_decl> intrinsics;
};

} // namespace cinder::core
