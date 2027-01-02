#pragma once

#include "check.h"

#include <algorithm>
#include <iterator>
#include <array>
#include <cctype>
#include <charconv>
#include <deque>
#include <expected>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "src/comptime/eval.h"
#include "src/intrinsics.h"
#include "src/parser/ast_clone.h"
#include "src/parser/ast_traversal.h"
#include "src/parser/operators.h"
#include "src/parser/text_escape.h"
#include "src/semantic/binding_walk.h"
#include "src/semantic/checker_results.h"
#include "src/semantic/comptime_backend.h"
#include "src/semantic/emit_source.h"
#include "src/semantic/infer/blame.h"
#include "src/semantic/infer/infer_ctxt.h"
#include "src/semantic/infer/obligations.h"
#include "src/semantic/infer/rigid_match.h"
#include "src/semantic/infer/unify.h"
#include "src/semantic/instance_queue.h"
#include "src/semantic/instance_substitution.h"
#include "src/semantic/method_instances.h"
#include "src/semantic/module_index.h"
#include "src/semantic/program_index.h"
#include "src/semantic/reason.h"
#include "src/semantic/resolution.h"

#include "check_helpers.h"
#include "method_resolution.h"

namespace cinder::semantic::detail {

/// What the first segment of a dotted name `a.b.c` stands for — see
/// `checker::classify_dotted_root`.
enum class dotted_root : uint8_t {
  local_value,  ///< A lexical binding (or `self`): field access on it.
  module_value, ///< A module-level `def`/`static`: field access on it.
  module,       ///< A module: the rest of the path is inside it.
};

/// How a value binding entered scope, used to decide whether it may be
/// reassigned and to word the "declared here" note on an immutability error.
enum class binding_origin : uint8_t {
  let_binding,     ///< `let` — immutable.
  var_binding,     ///< `var` — mutable.
  parameter,       ///< Function or lambda parameter.
  pattern_binding, ///< Bound by a pattern (match arm, `if let`, `for`, ...)
                   ///< to a value it owns — immutable.
  pattern_alias,   ///< Bound by a pattern to a part of a value reached
                   ///< through a shared reference (`match &opt`): it cannot
                   ///< be written.
  pattern_alias_mut, ///< Bound by a pattern to a part of a value reached
                     ///< through `&mut` (`match &mut opt`): it names that
                     ///< part, and assigning to it writes the part
                     ///< (ch. 3; plan decision 3).
  ref_pattern,     ///< Bound below a `&` pattern to a part that is not
                   ///< `copy`: it only reads that part.
  mut_binding,     ///< A pattern binding written with a leading `mut`
                   ///< (`let mut x`, `mut self`) — mutable like `var`.
  synthetic,       ///< Introduced by the checker itself (e.g. a `crew`/`cancel`
                   ///< name).
};

/// What a call site has solved each of the callee's type parameters to,
/// keyed by the parameter itself: its interned `type_param` id, which is per
/// declaration (`type_table::type_param`). Two parameters that share a
/// spelling — the caller's `T` and the callee's — are two keys, so solving one
/// never answers the other.
using param_subst = std::unordered_map<type_id, type_id>;

/// An impl that serves a type: what its parameters stand for there, and the
/// trait's arguments it supplies.
struct impl_match {
  const impl_record *impl = nullptr;
  param_subst bindings;
  std::vector<type_id> args;
  /// False when it serves the type only if something still open (a leaf, an
  /// unknown) turns out to be what the impl is for.
  bool certain = true;
};

/// One name bound in the current lexical scope stack, with enough
/// information to type future references and to diagnose illegal mutation.
/// One value a function value or a task carries with it: a closure's
/// capture, an `async:` block's capture, or an argument of an `async def`
/// call. What crosses to another task with the value is checked through
/// these, since a `fn` or `task` type does not say what it carries.
struct carried_value {
  type_id type = k_unknown_type;
  /// Borrowed rather than owned, so the task reads it alongside its owner.
  bool need_share = false;
  /// Where to report it; unset for a capture, reported where its closure or
  /// block crosses.
  std::optional<source_span> span;
  /// How the value comes along (`it captures \`h\``), or empty.
  std::string label;
};

/// What a `fn` or `task` value carries, or null when the compiler cannot
/// see where the value came from (a parameter, a field, a `var`).
using carried_values = std::shared_ptr<const std::vector<carried_value>>;

/// One kind of declaration in a module: `&module_members::types`.
template <typename Ref>
using member_table = std::unordered_map<std::string, Ref> module_members::*;

/// A declaration that a name or a path means, with the module declaring it.
template <typename Ref> struct scope_match {
  Ref ref;
  const module_members *owner = nullptr;
};

/// One name a `use` inside a function brings in, linked to the ones that were
/// in scope before it. Never changed once made, so a check that is put off
/// keeps the names of the place it was put off from.
struct local_use {
  import_binding binding;
  const local_use *outer = nullptr;
};

/// The file whose imports the names being checked are looked up in, together
/// with the `use`s inside the function that are in scope. Assigning a file's
/// id alone stands in the file outside any function: what is written there (a
/// callee's signature, a type's fields) never sees a caller's own `use`s, even
/// when both are in one file.
class source_context {
public:
  source_context() = default;
  explicit source_context(file_id_type file) : file_(file) {}
  auto operator=(file_id_type file) -> source_context & {
    file_ = file;
    uses_ = nullptr;
    return *this;
  }
  // NOLINTNEXTLINE(google-explicit-constructor)
  operator file_id_type() const { return file_; }

  /// The innermost `use` in scope, or null.
  [[nodiscard]] auto uses() const -> const local_use * { return uses_; }
  auto set_uses(const local_use *uses) -> void { uses_ = uses; }

private:
  file_id_type file_ = 0;
  const local_use *uses_ = nullptr;
};

struct value_binding {
  type_id type = k_unknown_type;
  /// For a `let` of a `fn` or `task` value: what it carries. See
  /// `checker::carried_by`.
  carried_values carried{};
  binding_origin origin = binding_origin::let_binding;
  source_span
      span; ///< Where the binding was introduced, for "declared here" notes.
  /// Set when the binding is a generic lambda (`let f = (x) => x + x`): `f`
  /// has no type of its own, and each use checks a copy of this lambda —
  /// see `instantiate_generic_lambda`.
  const ast::lambda_expr *generic_lambda = nullptr;
  /// What an immutable `let` was given, when it names all of that value.
  const ast::expr *initializer = nullptr;
  /// Whether an array literal said what this is, with no type written: the
  /// literal is a `list` then, however the name is used.
  bool untyped_array_literal = false;
};

/// A normalized function/method parameter, used by call-argument checking
/// regardless of whether the callee came from a `func_decl`, a trait method,
/// or a `fn(...)`-typed value.
struct fn_param_info {
  std::string name{};
  type_id type = k_unknown_type;
  bool has_default = false;
  source_span span{};
  /// The declaration's default-value expression, when it has one — carried
  /// through to `call_argument_mapping::defaults_by_param` so a call that
  /// omits this argument can lower the default in the caller's place.
  const ast::expr *default_value = nullptr;
};

/// One method available on a type, from an inherent/trait `impl` block
/// (`from_trait == nullptr`), a trait's default body reached through an
/// impl that didn't override it, or an `extend` block (`is_extension`).
/// Inherent/impl methods win over trait defaults, which win over
/// extensions — see `find_method`.
/// What a builtin inherent method returns, relative to its receiver.
///
/// An enum rather than a `type_id` because these are described in one static
/// table (`k_builtin_methods`) built before any `type_table` exists, and
/// several of them depend on the receiver's element type — `list[T]::pop`
/// returns `option[T]`, not one fixed type.
enum class builtin_result_shape : uint8_t {
  usize_result,                  ///< `usize`.
  bool_result,                   ///< `bool`.
  unit_result,                   ///< `unit`.
  element,                       ///< The receiver's element type, `T`.
  option_of_element,             ///< `option[T]`.
  byte_slice,                    ///< `slice[byte]`.
  ptr_to_element,                ///< `*T` -- `as_ptr`.
  mut_ptr_to_element,            ///< `*mut T` -- `as_mut_ptr`.
};

/// One builtin inherent method: the receiver type constructor it belongs to,
/// its name, and what it evaluates to.
struct builtin_method_signature {
  std::string_view owner;
  std::string_view name;
  builtin_result_shape result;
};

/// Every inherent method the compiler answers for a builtin receiver.
///
/// This is deliberately one table rather than a chain of `if` comparisons,
/// because two separate questions have to be answered from it and they must
/// never disagree: *what does `xs.pop()` evaluate to* (`builtin_method_result`)
/// and *what names does a `list` actually have* (`builtin_method_names`, which
/// feeds the "did you mean" suggestion on an unknown method). When those were
/// allowed to be two lists, a name added to one but not the other produced a
/// method that worked but could never be suggested, or a suggestion for a
/// method that did not exist.
///
/// Only methods with real lowering belong here, and an entry *shadows* any
/// `extend` method of the same name: this table is consulted first, and the
/// `extend` lookup runs only when it answers nothing. `str`'s `contains`,
/// `starts_with`, `split`, ... are genuine `extend str` methods in
/// `std.string`, and are found by `method_resolver` precisely
/// *because* they are absent here — adding them would shadow that module.
///
/// The direction of travel is toward nothing: `option`/`result`'s methods
/// moved out to `std.option`/`std.result` as ordinary Cinder, which is what
/// removing their entries here made possible. Prefer writing a method in the
/// stdlib over adding a row plus a matching interception in
/// `hir::lower_call` (spec/collections-algorithms-design.md).
inline constexpr auto k_builtin_methods =
    std::to_array<builtin_method_signature>({
        {.owner = "slice",
         .name = "len",
         .result = builtin_result_shape::usize_result},
        {.owner = "str",
         .name = "len",
         .result = builtin_result_shape::usize_result},
        {.owner = "str",
         .name = "as_bytes",
         .result = builtin_result_shape::byte_slice},
        {.owner = "generator",
         .name = "next",
         .result = builtin_result_shape::option_of_element},
        // `t.spawn()` hands a task to the scheduler to run concurrently with
        // the caller; awaiting it later collects the result.
        {.owner = "task",
         .name = "spawn",
         .result = builtin_result_shape::unit_result},
        // `c.spawn(t)` hands a task to a `crew`; `t.get()` waits for a task
        // and reads its result. Both take their result type from the
        // receiver or argument, so `infer_call` overrides the placeholder.
        {.owner = "crew",
         .name = "spawn",
         .result = builtin_result_shape::unit_result},
        {.owner = "task",
         .name = "get",
         .result = builtin_result_shape::unit_result},
        // `c.errors()` on a crew that collects errors: the `list[E]` of the
        // errors its tasks finished with; typed by `infer_call`.
        {.owner = "crew",
         .name = "errors",
         .result = builtin_result_shape::unit_result},
        // `as_ptr`/`as_mut_ptr` (spec/specification/03-advanced/
        // 38-machine-layer.md): the address of element 0 of a container's
        // data block. This is the only way to obtain a raw pointer to
        // memory the language already owns -- `rt_alloc` being the only way
        // to obtain one to memory it does not. Both lower to the same
        // `hir_container_data` node, which reads the data pointer straight
        // out of the receiver's header; the two differ only in the
        // mutability of the resulting pointer type, which is what the
        // borrow/move checkers see.
        {.owner = "slice",
         .name = "as_ptr",
         .result = builtin_result_shape::ptr_to_element},
        {.owner = "slice",
         .name = "as_mut_ptr",
         .result = builtin_result_shape::mut_ptr_to_element},
        {.owner = "array",
         .name = "len",
         .result = builtin_result_shape::usize_result},
        {.owner = "array",
         .name = "as_ptr",
         .result = builtin_result_shape::ptr_to_element},
        {.owner = "array",
         .name = "as_mut_ptr",
         .result = builtin_result_shape::mut_ptr_to_element},
        {.owner = "str",
         .name = "as_ptr",
         .result = builtin_result_shape::ptr_to_element},
        // `uninit[T, N]` is a raw buffer, so `as_mut_ptr` is how anything is
        // ever written into it. `len` answers `N`, which is a compile-time
        // constant -- the buffer's *capacity*, not a count of initialized
        // slots, which the type by construction does not track.
        {.owner = "uninit",
         .name = "len",
         .result = builtin_result_shape::usize_result},
        {.owner = "uninit",
         .name = "as_ptr",
         .result = builtin_result_shape::ptr_to_element},
        {.owner = "uninit",
         .name = "as_mut_ptr",
         .result = builtin_result_shape::mut_ptr_to_element},
    });

/// How the values of one type divide for the match coverage check. A
/// `trusted` type is not checked (an unknown type, a type parameter, an
/// opaque type): every pattern counts as covering it. An `open` type has
/// more values than patterns can list (an integer, a `str`, a list), so
/// only a wildcard covers it. The others list their constructors: a sum's
/// variants, `bool`'s two values, or the one constructor of a tuple,
/// struct or fixed array. `parts` holds each constructor's part types and
/// `names` its name (a variant, `true`/`false`, or a struct's fields).
struct coverage_split {
  enum class form : std::uint8_t { trusted, open, sum, boolean, product };
  form kind = form::trusted;
  std::vector<std::vector<type_id>> parts;
  std::vector<std::string> names;
  /// The type whose values divide this way; it decides how a product
  /// is spelled.
  type_id type = k_unknown_type;
  /// The length of a fixed array too long to divide into its elements.
  std::optional<std::uint64_t> long_array;
};

/// One row of the coverage matrix: a pattern per column, null for a
/// column the row leaves open.
using coverage_row = std::vector<const ast::pattern *>;

/// A search for a value that no row matches.
struct coverage_search {
  /// Units left to spend; once they are spent the rows count as covering.
  std::size_t budget = 100000;
  /// Names an integer that no row lists, rather than `_`, for a part whose
  /// rows test only integer literals.
  bool names_integers = false;
  /// Set with `names_integers` when the value found has a `_` for a part
  /// that some row tests, so it says little about what is not matched.
  bool vague = false;
};

/// Where a pattern stands that has no other branch to take when it fails,
/// and so must match every value of its type.
enum class irrefutable_position : std::uint8_t {
  parameter,
  let_binding,
  loop_head,
  comprehension_head,
};

/// Where a member lookup that may go through `deref` reads its receiver:
/// a `field_expr`'s `object` (field access and method calls alike), or
/// the prefix of a value-rooted dotted path ending before `segment`.
struct deref_site {
  const ast::expr *receiver = nullptr;
  const ast::module_path_expr *path = nullptr;
  size_t segment = 0;

  [[nodiscard]] auto active() const -> bool {
    return receiver != nullptr || path != nullptr;
  }
};

// ==========================================================================
//  checker — one instance per session run.
// ==========================================================================

/// Runs name resolution and type checking over a whole session. One
/// instance is used for the entire `check_program` call: `session_.types_` and
/// the caches persist across files so cross-file lookups and impl coherence
/// work, while per-file/per-function state is saved and restored around
/// each declaration.
class checker {
public:
  // ==========================================================================
  //  check.cpp
  // ==========================================================================

  checker(program_index &index, diagnostic_bag &diag,
          std::vector<bool> &file_has_errors);
  checker(const checker &) = delete;
  auto operator=(const checker &) -> checker & = delete;
  checker(checker &&) = delete;
  auto operator=(checker &&) -> checker & = delete;
  ~checker();

  /// Runs compile-time code on `backend`, which must outlive the checker.
  /// Null (the default) reports compile-time code as unable to run.
  auto set_comptime_backend(comptime_backend *backend) -> void;

  auto run(const std::vector<parsed_module> &inputs) -> void;

  auto take_synthesized_fragments() -> ast::ptr_vec<ast::node>;

  auto set_module_graph(const module_session_index &session_index,
                        const semantic_resolution_index &semantic_index)
      -> void;

  /// Finishes checking, emits the core of the program when checking found
  /// no error, and hands over what the stages after the checker read. Call
  /// once, after `run`.
  auto finish(const std::vector<parsed_module> &inputs,
              const semantic_options &options) -> checker_output;

  /// Reports a template that was not built for no reason of the user's.
  auto report_unbuilt_template(const core::emission_gap &gap,
                               file_id_type file) -> void;
  /// Reports each expression checking left without a type, each template left
  /// unbuilt, and the emitter's feature gaps, as errors at their constructs,
  /// as `options` asks.
  auto report_gaps(std::span<const core::emission_gap> gaps,
                   const std::vector<parsed_module> &inputs,
                   const semantic_options &options) -> void;

  /// Reports a feature the compiler does not build yet, in the words of the
  /// one list of them (`core::describe`).
  auto report_unbuilt(core::unbuilt feature, file_id_type file,
                      source_span span) -> void;
  auto report_unbuilt(core::unbuilt feature, source_span span) -> void {
    report_unbuilt(feature, file_.file_id_, span);
  }

  /// Reports a declaration written inside a function body, and keeps the
  /// names it would declare from being reported as undefined.
  /// Reports a declaration other than a `use` inside a function, and binds
  /// its name so that later uses of it are not reported as well.
  auto report_nested_declaration(const ast::node &node) -> void;

  /// Binds the names the declaration `node` would have made, so that a use of
  /// one is not reported after the declaration was.
  auto bind_as_reported(const ast::node &node) -> void;

  auto resolve_fmt_runtime_types() -> fmt_runtime_types;

  auto usize_type() -> type_id;
  /// The owned `string` of `std.string`, or the builtin `str` when the
  /// program has no standard library (some unit-test sessions).
  auto owned_string_type() -> type_id;

private:
  // Not `const`: `resolve_item_splices` (run before `build_method_table`/
  // `validate_impl_coherence`) injects splice-synthesized impls directly
  // into `index_.modules[...].impls`, so both of those functions — which
  // only ever iterate `index_.modules` — pick the synthesized impls up for
  // free, with no separate bookkeeping of their own.
  program_index &index_;

  diagnostic_bag &diag_;

  std::vector<bool> &file_has_errors_;

  /// Session-wide state: the type table, the node side tables, and the
  /// caches that persist across files and functions.
  struct session_state {

    /// Every diagnostic already emitted, keyed by level, file, message, and the
    /// spans it points at — see `emit_diag`, which is why this exists.
    std::unordered_set<std::string> emitted_diagnostics_;

    /// The session's type table.
    type_table types_{};

    /// Resolved type of every expression node visited by `infer_expr`
    /// (recorded there — see its wrapper — plus every pattern node visited by
    /// `check_pattern`). Several direct-`resolve_ident`-shaped bypasses also
    /// record here manually, since each resolves an ident's type from a
    /// declaration or binding directly rather than through `infer_expr`:
    /// `check_assignment`'s two branches (an assignment target resolved from
    /// an existing scope binding, and one resolved because no such binding
    /// exists), and `infer_call`'s three branches for a plain-identifier
    /// callee resolved as a real function reference (a scope binding, a
    /// same-module function, or an imported function — the remaining
    /// callee-name branches there are prelude magic forms like `println`/
    /// `panic` with no real declared type to record). The emitter reads it
    /// (`core::emit_source`).
    std::unordered_map<const ast::node *, type_id> node_types_;

    /// Written alongside `session_.node_types_`, read only by tests. It is the
    /// file each node in `node_types_` was checked under: a node carries a
    /// byte span with no file, so a pointer alone cannot say where it came
    /// from. Recorded in `record_expr_type`, which every typed expression
    /// passes through.
    std::unordered_map<const ast::node *, file_id_type> node_files_;

    /// Resolved type of every non-rest `ast::field_pattern` visited by
    /// `check_pattern`'s `struct_pattern` case — needed for shorthand fields
    /// (`{x}`), which have no sub-pattern node of their own to key
    /// `session_.node_types_` against. The emitter reads it
    /// (`core::emit_source`).
    std::unordered_map<const ast::field_pattern *, type_id>
        struct_pattern_field_types_;

    /// Resolved type of every non-`error` `ast::struct_field_init` shorthand
    /// field (`{x}`, `field.value == nullptr`) visited by
    /// `check_struct_literal` — these read an in-scope value directly rather
    /// than through `infer_expr`, so (like
    /// `session_.struct_pattern_field_types_`) they need their own map. The
    /// emitter reads it (`core::emit_source`).
    std::unordered_map<const ast::struct_field_init *, type_id>
        struct_literal_field_types_;

    /// Each struct literal field's *declared* type, as the literal's struct
    /// instance spells it (`list[int32]` for `list_into_iter[int32]`'s `src`).
    /// The emitter uses it to make a borrow or deref between the value and
    /// the field explicit.
    std::unordered_map<const ast::struct_field_init *, type_id>
        struct_literal_field_expected_;

    /// Per-call-site argument-to-parameter mapping, recorded in
    /// `check_call_args_against` — the only place a call is matched against
    /// a real declared parameter list (see `call_argument_mapping`'s doc
    /// comment in types.h for why a bare `fn(...)`-typed callee never gets
    /// an entry here). The emitter reads it (`core::emit_source`).
    std::unordered_map<const ast::call_expr *, call_argument_mapping>
        call_argument_mappings_;

    /// The expected type each call site was inferred under, recorded on the way
    /// into `infer_call` — the *fourth* and last source of a generic solution
    /// (`spec/generic-inference-design.md` §2). Keyed by call rather than held
    /// in a single member because argument checking runs first and infers
    /// nested calls of its own, which would clobber one.
    ///
    /// Only ever a fallback: `solve_generic_params` consults it after explicit
    /// arguments and after unification against the arguments, and
    /// `match_params` declines to overwrite a name already bound. So a hint can
    /// turn an unsolvable call into a solved one and can never re-solve a call
    /// the arguments already answered — which is what keeps `k_unknown_type`'s
    /// unify-with-everything rule from letting an unknown context quietly
    /// retype a well-understood call.
    std::unordered_map<const ast::call_expr *, type_id> call_expected_types_;

    /// Per call site, the type parameters `solve_from_expected_type` answered
    /// rather than the arguments. Read only to build the second note of §5.4:
    /// once a parameter can be solved from context, an error inside the
    /// instance has to say *which* context, or the binding appears to come
    /// from nowhere the user wrote.
    std::unordered_map<const ast::node *, std::vector<std::string>>
        expected_solved_params_;

    std::vector<instantiation_frame> instantiation_sites_;
    /// The chain that first asked for each instance, for what later stages
    /// report in it.
    std::unordered_map<const ast::func_decl *, std::vector<instantiation_frame>>
        instance_sites_;

    /// Every module-qualified or type-qualified call resolved by
    /// `infer_qualified_call`. The emitter reads it (`core::emit_source`).
    std::unordered_map<const ast::call_expr *, resolved_callee>
        resolved_callees_;

    /// Every value-position reference to a module-level function, recorded by
    /// `record_fn_value_reference`. The emitter reads it
    /// (`core::emit_source::resolved_fn_values`) because it cannot redo the
    /// import resolution that finds the declaration and its owning module.
    std::unordered_map<const ast::node *, resolved_callee> resolved_fn_values_;

    /// Every operator resolved against its operand's overload trait method:
    /// a `binary_expr` recorded by `require_operand_trait`, or a unary `-`
    /// (a `unary_expr`, the `neg` method) recorded by `check_neg_operand`.
    /// Inside a template, either may be a call through a bound. The emitter
    /// reads it (`core::emit_source`).
    std::unordered_map<const ast::node *, resolved_callee> operator_dispatches_;

    /// A compound assignment to a target whose type has the operator
    /// through an impl (`s += t` on a `string`): the operator's method,
    /// called on the target and the value, whose result is then assigned
    /// to the target (`check_compound_dispatch`).
    std::unordered_map<const ast::assign_stmt *, resolved_callee>
        compound_dispatches_;

    /// For every `<`/`<=`/`>`/`>=` entry `wire_ord_dispatch` adds to
    /// `session_.operator_dispatches_`, the `cmp` method's resolved return type
    /// (`ordering`) — `hir::lower_binary` needs it to type the intermediate
    /// `cmp(...)` call it synthesizes, and has no type-resolution machinery of
    /// its own to derive it from `resolved_callee::decl->return_type`.
    std::unordered_map<const ast::binary_expr *, type_id>
        ord_dispatch_result_types_;

    /// Every place expression's record (`place_record`): the `deref` and
    /// `deref_mut` calls and reference layers its uses go through, per
    /// segment for a dotted path, and the index impl methods an index of a
    /// user collection calls (`index_at`, `at_ref`, `at_mut`, `set_at`,
    /// recorded by `dispatch_index`). Read by `place_of` and the emitter.
    std::unordered_map<const ast::node *, place_record> places_;

    /// Sequence literals that construct a user collection through its
    /// `from_array` impl, recorded by `try_wire_from_array`.
    std::unordered_map<const ast::array_expr *, array_literal_conversion>
        array_literal_conversions_;

    /// Every interpolation segment's resolved rendering dispatch — see
    /// `interp_dispatch`'s doc comment in types.h. Populated by
    /// `check_interpolated_string`. The emitter reads it
    /// (`core::emit_source`).
    std::unordered_map<const ast::expr *, interp_dispatch> interp_dispatches_;

    /// The task each `async def` (keyed by its declaration) and each task
    /// block (`async:` and `on(ctx):`, keyed by the expression) makes —
    /// see `task_record`. The emitter reads it (`core::emit_source`).
    std::unordered_map<const ast::node *, task_record> task_types_;

    /// Every `T.name()` reflection call resolved against a type parameter of
    /// the instance currently being checked — see `type_param_reflection` in
    /// types.h. Populated by `infer_call`'s `lookup_type_param` branch. The
    /// emitter reads it (`core::emit_source`).
    std::unordered_map<const ast::call_expr *, type_param_reflection>
        type_param_reflections_;
    /// Reflection queries on a type parameter in a template body
    /// (`type_query`). Not copied to instances, which fold their own.
    std::unordered_map<const ast::call_expr *, type_query> type_queries_;
    /// Every reflection call on a concrete type or module (`T.fields()`,
    /// `T.kind()`, ...), mapped to its answer. The emitter reads it
    /// (`core::emit_source::reflection_folds`) and emits the constant in
    /// place of the call.
    std::unordered_map<const ast::call_expr *, reified_value> reflection_folds_;

    /// Every free, module-level `static def`. A plain `is_static` check can't
    /// tell such a function apart from an ordinary static *method* in an
    /// `impl`/`extend`/`trait` block, which has a real runtime body and must
    /// still be lowered. Populated by `register_static_functions`. The
    /// emitter reads it (`core::emit_source::comptime_only_functions`).
    std::unordered_set<const ast::func_decl *> comptime_only_functions_;
    /// The same functions by name, for `evaluate_derive_call` to find its
    /// `derive_<trait>` function. A later declaration of a name wins.
    std::unordered_map<std::string, const ast::func_decl *>
        static_functions_by_name_;

    /// Every `for` loop over a user `std.iter.iterator[T]` — see
    /// `iterator_loop_dispatch` in types.h. Populated by `check_body_node`'s
    /// `for_stmt` case. The emitter reads it (`core::emit_source`).
    std::unordered_map<const ast::for_stmt *, iterator_loop_dispatch>
        for_iterator_dispatches_;

    /// Comprehension clauses' iterator dispatches, keyed by the clause's own
    /// `iterable` node. A clause reaches the same loop lowering a statement
    /// `for` does, so it needs the same record. Absent for range, option and
    /// indexable iterables.
    std::unordered_map<const ast::node *, iterator_loop_dispatch>
        comprehension_iterator_dispatches_;

    /// Every struct/sum type found droppable — see `drop_plan` in types.h.
    /// Populated once by `resolve_drop_plans`, after the main per-function
    /// walk. Moved into `checker_output` by `finish`.
    std::unordered_map<type_id, drop_plan> drop_plans_;

    /// `fn() -> unit`, the type of a closure's drop glue (`drop_plan`).
    type_id closure_glue_type_ = k_unknown_type;

    /// Every `for ... => yield` comprehension's resolved constructor/push
    /// calls — see `comprehension_dispatch` in types.h. Populated by
    /// `infer_for_expr`.
    std::unordered_map<const ast::for_expr *, comprehension_dispatch>
        comprehension_dispatches_;

    /// `[v; n]` literals with a runtime repeat count, with the same
    /// `list[T]::new`/`push` pair a comprehension uses. A constant count goes
    /// through `from_array` instead. Keyed by the `ast::array_expr`.
    std::unordered_map<const ast::array_expr *, comprehension_dispatch>
        runtime_fill_dispatches_;

    /// `c.errors()` calls on a crew that collects errors: the `list[E]`
    /// `new`/`push` pair that builds the result. Keyed by the call node.
    std::unordered_map<const ast::call_expr *, comprehension_dispatch>
        crew_error_dispatches_;
    std::unordered_map<const ast::call_expr *, type_id> crew_error_task_types_;

    /// Calls of an `async def`: the task they make carries their arguments
    /// and nothing else. See `checker::carried_by`.
    std::unordered_set<const ast::call_expr *> async_calls_;
    /// What each checked lambda and `async:` block carries; null when one of
    /// its captures hides what it carries.
    std::unordered_map<const ast::node *, carried_values> carried_literals_;

    /// The crews in scope, by name: whether each collects errors and the task
    /// type of the first thing spawned into it (`k_unknown_type` until then).
    struct crew_scope {
      bool collects = false;
      type_id task_type = k_unknown_type;
    };
    std::unordered_map<std::string, crew_scope> crews_;

    /// Every `?` whose operand's error type needed a `from`-conversion to the
    /// enclosing function's declared error type, recorded by `infer_try`. The
    /// emitter reads it (`core::emit_source`).
    std::unordered_map<const ast::try_expr *, resolved_callee> try_conversions_;

    /// Paired with `session_.try_conversions_`: the enclosing function's full
    /// declared return type for each entry, needed by `hir::lower_try` to type
    /// the reconstructed `@err(...)` value. The emitter reads it
    /// (`core::emit_source`).
    std::unordered_map<const ast::try_expr *, type_id> try_conversion_types_;

    /// Owns every trait-default method clone `build_method_table` synthesizes
    /// (see `synthesized_method` in types.h) — lifetime must outlive
    /// `checker_output`, so `finish` moves it into the output.
    ast::ptr_vec<ast::func_decl> synthesized_decls_;

    std::vector<synthesized_method> synthesized_trait_defaults_;

    /// Every const-generic instance `name_generic_call` produced
    /// (see `const_generic_instance` in types.h). The clones themselves are
    /// owned by `session_.synthesized_decls_`, the same way trait-default
    /// clones are.
    std::vector<const_generic_instance> const_generic_instances_;

    /// The constants the const-generic instance currently being checked was
    /// instantiated with (`n` -> the `const_value` type slot, and `n` -> the
    /// plain integer). Empty while checking anything else, including the
    /// template these instances come from. `push_type_params` reads the first
    /// (so `index[n]` resolves to `index[3]` inside the instance, which is what
    /// gives a `try_from` real parameters to compare against), and
    /// `resolve_ident` reads the second (so a *value* use of `n` lowers to the
    /// literal `3` — there is no runtime parameter to load it from).
    type_scope const_param_slots_;

    /// While checking a monomorphized copy of a generic *method*
    /// (`find_or_check_generic_instance`): each type parameter
    /// name bound to the concrete type the call solved for it. The type
    /// analog of `session_.const_param_slots_`, consulted by
    /// `push_type_params`.
    type_scope type_param_slots_;

    /// The block-level type parameters of the `impl`/`extend` a method
    /// currently being checked belongs to (`impl[n: usize] ... for buf[n]`'s
    /// `n`), or `nullptr` outside of one. These never appear in the method's
    /// own `decl.type_params`, so `bind_value_params(decl.type_params)` alone
    /// never binds a value-kind one (`n`) as an ordinary value — only
    /// `push_type_params` sees it, and only as a *type*. `check_function`
    /// additionally runs `bind_value_params` over this list so a value-kind
    /// block parameter reads as a value in the body (`n as int32`) exactly
    /// like one of the method's own, in both the unresolved template check
    /// (`check_impl_decl`/`check_extend_decl`, abstract) and a concrete
    /// instance's check (`find_or_check_generic_instance`, resolved to
    /// `usize` either way — the concrete value itself flows separately
    /// through `session_.const_param_values_`/`record_const_param_reference`).
    const std::vector<ast::type_param> *enclosing_block_type_params_ = nullptr;

    /// One monomorphized instance per (declaration, solution) — so a call made
    /// a thousand times with `n == 3` compiles one `get$3` and not a thousand.
    /// Shared by every instantiation path (free function, method, higher-kinded
    /// method); see `find_or_check_generic_instance`, which also explains why
    /// the entry is inserted *before* the clone's body is checked. Values point
    /// into `session_.synthesized_decls_`.
    std::unordered_map<std::string, const ast::func_decl *> hk_instance_cache_;

    /// The name each function is compiled under, by its declaration, and
    /// every `module::name` given out (`function_name`).
    std::unordered_map<const ast::func_decl *, std::string> function_names_;
    std::unordered_set<std::string> taken_function_names_;

    std::unordered_map<std::string, int64_t> const_param_values_;

    /// Owns every `named_type` synthesized by `reinterpret_as_named_type`
    /// (see its doc comment) for the whole session — stable-address (a
    /// `vector<unique_ptr<T>>` only moves the pointer, never the pointee),
    /// same pattern as `session_.synthesized_decls_` above.
    ast::ptr_vec<ast::type_expr> synthesized_types_;
    /// The type each argument in brackets spells (`type_written_as`), owned by
    /// `synthesized_types_`. Null for one that spells none.
    std::unordered_map<const ast::expr *, const ast::type_expr *>
        written_types_;

    /// Splice-node -> resolved-fragment mapping: each `splice_expr` and
    /// `splice_stmt` resolved to the AST fragment it is lowered as. Absent
    /// when the splice never resolved to usable syntax (already diagnosed).
    /// Populated by the `splice_expr` case in `infer_expr_impl` and the
    /// `splice_stmt` case in `check_body_node`. The emitter reads it
    /// (`core::emit_source`).
    std::unordered_map<const ast::node *, const ast::node *> spliced_fragments_;

    /// Every item-level splice resolved to an injected `impl` block — see
    /// `synthesized_item_splice` in types.h. Populated by
    /// `resolve_item_splices`. The emitter reads it (`core::emit_source`).
    std::vector<synthesized_item_splice> synthesized_item_splices_;

    /// Which `(instantiation, trait)` pairs `ensure_derived_instance_impls`
    /// has already derived, as `"<type_id>#<trait>"`. Keyed by the *applied*
    /// type id rather than the declaration, so `box[int32]` and `box[str]`
    /// each derive their own impl instead of the first one seen serving both.
    std::unordered_set<std::string> derived_instances_;

    /// Top-level (item-position) `splice_stmt` node -> the `impl_decl` it
    /// resolved to, so `check_file`'s item loop knows to `check_item` the
    /// resolved impl instead of routing the splice node itself through
    /// `check_body_node` (which only understands statement/expression
    /// fragments) — see `resolve_item_splices`.
    std::unordered_map<const ast::node *, const ast::impl_decl *>
        item_splice_impls_;

    /// `type_decl` node -> every `impl_decl` `resolve_deriving_traits`
    /// spliced in for it (one per real-derivation-backed trait named in
    /// `deriving`, e.g. `show` *and* `eq`), so `check_file`'s item loop (and
    /// its `sub_module_decl` counterpart) know to *also* `check_item` each
    /// derived impl, in addition to (not instead of, unlike
    /// `session_.item_splice_impls_`) checking the `type_decl` itself normally
    /// — there is no literal splice AST node for `deriving` sugar to swap in
    /// for.
    std::unordered_map<const ast::node *, std::vector<const ast::impl_decl *>>
        derived_trait_impls_;

    /// Derived `impl_decl` -> the span of the `type ... deriving ...` that
    /// caused it. A derived impl's own `span` points into the quote it was
    /// built from in `src/std/deriving.cn`, so rendering a diagnostic at it
    /// against the *user's* file id lands on an arbitrary offset in the user's
    /// source — unreadable, and exactly the kind of message this compiler's
    /// stated philosophy forbids. `impl_report_span` consults this so an
    /// impl-level diagnostic about a derived impl points at the `deriving`
    /// clause the user actually wrote. Reachable in practice through `ord`,
    /// the first derived trait with a `requires` bound (`ord requires eq`):
    /// `type point = {...} deriving ord` alone is a real, reportable mistake.
    std::unordered_map<const ast::impl_decl *, source_span>
        derived_impl_origin_spans_;

    /// Owns the array literals that name the `from_array` constructor of each
    /// collection in a static value. Moved into `checker_output` by `finish`.
    ast::ptr_vec<ast::expr> static_conversion_literals_;

    /// Every reference to an evaluated `static let` whose value has no run-time
    /// form (a list of strings, a variant, ...), mapped to the static's name.
    /// Recorded rather than reported because compile-time code may read such
    /// a static; run-time code that reads one is reported when it is emitted.
    std::unordered_map<const ast::node *, std::string> unreadable_static_refs_;
    /// Every reference to a `static let` holding quoted syntax, mapped to the
    /// static. Compile-time code asks the compiler for its value.
    std::unordered_map<const ast::node *, const ast::static_decl *>
        static_fragment_refs_;

    /// Every read whose value is known while compiling and is written into
    /// the program where it is read: a `static` that needs no storage of its
    /// own, a part of a `static`, or a value parameter in a const-generic
    /// instance. Populated by `record_static_read` and
    /// `record_const_param_reference`.
    std::unordered_map<const ast::node *, reified_value> static_values_;

    /// The top-level statics stored once as globals, by declaration. Populated by `reify_static_global`. Moved into
    /// `checker_output` by `finish`.
    std::unordered_map<const ast::static_decl *,
                       static_global_def>
        static_global_defs_;

    /// Which side (`true` selects `if_body`) each function-body `static if`
    /// took, so the emitted branch cannot drift from the checker's. Absent
    /// where the checker could not resolve it (an un-instantiated template).
    /// Populated by `check_static_decl`'s `conditional_compilation` case.
    std::unordered_map<const ast::static_decl *, bool> static_if_taken_branch_;

    /// Owns the declarations of the globals that references in static values
    /// point at (`static_global_def::referent`). Moved into `checker_output`
    /// by `finish`.
    ast::ptr_vec<ast::static_decl> static_referents_;

    /// Every reference to a reified static global, mapped to the global's
    /// name. Populated by `record_static_read`.
    std::unordered_map<const ast::node *, std::string> static_global_refs_;

    /// A read of a field of a reified static global (`t.xs`), mapped to the
    /// field names from the global to the part. A read that only borrows
    /// the part reads it in place, as a projection of the global; a read
    /// that takes a value builds it again from `static_values_`. Populated
    /// by `record_static_read`.
    std::unordered_map<const ast::node *, std::vector<std::string>>
        static_part_paths_;

    /// Every reference to a `static` binding, however its value is lowered,
    /// mapped to the static's name; the ownership check rejects a write,
    /// `&mut` or move through one. Populated by `record_static_read`.
    std::unordered_map<const ast::node *, std::string> static_refs_;

    /// The pattern bindings that own what they bind and cannot change, keyed
    /// by `pattern_binding::key()`, mapped to whether a `let` made them. The
    /// ownership check rejects a `&mut` or `mut self` call on one. Populated
    /// by `check_pattern`.
    std::unordered_map<const void *, bool> immutable_pattern_bindings_;

    /// Every name a pattern binds, keyed by `pattern_binding::key()`.
    /// Populated by `pattern_binding_origin`.
    std::unordered_map<const void *, pattern_name> pattern_names_;

    /// Every `module_path_expr` that is field access on a value rather than a
    /// module reference, mapped to the type after each segment. Populated by
    /// `infer_value_rooted_path`.
    std::unordered_map<const ast::module_path_expr *, std::vector<type_id>>
        value_path_types_;

    /// In a template, the number of `deref` steps at each site, which
    /// each instance records for itself (`record_template_deref_count`).
    std::unordered_map<const ast::expr *, std::size_t> template_deref_counts_;
    std::unordered_map<const ast::module_path_expr *, std::vector<std::size_t>>
        template_path_deref_counts_;

    /// Calls built only to resolve an implicit `deref()` through the ordinary
    /// method-call machinery (`resolve_deref_step`). Nothing outside the
    /// checker refers to them; they are kept alive because instance checking
    /// may still name one as the site that asked for an instance.
    ast::ptr_vec<ast::expr> deref_probe_calls_;

    /// The module graph `validate_module_reference` resolves a module-rooted
    /// dotted path against. Null when `check_program` was called without
    /// them, in which case no module-rooted path is validated here.
    const module_session_index *session_index_ = nullptr;

    const semantic_resolution_index *semantic_index_ = nullptr;

    /// Module-rooted paths already validated, so a generic body checked once
    /// abstractly and once per instantiation reports a bad path once.
    std::unordered_set<const ast::module_path_expr *> validated_module_paths_;

    /// The names each `use` inside a function binds, or none for one that was
    /// reported, so a body checked twice reports it once.
    std::unordered_map<const ast::use_decl *,
                       std::optional<std::vector<import_binding>>>
        local_uses_;

    /// Every ordinary-code call to a comptime-only `static def` instance that
    /// `fold_static_call` ran while compiling, mapped to its result. The call
    /// names a function that is never lowered, so the value replaces it.
    std::unordered_map<const ast::call_expr *, reified_value>
        folded_comptime_calls_;

    /// The type parameters each call to a comptime-only generic `static def`
    /// solved to, recorded by `name_generic_call` (in the caller's
    /// own type parameters when the caller is generic). Compile-time code runs
    /// the template body, so the evaluator binds these (`comptime_call_type_
    /// args`) for `T.name()` and for a method on a `T` value to read.
    std::unordered_map<const ast::call_expr *, type_scope>
        comptime_call_type_slots_;

    /// Every `size_of[T]()`/`align_of[T]()`/`needs_drop[T]()` call, mapped to
    /// the type and question. The answer is not stored: the storage form
    /// answers from `runtime::value_layouts`, so it cannot disagree with the
    /// layout of the same type elsewhere. Populated by
    /// `infer_layout_query_call`.
    std::unordered_map<const ast::call_expr *, layout_query> layout_queries_;

    /// Every `ptr_cast[U](p)` call, mapped to the pointer type it produces.
    /// The cast generates no code, but the retype is the whole operation:
    /// without it a later `p[i]` would scale by the wrong stride. Populated by
    /// `infer_ptr_cast_call`.
    std::unordered_map<const ast::call_expr *, type_id> ptr_casts_;

    std::unordered_set<const ast::call_expr *> slice_from_raw_parts_calls_;

    /// Calls on a value of a method without `self` (`make().zero()`): the
    /// value says which type is meant and is no argument, but it is still
    /// evaluated, before the arguments. Populated by `infer_receiver_call`.
    std::unordered_set<const ast::call_expr *> unused_receiver_calls_;

    /// Calls with an argument already reported as the wrong type. A value
    /// parameter that argument would have fixed is left unsolved by it, and
    /// saying so again ("cannot tell what `n` is") would only restate the
    /// mismatch as a second, vaguer error.
    std::unordered_set<const ast::call_expr *> mismatched_argument_calls_;

    /// Every `uninit[T, N]()` call, mapped to its element type and slot count.
    /// The size is not stored; `runtime::value_layouts` lays the buffer out.
    /// Populated by `infer_uninit_call`.
    std::unordered_map<const ast::call_expr *, stack_buffer_request>
        stack_buffers_;

    /// Reified global name -> the module whose `static_decl` it came from, so
    /// a module reached only through one of its globals is still compiled.
    /// Populated by `reify_static_global`. Moved into `checker_output` by
    /// `finish`.
    std::unordered_map<std::string, std::string> static_global_owners_;

    /// Every `v[i]` the reasoning solver proved in bounds, so the run-time
    /// bounds check can be omitted. An index absent here is unproven, not
    /// unsafe. Populated by `check_index_in_bounds`.
    std::unordered_set<const ast::index_expr *> proven_in_bounds_;

    /// Owns the desugared body of every `try_from` call — see
    /// `build_try_from_fragment`. Moved into
    /// `checker_output::synthesized_fragments` by `finish`, since
    /// `spliced_fragments` points into these and later stages run after the
    /// checker is gone.
    ast::ptr_vec<ast::node> proof_fragments_;
    /// The copies of trait defaults that calls through a bound use
    /// (`restate_trait_defaults`).
    ast::ptr_vec<ast::expr> restated_defaults_;
    /// The `static if`s and `static for`s a `static def` runs as ordinary
    /// code (`rewrite_call_time_static`), kept alive in case anything still
    /// points at them.
    ast::ptr_vec<ast::node> retired_static_nodes_;
    /// Where each loop variable of a `static for` that is unrolled while
    /// checking is bound (`span_key`): a value known while checking.
    std::set<std::pair<std::size_t, std::size_t>> static_loop_bindings_;
    /// The initializer of each immutable `let` in a `static def`, by where
    /// it is bound: such a `let` holds a call-time value when its
    /// initializer reads one.
    std::map<std::pair<std::size_t, std::size_t>, const ast::expr *>
        comptime_let_initializers_;

    /// Every `pre` condition the solver proved from the callee's own
    /// parameter types, so nothing is emitted for it: the contract holds on
    /// every call. Populated by `check_call_preconditions`.
    std::unordered_set<const ast::contract_clause *> elided_contracts_;

    /// The conversion `accept` applied at each value boundary, keyed by the
    /// value's expression. The emitter writes out exactly this conversion.
    std::unordered_map<const ast::node *, conversion> conversions_;

    /// `conversions_` for a shorthand struct field (`{x}`), which has no
    /// expression of its own.
    std::unordered_map<const ast::struct_field_init *, conversion>
        shorthand_conversions_;

    /// How each method receiver, and each operand of an operator, index,
    /// interpolation or loop dispatch, reaches its parameter, keyed by the
    /// operand's expression (`record_lending`). The emitter applies it.
    std::unordered_map<const ast::expr *, lending> lendings_;

    /// Where a call or loop of the library reached a method of the program
    /// (`note_program_override`), and the blocks an error was laid at.
    std::vector<program_override> program_overrides_;
    std::set<std::tuple<file_id_type, byte_offset, std::string>>
        blamed_overrides_;

    /// Numbers the compiler-introduced binding each `try_from` desugaring
    /// needs, so two proofs in one function never collide.
    size_t proof_temporaries_ = 0;
  } session_;

  /// State for the file and module currently being checked.
  struct file_state {
    const module_members *module_ = nullptr;

    std::string module_name_;

    source_context file_id_{};

    bool file_no_prelude_ = false;
    bool sees_private_functions_ = false; ///< `ast::file`'s flag.
  } file_;

  /// One module parameter of a functor bound to its argument module during
  /// instantiation (`DB` → `main.postgres`).
  struct functor_arg_binding {
    std::string param_name;
    std::string arg_module_name;
  };

  /// A materialized functor instantiation whose cloned body has been
  /// *registered* (into `index_`, so its `impl`/`extend` members join the
  /// method table and coherence check) but not yet *checked*. Body checking is
  /// deferred until after `build_method_table`/`validate_impl_coherence` so a
  /// method call inside the body resolves against a complete method table.
  struct pending_functor_body {
    std::string synth_name;
    std::string owner_module; ///< Module the functor was declared in.
    file_id_type functor_file = 0;
    std::vector<functor_arg_binding> module_bindings;
    std::vector<const ast::type_decl *> types;
    std::vector<const ast::static_decl *> statics;
    std::vector<const ast::func_decl *> funcs;
    std::vector<const ast::impl_decl *> impls;
    std::vector<const ast::extend_decl *> extends;
    std::vector<const ast::trait_decl *> traits;
  };

  /// State for functor instantiation (modules as compile-time values).
  struct functor_state {
    /// AST nodes the checker synthesizes for functor instantiations (cloned
    /// functor-body items), owned here so they outlive the check.
    std::vector<ast::ptr<ast::node>> synthetic_nodes_;

    /// Memoized instantiations: canonical instantiation key → the sanitized
    /// module name its members were registered under. Guarantees one module
    /// identity per (functor, arguments) tuple, session-wide (applicative
    /// functor semantics, `spec/module-values-design.md` §4).
    std::unordered_map<std::string, std::string> functor_instances_;

    /// The names, by file, of instantiations that were reported, whose uses
    /// are not reported as undefined.
    std::unordered_map<file_id_type, std::unordered_set<std::string>>
        reported_aliases_;

    /// One entry per `def` cloned into a materialized functor instantiation,
    /// each tagged with its synthetic module name. The emitter reads it
    /// (`core::emit_source::functor_instances`).
    std::vector<functor_instance> functor_instance_decls_;

    std::vector<pending_functor_body> pending_functor_bodies_;
  } functor_;

  /// One entry per lambda currently being checked, innermost last.
  /// `function_.scopes_` is a flat stack with no notion of a function boundary,
  /// so this is what records where each lambda began and, when it declared an
  /// explicit capture list, which outer names it is allowed to reach across
  /// that boundary. A lambda with no list pushes an entry with `allowed` unset,
  /// so nested lambdas still compose correctly.
  struct capture_barrier {
    size_t scope_floor = 0;
    const ast::lambda_expr *lambda = nullptr;
    std::optional<std::unordered_map<std::string, ast::capture_mode>> allowed{};
    /// Listed names the body actually read, filled in as it is checked.
    std::unordered_set<std::string> used{};
    /// Listed names already diagnosed, so the "captured but never used"
    /// warning doesn't pile a second complaint onto a broken entry.
    std::unordered_set<std::string> invalid{};
    /// What the closure captures, and whether some capture hides what it
    /// carries (`opaque`). See `carried_by`.
    std::vector<carried_value> carried{};
    bool opaque = false;
  };

  /// The `?`s of a body whose result was not known where they were read. Each
  /// returns a failure from the body, so it is held against the result once
  /// the end of the body, or what the body is given to, says what that is.
  struct try_exits {
    struct exit {
      const ast::try_expr *expr = nullptr;
      type_id operand = k_unknown_type;
    };
    /// "function" or "lambda", for diagnostics.
    std::string_view owner;
    std::vector<exit> waiting{};
    std::optional<type_id> result{};
  };

  /// State for the function, lambda, or block currently being checked.
  /// `check_function_impl` saves this whole value on entry and restores it
  /// on exit.
  struct function_state {
    std::vector<std::unordered_map<std::string, value_binding>> scopes_{};

    std::vector<capture_barrier> capture_barriers_{};

    /// One entry per `async:` or `on(...)` body being checked: where it began
    /// in `scopes_`, and the outer locals it has read so far, which cross to
    /// whichever task runs the body.
    struct task_capture_use {
      std::string name;
      type_id type = k_unknown_type;
      carried_values carried;
    };
    struct task_boundary {
      size_t scope_floor = 0;
      std::vector<task_capture_use> captured;
    };
    std::vector<task_boundary> task_boundaries_{};

    std::vector<type_scope> type_params_{};

    type_id self_type_ = k_unknown_type;
    /// Whether the body's `self` is taken by value, so it is the function's
    /// own like any other parameter.
    bool owns_self_ = false;

    /// Associated-type names in scope for `self.<name>` references, valid
    /// while checking a trait's or impl's own members (see `check_trait_decl`
    /// and `check_impl_decl`).
    type_scope self_assoc_types_{};

    type_id return_type_ = k_unknown_type;

    /// Whether the statements being checked are in a function's or a lambda's
    /// body, and not in a `static if` at the top level of a file.
    bool in_function_ = false;

    bool return_annotated_ = false;

    /// While checking a function declared without a return type: the join of
    /// every `return <value>` and the tail seen so far.
    bool inferring_return_ = false;

    bool inferred_return_seen_ = false;

    type_id inferred_return_ = k_unknown_type;

    /// The body a `?` here leaves. Null outside every body, and in a
    /// parameter's default value, which has no function to leave.
    std::shared_ptr<try_exits> try_exits_{};

    bool in_contract_ = false;

    /// The function whose parameter's default value is being checked, and the
    /// scope its parameters are in. A default is evaluated by each call that
    /// leaves the argument out, where no parameter exists.
    struct default_value_scope {
      const ast::func_decl *decl = nullptr;
      size_t depth = 0;
    };
    std::optional<default_value_scope> default_value_{};

    /// Whether the contract condition currently being checked is a `post` —
    /// the only place `return` (the value the function returns, not the
    /// statement) may be named. See `resolve_ident`.
    bool in_postcondition_ = false;

    /// Whether the function body currently being checked belongs to a
    /// `generator def`; when true, `yield` is legal and its operand must
    /// match `function_.generator_item_type_` (see
    /// `infer_yield`/`check_function`).
    bool in_generator_ = false;

    /// Whether the body being checked is `async` (an `async def`, or inside
    /// an `async` block), and so may `await`.
    bool in_async_ = false;

    /// The execution context the code being checked runs on: `io` in an
    /// `async def`, switched by an enclosing `on(...)` block. `unknown` when
    /// the context is not one of the built-in ones, which turns off the
    /// `await` context check.
    type_id async_context_ = k_unknown_type;

    /// Whether the function body currently being checked is a comptime-only
    /// `static def` (template or instantiated clone alike) — see
    /// `session_.comptime_only_functions_`'s doc comment and `check_function`,
    /// which sets/restores this. Consulted by `try_fold_comptime_only_call` to
    /// avoid folding a nested call from *inside* such a body: that call is
    /// already handled by direct evaluator execution whenever this function
    /// itself is invoked at compile time, and its own body is never lowered.
    bool in_comptime_only_function_ = false;

    /// Whether the body being checked is a module-level `static def`'s, or a
    /// copy of one, which runs only while the program is compiled. A `static
    /// def` of a type is called at run time.
    bool in_static_def_ = false;

    /// How the bindings of the pattern being checked are held when no
    /// pattern above it reached the value through a reference:
    /// `let_binding` for a `let`, `parameter` for a by-value parameter,
    /// `pattern_binding` for `match`, `if let`, `while let` and `for`.
    /// Empty otherwise, and the bindings are aliases
    /// (`check_owning_pattern`).
    std::optional<binding_origin> owning_pattern_origin_{};
    /// Whether the pattern being checked reached its value through a shared
    /// reference somewhere above it, which makes its aliases read-only.
    bool pattern_through_shared_ = false;
    /// Whether the pattern being checked has no other branch to take when it
    /// fails, so that a diagnostic must not suggest one that may.
    bool pattern_must_match_ = false;
    /// The type of the subject as written, when a matching form read through
    /// its references before the head of the pattern is checked. A `&`
    /// pattern there matches the outermost of those references.
    struct pattern_head {
      type_id raw = k_unknown_type;
      /// A `&` pattern above has already matched a reference of the subject.
      bool below_ref = false;
    };
    std::optional<pattern_head> pattern_head_{};
    /// Whether the pattern being checked is below a `&` pattern, whose names
    /// copy the `copy` parts of the referent and only read the others.
    bool below_ref_pattern_ = false;

    /// How many block `static for` bodies enclose the code being checked. A
    /// nested one is unrolled by the outermost, once per its iteration.
    int static_for_block_depth_ = 0;

    /// Whether the function body currently being checked carries the `machine`
    /// modifier. Raw-pointer operations (`as_ptr`/`as_mut_ptr`, `ptr_cast`,
    /// indexing or dereferencing a `*T`/`*mut T`, and constructing a
    /// `uninit[T, N]`) are permitted only where this is set — that gating is
    /// the whole of what `machine` *means*
    /// (spec/specification/03-advanced/38-machine-layer.md), and until it
    /// existed the modifier was syntax with nothing behind it.
    bool in_machine_function_ = false;

    /// Nesting depth of "couldn't decide which branch, so check both" `static
    /// if` fallbacks (`resolve_static_if_branch` returned `nullopt` — an
    /// unresolved condition, most commonly one that depends on a still-abstract
    /// generic type parameter in the un-instantiated template pass every
    /// top-level function gets in addition to its per-call-site instantiation
    /// checks). A `static assert` reached only through one of those speculative
    /// branches has no more claim to being genuinely reached than its sibling
    /// branch does — the fallback exists to still catch real problems (typos,
    /// undefined names) in *both* candidates, not to certify either one as
    /// live. Diagnosing it as an unconditional failure would be a false
    /// positive for the extremely common "one `static if`/`static assert`
    /// chain per possible type, with a trailing `static assert false` standing
    /// in for the case no branch matches" pattern (`std.limits.max`): that
    /// trailing assert is only ever actually reached when every real
    /// instantiation's own concretely-bound condition already narrowed past
    /// it, which the *unresolved* pass can never know. See
    /// `check_static_decl`'s `assertion` case, the only consumer.
    int in_speculative_static_branch_ = 0;

    /// Whether a preceding sibling statement in the body list `check_body_
    /// nodes` is currently walking is already known (for the concrete
    /// instantiation being checked right now) to have returned — see
    /// `check_body_nodes`'s own comment for why every statement is still
    /// visited regardless, and `stmt_definitely_returns` for what counts.
    /// Saved/restored per `check_body_nodes` call so it never leaks into an
    /// unrelated sibling block (a nested `static if` branch, a lambda body,
    /// ...). Consulted by `check_static_decl`'s `assertion` case for the same
    /// reason `function_.in_speculative_static_branch_` is: a `static assert`
    /// reached only past a provably-dead earlier `return` has no more claim to
    /// being live than one reached through an unresolved branch does.
    bool in_known_unreachable_code_ = false;

    /// Enclosing `while`/`for` loops in the body currently being checked, used
    /// to reject `break`/`continue` that have no loop to act on. Saved and
    /// reset across every function and lambda body: a loop in the *enclosing*
    /// function is not a loop this body can break out of.
    unsigned loop_depth_ = 0;

    /// The innermost loop, when `loop_depth_` is not 0.
    const ast::node *loop_ = nullptr;

    /// Enclosing `async:` and `on(...)` blocks in the body being checked. Each
    /// runs as a task of its own, so `return` and `?` cannot leave it. Reset
    /// across a lambda body, like `loop_depth_`.
    unsigned task_block_depth_ = 0;

    type_id generator_item_type_ = k_unknown_type;

    /// Whether the function body currently being checked declares a general
    /// `some Trait[Args]` existential return type (never true together with
    /// `function_.in_generator_` — a `generator def`'s `some iterator[T]` stays
    /// on its own dedicated path, see `check_function`). While true, every
    /// return-point's inferred type is joined into
    /// `function_.existential_underlying_` instead of being checked against
    /// `function_.return_type_` directly, since `function_.return_type_` here
    /// is the fresh opaque id itself, not a real shape any concrete expression
    /// could match.
    bool checking_existential_return_ = false;

    type_id existential_underlying_ = k_unknown_type;

    /// The impl whose copy of a trait's default body is being checked. There,
    /// a method of that trait on `self` is this impl's, whatever other impls
    /// of the trait the type has.
    const impl_record *default_of_ = nullptr;

    /// The values a function with an existential return type returns
    /// (`return` values and an expression body), whose conversions to the
    /// underlying type are recorded once every return point is joined.
    std::vector<const ast::expr *> existential_returns_{};

    std::unordered_set<std::string> reported_undefined_{};

    /// Everything known about the values in scope at the point currently being
    /// checked — value-parameter domains, refined parameters' predicates, array
    /// lengths, preconditions, and (inside a branch) path conditions. Rebuilt
    /// per function by `collect_function_facts`, extended and truncated
    /// lexically by `fact_scope`. This is the left-hand side of every proof the
    /// compiler attempts; see `src/semantic/reason.h`.
    fact_set facts_{};

    /// Locals bound to `T.name()`, so `let n = T.name()` followed by
    /// `static if n == "int8"` narrows `T` the same way the direct form does.
    type_scope type_name_aliases_{};

    /// The template currently being checked, or `nullptr` outside one.
    const ast::func_decl *current_template_ = nullptr;
  } function_;

  /// What an inline `static for`'s yield reads, found while checking it
  /// (keyed by the declaration as written, never an instance's clone).
  struct static_for_reads {
    /// The yield reads a binding from outside the `static for` (a parameter,
    /// a local), so it must run when the program runs.
    bool runtime = false;
    /// Every expression in the yield rooted at one of the loop's own
    /// bindings — the name itself, `f.name`, `p.x.y` — outermost first.
    std::vector<const ast::expr *> loop_reads;
  };

  /// Compile-time evaluator backing `static let`/`static assert`/
  /// `static if`. One instance for the whole session (parallel to
  /// `cache_.static_types_`/`session_.types_`) so `static let` bindings
  /// evaluated while checking one file stay visible by name to `static`
  /// expressions in later files — see the compile-time evaluation design plan's
  /// confluence requirement.
  comptime::evaluator comptime_eval_;

  /// Caches of compile-time results, keyed by declaration or node.
  struct cache_state {
    std::unordered_map<const ast::static_decl *, type_id> static_types_;

    /// `imports_in_scope`'s answers, by where the checker stands. Filled by a
    /// `const` lookup, and cleared when an import is added.
    mutable std::map<
        std::tuple<const local_use *, const module_members *, file_id_type>,
        std::vector<const import_binding *>>
        imports_in_scope_;

    /// The modules whose `extend` blocks each context of `imports_in_scope_`
    /// sees through a `use`. Cleared with it.
    mutable std::map<
        std::tuple<const local_use *, const module_members *, file_id_type>,
        std::unordered_set<std::string>>
        used_modules_;

    /// The trait each `impl` implements (`trait_of_impl`).
    std::unordered_map<const ast::impl_decl *, const ast::trait_decl *>
        trait_of_impl_;

    /// The type inferred for `static for pat in iter => yield_expr`'s
    /// `for_yield` expression, keyed by the enclosing `static_decl`. Populated
    /// once in `check_static_decl` (the yield expression is type-checked a
    /// single time against the iterable's element type, not once per
    /// unrolled iteration); consulted by `check_body_node` so an inline
    /// `static for` used as a block's tail statement reports the type it
    /// actually produces instead of `unit`.
    std::unordered_map<const ast::static_decl *, type_id>
        static_for_yield_types_;

    /// What each inline `static for` yielded, evaluated by `check_static_decl`
    /// outside a generic template — read back by `unroll_static_for_inline`.
    /// One entry per iteration its guard keeps: the loop's bindings, by name.
    std::unordered_map<
        const ast::static_decl *,
        std::vector<std::unordered_map<std::string, comptime::value>>>
        static_for_values_;

    /// Every inline `static for` in a function body, unrolled: the values it
    /// yields, in iteration order (`static_for_elements_`), the
    /// `list[T]::new`/`push` pair that builds the list
    /// (`static_for_dispatches_`), and, when the yield runs at run time, one
    /// copy of the yield per iteration (`static_for_iterations_`).
    std::unordered_map<const ast::static_decl *, std::vector<reified_value>>
        static_for_elements_;

    std::unordered_map<const ast::static_decl *, comprehension_dispatch>
        static_for_dispatches_;

    std::unordered_map<const ast::static_decl *,
                       std::vector<static_for_iteration>>
        static_for_iterations_;

    std::unordered_map<const ast::static_decl *, static_for_reads>
        static_for_reads_;

    /// The `static if`s in a `static for` reported as undecided, once for
    /// all iterations.
    std::unordered_set<const ast::static_decl *> undecided_static_ifs_;

    /// A call to a `static def` in a block `static for`'s body that reads the
    /// loop bindings, so it is folded once per iteration
    /// (`static_for_block_iterations`) rather than once.
    struct static_for_call {
      const ast::func_decl *decl = nullptr;
      type_id result_type = k_unknown_type;
      type_scope type_slots;
    };
    std::unordered_map<const ast::call_expr *, static_for_call>
        static_for_calls_;

    /// A `static` expression in a block `static for`'s body, with its type:
    /// it is run once per iteration, as a call in `static_for_calls_` is.
    std::unordered_map<const ast::static_expr *, type_id>
        static_for_exprs_;

    /// The inline `static for`s whose yield is being checked, innermost last,
    /// each with the index of the scope holding its loop bindings.
    std::vector<std::pair<const ast::static_decl *, size_t>> static_for_yields_;

    /// The element type the context expects of the inline `static for` about
    /// to be checked as a block's statement (`check_body_node`).
    type_id static_for_expected_element_ = k_unknown_type;

    /// One value being worked out: a `static let` (its type or its
    /// initializer), or a value written in a type.
    struct evaluation {
      const ast::node *subject = nullptr;
      file_id_type file;
    };

    /// What is being worked out right now, outermost first. A subject asked
    /// for again while it is here needs its own value (`report_cycle`).
    std::vector<evaluation> evaluating_;

    /// The static whose value is being written into the program, whose module
    /// owns the globals its references point at.
    struct static_home {
      std::string name;
      std::string module;
    };
    std::optional<static_home> static_home_;
    /// The global each part of a static that a reference points at is stored
    /// as, by its place in `static_binding_values_` and its type.
    std::map<std::pair<const comptime::value *, type_id>, std::string>
        static_referent_names_;
    /// The operand of the `&` being checked.
    const ast::expr *borrowed_operand_ = nullptr;

    /// A read of a `static let` in a function that is checked while the
    /// static is worked out. The function may not be what the static needs (a
    /// method beside the one it calls), so the read is recorded when the value
    /// is known (`finish_static_reads`), and is a cycle only when the code
    /// that holds it is run before (`report_early_read`).
    struct early_read {
      const ast::expr *reference = nullptr;
      std::vector<std::string> path{};
      type_id type = k_unknown_type;
      const module_members *owner = nullptr;
      const module_members *module = nullptr;
      file_id_type file;
    };
    std::unordered_map<const ast::static_decl *, std::vector<early_read>>
        early_reads_;

    /// The value of each closed expression written in a type
    /// (`constant_in_type`); `nullopt` when it has none, which was reported.
    std::unordered_map<const ast::node *, std::optional<comptime::value>>
        type_constants_;

    /// How often a value in a type was asked for and is not known yet. What
    /// is worked out from a type meanwhile is not kept when this has moved.
    std::size_t missing_constants_ = 0;

    /// Set while a table of facts about every type is filled in, which must
    /// not count as needing a value that is being worked out.
    bool surveying_types_ = false;

    /// Set while a header is read whose values must wait for
    /// `checker::read_late_headers`.
    bool values_wait_ = false;

    /// The names in types, as the expressions they are evaluated as.
    ast::ptr_vec<ast::expr> names_in_types_;

    /// Unannotated `static let` bindings checked ahead of file order by
    /// `check_static_binding_early`, so file order does not check them again.
    std::unordered_set<const ast::static_decl *> early_checked_static_bindings_;

    /// Each `static let`'s evaluated compile-time value, keyed by declaration
    /// so same-named statics in different modules stay distinct — see
    /// `ensure_static_binding_evaluated`. `nullopt` records an initializer
    /// that failed to evaluate, so it is not retried (and re-diagnosed) at
    /// every later reference.
    std::unordered_map<const ast::static_decl *, std::optional<comptime::value>>
        static_binding_values_;

    /// The `static` bindings whose initializer failed with a reported error.
    /// A file that refers to one is marked failing (see
    /// `ensure_static_binding_evaluated`), so lowering never sees a reference
    /// to a binding that has no value.
    std::unordered_set<const ast::static_decl *> failed_static_bindings_;

    /// Every module-level function's declaring module and file, plus each
    /// monomorphized instance's (its template's) — see `function_owner`.
    std::unordered_map<const ast::func_decl *,
                       std::pair<const module_members *, file_id_type>>
        function_owners_;

    /// `index_.modules.size()` when `cache_.function_owners_` last scanned it.
    size_t function_owners_modules_ = 0;
    /// `traits_with_method`'s table: each trait that declares a method, by
    /// the method's name, with whether the method takes `self`. Rebuilt when
    /// `index_` has gained a module.
    std::unordered_map<std::string,
                       std::vector<std::pair<const ast::trait_decl *, bool>>>
        traits_by_method_;
    size_t traits_by_method_modules_ = 0;

    std::unordered_set<const ast::type_decl *> aliases_in_progress_;
    /// Aliases met again while they were being expanded, reported by
    /// `report_endless_aliases`.
    std::unordered_set<const ast::type_decl *> endless_aliases_;

    /// Cache of `param_types_for`'s result, so `check_function`'s own body
    /// check and `signature_params`'s call-site view agree on the same
    /// inferred types instead of independently guessing. Indices align 1:1
    /// with `decl.params`.
    std::unordered_map<const ast::func_decl *, std::vector<type_id>>
        inferred_param_types_;

    /// The functions not to probe (`check_function`): an instance, whose
    /// entry in `inferred_param_types_` a call gave it, and a function whose
    /// probe has started, which a call in its own body can check again. Any
    /// other entry is a function's own leaves, which a caller can make before
    /// the body is checked.
    std::unordered_set<const ast::func_decl *> never_probe_;

    bool methods_built_ = false;

    /// Every impl, trait-default, and `extend` method, filed for
    /// `method_resolver`. Filled by `build_method_table`, and appended to
    /// by `ensure_derived_instance_impls` for a generic `deriving` type.
    method_tables method_tables_;

    /// The function whose return type writes a `some Trait[Args]`, and the
    /// type its body gives, in terms of the function's own parameters.
    struct existential_source {
      const ast::func_decl *decl = nullptr;
      const std::vector<ast::type_param> *block = nullptr;
      const module_members *owner = nullptr;
      type_id hidden = k_unknown_type;
    };
    std::unordered_map<const ast::existential_type *, existential_source>
        existential_sources_;
    /// The `some` a generic instance's copy of a return type was made from.
    std::unordered_map<const ast::existential_type *,
                       const ast::existential_type *>
        existential_originals_;
  } cache_;

  // ==========================================================================
  //  check_diagnostics.cpp
  // ==========================================================================

  auto mark_error() -> void;

  auto emit_diag(const diagnostic &diag) -> void;

  /// Every error `emit_diag` has let through, so a pass can tell whether it
  /// reported anything.
  size_t errors_emitted_ = 0;

  /// Every error handed to `emit_diag`, a repeated one and one held by a
  /// probe included, so a check can tell whether what it just looked at is
  /// wrong wherever it runs.
  size_t errors_reported_ = 0;

  /// How many compile-time expressions enclose the one being checked: a
  /// `static let` initializer, a `static if`/`static assert` condition, a
  /// `static for` iterable or guard, a splice's operand. A call to a
  /// `static def` there is run by the evaluator, not folded for run-time
  /// code (`fold_static_call`).
  int comptime_expr_depth_ = 0;

  /// `errors_emitted_` when each call to a declared function now being
  /// checked began, innermost last. A call that already has an error is not
  /// folded (`fold_static_call`), so it gets no second one.
  std::vector<size_t> call_error_floors_;

  /// Checks `body` as a compile-time expression (`comptime_expr_depth_`).
  template <typename Body> auto as_comptime_expr(Body body) {
    ++comptime_expr_depth_;
    struct restore {
      int &depth;
      ~restore() { --depth; }
    } const guard{comptime_expr_depth_};
    return body();
  }


  auto error(source_span span, const std::string &message,
             const std::string &label) -> void;

  auto error_with_help(source_span span, const std::string &message,
                       const std::string &label, const std::string &help)
      -> void;

  auto value_slot_conflict(type_id expected, type_id found)
      -> std::optional<std::string>;

  [[nodiscard]] auto settle(type_id id) -> type_id;

  auto type_params_in_scope(type_id id) -> bool;

  auto type_params_in_scope_impl(type_id id, std::unordered_set<type_id> &seen)
      -> bool;

  auto flush_for(std::span<const type_id> roots,
                 const std::function<bool()> &answered = nullptr) -> void;

  auto demand(type_id id) -> type_id;

  auto demand_until(type_id settled, const std::function<bool()> &answered)
      -> type_id;

  auto demand_shape(type_id id) -> type_id;

  /// False when no solution could make the two agree.
  auto solve_leaves(type_id expected, type_id found) -> bool;

  /// Both types as the value boundary between them compares them: what is
  /// lent as a `&T`, or read through one, is compared with the `T`.
  [[nodiscard]] auto through_lending(type_id expected, type_id found)
      -> std::pair<type_id, type_id>;

  /// Whether a `have` would have to be lent as a `&mut` below another borrow
  /// to be a `need`, as an `a` or a `&a` would for `&&mut a`.
  auto misses_inner_mut(type_id need, type_id have) -> bool;

  /// Whether a value of type `have` is accepted where `need` is expected,
  /// at a value boundary: an argument, a returned value, an annotated
  /// binding, a field initializer, an assignment, a branch joined to an
  /// expected type. The leaf unknowns learn from the pair first. The one
  /// equality is `fits`. When the value is accepted and `site` is given,
  /// the conversion that makes it a `need` is recorded there
  /// (`session_.conversions_`).
  auto accept(type_id have, type_id need, const ast::node *site) -> bool;

  /// `compatible`, with the value parameters of the code being checked
  /// held rigid (ch. 33): a rigid parameter is never chosen to make two
  /// value slots equal.
  [[nodiscard]] auto fits(type_id need, type_id have) -> bool;

  /// Records the conversion from `have` to `need` at `site`.
  auto record_conversion(const ast::node &site, type_id need, type_id have)
      -> void;

  /// Records how the receiver or dispatch operand `operand`, whose place
  /// has type `have`, reaches its parameter: through its references, and
  /// lent as a `str` first when `lends_str`.
  auto record_lending(const ast::expr &operand, type_id have, bool lends_str)
      -> void;

  /// `record_lending` for an operand read at its own recorded type, lent as
  /// a `str` when it is a `string` and `need` is a `str` or `&str`.
  auto record_operand_lending(const ast::expr &operand, type_id need) -> void;

  /// `record_operand_lending` for both operands of an operator dispatched
  /// to a method of `target`.
  auto record_binary_lendings(const ast::binary_expr &binary, type_id target)
      -> void;

  /// A compound assignment `x op= y` to a target of type `target` that is not
  /// a number: dispatched to the operator's trait method when the target's
  /// type has one (`compound_dispatches_`), reported otherwise. `value` is
  /// the type of `y`.
  auto check_assignment_to_reference(const ast::assign_stmt &stmt,
                                     type_id target) -> void;

  auto check_compound_dispatch(const ast::assign_stmt &stmt, type_id target,
                               type_id value) -> void;

  /// Records the conversion of a body's value to `need` at the expression
  /// that gives it, through a tail `if` or `match` statement to each of its
  /// branches' tails, which take the body's type.
  auto record_tail_conversions(std::span<const ast::ptr<ast::node>> body,
                               type_id need) -> void;

  /// `record_tail_conversions` for one `match` arm.
  auto record_arm_conversion(const ast::match_arm &arm, type_id need) -> void;

  [[nodiscard]] auto needs_explicit_deref(type_id id) -> bool;

  auto report_deref_if_missing(const ast::expr *value, type_id expected,
                               type_id found) -> bool;

  auto require_explicit_deref(const ast::expr &operand, type_id raw) -> bool;

  auto report_missing_deref(const ast::expr &value, type_id found) -> void;

  /// `accept`, reporting a mismatch at `span`. `value` is the expression
  /// whose refinement is checked and whose missing `*` is reported; the
  /// conversion is recorded at `site`, or at `value` when `site` is null.
  auto type_mismatch(source_span span, type_id expected, type_id found,
                     std::string_view context, const ast::expr *value = nullptr,
                     const ast::node *site = nullptr) -> void;

  /// Whether two value slots are equal with the value parameters of the
  /// code being checked held fixed (`fits`'s rule for value slots).
  auto value_slot_holds(type_id expected, type_id found) -> bool;

  // ==========================================================================
  //  check_scopes.cpp
  // ==========================================================================

  auto push_scope() -> void;

  auto pop_scope() -> void;

  auto bind_value(std::string_view name, type_id type, binding_origin origin,
                  source_span span) -> void;

  auto lookup_value(std::string_view name) -> const value_binding *;

  auto note_capture_use(std::string_view name, size_t depth) -> void;

  /// The result of a scope-stack walk: the binding that was found (if any),
  /// and the innermost capture list that stands between the reference and
  /// that binding (if any). A non-null `blocked_by` with a non-null
  /// `binding` is the interesting case — the name exists in an enclosing
  /// function, but this lambda declared it out of reach.
  struct scope_lookup {
    const value_binding *binding = nullptr;
    const capture_barrier *blocked_by = nullptr;
    size_t depth =
        0; ///< Index in `function_.scopes_` the binding was found at.
  };

  /// Reports `name` when it is read in a parameter's default value and names
  /// a parameter of the same function. True when it reported.
  auto reject_parameter_in_default(std::string_view name, source_span span)
      -> bool;

  auto find_value_in_scopes(std::string_view name) -> scope_lookup;

  auto capture_barrier_blocking(std::string_view name)
      -> const capture_barrier *;

  auto emit_capture_not_listed(source_span span, std::string_view name,
                               const capture_barrier &barrier) -> void;

  static auto format_capture_names(
      const std::unordered_map<std::string, ast::capture_mode> &allowed)
      -> std::string;

  auto push_type_params(const std::vector<ast::type_param> &params) -> void;

  auto pop_type_params() -> void;

  auto bind_value_params(const std::vector<ast::type_param> &params) -> void;

  [[nodiscard]] auto in_abstract_type_param_scope() -> bool;

  auto lookup_type_param(std::string_view name) -> std::optional<type_id>;

  /// The module and member a dotted path names, one way of reading it.
  struct path_reading {
    const module_members *owner = nullptr;
    std::string member;
  };

  /// The readings of a dotted path whose owner is a module of the session, in
  /// the order they are tried: through an import that binds its first name,
  /// from its root module, then from the current module. `super` steps up
  /// from the current module. Each follows `pub use`, so the owner is the
  /// module that declares the member. The member need not exist.
  [[nodiscard]] auto
  readings_of_path(const std::vector<std::string> &path) const
      -> std::vector<path_reading>;

  /// The first reading of `path` whose owner has the member in `table`.
  template <typename Ref>
  [[nodiscard]] auto find_by_path(member_table<Ref> table,
                                  const std::vector<std::string> &path) const
      -> std::optional<scope_match<Ref>>;

  /// The first meaning of the bare `name` that `look_in(module, member)`
  /// answers: the declaration of `home`, then what an import binds the name
  /// to, then what a wildcard import brings in. An import of something
  /// `look_in` does not answer, like a function where a type is wanted, does
  /// not end the search.
  template <typename LookIn>
  [[nodiscard]] auto look_up_name(std::string_view name,
                                  const module_members *home,
                                  const LookIn &look_in) const
      -> std::invoke_result_t<LookIn, const module_members &,
                              const std::string &>;

  /// `look_up_name` for one kind of declaration, from the current module.
  template <typename Ref>
  [[nodiscard]] auto find_by_name(member_table<Ref> table,
                                  std::string_view name) const
      -> std::optional<scope_match<Ref>>;

  /// The declaration of one kind that a name or a dotted path means, the
  /// prelude included.
  template <typename Ref>
  [[nodiscard]] auto
  find_declaration(member_table<Ref> table,
                   const std::vector<std::string> &path) const
      -> std::optional<scope_match<Ref>>;

  /// The declaration of one kind that the prelude makes visible as `name`.
  template <typename Ref>
  [[nodiscard]] auto find_in_prelude(member_table<Ref> table,
                                     std::string_view name) const
      -> std::optional<scope_match<Ref>>;

  [[nodiscard]] auto
  session_owns_path_root(const std::vector<std::string> &path) const -> bool;

  /// Every import in scope where the checker stands. One that names what it
  /// brings in comes before every wildcard; otherwise the nearest is first:
  /// the `use`s inside the function, the parameters of a parameterized
  /// module, those of the module and the modules around it.
  [[nodiscard]] auto imports_in_scope() const
      -> const std::vector<const import_binding *> &;

  /// Adds to `diag`, about the unknown `name`, that a module imported with
  /// `*` declares it without `pub`.
  auto note_private_in_wildcard(diagnostic &diag, std::string_view name) const
      -> void;

  /// Brings the names of a `use` inside a function into scope, up to the end
  /// of the block it is in, after checking it.
  auto check_local_use(const ast::use_decl &use) -> void;

  /// The names a `use` inside a function binds, or none after reporting why it
  /// cannot be used.
  auto resolve_local_use(const ast::use_decl &use)
      -> std::optional<std::vector<import_binding>>;

  /// Whether the name `binding` brings in may be used here: a `use` inside a
  /// function may not hide what the name already means. Reports one that
  /// would.
  auto check_local_use_name(const import_binding &binding) -> bool;

  /// Adds to `diag`, which says that `name` means nothing here, a note at an
  /// import of it in a submodule of this file, which only the submodule sees.
  auto note_submodule_import(diagnostic &diag, std::string_view name) const
      -> void;

  [[nodiscard]] auto find_renamed_import(std::string_view name) const
      -> const import_binding *;

  /// The import that binds `name`, by name or through a wildcard.
  [[nodiscard]] auto find_import(std::string_view name) const
      -> const import_binding *;

  /// The import that binds `name` by name.
  [[nodiscard]] auto find_named_import(std::string_view name) const
      -> const import_binding *;

  /// The module an import takes its member from, or null for an import of a
  /// module.
  [[nodiscard]] auto import_source_module(const import_binding &binding) const
      -> const module_members *;

  // ==========================================================================
  //  Type resolution
  //
  //  `quiet` suppresses diagnostics; it is used when resolving foreign
  //  declarations (callee signatures, alias expansion) whose own checking
  //  pass reports problems at the declaration site.
  // ==========================================================================

  /// Ambient state for resolving a type expression: which module's members
  /// are in scope, an optional substitution for generic parameters (used
  /// when instantiating a generic declaration), and whether to also consult
  /// the live `function_.type_params_` scope stack (only true for types
  /// resolved in the context of the function/type/impl currently being
  /// checked).
  struct resolve_ctx {
    const module_members *module = nullptr;
    const type_scope *param_bindings = nullptr;
    bool use_type_param_stack = false;
    bool quiet = false;
    /// Whether `some Trait[Args]` (`existential_type`) may resolve to a real
    /// opaque type here. Only set for a function's own return-type position
    /// (`check_function`'s `decl.return_type` resolution and
    /// `signature_return_type`'s external view of the same node) — every
    /// other position (parameters, `let`/`var` annotations, struct fields,
    /// `where` bounds) rejects it with a targeted diagnostic instead, since
    /// there is no monomorphization to give it meaning anywhere else (see
    /// the existential-type-system plan's scope notes).
    bool existential_allowed = false;
    /// The function whose return type is read when `existential_allowed`, and
    /// the parameters of the block it is in: what a `some` there may mean
    /// depends on their answers.
    const ast::func_decl *returned_by = nullptr;
    const std::vector<ast::type_param> *returned_block = nullptr;
    /// Set where a bound belongs (`T: show`, an impl's trait). A trait named
    /// anywhere else is an error, since a trait is not a type.
    bool names_bound = false;
    /// Set for a declared type nothing can complete later: a parameter, a
    /// return type, a field. A generic type there needs its arguments.
    bool needs_arguments = false;
    /// When set, a *bare* generic name (`option`, a user generic struct/sum)
    /// may resolve to an unapplied constructor (`ctor_ref_kind`) of this
    /// arity — kind-directed resolution, only enabled where a higher-kinded
    /// slot is being filled: a trait argument for an `F[_]` parameter, or an
    /// `impl <hk-trait> for <ctor>` target. Everywhere else a bare generic
    /// name keeps its historical meaning (an instantiation with unknown
    /// arguments), so ordinary code is untouched.
    std::optional<size_t> expected_ctor_arity{};
    /// Whether this is the return type of a `generator def`. `some
    /// iterator[T]` there is a spelling of the concrete `generator[T]`, for
    /// the body and for every caller and copy of the function. It needs no
    /// trait `iterator` in scope.
    [[nodiscard]] auto returns_generator() const -> bool {
      return existential_allowed && returned_by != nullptr &&
             returned_by->modifiers.is_generator;
    }
  };

  // ==========================================================================
  //  check_type_resolution.cpp
  // ==========================================================================

  auto current_resolve_ctx() -> resolve_ctx;

  auto bound_resolve_ctx() -> resolve_ctx;

  auto declared_resolve_ctx() -> resolve_ctx;

  auto unresolved_trait_name(const ast::named_type &named,
                             const resolve_ctx &ctx) -> type_id;

  auto missing_type_arguments(const ast::named_type &named, std::size_t wanted,
                              const resolve_ctx &ctx) -> bool;

  // ==========================================================================
  //  Facts about types (ch. 19, Bounded Generics, rule 1)
  //
  //  What a generic body may rely on about `T` is exactly what its
  //  declaration says: `T`'s own bounds, its `where` bounds, everything those
  //  `require`, and the bounds of an enclosing generic block. An operation on
  //  a value of type `T` that no fact justifies is a mistake at the line that
  //  performs it — reported once, there, rather than once per instance from
  //  inside whatever called it.
  // ==========================================================================

  struct trait_prefix;

  /// One fact: the type implements `trait[args]`. The declaration is
  /// resolved where the bound was written, not looked up again by name where
  /// it is used — two modules may each declare an `iterator`, and the one a
  /// bound means is the one its own module sees.
  struct type_fact {
    const ast::trait_decl *trait = nullptr;
    std::vector<type_id> args;
    /// Not stated by a bound: an iterator is its own collection. A bound that
    /// says something else comes first (`prefer_stated`).
    bool by_rule = false;

    auto operator==(const type_fact &) const -> bool = default;
  };

  /// Everything the bounds in one place say about one type.
  struct type_facts {
    std::vector<type_fact> traits{};
    /// A `copy` bound: a value of the type copies.
    bool copies = false;
    /// A category bound (`T: numeric`): the builtin types it can be.
    std::optional<std::vector<type_id>> domain{};
  };

  using scoped_type_facts = std::vector<std::pair<type_id, type_facts>>;

  /// Declared facts, keyed by the subject's `type_id`: a parameter, or a type
  /// that mentions one (`list[T]`).
  ///
  /// Not scoped: a parameter is keyed on the declaration that introduced it
  /// (`type_table::type_param`), so its facts are the same wherever it
  /// appears — including in a nested generic that reads its enclosing
  /// block's `T`. A subject that is the same type outside the declaration
  /// goes in `scoped_facts_`.
  std::unordered_map<type_id, type_facts> declared_facts_;

  /// What the concepts in the bound of a `some A + c` say about it
  /// (`promised_facts`), found when first asked for.
  std::unordered_map<type_id, type_facts> promised_facts_;

  /// Facts that hold only in part of a program, innermost last. `self` inside
  /// a trait body is one by-name `type_param` shared by every trait, so what
  /// it implements depends on which trait is being checked. A `where` bound
  /// on a type the declaration has no parameter in (`where g: takes[T]`) says
  /// something about `g` in that declaration alone, and so does a method's
  /// bound on its block's parameter.
  scoped_type_facts scoped_facts_;

  /// The answers of `requires_copy`.
  std::unordered_map<const ast::trait_decl *, bool> requires_copy_;

  /// How the methods of a trait, and of the traits it requires, take `self`.
  struct trait_receivers {
    bool takes = false;   ///< One takes it by value.
    bool changes = false; ///< One takes it as `mut self`.
  };
  /// The answers of `receivers_of`.
  std::unordered_map<const ast::trait_decl *, trait_receivers>
      trait_receivers_;

  // ==========================================================================
  //  check_bounds.cpp
  // ==========================================================================

  static auto bound_terms(const ast::type_expr &bound)
      -> std::vector<const ast::type_expr *>;

  auto trait_home(const ast::trait_decl &trait)
      -> std::pair<const module_members *, file_id_type>;

  /// The concept a name or a path means here.
  auto find_concept_decl(const std::vector<std::string> &path)
      -> std::optional<concept_decl_ref>;

  template <typename Body>
  auto in_scope_of(const module_members *module, file_id_type file, Body body)
      -> decltype(body());

  auto add_fact_closure(const ast::trait_decl &trait, std::vector<type_id> args,
                        std::vector<type_fact> &out) -> void;

  static auto assoc_decl_of(const ast::trait_decl &trait, std::string_view name)
      -> const ast::associated_type_decl *;

  template <typename Body>
  auto in_trait_bounds(const ast::trait_decl &trait, type_id subject,
                       const std::vector<type_id> &args, Body body)
      -> decltype(body(std::declval<const resolve_ctx &>()));

  /// Calls `body(constraint, bound, ctx)` for each constraint of
  /// `concept_decl[args]` that puts a bound on a type, where the concept is
  /// declared and with `subject` as its first parameter. Stops at the first
  /// call that returns a type, and returns it.
  template <typename Body>
  auto in_concept(const ast::concept_decl &concept_decl, type_id subject,
                  const std::vector<type_id> &args, Body body)
      -> std::optional<type_id>;

  auto note_assoc_bound(type_id projection) -> void;

  /// The projections `note_assoc_bound` has recorded the facts of.
  std::unordered_set<type_id> assoc_bounds_noted_;

  auto check_index_mut_output(const ast::associated_type_def &def, type_id set,
                              std::string_view target, type_id key) -> void;

  auto report_required_copy(const ast::impl_decl &impl,
                            const ast::trait_decl &trait, type_id target)
      -> void;

  auto check_assoc_bounds(const ast::impl_decl &impl,
                          const ast::trait_decl &trait, type_id target,
                          const std::vector<type_id> &args) -> void;

  /// Takes back, on leaving a declaration, the facts it added to
  /// `scoped_facts_`.
  class declaration_facts {
  public:
    explicit declaration_facts(checker &owner)
        : owner_(owner), outer_(owner.scoped_facts_.size()) {}
    declaration_facts(const declaration_facts &) = delete;
    auto operator=(const declaration_facts &) -> declaration_facts & = delete;
    declaration_facts(declaration_facts &&) = delete;
    auto operator=(declaration_facts &&) -> declaration_facts & = delete;
    ~declaration_facts() {
      auto &facts = owner_.scoped_facts_;
      if (facts.size() > outer_) {
        facts.erase(facts.begin() + static_cast<std::ptrdiff_t>(outer_),
                    facts.end());
      }
    }

  private:
    checker &owner_;
    std::size_t outer_;
  };

  /// How far the facts a bound states reach.
  enum class fact_reach : std::uint8_t {
    everywhere,  ///< Into `declared_facts_`.
    declaration, ///< Into `scoped_facts_`, until the declaration is left.
    promise,     ///< Into `promised_facts_`.
  };

  /// What the concepts in the bound of the `some A + c` that `type` is say
  /// about it: a category's domain, and the traits in a concept's body.
  /// Empty for any other type.
  auto promised_facts(type_id type) -> const type_facts &;

  auto add_bound_facts(type_id subject, const ast::type_expr &bound,
                       const resolve_ctx &ctx,
                       fact_reach reach = fact_reach::everywhere) -> void;

  auto add_facts(type_id subject, const ast::trait_decl &trait,
                 std::vector<type_id> args, fact_reach reach) -> void;

  /// Records that `subject` copies. On a sum or a range this says that the
  /// parts it depends on copy.
  auto add_copy_fact(type_id subject, fact_reach reach) -> void;

  /// The facts about `subject` that a bound of `reach` adds to.
  auto facts_to_add(type_id subject, fact_reach reach) -> type_facts &;

  /// Records what the concept `concept_decl[args]` says about `subject`:
  /// a category's domain, and the trait bounds in the concept's body.
  auto add_concept_facts(type_id subject, const ast::concept_decl &concept_decl,
                         const std::vector<type_id> &args,
                         fact_reach reach = fact_reach::everywhere) -> void;

  /// Records what an already resolved `bound` says about its subject.
  auto add_core_bound_facts(const core::bound &bound) -> void;

  auto names_trait_or_concept(const ast::type_expr &bound) -> bool;

  auto record_declared_facts(
      const std::vector<ast::type_param> &params,
      const std::vector<ast::where_constraint> *where_constraints) -> void;

  /// The satisfaction terms `bound` states about `subject`, for the core
  /// (`core::bound`). A term that names nothing this compiler knows is left
  /// out, as `add_bound_facts` leaves it out.
  auto core_bound_terms(type_id subject, const ast::type_expr &bound,
                        const resolve_ctx &ctx) -> std::vector<core::bound>;
  auto core_bound_term(type_id subject, const ast::named_type &named,
                       const resolve_ctx &ctx) -> std::optional<core::bound>;
  /// The term for a trait or a concept already resolved to its declaration.
  auto core_bound_of(type_id subject, const ast::trait_decl *trait,
                     const ast::concept_decl *concept_decl,
                     std::vector<type_id> args) -> std::optional<core::bound>;

  /// The bounds each declaration states about its type parameters, by its
  /// parameter list (`record_declared_facts`); see `emit_source`.
  std::unordered_map<const std::vector<ast::type_param> *,
                     core::declared_bounds>
      declared_bounds_;

  /// The impl table and the trait and concept definitions of every module
  /// registered so far, for the core verifier's bound rules.
  auto build_bound_table() -> core::bound_table;

  // ------------------------------------------------------------------------
  //  Domains (ch. 19, Bounded Generics, rules 4 and 5)
  //
  //  A type parameter's domain is the finite set of builtin types it can
  //  still be, or no restriction at all. A category bound (`T: numeric`)
  //  gives it one; a `static if` on `T` narrows it inside the branch and past
  //  a branch that returns. What a body may do with a `T` beyond its trait
  //  facts is exactly what every member of the domain allows: a literal, a
  //  numeric cast, a builtin operator. An empty domain is code no `T` reaches,
  //  and every such rule holds of it vacuously.
  // ------------------------------------------------------------------------

  /// Sorted, duplicate-free.
  using type_domain = std::vector<type_id>;

  /// From `static if` narrowing, innermost last.
  std::vector<std::pair<type_id, type_domain>> scoped_domains_;

  /// Each `static if` in a template body that only an instance decides,
  /// and what each arm may assume (`static_if_arms`).
  std::unordered_map<const ast::static_decl *, static_if_arms> static_if_arms_;

  auto category_members(std::string_view category)
      -> std::optional<type_domain>;

  auto concept_category(const ast::concept_decl &concept_decl)
      -> std::optional<type_domain>;

  auto lent_self_type(receiver_mode mode) -> type_id;

  auto check_self_annotation(const ast::func_decl &decl, type_id type) -> bool;

  auto is_copy_concept(const ast::concept_decl &concept_decl) -> bool;

  auto names_copy(const ast::named_type &named) -> bool;

  /// Whether `trait` or a trait it `requires` requires `copy`, so that every
  /// type with the trait copies.
  auto requires_copy(const ast::trait_decl &trait) -> bool;

  auto receivers_of(const ast::trait_decl &trait) -> trait_receivers;

  /// Why a borrow does not have a trait that the value it lends has.
  enum class borrow_gap : std::uint8_t {
    none,
    takes,   ///< The trait takes the value, which the borrow cannot give.
    changes, ///< The trait changes the value, which a `&` does not allow.
  };

  /// What keeps `subject`, if it is a borrow, from `trait[args]`. A borrowed
  /// collection meets `into_iterator[E]` when a loop can go through the borrow
  /// and give an `E` (`lent_loop_gap`).
  auto borrow_gap_of(type_id subject, const ast::trait_decl &trait,
                     const std::vector<type_id> &args) -> borrow_gap;
  auto lent_loop_gap(type_id subject, type_id wanted) -> borrow_gap;

  /// What to do about the `borrow_gap` that keeps `subject` from `bound`; none
  /// when something else does.
  auto borrow_gap_help(type_id subject, const ast::type_expr &bound,
                       const resolve_ctx &ctx) -> std::optional<std::string>;
  auto borrow_gap_help(type_id subject, const ast::trait_decl &trait,
                       const std::vector<type_id> &args)
      -> std::optional<std::string>;
  auto iter_method_help(type_id collection) -> std::string;

  /// The element that keeps `subject` from the `into_iterator` a diagnostic
  /// spells `missing`, because its impl is only for elements that copy.
  auto uncopied_element(type_id subject, std::string_view missing)
      -> std::optional<type_id>;

  auto type_is_copy(type_id subject) -> bool;

  [[nodiscard]] auto is_sum_like(type_id id) const -> bool;

  /// Whether `id` is `copy` when its parts are: a sum, or a range.
  [[nodiscard]] auto copies_with_parts(type_id id) const -> bool;

  auto value_is_copy(type_id id) -> bool;
  /// Reports a loop over a borrow that needs more than the borrow lends: one
  /// that would move the elements out, take the collection, or run an iterator
  /// through a `&`.
  auto check_lent_loop(const ast::expr &iterable_expr, type_id iterable,
                       const iterator_loop_dispatch &route) -> void;

  /// `value_is_copy`, where `bound_says` answers for a type whose definition
  /// is not known: a parameter, `F[T]`, a `some A`, or one still open.
  auto copies_when(type_id id, const std::function<bool(type_id)> &bound_says,
                   std::unordered_set<type_id> &visiting) -> bool;

  /// Whether a bound in scope says that a value of `id` copies.
  auto bound_copies(type_id id) -> bool;

  /// The types without a known definition that have to copy for `id` to copy.
  struct copy_parts {
    /// `id` can copy, given that `needed` do.
    bool possible = false;
    /// `id` holds a type that is not known yet, which says nothing.
    bool open = false;
    std::vector<type_id> needed{};
  };
  /// `promised`: a `some A` counts as such a type, since the question comes
  /// from its own bound.
  auto parts_to_copy(type_id id, bool promised = false) -> copy_parts;

  /// `type_classes::copy_type_params`, as of now.
  auto everywhere_copied() -> std::unordered_set<type_id>;
  /// `type_classes::copy_when`, for the types interned so far.
  auto copies_by_parts() -> std::unordered_map<type_id, std::vector<type_id>>;

  /// The type parameters that the bounds of `facts` say copy.
  auto copied_params(const scoped_type_facts &facts) -> std::vector<type_id>;

  /// Reports each `copy` bound of a declaration that is on a type which can
  /// never copy (`where (T, T): copy`).
  auto report_copy_bounds(
      const std::vector<ast::where_constraint> &where_constraints) -> void;
  /// The type in `bound` on `subject` that a `copy` term there is on and that
  /// can never copy, if any.
  auto never_copied(type_id subject, const ast::type_expr &bound,
                    const resolve_ctx &ctx) -> std::optional<type_id>;

  /// What keeps a value from crossing to another task: the offending part
  /// (a raw pointer, or a function or task value), whether it had to be
  /// `share` where it was found rather than only `send`, and the innermost
  /// named type holding it, if any.
  struct concurrency_offense {
    type_id type{};
    bool need_share = false;
    std::optional<type_id> holder{};
  };

  /// The part that keeps values of `id` from crossing to another task
  /// (`send`), or from being read by several at once (`share`), or `nullopt`
  /// when they may. Both concepts are derived from a type's parts; a
  /// standard-library type or one with `impl send/share for` vouches for its
  /// own fields, and its type arguments are still checked.
  auto concurrency_offender(type_id id, bool need_share,
                            std::unordered_set<type_id> &visiting)
      -> std::optional<concurrency_offense>;

  /// For the standard `send` or `share` trait, whether it is `share`; empty
  /// for any other trait. Both are derived from a type's parts, not only
  /// from an `impl`.
  auto concurrency_trait(const ast::trait_decl &trait) -> std::optional<bool>;

  /// Checks the body of an `async:` or `on(...)` block, which runs as a task
  /// of its own: runs `check` with the block marked as a task boundary, so
  /// `return`, `?`, `break` and `continue` cannot leave it. Every context
  /// may run a task on another thread, so what it captured must be sendable.
  ///
  /// What the block carries is recorded under `key` (`carried_literals_`).
  auto check_task_body(const ast::node &key, source_span span,
                       const std::function<type_id()> &check) -> type_id;

  /// True for a `fn` or `task` type, whose values carry data their type does
  /// not show.
  auto hides_carried(type_id type) -> bool;

  /// What the `fn` or `task` value `expr` carries, followed back to where it
  /// was made: a lambda, an `async:` block, an `async def` call, a named
  /// function, or a `let` of one of those. Null when that origin is out of
  /// sight.
  auto carried_by(const ast::expr &expr) -> carried_values;
  /// Whether a method-syntax `async` call's task borrows its receiver
  /// through `&` (`self`, a `&T` first parameter) rather than taking it by
  /// value or through `&mut`; empty when the call has no callee record.
  auto receiver_is_shared_borrow(const ast::call_expr &call) const
      -> std::optional<bool>;
  /// The expression `carried_by` last lost sight of, for the diagnostic.
  const ast::expr *hidden_carrier_ = nullptr;

  /// Appends what moves with `expr` into a task: `expr` itself, or for a
  /// `fn` or `task` value what it carries. False when that is out of sight.
  auto append_carried(const ast::expr &expr, std::vector<carried_value> &out)
      -> bool;

  /// Requires each value in `carried` to be sendable (or shareable).
  /// Each is reported at its own span, else at `at`, with `what` and its
  /// own label.
  auto require_carried_sendable(const std::vector<carried_value> &carried,
                                std::string_view what, source_span at) -> void;

  /// Reports a `fn` or `task` value whose origin `carried_by` cannot see
  /// crossing to another task.
  auto report_hidden_carrier(type_id type, source_span span,
                             std::string_view what) -> void;

  /// Reports `what` (`return`, `?`) used inside an `async:` or `on(...)`
  /// block, which it cannot leave. True when it reported.
  auto reject_task_block_exit(source_span span, std::string_view what) -> bool;

  /// Reports `expr`, of type `type`, when it is not a task, which `form`
  /// (`c.spawn(...)`, `par:`) needs. True when it reported.
  auto reject_non_task(const ast::expr &expr, type_id type,
                       std::string_view form) -> bool;

  /// Requires what the task `task` carries (handed to `c.spawn`, `par`,
  /// `race` or `on(ctx, task)`) to be sendable.
  auto require_task_args_sendable(const ast::expr &task) -> void;

  /// Reports `value`, of type `type`, as unable to cross into a task when
  /// `concurrency_offender` finds a pointer in it. `what` names the use.
  auto require_sendable(type_id type, source_span span, std::string_view what,
                        bool need_share = false) -> void;

  static auto intersect_domains(const type_domain &a, const type_domain &b)
      -> type_domain;

  static auto subtract_domains(const type_domain &a, const type_domain &b)
      -> type_domain;

  static auto unite_domains(const type_domain &a, const type_domain &b)
      -> type_domain;

  auto domain_of(type_id param) -> std::optional<type_domain>;

  /// `id` as the enclosing `static if` arms let it be read: a type parameter,
  /// or an associated type of one, that can only be one type here is that
  /// type (`is_same[T.item, int64]()`), wherever it stands in `id`. Outside
  /// such an arm it is `id`.
  auto as_known_here(type_id id) -> type_id;

  /// The type `expr` had before `as_known_here`: what it is to the code
  /// after the arm. `found` when the two are one.
  [[nodiscard]] auto type_past_arm(const ast::node &expr, type_id found) const
      -> type_id;

  /// Each expression whose type an arm made more exact, with its own type.
  std::unordered_map<const ast::node *, type_id> types_past_arm_;

  /// The type parameter `arg` names, or the associated type of one
  /// (`T.item`): what a `static if` condition can be about. Reports nothing.
  auto condition_subject(const ast::expr &arg) -> std::optional<type_id>;

  /// The type every value of an arm's tail has to the code around the
  /// `static if`, given the type `tail` the arm found for it.
  auto arm_result(const std::vector<ast::ptr<ast::node>> &body, type_id tail,
                  type_id expected) -> type_id;

  auto is_rigid_param(type_id id) -> bool;

  /// Whether every member of `param`'s domain satisfies `pred` — false when
  /// the domain is unrestricted, since then nothing says any of it does.
  template <typename Pred> auto domain_all(type_id param, Pred pred) -> bool {
    const auto domain = domain_of(param);
    return domain.has_value() && std::ranges::all_of(*domain, pred);
  }

  auto check_literal_as_param(const ast::literal_expr &lit, type_id param,
                              bool negated) -> type_id;

  auto infer_cast(const ast::cast_expr &cast) -> type_id;

  auto check_cast(const ast::cast_expr &cast, type_id operand, type_id target)
      -> bool;

  auto check_cast_with_param(const ast::cast_expr &cast, type_id operand,
                             type_id target) -> void;

  // ------------------------------------------------------------------------
  //  `static if` narrowing (phase 9, rule 5)
  // ------------------------------------------------------------------------

  /// One term of a bound or of an `implements[T, C]()` query, resolved
  /// where it was written: the built-in `copy`, a trait with its arguments,
  /// or a concept.
  struct satisfaction_term {
    bool is_copy = false;
    const ast::trait_decl *trait = nullptr;
    std::vector<type_id> trait_args;
    const ast::concept_decl *concept_decl = nullptr;
  };

  /// What a `static if` condition says about one type parameter: the domain
  /// in its branch and in its `else`. One of the two is absent when nothing
  /// limited the parameter before, since "everything but these" is then no
  /// set.
  struct narrowing {
    type_id param = k_unknown_type;
    std::optional<type_domain> then_domain;
    std::optional<type_domain> else_domain;
  };

  auto reflected_name_of(const ast::expr &expr) -> std::optional<type_id>;

  auto builtin_named_by(const ast::expr &expr) -> std::optional<type_id>;

  /// The builtin scalar type a type argument names: `int64` in
  /// `is_same[T, int64]()`.
  auto builtin_scalar_argument(const ast::expr &arg) -> std::optional<type_id>;

  /// What `is_same[T, int64]()`, `is_integer[T]()` and the other category
  /// predicates of `std.traits` establish.
  auto predicate_narrowing(const ast::call_expr &call)
      -> std::optional<narrowing>;

  auto with_else(type_id param, const type_domain &then_domain) -> narrowing;

  auto narrowing_of(const ast::expr &condition) -> std::optional<narrowing>;

  auto implements_subject_of(const ast::expr &condition)
      -> std::optional<std::pair<type_id, satisfaction_term>>;

  /// The `std.traits` traits every member of `domain` implements — what a
  /// category bound promises beyond its literals and builtin operators.
  /// `T: numeric` lets a body call `x.show()` and pass `T` where `T: add` is
  /// needed, because every builtin number is both. Cached: a domain is a
  /// small sorted set, and the answer never changes within a session.
  std::map<type_domain, std::vector<type_fact>> domain_facts_cache_;

  auto domain_facts(const type_domain &domain) -> std::vector<type_fact>;

  auto facts_of(type_id type) -> std::vector<type_fact>;

  /// The bound on `type` that names `trait`, at any arguments.
  auto fact_on(type_id type, const ast::trait_decl *trait)
      -> std::optional<type_fact>;

  /// Whether nothing but its bounds is known about `type`.
  [[nodiscard]] auto only_bounds_say(type_id type) const -> bool;

  /// Whether a use of `trait` on `type` is decided by a bound and not by an
  /// impl: always for a type only its bounds are known of, and for any other
  /// type where a bound in scope names the trait and each instance can have
  /// its own impl. Without a bound that answers, such a use is an error.
  auto decided_by_bound(type_id type, const ast::trait_decl *trait) -> bool;

  /// Whether `&mut object[key]` is a call through a bound.
  auto borrow_decided_by_bound(const ast::index_expr &index) -> bool;

  /// Whether a bound in scope says what a loop over `type` yields.
  auto loop_decided_by_bound(type_id type) -> bool;

  /// Whether the bound `trait` at `key` decides an index of `object`.
  auto index_decided_by_bound(type_id object, std::string_view trait,
                              type_id key) -> bool;

  /// Whether a bound on `type` provides a method `name` that `prefix` admits.
  auto bound_provides(type_id type, std::string_view name,
                      const trait_prefix *prefix) -> bool;

  auto resolve_type(const ast::type_expr &type, const resolve_ctx &ctx)
      -> type_id;

  /// `id` with every `some Trait` in it replaced by the type behind it, which
  /// checks the function that returns it if that has not happened yet. One
  /// whose function is still being checked stays as it is.
  auto reveal(type_id id) -> type_id;

  auto hidden_type(type_id existential) -> type_id;

  auto mentions_existential(type_id id) -> bool;

  /// Whether `id` holds the `some Trait` written at `written`, at any
  /// arguments.
  auto writes_existential(type_id id, const ast::existential_type *written)
      -> bool;

  /// Runs `use` with what `type` hides, now or once the functions being
  /// checked have said it. What a value of a `some Trait` type does is typed
  /// by its bound; `use` names what it calls.
  auto with_revealed(type_id type, std::function<void(type_id)> use) -> void;

  auto flush_revealed() -> void;

  /// The help for a use of a `some Trait` value that needs `wanted`, which its
  /// type does not promise; nothing for any other type.
  auto promise_help(type_id subject, std::string_view wanted)
      -> std::optional<std::string>;

  /// The types `reveal` is reading, so that one that contains itself stops.
  std::vector<type_id> revealing_;

  struct pending_reveal {
    type_id type = k_unknown_type;
    std::function<void(type_id)> use;
    source_context file{};
    const module_members *module = nullptr;
    const ast::func_decl *current_template = nullptr;
  };
  std::vector<pending_reveal> pending_reveals_;

  auto resolve_existential_type(const ast::existential_type &ety,
                                const resolve_ctx &ctx) -> type_id;

  auto reinterpret_as_named_type(const ast::node &fragment)
      -> const ast::type_expr *;

  auto resolve_splice_type(const ast::splice_type &splice,
                           const resolve_ctx &ctx) -> type_id;

  // ==========================================================================
  //  check_type_resolution.cpp
  // ==========================================================================

  auto lookup_value_binding(std::string_view name, const resolve_ctx &ctx)
      -> std::optional<type_id>;

  auto name_poly(std::string_view name, const resolve_ctx &ctx)
      -> std::optional<linear_poly>;

  /// The polynomial a value of type `declared` written in a type denotes. A
  /// part of it that names no value parameter is worked out
  /// (`constant_in_type`).
  auto value_poly(const ast::node &node, const resolve_ctx &ctx,
                  type_id declared) -> std::optional<linear_poly>;

  /// The value of `node`, written in a type where a `declared` belongs: the
  /// name of a `static let` or a part of one, a call that can run at compile
  /// time, or any other expression of those. `nullopt` when it has none: it
  /// reads a parameter or a local, it names something else
  /// (`value_arg_problem_of` says what), or its evaluation failed, which is
  /// reported here.
  auto constant_in_type(const ast::node &node, const resolve_ctx &ctx,
                        type_id declared) -> std::optional<comptime::value>;

  /// The value of `node` before function bodies can be checked, when only
  /// numbers, statics made of numbers, and arithmetic on them have one.
  auto early_constant(const ast::node &node, int depth = 0)
      -> std::optional<int64_t>;

  /// Which of the names in an expression in a type stop it from having one
  /// value: a parameter in scope, or a local of the function around it.
  enum class open_name : std::uint8_t { none, parameter, local };
  auto open_name_in(const ast::node &node, const resolve_ctx &ctx) -> open_name;

  /// Whether the dotted `path` is a `static let`, or a part of one.
  auto names_static(const std::vector<std::string> &path) -> bool;

  /// The file `node` is written in, a file of `module`.
  auto file_holding(const ast::node &node, const module_members &module)
      -> file_id_type;

  auto value_arg_name(const ast::node &node) -> std::optional<std::string>;

  auto resolve_value_arg(const ast::node &node, const ast::type_param &param,
                         const resolve_ctx &ctx, source_span span) -> type_id;
  auto resolve_bool_value_arg(const ast::node &node,
                              const ast::type_param &param,
                              const resolve_ctx &ctx, source_span span)
      -> type_id;

  auto quiet_ctx(const resolve_ctx &ctx) -> resolve_ctx;

  auto value_slot_of(const ast::node &node, type_id declared,
                     const resolve_ctx &ctx) -> type_id;

  /// How a value written in a type falls outside what a type can hold.
  enum class value_arg_problem : std::uint8_t {
    none,      ///< Nothing is wrong with this part of it.
    too_early, ///< It has a value, but not before bodies are checked.
    open,      ///< Arithmetic on value parameters that is not linear.
    reported,  ///< The user has been told.
  };

  auto value_arg_problem_of(const ast::node &node, const resolve_ctx &ctx,
                            type_id declared) -> value_arg_problem;

  auto name_in_value_arg(const std::vector<std::string> &path, source_span span,
                         const resolve_ctx &ctx) -> value_arg_problem;

  auto report_value_arg(const ast::node &node, const resolve_ctx &ctx,
                        type_id declared) -> void;

  auto require_type_arg(type_id found, const ast::node &node,
                        const resolve_ctx &ctx) -> type_id;

  auto resolve_length_arg(const ast::node &node, const resolve_ctx &ctx)
      -> type_id;

  auto closed_length(type_id length) -> std::optional<uint64_t>;

  auto array_with_length(type_id element, type_id length) -> type_id;

  auto
  resolve_type_args(const std::vector<ast::type_arg> &type_args,
                    const resolve_ctx &ctx,
                    const std::vector<ast::type_param> *decl_params = nullptr,
                    bool takes_types = false) -> std::vector<type_id>;

  /// The arguments `named` gives `trait`: each is read as the parameter it
  /// answers says, a value or a type.
  auto resolve_trait_args(const ast::trait_decl &trait,
                          const ast::named_type &named, const resolve_ctx &ctx)
      -> std::vector<type_id>;

  // ==========================================================================
  //  Reasoning — building facts and goals from source
  //
  //  The bridge between the AST and `src/semantic/reason.h`. A predicate the
  //  user wrote (`self < n`, `x > 0`, `i < v.len()`) becomes a `goal_form`
  //  when it must be *proved* and a `fact_set` when it may be *assumed* —
  //  the same translation either way, differing only in what happens to the
  //  parts that fall outside the fragment: an unrepresentable goal cannot be
  //  proved, while an unrepresentable fact is simply forgotten.
  //
  //  Both translations carry a substitution, because a predicate is always
  //  written about `self` and the declaring type's value parameters, and must
  //  be re-stated about the actual value and the actual arguments before it
  //  means anything at a use site: `index[n]`'s `self < n`, applied to the
  //  argument `i` at a call in a function with its own `n`, is the goal
  //  `i < n`.
  // ==========================================================================

  // ==========================================================================
  //  check_reasoning.cpp
  // ==========================================================================

  auto param_id(const ast::type_param &param) -> type_id;

  auto value_var(type_id param) -> std::string;

  auto as_value_slot(type_id id) -> type_id;

  auto ident_var(const std::string &name) -> std::string;

  auto bindings_by_name(const param_subst &bindings) -> type_scope;

  /// One explicit compile-time argument, as written. The parameter it answers
  /// says whether it is a type (`explicit_type_argument`) or a value
  /// (`explicit_value_argument`).
  struct explicit_generic_arg {
    const ast::expr *value = nullptr;
    source_span span{}; ///< Span of the argument itself.
    /// The type it names, resolved where the call was written. A call through
    /// a bound solves under the bound's `self` (`find_bound_callee`), and a
    /// `self` in its brackets is still the caller's own.
    std::optional<type_id> resolved{};
  };

  /// A call's explicit compile-time arguments, in written order. Empty when
  /// the call names its callee bare and every parameter has to be read off
  /// the arguments instead.
  using explicit_generic_args = std::vector<explicit_generic_arg>;

  /// A trait written in front of a call: `shape.describe(s)`,
  /// `conv[int64].convert(g)`.
  struct trait_prefix {
    const ast::trait_decl *trait = nullptr;
    const ast::func_decl *method = nullptr; ///< As the trait declares it.
    std::vector<type_id> args{}; ///< Empty when the call has no brackets.
    std::string spelled{};       ///< The trait as the call writes it.
    /// The trait the call names, when `trait` is one it requires: `ord` in
    /// `ord.eq(a, b)`. The receiver has to have it, and what it requires of
    /// the receiver is what the call can mean.
    const ast::trait_decl *named = nullptr;
    std::vector<type_id> named_args{};

    /// The trait and arguments as written.
    [[nodiscard]] auto written_trait() const -> const ast::trait_decl & {
      return named != nullptr ? *named : *trait;
    }
    [[nodiscard]] auto written_args() const -> const std::vector<type_id> & {
      return named != nullptr ? named_args : args;
    }
  };

  /// One call argument matched to the parameter it fills, held until
  /// `check_call_args_against` decides the order to infer them in.
  struct pending_argument {
    const ast::expr *value = nullptr;
    const fn_param_info *target = nullptr;
  };

  /// What `check_call_args_against` needs to solve a generic callee's type
  /// parameters partway through checking its arguments, so a deferred lambda
  /// can be checked against a substituted parameter type. Absent for a call
  /// to a non-generic callee, which has nothing to substitute.
  struct generic_call_context {
    const ast::func_decl *decl = nullptr;
    const module_members *owner = nullptr;
    const explicit_generic_args *explicit_args = nullptr;
    const ast::expr *ufcs_receiver = nullptr;
    /// Bindings the caller already solved and is not re-deriving here. A UFCS
    /// call solves its first parameter against the receiver before the
    /// written arguments are looked at (`check_ufcs_call`), and that binding
    /// is exactly the one a bound needs as its subject — `it.map(f)` knows
    /// `I` from `it` and needs `where I: iterator[T]` to get `T`.
    const param_subst *seed = nullptr;
    /// The parameters of the block a method is declared in, when they are the
    /// call's to solve as well (`cell.make([1, 2])`).
    const std::vector<ast::type_param> *block_params = nullptr;
  };

  /// A narrowing obligation raised by one call argument, held back until the
  /// whole argument list has been seen — see `check_call_args_against`.
  struct deferred_narrowing {
    type_id expected = k_unknown_type;
    type_id found = k_unknown_type;
    const ast::expr *value = nullptr;
    source_span span;
  };

  auto atom_key(const ast::expr &expr, const predicate_subst &subst)
      -> std::optional<std::string>;

  auto solver_poly(const ast::expr &expr, const predicate_subst &subst)
      -> std::optional<linear_poly>;

  /// A translator that resolves bare names through `ident_var`.
  auto translator() -> predicate_translator;

  auto describe(const ast::expr &expr, const predicate_subst &subst)
      -> std::string;

  auto goal_from(const ast::expr &expr, const predicate_subst &subst,
                 bool negated) -> goal_form;

  auto facts_from(const ast::expr &expr, const predicate_subst &subst,
                  bool negated) -> fact_set;

  /// The narrowing engine over this function's facts. The engine reasons;
  /// the checker words and reports what it finds.
  auto fact_engine() -> narrowing_engine;

  auto known_facts_note(const goal_form &goal) -> std::optional<std::string>;

  auto goal_label(const goal_form &goal, std::string_view fallback)
      -> std::string;

  auto check_narrowing(type_id expected, type_id found, const ast::expr *value,
                       source_span span, std::string_view context,
                       const value_bindings *solved = nullptr) -> void;

  auto match_value_params(type_id param, type_id argument, value_bindings &out)
      -> void;

  auto assume_binding(std::string_view name, type_id type) -> void;

  auto assume_condition(const ast::expr *condition, bool negated) -> void;

  auto invalidate_facts(std::string_view name) -> void;

  auto collect_function_facts(const ast::func_decl &decl) -> void;

  auto type_name_candidates() -> std::vector<std::string>;

  auto emit_undefined_type(const ast::named_type &named, std::string_view name)
      -> void;

  auto instantiate_user_type(const ast::type_decl &decl,
                             std::string_view owner_module,
                             const ast::named_type &named,
                             const resolve_ctx &ctx) -> type_id;

  auto bindings_for_decl(const ast::type_decl &decl,
                         const std::vector<type_id> &args) -> type_scope;

  auto make_refinement_type(const ast::type_decl &decl,
                            std::string_view owner_module,
                            std::vector<type_id> args) -> type_id;

  auto check_type_bounds(const ast::type_decl &decl,
                         std::string_view owner_module,
                         const std::vector<type_id> &args,
                         const std::function<source_span(size_t)> &span_of)
      -> bool;

  auto make_user_type(const ast::type_decl &decl, std::string_view owner_module,
                      std::vector<type_id> args) -> type_id;

  auto argument_ctx(const resolve_ctx &ctx) -> resolve_ctx;

  auto check_ctor_against_expected(type_id head, std::string_view name,
                                   size_t arity, source_span span,
                                   const resolve_ctx &ctx) -> type_id;

  auto apply_resolved_head(type_id head, const ast::named_type &named,
                           const resolve_ctx &ctx) -> type_id;

  auto resolve_named_type(const ast::named_type &named, const resolve_ctx &ctx)
      -> type_id;

  auto user_type_shadows_builtin(std::string_view name, const resolve_ctx &ctx)
      -> bool;

  auto resolve_mut_type(const ast::mut_type &mt, const resolve_ctx &ctx)
      -> type_id;

  auto base_shape(type_id id) -> type_id;

  auto strip_refs(type_id id) -> type_id;

  auto
  type_param_comptime_values(const std::vector<ast::type_param> &type_params,
                             const type_scope &slots)
      -> std::vector<std::pair<std::string, comptime::value>>;

  // ==========================================================================
  //  check_type_resolution.cpp
  // ==========================================================================

  auto param_bindings_for_instance(const type_entry &instance) -> type_scope;

  auto member_resolve_ctx(const type_entry &instance,
                          const type_scope &bindings) -> resolve_ctx;

  /// While it lives, the checker stands in the module and the file a
  /// declaration was written in, so the names in it are looked up there and
  /// not where the declaration is used.
  class [[nodiscard]] declaring_scope {
  public:
    declaring_scope(checker &self, const module_members *module,
                    std::optional<file_id_type> file)
        : self_(self), saved_module_(self.file_.module_),
          saved_name_(self.file_.module_name_),
          saved_file_(self.file_.file_id_) {
      if (module != nullptr) {
        self.file_.module_ = module;
        self.file_.module_name_ = module->module_name;
      }
      if (file.has_value()) {
        self.file_.file_id_ = *file;
      }
    }
    declaring_scope(const declaring_scope &) = delete;
    auto operator=(const declaring_scope &) -> declaring_scope & = delete;
    declaring_scope(declaring_scope &&) = delete;
    auto operator=(declaring_scope &&) -> declaring_scope & = delete;
    ~declaring_scope() {
      self_.file_.module_ = saved_module_;
      self_.file_.module_name_ = saved_name_;
      self_.file_.file_id_ = saved_file_;
    }

  private:
    checker &self_;
    const module_members *saved_module_;
    std::string saved_name_;
    source_context saved_file_;
  };

  /// The scope the type `decl` of `module_name` was declared in.
  auto declaring_scope_of(const ast::type_decl *decl,
                          std::string_view module_name) -> declaring_scope;

  auto struct_fields_of(const type_entry &instance)
      -> const std::vector<ast::struct_field> *;

  auto struct_field_type(const type_entry &instance, std::string_view name)
      -> std::optional<type_id>;

  // Types that never end (`check_type_size.cpp`).

  /// A struct or sum declaration, and the type it is with its own parameters
  /// for arguments.
  struct declared_type {
    const ast::type_decl *decl = nullptr;
    std::string module;
    file_id_type file = 0;
    type_id type = k_unknown_type;
  };
  struct written_member;
  struct argument_flow;

  /// Reports each declaration that stores a value of itself, or that names
  /// itself with an argument that grows. Run before any body is checked.
  auto check_type_declarations_end() -> void;
  auto declared_types() -> std::vector<declared_type>;
  auto report_endless_aliases() -> void;
  auto report_growing_types(const std::vector<declared_type> &types) -> void;
  auto report_self_containing_types(const std::vector<declared_type> &types)
      -> void;
  /// Reports a type in use that contains itself only at its arguments
  /// (`node[nums]`, where `S.item` of `nums` is a `node[nums]`).
  auto report_infinite_values() -> void;
  /// Reports that dropping values keeps leading to new types, the last of them
  /// interned from `first` on.
  auto report_endless_drops(std::size_t first) -> void;
  auto report_endless_type(file_id_type file, source_span span,
                           std::string_view name, std::string label,
                           std::string help) -> void;
  auto mark_file_error(file_id_type file) -> void;

  auto members_as_written(type_id id) -> std::vector<written_member>;
  /// Makes the types that the members of every type interned from `first` on
  /// need, and theirs in turn, until there are no more. A pass over the whole
  /// table can then run once, and not once for each link of a chain.
  auto resolve_members_from(std::size_t first) -> void;
  /// The types whose values a value of `id` holds in place.
  auto stored_in(type_id id) -> std::vector<type_id>;
  /// Appends what `id`, the type of `member`, gives to the parameters of the
  /// types it names.
  auto collect_flows(type_id id, const argument_flow &member,
                     std::vector<argument_flow> &out) -> void;
  auto file_of_type(const type_entry &instance) -> std::optional<file_id_type>;
  /// How deep `id` nests: 1 for `int32`, 3 for `list[list[int32]]`.
  auto nesting_of(type_id id) -> std::size_t;
  /// The type of a member of `instance` written `written`: an error type for a
  /// member reported by the checks above, or one that nests too deep, which is
  /// reported here.
  auto member_type(const type_entry &instance, const ast::type_expr &written,
                   const resolve_ctx &ctx) -> type_id;

  /// Reports a member whose types have no end, once per program, and the type
  /// `start` whose arguments lead there. Answers the error type.
  auto report_endless_member(const type_entry &instance,
                             const ast::type_expr &written, type_id start,
                             std::string label) -> type_id;

  std::unordered_set<const ast::type_expr *> endless_members_;
  std::unordered_map<type_id, std::size_t> type_nesting_;
  /// How deep the type of a member may nest. No written type comes near it, so
  /// one that does is part of a chain without end.
  std::size_t deepest_member_ = 64;
  /// How many members lead from a type the program names to a type that only
  /// the members of others need, and the type the first of them is in. A type
  /// not listed is named by the program.
  struct member_chain {
    std::size_t length = 0;
    type_id start = k_unknown_type;
  };
  std::unordered_map<type_id, member_chain> member_chains_;
  /// The type `member_type` found for a member as written, by instance. Asking
  /// an impl for a `T.item` can make new inference variables, so asking again
  /// would keep the type table growing.
  std::unordered_map<const ast::type_expr *, std::unordered_map<type_id, type_id>>
      member_types_;
  /// How long such a chain may be. Types that grow only in a number
  /// (`counter[n + 1]`) never nest deeper, so this is what ends them.
  std::size_t longest_member_chain_ = 256;
  /// The same for types in a template's own parameters. `T.item.item` has no
  /// answer there that could end the chain, so it is cut short in silence and
  /// each instance follows its own. An expression of such a type starts a new
  /// chain (`infer_expr`), so a body can read as far as it is written to.
  static constexpr auto k_longest_open_chain = std::size_t{4};
  bool nesting_reported_ = false;

  /// The declared field `name` of a struct instance, or null.
  auto struct_field_decl(const type_entry &instance, std::string_view name)
      -> const ast::struct_field *;

  /// Reports a read, write, literal initializer or pattern of the field
  /// `name` of `instance` that the code being checked may not name, and
  /// returns whether it may. A field without `pub` belongs to the module
  /// that declares its type (and that module's descendants); a `file` field
  /// to the declaring file. Only that code can break the invariants the
  /// type's own functions keep, such as `string`'s length and block.
  auto check_field_visible(const type_entry &instance, std::string_view name,
                           source_span span) -> bool;
  auto sees_privates_of(std::string_view module_name) const -> bool;
  /// Reports `name`, a type, trait, concept or `static` of `owner` written in
  /// the code being checked, when that code does not see it. The rule is the
  /// one of `check_function_visible`.
  auto check_name_visible(const module_members *owner, const std::string &name,
                          source_span span) -> bool;
  /// The same for what a dotted path names.
  auto check_path_visible(const std::vector<std::string> &path,
                          source_span span) -> bool;
  /// Whether the code being checked may name `decl`, declared in
  /// `module_name` and the file `decl_file`. The rule is the field rule:
  /// `pub` anywhere, `file` in its file, otherwise the declaring module and
  /// its descendants.
  [[nodiscard]] auto sees_function(const ast::func_decl &decl,
                                   std::string_view module_name,
                                   file_id_type decl_file) const -> bool;
  /// Reports a call of a function that `sees_function` refuses, and returns
  /// whether the code may make it. `why` says what calls it, where the code
  /// does not name it.
  auto check_function_visible(const ast::func_decl &decl,
                              const std::string &module_name,
                              file_id_type decl_file, source_span span,
                              std::string_view why = {}) -> bool;

  auto sum_variants_of(const type_entry &instance)
      -> const std::vector<ast::sum_variant> *;

  auto find_variant(const type_entry &instance, std::string_view name)
      -> const ast::sum_variant *;

  auto variant_payload_types(const type_entry &instance,
                             const ast::sum_variant &variant)
      -> std::vector<type_id>;

  auto parts_mention_param(const type_entry &instance, std::size_t index)
      -> bool;

  /// Types `type_carries_borrow` has already answered for, under one choice
  /// of its two flags.
  struct borrow_answers {
    std::unordered_set<type_id> bearing;
    std::unordered_set<type_id> clear;
  };
  auto type_carries_borrow(type_id id, std::unordered_set<type_id> &visited,
                           bool params_bear = true, bool mutable_only = false,
                           const borrow_answers *known = nullptr) -> bool;

  /// Whether a value of `id` holds a handle to shared storage that can hold
  /// a borrow (`type_classes::cell_types`).
  auto type_holds_cell(type_id id, std::unordered_set<type_id> &visited)
      -> bool;
  auto compute_cell_types(std::size_t snapshot)
      -> std::unordered_set<type_id>;
  auto compute_borrow_bearing_types(std::size_t snapshot,
                                    bool params_bear = true,
                                    bool mutable_only = false)
      -> std::unordered_set<type_id>;

  auto collect_pointees(type_id id, std::unordered_set<type_id> &visited,
                        std::vector<type_id> &out) -> void;

  auto collect_components(type_id id, std::unordered_set<type_id> &visited,
                          std::vector<type_id> &out) -> void;

  /// Fills `type_classes::pointee_types` and `owned_components` for
  /// the first `snapshot` interned types.
  auto compute_reach_types(std::size_t snapshot,
                           const std::unordered_set<type_id> &own_bearing,
                           type_classes &out) -> void;

  auto resolve_own_drop(type_id id) -> std::optional<resolved_callee>;

  auto resolve_drop_plan(type_id id, std::unordered_set<type_id> &visiting)
      -> std::optional<drop_plan>;

  auto mentions_type_var(type_id id, std::unordered_set<type_id> &seen) -> bool;

  auto mentions_type_var(type_id id) -> bool;

  auto collect_type_vars(type_id id, std::vector<type_id> &out,
                         std::unordered_set<type_id> &seen) -> void;

  auto settle_interned_types() -> void;

  auto resolve_every_drop_plan() -> void;

  auto resolve_drop_plans_from(std::size_t first) -> void;

  /// The concrete members of every closed struct and sum instance in the
  /// type table, for `checker_output::shapes`. Run from `checker::finish`,
  /// after the table is settled and before it is moved out.
  [[nodiscard]] auto compute_aggregate_shapes() -> aggregate_shapes;

  /// Adds to `into` the shape of every closed struct and sum instance it does
  /// not have yet. With `settled_only`, a shape that still names an unknown
  /// type is left out, so a later call can add it once the type is settled:
  /// compile-time code lays its values out while checking is under way.
  ///
  /// With `open`, it covers the other side instead: the types that mention a
  /// template parameter (and no inference variable), for `open_shapes`.
  auto add_aggregate_shapes(aggregate_shapes &into, bool settled_only,
                            bool open = false) -> void;

  /// The members of every struct and sum type that mentions a template
  /// parameter, for `checker_output::open_shapes` (read only by `src/core`).
  [[nodiscard]] auto compute_open_aggregate_shapes() -> aggregate_shapes;

  auto param_name_of(const ast::param &param) -> std::string;

  auto param_types_for(const ast::func_decl &decl, const module_members *owner)
      -> const std::vector<type_id> &;

  auto has_unannotated_params(const ast::func_decl &decl) -> bool;

  auto generic_param_bindings(
      const ast::func_decl &decl,
      const std::vector<ast::type_param> *enclosing_block_params) -> type_scope;

  auto signature_params(
      const ast::func_decl &decl, const module_members *owner, bool skip_self,
      const std::vector<ast::type_param> *enclosing_block_params = nullptr)
      -> std::vector<fn_param_info>;

  /// Notes a returned value of a function whose result is inferred: the
  /// first one is the result, and each later one is accepted as it, with
  /// its conversion recorded at `site` (null for a body's tail statement,
  /// which `record_tail_conversions` covers).
  auto note_inferred_return(type_id found, source_span span,
                            const ast::node *site) -> void;

  /// What a value given to `return` is expected to be where the returns say
  /// what the function gives: an array literal in it takes its type from
  /// another `return`, before or after it.
  auto expect_inferred_return(const ast::node &value) -> type_id;

  /// The same for the value that ends the body `stmts`, called before the
  /// body is checked.
  auto expect_inferred_tail(const ast::ptr_vec<ast::node> &stmts) -> type_id;

  /// For a generic function, in its own parameters (`result_under`).
  /// Checks the body of `decl` ahead of its turn, for what a signature
  /// cannot say of its result. False when it is being checked, was already, or
  /// cannot be checked.
  auto check_body_early(const ast::func_decl &decl, const module_members *owner)
      -> bool;

  auto inferred_return_of(const ast::func_decl &decl,
                          const module_members *owner) -> type_id;

  std::unordered_map<const ast::func_decl *, type_id> inferred_returns_;

  /// What a trait says an impl's method returns, for a method that does not
  /// write it.
  struct trait_result {
    type_id type = k_unknown_type;
    std::string trait_name;
  };
  std::unordered_map<const ast::func_decl *, trait_result> trait_results_;

  /// Reports `fn` when its body gives another type than its trait declares.
  /// Says nothing until both are known.
  auto require_trait_result(const ast::func_decl &fn) -> void;

  std::unordered_set<const ast::func_decl *> return_inference_started_;

  /// The result of a function that is not known yet, as the calls made
  /// meanwhile see it: a leaf that the function's returns answer.
  std::unordered_map<const ast::func_decl *, type_id> recursive_returns_;

  /// A body being checked, outermost first. `reaches` is the lowest index of
  /// a body whose unknown result this one, or one checked from inside it,
  /// asked for. Bodies that reach each other are one group, and the results of
  /// a group are settled when its outermost body ends.
  struct result_frame {
    const ast::func_decl *decl = nullptr;
    std::size_t reaches = 0;
  };
  std::vector<result_frame> result_frames_;

  /// A checked body whose result waits for the end of its group.
  struct group_result {
    const ast::func_decl *decl = nullptr;
    type_id result = k_unknown_type;
    std::size_t reaches = 0;
    file_id_type file{};
    const module_members *module = nullptr;
  };
  std::vector<group_result> group_results_;

  /// A call within a group at other types than the callee's own parameters:
  /// `result` is what the callee returns under `answers`.
  struct restated_result {
    const ast::func_decl *callee = nullptr;
    param_subst answers;
    type_id result = k_unknown_type;
  };
  std::vector<restated_result> restated_results_;

  /// Answers the restated results whose callee's result has no leaf left, or,
  /// with `with_leaves`, no unanswered one but a number's, for a callee that
  /// waits for nothing more.
  auto settle_restated_results(bool with_leaves) -> void;
  /// Settles the results that waited for the body that ends now, whose own
  /// result `recursive_returns_` already has.
  auto settle_group_results() -> void;
  /// Stores the result a body gave `decl` for its callers.
  auto store_inferred_return(const ast::func_decl &decl, type_id result)
      -> void;

  std::unordered_set<const ast::func_decl *> early_checked_;

  /// The one method the next `impl` or `extend` block checked is checked
  /// for: a call needs its result before the block's turn.
  const ast::func_decl *only_method_ = nullptr;

  /// The functions whose bodies are being checked. Compile-time code cannot
  /// run one: its records are not complete.
  std::unordered_set<const ast::func_decl *> bodies_in_progress_;

  auto signature_return_type(
      const ast::func_decl &decl, const module_members *owner,
      const std::vector<ast::type_param> *enclosing_block_params = nullptr)
      -> type_id;

  /// What a call of `decl` gives when its parameters are `answers`, for a
  /// result written or inferred. `unknown` when the body has not said yet.
  auto result_under(const ast::func_decl &decl, const module_members *owner,
                    const std::vector<ast::type_param> *block_params,
                    const param_subst &answers) -> type_id;

  auto fn_type_of(const ast::func_decl &decl, const module_members *owner)
      -> type_id;

  // ==========================================================================
  //  check_calls.cpp
  // ==========================================================================

  [[nodiscard]] auto passing_of(type_id type) const -> param_passing;

  auto explicit_value_bindings(const generic_call_context *generic)
      -> value_bindings;

  auto check_call_args_against(const ast::call_expr &call,
                               const std::vector<fn_param_info> &params,
                               std::string_view callee_name,
                               source_location decl_location,
                               value_bindings *solved_out = nullptr,
                               const generic_call_context *generic = nullptr,
                               const std::function<void()> &check_body = {})
      -> void;

  // ------------------------------------------------------------------
  //  One call pipeline
  //
  //  A callee finder fills a `call_callee`; `check_call` runs the stages
  //  below over it. Slice 1 of phase 5 moves the free-function forms (bare,
  //  imported, module path, `f[A](...)`) and UFCS onto it; slice 2 the
  //  static members (`find_static_callee`).
  // ------------------------------------------------------------------

  /// How the receiver of a method-syntax call reaches the callee.
  enum class receiver_use : std::uint8_t {
    none,        ///< No receiver: free function, static member, function value.
    self_param,  ///< `x.m(...)` on a `self` method; `self` is not in `params`.
    first_param, ///< UFCS, or a receiver-style method: the receiver fills the
                 ///< first declared parameter, which `params` leaves out.
  };

  enum class callee_form : std::uint8_t {
    free_function, ///< A module-level `def`, by any path, or through UFCS.
    member,        ///< A method or static of an impl, `extend`, or trait default.
    bound_member,  ///< A trait method reached through a bound on a type parameter.
    fn_value,      ///< A closure, `fn`-typed value, or generic lambda copy.
  };

  /// What a callee finder found. The pipeline looks nothing up again.
  struct call_callee {
    callee_form form = callee_form::free_function;
    const ast::func_decl *decl = nullptr;   ///< Null for `fn_value`.
    const module_members *owner = nullptr;
    file_id_type decl_file{};               ///< The file `decl` was written in.
    const method_entry *method = nullptr;   ///< `member`: block parameters,
                                            ///< target pattern, fixed bindings,
                                            ///< trait name, file.
    const ast::trait_decl *trait = nullptr; ///< `bound_member`.
    std::vector<type_id> trait_args{};        ///< `bound_member`: the fact's arguments.
    receiver_use receiver = receiver_use::none;
    const ast::expr *receiver_expr = nullptr;
    /// The receiver's type after `deref` steps, or the type a static is called
    /// on (`list[int32]`, a solved `C`, `int64`). Unknown for a bare-named
    /// generic target (`box.make(40)`), whose block parameters solve from the
    /// arguments.
    type_id self_type = k_unknown_type;
    std::string target_name{};                ///< For records and instance names.
    explicit_generic_args explicit_args{};    ///< Brackets, from any spelling.
    const ast::expr *callee_node = nullptr; ///< Gets the callee's `fn` type.
    std::string display_name{};               ///< `f`, `box.make`, `T.zero`.
    type_id fn_type = k_unknown_type;       ///< `fn_value` only.
    /// `fn_value` only: checks the body of the lambda being called and
    /// answers its `fn` type. Run once the arguments that have a type of
    /// their own are checked, so the body sees what its parameters are.
    std::function<type_id()> check_body{};
  };

  /// The callee's signature as this call sees it, before solving.
  struct call_signature {
    std::vector<fn_param_info> params;           ///< Written arguments fill these.
    std::optional<fn_param_info> receiver_param; ///< `first_param` only.
    std::vector<fn_param_info> all_params;       ///< Declaration order, for preconditions.
    /// Block parameters then the method's own, the order of
    /// `instance_generic_args` and of the core callee's `generic_args`.
    std::vector<const ast::type_param *> generic_params;
    /// Block parameters from `self_type`; a `bound_member`'s trait
    /// parameters from its fact (its `self` is read as the bound's type
    /// parameter, so it needs no slot); the UFCS receiver's bindings.
    param_subst seed;
    /// A receiver-style member's own parameters as its receiver answers
    /// them (`bind`'s `A` from an `option[int32]`). Kept out of `seed`,
    /// which naming reads as the block's solution.
    param_subst receiver_bindings;
    bool generic = false;
  };

  /// Stage 1. Reads params under `decl_file`, with the block's parameters in
  /// scope; for a `first_param` receiver, splits off the first parameter and
  /// seeds the callee's parameters from the receiver's type.
  auto callee_signature(const call_callee &callee) -> call_signature;

  /// Stage 1 for a `bound_member`: the trait method's parameters with `self`
  /// read as the bound's type parameter, and the trait's parameters seeded
  /// with the fact's arguments.
  auto bound_callee_signature(const call_callee &callee) -> call_signature;

  /// Runs `body` with `self` naming a `bound_member`'s type parameter, as
  /// the trait's signatures are written, and with `trait_file` in the
  /// trait's module and file. Solving and bound checks stay in the caller's
  /// file, where their diagnostics belong.
  template <typename Body>
  auto in_bound_scope(const call_callee &callee, bool trait_file, Body body)
      -> decltype(body());

  /// Stage 2. Brackets: rejected with one message when the callee has no
  /// compile-time parameters; otherwise kept for solving.
  auto bind_explicit_args(const ast::call_expr &call, const call_callee &callee,
                          const call_signature &sig) -> bool;

  /// Stage 3. `check_call_args_against` with a `generic_call_context`
  /// whenever `sig.generic`, and `check_call_preconditions`. Returns the
  /// value bindings the arguments determined.
  auto check_call_arguments(const ast::call_expr &call,
                            call_callee &callee, call_signature &sig)
      -> value_bindings;

  /// The type of an argument the call has to wait for: its parameter has a
  /// structure to match (`xs: &list[T]`), nothing says yet what kind of type
  /// the argument is, and nothing else in the call answers `T`.
  auto argument_to_wait_for(const ast::call_expr &call,
                            const call_callee &callee,
                            const call_signature &sig,
                            const value_bindings &solved)
      -> std::optional<type_id>;

  /// Whether `type` is written with the compile-time parameter `param`.
  auto names_parameter(type_id type, const ast::type_param &param) -> bool;

  /// Stage 3 for a `fn_value`: positional arguments only, against the
  /// parameter types the `fn` type lists.
  auto check_fn_value_arguments(const ast::call_expr &call,
                                call_callee &callee, const call_signature &sig)
      -> value_bindings;

  /// Stage 4. Solves the callee's compile-time parameters: a free function's
  /// through `solve_generic_call`; a member's block parameters from
  /// `self_type` (already in `sig.seed`) or the arguments, which are added to
  /// `sig.seed`, then its own parameters, the arguments against the solution
  /// and the bounds. Empty when `!sig.generic` or when solving failed (and
  /// said why).
  auto solve_call_callee(const ast::call_expr &call, const call_callee &callee,
                         call_signature &sig, const value_bindings &solved)
      -> std::optional<generic_solution>;

  /// Stage 4 for a `member` or `bound_member`: the block's parameters (none
  /// for a bound member, whose trait's are in the seed), then the method's
  /// own, then the arguments against the solution and the bounds.
  auto solve_member_callee(const ast::call_expr &call,
                           const call_callee &callee, call_signature &sig,
                           const value_bindings &solved)
      -> std::optional<generic_solution>;

  /// Reports a self method's block parameter that the receiver's type does
  /// not mention (`extend[T, U] wrap[T]`): no receiver can say what it is.
  auto report_block_param_not_on_receiver(source_span span,
                                          const ast::type_param &type_param,
                                          std::string_view method,
                                          bool trait_method) -> void;

  /// Stage 5 for a `bound_member`: the result under the solution, and the
  /// callee left to each instance, which names the impl's method.
  auto name_revealed_call(const ast::call_expr &call, const call_callee &callee,
                          const generic_solution &solution) -> void;

  auto name_bound_call(const ast::call_expr &call, const call_callee &callee,
                       const call_signature &sig,
                       const std::optional<generic_solution> &solution)
      -> type_id;
  /// The template's record of a call through a bound
  /// (`resolved_callee::bound`): the trait method, its own arguments, and
  /// the bound's `Self` and trait arguments. `nullopt` when the trait method
  /// has no `trait_method_signatures` entry, or an argument is unsettled;
  /// the call then has no record and the template does not build as core.
  /// `own` are the arguments of the method's own parameters.
  auto bound_call_record(const call_callee &callee,
                         std::optional<std::vector<type_id>> own)
      -> std::optional<resolved_callee>;

  struct pending_open_param_call;

  /// A call to a method with an unannotated parameter, whatever kind of
  /// receiver it has: the method's body says what the parameter is, for this
  /// call's block, so the call is queued like one to such a function
  /// (`queue_open_param_call`).
  auto check_open_member_call(const ast::call_expr &call,
                              const call_callee &callee, call_signature &sig,
                              const value_bindings &solved) -> type_id;

  /// The queued form of a call to a member with an unannotated parameter,
  /// whose block is instantiated at `target`. `params` are the types of the
  /// parameters after the receiver.
  auto open_member_call(const ast::call_expr &call, const call_callee &callee,
                        type_id target, const std::vector<type_id> &params)
      -> pending_open_param_call;

  /// Stage 5. Records the callee, names its instance, and returns the call's
  /// type, reading the result type under `decl_file` after the arguments.
  auto name_call(const ast::call_expr &call, const call_callee &callee,
                 const call_signature &sig,
                 const std::optional<generic_solution> &solution) -> type_id;

  /// Records how a method call's receiver reaches its parameter.
  auto record_receiver_lending(const call_callee &callee,
                               const call_signature &sig) -> void;

  /// Whether `trait` is the standard `drop`. A program's own trait of that
  /// name is a trait like any other.
  auto is_standard_drop(const ast::trait_decl *trait) -> bool;

  /// Reports a call of the standard `drop`'s method. The owner of the value
  /// drops it as well, so the call would drop it twice (chapter 17).
  /// `check_call` refuses every such call; `drop.drop(x)` is refused at the
  /// trait's name, whatever `x` is.
  auto refuse_drop_call(const ast::call_expr &call) -> type_id;

  /// The pipeline, for every callee form: free functions, members (static,
  /// self and receiver-style), members through a bound, and function values.
  auto check_call(const ast::call_expr &call, const call_callee &callee)
      -> type_id;

  /// Whether a member call names an instance of its block: a generic block,
  /// or a non-generic one over an applied target (`impl_needs_instance`).
  auto member_needs_block_instance(const call_callee &callee) -> bool;

  /// The type a member call's block is instantiated at: `self_type`, or the
  /// block's target pattern under the solved block parameters.
  auto member_target(const call_callee &callee, const param_subst &block)
      -> type_id;

  /// Stage 5 for a solved member call outside a template: names the
  /// instance now, or once the solution's leaves settle.
  auto name_member_solution(const ast::call_expr &call,
                            const call_callee &callee, const param_subst &block,
                            const generic_solution &solution,
                            bool check_bounds) -> void;

  /// Names one concrete member instance and records it as the call's
  /// callee; null when its bounds fail or it cannot be built (reported).
  auto name_member_instance(const ast::call_expr &call,
                            const call_callee &callee, type_id target,
                            const param_subst &block,
                            const generic_solution &solution,
                            bool check_bounds) -> const ast::func_decl *;

  /// The solution a member instance is named and built with: the block's
  /// value parameters carried in, and for a member generic only through its
  /// block, the suffix `$mangle(target)` plus `discriminator`.
  auto member_instance_solution(const call_callee &callee, type_id target,
                                const param_subst &block,
                                const generic_solution &solution)
      -> generic_solution;

  /// The naming stage's instance: `display(target)::m$own` for a member
  /// with its own parameters, `entry(target).name::m$mangle(target)` for
  /// one generic only through its block. Checks nothing and records
  /// nothing; null when the instance cannot be built (reported).
  auto member_instance(const ast::node &site, const call_callee &callee,
                       type_id target, const param_subst &block,
                       const generic_solution &named)
      -> const ast::func_decl *;

  /// A call in a template written in its parameters, named by each
  /// instance (`replay_call`). `solution` is the template's solution of a
  /// free function's own parameters; a member is solved again.
  /// Inside a template, the generic arguments of a call to a template
  /// callee (`resolved_callee::template_args`): the block's parameters from
  /// `block`, then the callee's own from `solution`, in the caller's
  /// parameters. `nullopt` when any of them is unsettled (unless
  /// `allow_leaves`, for a probed body whose leaves are its implicit
  /// parameters), and for an implicit-generic callee, whose arguments
  /// `record_open_param_template_args` reads from the call instead.
  auto template_call_args(const call_callee &callee, const param_subst &block,
                          const generic_solution &solution,
                          bool allow_leaves = false)
      -> std::optional<std::vector<type_id>>;

  /// `template_call_args` into `call`'s record now, or, when an argument
  /// is a leaf still open (`b.map((x: T) => 1)`, whose `U` is the literal's
  /// type), once the leaves settle (`finish_template_call_args`).
  auto record_template_call_args(const ast::call_expr &call,
                                 const call_callee &callee,
                                 const param_subst &block,
                                 const generic_solution &solution) -> void;
  /// Fills the template arguments `record_template_call_args` waited for.
  auto finish_template_call_args() -> void;
  struct pending_template_call_args {
    const ast::call_expr *call = nullptr;
    call_callee callee;
    param_subst block;
    generic_solution solution;
  };
  std::vector<pending_template_call_args> pending_template_call_args_;

  /// Inside a template, `template_call_args` for a dispatch record's callee:
  /// `method` of a generic impl reached on `target` (an index, a `for` loop,
  /// a list literal, a `deref` step), whose block arguments come from
  /// matching its target pattern against `target`, and whose own come from
  /// `own`. Empty outside a template, for a target that mentions no
  /// template parameter, and when an argument has not settled.
  auto dispatch_template_args(const method_entry &method, type_id target,
                              const generic_solution &own)
      -> std::vector<type_id>;

  /// After an instance replays a template's call that recorded
  /// `template_args`: queues the arguments the instance's call must name its
  /// callee's instance at (the template's, under the instance's answers) for
  /// `check_replayed_template_args`.
  auto check_replayed_args(const ast::call_expr &call,
                           const ast::call_expr &clone, instance_subst &subst)
      -> void;

  /// After a flush, once the instances it made are recorded: each queued
  /// replay that named an instance of the template's callee named it at the
  /// expected arguments (`instance_generic_args`). A mismatch is a checker
  /// bug, asserted. Consumes the queue; runs at the end of `run_impl` and
  /// again after `checker::finish`'s flush, which replays more calls.
  auto check_replayed_template_args() -> void;

  struct replayed_template_call {
    const ast::call_expr *clone = nullptr;
    const ast::func_decl *callee_template = nullptr;
    std::vector<type_id> expected;
  };
  std::vector<replayed_template_call> replayed_template_calls_;

  auto defer_call(const ast::call_expr &call, const call_callee &callee,
                  std::optional<generic_solution> solution) -> void;

  /// Reports a call through a bound of a method that takes `self` by value
  /// in an instance whose receiver, a `self_type`, is a borrow. Only
  /// `into_iterator` lets a borrow meet such a trait, for the loops that copy
  /// the elements out (`borrow_lacks_ownership`).
  auto report_borrow_taken(const ast::call_expr &call, const call_callee &callee,
                           type_id self_type) -> bool;

  /// The instance half of every deferred call: rebuilds the callee on the
  /// instance's types (a method is looked up again on the receiver) and
  /// runs stages 1, 4 and 5 from the arguments' recorded types, checking
  /// nothing again.
  auto replay_call(const ast::call_expr &clone, const call_callee &tmpl,
                   const std::optional<generic_solution> &solution,
                   instance_subst &subst) -> void;

  /// `tmpl` on the instance's clone and types; `nullopt` when the instance
  /// leaves nothing to name (the receiver is still generic, or has no such
  /// method).
  auto instance_callee(const call_callee &tmpl, instance_subst &subst)
      -> std::optional<call_callee>;

  /// Resolves each bracket in a type position where the call is written,
  /// so a replay reads the type rather than the expression: an instance
  /// has no scope to resolve a template's `T` in.
  auto resolve_bracket_types(call_callee &callee) -> void;

  /// The `call_callee` for `method` called with method syntax on a receiver
  /// of type `self_type`: a self method takes the receiver as `self`; any
  /// other member found this way is called with the written arguments
  /// alone. `receiver` is the receiver's expression.
  auto method_call_callee(const method_entry &method,
                          const ast::field_expr &field,
                          const ast::expr *receiver, type_id self_type,
                          std::string target_name,
                          explicit_generic_args explicit_args) -> call_callee;

  // ==========================================================================
  //  check_generic_calls.cpp
  // ==========================================================================

  [[nodiscard]] static auto is_generic_template(const ast::func_decl &decl)
      -> bool;

  [[nodiscard]] auto is_free_function(const ast::func_decl &decl,
                                      const module_members *owner) const
      -> bool;

  // ------------------------------------------------------------------
  //  One solution, one instance
  //
  //  Value parameters and type parameters are two answers to the same
  //  question — what does this call pin the template's parameters down to —
  //  and the checker already had two nearly identical machines for them.
  //  They are one machine below. A parameter's answer is a constant or a
  //  concrete type; either way it becomes a binding the instance's body is
  //  re-checked under (`session_.const_param_slots_` /
  //  `session_.type_param_slots_`, which `push_type_params` consults side by
  //  side) and a segment of the instance's name. A template mixing the two
  //  (`[n: usize, T]`) is then not a special case at all — it is just a
  //  solution with both kinds of binding in it.
  // ------------------------------------------------------------------

  auto bind_generic_constant(generic_solution &solution,
                             const ast::type_param &param, type_id underlying,
                             int64_t constant) -> void;

  auto solution_subst(const std::vector<ast::type_param> &params,
                      const generic_solution &solution) -> param_subst;

  auto bind_generic_type(generic_solution &solution,
                         const ast::type_param &param, type_id solved) -> void;

  [[nodiscard]] static auto instance_cardinality(const ast::func_decl &decl)
      -> std::string_view;

  /// The instance for one (template, solution) pair — reused if it already
  /// exists, cloned and checked under the solution's bindings if it doesn't.
  /// This is the single place an instance comes into being, for free
  /// functions and impl/extend methods alike: to lowering all of them are the
  /// same thing, a checked clone named for its instantiation, lowered once in
  /// its owning module while the template itself is skipped.
  ///
  /// The cache entry is published *before* the clone's body is checked, and
  /// that ordering is what makes an ordinarily recursive generic function
  /// work: the recursive call inside the body finds the instance it is
  /// currently inside, instead of instantiating a second copy of it forever.
  /// A body that recurses at a *different* argument each time (`f[n]` calling
  /// `f[n + 1]`) has no such fixed point, and is caught by the depth bound
  /// instead.
  ///
  /// `decl_file` is the file the template was written in, and checking the
  /// instance under it is load-bearing rather than cosmetic: name resolution
  /// reads a file's imports out of `file_.file_id_`, so an instance checked
  /// under the caller's file sees the caller's imports and not the template's.
  /// A generic method calling a function its own module imported then failed
  /// with `undefined name`, against a span in a file that did not contain the
  /// call. `nullopt` leaves the current file in place, for the callers that
  /// genuinely have no better answer. `fixed_type_params`
  /// carries a trait default's own bindings (`F := option`), which scope the
  /// whole instance check.
  ///
  /// `self_type` is the impl/extend target for a `self`-taking method, whose
  /// body names `self` without ever annotating it — `check_function` reads
  /// that type out of `function_.self_type_`, so an instance checked with it
  /// unset would find no type for `self` at all. `k_unknown_type` for a free
  /// function, which has no receiver to bind.
  /// `site` is the syntax that asked for this instance. It is a `node` rather
  /// than a `call_expr` because not every instantiation comes from a written
  /// call: `for x in adapter:` desugars to `adapter.next()`, and the `next`
  /// it needs a compiled copy of is reached from the `for` statement itself
  /// (`try_resolve_iterator`). Only the span and the map identity are used,
  /// both of which every node has.
  // ------------------------------------------------------------------------
  //  Leaf unknowns
  //
  //  An empty `[]` with nothing to read a type from used to be rejected
  //  outright, because a `list[?]` reaching elaboration would mint an
  //  instance that nothing ever compiled (`spec/todo.md` item 20). Phase 6
  //  moved instantiation behind a flush, so the literal can now stand for a
  //  metavariable and be pinned by a later use.
  //
  //  One store for the whole session rather than one per body: a leaf minted
  //  in one function can be solved by a constraint in another (a returned
  //  `[]` pinned by its caller), and two stores would need a protocol to say
  //  so.
  // ------------------------------------------------------------------------

  /// The leaf unknowns and their solutions.
  infer::infer_ctxt leaf_ctxt_{session_.types_};

  /// The one unifier, used to solve them where a value meets a declared type.
  infer::unifier leaf_engine_{session_.types_, leaf_ctxt_};

  /// Empty literals whose element type is still open, with the leaf standing
  /// for it. Their `from_array` wiring is deferred to `flush_leaf_literals`,
  /// because wiring it now would name an instance of `list[?]`.
  struct pending_leaf_literal {
    const ast::array_expr *literal = nullptr;
    type_id element = k_unknown_type;
    /// `nullopt` for `[v; n]` with a count only known at runtime, which is
    /// what `wire_default_list` distinguishes on. An empty `[]` is `0`.
    std::optional<uint64_t> count = 0;
    source_span span;
    source_context file{};
    /// The context the wiring was deferred *from*, restored before it runs.
    ///
    /// Deferred work has to carry the context it was deferred from, or it
    /// does something different from what it would have done in place —
    /// which is the same lesson `pending_instance` learned about its site
    /// chain and its depth. Here it is the template the literal's decisions
    /// are deferred to: a generic template's `[]` of `T`s records its
    /// conversion and leaves the `from_array` to each instance, and at flush
    /// time the walk is long over.
    const module_members *module = nullptr;
    const ast::func_decl *current_template = nullptr;
    /// The held check whose body the literal is in (`held_check`), if any.
    uint32_t held = 0;
    /// Set when the body this literal is in turned out to be an implicit
    /// generic (`classify_param_decls`): its instances mint their own.
    bool skip = false;
    /// Already wired through its expected type's `from_array`, with a leaf
    /// for the hole that type had (`fill_target_holes`). Only reported if
    /// the leaf never settles.
    bool report_only = false;
  };

  std::vector<pending_leaf_literal> pending_leaf_literals_;

  auto settle_leaf_literal(const pending_leaf_literal &leaf) -> void;

  /// A lambda parameter whose type neither an annotation nor the lambda's
  /// use gave, with the leaf standing for it.
  ///
  /// The body, a call of the lambda, or the type the lambda is later given
  /// may solve the leaf. One that nothing solves is reported at the
  /// parameter: by `demand_shape` where the body needs its shape, or by
  /// `report_open_lambda_params` once everything has had its say.
  struct open_lambda_param {
    const ast::pattern *pattern = nullptr;
    source_span span;
    type_id leaf = k_unknown_type;
    source_context file{};
    const module_members *module = nullptr;
    /// The uses that asked for the copy this parameter belongs to.
    std::vector<instantiation_frame> sites;
    /// The probed function whose body holds the lambda, if any.
    const ast::func_decl *probe = nullptr;
    /// The held check that body is in (`held_check`), if any.
    uint32_t held = 0;
    /// Reported already, or left open by an error reported elsewhere.
    bool done = false;
  };

  std::vector<open_lambda_param> open_lambda_params_;

  /// The element types of the empty literals reported as open, which are
  /// not reported again in a lambda parameter's type.
  std::unordered_set<type_id> reported_elements_;

  /// The parameter types of a lambda whose call is being checked, by
  /// lambda. The call reads them before its arguments, and `infer_lambda`
  /// takes them from here so that no annotation is resolved twice.
  std::unordered_map<const ast::lambda_expr *, std::vector<type_id>>
      called_lambda_params_;

  /// The type of each of `lambda`'s parameters: its annotation, or what
  /// `expected` says, or a fresh leaf.
  auto lambda_param_types(const ast::lambda_expr &lambda, type_id expected)
      -> std::vector<type_id>;

  /// The lambda parameters whose type is the open leaf `type`.
  auto open_lambda_params_at(type_id type) -> std::vector<open_lambda_param *>;

  /// Whether `type` is a leaf nothing has solved, other than a literal's.
  auto is_open_value(type_id type) -> bool;

  /// Whether the open leaf `open` is the type of an unannotated parameter of
  /// the function being probed.
  auto is_probed_param(type_id open) -> bool;

  /// Reports a lambda parameter whose type is still open. `demanded` says
  /// the body needs it now, whatever a later use would say.
  auto report_open_lambda_param(const open_lambda_param &param, bool demanded)
      -> void;

  /// Reports the lambda parameters whose types are open in `type`, unless
  /// they were reported already. Answers whether there are any.
  auto report_lambda_params_open_in(type_id type) -> bool;

  /// The results of calls to a value whose type is open (`call_open_value`),
  /// by leaf: the call's callee, for a body that needs the result's shape.
  std::vector<std::pair<type_id, source_location>> open_call_results_;

  /// Reports a call whose result's shape is needed before anything says what
  /// the function it calls returns. Answers whether `open` is such a result.
  auto report_open_call_result(type_id open) -> bool;

  /// Reports each lambda parameter that nothing gave a type.
  auto report_open_lambda_params() -> void;

  /// Says that an argument with an error was meant for the parameters open
  /// in `expected`, so that they are not reported as well.
  auto excuse_open_lambda_params(type_id expected) -> void;

  /// The one queue for decisions that cannot be made yet (phase 4).
  ///
  /// It borrows the leaf store and the unifier because their postponed
  /// constraints are part of the same fixpoint: a deferred method call and a
  /// deferred `F[A] ~ G[B]` can unblock each other, and draining them in
  /// separate loops is what makes inference depend on which drained first.
  infer::obligation_queue leaf_queue_{leaf_ctxt_, leaf_engine_};

  /// Set once, lazily: the resolvers close over `this`, which is not
  /// available in a member initializer.
  bool leaf_queue_wired_ = false;

  /// A call reached while its receiver was still an open leaf.
  ///
  /// The two paths that need this — a method through a generic `impl`, and a
  /// free generic function reached by UFCS — differ only in what running the
  /// call *does*, so that is the only thing held as a closure. Everything
  /// else is shared: the receiver being waited on, and the context the work
  /// was deferred from. Carrying that context is the same discipline
  /// `pending_leaf_literal` and `pending_instance` follow, for the same
  /// reason — deferred work that does not carry its context does something
  /// other than what it would have done in place.
  ///
  /// One record and one resolver rather than two of each: `obligations.h`
  /// says outright that a queue which grows a `method_obligation` beside a
  /// `trait_obligation` has rebuilt the state the rewrite set out to
  /// replace, and two pending tables for one `method_call` kind is that
  /// mistake one level down.
  struct pending_method_call {
    /// Runs the call against the now-concrete receiver.
    std::function<void(type_id settled_receiver)> finish;
    /// The receiver whose metavariables this is waiting on. Deliberately not
    /// its `type_entry`: `list[?a]` and `list[int32]` are different entries
    /// with different method tables, and the settled one is the one the call
    /// actually means, so every lookup is redone from it.
    type_id receiver_type = k_unknown_type;
    /// How the obligation describes itself in a stall.
    std::string goal;
    source_context file{};
    const module_members *module = nullptr;
    const ast::func_decl *current_template = nullptr;
    /// What the bounds in scope at the call say of types that are not
    /// parameters.
    scoped_type_facts scoped_facts;
    /// The uses that asked for the copy this call stands in, so an error the
    /// re-run finds still names them (`with_instantiation_notes`).
    std::vector<instantiation_frame> sites;
    /// The probed function whose body deferred this call, if any.
    const ast::func_decl *probe = nullptr;
    /// The held check whose body deferred it (`held_check`), if any.
    uint32_t held = 0;
    /// Set when the deferral is accounted for in a probe: a use that implies
    /// a bound (`probe_uses_`) or one that says nothing about the
    /// parameter's own type (naming an instance, a check on the operand).
    /// Any other deferral on a parameter is a use that implies no bound.
    bool accounted = false;
    /// Set when knowing what kind of type the receiver is suffices, as
    /// `demand_shape` does: taking a tuple apart does not wait for the types
    /// of its elements.
    bool needs_head_only = false;
  };

  std::vector<pending_method_call> pending_method_calls_;

  /// The obligations the leaves raise, and the fixpoint that discharges them.
  ///
  /// Only `defaulting` is wired today. The queue is still the right home for
  /// it rather than a list of "unsolved literals, bind them at the end":
  /// `flush` runs defaults *one at a time, each followed by another full
  /// fixpoint*, which is the difference between a last resort and a race. An
  /// integer literal defaulted to `int32` can be the thing that solves the
  /// variable a second literal was waiting on, and that second literal must
  /// then take the answer it was given rather than its own default.

  /// An integer literal whose type nothing has said yet, with the leaf
  /// standing for it.
  ///
  /// The fit check travels with it because it can no longer run at the
  /// literal: `let x = 300` is only too large for an `int8` once something
  /// has said `int8`, and until the fixpoint settles nothing has said
  /// anything.
  struct pending_leaf_literal_value {
    const ast::literal_expr *literal = nullptr;
    type_id leaf = k_unknown_type;
    bool negated = false;
    source_context file{};
    /// What the `static if`s around the literal say of a type parameter it
    /// may turn out to have. Unset in a function with unannotated
    /// parameters: its bounds come from its literals.
    std::optional<std::vector<std::pair<type_id, type_domain>>> domains{};
    /// Found while a function's unannotated parameters were being probed.
    bool probed = false;
    /// The held check whose body the literal is in (`held_check`), if any.
    uint32_t held = 0;
    const ast::func_decl *current_template = nullptr;
  };

  std::vector<pending_leaf_literal_value> pending_leaf_values_;

  /// The leaves that got their default because nothing said what they are.
  std::unordered_set<type_id> defaulted_leaves_;

  /// What an instance of `decl` is made for, for an `instantiation_frame`.
  auto instance_answers(const ast::func_decl &decl,
                        const generic_solution &solution,
                        const type_scope *fixed_type_params,
                        const std::vector<ast::type_param> *block_type_params,
                        const std::vector<type_id> *param_types)
      -> std::vector<std::string>;

  /// How many copies of generic functions, each asked for by the one before,
  /// lead to the code being checked. It bounds a template that asks for a new
  /// copy of itself every time (`f[n]` calling `f[n + 1]`). Read from
  /// `instantiation_sites_`, so a call that waited for a type to settle counts
  /// from where it stands.
  [[nodiscard]] auto instantiation_depth() const -> size_t;
  auto find_or_check_generic_instance(
      const ast::node &call, const ast::func_decl &decl,
      const module_members *owner, std::optional<file_id_type> decl_file,
      const generic_solution &solution, const std::string &name,
      const type_scope *fixed_type_params, type_id self_type = k_unknown_type,
      const std::vector<ast::type_param> *block_type_params = nullptr,
      const std::vector<type_id> *param_types = nullptr)
      -> const ast::func_decl *;

  auto flush_leaf_literals() -> void;

  auto defer_method_call(std::string_view name, type_id receiver_type,
                         std::optional<std::vector<type_id>> binds,
                         std::function<void(type_id)> finish) -> void;

  /// Whether nothing has said yet what kind of type `type` is, looking
  /// through references.
  [[nodiscard]] auto has_open_shape(type_id type) -> bool;

  /// How much of a type a construct needs before it can be checked.
  enum class known_enough : uint8_t {
    shape, ///< What kind of type it is, as `demand_shape` asks.
    whole, ///< All of it: the construct names an instance after it.
  };

  /// Runs `check` once `subject` is known, standing in the body the caller
  /// stands in now. `parts` are the expressions already checked here; while
  /// `check` runs they answer with the types they were found to have.
  /// `binds` is what running it may solve besides them (`obligation::binds`).
  auto check_when_known(std::string_view what, type_id subject,
                        known_enough enough,
                        const std::vector<const ast::expr *> &parts,
                        std::optional<std::vector<type_id>> binds,
                        std::function<void()> check) -> void;

  /// The type of `expr`, which cannot be told until `subject` is known: a
  /// variable that `infer_expr_impl(expr)` solves then.
  auto infer_when_known(const ast::expr &expr, std::string_view what,
                        type_id subject, known_enough enough,
                        const std::vector<const ast::expr *> &parts) -> type_id;

  /// What an expression answered by `infer_when_known` waits for.
  struct open_wait {
    type_id subject = k_unknown_type;
    known_enough enough = known_enough::shape;
  };
  std::unordered_map<const ast::expr *, open_wait> waiting_exprs_;

  /// What the place `place` waits for, when some step of it does. What can
  /// be done with a place (assigning to it, lending it mutably) depends on
  /// every step.
  [[nodiscard]] auto place_wait(const ast::expr &place) const
      -> std::optional<open_wait>;

  /// Records `answer` as `expr`'s type and solves `result`, the variable
  /// that stood for it, reporting a use of it as another type.
  auto settle_result(const ast::expr &expr, type_id result, type_id answer)
      -> void;

  /// Whether `type` is no type at all: never stated, or already reported. A
  /// type that is still open is not absent.
  [[nodiscard]] auto is_absent(type_id type) const -> bool;

  /// Whether a value of the open type `have` may be converted where a `need`
  /// is expected, so that `need` does not say what `have` is: a `str` is
  /// expected and it may be a `string`, or a `&T` and it may be a `T`.
  [[nodiscard]] auto may_be_lent(type_id have, type_id need) -> bool;

  /// Accepts a value of the open type `have` as a `need` for now, and runs
  /// `again` once it is known. If nothing else says what it is, it is a
  /// `need`.
  auto accept_when_known(type_id have, type_id need,
                         std::function<void()> again) -> void;

  /// Whether the open type `have` is what a call or another waiting construct
  /// gives. That construct says what it is, and may say `string` or `&T`
  /// where the code around it reads a `str` or a `T`.
  [[nodiscard]] auto is_awaited_answer(type_id have) -> bool;

  /// Which of two operands of one operator has to be known before the
  /// operator is checked, because the other does not say what it is: an
  /// awaited answer beside a `str` or a compound value, or two of them.
  [[nodiscard]] auto operand_to_await(type_id lhs, type_id rhs)
      -> std::optional<type_id>;

  /// Notes what the operands of the operator that waits for `awaited` still
  /// say of each other: those that are numbers have one type, which `result`
  /// has too, and one that nothing else types is what the other is.
  auto relate_operands(type_id awaited, type_id lhs, type_id rhs,
                       std::optional<type_id> result) -> void;

  /// `type`, without its references, where only a `bool` will do: an open
  /// type is settled to `bool`, and a literal's to its default.
  auto settle_as_bool(type_id type) -> type_id;

  /// Where a body was standing when a call in it was deferred: everything a
  /// re-run needs to check an expression as if it were still there.
  ///
  /// Captured by value. The bindings are immutable once made, and a re-run
  /// only reads them, so a copy stands in for the scopes that are gone.
  struct body_context {
    std::vector<std::unordered_map<std::string, value_binding>> scopes;
    std::vector<capture_barrier> capture_barriers;
    std::vector<type_scope> type_params;
    type_scope type_param_slots;
    type_scope const_param_slots;
    type_id self_type = k_unknown_type;
    type_scope self_assoc_types;
    const impl_record *default_of = nullptr;
    fact_set facts;
    /// What the enclosing `static if` arms assume of the type parameters.
    scoped_type_facts scoped_facts;
    std::vector<std::pair<type_id, type_domain>> scoped_domains;
    type_scope type_name_aliases;
    const std::vector<ast::type_param> *enclosing_block_type_params = nullptr;
    bool in_machine_function = false;
    type_id return_type = k_unknown_type;
    bool return_annotated = false;
    std::shared_ptr<try_exits> exits;
    bool in_async = false;
    type_id async_context = k_unknown_type;
    unsigned task_block_depth = 0;
  };

  [[nodiscard]] auto capture_body_context() const -> body_context;

  auto swap_body_context(body_context &context) -> void;

  // ------------------------------------------------------------------------
  //  Generic lambdas
  //
  //  `let f = (x) => x + x` gives `x` no annotation and nothing to read one
  //  from. The spec infers such a parameter the way it infers an unannotated
  //  `def` parameter: it is an implicit type parameter. So `f` is generic,
  //  and each use of it checks its own copy of the lambda — `f(3)` one for
  //  `int32`, `f(2.5)` another for `float64` — exactly as each call to an
  //  implicit-generic function compiles its own instance.
  //
  //  A copy is checked in the scope the `let` stood in (`body_context`), not
  //  the one the use stands in: the lambda captures what was visible where it
  //  was written, and a later `let` that shadows a captured name must not
  //  change what the lambda means. Each unannotated parameter starts as a
  //  fresh leaf, so the use's arguments and the lambda's own body solve it
  //  together, before any literal is defaulted. Lowering creates one closure
  //  per copy where the `let` stands (`core::emit_source::
  //  generic_lambda_instances`), and none for a lambda that is never used.
  // ------------------------------------------------------------------------

  /// Where a generic lambda was bound, for checking its copies there.
  struct generic_lambda_site {
    body_context context;
    std::string name;
    const ast::node *pattern = nullptr;
  };

  std::unordered_map<const ast::lambda_expr *, generic_lambda_site>
      generic_lambda_sites_;

  std::unordered_map<const ast::lambda_expr *,
                     std::vector<const ast::lambda_expr *>>
      generic_lambda_instances_;

  std::unordered_map<const void *, const ast::lambda_expr *>
      generic_lambda_refs_;

  std::unordered_map<const ast::lambda_expr *, generic_lambda_origin>
      generic_lambda_uses_;

  ast::ptr_vec<ast::expr> synthesized_lambdas_;

  /// Each use of a function that has no single type (a generic function, an
  /// intrinsic) as a value, and the lambda that calls it (`x => same(x)`),
  /// which the use stands for. A `let` bound to such a name binds that
  /// lambda as a generic one.
  std::unordered_map<const ast::expr *, const ast::lambda_expr *>
      function_lambdas_;

  /// The literals of literal patterns, as the expressions `infer_literal`
  /// reads. One whose type is still open is read again when it settles.
  std::deque<ast::literal_expr> pattern_literals_;

  [[nodiscard]] auto generic_lambda_of(const ast::let_stmt &stmt)
      -> const ast::lambda_expr *;

  [[nodiscard]] static auto
  has_unannotated_param(const ast::lambda_expr &lambda) -> bool;

  auto report_mutable_generic_lambda(const ast::expr *initializer,
                                     bool annotated, std::string_view name)
      -> bool;

  auto bind_generic_lambda(const ast::let_stmt &stmt,
                           const ast::lambda_expr &lambda) -> void;

  /// A use of a generic lambda's name: the node lowering finds it by (an
  /// `ast::ident_expr`, or a shorthand `ast::struct_field_init`), and where
  /// it was written.
  struct generic_lambda_use {
    const void *node = nullptr;
    std::string_view name;
    source_span span;
  };

  auto copy_generic_lambda(const ast::lambda_expr &tmpl,
                           const generic_lambda_use &ident)
      -> const ast::lambda_expr *;

  auto check_generic_lambda_copy(const ast::lambda_expr &tmpl,
                                 const ast::lambda_expr &copy,
                                 const generic_lambda_use &ident,
                                 type_id expected) -> type_id;

  auto call_generic_lambda(const ast::call_expr &call,
                           const ast::ident_expr &ident,
                           const ast::lambda_expr &tmpl) -> type_id;

  auto call_written_lambda(const ast::call_expr &call,
                           const ast::lambda_expr &lambda) -> type_id;

  auto call_open_value(const ast::call_expr &call, type_id callee)
      -> std::optional<type_id>;

  auto is_number_literal_leaf(type_id type) -> bool;

  auto call_value(const ast::call_expr &call, const ast::expr &node,
                  type_id type, std::string_view name) -> type_id;

  /// A call of the member `field` that is a value of type `type`, or of the
  /// element of it that the brackets of `s.fs[i](x)` name.
  auto call_member_value(const ast::call_expr &call,
                         const ast::field_expr &field, type_id type) -> type_id;

  auto generic_lambda_value(const generic_lambda_use &ident,
                            const value_binding &binding, type_id expected)
      -> type_id;

  static auto written_lambda(const ast::expr &callee)
      -> const ast::lambda_expr *;

  auto takes_type_from_use(const ast::expr &argument,
                           bool unannotated_only = false) -> bool;

  auto clone_function_lambdas(ast::clone_map &pairs) -> bool;

  auto clone_generic_lambdas_for(pending_instance &item) -> void;

  auto defer_open_receiver_call(const ast::call_expr &call,
                                const ast::field_expr &field,
                                const ast::expr &receiver_node,
                                const trait_prefix *prefix)
      -> std::optional<type_id>;
  auto stated_trait_result(const ast::trait_decl &trait,
                           std::string_view method_name, type_id receiver)
      -> type_id;

  /// Says what a method called on a number literal tells about it before the
  /// literal has a type. Where every number's version of the method takes or
  /// gives the receiver's own type (`add`, `max`), the argument or `result`
  /// is one number with the receiver, so either can say which it is.
  auto tie_number_receiver(const ast::call_expr &call, std::string_view name,
                           const trait_prefix *prefix, type_id receiver,
                           type_id result) -> void;

  /// What a deferred call's receiver and arguments answer with while it is
  /// re-run; see `defer_open_receiver_call`.
  std::unordered_map<const ast::expr *, type_id> replayed_exprs_;

  auto wire_leaf_queue() -> void;

  auto resolve_deferred_method_call(pending_method_call &deferred)
      -> infer::obligation_report;

  /// A call to a function whose parameter has no annotation, waiting for that
  /// function's body to say what the parameter is.
  ///
  /// The spec's rule is that an unannotated parameter is inferred from its
  /// *own function's body, never from a call site*. So a call cannot decide
  /// anything until the callee has been checked, and the callee may be in a
  /// file not walked yet — which is why the decision is deferred rather than
  /// made by checking the callee's body on demand in the middle of another
  /// function's walk. Two outcomes once the body has spoken:
  ///
  ///   - the body pinned the parameter (`wide(x)`): the function is an
  ///     ordinary concrete one, and this call's argument must simply agree;
  ///   - the body left it open (`x + x`): the parameter is an implicit type
  ///     parameter, and this call gets an instance compiled for its argument.
  struct pending_open_param_call {
    const ast::call_expr *call = nullptr;
    const ast::func_decl *decl = nullptr;
    const module_members *owner = nullptr;
    file_id_type decl_file = 0;
    /// The types this call checked its arguments against; an unannotated
    /// parameter's entry is this call's private copy of its leaf.
    std::vector<type_id> call_params{};
    /// The answers to the parameters `decl` writes in brackets (`T` of
    /// `def pair[T](x: T, y)`), solved from the arguments at the call.
    generic_solution own{};
    source_context file{};
    const module_members *module = nullptr;
    /// The receiver of a UFCS call (`x.probe()`) or of a method call
    /// (`p.tag(3)`), which is the callee's first argument; `nullptr` for an
    /// ordinary call.
    const ast::expr *receiver = nullptr;
    /// Set when the callee is a method of an `impl`/`extend` block rather
    /// than a free function: its instance is named for the block's target
    /// and checked with `self` bound to `self_type`.
    std::optional<method_entry> method{};
    std::string target_type_name{};
    type_id self_type = k_unknown_type;
    /// Set when the method's block is itself generic (`extend[T] box[T]`):
    /// the instance is named for the receiver too, and the block's
    /// parameters are solved from it (`open_call_block_bindings`).
    bool block_generic = false;
    /// Set for a call through a bound (`x.pick(v)` with `x: Q` and
    /// `Q: picks`), whose `decl` is the trait's own. The call is typed from
    /// the trait's body and names no instance: each instance of the caller
    /// calls its own receiver's method.
    std::optional<call_callee> bound{};
    /// The call's result when the callee declares no return type: a leaf that
    /// waits for the callee's inferred one, which for an open callee is the
    /// instance's, not the template's.
    type_id result_leaf = k_unknown_type;
    /// The probed function whose body made this call, if any: its verdict
    /// decides whether the call stands (`resolve_open_param_calls`).
    const ast::func_decl *probe = nullptr;
    /// The held check whose body made it (`held_check`), if any.
    uint32_t held = 0;
    /// Whether the call's types have been solved against its callee's
    /// signature (`type_open_param_call`).
    bool typed = false;
    /// Whether that found an argument of the wrong type, and reported it.
    bool refused = false;
    /// Whether that said what the call returns.
    bool result_stated = false;
    /// What a `static if` around the call says about the caller's type
    /// parameters (`scoped_facts_`, `scoped_domains_` when it was queued):
    /// the callee's inferred bounds are checked after the arm is gone.
    scoped_type_facts scoped_facts{};
    std::vector<std::pair<type_id, std::vector<type_id>>> scoped_domains{};
    /// The template whose body makes the call, if any.
    const ast::func_decl *caller = nullptr;
    /// The instantiations that lead to the body that makes the call.
    std::vector<instantiation_frame> sites{};
  };
  auto name_probe_template_args(const ast::func_decl &decl) -> void;
  /// Calls in a probed body whose template arguments are its leaves, with
  /// the probed function.
  std::vector<std::pair<const ast::call_expr *, const ast::func_decl *>>
      probe_template_calls_;
  /// Inside a generic body, the template arguments of a call to an
  /// implicit generic (`type_open_param_call`).
  auto record_open_param_template_args(const pending_open_param_call &item,
                                       const param_subst &block,
                                       const param_subst &fresh) -> void;

  std::vector<pending_open_param_call> pending_open_param_calls_;

  /// Gives the call just queued a result leaf if its callee declares no
  /// return type.
  auto mint_open_result(const ast::func_decl &decl, source_span span) -> void;

  /// The result leaf of each call `mint_open_result` gave one.
  std::unordered_map<const ast::call_expr *, type_id> open_param_results_;

  [[nodiscard]] auto open_call_result(const ast::call_expr &call,
                                      type_id declared) const -> type_id;

  /// Whether each probed function's body left a parameter open — an
  /// implicit generic — or pinned them all. Decided once, right after the
  /// body is checked and *before* the literal-defaulting flush: an integer
  /// literal in the body (`x * 2`) would otherwise default `x` to `int32`
  /// and turn a function generic over every number into an `int32` one. A
  /// pending call is only resolved once its callee is in here.
  std::unordered_map<const ast::func_decl *, bool> open_param_decls_;

  /// A probed function not classified yet. The work its body deferred, which
  /// carries the probe's `held` id, has to be dropped if the function turns
  /// out to be an implicit generic: that work is about a body checked against
  /// an open leaf, and each instance queues its own.
  struct unclassified_param_decl {
    const ast::func_decl *decl = nullptr;
    uint32_t held = 0;
    /// Set when it and another function with unannotated parameters call each
    /// other. Their parameters are the same leaves, so naming one's leaves as
    /// its own parameters would name the other's too: such a function is
    /// checked per instance.
    bool in_cycle = false;
  };

  std::vector<unclassified_param_decl> unclassified_param_decls_;

  // ------------------------------------------------------------------------
  //  Bounds of implicit generics (chapter 4)
  //
  //  The probe notes each use of an open leaf that implies a bound
  //  (`probe_uses_`) and each that implies none (`probe_demands_`). When
  //  the function is classified, the uses of its parameters' leaves become
  //  its bounds (`infer_implicit_bounds`). A function with no use that
  //  implies no bound has its body checked again, once, as a template over
  //  those bounds (`run_implicit_rechecks`); one with such a use is checked
  //  per instance. Either way a call is checked against the bounds.
  // ------------------------------------------------------------------------

  /// A use of `subject` in a probed body that implies `name` (a trait or a
  /// category concept) of whatever `subject` turns out to be.
  struct probe_use {
    const ast::func_decl *probe = nullptr;
    type_id subject = k_unknown_type;
    /// What the use implies: a trait, or a concept. The declaration, not
    /// its name, so a module's own trait named like a standard one is never
    /// taken for it.
    const ast::trait_decl *trait = nullptr;
    const ast::concept_decl *concept_decl = nullptr;
    /// How the use reads in a message: "`+`", "the literal `1`".
    std::string use;
    source_span span;
    source_context file{};
  };
  std::vector<probe_use> probe_uses_;

  /// Notes a use that implies `trait` (or `concept_decl`) on `subject`, when
  /// a body is being probed and `subject` is still open. A null declaration
  /// (the session has no standard library) implies no bound.
  auto note_probe_use(type_id subject, const ast::trait_decl *trait,
                      std::string use, source_span span) -> void;
  auto note_probe_use(type_id subject, const ast::concept_decl *concept_decl,
                      std::string use, source_span span) -> void;

  /// Types a probed body used in a way no bound describes while still
  /// open: a field read, an index or a loop needs its shape (`demand`), a
  /// method no one trait declares, a call to an implicit generic checked
  /// per instance. A parameter whose leaf one of them mentions makes its
  /// function checked per instance.
  std::vector<std::pair<const ast::func_decl *, type_id>> probe_demands_;

  /// Notes a use of `type` in a probed body that implies no bound.
  auto note_probe_unbounded(type_id type) -> void;

  /// Notes, in a probed body, what an explicit generic `callee`'s bounds
  /// say about the leaves its call solved its parameters to.
  auto note_probe_callee_bounds(const ast::func_decl &callee,
                                const generic_solution &solution,
                                source_span span) -> void;

  /// The traits in scope that declare a method `name`.
  [[nodiscard]] auto traits_declaring_method(std::string_view name)
      -> std::vector<const ast::trait_decl *>;

  /// Whether some type has an inherent method `name`: one in an `extend`
  /// block anywhere in the program, or one of the compiler's own
  /// (`k_builtin_methods`). A method call of that name may reach it rather
  /// than a trait's, so it implies no bound.
  [[nodiscard]] auto has_inherent_method_named(std::string_view name) const
      -> bool;

  /// What `probe`'s body says about its implicit parameters: their bounds
  /// and whether it is checked per instance. Fills `signature`.
  auto infer_implicit_bounds(const unclassified_param_decl &probe,
                             implicit_signature &signature) -> void;

  /// The context a probed function was checked in, kept so that its body
  /// can be checked again as a template once it is classified.
  struct implicit_recheck {
    body_context context;
    source_context file{};
    const module_members *module = nullptr;
    std::string module_name;
    const ast::func_decl *current_template = nullptr;
    /// What is known of `self` in a trait's own body.
    scoped_type_facts scoped_facts{};
    std::vector<std::pair<type_id, type_domain>> scoped_domains{};
    bool at_module_scope = false;
    /// The probe held an error: the body has a mistake of its own, which
    /// the template check reports.
    bool probe_held_errors = false;
  };
  std::unordered_map<const ast::func_decl *, implicit_recheck>
      implicit_recheck_contexts_;
  std::vector<const ast::func_decl *> pending_implicit_rechecks_;
  /// Checks each classified implicit generic with bounds as a template.
  auto run_implicit_rechecks() -> void;

  /// Checks the types a call gives an implicit generic's parameters against
  /// the bounds its body implies, and reports the first that fails, at the
  /// call. `types` is one per declared parameter (`k_unknown_type` for one
  /// still open). False when one failed.
  auto check_implicit_call_bounds(const pending_open_param_call &item,
                                  const std::vector<type_id> &types) -> bool;

  /// See `implicit_signature` in types.h; each call instantiates the leaves
  /// afresh (`link_open_param_call`).
  std::unordered_map<const ast::func_decl *, implicit_signature>
      implicit_signatures_;
  /// The declarations of the type parameters that stand for implicit
  /// generics' leaves (`implicit_signature::open_params`), which a type
  /// parameter's identity is keyed on. A deque: the type table holds
  /// pointers to them.
  std::deque<ast::type_param> implicit_type_param_decls_;

  /// Each instance's template: the generic declaration it was made from,
  /// whose signature still names the type parameters the instance's has
  /// substituted away.
  std::unordered_map<const ast::func_decl *, const ast::func_decl *>
      instance_templates_;
  /// Each `instance_templates_` entry's generic arguments, one per template
  /// parameter in declaration order (the enclosing block's, then the
  /// function's own).
  std::unordered_map<const ast::func_decl *, std::vector<type_id>>
      instance_generic_args_;
  /// Each trait method whose declared signature settles in the trait's own
  /// terms; see `trait_method_signature`. Moved into `checker_output` by
  /// `finish`.
  std::unordered_map<const ast::func_decl *, trait_method_signature>
      trait_method_signatures_;
  /// The trait method each method of a trait impl implements, by the impl
  /// method's declaration. Moved into `checker_output` by `finish`.
  std::unordered_map<const ast::func_decl *, const ast::func_decl *>
      impl_trait_methods_;

  /// A body's inferred return type that was still open when the body
  /// ended; the implicit generic's result type if it is open on the
  /// parameters.
  std::unordered_map<const ast::func_decl *, type_id> open_returns_;

  auto classify_param_decls() -> void;

  /// Drops what the body checked in the held check `held` left to be done.
  auto drop_deferred_of(uint32_t held) -> void;

  auto classify_probe(
      const unclassified_param_decl &probe,
      const std::function<bool(const ast::func_decl *)> &unclassified) -> void;

  auto type_group_call(pending_open_param_call &call) -> void;

  auto has_open_param(const ast::func_decl &decl,
                      const std::vector<type_id> &types) -> bool;

  auto resolve_open_param_calls() -> void;

  auto type_open_param_call(pending_open_param_call &item) -> void;

  auto name_open_param_instance(pending_open_param_call item) -> void;

  /// What a call through a bound answers for `self` and the trait's own
  /// parameters.
  auto bound_bindings(const call_callee &callee) -> param_subst;

  auto open_call_block_bindings(const pending_open_param_call &item)
      -> param_subst;

  auto open_call_bindings(const pending_open_param_call &item) -> param_subst;

  auto own_answers_mention_template_param(const pending_open_param_call &item)
      -> bool;

  auto name_block_method_instance(const pending_open_param_call &item) -> void;

  /// Makes the instances that calls in `root` wait on for their result type,
  /// for compile-time code that is about to run `root`.
  auto finish_open_results_of(const ast::node &root) -> void;

  auto name_impl_method_instance(const ast::call_expr &call,
                                 const ast::func_decl &method,
                                 const ast::expr *receiver, type_id settled)
      -> void;

  auto queue_open_param_call(pending_open_param_call item) -> void;

  auto instantiate_open_param_call(const pending_open_param_call &item,
                                   const std::vector<type_id> &callee_types)
      -> void;

  struct pending_open_result {
    const ast::call_expr *call = nullptr;
    const ast::func_decl *instance = nullptr;
    type_id leaf = k_unknown_type;
    std::vector<type_id> fn_params;
    source_context file{};
    /// From the call (`pending_open_param_call`).
    scoped_type_facts scoped_facts{};
    std::vector<std::pair<type_id, std::vector<type_id>>> scoped_domains{};
    const ast::func_decl *caller = nullptr;
    std::vector<instantiation_frame> sites{};
    uint32_t held = 0;
  };

  std::vector<pending_open_result> pending_open_results_;

  /// The calls in each generic template whose result the template could not
  /// say when it was checked: of a function checked per instance, or of
  /// another template that has such a call.
  std::unordered_map<const ast::func_decl *, std::vector<const ast::call_expr *>>
      unsaid_calls_;

  /// The calls through a bound, as written.
  std::unordered_map<const void *, call_callee> bound_calls_;
  /// The same calls in code checked from a copy at known types, with the
  /// trait's arguments as they are there. The method is found on a known type,
  /// but an argument left out is still the trait's default.
  std::unordered_map<const ast::call_expr *, call_callee> copied_bound_calls_;
  /// Finds the calls through a bound in a copy. `known` answers the parameters
  /// the original is written in.
  template <typename Known>
  auto find_copied_bound_calls(const ast::clone_map &copies, Known &&known)
      -> void;
  /// The trait defaults being copied now. One that needs itself has no end.
  std::vector<const ast::expr *> restating_;

  /// Notes that the body being checked, if it is a template's, does not know
  /// what `call` returns.
  auto note_unsaid_call(const ast::call_expr &call) -> void;

  /// Whether a call in `tmpl` still has no known result. Only a check of the
  /// body at concrete types says what it returns, so each instance of `tmpl`
  /// is checked and not substituted.
  auto has_unsaid_call(const ast::func_decl &tmpl) -> bool;

  /// Whether what the method `decl` returns is known only at each instance.
  auto awaits_member_result(const ast::func_decl &decl) -> bool;

  /// Has the result of `call`, which names `instance` of the template `decl`,
  /// read from the instance: `leaf` stands for it until then.
  auto await_instance_result(const ast::call_expr &call,
                             const ast::func_decl &decl,
                             const ast::func_decl &instance, type_id leaf,
                             std::vector<type_id> fn_params) -> void;

  /// The leaf that stands for the result of a member call until its instance
  /// is named and says what it is.
  std::unordered_map<const ast::call_expr *, type_id> member_result_leaves_;

  /// Probed functions that return a number whose type is a default, although
  /// a use of an unannotated parameter that is still waiting may say what it
  /// is (`var t = 0` with `t += v` for each element `v`). If such a function
  /// is checked per instance, each instance says what it returns.
  std::unordered_set<const ast::func_decl *> defaulted_results_;

  /// Whether a use in the body of `decl`, which is being probed, waits for
  /// the type of a parameter and may then say what `number` is.
  auto waits_on_parameter(const ast::func_decl &decl, type_id number) -> bool;

  /// The calls that the queue's `call_result` obligations ask, by payload.
  /// A deque: asking one can add another.
  std::deque<pending_open_param_call> asked_calls_;

  /// Has the queue ask `item`, a call to a function checked per instance, for
  /// its result before it defaults anything the call has a part in. `open` is
  /// what the call's instance still waits for.
  auto ask_for_result(const pending_open_param_call &item,
                      std::vector<type_id> open) -> void;

  /// Answers a `call_result`. A call whose argument types are known has its
  /// instance made now, and one whose arguments hold open leaves is stated
  /// in terms of them (`state_open_result`).
  auto resolve_call_result(const pending_open_param_call &item)
      -> infer::obligation_report;

  // ------------------------------------------------------------------------
  //  Symbolic instances (check_symbolic_instances.cpp)
  // ------------------------------------------------------------------------

  /// By the copy's declaration.
  std::unordered_map<const ast::func_decl *, symbolic_instance>
      symbolic_instances_;
  /// What the check of a symbolic instance stands in.
  struct symbolic_context {
    /// What the `static if`s around the calls that asked for it say of the
    /// template's parameters.
    scoped_type_facts facts{};
    std::vector<std::pair<type_id, type_domain>> domains{};
    /// The parameters its types are written in.
    type_scope params{};
  };
  std::unordered_map<const ast::func_decl *, symbolic_context>
      symbolic_contexts_;
  /// By the template, the callee, its argument types and what is known of
  /// the template's parameters at the call.
  std::unordered_map<std::string, const ast::func_decl *>
      symbolic_instance_cache_;
  /// The symbolic instance each call in a template asks for.
  std::unordered_map<const ast::call_expr *, resolved_callee> symbolic_calls_;

  /// The symbolic instance whose body is being checked, or whose check left
  /// the work being done now.
  auto checking_symbolic() -> symbolic_instance *;

  static auto fail_symbolic(symbolic_instance &instance, std::string_view why)
      -> void;

  /// Whether a call to `item`'s callee needs a copy of it at the caller's
  /// type parameters: the callee is checked per instance.
  auto wants_symbolic_instance(const pending_open_param_call &item) -> bool;

  /// The copy of `item`'s callee for argument types `param_types`, which
  /// mention the caller's type parameters, or null when there is to be none.
  /// `block` answers the callee's block's parameters, and `own` those the
  /// callee writes in brackets. `stand_ins` are the
  /// parameters that stand for open leaves in those types, when the copy is
  /// made to state a result (`state_open_result`).
  auto symbolic_instance_for(const pending_open_param_call &item,
                             const std::vector<type_id> &param_types,
                             type_id self_type, const param_subst &block,
                             const generic_solution &own,
                             const type_scope &stand_ins = {})
      -> const ast::func_decl *;

  /// The type parameters that stand for the open leaves of a call's argument
  /// types, by position and by what the leaf may be. Every call uses the same
  /// ones, so calls of the same shape share a symbolic instance.
  std::unordered_map<std::string, type_id> stand_in_params_;

  /// The stand-in for the open leaf `leaf`, the `index`th of its call, or
  /// nothing when no parameter can stand for it. One for a number literal's
  /// leaf is a number.
  auto stand_in_for(type_id leaf, std::size_t index) -> std::optional<type_id>;

  /// States the result of `item`, some of whose argument types hold open
  /// leaves, in terms of those leaves: `h(bx { v: 3 })` with `def h(p): p.v`
  /// has the type of the `3`, whatever that will be. The callee is checked
  /// with a parameter for each leaf. False if that says nothing.
  auto state_open_result(const pending_open_param_call &item) -> bool;

  /// Points each call in a template at its symbolic instance, if that one
  /// and all that it calls were checked without an error.
  auto settle_symbolic_calls() -> void;

  /// A clone of `decl` for an instance named `name`, with the nodes it was
  /// made from. The clone belongs to the program.
  struct instance_clone {
    const ast::func_decl *decl = nullptr;
    std::shared_ptr<const ast::clone_map> pairs{};
  };
  auto clone_for_instance(const ast::func_decl &decl,
                          const module_members *owner,
                          std::optional<file_id_type> decl_file,
                          const std::string &name,
                          const std::vector<type_id> *param_types)
      -> std::expected<instance_clone, ast::clone_error>;

  auto finish_open_results(bool last = false) -> void;

  auto flush_deferred() -> void;

  auto flush_leaf_values() -> void;

  /// Decides when each generic instance is made; see instance_queue.h.
  instance_queue instances_;

  /// The checker's half of `instance_queue`: what making one instance does.
  class instance_maker;

  auto walks_instance(const pending_instance &item) -> bool;

  auto record_instance(const pending_instance &item) -> void;
  auto add_implicit_answers(const pending_instance &item,
                            std::vector<type_id> &args) -> bool;

  auto instance_answers_are_concrete(const pending_instance &item) -> bool;

  auto flush_pending_instances() -> void;

  auto flush_substitutions() -> void;

  auto flush_unchecked_templates() -> void;

  auto check_instance(pending_instance &item) -> void;

  template <typename Body>
  auto with_instance_context(pending_instance item, Body body) -> void;

  // ------------------------------------------------------------------------
  //  Instances by substitution
  //
  //  A generic body is checked once, as the template, against the facts its
  //  signature declares (phase 9). An instance is then *not* checked again:
  //  its types are the template's records with each abstract parameter
  //  replaced by the instance's answer, copied onto the clone's nodes.
  //
  //  What cannot be copied is a decision the template had no concrete type
  //  to make — which instance of `list::push` a `xs.push(x)` on a `list[T]`
  //  calls, which `static if` branch a `T.name() == "int8"` takes. The
  //  template records each such decision as a *template elaboration* at the
  //  line that needed it, and each instance runs them in source order under
  //  its own substitution. This is the whole of what an instance does.
  // ------------------------------------------------------------------------

  /// A decision the template deferred to its instances. `span` is the
  /// template syntax that needed it, which is how a decision inside a branch
  /// the instance does not take is skipped.
  struct template_elaboration {
    source_span span;
    std::function<void(instance_subst &)> run;
  };

  std::unordered_map<const ast::func_decl *, std::vector<template_elaboration>>
      template_elaborations_;

  /// The abstract parameters in scope while each template was checked, by
  /// name — what an instance's answers are matched against.
  std::unordered_map<const ast::func_decl *, type_scope>
      template_abstract_params_;

  // ==========================================================================
  //  check_instances.cpp
  // ==========================================================================

  auto defer_to_instances(const ast::node &site,
                          std::function<void(instance_subst &)> run) -> void;

  /// `id` under `subst`; see `substitute_type` in instance_substitution.h.
  auto substitute_type(type_id id, instance_subst &subst) -> type_id;

  /// The record tables an instance copies from its template.
  auto template_records() -> template_record_tables;

  auto copy_all_template_records(instance_subst &subst) -> void;

  auto drop_all_dead_records(const instance_subst &subst) -> void;

  auto instance_subst_for(const pending_instance &item) -> instance_subst;
  static auto instance_answer(const pending_instance &item,
                              const std::string &name)
      -> std::optional<type_id>;

  auto substitute_instance(pending_instance &item) -> void;

  auto explicit_generic_callee(const ast::expr &callee,
                               explicit_generic_args &args_out)
      -> const ast::expr *;

  auto explicit_type_argument(const explicit_generic_arg &arg,
                              const ast::type_param *param,
                              bool *already_reported = nullptr)
      -> std::optional<type_id>;

  /// What `type`, given in brackets for `param`, resolves to: a type
  /// constructor when `param` is one (`F[_]`), and a type otherwise.
  auto resolve_type_for_param(const ast::type_expr &type, resolve_ctx ctx,
                              const ast::type_param *param) -> type_id;

  /// The type `written` spells, or null. Kept by node, so what is recorded
  /// about the type is found again.
  auto type_written_as(const ast::expr &written) -> const ast::type_expr *;

  auto explicit_value_kind_fits(const explicit_generic_arg &arg,
                                const ast::func_decl &decl,
                                const ast::type_param &param,
                                type_id underlying) -> bool;
  auto fixed_value_argument(const ast::expr &arg) -> std::optional<int64_t>;
  auto explicit_value_argument(const ast::expr &arg, type_id declared)
      -> std::optional<int64_t>;

  auto value_param_underlying(const ast::type_param &param,
                              const module_members *owner)
      -> std::optional<type_id>;

  auto settle_bindings(param_subst &bindings) -> void;

  auto
  solve_generic_params(const ast::call_expr &call, const ast::func_decl &decl,
                       const module_members *owner,
                       const value_bindings &solved, param_subst &type_bindings,
                       const explicit_generic_args &explicit_args)
      -> std::optional<generic_solution>;

  auto solve_from_argument_types(const ast::call_expr &call,
                                 const std::vector<fn_param_info> &params,
                                 param_subst &bindings,
                                 const ast::expr *ufcs_receiver = nullptr,
                                 bool bind_open = false) -> void;

  auto preliminary_type_bindings(const ast::call_expr &call,
                                 const std::vector<fn_param_info> &params,
                                 const generic_call_context &generic)
      -> param_subst;

  auto explicit_type_bindings(const generic_call_context &generic)
      -> param_subst;

  [[nodiscard]] static auto
  ufcs_argument_for(size_t index,
                    const std::vector<const ast::expr *> &args_by_param,
                    const ast::expr *ufcs_receiver) -> const ast::expr *;

  auto check_args_against_solution(
      const ast::call_expr &call, const std::vector<fn_param_info> &params,
      const param_subst &bindings, std::string_view callee_name,
      const ast::expr *ufcs_receiver = nullptr,
      const std::unordered_set<type_id> &fixed_params = {}) -> bool;

  [[nodiscard]] auto interchangeable(type_id a, type_id b) const -> bool;

  auto
  report_argument_conflicts(const std::vector<fn_param_info> &params,
                            const param_subst &bindings,
                            std::string_view callee_name,
                            const std::vector<const ast::expr *> &args_by_param,
                            const ast::expr *ufcs_receiver,
                            const std::unordered_set<type_id> &fixed_params)
      -> std::unordered_set<const ast::expr *>;

  auto report_split_argument(const ast::expr &argument, type_id declared,
                             type_id found,
                             const infer::rigid_match_result &matched,
                             std::string_view callee_name) -> bool;

  /// What the type expected of `call` says about its callee's parameters, by
  /// matching the declared result type against it. Empty when either is not
  /// known.
  auto expected_type_bindings(
      const ast::call_expr &call, const ast::func_decl &decl,
      const module_members *owner,
      const std::vector<ast::type_param> *block_params = nullptr)
      -> param_subst;

  auto solve_from_expected_type(const ast::call_expr &call,
                                const ast::func_decl &decl,
                                const module_members *owner,
                                param_subst &bindings,
                                const explicit_generic_args &explicit_args)
      -> void;

  auto solve_call(const ast::call_expr &call, const ast::func_decl &decl,
                  const module_members *owner, const value_bindings &solved,
                  param_subst &bindings,
                  const explicit_generic_args &explicit_args)
      -> std::optional<generic_solution>;

  auto solve_generic_call(const ast::call_expr &call,
                          const ast::func_decl &decl,
                          const module_members *owner, file_id_type decl_file,
                          const value_bindings &solved,
                          const std::vector<fn_param_info> &params,
                          const explicit_generic_args &explicit_args,
                          const ast::expr *ufcs_receiver)
      -> std::optional<generic_solution>;

  auto solved_signature(const ast::func_decl &decl, const module_members *owner,
                        file_id_type decl_file,
                        const generic_solution &solution)
      -> std::pair<std::vector<type_id>, type_id>;

  auto mentions_rigid_param(type_id id) -> bool;

  /// Whether `id` is `unknown` or an error, and so answers no parameter.
  /// `is_unknown` also counts a leaf and `M[int32]` for a parameter `M`.
  auto says_nothing(type_id id) -> bool;

  auto open_foreign_params(type_id id) -> type_id;

  /// Whether `id` mentions a value parameter that is not the body's own, which
  /// at a call is the callee's.
  auto mentions_foreign_value(type_id id) -> bool;

  auto solution_mentions_template_param(const generic_solution &solution)
      -> bool;

  // ==========================================================================
  //  check_bounds.cpp
  // ==========================================================================

  auto builtin_has_trait(type_id member, const ast::trait_decl &trait) -> bool;

  auto satisfies_trait(type_id subject, const ast::trait_decl &trait,
                       const std::vector<type_id> &args) -> bool;

  /// An associated type that a bound on `trait` fixes to its default and
  /// that `subject`'s impl sets to something else (`money`'s `neg` with
  /// `type output = flipped`).
  struct assoc_override {
    std::string name;
    type_id actual = k_unknown_type;
    type_id fixed = k_unknown_type;
  };

  auto impl_assoc_types(type_id subject, const ast::trait_decl &trait,
                        const std::vector<type_id> &args)
      -> std::optional<std::vector<std::pair<std::string, type_id>>>;

  auto project(type_id subject, const ast::trait_decl &trait,
               const std::vector<type_id> &args, std::string_view assoc)
      -> type_id;

  /// The leaf that stands for each projection of a type not known yet
  /// (`project`), by its subject, trait, arguments and name.
  std::unordered_map<std::string, type_id> open_projections_;

  /// Which trait's associated type one `.item` of a written `T.item` names.
  /// Found from the bounds on `T` where `T` is a parameter; a copy of the
  /// signature reads the same words with `T` answered, where no bound is left
  /// to find it by. `args` are in the declaration's own parameters.
  struct projection_step {
    const ast::trait_decl *trait = nullptr;
    std::vector<type_id> args;
    std::string assoc;
  };
  std::unordered_map<const ast::named_type *, std::vector<projection_step>>
      projection_sites_;
  std::unordered_set<const void *> projections_noted_;

  auto resolve_projection(const ast::named_type &named, const resolve_ctx &ctx)
      -> std::optional<type_id>;

  auto facts_declaring(type_id param, std::string_view assoc)
      -> std::vector<type_fact>;

  auto report_projection(source_span span, std::string_view subject,
                         std::string_view assoc,
                         const std::vector<type_fact> &from) -> void;

  /// The associated types a method of `trait[args]` reads as `self.item`
  /// when its `self` is `subject`.
  /// `except`, one of the trait's own, is left out.
  auto assoc_types_for(type_id subject, const ast::trait_decl &trait,
                       const std::vector<type_id> &args,
                       std::string_view except = {}) -> type_scope;

  /// Resolves each `T.item` in `decl`'s signature under its own parameters
  /// and bounds, and the enclosing block's, before anything reads the
  /// signature with `T` answered (`projection_sites_`).
  auto note_projections(const ast::func_decl &decl,
                        const std::vector<ast::type_param> *block_params)
      -> void;

  /// The same for the types an impl's header and associated types write.
  auto note_impl_projections(const impl_ref &impl) -> void;

  /// The same for what a `type` declaration is made of.
  auto note_type_projections(const ast::type_decl &decl,
                             const module_members &module,
                             std::optional<file_id_type> file) -> void;

  auto
  record_projection_sites(const std::vector<const ast::node *> &roots,
                          const std::vector<ast::type_param> *block,
                          const std::vector<ast::where_constraint> *block_where,
                          const std::vector<ast::type_param> *own,
                          const std::vector<ast::where_constraint> *own_where)
      -> void;

  /// Gives the types of a cloned declaration what is recorded for the ones
  /// they were copied from.
  auto copy_projection_sites(const ast::clone_map &pairs) -> void;

  auto bound_assoc_override(type_id subject, const ast::trait_decl &trait,
                            const std::vector<type_id> &args)
      -> std::optional<assoc_override>;

  auto assoc_override_help(type_id subject, const ast::trait_decl &trait,
                           const std::vector<type_id> &args)
      -> std::optional<std::string>;

  auto bound_assoc_override_help(type_id subject, const ast::type_expr &bound,
                                 const resolve_ctx &ctx)
      -> std::optional<std::string>;

  auto satisfies_concept(type_id subject, const ast::concept_decl &concept_decl)
      -> bool;


  auto resolve_satisfaction_term(const ast::named_type &named,
                                 const resolve_ctx &ctx)
      -> std::optional<satisfaction_term>;

  auto satisfies(type_id subject, const satisfaction_term &term) -> bool;

  auto describe_satisfaction_term(const satisfaction_term &term)
      -> std::string;

  auto bound_holds(type_id subject, const ast::type_expr &bound,
                   const resolve_ctx &ctx) -> std::vector<std::string>;

  /// How a `where` clause's subject is named in a diagnostic: as written when
  /// it is a name (`T`, `T.item`), and as the type it is otherwise.
  auto where_subject_spelling(const ast::type_expr &subject,
                              const ast::func_decl &decl,
                              const std::vector<ast::type_param> *block_params,
                              const module_members *home,
                              const ast::trait_decl *trait) -> std::string;

  auto check_call_bounds(
      const ast::call_expr &call, const ast::func_decl &decl,
      const module_members *owner, file_id_type decl_file,
      const generic_solution &solution, const type_scope *fixed = nullptr,
      const method_entry *block = nullptr, bool block_only = false,
      const call_callee *bound = nullptr) -> bool;

  struct method_self;
  /// What `self` is in the bounds of a called method: the block's target with
  /// the block's parameters as `fixed` answers them, or, for a call through a
  /// bound, the type that the bound is on.
  auto self_of_call(const ast::func_decl &decl, const type_scope *fixed,
                    const method_entry *block, const call_callee *bound)
      -> method_self;

  /// Whether the bounds that the trait's method `decl` puts on `self` hold
  /// for the type of an impl, which this is a copy for. Where one does not,
  /// no call of the method on the type is allowed and there is no copy. An
  /// impl for more than one type says yes, and each call is checked.
  auto default_serves_self(const ast::func_decl &decl) -> bool;

  /// Stage 5's generic half for a free function: defers a template's call to
  /// its instances, waits for open leaves, or names the concrete instance.
  /// `nullopt` leaves the call to be recorded against the template.
  auto name_generic_call(const ast::call_expr &call, const call_callee &callee,
                         const generic_solution &solution)
      -> std::optional<type_id>;

  auto solution_is_open(const generic_solution &solution) -> bool;

  auto when_solution_settles(
      const ast::func_decl &decl, const generic_solution &solution,
      std::function<void(const generic_solution &)> name_instance) -> void;

  auto substitute_solution(const ast::func_decl &decl,
                           const generic_solution &solution,
                           instance_subst &subst)
      -> std::optional<generic_solution>;

  auto settled_solution(const ast::func_decl &decl,
                        const generic_solution &solution)
      -> std::optional<generic_solution>;

  /// Names the call of a template that waited for `solution` to settle, when
  /// it settled to the parameters of the template the call stands in: its
  /// instances make the call. Answers whether it did.
  auto name_call_in_template(const ast::call_expr &call,
                             const call_callee &callee,
                             const generic_solution &solution, type_id result)
      -> bool;

  /// `allow_params`: an answer may be written in type parameters.
  auto map_solution(const ast::func_decl &decl,
                    const generic_solution &solution,
                    const std::function<type_id(type_id)> &map,
                    bool allow_params = false)
      -> std::optional<generic_solution>;

  auto instantiate_solved_call(const ast::call_expr &call,
                               const ast::func_decl &decl,
                               const module_members *owner,
                               file_id_type decl_file,
                               const generic_solution &solved_call,
                               const ast::expr *ufcs_receiver)
      -> std::optional<type_id>;

  auto report_unsolved_value_param(const ast::call_expr &call,
                                   const ast::func_decl &decl,
                                   const ast::type_param &param) -> void;

  auto report_unsolved_type_param(const ast::call_expr &call,
                                  const ast::func_decl &decl,
                                  const ast::type_param &param) -> void;

  auto report_non_numeric_value_param(const ast::call_expr &call,
                                      const ast::func_decl &decl,
                                      const ast::type_param &param) -> void;

  // ==========================================================================
  //  check_instances.cpp
  // ==========================================================================

  auto mangle_type_for_instance(type_id id) -> std::string;

  /// The name `decl` is compiled under in `owner_module`: `written`, or
  /// `written#2`, `written#3`, ... when another function of the module has
  /// that name already. A written name does not identify a function: two
  /// impls of one type can each have a method `m`, and two types can be
  /// spelled alike. Every stage that names a function asks here, so no two
  /// functions share a name.
  auto function_name(const ast::func_decl &decl, std::string_view owner_module,
                     std::string written) -> std::string;

  /// What tells one generic instance from another: the template and the
  /// types it is instantiated at. `name` is for reading and is not enough.
  auto instance_key(const ast::func_decl &tmpl, std::string_view name,
                    const generic_solution &solution,
                    const type_scope *fixed_type_params, type_id self_type,
                    const std::vector<type_id> *param_types) -> std::string;

  auto check_call_preconditions(const ast::call_expr &call,
                                const ast::func_decl &decl,
                                const std::vector<fn_param_info> &params,
                                const ast::expr *ufcs_receiver = nullptr)
      -> void;

  auto infer_call_args_loosely(const ast::call_expr &call) -> void;

  auto reject_named_payload(const ast::call_expr &call) -> void;

  auto check_variant_construction(const ast::call_expr &call,
                                  const ast::sum_variant &variant,
                                  type_id given) -> type_id;

  /// A constructor's type: `ctor` (a struct or sum type, applied or not)
  /// with each type parameter nothing has fixed yet made a fresh leaf, then
  /// tied to `expected` when that is the same type. See the definition.
  auto open_constructor_params(type_id ctor, type_id expected,
                               source_span span) -> type_id;

  auto check_prelude_variant(std::string_view name, const ast::call_expr *call,
                             source_span span, type_id expected) -> type_id;

  auto find_module_variant(std::string_view name) -> std::optional<
      std::pair<const ast::type_decl *, const ast::sum_variant *>>;

  auto resolve_variant_value(std::string_view name, const ast::call_expr *call,
                             source_span span, type_id expected)
      -> std::optional<type_id>;

  // ==========================================================================
  //  check_scopes.cpp
  // ==========================================================================

  auto is_type_like_name(std::string_view name) -> bool;

  auto value_name_candidates() -> std::vector<std::string>;

  auto emit_undefined_name(source_span span, std::string_view name) -> void;

  auto is_prelude_value_name(std::string_view name) -> bool;

  /// The parts of `lib.same`, when it names a member of a module.
  auto module_member_path(const ast::expr &expr)
      -> std::optional<std::vector<std::string>>;

  /// Whether `name` is a local here, one a capture list leaves out included.
  auto is_local_name(std::string_view name) -> bool;

  [[nodiscard]] static auto is_compiler_function_name(std::string_view name)
      -> bool;

  /// A module-level value a bare name reaches with no local binding in the
  /// way: a `def` or `static` of the module being checked, then an imported
  /// one (`use p.{f}`), then one re-exported by a session-owned wildcard
  /// import. Exactly one of `function`/`static_binding` is set.
  struct module_value_ref {
    const ast::func_decl *function = nullptr;
    const ast::static_decl *static_binding = nullptr;
    const module_members *owner = nullptr;
  };

  [[nodiscard]] auto find_module_scope_value(std::string_view name) const
      -> std::optional<module_value_ref>;

  auto resolve_ident(const ast::ident_expr &ident, type_id expected) -> type_id;

  auto emit_bare_variant(source_span span, std::string_view name, bool is_call)
      -> void;

  auto emit_undefined_variant(source_span span, std::string_view name,
                              type_id expected) -> void;

  auto static_binding_type(const ast::static_decl &decl,
                           const module_members *owner) -> type_id;

  auto check_static_binding_early(const ast::static_decl &decl,
                                  const module_members *owner) -> void;

  /// Where `decl` is declared, given the module that may hold it.
  [[nodiscard]] auto static_file(const ast::static_decl &decl,
                                 const module_members *owner) const
      -> file_id_type;

  /// Notes that `subject` is being worked out until the guard goes.
  class evaluation_guard {
  public:
    evaluation_guard(checker &owner, const ast::node &subject,
                     file_id_type file)
        : owner_(owner) {
      owner_.cache_.evaluating_.push_back({.subject = &subject, .file = file});
    }
    evaluation_guard(const evaluation_guard &) = delete;
    auto operator=(const evaluation_guard &) -> evaluation_guard & = delete;
    evaluation_guard(evaluation_guard &&) = delete;
    auto operator=(evaluation_guard &&) -> evaluation_guard & = delete;
    ~evaluation_guard() { owner_.cache_.evaluating_.pop_back(); }

  private:
    checker &owner_;
  };

  [[nodiscard]] auto is_being_evaluated(const ast::node &subject) const -> bool;

  /// Reports that `subject`, which is being worked out, needs its own value,
  /// naming everything on the way. `read`, in `read_file`, is where it is
  /// asked for again. Each of them has no value from here on.
  auto report_cycle(const ast::node &subject, source_span read,
                    file_id_type read_file) -> void;

  /// Runs `decl`'s initializer, already checked, unless its value is known.
  auto evaluate_static_binding(const ast::static_decl &decl,
                               const module_members *owner)
      -> const comptime::value *;

  /// Records the reads of `decl` that were waiting for its value.
  auto finish_static_reads(const ast::static_decl &decl) -> void;

  /// Reports the first read inside `code` of a `static` that is still being
  /// worked out, if there is one: `code` is to run now, and cannot.
  auto report_early_read(const ast::node &code) -> bool;

  /// Whether a value of `type` owns a function somewhere inside it. `seen`
  /// holds the types already looked at.
  /// Calls `visit` with each function in `value`: an `ast::func_decl` or an
  /// `ast::lambda_expr`.
  static auto each_function(const comptime::value &value,
                            const std::function<void(const ast::node &)> &visit)
      -> void;

  auto check_static_functions(const ast::static_decl &decl,
                              const comptime::value &value,
                              const module_members *owner) -> bool;

  auto ensure_static_binding_evaluated(const ast::static_decl &decl,
                                       const module_members *owner = nullptr)
      -> const comptime::value *;

  auto record_fn_value_reference(const ast::expr &reference,
                                 const ast::func_decl &decl,
                                 std::string_view owner_module) -> void;

  /// The `fn` type of a module-level function named as a value, read under
  /// the file that declares it, so its signature sees that file's imports
  /// rather than the referring file's.
  auto fn_value_type(const ast::func_decl &decl, const module_members *owner)
      -> type_id;

  /// Records `reference`, a read of the part `path` of the `static` `decl`
  /// (the whole static when `path` is empty), typed `type`. This is the one
  /// rule for reading a static. A read that borrows uses the static's global
  /// (`static_global_refs`, `static_part_paths`), and one that takes a value
  /// builds it again (`static_values`, or the global's own record). A number,
  /// a `str` or a function has a global only when `&` is written on it.
  auto record_static_read(const ast::expr &reference,
                          const ast::static_decl &decl,
                          std::span<const std::string> path, type_id type,
                          const module_members *owner) -> void;

  static auto static_part(const comptime::value &value,
                          std::span<const std::string> path)
      -> const comptime::value *;

  auto reify_static_global(const ast::static_decl &decl,
                           const comptime::value &value, type_id type,
                           std::string_view owner_module)
      -> std::optional<std::string>;

  /// The global that a reference to `value`, a `type`, points at. Made once for
  /// each part of a static that holds one.
  auto static_referent(const comptime::value &value, type_id type,
                       source_span span) -> std::optional<reified_value>;

  /// Which static values may be built. A read of a whole static builds its
  /// value at the read only when it is a scalar, a `str`, or a struct of
  /// those (`inline_only`); any other static is stored once as a global
  /// (`reify_static_global`). A part of a static, a folded call and a
  /// `static for` binding may be any value with a run-time form (`any`).
  enum class reify_mode : uint8_t { any, inline_only };

  /// `value` as a static value of `type`; `nullopt` when some part has no
  /// run-time form at its type (a closure, quoted syntax, a type). A
  /// reference has one only in a `static let`, whose global it needs
  /// (`cache_.static_home_`).
  auto reify_value(const comptime::value &value, type_id type, source_span span,
                   reify_mode mode = reify_mode::any)
      -> std::optional<reified_value>;

  auto record_const_param_reference(const ast::ident_expr &ident, type_id type)
      -> void;

  /// A `static` expression: its operand's value, worked out now and written
  /// into the program in its place.
  auto infer_static_expr(const ast::static_expr &expr, type_id expected)
      -> type_id;

  /// The first name in `expr` whose value is known only when the program runs:
  /// a parameter, a `var`, or a `let` made from one. A name `expr` binds
  /// itself is not one.
  auto run_time_name_in(const ast::expr &expr, int depth = 0)
      -> std::optional<std::pair<std::string, source_span>>;

  /// Whether the value of `expr` can depend on a generic parameter in scope:
  /// it names one, also in a type or through a `let` it reads.
  auto names_generic_param(const ast::expr &expr, int depth = 0) -> bool;

  /// Runs `expr` and gives its value; `nullopt` when it has none that a
  /// program can hold, which is reported.
  auto static_expr_value(const ast::static_expr &expr, type_id type)
      -> std::optional<reified_value>;

  /// Runs `call`, a call to the `static def` `decl` whose arguments are
  /// known, and returns its result as a static value; `nullopt` when an
  /// argument is not known now or the result has no run-time form.
  auto try_fold_comptime_only_call(const ast::call_expr &call,
                                   const ast::func_decl &decl,
                                   type_id result_type,
                                   const type_scope &type_slots)
      -> std::optional<reified_value>;

  // ==========================================================================
  //  check_operators.cpp
  // ==========================================================================

  auto check_integer_fit(const ast::literal_expr &lit, type_id target,
                         bool negated = false) -> void;

  /// Whether `id`, read as its base when it is refined, is an unsigned
  /// integer type.
  [[nodiscard]] auto is_unsigned_integer(type_id id) const -> bool;

  /// Reports a unary `-` on a value of the unsigned type `operand`, or on the
  /// number `literal` where that type is wanted.
  auto report_negated_unsigned(source_span span, type_id operand,
                               std::string_view literal = {}) -> void;

  auto open_number_literal(const ast::literal_expr &lit, type_id expected,
                           bool negated) -> type_id;

  /// The type the open number `open` has when nothing says: `float64` when a
  /// float literal is part of it, and otherwise `int32`.
  auto default_number(type_id open) -> type_id;

  /// Whether the open number `open` may turn out to be the number `type`.
  auto open_number_takes(type_id open, type_id type) -> bool;

  /// `type` where an integer is required. The open type of a float literal
  /// can never be one, so it is given its default, for the error to name.
  auto settle_as_integer(type_id type) -> type_id;

  auto infer_literal(const ast::literal_expr &lit, type_id expected,
                     bool negated = false) -> type_id;

  /// What `method`, reached through its impl, returns for a receiver of type
  /// `target`.
  auto impl_method_result(type_id target, const method_entry &method)
      -> type_id;

  auto require_operand_trait(const ast::binary_expr &binary, type_id operand,
                             std::string_view trait_name,
                             std::string_view op_name, bool wire_dispatch)
      -> type_id;

  /// `==`/`!=` on a tuple, an array, an `option` or a `result`: element by
  /// element, through the `eq` impl `std.traits` writes for each
  /// (`traits.structural.cn`). Reports a missing impl, or an element type
  /// without `eq`, at the operator; wires the dispatch to the impl's
  /// instance for the operand type. These types have no order, so `<` and
  /// friends are reported.
  auto require_structural_operator(const ast::binary_expr &binary,
                                   type_id target, std::string_view trait_name,
                                   std::string_view op_name, bool wire_dispatch)
      -> type_id;

  /// Whether `entry` is one of the types whose comparisons go through an
  /// impl on its structure rather than a declaration or a primitive:
  /// tuples, arrays, `option` and `result`.
  [[nodiscard]] static auto is_structural_comparand(const type_entry &entry)
      -> bool;

  /// The help for a bound `subject: trait_name` that fails because
  /// `subject` is a structural type holding something without the trait;
  /// nothing when it fails for another reason.
  auto structural_missing_element(type_id subject, std::string_view trait_name)
      -> std::optional<std::string>;

  /// "a tuple", "an array", "an `option`", "a `result`", for a diagnostic.
  [[nodiscard]] static auto structural_noun(const type_entry &entry)
      -> std::string;

  /// What `==` on one compares: "element by element" for a tuple or an
  /// array, "the values inside" for an `option` or a `result`.
  [[nodiscard]] static auto structural_parts(const type_entry &entry)
      -> std::string_view;

  /// The help for a structural type without `trait_name` because `element`,
  /// something it holds, lacks it.
  auto structural_unmet_help(const type_entry &entry, type_id element,
                             std::string_view trait_name) -> std::string;

  /// The first bound on `method`'s impl block (`impl[A: eq, B: eq] ...`)
  /// that `target` breaks once the block's parameters are solved from it:
  /// the parameter's type and the trait it lacks.
  auto unmet_impl_bound(const impl_match &match)
      -> std::optional<std::pair<type_id, std::string>>;

  /// The pairs of a type and an impl whose bounds are being checked, so that
  /// a bound that comes back to the question it answers ends.
  std::set<std::pair<type_id, const impl_record *>> bounds_in_check_;

  [[nodiscard]] auto can_be_float(type_id type) -> bool;

  auto require_next_value(const ast::expr &range, type_id element) -> bool;

  auto check_range_bounds(const ast::binary_expr &binary, type_id lhs,
                          type_id rhs) -> bool;

  auto report_incomparable(const ast::binary_expr &binary,
                           std::string_view op_name, type_id operand) -> void;

  auto report_non_numeric_arithmetic(const ast::binary_expr &binary,
                                     std::string_view op_name, type_id operand)
      -> void;

  auto read_as_other(type_id &lhs, type_id &rhs) const -> void;

  /// The type of an operator on the open operand `open`.
  [[nodiscard]] auto open_operator_result(type_id open) -> type_id;
  auto defer_open_arithmetic(const ast::binary_expr &binary, type_id open)
      -> type_id;

  enum class operator_kind : uint8_t { arithmetic, equality, ordering };

  /// Records what `binary` calls on operands of type `operand`, whose impls
  /// are known to allow it.
  auto wire_operator(const ast::binary_expr &binary, type_id operand,
                     operator_kind kind) -> void;

  /// `wire_operator`, and each instance's own when `operand` is written in a
  /// template's parameters.
  auto name_operator(const ast::binary_expr &binary, type_id operand,
                     operator_kind kind) -> void;

  auto defer_operator_dispatch(const ast::binary_expr &binary, type_id lhs,
                               operator_kind kind) -> void;

  auto infer_arithmetic(const ast::binary_expr &binary, type_id expected)
      -> type_id;

  auto infer_comparison(const ast::binary_expr &binary, bool is_equality)
      -> type_id;

  auto wire_ord_dispatch(const ast::binary_expr &binary, type_id lhs) -> void;

  auto wire_str_equality_dispatch(const ast::binary_expr &binary, type_id lhs)
      -> void;

  /// With `suggest_or_else`, an `option` or `result` operand also gets the
  /// help "did you mean `or else`?" (the operand of `or`/`and`).
  auto require_bool(const ast::expr &expr, std::string_view context,
                    bool suggest_or_else = false) -> void;

  static auto quote_fragment_kind_name(comptime::value_kind kind)
      -> std::string_view;

  auto require_quote_value(type_id raw_found, source_span span,
                           std::string_view context) -> void;

  /// Types an operand of `in` that holds an array literal by the other one:
  /// `a in [[5, 6]]` looks for an array among arrays, and so does
  /// `[5, 6] in rows`.
  auto type_membership_literal(const ast::call_expr &call) -> void;

  auto report_old_pipe(const ast::binary_expr &binary, type_id rhs) -> bool;
  auto infer_membership(const ast::call_expr &call) -> type_id;
  auto report_membership_mismatch(const ast::call_expr &call,
                                  const ast::expr &operand, type_id expected,
                                  type_id found) -> void;
  auto is_range_end(type_id type) -> bool;
  auto report_membership_unmet(const ast::call_expr &call, type_id subject,
                               type_id item) -> void;
  auto infer_binary(const ast::binary_expr &binary, type_id expected)
      -> type_id;

  auto raw_pointer_element_address(const ast::unary_expr &unary,
                                   type_id expected) -> std::optional<type_id>;

  auto infer_unary(const ast::unary_expr &unary, type_id expected) -> type_id;
  /// Records `type` for `place` and for what is in its parentheses.
  auto record_place_type(const ast::expr &place, type_id type) -> void;

  /// `-v` where `v`'s type is `target`. A builtin signed number or float has
  /// the operator itself, and an unsigned integer is reported. For any other
  /// type it is a call of the standard `neg` trait's method, through the impl
  /// `target` has (`impl neg for money`). Records the call in
  /// `operator_dispatches_` and returns the impl's `output`; reports a type
  /// with no such impl.
  auto check_neg_operand(const ast::unary_expr &unary, type_id target)
      -> type_id;

  /// A template's unary `-` on an operand written in its parameters: each
  /// instance names its own operator, the builtin one or an impl's `neg`.
  auto defer_neg_dispatch(const ast::unary_expr &unary, type_id operand)
      -> void;

  // ==========================================================================
  //  Impl / method tables
  // ==========================================================================

  // ==========================================================================
  //  check_impls.cpp — which impl serves a type, a trait and its arguments
  // ==========================================================================

  /// Every impl in the program, in a deque so that a record's address names
  /// the impl. Read through `impls_for` alone.
  std::deque<impl_record> impl_records_;
  std::unordered_map<const ast::trait_decl *, std::vector<impl_record *>>
      impls_by_trait_;
  std::unordered_map<const ast::impl_decl *, impl_record *> impl_of_decl_;
  std::unordered_set<const ast::type_decl *> derives_indexed_;
  bool impls_indexed_ = false;

  auto add_impl_record(const module_members &members, const impl_ref &impl)
      -> impl_record *;

  // -- Iterators as collections (check_own_collections.cpp) --

  /// What became of each impl of `iterator`: the impl of `into_iterator` made
  /// for it, or null where the program has one of its own.
  std::unordered_map<const ast::impl_decl *, impl_record *> own_collections_;

  /// Whether the program has the standard iteration traits.
  auto own_collections_on() -> bool;
  /// Whether the compiler made `impl` for an iterator.
  [[nodiscard]] auto is_own_collection(const ast::impl_decl &impl) const
      -> bool;
  /// Gives each iterator without an impl of `into_iterator` one that returns
  /// the iterator itself. Asked each time impls are added: an impl whose
  /// header is still to be read, or that a splice adds, may be the
  /// iterator's own.
  auto settle_own_collections() -> void;
  auto add_own_collection(const impl_record &iterator) -> impl_record *;
  auto withdraw_own_collection(impl_record &made) -> void;
  /// Whether `collection` serves everything the impl `iterator` is for.
  auto covers_iterator(impl_record &collection, const impl_record &iterator)
      -> bool;
  auto report_partial_collection(const impl_record &collection,
                                 const impl_record &iterator) -> void;
  /// Checks an `impl` block, and the one made for it.
  auto check_impl_item(const ast::impl_decl &decl) -> void;
  /// Leaves out what holds by rule when something in `facts` was stated.
  static auto prefer_stated(std::vector<type_fact> &facts) -> void;

  auto index_impls() -> void;

  /// The trait `deriving name` gives a type declared in `home`.
  auto derived_trait(std::string_view name, const module_members &home,
                     file_id_type file) -> const ast::trait_decl *;

  /// The record of `trait` in `type`'s `deriving` clause, or null.
  auto derived_record(const ast::type_decl &type, std::string_view trait)
      -> impl_record *;

  /// Resolves the record's target and trait arguments. False while they are
  /// being resolved further up.
  auto read_impl_header(impl_record &record) -> bool;

  /// Reads the target and the trait arguments of `record`; false when a
  /// value in them cannot be worked out yet.
  auto resolve_impl_header(impl_record &record) -> bool;

  // -- Late headers (check_late_headers.cpp) --

  /// An `impl` or `extend` block with a value in its first line that only
  /// compile-time code can work out. Its header is read after all the others,
  /// and until then nothing may be answered as if the block were not there.
  struct late_block {
    const module_members *members = nullptr;
    /// One of the two is set.
    extend_ref extend{};
    impl_record *impl = nullptr;
    /// The target, with a hole where the value belongs.
    type_id target = k_unknown_type;
  };
  std::vector<late_block> late_blocks_;
  bool late_headers_read_ = false;
  /// Trait defaults whose check waits for the late blocks.
  std::vector<const ast::func_decl *> late_defaults_;
  /// Where a late block was needed before it was read, and the header that was
  /// being worked out then, if one was.
  struct late_need {
    source_location block{};
    std::string_view keyword;
    std::optional<source_location> reader;
    auto operator==(const late_need &other) const -> bool {
      return block.file_id == other.block.file_id &&
             block.span.start == other.block.span.start;
    }
  };
  std::vector<late_need> late_needs_;
  std::optional<source_location> reading_late_;
  /// The method compile-time code is checking on its own.
  const ast::func_decl *early_method_ = nullptr;
  std::unordered_set<const ast::func_decl *> methods_checked_early_;

  /// Keeps `impl` for `read_late_headers` when its header has to wait.
  auto put_off_late_impl(const module_members &members, const impl_ref &impl)
      -> bool;
  [[nodiscard]] static auto header_of(const late_block &block)
      -> source_location;
  auto need_late_block(const late_block &block) -> void;
  /// Notes each late block that may be an impl of `trait` for `type`.
  auto need_late_impls(type_id type, const ast::trait_decl *trait) -> void;
  /// Notes each late block that may give `type` a method called `name`.
  auto need_late_methods(const type_entry &type, std::string_view name) -> void;
  /// Whether a value of `concrete` may have the type `pattern`, whatever
  /// belongs in the holes of either.
  auto may_be_type(type_id pattern, type_id concrete) -> bool;
  auto may_be_type(const type_entry &pattern, const type_entry &concrete)
      -> bool;
  auto report_late_needs() -> void;
  /// Works out the values in the late headers and adds their blocks. Every
  /// value is worked out before any block is added, so that their order in the
  /// program makes no difference.
  auto read_late_headers() -> void;
  auto register_extend_methods(const module_members &members,
                               const extend_ref &ext) -> void;

  auto impl_owns_param(const impl_record &impl, type_id param) -> bool;

  /// Whether `pattern`, over `impl`'s parameters, may be `concrete`, where a
  /// leaf in `concrete` may be anything it can still become.
  auto impl_pattern_meets(const impl_record &impl, type_id pattern,
                          type_id concrete) -> bool;

  auto solve_impl_params(const impl_record &impl, type_id pattern,
                         type_id concrete, param_subst &bindings) -> void;

  auto match_impl(impl_record &impl, type_id type,
                  const std::vector<type_id> &args)
      -> std::optional<impl_match>;

  /// Every impl of `trait` that serves `type`, at `args` when they are given.
  /// Empty `args` ask about any, and an unknown argument agrees with any.
  auto impls_for(type_id type, const ast::trait_decl *trait,
                 const std::vector<type_id> &args = {})
      -> std::vector<impl_match>;

  /// The impl of `trait[args]` that serves `type`. None when there is no such
  /// impl, and none when several at different arguments fit the question: it
  /// never picks one by the order they were written in.
  auto find_impl(type_id type, const ast::trait_decl *trait,
                 const std::vector<type_id> &args = {})
      -> std::optional<impl_match>;

  auto has_impl(type_id type, const ast::trait_decl *trait,
                const std::vector<type_id> &args = {}) -> bool;

  /// `impl`'s method `name` for `type`, the impl's own or the trait's
  /// default.
  auto impl_method(type_id type, const impl_record &impl, std::string_view name)
      -> const method_entry *;

  /// `impl_method` of the impl `find_impl` gives.
  auto trait_method(type_id type, const ast::trait_decl *trait,
                    const std::vector<type_id> &args, std::string_view name)
      -> const method_entry *;

  /// Why `type` has none of the `wanted` traits though an impl gives one to
  /// every type its bounds admit: the bound `type` misses, and what to do.
  auto blanket_shortfall(
      type_id type, const std::function<bool(const ast::trait_decl &)> &wanted)
      -> std::optional<std::string>;

  /// The same for the traits that declare `method`.
  auto blanket_shortfall(type_id type, std::string_view method)
      -> std::optional<std::string>;

  /// The methods `name` that impls for every type give the type parameter
  /// `param`, of traits none of its bounds name.
  auto blanket_methods(type_id param, std::string_view name, bool takes_self,
                       const trait_prefix *prefix)
      -> std::vector<const method_entry *>;

  /// Whether a call of `name` on `param` can mean a blanket impl's method and
  /// no bound's, so that it is a call of a known method and not of a promise.
  auto only_blanket_provides(type_id param, std::string_view name,
                             bool takes_self, const trait_prefix *prefix)
      -> bool;

  /// The filter for the methods of a `str` that stand in for an impl of an
  /// operator's trait: the ones of the library's own `extend` block. One the
  /// program gives `str`, under the same name, is not it.
  static auto is_library_extension(const method_entry &method) -> bool;

  /// The method an operator on `type` calls: `trait`'s, or the one an
  /// `extend` block gives a builtin type.
  auto operator_method(type_id type, const ast::trait_decl *trait,
                       std::string_view name) -> const method_entry *;

  /// The method a call that resolved to `decl` means once its receiver has
  /// settled to `type`: the same one, or the same trait's in the impl that
  /// serves `type`.
  auto method_at(type_id type, const ast::func_decl &decl)
      -> const method_entry *;

  /// What tells the instances of `method` for `target` from those of another
  /// impl of the same trait: the trait's arguments. Empty for the only impl.
  auto impl_discriminator(const method_entry &method, type_id target)
      -> std::string;

  /// The traits that declare a method `name`, with a receiver or without one,
  /// in an order of no meaning but the same on every run.
  auto traits_with_method(std::string_view name, bool takes_self)
      -> std::vector<const ast::trait_decl *>;

  /// What the default body being checked knows about `target`, of what its
  /// trait says: the trait and its requirements for the type it was copied
  /// for, and the bounds of the associated types and parameters that `target`
  /// is there.
  auto facts_in_default(const impl_record &of, type_id target)
      -> std::vector<type_fact>;

  /// The method a call by name means when more than one trait gives
  /// `target` one of that name: `found` where only its trait does, and in the
  /// copy of a trait's default, the method of that trait or of one it
  /// requires. Any other such call is reported and gives nothing.
  auto choose_trait_method(const ast::call_expr &call,
                           const ast::field_expr &field, type_id target,
                           const method_entry &found, type_id instance,
                           bool static_call)
      -> std::optional<const method_entry *>;

  /// Which method a call by name means: which trait's (`choose_trait_method`),
  /// and then which of the impls of that trait: `v.put(1)` with
  /// `impl sink[int32] for w` and `impl sink[str] for w`. The arguments
  /// decide, then the type wanted of the result; a call neither decides is
  /// reported and gives nothing. `found` is what the name alone reaches, or
  /// with `prefix`, the name in that trait, which leaves only the impls to
  /// choose from.
  auto choose_impl_method(const ast::call_expr &call,
                          const ast::field_expr &field, type_id target,
                          const method_entry &found, type_id instance,
                          bool static_call, const trait_prefix *prefix = nullptr)
      -> std::optional<const method_entry *>;

  // ==========================================================================
  //  check_trait_calls.cpp
  // ==========================================================================

  /// The type of a call that names a trait in front, or nothing when `call`
  /// is not one.
  auto infer_trait_call(const ast::call_expr &call,
                        const ast::field_expr &field) -> std::optional<type_id>;

  /// Whether the name in front of a trait-prefixed call could also mean
  /// something else that is declared as near as the trait. Reports it.
  auto report_trait_name_clash(const ast::field_expr &field,
                               const std::vector<std::string> &path) -> bool;

  /// The arguments in the brackets after `trait`'s name. Nothing when they
  /// are wrong, which is reported.
  auto trait_prefix_args(const ast::trait_decl &trait,
                         const explicit_generic_args &written,
                         std::string_view spelled, source_span span)
      -> std::optional<std::vector<type_id>>;

  /// A trait method's signature in the trait's own terms.
  struct trait_method_terms {
    std::vector<fn_param_info> params;
    type_id result = k_unknown_type;
    /// What an impl gives an answer for: `self`, or the constructor
    /// parameter of a trait over constructors (`monad[M[_]]`'s `M`).
    type_id subject = k_unknown_type;
  };
  /// The type a trait's method speaks of: `self`, or for a trait over
  /// constructors, which has no `self`, its first parameter.
  auto trait_subject(const ast::trait_decl &trait) -> type_id;

  /// The answers to `trait`'s parameters for a call through a bound on
  /// `subject` whose brackets are `args`. A bound on a trait over
  /// constructors, `M: monad`, has none: what it answers is `M` itself.
  static auto bound_trait_args(const ast::trait_decl &trait, type_id subject,
                               std::vector<type_id> args)
      -> std::vector<type_id>;

  auto trait_terms_of(const ast::trait_decl &trait, const ast::func_decl &method,
                      const std::vector<type_id> &args) -> trait_method_terms;

  /// Whether `pattern` has `param` where matching it against a type says what
  /// `param` is. `T.item` does not say what `T` is.
  auto tells_param(type_id pattern, type_id param) -> bool;

  /// Whether a method of `trait` can give back a `self` of its own making.
  auto makes_self(const ast::trait_decl &trait) -> bool;

  /// Whether the signature of `trait`'s method `name` says which type's it is.
  auto signature_names_self(const ast::trait_decl &trait, std::string_view name)
      -> bool;

  /// A trait-prefixed call of a method without `self`. The arguments say
  /// which impl it means, then the type wanted of the result.
  auto infer_trait_static_call(const ast::call_expr &call,
                               const ast::field_expr &field,
                               const trait_prefix &prefix) -> type_id;

  /// The type of the only impl of `prefix`'s trait at the trait arguments
  /// that `bindings` knows, when it knows any.
  auto impl_target_at_args(const trait_prefix &prefix,
                           const param_subst &bindings)
      -> std::optional<type_id>;

  /// Whether a bound on `trait` at `args` is one `prefix` names.
  auto prefix_admits(const trait_prefix &prefix, type_id type,
                     const ast::trait_decl *trait,
                     const std::vector<type_id> &args) -> bool;

  /// The arguments of `prefix`'s trait that the trait the call names
  /// requires of `type`: `conv[int32]` for a `scaled[int32]`, with `trait
  /// scaled[T] requires conv[T]`. Empty when `type` does not have the named
  /// trait. Only for a prefix with `named` set.
  auto required_args(const trait_prefix &prefix, type_id type)
      -> std::vector<std::vector<type_id>>;

  /// Every impl for `type` that `prefix` can mean.
  auto prefix_impls(const trait_prefix &prefix, type_id type)
      -> std::vector<impl_match>;

  /// The one trait among those `trait[args]` requires that declares `method`.
  /// Null when none does, and an error when several do.
  auto find_required_method(const ast::field_expr &field,
                            const ast::trait_decl &trait,
                            const std::vector<type_id> &args,
                            std::string_view spelled)
      -> std::expected<std::optional<trait_prefix>, type_id>;

  /// `type`'s method `name` from an impl of `prefix`'s trait. The first one
  /// when several impls fit, for `choose_impl_method` to choose from.
  auto prefixed_method(type_id type, const trait_prefix &prefix,
                       std::string_view name) -> const method_entry *;

  /// `type_has_member` for the method a trait-prefixed call names.
  auto has_prefixed_method(type_id type, const trait_prefix &prefix) -> bool;

  /// The arguments of `call` that fill parameters: all but the receiver of a
  /// trait-prefixed call.
  [[nodiscard]] auto written_args(const ast::call_expr &call) const
      -> std::span<const ast::call_arg>;

  /// The expression a method call's receiver is written as.
  [[nodiscard]] auto receiver_of(const ast::call_expr &call,
                                 const ast::field_expr &field) const
      -> const ast::expr *;

  /// The name `trait` has here: its own, one a `use` gave it, or its path.
  auto trait_spelling(const ast::trait_decl &trait) -> std::string;

  /// The call of `trait`'s method `name` that names the trait, as it can be
  /// written here: `lib.shape.describe(s)`.
  auto prefixed_spelling(const ast::trait_decl &trait,
                         const std::vector<type_id> &args,
                         std::string_view name, const ast::expr *receiver,
                         std::span<const ast::call_arg> rest) -> std::string;

  auto report_missing_prefix_impl(source_span span, type_id type,
                                  const trait_prefix &prefix) -> void;
  auto report_missing_prefix_bound(const ast::field_expr &field,
                                   type_id receiver,
                                   const std::string &receiver_name,
                                   const trait_prefix &prefix) -> void;
  auto report_not_a_trait_method(const ast::trait_decl &trait,
                                 std::string_view spelled,
                                 std::string_view member, source_span span)
      -> void;

  /// The calls whose first argument is the receiver.
  std::unordered_set<const ast::call_expr *> receiver_first_calls_;

  // ==========================================================================
  //  check_methods.cpp
  // ==========================================================================

  /// The trait `impl` implements, or null for an inherent impl and for a
  /// name that means no trait.
  auto trait_of_impl(const impl_ref &impl) -> const ast::trait_decl *;

  auto type_key_of(const type_entry &entry) -> std::string;

  /// The standard library is one package, and the program another.
  static auto in_standard_library(std::string_view module) -> bool;

  /// Whether an impl for `target` is one for every type: its target is one
  /// of its own parameters, or an application of one.
  auto is_blanket_target(type_id target) -> bool;

  /// Whether some choice of the parameters makes the two lists of types the
  /// same: the target, then the trait's arguments.
  auto impl_headers_overlap(const std::vector<type_id> &first,
                            const std::vector<type_id> &second) -> bool;

  /// The stdlib modules whose members are reachable without an explicit
  /// `use`. Shared by the type and variant lookups below, which have to agree:
  /// a sum type reachable by name whose variants were not would let
  /// `ordering` be written in a signature and never constructed.
  static constexpr std::array<std::string_view, 5> k_prelude_reexport_modules =
      {"prelude", "std.traits", "std.iter", "std.list", "std.string"};

  auto find_prelude_trait(std::string_view name) const
      -> std::optional<scope_match<trait_decl_ref>>;

  /// The trait `std.traits` or `std.iter` declares as `name`: the one an
  /// operator, a comparison or an interpolation means, whatever a module of the
  /// same name declares. In a session without the standard library, the trait
  /// `name` finds in scope stands in for it.
  auto standard_trait(std::string_view name) -> const ast::trait_decl *;

  /// The concept `std.traits` declares as `name` (`numeric`), with the same
  /// fallback as `standard_trait`.
  auto standard_concept(std::string_view name) -> const ast::concept_decl *;

  auto find_prelude_type(std::string_view name)
      -> std::optional<std::pair<const ast::type_decl *, std::string>>;

  /// Finds a sum variant named `name` declared by a prelude-re-exported type
  /// — `@less`/`@equal`/`@greater` of `ordering`. Returns the declaring type
  /// and module alongside the variant, for the same interning reason
  /// `find_prelude_type` does.
  struct prelude_variant_ref {
    const ast::type_decl *sum_decl;
    const ast::sum_variant *variant;
    std::string module_name;
  };

  auto find_prelude_variant(std::string_view name)
      -> std::optional<prelude_variant_ref>;

  auto find_prelude_function(std::string_view name)
      -> std::optional<std::pair<func_decl_ref, const module_members *>>;

  /// The trait `path` names in `home` and `file`. A file without the prelude
  /// still derives and implements the prelude's traits by name.
  auto resolve_trait_decl_from(const std::vector<std::string> &path,
                               const module_members *home, file_id_type file)
      -> const ast::trait_decl *;

  auto impl_expected_ctor_arity(const impl_ref &impl) -> std::optional<size_t>;

  auto resolve_impl_target(const impl_ref &impl) -> type_id;

  auto resolve_extend_target(const extend_ref &ext) -> type_id;

  auto build_method_table() -> void;

  /// One impl's copy of a default body its trait writes. The copy is a
  /// method of the impl like the ones written in it: a template over the
  /// impl's parameters and its own. It is in the method table from the
  /// start; its body is checked once every `impl` is registered, or earlier
  /// when something asks for its inferred result (`check_trait_default`).
  struct trait_default {
    const ast::trait_decl *trait_decl = nullptr;
    const impl_record *impl = nullptr;
    const module_members *trait_module = nullptr;
    file_id_type trait_file_id = 0;
    /// The impl's own type parameters and `where` clause, and where it was
    /// written.
    const std::vector<ast::type_param> *impl_type_params = nullptr;
    const std::vector<ast::where_constraint> *impl_where = nullptr;
    const module_members *impl_module = nullptr;
    file_id_type impl_file_id = 0;
    /// See `trait_default_bindings`.
    type_scope fixed_type_params;
    bool checked = false;
  };
  std::unordered_map<const ast::func_decl *, trait_default> trait_defaults_;

  auto
  register_impl_methods(const module_members &members, const impl_ref &impl,
                        std::vector<const ast::func_decl *> &defaults) -> void;

  auto add_synthesized_impl(impl_ref impl) -> void;

  auto add_derived_impl(const ast::type_decl &type, std::string_view trait,
                        impl_ref impl) -> void;

  /// Copies the default `decl` for one impl, puts the copy in `methods`, and
  /// gives it back, or null when the body cannot be copied. `origin` names
  /// the impl and the trait.
  auto register_trait_default(const ast::func_decl &decl, type_id target,
                              const std::string &target_type_name,
                              trait_default origin,
                              std::deque<method_entry> &methods)
      -> const ast::func_decl *;

  /// Checks the body of an impl's copy of a trait default, unless it has
  /// been or is being checked.
  auto check_trait_default(const ast::func_decl &decl) -> void;

  /// A view of the method tables for a lookup that needs none of the
  /// checker's own work (no table build, no derivation).
  auto method_lookup() -> method_resolver;

  /// How far the `extend` blocks of `home` are from the code being checked
  /// (chapter 22): its own module, then the ones around it from the inside
  /// out, then a module it uses, then one of the prelude's. Nothing when none
  /// of these holds.
  [[nodiscard]] auto extension_distance(const module_members &home) const
      -> std::optional<int>;

  /// The modules that the `use`s in scope name, or name something of.
  [[nodiscard]] auto used_modules() const
      -> const std::unordered_set<std::string> &;

  /// The help for a method that is missing only because the module with its
  /// `extend` block is not imported.
  auto hidden_extension_help(const type_entry &entry, type_id instance,
                             std::string_view name)
      -> std::optional<std::string>;

  /// Reports a call of `chosen`, at `span`, that means a method of another
  /// `extend` block as much. Whether it did.
  auto report_rival_extension(const method_entry &chosen, type_id receiver,
                              source_span span) -> bool;

  /// Records that `call`, in the standard library, reached `method` by its
  /// name on `receiver`, when the program gives the type that method through
  /// a trait of its own. An error the library then has
  /// is laid at the program's block (`program_override`).
  auto note_program_override(const method_entry &method, type_id receiver,
                             source_span call) -> void;

  /// The one query over the method tables, for a receiver `instance` that
  /// is the type `id` (`k_unknown_type` when the caller has only the entry).
  /// Builds the tables first, and when nothing is declared, derives the
  /// methods of a generic `deriving` type for this instantiation and asks
  /// again — see `method_resolver::resolve` for the rules of the search.
  auto resolve_method(const type_entry &instance, type_id id,
                      std::string_view name, const method_filter &accepts = {})
      -> method_resolution;

  auto resolve_method(type_id receiver, std::string_view name,
                      const method_filter &accepts = {}) -> method_resolution;

  /// The method `resolve_method` finds when it is a declared one, which is
  /// the only kind a user type can have. A builtin receiver answers null.
  auto find_method(const type_entry &instance, std::string_view name,
                   type_id instance_id = k_unknown_type,
                   const method_filter &accepts = {}) -> const method_entry *;

  [[nodiscard]] static auto
  has_builtin_inherent_method(const type_entry &object, std::string_view name)
      -> bool;

  auto match_params(type_id pattern, type_id concrete, param_subst &bindings,
                    bool allow_override = false) -> void;

  auto mentions_abstract_type(type_id id, bool leaves_are_answers = false)
      -> bool;

  auto mentions_template_param(type_id id) -> bool;

  auto mentions_type_param(type_id id) -> bool;

  /// Whether `part` is `id` or appears inside it.
  auto mentions(type_id id, type_id part) -> bool;

  auto mentions_unknown(type_id id) -> bool;

  /// Whether `id` holds no `unknown`, error, or inference variable anywhere.
  /// Unlike `mentions_unknown`, an applied type parameter (`F[A]`) and a
  /// type parameter are settled: they are the caller's own terms.
  auto is_settled_type(type_id id) -> bool;

  auto substitute_solved(type_id id, const param_subst &bindings) -> type_id;

  /// A trait that `type` implements and that has the name of `trait` without
  /// being it, or null: what a message names when a type has a module's own
  /// `show` where interpolation needs the standard `show`.
  auto same_name_impl_trait(type_id type, const ast::trait_decl &trait)
      -> const ast::trait_decl *;

  auto solve_from_bounds(const ast::func_decl &decl,
                         const module_members *owner, param_subst &bindings)
      -> void;

  auto derived_method_result(type_id instance, std::string_view name)
      -> std::optional<type_id>;

  // ==========================================================================
  //  check_calls.cpp
  // ==========================================================================

  auto builtin_method_result(const type_entry &object, std::string_view name)
      -> type_id;

  [[nodiscard]] auto report_unknown_builtin_method(const ast::call_expr &call,
                                                   const ast::field_expr &field,
                                                   const type_entry &entry,
                                                   type_id object)
      -> std::optional<type_id>;

  [[nodiscard]] static auto builtin_method_names(const type_entry &object)
      -> std::vector<std::string>;

  auto available_method_name_list(const type_entry &instance)
      -> std::vector<std::string>;

  auto available_method_names(const type_entry &instance) -> std::string;

  auto instantiate_impl_method_for(const ast::node &site,
                                   const method_entry &method,
                                   const type_entry &receiver_entry,
                                   type_id receiver_type)
      -> const ast::func_decl *;

  auto impl_needs_instance(const method_entry &method,
                           const type_entry &receiver) -> bool;

  auto solve_impl_value_params(const method_entry &method, type_id concrete,
                               param_subst &bindings) -> void;

  auto carry_impl_value_slots(const method_entry &method,
                              const param_subst &bindings,
                              generic_solution &solution) -> void;

  auto receiver_fills_first_param(const method_entry &method,
                                  const type_entry &instance) -> bool;

  /// The arguments in brackets after the member `call` names: the `8` of
  /// `p.take[8]()`.
  auto member_explicit_args(const ast::call_expr &call)
      -> explicit_generic_args;

  /// Rejects brackets (`explicit_args`, written at `span`) on a callee
  /// `decl` that has no compile-time parameters to fill.
  auto check_method_accepts_generic_args(
      source_span span, const ast::func_decl &decl,
      const explicit_generic_args &explicit_args) -> bool;

  // ==========================================================================
  //  UFCS — free functions called with method syntax
  //  (`spec/collections-algorithms-design.md` §3)
  //
  //  `recv.f(a...)` falls back to `f(recv, a...)` when no method `f` exists.
  //  This is the *last* arm of `infer_method_call`'s lookup ladder, always,
  //  which is the property that makes it safe to ship: a free function can
  //  never shadow a method, so adding one to the standard library can never
  //  silently change the meaning of code that already compiles.
  //
  //  Nothing new is needed downstream. Lowering already emits a receiver as
  //  a prepended first argument for any `resolved_callee` carrying one (see
  //  `resolved_callee::receiver`), and an empty `impl_target_type` already
  //  means "call this by its bare name" — which is exactly a free function.
  //  So a UFCS call lowers as the plain call it desugars to, and both
  //  backends never learn the feature exists.
  // ==========================================================================

  /// One free function that `recv.f(...)` might mean.
  /// Where a UFCS candidate was found, lowest number = highest precedence.
  /// Mirrors the order `infer_call` resolves a bare `name(...)` in, which is
  /// what makes `x.f()` and `f(x)` agree on which `f` they mean.
  enum class ufcs_origin : uint8_t {
    this_module = 0,     ///< Declared right here.
    explicit_import = 1, ///< Named by a `use` of its own.
    wildcard_import = 2, ///< Reached through a `use pkg.*`.
    prelude = 3,         ///< Implicitly in scope everywhere.
  };

  struct ufcs_candidate {
    const ast::func_decl *decl = nullptr;
    const module_members *owner = nullptr;
    file_id_type file_id = 0;
    ufcs_origin origin = ufcs_origin::this_module;
  };

  // ==========================================================================
  //  check_ufcs.cpp
  // ==========================================================================

  [[nodiscard]] auto is_ufcs_eligible(const ast::func_decl &decl,
                                      bool same_module) -> bool;

  [[nodiscard]] auto collect_ufcs_candidates(const std::string &name)
      -> std::vector<ufcs_candidate>;

  /// How a receiver of type `receiver` sits against a first parameter
  /// declared `param` (§3.2).
  enum class receiver_fit : uint8_t {
    fits,         ///< Callable as written.
    needs_mut,    ///< Shape matches, but `&mut T` wants a mutable receiver.
    does_not_fit, ///< Different type entirely; not a candidate.
  };

  [[nodiscard]] auto receiver_is_mutable_lvalue(const ast::expr &receiver,
                                                type_id receiver_type) -> bool;

  [[nodiscard]] auto classify_receiver_fit(type_id param, type_id receiver,
                                           bool receiver_is_mutable)
      -> receiver_fit;

  [[nodiscard]] auto describe_ufcs_candidate(const ufcs_candidate &candidate)
      -> std::string;

  [[nodiscard]] static auto ufcs_candidate_path(const ufcs_candidate &candidate)
      -> std::string;

  auto check_ufcs_call(const ast::call_expr &call, const ast::field_expr &field,
                       const ufcs_candidate &candidate, type_id receiver_type)
      -> type_id;

  /// What an array literal is expected to be where a function is called on it
  /// with a dot: `[1, 2].wrap()` is `wrap([1, 2])`, so the other arguments and
  /// the type wanted of the call say it. `unknown` when they do not, or when
  /// the name is a method of `list`.
  auto literal_receiver_type(const ast::call_expr &call,
                             const ast::field_expr &field,
                             const ast::expr &receiver) -> type_id;

  /// Whether a visible free function named by `field` takes a receiver of this
  /// type.
  auto ufcs_accepts(const ast::field_expr &field, type_id receiver_type)
      -> bool;

  auto pin_literal_receiver_by_ufcs(const ast::field_expr &field,
                                    type_id receiver) -> bool;

  auto try_ufcs_call(const ast::call_expr &call, const ast::field_expr &field,
                     type_id receiver_type) -> std::optional<type_id>;

  auto infer_method_call(const ast::call_expr &call,
                         const ast::field_expr &field) -> type_id;

  auto infer_receiver_call(const ast::call_expr &call,
                           const ast::field_expr &field,
                           const ast::expr &receiver,
                           const trait_prefix *prefix) -> type_id;

  [[nodiscard]] auto is_literal_tree(const ast::expr &expr, type_id target)
      -> bool;

  auto check_conversion_call(const ast::call_expr &call,
                             std::string_view target_name) -> type_id;

  auto resolve_applied_type_receiver(const ast::expr &object)
      -> std::optional<type_id>;

  /// What `find_static_callee` found: nothing (not a static form), a callee
  /// for `check_call`, or the call's type when the finder answered the call
  /// itself (a reported missing static, or a static through a bound).
  using static_callee = std::variant<std::monostate, call_callee, type_id>;

  /// What `find_method_callee` found: nothing (a builtin method the
  /// compiler answers itself), a callee for `check_call`, or the call's
  /// type when the finder answered the call (a reported missing method, a
  /// derived method, a `fn` field, UFCS, or a
  /// receiver-style method).
  using method_callee = std::variant<std::monostate, call_callee, type_id>;

  /// `check_call` for a method called on a value.
  auto check_receiver_call(const ast::call_expr &call,
                           const call_callee &callee) -> type_id;

  /// The method a `receiver.m(...)` call names on a struct, sum, opaque or
  /// existential receiver, or through a builtin's impl or `extend` block.
  /// `object` is the receiver's type after `deref` steps; `handle` the type
  /// before them.
  auto find_method_callee(const ast::call_expr &call,
                          const ast::field_expr &field,
                          const ast::expr &receiver, type_id object,
                          type_id handle, bool via_deref,
                          const trait_prefix *prefix) -> method_callee;

  /// The static member a `Type.f(...)` call names: on an applied type
  /// (`wrap[int32].make`), a prelude constructor (`option.pure`), a type
  /// parameter (`T.zero()`), a builtin scalar (`int64.zero()`) or a bare type
  /// name, generic or not (`box.make(40)`, `point.make`).
  auto find_static_callee(const ast::call_expr &call,
                          const ast::field_expr &field) -> static_callee;

  auto static_member_callee(const ast::call_expr &call,
                            const ast::field_expr &field,
                            const method_entry &named, type_id target,
                            type_id self_type, std::string target_name,
                            const trait_prefix *prefix) -> static_callee;

  auto report_missing_type_param_static(const ast::field_expr &field,
                                        const std::string &param_name,
                                        type_id target,
                                        const std::string &fn_name) -> void;

  auto infer_qualified_call(const ast::call_expr &call,
                            const ast::field_expr &field)
      -> std::optional<type_id>;

  /// Types a call expression by dispatching on its callee's shape: a method
  /// call (field-expr callee) goes to `infer_method_call`; a computed
  /// callable value is checked against its `fn(...)` type; a variant-ident
  /// callee constructs that variant; otherwise the identifier is resolved in
  /// order through local bindings, the current module's functions, imports,
  /// a real declaration in the auto-imported prelude (`find_prelude_function`
  /// — `println`/`print`/`eprintln`/`eprint`), a handful of remaining
  /// prelude forms with their own hard-coded signature (`panic`, `assert`,
  /// ...), a builtin conversion call, a bare variant spelling, or an
  /// undefined-name error.
  /// A free function a callee names, together with where it came from: the
  /// module that owns it and the file it was declared in.
  struct callable_lookup {
    const ast::func_decl *decl = nullptr;
    const module_members *owner = nullptr;
    file_id_type file_id{};
  };

  /// The free function a bare name calls: one of the current module's, then
  /// one an import brings in under that name, then one a wildcard import
  /// re-exports, then a prelude function. An import that names a module
  /// member other than a function stops the search.
  auto find_callable_decl(std::string_view name)
      -> std::optional<callable_lookup>;

  /// Folds `call`, a call to the `static def` `decl` from run-time code, to
  /// the value its result is (`folded_comptime_calls_`), and reports an
  /// error when the call cannot run at compile time. False when the call is
  /// not this (compile-time code, a template) or could not be folded.
  auto fold_static_call(const ast::call_expr &call, const ast::func_decl &decl,
                        type_id result_type, const type_scope &type_slots)
      -> bool;

  /// Reports a call to the `static def` `decl` that cannot run at compile
  /// time.
  auto report_unfoldable_static_call(const ast::call_expr &call,
                                     const ast::func_decl &decl) -> void;

  /// Reports `T.name(...)` where `type`, spelled `type_name`, has no static
  /// function `name`, saying so differently when `name` is a method taking
  /// `self`.
  auto report_missing_type_static(const ast::field_expr &field, type_id type,
                                  const std::string &type_name) -> void;

  /// Whether `self` names the type here and no value: the body of a method,
  /// or a default value, with no `self` parameter.
  auto self_names_type() -> bool;

  /// Reports `self` read as a value where it names only the type.
  auto report_self_is_no_value(source_span span) -> void;

  /// The associated type `path` names when it is `self.item`, in a trait or
  /// an impl. A field of `self` by that name hides it, except in a trait's
  /// default body.
  auto associated_type_of_self(const std::vector<std::string> &path)
      -> std::optional<type_id>;

  /// The module path `object` spells when it is the left side of a
  /// qualified call (`limits` in `limits.max()`, `std.io` in
  /// `std.io.open()`), or nullopt when it is rooted at a value.
  auto qualified_call_root(const ast::expr &object)
      -> std::optional<std::vector<std::string>>;

  /// Reports `root.member` when `root` names a module that declares nothing
  /// by that name, or a trait, which has no functions of its own. Returns
  /// whether it did.
  auto report_missing_member(const std::vector<std::string> &root,
                             const std::string &member, source_span span)
      -> bool;

  auto find_path_function(const std::vector<std::string> &root,
                          const std::string &fn_name)
      -> std::optional<callable_lookup>;

  /// The free function `callee` names, written bare or module-qualified,
  /// with any bracketed type arguments already taken off.
  auto find_function_callee(const ast::expr &callee)
      -> std::optional<callable_lookup>;

  /// Checks a call to the free function `found`, which every callee form
  /// that names one (bare, imported, qualified, explicitly instantiated)
  /// goes through: it records the callee's type on `callee_node` and the
  /// callee record, then checks the arguments and binds `explicit_args`.
  auto check_function_call(const ast::call_expr &call,
                           const ast::expr &callee_node,
                           const callable_lookup &found,
                           const explicit_generic_args &explicit_args)
      -> type_id;

  auto infer_explicit_generic_call(const ast::call_expr &call)
      -> std::optional<type_id>;

  auto infer_layout_query_call(const ast::call_expr &call)
      -> std::optional<type_id>;

  auto require_machine_context(source_span span, std::string_view operation)
      -> bool;

  auto infer_uninit_call(const ast::call_expr &call) -> std::optional<type_id>;

  auto infer_ptr_cast_call(const ast::call_expr &call)
      -> std::optional<type_id>;

  auto infer_slice_from_raw_parts_call(const ast::call_expr &call)
      -> std::optional<type_id>;

  auto infer_implements_call(const ast::call_expr &call)
      -> std::optional<type_id>;

  auto infer_call(const ast::call_expr &call, type_id expected) -> type_id;

  [[nodiscard]] static auto
  called_name_for_diagnostic(const ast::call_expr &call) -> std::string;

  auto infer_call_unguarded(const ast::call_expr &call, type_id expected)
      -> type_id;

  // ==========================================================================
  //  check_expr.cpp
  // ==========================================================================

  auto infer_type_name_member(const ast::field_expr &field)
      -> std::optional<type_id>;

  auto struct_field_names(const type_entry &instance) -> std::string;

  // ==========================================================================
  //  check_methods.cpp
  // ==========================================================================

  auto type_has_member(type_id type, std::string_view name) -> bool;

  auto deref_method_of(type_id type) -> const method_entry *;

  auto resolve_deref_step(const ast::expr &receiver, type_id handle,
                          source_span span) -> std::optional<deref_step>;

  /// With `prefix`, looks for a type that has the method of that trait
  /// instead of any member of the name.
  auto deref_chain(const ast::expr &receiver, type_id object,
                   std::string_view name, source_span span,
                   const trait_prefix *prefix = nullptr)
      -> std::optional<std::pair<std::vector<deref_step>, type_id>>;

  [[nodiscard]] auto deref_steps_of(const ast::node *node) const
      -> const std::vector<deref_step> *;
  [[nodiscard]] auto path_deref_steps_recorded(
      const ast::module_path_expr &path) const -> bool;
  auto record_through(const ast::node &node, type_id have) -> void;
  auto record_place_through(const deref_site &site, type_id have) -> void;
  auto set_segment_deref_mut(const ast::module_path_expr &path,
                             std::size_t size, std::size_t segment,
                             deref_step step) -> void;
  auto record_deref_steps(const deref_site &site, std::vector<deref_step> steps)
      -> void;

  [[nodiscard]] static auto deref_site_receiver(const deref_site &site)
      -> const ast::expr &;

  auto lookup_through_deref(const deref_site &site, type_id object,
                            std::string_view name, source_span span,
                            const trait_prefix *prefix = nullptr)
      -> std::optional<type_id>;

  auto defer_deref_steps(const deref_site &site, type_id object,
                         std::string name, source_span span,
                         const trait_prefix *prefix) -> void;

  auto deref_operator_target(const ast::expr &operand, type_id handle,
                             source_span span) -> std::optional<type_id>;

  [[nodiscard]] static auto cannot_be_dereferenced(const type_entry &entry)
      -> bool;

  auto report_deref_of_non_reference(const ast::unary_expr &unary, type_id type)
      -> void;

  auto deref_search_note(type_id type) -> std::optional<std::string>;

  auto place_through_deref(const ast::expr &target) -> std::optional<type_id>;

  [[nodiscard]] auto place_of(const ast::expr &target) const -> place_origin;
  auto record_place_origin(const ast::expr &place) -> void;
  auto record_template_deref_count(const deref_site &site, std::size_t count)
      -> void;
  [[nodiscard]] auto deref_step_count(const ast::expr *node) const
      -> std::size_t;
  [[nodiscard]] auto path_deref_step_counts(const ast::module_path_expr &path)
      const -> std::vector<std::size_t>;
  auto record_path_write_through_deref_mut(const ast::module_path_expr &path,
                                           std::string_view what) -> bool;
  auto record_write_through_deref_mut(const ast::expr &target,
                                      std::string_view what) -> bool;
  auto record_handle_deref_mut(const ast::expr &handle_node, source_span span,
                               std::string_view what) -> bool;
  auto deref_mut_method_of(type_id type) -> const method_entry *;
  auto resolve_handle_step(const ast::expr &receiver, type_id handle,
                           source_span span, const method_entry *method)
      -> std::optional<deref_step>;
  auto report_write_through_deref(source_span span, type_id handle,
                                  std::string_view what) -> void;

  auto method_callable_through_deref(const ast::call_expr &call,
                                     const ast::field_expr &field,
                                     const ast::expr &receiver,
                                     const ast::func_decl &method,
                                     const ast::trait_decl *trait,
                                     type_id target, type_id handle) -> bool;

  auto field_info_type() -> type_id;

  auto field_info_member_type(std::string_view name, source_span span)
      -> type_id;

  auto static_for_element_type(const ast::expr &iterable) -> type_id;

  auto field_access_type(type_id object, std::string_view name,
                         source_span span, const deref_site &site = {})
      -> type_id;

  [[nodiscard]] auto
  report_unknown_builtin_field(std::string_view name, source_span span,
                               const type_entry &entry, type_id object)
      -> std::optional<type_id>;

  auto infer_field(const ast::field_expr &field) -> type_id;

  auto open_member_owner(type_id object, std::string_view name)
      -> std::optional<std::pair<type_id, known_enough>>;
  auto infer_module_static_field(const ast::field_expr &field)
      -> std::optional<type_id>;

  auto classify_dotted_root(std::string_view root, bool root_is_local)
      -> dotted_root;

  auto dotted_root_is_value(std::string_view root) -> bool;

  auto infer_module_path(const ast::module_path_expr &path, type_id expected)
      -> type_id;

  /// The type of `site`, which names `decl` as a value where an `expected`
  /// is wanted.
  auto infer_function_value(const ast::expr &site, const ast::func_decl &decl,
                            const module_members *owner, type_id expected)
      -> type_id;

  /// Whether `decl` has no value of its own: each use needs an instance, or
  /// the compiler builds each call of it.
  [[nodiscard]] auto needs_lambda(const ast::func_decl &decl) -> bool;

  /// Types `site`, the name of a function with no value of its own, as a
  /// lambda that calls it, when `expected` is a function type. `own` is the
  /// function's type as declared, or unknown for one the compiler provides.
  auto infer_function_lambda(const ast::expr &site, std::string_view name,
                             type_id own, type_id expected) -> type_id;

  /// The name `site` as the parser writes it in front of a call's `(`: the
  /// last part of a path is a field of what comes before it, with the
  /// arguments in brackets.
  auto called_name(const ast::expr &site) -> ast::ptr<ast::expr>;

  /// `(a, b) => f(a, b)` for the function `site` names, kept in
  /// `function_lambdas_`.
  auto make_function_lambda(const ast::expr &site, size_t arity)
      -> const ast::lambda_expr &;

  /// The function `expr` names as a value, if it `needs_lambda`.
  auto lambda_function_named(const ast::expr &expr)
      -> std::optional<callable_lookup>;

  /// The type of `expr` when it is a generic function or an intrinsic with
  /// arguments in brackets (`same[int32]`), used as a value.
  auto infer_bracketed_function(const ast::expr &expr, type_id expected)
      -> std::optional<type_id>;

  /// The `static` a module-rooted path names, and where its fields start:
  /// `geo.origin` (first field past the end) or `geo.origin.y` (first field
  /// `y`) — the longest prefix naming a `static` wins.
  struct module_static_prefix {
    const ast::static_decl *decl = nullptr;
    const module_members *owner = nullptr;
    size_t first_field = 0;
  };

  [[nodiscard]] auto
  find_module_static_prefix(const std::vector<std::string> &segments) const
      -> std::optional<module_static_prefix>;

  auto infer_module_static_projection(const ast::module_path_expr &path)
      -> type_id;

  /// Runs `body` with `owner` (declared in `file`) as the module being
  /// checked — module, file, and imports — so the names it reads resolve
  /// the way they do at the declaration. Compile-time code crosses modules
  /// this way: a `static` initializer reached from another module, and a
  /// `static def` body called from one.
  template <typename F>
  auto in_module_context(const module_members &owner, file_id_type file,
                         F &&body) -> decltype(body()) {
    if (&owner == file_.module_ && file == file_.file_id_ &&
        file_.file_id_.uses() == nullptr) {
      return std::forward<F>(body)();
    }
    const auto saved_module = file_.module_;
    const auto saved_module_name = file_.module_name_;
    const auto saved_file = file_.file_id_;
    file_.module_ = &owner;
    file_.module_name_ = owner.module_name;
    file_.file_id_ = file;
    comptime_eval_.set_file(file_.file_id_);
    auto result = std::forward<F>(body)();
    file_.module_ = saved_module;
    file_.module_name_ = saved_module_name;
    file_.file_id_ = saved_file;
    comptime_eval_.set_file(file_.file_id_);
    return result;
  }

  /// `body` run apart from the code being checked: what it checks is no part
  /// of the template, the instance, the compile-time expression, the loop or
  /// the probe that asked for it.
  template <typename F> auto out_of_turn(F &&body) -> void {
    // Inheriting the template would defer the instance-only decisions of
    // `body` (such as `deref` steps) to instances that are never made (todo
    // item 63).
    const auto *saved_template =
        std::exchange(function_.current_template_, nullptr);
    auto saved_values = std::exchange(session_.const_param_values_, {});
    auto saved_sites = std::exchange(session_.instantiation_sites_, {});
    const auto saved_depth = std::exchange(comptime_expr_depth_, 0);
    const auto saved_blocks =
        std::exchange(function_.static_for_block_depth_, 0);
    const auto saved_only =
        std::exchange(function_.in_comptime_only_function_, false);
    const auto saved_held = std::exchange(held_, {});
    const auto saved_silent = comptime_eval_.set_silent(false);
    const auto saved_survey = std::exchange(cache_.surveying_types_, false);
    std::forward<F>(body)();
    cache_.surveying_types_ = saved_survey;
    comptime_eval_.set_silent(saved_silent);
    held_ = saved_held;
    function_.in_comptime_only_function_ = saved_only;
    function_.static_for_block_depth_ = saved_blocks;
    comptime_expr_depth_ = saved_depth;
    session_.instantiation_sites_ = std::move(saved_sites);
    session_.const_param_values_ = std::move(saved_values);
    function_.current_template_ = saved_template;
  }

  /// `out_of_turn`, for a module-level declaration of `owner` in `file`:
  /// nothing of the body being checked is in scope.
  template <typename F>
  auto at_module_level(const module_members &owner, file_id_type file,
                       F &&body) -> void {
    auto module_level = body_context{};
    swap_body_context(module_level);
    const auto saved_no_prelude = file_.file_no_prelude_;
    if (const auto input = input_files_.find(file);
        input != input_files_.end()) {
      file_.file_no_prelude_ = input->second->no_prelude;
    }
    out_of_turn([&] -> void {
      // `in_module_context` returns its body's result, so the body needs one.
      [[maybe_unused]] const auto done =
          in_module_context(owner, file, [&] -> bool {
            push_scope();
            std::forward<F>(body)();
            pop_scope();
            return true;
          });
    });
    file_.file_no_prelude_ = saved_no_prelude;
    swap_body_context(module_level);
  }

  /// `body` run where `decl` was written. The types of a signature name what
  /// is in scope at the declaration (`super.item`, a functor's `DB.conn`),
  /// wherever the caller is. A declaration with no recorded home, such as a
  /// trait's default method, is read where the checker already is.
  template <typename F>
  auto in_declaring_context(const ast::func_decl &decl, F &&body)
      -> decltype(body()) {
    const auto saved_self = function_.self_type_;
    auto saved_assoc = function_.self_assoc_types_;
    read_self_of(decl);
    const auto home = function_owner(decl);
    auto result = home.has_value()
                      ? in_module_context(*home->first, home->second,
                                          std::forward<F>(body))
                      : std::forward<F>(body)();
    function_.self_type_ = saved_self;
    function_.self_assoc_types_ = std::move(saved_assoc);
    return result;
  }

  /// What `self` and `self.item` stand for in the signature of a method of an
  /// `impl` or an `extend`, in the block's own parameters. A method that a
  /// trait declares is not here: its `self` is the caller's to say.
  struct method_self {
    type_id type = k_unknown_type;
    /// The trait the method is of, and the arguments its impl supplies.
    const ast::trait_decl *trait = nullptr;
    std::vector<type_id> trait_args{};
    /// Whether the method is the impl's copy of a default the trait writes,
    /// where the trait's own parameters are names for `trait_args`.
    bool is_default = false;
  };
  std::unordered_map<const ast::func_decl *, method_self> method_selves_;

  static auto default_trait_params(const method_self &self) -> type_scope;

  /// Makes `self` and `self.item` read as they do where `decl` is written.
  auto read_self_of(const ast::func_decl &decl) -> void;

  auto function_owner(const ast::func_decl &fn)
      -> std::optional<std::pair<const module_members *, file_id_type>>;

  auto infer_value_rooted_path(const ast::module_path_expr &path) -> type_id;

  // ==========================================================================
  //  check_comptime_vm.cpp
  // ==========================================================================

  /// The core emitted for compile-time code, and what emitting it needs.
  struct comptime_emission {
    /// Every function, static and `intrinsic def` emitted for compile-time
    /// code, by module: the compile-time cache. Each function is emitted
    /// once (`emit_for_comptime`).
    std::map<std::string, core::module> modules;
    /// The expressions whose run could not be prepared, each a module with
    /// one function. The ownership check reads them, since a mistake it finds
    /// may be the reason (`emitted_program::held_errors`).
    std::vector<core::ptr<core::module>> held_expressions;
    /// The cached function of each declaration.
    std::unordered_map<const ast::func_decl *, core::function *>
        functions;
    /// The names of the `intrinsic def`s in `modules`.
    std::unordered_set<std::string> intrinsics;
    /// Why the emission running now cannot go ahead, if a type it read is
    /// still open. Emitting can check an item early, which can run
    /// compile-time code and emit another function in the middle of this
    /// one, so each emission saves and restores it.
    std::optional<std::string> problem;
    /// How many callee signatures are being read now. A callee's signature
    /// may be generic (a template whose instance the call names), so an
    /// open type read there does not stop the emission.
    int signature_depth = 0;
    /// The facts compile-time code is lowered with, kept up to date with
    /// the type table as it grows (`refresh_comptime_facts`).
    aggregate_shapes shapes;
    aggregate_shapes open_shapes;
    std::unordered_map<type_id, drop_plan> drop_plans;
    type_classes classes;
    fmt_runtime_types fmt_types;
    /// The bound table for compile-time code, rebuilt when an impl is
    /// added (`bound_table_impls` counts the impls it was built from).
    core::bound_table bounds;
    std::size_t bound_table_impls = static_cast<std::size_t>(-1);
    /// The reified statics read so far, settled.
    std::unordered_map<const ast::static_decl *, static_global_def>
        static_globals;
    /// `types_.count()` when the type-wide facts were last computed.
    std::size_t derived_type_count = 0;
    /// Module name -> HIR function name -> declaration. See
    /// `find_lowered_function`.
    std::unordered_map<std::string,
                       std::unordered_map<std::string, const ast::func_decl *>>
        functions_by_name;
    /// The reverse: each indexed declaration's module and HIR name.
    std::unordered_map<const ast::func_decl *,
                       std::pair<std::string, std::string>>
        names_by_decl;
    /// The sizes of the lists `functions_by_name` was built from, so it is
    /// rebuilt when one grows.
    std::array<std::size_t, 5> indexed_sizes{};
  } comptime_;

  /// `id` as the emitter reads it: leaves replaced by their solutions and
  /// refinements erased.
  auto lowering_type(type_id id) -> type_id;

  /// `lowering_type(id)`, recording in `comptime_.problem` why the emission
  /// running now cannot go ahead when the type is still open (an unsolved
  /// leaf, or a type parameter).
  auto comptime_type(type_id id) -> type_id;

  /// The emitter's view of the checker's live tables. With `compile_time`,
  /// types are read as `comptime_type` does and a callee is checked before
  /// its signature is read; otherwise they are read as `lowering_type`
  /// does.
  auto live_source(bool compile_time) -> core::emit_source;

  /// Whether a value of `id` copies, decided now: what
  /// `core::program_facts::is_copy` answers once the classes are computed,
  /// for a type interned after they were.
  /// The parameters `here` are known to copy as well.
  auto copies(type_id id, std::span<const type_id> here) -> bool;

  /// Whether `id` hides that a value of it copies: it is, or holds, a
  /// `some A` that does not promise `copy`.
  auto hides_copy(type_id id) -> bool;

  /// The derived tables an emission reads beside the records.
  struct emit_tables {
    aggregate_shapes &shapes;
    const aggregate_shapes &open_shapes;
    const type_classes &classes;
    const fmt_runtime_types &fmt_types;
  };

  /// `live_source`, over `tables` instead of the compile-time ones.
  auto live_source(bool compile_time, const emit_tables &tables)
      -> core::emit_source;

  /// Makes `decl` ready to emit for compile-time code: checked, with the
  /// open leaves in it defaulted. The error says why it is not ready.
  auto prepare_for_comptime(const ast::func_decl &decl)
      -> std::expected<void, std::string>;

  /// The core of `fn` for compile-time code, from the cache or emitted now
  /// (`comptime_program::emit`).
  auto emit_for_comptime(const comptime_function &fn)
      -> std::expected<core::function *, comptime_emit_failure>;

  /// The core of the compile-time expression `expr`, emitted for one run.
  auto emit_expression_for_comptime(const comptime_expression &expr,
                                    std::string name)
      -> std::expected<core::ptr<core::function>, comptime_emit_failure>;

  /// Keeps the core of `expr`, which could not be prepared to run, for the
  /// ownership check (`comptime_emission::held_expressions`).
  auto hold_expression(const comptime_expression &expr) -> void;

  /// The core of the reified global `name` (`comptime_program::emit_static`).
  auto emit_static_for_comptime(std::string_view name)
      -> std::expected<const core::static_global *, comptime_emit_failure>;

  /// Adds the `intrinsic def` `name` of `module` to the cache, if it is one.
  auto emit_intrinsic_for_comptime(std::string_view module,
                                   std::string_view name) -> void;

  /// Brings the facts in `comptime_` up to date with the type table.
  auto refresh_comptime_facts() -> void;

  /// The facts compile-time code is lowered with.
  auto comptime_facts() -> core::program_facts;

  /// The function lowered code calls as `name` in `module`.
  auto find_lowered_function(std::string_view module, std::string_view name)
      -> std::optional<comptime_function>;

  /// Rebuilds `comptime_.functions_by_name` when the lists it reads have
  /// grown.
  auto refresh_function_index() -> void;

  /// Checks the item holding `decl` now — `decl` itself, or the `impl`/
  /// `extend` block it is a method of — when compile-time code needs it
  /// before file order would reach it. File order then skips the item.
  auto check_item_for_comptime(const ast::func_decl &decl) -> void;

  /// The module-level item that holds a function (itself, or its `impl`,
  /// `extend` or `trait` block), and where the item is written. An impl's
  /// copy of a trait default is its own item, at home in the trait's file.
  struct item_home {
    const ast::node *item = nullptr;
    const module_members *owner = nullptr;
    file_id_type file{0};
  };
  [[nodiscard]] auto home_of(const ast::func_decl &decl) const -> item_home;

  /// Whether `home` was found, in a file that parsed.
  [[nodiscard]] auto can_check_out_of_turn(const item_home &home) const -> bool;

  /// Checks an item now, in its own module and file and in no function's
  /// body.
  auto check_out_of_turn(const item_home &home) -> void;

  /// Gives every literal leaf still open in `root`'s records its default
  /// (`int32`, `float64`), as the end-of-file flush would. Compile-time code
  /// is about to run `root`, so its types must be final now. Leaves of other
  /// functions are left for the flush: something later may still pin them.
  auto default_leaves_of(const ast::node &root) -> void;

  auto settle_for_comptime(const ast::node &root) -> void;

  /// Makes the queued generic instance `instance` now — see
  /// `instance_queue::make_queued_now`.
  auto make_instance_now(const ast::func_decl &instance) -> void;

  /// Every parsed file by id, for checking an item outside its file's turn.
  std::unordered_map<file_id_type, const ast::file *> input_files_;

  /// Owns every `local_use` a `source_context` points at.
  std::deque<local_use> local_use_nodes_;

  /// Items `check_item_for_comptime` has checked (or is checking), which
  /// `check_item` skips in file order.
  std::unordered_set<const ast::node *> items_checked_early_;

  /// The item `check_item_for_comptime` is checking right now.
  const ast::node *checking_item_early_ = nullptr;

  /// Runs a compile-time call to `fn` on `comptime_backend_` — the
  /// evaluator's `vm_call_fn`.
  auto run_comptime_call_on_vm(
      const ast::func_decl &fn, std::span<const comptime::value> args,
      std::span<const std::pair<std::string, comptime::value>> type_args)
      -> comptime::evaluator::vm_call_outcome;

  /// Runs the whole compile-time expression `expr` on `comptime_backend_`
  /// — the evaluator's `vm_eval_fn`.
  auto run_comptime_expr_on_vm(const ast::expr &expr)
      -> comptime::evaluator::vm_call_outcome;

  /// Why compile-time code cannot run yet, or `nullopt` when it can.
  [[nodiscard]] auto comptime_unavailable() const -> std::optional<std::string>;

  /// Turns a failed VM run into the notes saying where it failed.
  auto vm_failure_notes(const comptime_failure &failure)
      -> std::vector<diagnostic>;

  /// The instance of the generic `fn` that `type_args` (its type parameters,
  /// by name) name, if checking has made or queued one; null otherwise.
  auto comptime_instance(
      const ast::func_decl &fn,
      std::span<const std::pair<std::string, comptime::value>> type_args)
      -> const ast::func_decl *;

  /// The checker as `comptime_program`, handed to `comptime_backend_`.
  class vm_program;
  friend class vm_program;
  std::unique_ptr<comptime_program> vm_program_;

  /// Runs compile-time code on the VM, when the session has one.
  comptime_backend *comptime_backend_ = nullptr;

  /// Whether the declarations are all in place and bodies are being checked
  /// (`run_impl`); compile-time code cannot run before then.
  bool bodies_phase_ = false;

  [[nodiscard]] auto visibility_module() const -> const std::string &;

  /// The path of the module whose code is being checked, which `super` steps
  /// up from: the parameterized module's own for an instance of one.
  [[nodiscard]] auto scope_path() const -> const std::string &;

  /// The session's modules, for the passes that validate an import or a path.
  [[nodiscard]] auto graph() const -> module_graph;

  auto validate_module_path(const ast::module_path_expr &path) -> bool;

  auto ident_names_callable_decl(const ast::ident_expr &ident) -> bool;

  auto check_index_in_bounds(const ast::index_expr &index, type_id object,
                             type_id key) -> void;

  // ==========================================================================
  //  check_reasoning.cpp
  // ==========================================================================

  auto try_from_target(const ast::call_expr &call) -> std::optional<type_id>;

  auto infer_refinement_try_from(const ast::call_expr &call)
      -> std::optional<type_id>;

  auto build_try_from_fragment(const ast::call_expr &call,
                               const ast::expr &value, const type_entry &entry,
                               type_id base, type_id refined)
      -> const ast::node *;

  auto recorded_key_type(const ast::index_expr &index) -> type_id;

  /// The method an index on `target` calls: `trait` is the standard trait it
  /// goes through and `key` the index type that trait's impl takes.
  struct index_use {
    const ast::trait_decl *trait = nullptr;
    const method_entry *method = nullptr;
    type_id key = k_unknown_type;
  };

  /// `name`, from the impl of the standard `trait` for `target` that takes
  /// `key`.
  auto index_method(type_id target, std::string_view trait,
                    std::string_view name, type_id key)
      -> std::optional<index_use>;

  /// Reports that no impl of the standard `trait` for `target` takes `key`.
  /// False when there is nothing to say: one of the types is not known, or
  /// `target` has no such impl.
  auto report_index_key(const ast::index_expr &index, type_id target,
                        std::string_view trait, type_id key) -> bool;

  auto dispatch_index(index_slot slot, const ast::index_expr &index,
                      const method_entry &method, type_id target) -> void;

  auto dispatch_index_when_settled(index_slot slot,
                                   const ast::index_expr &index,
                                   const index_use &use, type_id target)
      -> void;

  auto report_unindexed(const ast::index_expr &index, type_id target) -> void;
  std::unordered_set<const ast::index_expr *> unindexed_;

  auto require_index_trait(const ast::index_expr &index, type_id object,
                           type_id key) -> type_id;

  auto require_index_ref_trait(const ast::index_expr &index, type_id object,
                               type_id key) -> type_id;

  auto mutable_index_method(type_id target, type_id key)
      -> std::optional<index_use>;

  auto mutable_index_type(type_id target, const ast::trait_decl &trait,
                          type_id key) -> type_id;

  auto infer_bound_index_mut(const ast::index_expr &index, type_id object,
                             type_id key, source_span span) -> type_id;

  auto record_index_ref_dispatch(const ast::index_expr &index, type_id target,
                                 type_id key) -> void;
  auto record_index_mut_dispatch(const ast::index_expr &index, type_id target,
                                 type_id key) -> void;
  auto require_index_mut_trait(const ast::index_expr &index, type_id object,
                               type_id key) -> type_id;

  auto require_index_set_trait(const ast::index_expr &index, type_id object,
                               type_id key) -> type_id;

  /// The type to infer the key of `object[...]` against: the one the impls or
  /// the bounds of `object` take, when they take one of the shape written.
  auto expected_index_key(const ast::index_expr &index, type_id object)
      -> type_id;

  auto index_fact(const std::vector<type_fact> &facts, std::string_view trait,
                  type_id key) -> const type_fact *;

  auto report_bound_index_key(const ast::index_expr &index, type_id object,
                              type_id key, const type_fact &bound) -> type_id;

  auto infer_bound_index_set(const ast::index_expr &index, type_id object,
                             type_id key) -> type_id;

  auto infer_bound_index(const ast::index_expr &index, type_id object,
                         type_id key, const std::vector<type_fact> &facts)
      -> std::optional<type_id>;

  /// Whether `written` reads as a type and names one, as `int32` and `&T` do.
  auto spells_known_type(const ast::expr &written) -> bool;

  /// The type of the key in the brackets after a value of type `object`.
  /// Reports brackets that hold no key.
  auto infer_key(const ast::index_expr &index, type_id object) -> type_id;

  auto infer_index(const ast::index_expr &index) -> type_id;

  // ==========================================================================
  //  check_expr.cpp
  // ==========================================================================

  auto find_type_decl_by_path(const std::vector<std::string> &path)
      -> std::optional<std::pair<const ast::type_decl *, std::string>>;

  auto find_type_decl_by_name(std::string_view name)
      -> std::optional<std::pair<const ast::type_decl *, std::string>>;

  /// The trait a name or a path means here.
  auto find_trait_decl(const std::vector<std::string> &path)
      -> std::optional<scope_match<trait_decl_ref>>;

  auto resolve_struct_literal_head(const ast::type_decl &decl,
                                   std::string_view owner_module,
                                   const std::vector<ast::type_arg> &type_args,
                                   source_span head_span) -> type_id;

  auto check_struct_literal(const ast::struct_expr &expr, type_id expected)
      -> type_id;

  /// Checks a `crew name(options): body`: binds `name` as the crew handle,
  /// validates the options and tracks what is spawned into it for
  /// `name.errors()`. Returns the body's type.
  auto check_crew(const std::string &name,
                  const std::vector<ast::crew_option> &options,
                  const std::vector<ast::ptr<ast::node>> &body,
                  source_span span) -> type_id;

  /// `c.spawn(task)`: every task in a crew that collects errors must have the
  /// same type, so `c.errors()` has one element type.
  auto record_crew_spawn(const ast::expr &crew, type_id task, source_span span)
      -> void;

  /// `c.errors()`: the `list[E]` of errors the crew's tasks finished with.
  auto infer_crew_errors(const ast::call_expr &call, const ast::expr &crew,
                         source_span span) -> type_id;

  /// Reports a lambda with a block body that promises a value and can end
  /// without one.
  auto require_lambda_value(const ast::lambda_expr &lambda, type_id promised,
                            type_id tail) -> void;

  auto check_body_nodes(const std::vector<ast::ptr<ast::node>> &items,
                        type_id expected_tail) -> type_id;

  static auto capture_allow_set(const ast::lambda_expr &lambda)
      -> std::optional<std::unordered_map<std::string, ast::capture_mode>>;

  auto is_module_level_value(std::string_view name) -> bool;

  auto warn_unused_captures(const ast::lambda_expr &lambda,
                            const capture_barrier &barrier) -> void;

  auto check_capture_list(const ast::lambda_expr &lambda)
      -> std::unordered_set<std::string>;

  auto infer_lambda(const ast::lambda_expr &lambda, type_id expected)
      -> type_id;

  auto check_if_branch_header(const ast::if_branch &branch) -> void;

  /// `current_from_branch` is false while `current` is only the expected
  /// type, before any branch has produced a value.
  auto join_branch_type(type_id current, type_id found, source_span span,
                        std::string_view construct,
                        bool current_from_branch = true) -> type_id;
  /// The type of a part of a literal whose place asks for `wanted`. A part
  /// that does not return has the type asked for.
  [[nodiscard]] auto part_type(type_id found, type_id wanted) -> type_id;
  /// Whether a branch typed `found` produced a value for the join, rather
  /// than jumping away or failing to type.
  [[nodiscard]] auto branch_produces_value(type_id found) const -> bool;

  auto check_if_branches(const std::vector<ast::if_branch> &branches,
                         const ast::ptr_vec<ast::node> &else_body,
                         source_span span, type_id expected) -> type_id;

  auto infer_if_expr(const ast::if_expr &expr, type_id expected) -> type_id;

  auto resolve_loop_iterable(const ast::expr &iterable_expr,
                             const ast::node &site) -> type_id;

  /// Records how the loop at `site` reads its iterable, if it calls anything
  /// to do so.
  [[nodiscard]] auto is_borrowed_option(type_id type) -> bool;

  auto reject_shared_generator(const ast::expr &iterable_expr, type_id iterable)
      -> bool;
  auto report_run_through_borrow(const ast::expr &iterable_expr,
                                 type_id iterable, std::string_view what)
      -> void;

  auto record_loop_route(const ast::node &site, iterator_loop_dispatch route)
      -> void;

  /// Solves `used`, the variable a loop's element had while its iterable was
  /// open, and reports a loop that used it as another type.
  auto settle_loop_element(const ast::expr &iterable_expr, type_id used,
                           type_id element) -> void;

  /// `element`, or an error when `iterable` is known and has none.
  auto require_iterable(const ast::expr &iterable_expr, type_id iterable,
                        type_id element) -> type_id;

  auto defer_loop_route(const ast::expr &iterable_expr, const ast::node &site,
                        type_id iterable) -> void;

  /// The element type of a loop over a value of the type parameter
  /// `param`, read off its `std.iter` bound: `E` for `iterator[E]` or
  /// `into_iterator[E]` (chapter 19). None without such a bound.
  auto bound_loop_element(type_id param) -> std::optional<type_id>;

  /// Routes a template's loop over a value of the type parameter `param`
  /// bounded by `std.iter.iterator[E]` through the bound's `next`, so the
  /// template has a call to make. A loop through `into_iterator[E]` calls
  /// `into_iter` through it, and `next` through the bound the trait puts on
  /// its `iter`.
  auto bound_loop_route(type_id param, type_id element,
                        iterator_loop_dispatch &out) -> void;

  auto resolve_loop_route(const ast::expr &iterable_expr, type_id iterable,
                          const ast::node *site, iterator_loop_dispatch &out,
                          type_id wanted = k_unknown_type) -> type_id;

  auto infer_for_expr(const ast::for_expr &expr) -> type_id;

  auto maybe_wire_try_conversion(const ast::try_expr &expr, type_id operand_err,
                                 type_id fn_err, type_id fn_return_type)
      -> void;

  auto require_copied_try(const ast::try_expr &expr, type_id wrapper) -> void;
  auto infer_try(const ast::try_expr &expr) -> type_id;
  /// Holds the failure that `expr` returns against what its body returns, now
  /// or when that is known.
  auto check_try_exit(const ast::try_expr &expr, type_id operand) -> void;
  /// `check_try_exit` where the body returns `return_type`.
  auto check_try_against(const ast::try_expr &expr, type_id operand,
                         type_id return_type, std::string_view owner) -> void;
  /// Checks the `?`s of a body that waited for `result`, what it returns.
  auto settle_try_exits(try_exits &exits, type_id result) -> void;

  /// Types `operand or else fallback` (see `ast::or_else_expr`).
  auto infer_or_else(const ast::or_else_expr &expr, type_id expected)
      -> type_id;

  auto infer_await(const ast::await_expr &expr) -> type_id;
  auto awaited_type(type_id operand, source_span span) -> type_id;
  [[nodiscard]] auto task_of_declared_result(type_id declared) -> type_id;
  [[nodiscard]] auto context_of_on_target(const ast::on_expr &expr) -> type_id;

  auto infer_yield(const ast::yield_expr &expr) -> type_id;

  /// With `from_bound`, only an `iter` that every module sees alike is used
  /// (`serves_bounds`), since a bound has to mean the same in all of them. A
  /// function of the program is not one.
  auto try_resolve_iter_borrow(type_id operand, bool is_mut,
                               const ast::node *site, bool from_bound = false)
      -> std::optional<iterator_loop_dispatch>;

  /// The loop over a borrowed `referent` through its `iter`, which copies out
  /// the elements that `iter` only lends.
  auto lent_loop(type_id referent, const ast::node *site, bool from_bound)
      -> std::optional<iterator_loop_dispatch>;

  auto loop_method(type_id type, std::string_view trait_name,
                   std::string_view name, type_id wanted,
                   bool from_bound = false) -> const method_entry *;

  /// A loop finds `iter`, `into_iter` and `next` by name, so a method that no
  /// trait gives has to be one that the code may call.
  [[nodiscard]] auto loop_may_call(const method_entry &method) const -> bool;

  /// Whether `method` of `type` counts when a bound asks for it: a trait gives
  /// it, or it is declared beside the type and can be called wherever the type
  /// can be named. The answer is the same in every module.
  [[nodiscard]] auto serves_bounds(const method_entry &method,
                                   type_id type) const -> bool;

  /// Reports that what a loop over `iterable` would call is private, and
  /// returns whether it is. Asked once nothing else makes the loop possible.
  auto report_private_loop_method(const ast::expr &iterable_expr,
                                  type_id iterable) -> bool;

  /// The loop over what `method`, called on a `stripped`, returns: its
  /// iterator type's `next`, and the call that makes it.
  auto iterator_from_method(const method_entry &method, type_id stripped,
                            const ast::node *site, bool from_bound)
      -> std::optional<iterator_loop_dispatch>;

  auto gives_away_elements(type_id iterable) -> bool;

  auto is_own_iterator(type_id type, type_id wanted = k_unknown_type) -> bool;

  /// Whether `type` is a reference with a `&` in any of its layers, so that
  /// the value it leads to cannot be changed through it.
  auto lends_shared(type_id type) -> bool;

  auto try_resolve_into_iterator(type_id iterable, const ast::node *site,
                                 type_id wanted = k_unknown_type,
                                 bool from_bound = false)
      -> std::optional<iterator_loop_dispatch>;

  auto try_resolve_iterator(type_id iterable, const ast::node *site = nullptr,
                            type_id wanted = k_unknown_type,
                            bool from_bound = false)
      -> std::optional<iterator_loop_dispatch>;

  // ========================================================================
  //  check_loop_names.cpp
  // ========================================================================

  /// What a loop is over: a value, a written `&e` or `&mut e`, or a reference
  /// that the loop was given.
  enum class loop_over : uint8_t { value, lent, lent_mut, ref, ref_mut };

  /// What the loop `over` a `type` does first.
  struct loop_way {
    /// The function or method it calls. Null for a built-in collection, whose
    /// elements the loop counts through.
    const ast::func_decl *first = nullptr;
    /// The `next` of the iterator that `first` gives, when it gives one.
    const ast::func_decl *next = nullptr;
    std::string module_name{}; ///< Of `first`.
  };

  /// The way that a loop takes, or nothing if there is no such loop. With
  /// `everywhere` it is the way that it takes in every module. Where the type
  /// has a parameter, a way that is there for some of its instances counts.
  auto loop_way_of(type_id type, loop_over over, bool everywhere)
      -> std::optional<loop_way>;

  /// The types to ask about when `name` is declared for `target`: the target,
  /// and its instances that another block gives a way to be looped over.
  auto loop_targets(type_id target) -> std::vector<type_id>;

  /// Reports `decl`, declared for `target`, when it is the way that a loop
  /// takes in some modules while the loop takes another way in the others.
  auto check_loop_name(const ast::func_decl &decl, type_id target) -> void;

  /// The same for a function `iter` or `iter_mut` that is not a method.
  auto check_loop_function(const ast::func_decl &decl) -> void;

  auto element_type_of(type_id iterable, source_span span) -> type_id;

  auto record_expr_type(const ast::node &node, type_id type) -> type_id;

  auto infer_expr(const ast::expr &expr, type_id expected) -> type_id;

  auto note_static_for_loop_read(const ast::expr &expr) -> void;

  [[nodiscard]] static auto static_for_read_root(const ast::expr &expr)
      -> const std::string *;

  auto infer_expr_impl(const ast::expr &expr, type_id expected) -> type_id;

  auto finish_interp_segment(const ast::interp_segment &seg, type_id value_type,
                             const ast::expr *value_key = nullptr) -> void;

  /// Names the `std.fmt` helper `dispatch` renders its segment with, and the
  /// arguments it takes (`interp_dispatch::helper`). Leaves it unnamed when
  /// `std.fmt` is not compiled, or when no helper renders `value_type` (a
  /// type parameter in a template).
  auto name_interp_helper(interp_dispatch &dispatch) -> void;

  /// An interpolation segment whose value type was still an open call-result
  /// leaf (spec/todo.md item 19: an implicit-/explicit-generic call with an
  /// omitted return type, used directly inside a `"{...}"` segment) when
  /// `check_interpolated_string` first walked it. `demand` only flushes the
  /// integer-literal queue, not `pending_open_results_`, so such a leaf comes
  /// back unresolved; it is only pinned once `finish_open_results` runs.
  struct pending_interp_segment {
    const ast::interp_segment *seg = nullptr;
    type_id leaf = k_unknown_type;
    /// The probed function whose body has the segment, if any.
    const ast::func_decl *probe = nullptr;
    /// The held check that body is in (`held_check`), if any.
    uint32_t held = 0;
    /// Where the segment is written, restored to finish it.
    source_context file{};
    const module_members *module = nullptr;
    const ast::func_decl *current_template = nullptr;
    scoped_type_facts scoped_facts{};
    std::vector<std::pair<type_id, type_domain>> scoped_domains{};
    std::vector<instantiation_frame> sites{};
  };

  std::vector<pending_interp_segment> pending_interp_segments_;

  auto finish_pending_interp_segments() -> void;

  auto reject_interpolated_reference(const ast::expr &value, type_id ref_type)
      -> void;

  auto check_interpolated_string(const ast::interpolated_string_expr &node)
      -> type_id;

  auto fill_count_of(const ast::array_expr &array) -> std::optional<uint64_t>;

  auto instantiate_from_array_for(const ast::array_expr &array, type_id target,
                                  uint64_t length) -> void;
  /// In a template, records the arguments of a list literal's call to its
  /// target's `from_array` template (`template_args`: the target's block
  /// arguments, then the length).
  auto record_template_from_array(const ast::array_expr &array,
                                  type_id target, uint64_t length) -> void;

  auto from_array_method(type_id target) -> const method_entry *;

  auto resolve_array_literal_conversion(const ast::array_expr &array,
                                        type_id &target)
      -> std::optional<type_id>;

  auto fill_target_holes(const ast::array_expr &array,
                         const method_entry &method, param_subst &bindings,
                         type_id &target) -> void;

  auto try_wire_from_array(const ast::array_expr &array, type_id expected,
                           type_id &target) -> std::optional<type_id>;

  auto resolve_list_type(type_id element) -> type_id;

  auto resolve_range_type(type_id element, const ast::binary_expr &written)
      -> type_id;

  /// Whether `entry` is one of the three range types of `std.traits`, and not
  /// a type of the program that has the name of one.
  [[nodiscard]] auto is_range_entry(const type_entry &entry) const -> bool;

  auto range_element_type(type_id type) -> std::optional<type_id>;

  auto is_range_type(type_id type) -> bool;

  auto resolve_comprehension_dispatch(const ast::for_expr &expr,
                                      type_id list_type) -> void;

  /// `resolve_new_push_dispatch` into `table[&site]` — now, or, for a list
  /// whose element is still a leaf (`for x in 0..5 => x * x` before anything
  /// has said what `x` is), once it settles: the instances are named after
  /// the element, and `list::new$list___` is a function nothing compiles.
  template <typename Site>
  auto record_new_push_dispatch(
      const Site &site, type_id list_type,
      std::unordered_map<const Site *, comprehension_dispatch> &table) -> void {
    if (!mentions_type_var(list_type)) {
      if (const auto dispatch = resolve_new_push_dispatch(site, list_type)) {
        table[&site] = *dispatch;
      }
      if (mentions_template_param(list_type)) {
        defer_to_instances(
            site,
            [this, &site, &table, list_type](instance_subst &subst) -> auto {
              const auto &clone = *clone_of(subst, &site);
              if (const auto dispatch = resolve_new_push_dispatch(
                      clone, substitute_type(list_type, subst))) {
                table[&clone] = *dispatch;
              }
            });
      }
      return;
    }
    defer_method_call("`new`/`push` for this list", list_type,
                      std::vector<type_id>{},
                      [this, &site, &table](type_id settled) -> void {
                        record_new_push_dispatch(site, settled, table);
                      });
  }

  auto resolve_new_push_dispatch(const ast::node &site, type_id list_type)
      -> std::optional<comprehension_dispatch>;

  /// Notes that `name`, just bound, was given `initializer` with no type
  /// written, for the help of `explain_untyped_literal`.
  auto note_untyped_literal(std::string_view name, const ast::expr *initializer,
                            bool annotated) -> void;

  /// Adds to `diag`, about `value` being a `found` where an `expected` is
  /// needed, that an array literal bound to a name is a `list` unless its
  /// type is written, when that is the difference. Answers whether it is.
  auto explain_untyped_literal(diagnostic &diag, const ast::node *value,
                               type_id expected, type_id found) -> bool;

  /// Whether an array literal is written in `expr`, outside any lambda.
  [[nodiscard]] static auto holds_array_literal(const ast::node &written)
      -> bool;

  /// `expr` without the parentheses around it.
  [[nodiscard]] static auto ungrouped(const ast::expr &expr)
      -> const ast::expr *;

  /// Types an array literal whose place has a type nothing has said yet, such
  /// as the argument for the unannotated `x` of `def id(x): x`. The literal
  /// waits for `place`, and is a `list` if nothing in its statement says.
  auto infer_open_array(const ast::array_expr &array, type_id place) -> type_id;

  /// The types such literals wait for.
  std::vector<type_id> open_array_places_;
  /// The type of the first element of each of those literals, by its place.
  std::unordered_map<type_id, std::vector<type_id>> open_array_elements_;

  /// Makes a `list` of each array literal in a value of `type` that still
  /// waits: a name bound without a type is what is written, whatever follows.
  auto settle_array_literals(type_id type) -> type_id;

  /// The same for each literal of a statement that has ended, so that a later
  /// one never decides what it makes. `outer` are the places that were open
  /// before the statement.
  auto settle_statement_literals(const std::vector<type_id> &outer) -> void;

  /// Makes a `list` of the literal that waits for `place`, unless each call of
  /// the function or lambda around it says what `place` is.
  auto default_array_literal(type_id place) -> void;

  /// Where the type of a value comes from, in the order values that must have
  /// one type are checked in.
  enum class type_source : uint8_t {
    itself, ///< What is written says it.
    both,   ///< Part of it is an array literal.
    place,  ///< It is an array literal, whose place says what it makes.
  };
  /// `value` is an expression, or a statement that ends a block.
  [[nodiscard]] static auto typed_by(const ast::node &value) -> type_source;

  /// The type of `value`, an expression or a statement that ends a block, with
  /// a new open type for each array literal in it that waits for another value
  /// to say what it makes. Unknown when there is no such literal.
  auto open_literal_type(const ast::node &value) -> type_id;

  /// `T` of an `option[T]` or a `result[T, E]`, and unknown for another type.
  [[nodiscard]] auto payload_of(type_id wrapper) const -> type_id;

  /// Makes a `list` of each array literal that waits in `type` where `said`, the
  /// type of the value beside it, has one that no literal but a `list` takes.
  auto tell_open_literals(type_id type, type_id said) -> void;

  /// Whether `array` can wait for its place to say what it makes.
  auto waits_for_type(const ast::array_expr &array) -> bool;

  /// What `check_alike` tells each part it is expected to be.
  enum class part_hint : uint8_t {
    all,      ///< What the parts before it are.
    literals, ///< That only where it says what an array literal makes.
  };
  /// Checks the parts of a group that must have one type: the operands of a
  /// comparison, the branches of an `if` or `match`, the elements of an array
  /// literal. A part that holds an array literal is checked after the parts
  /// that have a type of their own, and against that type, so the order they
  /// are written in does not matter. `check` types one part, given its number
  /// and the type expected of it. Answers the type of each part, for the
  /// caller to compare in the order written.
  auto check_alike(const std::vector<const ast::node *> &values,
                   type_id expected, part_hint hint,
                   const std::function<type_id(size_t, type_id)> &check)
      -> std::vector<type_id>;

  /// Whether an array literal that can be the value of `expr`, or a part of
  /// it, is of another collection than a `list` when `expr` is expected to be
  /// a `wanted`. False as well when `wanted` does not fit what is written, so
  /// that the mismatch is reported where the types meet.
  auto literal_takes_type(const ast::node &expr, type_id wanted) -> bool;

  /// Whether `type` is, or mentions, a collection other than `list` that an
  /// array literal can make.
  auto names_literal_type(type_id type) -> bool;

  /// `names_literal_type` for `type` itself.
  auto is_literal_type(type_id type) -> bool;

  auto wire_default_list(const ast::array_expr &array, type_id element,
                         std::optional<uint64_t> count) -> type_id;

  auto check_fill_count(const ast::expr &count) -> void;

  auto defer_open_literal(const ast::array_expr &array, type_id element,
                          std::optional<uint64_t> count) -> bool;

  auto infer_array(const ast::array_expr &array, type_id expected) -> type_id;

  // ==========================================================================
  //  check_patterns.cpp
  // ==========================================================================

  auto
  check_loop_head_patterns(const std::vector<const ast::pattern *> &patterns,
                           type_id raw_element, irrefutable_position position)
      -> void;

  auto loop_element_parts(source_span vars_span, std::size_t count,
                          type_id element) -> std::vector<type_id>;

  auto check_pattern(const ast::pattern &pattern, type_id raw_subject) -> void;
  /// Checks `pattern` and marks it in `wrong_patterns_` if anything in it was
  /// reported.
  auto check_pattern_node(const ast::pattern &pattern, type_id raw_subject)
      -> void;
  auto check_pattern_form(const ast::pattern &pattern, type_id raw_subject)
      -> void;

  /// The patterns something was reported about. What one covers is not
  /// checked: that would report its mistake again.
  std::unordered_set<const ast::node *> wrong_patterns_;
  /// Whether `pattern` or a part of it is in `wrong_patterns_`.
  [[nodiscard]] auto is_wrong_pattern(const ast::pattern &pattern) const
      -> bool;

  /// The parts of a tuple, variant or array pattern; null for any other.
  [[nodiscard]] static auto positional_parts(const ast::pattern &pattern)
      -> const std::vector<ast::ptr<ast::pattern>> *;
  /// The type each part of a tuple, variant, array or struct pattern is
  /// matched against, for a value of type `subject`. A value whose type
  /// cannot be taken apart that way is reported at the pattern, and its
  /// parts have the error type.
  auto pattern_parts(const ast::pattern &pattern, type_id subject)
      -> std::vector<type_id>;
  auto variant_pattern_parts(const ast::constructor_pattern &pattern,
                             type_id subject) -> std::vector<type_id>;
  auto struct_pattern_parts(const ast::struct_pattern &pattern, type_id subject)
      -> std::vector<type_id>;
  /// `pattern_parts`, or, for a value whose type nothing has said yet, an
  /// open type per part and the same check once something has.
  auto parts_of_subject(const ast::pattern &pattern, type_id subject)
      -> std::vector<type_id>;
  /// An open type for each of `spans`. Once the kind of type `subject` is
  /// becomes known, `split` gives their types.
  auto defer_parts(std::string_view what, type_id subject,
                   std::vector<source_span> spans,
                   std::function<std::vector<type_id>(type_id)> split)
      -> std::vector<type_id>;
  /// Gives `leaf`, the open type of a pattern's part at `span`, the type
  /// `part` its value has, or reports that it was used as another.
  auto settle_part(source_span span, type_id leaf, type_id part) -> void;
  /// Whether `type` has a part nothing has said the type of, other than a
  /// number literal's.
  auto mentions_open_value(type_id type) -> bool;
  /// Runs `check`, on what a pattern covers, once `subject` has settled.
  auto defer_coverage(std::string_view what, type_id subject,
                      std::function<void(type_id)> check) -> void;

  /// The names one alternative of a `|` pattern binds.
  struct alternative_names {
    struct name {
      type_id type = k_unknown_type;
      bool is_mut = false;
      source_span span{};
    };
    source_span span{};
    std::map<std::string, name> names;
  };
  auto names_of_alternative(const ast::pattern &alternative)
      -> alternative_names;
  auto check_alternative_names(const alternative_names &first,
                               const alternative_names &other) -> bool;

  /// Reports a name that two of `patterns`, matched together, both bind.
  /// `where` names the place, like "one pattern".
  auto report_repeated_names(std::span<const ast::pattern *const> patterns,
                             std::string_view where) -> void;
  template <typename Params>
  auto report_repeated_params(const Params &params) -> void {
    auto patterns = std::vector<const ast::pattern *>{};
    for (const auto &param : params) {
      const ast::node *node = param.pattern.get();
      patterns.push_back(node != nullptr && ast::is_pattern_kind(node->kind)
                             ? static_cast<const ast::pattern *>(node)
                             : nullptr);
    }
    report_repeated_names(patterns, "one parameter list");
  }
  /// How many patterns enclose the one being checked.
  int pattern_nesting_ = 0;

  /// How to write a pattern for a value of `type`, for the help of a pattern
  /// that does not fit it.
  auto pattern_advice(type_id type) -> std::string;
  /// Reports `pattern`, which matches only `matches`, on a `subject` that is
  /// something else; `lacks` says so of the type.
  auto report_wrong_shape(source_span span, std::string_view pattern,
                          std::string_view matches, type_id subject,
                          std::string_view lacks) -> void;
  /// Whether a literal of `kind` can be a value of `subject`, reporting one
  /// that cannot.
  auto check_literal_kind(token_kind kind, std::string_view spelling,
                          source_span span, type_id subject) -> bool;
  auto check_range_pattern(const ast::range_pattern &range, type_id subject)
      -> void;
  /// Checks a binding pattern against `subject` (`raw_subject` before any
  /// reference was stripped from it). The bindings take `origin` unless the
  /// value is reached through a reference.
  [[nodiscard]] auto reaches_through_shared(const ast::pattern &pattern,
                                            type_id raw_subject) const -> bool;
  auto check_ref_pattern(const ast::ref_pattern &pattern, type_id raw_subject)
      -> void;
  /// Reports a parameter written as a pattern, not a plain name, whose type
  /// nothing gives. A lambda's parameter can also get its type from a use.
  auto report_untyped_pattern_parameter(const ast::pattern &pattern,
                                        bool of_lambda) -> void;
  auto check_owning_pattern(const ast::pattern &pattern, type_id raw_subject,
                            type_id subject, binding_origin origin) -> void;
  /// `check_owning_pattern` for a pattern at `position`, which must match
  /// every value of `subject`; one that does not is reported.
  auto check_irrefutable_pattern(const ast::pattern &pattern,
                                 type_id raw_subject, type_id subject,
                                 binding_origin origin,
                                 irrefutable_position position) -> void;
  auto require_irrefutable(const ast::pattern &pattern, type_id subject,
                           irrefutable_position position) -> void;
  /// How a name `pattern` binds is held: `mut`, `let`, or a pattern
  /// binding. Records a `let` one under `key`.
  auto pattern_binding_origin(bool is_mut, const void *key, type_id type)
      -> binding_origin;

  auto coverage_split_of(type_id id) -> coverage_split;

  /// A value of `columns` that no row of `rows` matches, spelled one
  /// pattern per column, or none when the rows cover every value. Each call
  /// spends one unit of `search`'s budget.
  auto uncovered_values(const std::vector<coverage_row> &rows,
                        const std::vector<type_id> &columns,
                        coverage_search &search)
      -> std::optional<std::vector<std::string>>;

  auto check_match_exhaustiveness(type_id subject, source_span span,
                                  const std::vector<ast::match_arm> &arms)
      -> void;

  auto check_match(const ast::expr *subject,
                   const std::vector<ast::match_arm> &arms, type_id expected,
                   source_span span) -> type_id;

  // ==========================================================================
  //  check_stmt.cpp
  // ==========================================================================

  auto binding_origin_description(binding_origin origin) -> std::string_view;

  auto check_user_index_assignment(const ast::expr &target, bool compound)
      -> std::optional<type_id>;

  /// Whether a write to `target` passes through a reference or raw pointer
  /// held in one of its parts, so that it changes what that points at.
  auto writes_through_a_part(const ast::expr &target) -> bool;

  auto check_assignment(const ast::assign_stmt &stmt) -> void;

  /// Checks `stmt` again once what its target waits for is known. `parts`
  /// are the parts of the target checked so far.
  auto assign_when_known(const ast::assign_stmt &stmt, const open_wait &wait,
                         std::vector<const ast::expr *> parts) -> void;

  /// Notes for the probe that `target op= value`, whose target is a leaf and
  /// whose check was just deferred, implies the operator's trait.
  auto note_probe_compound(const ast::assign_stmt &stmt, type_id target)
      -> void;


  auto check_body_node(const ast::node &node, type_id expected_tail) -> type_id;

  // ==========================================================================
  //  check_decls.cpp
  // ==========================================================================

  auto check_intrinsic_decl(const ast::func_decl &decl, bool at_module_scope)
      -> void;

  static auto
  block_provides_function_value(const std::vector<ast::ptr<ast::node>> &stmts)
      -> bool;

  /// Whether `node` is a `while true:` that no `break` leaves.
  [[nodiscard]] auto never_ends(const ast::node &node) const -> bool;

  /// The loops whose body, once checked, holds a `break` of their own.
  std::unordered_set<const ast::node *> broken_loops_;

  /// Each `async def` reported for calling itself without a return type.
  std::unordered_set<const ast::func_decl *> cyclic_tasks_;

  /// Each `yield` written as a statement. One anywhere else is used for a
  /// value it does not have (`infer_yield`).
  std::unordered_set<const ast::node *> statement_yields_;

  /// Reports an `else` block of a `let` that can end without leaving. `tail`
  /// is what `check_body_nodes` gave for it.
  auto require_leaving(const std::vector<ast::ptr<ast::node>> &body,
                       type_id tail) -> void;

  static auto node_provides_function_value(const ast::node &node) -> bool;

  /// Whether control can reach the end of a body that has to give a value.
  /// `tail` is what `check_body_nodes` gave for it.
  [[nodiscard]] auto
  can_end_without_value(const std::vector<ast::ptr<ast::node>> &stmts,
                        type_id tail) const -> bool;

  /// Reports a body with no declared result in which some `return` gives a
  /// value and another path ends without one.
  auto require_inferred_value(const std::string &owner,
                              const std::vector<ast::ptr<ast::node>> &stmts,
                              source_span span, type_id tail) -> void;

  /// Reports that `owner`, "function `f`" or "this lambda", promises a value
  /// and can end without one at `end`.
  auto report_missing_value(const std::string &owner, source_span end,
                            type_id promised, const ast::type_expr *annotation)
      -> void;

  auto check_function(const ast::func_decl &decl, bool at_module_scope) -> void;

  /// Diagnostics held while probing a function with unannotated parameters.
  struct param_probe {
    const ast::func_decl *decl = nullptr;
    std::vector<diagnostic> diags;
    source_context file{};
  };

  /// A check of a body whose verdict is not known yet: the probe of a
  /// function with unannotated parameters, or its check as a template. The
  /// body's diagnostics and the work it defers belong to it, and are dropped
  /// with it.
  struct held_check {
    /// Zero for code no such check holds.
    uint32_t id = 0;
    std::vector<diagnostic> *diags = nullptr;
    /// The function, while it is being probed.
    const ast::func_decl *probing = nullptr;
  };

  /// The held check that the code being checked is part of. Deferred work
  /// carries the id of its own and runs in that one: the body whose check
  /// happens to need the work done has no part in it.
  held_check held_{};
  /// The ones in progress, innermost last.
  std::vector<held_check> held_checks_;
  uint32_t last_held_id_ = 0;

  /// Runs `body` as a held check with its diagnostics in `diags`.
  template <typename F>
  auto with_held_check(std::vector<diagnostic> &diags,
                       const ast::func_decl *probing, F &&body) -> uint32_t {
    const auto id = ++last_held_id_;
    const auto outer = std::exchange(
        held_, held_check{.id = id, .diags = &diags, .probing = probing});
    held_checks_.push_back(held_);
    std::forward<F>(body)();
    held_checks_.pop_back();
    held_ = outer;
    return id;
  }

  /// Stands in the held check `id` for a scope, to run work deferred there.
  class held_scope {
  public:
    held_scope(checker &owner, uint32_t id)
        : held_(owner.held_), outer_(std::exchange(held_, owner.held_check_of(id))) {}
    ~held_scope() { held_ = outer_; }
    held_scope(const held_scope &) = delete;
    auto operator=(const held_scope &) -> held_scope & = delete;

  private:
    held_check &held_;
    held_check outer_;
  };

  /// The held check `id`, if it is still in progress. One that is over has a
  /// verdict, and what is left of its work stands on its own.
  [[nodiscard]] auto held_check_of(uint32_t id) const -> held_check {
    const auto found = std::ranges::find(held_checks_, id, &held_check::id);
    return found != held_checks_.end() ? *found : held_check{};
  }

  std::vector<param_probe> param_probes_;

  auto finish_param_probes() -> void;

  auto join_hidden_type(type_id found, source_span span) -> void;

  auto answers_missing(const ast::func_decl &decl,
                       const type_entry &existential, type_id underlying)
      -> bool;

  auto record_hidden_type(const ast::func_decl &decl, type_id existential,
                          type_id underlying) -> void;

  auto check_function_impl(const ast::func_decl &decl, bool at_module_scope)
      -> void;

  auto check_type_decl(const ast::type_decl &decl) -> void;

  // ==========================================================================
  //  check_reasoning.cpp
  // ==========================================================================

  auto display_fact(const type_fact &fact) -> std::string;

  // ==========================================================================
  //  check_bounds.cpp
  // ==========================================================================

  /// The trait method a call through a bound on the type parameter
  /// `receiver` names: `x.cmp(y)` with `x: T`, or `T.zero()` when there is
  /// no `receiver_node`. With `prefix`, only that trait's bounds count. Empty
  /// when no bound or more than one provides it, which is reported here, with
  /// the arguments typed loosely.
  auto find_bound_callee(const ast::call_expr &call,
                         const ast::field_expr &field, type_id receiver,
                         const ast::expr *receiver_node,
                         const trait_prefix *prefix = nullptr)
      -> std::optional<call_callee>;

  auto
  solve_values_from_argument_types(const ast::call_expr &call,
                                   const std::vector<fn_param_info> &params,
                                   value_bindings &solved) -> void;

  auto report_unbound_method(const ast::field_expr &field,
                             type_id receiver,
                             const std::string &receiver_name,
                             const std::vector<type_fact> &facts,
                             bool static_call = false) -> void;

  auto facts_note(const std::string &subject_name,
                  const std::vector<type_fact> &facts) -> std::string;

  auto require_bound_operator(source_span span, type_id subject,
                              std::string_view trait_name,
                              std::string_view op_name)
      -> std::optional<type_fact>;

  /// A note for a use that needs a standard trait (`show`) where the type
  /// has only a module's own trait of that name: names the trait it has and
  /// says that `use` ("interpolation", "`+`") needs the standard one.
  auto same_name_trait_note(const ast::trait_decl &trait, std::string_view use)
      -> std::string;

  /// The defaults being read, by the projection each stands for: one that is
  /// written in terms of itself has no type.
  std::vector<std::tuple<const ast::trait_decl *, type_id, std::string>>
      defaults_in_progress_;

  auto bound_assoc_type(const type_fact &fact, type_id subject,
                        std::string_view name) -> type_id;

  auto check_bound_arithmetic(const ast::binary_expr &binary, type_id lhs,
                              type_id rhs) -> type_id;

  auto record_bound_operator(const ast::binary_expr &binary, type_id subject,
                             const type_fact &fact,
                             std::string_view method_name) -> void;
  auto bound_method_call(type_id subject, const type_fact &fact,
                         std::string_view method_name,
                         const ast::expr *receiver)
      -> std::optional<resolved_callee>;

  // ==========================================================================
  //  check_methods.cpp
  // ==========================================================================

  auto trait_declares_method(const ast::trait_decl &trait,
                             std::string_view name) -> bool;

  // ==========================================================================
  //  check_type_resolution.cpp
  // ==========================================================================

  auto existential_bound_names(const type_entry &entry) -> std::string;

  // ==========================================================================
  //  check_decls.cpp
  // ==========================================================================

  /// Reports an `impl` or `extend` whose target, `written`, is a reference.
  /// A method belongs to the type a reference points to, and a `&T` meets
  /// the traits `T` does, so there is nothing a block of its own could add.
  auto report_reference_target(const ast::type_expr *written, type_id target)
      -> void;

  auto check_impl_decl(const ast::impl_decl &decl) -> void;

  auto report_impl_header(const ast::impl_decl &decl,
                          const ast::trait_decl *trait, type_id named) -> void;

  auto check_extend_decl(const ast::extend_decl &decl) -> void;

  static auto passing_mode(const ast::type_expr *type) -> std::string_view;

  /// Reports a method that takes another number of types in brackets than its
  /// trait declares.
  auto report_impl_type_params(const ast::func_decl &fn,
                               const ast::func_decl &declared,
                               std::string_view trait_name) -> void;

  /// Reports the first bound `fn`, a method of an impl of `trait`, puts on a type that
  /// the bounds of `declared`, the trait's method, do not promise.
  auto check_impl_method_bounds(const ast::func_decl &fn,
                                const ast::func_decl &declared,
                                const ast::trait_decl &trait,
                                const std::vector<type_id> &trait_args) -> void;

  auto check_impl_signatures(const ast::impl_decl &impl,
                             const ast::trait_decl &trait,
                             const module_members *trait_owner,
                             std::string_view trait_name) -> void;

  auto check_impl_members(const ast::impl_decl &impl,
                          const ast::trait_decl &trait,
                          std::string_view trait_name, const type_entry &target)
      -> void;

  auto check_trait_decl(const ast::trait_decl &decl) -> void;
  /// Reports a trait's method that is written to return `some`. Each impl
  /// would hide another type, which a call through a bound cannot name.
  auto refuse_some_result(const ast::trait_decl &trait,
                          const ast::func_decl &method,
                          const ast::node &some) -> void;
  /// Records `method`'s signature in the trait's own terms
  /// (`trait_method_signatures_`), unless a parameter or the result does not
  /// settle there: an associated type (`self.item`) reads as unknown with
  /// the trait's associated types out of scope, and leaves no entry. Runs
  /// inside `check_trait_decl`, with `self` and the trait's parameters in
  /// scope.
  auto record_trait_method_signature(const ast::trait_decl &trait,
                                     const ast::func_decl &method) -> void;
  /// `record_trait_method_signature` for a call through a bound reached
  /// before the trait's own module is checked: sets up the scope
  /// `check_trait_decl` would (the trait's module and file, `self`, the
  /// trait's parameters) around it.
  auto record_trait_method_signature_early(const ast::trait_decl &trait,
                                           const ast::func_decl &method,
                                           const module_members *owner,
                                           file_id_type file) -> void;

  auto check_concept_decl(const ast::concept_decl &decl) -> void;

  auto check_signature_decl(const ast::signature_decl &decl) -> void;

  [[nodiscard]] auto
  resolve_bound_signature(const ast::type_expr &bound_expr) const
      -> const ast::signature_decl *;

  /// A resolved functor: its declaration/file and the module that owns it.
  struct resolved_functor {
    const functor_decl_ref *ref = nullptr;
    const module_members *owner = nullptr;
  };

  [[nodiscard]] auto resolve_functor(const std::vector<std::string> &path) const
      -> std::optional<resolved_functor>;

  [[nodiscard]] auto resolve_arg_module(const ast::named_type &nt) const
      -> const module_members *;

  [[nodiscard]] auto types_satisfy(type_id want, type_id got) const -> bool;

  [[nodiscard]] auto
  module_satisfies_signature(const module_members &mod,
                             const ast::signature_decl &sig,
                             std::vector<std::string> &failures) -> bool;

  [[nodiscard]] auto is_module_param(const ast::type_param &param) const
      -> bool;

  auto check_module_params(const ast::sub_module_decl &decl) -> void;

  auto check_functor_instantiation(const ast::use_decl &decl) -> void;

  [[nodiscard]] static auto sanitize_module_name(std::string_view key)
      -> std::string;

  [[nodiscard]] static auto impl_target_name(const ast::type_expr *for_type)
      -> std::string;

  [[nodiscard]] auto
  materialize_functor(const ast::sub_module_decl &fdecl,
                      const resolved_functor &functor,
                      const std::vector<functor_arg_binding> &module_bindings,
                      const std::string &instantiation_key,
                      source_span use_span) -> std::optional<std::string>;

  auto check_pending_functor_bodies() -> void;

  // ==========================================================================
  //  check_diagnostics.cpp
  // ==========================================================================

  auto mark_file_error() -> void;

  // ==========================================================================
  //  check_comptime.cpp
  // ==========================================================================

  auto inside_unbound_generic_scope() -> bool;

  /// The scope a loop over a compile-time list binds: each name the loop
  /// pattern binds, with its value.
  using static_for_scope = std::unordered_map<std::string, comptime::value>;

  auto evaluate_static_for_inline(const ast::static_decl &decl,
                                  bool silent = false)
      -> std::optional<std::vector<static_for_scope>>;

  auto list_element_type(type_id type) -> type_id;

  auto comptime_values_type(const std::vector<comptime::value> &values)
      -> type_id;

  auto record_static_for_inline(const ast::static_decl &decl,
                                type_id expected_tail) -> type_id;

  /// The inline `static for` being unrolled: `decl` is the one lowering
  /// reads (an instance's clone in a template), `written` the one checked,
  /// which the records made while checking it are keyed by. `clone` and
  /// `substitute` take a node or a type of `written` to `decl`'s.
  struct static_for_unrolling {
    const ast::static_decl &decl;
    const ast::static_decl &written;
    std::function<const ast::node *(const ast::node *)> clone;
    std::function<type_id(type_id)> substitute;
  };

  /// Runs each `static` expression in `written`, part of the body or the yield
  /// of a `static for` as it is in the template, under one iteration's
  /// bindings, which the evaluator holds. False when one has no value, which
  /// is reported.
  auto fold_static_exprs(const static_for_unrolling &unrolling,
                         const ast::node &written,
                         static_for_iteration &iteration) -> bool;

  auto static_for_node_type(const static_for_unrolling &unrolling,
                            const ast::node *node) -> type_id;

  auto unroll_static_for_inline(const static_for_unrolling &unrolling,
                                const std::vector<static_for_scope> &iterations,
                                type_id yield_type, type_id expected_tail)
      -> type_id;

  auto fold_static_for_reads(
      const static_for_unrolling &unrolling, const static_for_reads &reads,
      const static_for_scope &scope,
      const std::unordered_set<std::string> &compile_time_only,
      static_for_iteration &iteration) -> bool;

  [[nodiscard]] static auto trait_default_is_open(const ast::param &param,
                                                  const ast::func_decl &method,
                                                  const ast::trait_decl &trait)
      -> bool;

  /// `call` is a call through the bound `bound`, made where the type behind
  /// the bound is known to be `self`. Each argument it leaves out whose default
  /// depends on that type, or on a parameter in brackets, gets a copy of the
  /// trait's default, checked at the types of this call. `own` answers the
  /// parameters of `impl_method`, the impl's method for the trait's.
  auto restate_trait_defaults(const ast::call_expr &call,
                              const call_callee &bound, type_id self,
                              std::vector<type_id> trait_args,
                              const ast::func_decl &impl_method,
                              const generic_solution &own) -> void;

  auto reads_run_time_value(const ast::expr &condition) -> bool;

  auto defer_static_if(const ast::static_decl &decl) -> void;

  auto resolve_static_if_branch(const ast::static_decl &decl)
      -> std::optional<bool>;

  auto stmt_definitely_returns(const ast::node &node) -> bool;

  auto check_narrowed_static_if(const ast::static_decl &decl,
                                type_id expected_tail)
      -> std::optional<std::pair<type_id, type_id>>;

  auto narrowing_past(const ast::node &node) -> std::optional<narrowing>;

  auto check_static_decl(const ast::static_decl &decl, bool in_body = false)
      -> void;

  /// Records the iterations of a block `static for` in a function body —
  /// each loop variable's value, as a static value — so lowering can
  /// unroll it;
  /// in a template, per instance.
  auto record_static_for_block(const ast::static_decl &decl) -> void;

  /// `record_static_for_block` for a concrete `decl` (`unrolling.decl`;
  /// `unrolling.written` is the loop as written, whose reads were noted):
  /// nothing is recorded when the iterable cannot be computed (reported
  /// unless `silent`). A loop variable with no run-time form has its reads
  /// folded per iteration, as the inline form does; nothing is recorded
  /// when that fails (reported).
  auto static_for_block_iterations(const static_for_unrolling &unrolling,
                                   bool silent)
      -> std::optional<std::vector<static_for_iteration>>;

  auto unroll_static_for_block(const static_for_unrolling &unrolling,
                               bool silent) -> void;

  /// Runs the compile-time declarations in a module-level block `static
  /// for`'s body for one iteration, whose bindings the evaluator holds:
  /// each `static assert` is evaluated and `static if` and `static for`
  /// run the body they select. Everything else was checked once already.
  auto run_static_for_iteration(const std::vector<ast::ptr<ast::node>> &body)
      -> void;

  /// Reports a `static assert` whose condition evaluated to `false`.
  auto report_failed_static_assert(const ast::static_decl &decl) -> void;

  /// In a `static def`, replaces a `static if` or `static for` in `slot`
  /// whose condition or iterable reads a value known only when the call
  /// runs (`reads_call_time_value`) by the ordinary `if`, `for` or
  /// comprehension, which runs with the call. Returns whether it did.
  auto rewrite_call_time_static(ast::ptr<ast::node> &slot) -> bool;

  /// Whether `expr` reads a binding of the `static def` being checked whose
  /// value is known only when the call runs: a parameter or local, except
  /// a loop variable of a `static for` unrolled while checking, or an
  /// immutable `let` whose initializer reads no such binding.
  auto reads_call_time_value(const ast::expr &expr, int depth = 0) -> bool;

  // ==========================================================================
  //  check_decls.cpp
  // ==========================================================================

  auto check_item(const ast::node &item, bool at_module_scope) -> void;

  auto validate_impl_coherence() -> void;

  /// Reports a method that two `extend` blocks of one module give the same
  /// type. Blocks of two modules may: an import chooses between them. A
  /// repeat within one block is reported by `validate_declaration_scopes`.
  auto validate_extend_methods() -> void;

  auto record_impl_coherence(const impl_ref &impl) -> void;

  /// Reports an impl whose trait and type are both of another package
  /// (chapter 21), and returns whether it did. An impl for every type belongs
  /// with its trait. `clash` is an impl that serves the same type, if any.
  auto report_orphan_impl(const impl_record &record, const impl_record *clash)
      -> bool;

  /// `impl show for list[T]`, as the user would write it.
  auto display_impl(const impl_record &record) -> std::string;

  /// The impls of each trait `record_impl_coherence` has seen.
  std::unordered_map<const ast::trait_decl *, std::vector<const impl_record *>>
      coherent_impls_;

  // ==========================================================================
  //  check.cpp
  // ==========================================================================

  auto check_file(const ast::file &file) -> void;

  // ==========================================================================
  //  check_comptime.cpp
  // ==========================================================================

  auto register_static_functions(const std::vector<ast::ptr<ast::node>> &items)
      -> void;

  // ==========================================================================
  //  check.cpp
  // ==========================================================================

  [[nodiscard]] auto names_reflectable_module(std::string_view name) const
      -> bool;

  // ==========================================================================
  //  check_reflection.cpp
  // ==========================================================================

  /// The `std.traits` type `name` (`field_info`, `type_kind`, ...), or
  /// `k_unknown_type` in a session without the standard library.
  auto std_traits_type(std::string_view name) -> type_id;

  /// `list[element]`, where `element` is `str` or a `std.traits` type; the
  /// unknown type when that type does not exist.
  auto reflection_list_type(std::string_view element) -> type_id;

  /// The type `T.<method>()` returns: `str` for `name`, `int32` for the
  /// counts, `type_kind`, `list[field_info]`, `list[variant_info]`.
  auto type_reflection_type(std::string_view method) -> type_id;

  /// Types the reflection call `call` (`T.<method>()`) on `reflected`, and
  /// records its answer (`fold_type_reflection`) — in each instance, when
  /// `reflected` is a type parameter of the template being checked.
  auto reflect_type_call(const ast::call_expr &call, std::string_view method,
                         type_id reflected) -> type_id;

  /// Records the constant `T.<method>()` is for the concrete type
  /// `reflected`. Reports asking a type for what its shape does not have
  /// (`fields()` of a sum type).
  auto fold_type_reflection(const ast::call_expr &call, std::string_view method,
                            type_id reflected) -> void;

  /// Types the module reflection call `call` (`M.<method>()`) and records
  /// its answer.
  auto reflect_module_call(const ast::call_expr &call, std::string_view method,
                           std::string_view module) -> type_id;

  /// Records whether `type` satisfies `term` (a trait or a concept), as
  /// what the `implements[T, C]()` call `call` evaluates to.
  auto fold_implements(const ast::call_expr &call, type_id type,
                       const satisfaction_term &term) -> void;

  /// Records `value`, of `type`, as what `call` evaluates to.
  auto record_reflection_fold(const ast::call_expr &call,
                              const comptime::value &value, type_id type)
      -> void;

  // ==========================================================================
  //  check_comptime.cpp
  // ==========================================================================

  /// Recursively resolves every item-level splice (`~expr` used directly
  /// among `items`, as opposed to inside a function body) into an injected
  /// `impl` block, descending into inline submodules the same way
  /// `register_static_functions` does. Must run after that pass but
  /// before `build_method_table`/`validate_impl_coherence` — see `index_`'s
  /// doc comment for why running here, rather than during ordinary
  /// per-file checking, is what makes the injected impl's methods visible
  /// to coherence checking and to every other file's method lookups
  /// regardless of file-checking order.
  ///
  /// Only a `def_expr` fragment wrapping a single `impl_decl` is supported
  /// — item-level splice producing a `type`/`trait`/`def` is not
  /// implemented yet, and reports a clear diagnostic rather than silently
  /// doing nothing. Evaluates each splice's operand exactly once: the
  /// result (found or not) is recorded in `session_.item_splice_impls_` so
  /// `check_file`'s item loop never falls through to re-evaluating it via
  /// `check_body_node`.
  /// Every `deriving`-able trait with a real `static def derive_<name>[T]()`
  /// in `std.derive` (`src/std/deriving.cn`) — the traits that are
  /// re-derived for real, as opposed to left on the old, type-only
  /// `derived_method_result` path. That list is now all five: `hash` was the
  /// last holdout, on the theory that no builtin scalar implemented
  /// `.hash()` and that there was no hash-combining primitive to fold field
  /// hashes with. The second half was simply untrue — `*%`/`+%` (wrapping
  /// arithmetic, `ast::binary_op::mul_wrap`) are implemented in both
  /// backends, and they are exactly what an FNV-1a fold needs, since plain
  /// `*`/`+` are overflow-checked and would panic on the second field. With
  /// those, `std.traits` can carry real `impl hash` blocks for the scalars
  /// and the `hash_seed`/`hash_combine`/`hash_value`/`hash_tag` combinators,
  /// all in ordinary Cinder. Unlike `ord`, `hash` has no operator dispatching
  /// to it, so those scalar impls carry none of the infinite recursion that
  /// keeps `impl ord for int32` from existing (see `ord_cmp`).
  ///
  /// `derived_method_result` lists all five names too, as the fallback for
  /// shapes this path declines.
  static constexpr std::array<std::string_view, 5> k_real_derive_traits = {
      "show", "eq", "debug", "ord", "hash"};

  // ==========================================================================
  //  check.cpp
  // ==========================================================================

  [[nodiscard]] auto impl_report_span(const ast::impl_decl &impl) const
      -> source_span;

  [[nodiscard]] auto evaluate_derive_call(const ast::type_decl &decl,
                                          std::string_view trait_name,
                                          type_id instance_id)
      -> const ast::impl_decl *;

  [[nodiscard]] static auto derivable_shape(const ast::type_decl &decl) -> bool;

  [[nodiscard]] static auto derive_trait_for_method(std::string_view name)
      -> std::string_view;

  auto ensure_derived_instance_impls(type_id instance_id,
                                     std::string_view method_name) -> bool;

  auto resolve_deriving_traits(const ast::type_decl &decl,
                               file_id_type owner_file) -> void;

  auto
  discover_functor_instantiations(const std::vector<ast::ptr<ast::node>> &items)
      -> void;

  auto resolve_item_splices(const std::vector<ast::ptr<ast::node>> &items,
                            file_id_type owner_file) -> void;

public:
  auto settle_bounded_params(const std::vector<ast::ptr<ast::node>> &items,
                             std::vector<std::string> local = {}) -> void;

  auto run_impl(const std::vector<parsed_module> &inputs) -> void;
};

/// Runs `body` as if checking code in `module` and `file`, so name lookup
/// sees that file's imports.
template <typename Body>
auto checker::in_scope_of(const module_members *module, file_id_type file,
                          Body body) -> decltype(body()) {
  const auto scope = declaring_scope(*this, module, file);
  return body();
}

template <typename Body>
auto checker::in_bound_scope(const call_callee &callee, bool trait_file,
                             Body body) -> decltype(body()) {
  struct restore {
    checker *self;
    const module_members *module;
    source_context file;
    type_id self_type;
    decltype(function_.self_assoc_types_) self_assoc_types;
    ~restore() {
      self->file_.module_ = module;
      self->file_.file_id_ = file;
      self->function_.self_type_ = self_type;
      self->function_.self_assoc_types_ = std::move(self_assoc_types);
    }
  } const guard{this, file_.module_, file_.file_id_, function_.self_type_,
                std::exchange(function_.self_assoc_types_, {})};
  if (trait_file) {
    file_.module_ = callee.owner;
    file_.file_id_ = callee.decl_file;
  }
  function_.self_type_ = callee.self_type;
  if (callee.trait != nullptr) {
    function_.self_assoc_types_ =
        assoc_types_for(callee.self_type, *callee.trait, callee.trait_args);
  }
  return body();
}

template <typename LookIn>
auto checker::look_up_name(std::string_view name, const module_members *home,
                           const LookIn &look_in) const
    -> std::invoke_result_t<LookIn, const module_members &,
                            const std::string &> {
  const auto key = std::string(name);
  if (home != nullptr) {
    if (auto found = look_in(*home, key)) {
      return found;
    }
  }
  for (const auto *binding : imports_in_scope()) {
    if (!binding->is_wildcard &&
        (binding->local_name != name || binding->leaf_name.empty())) {
      continue;
    }
    const auto *source = index_.find_module(join_strings(binding->path, "."));
    if (source == nullptr) {
      continue;
    }
    if (auto found =
            look_in(*source, binding->is_wildcard ? key : binding->leaf_name)) {
      // A wildcard brings in what its module exports. A private function is
      // left to `check_function_visible`, which says why it cannot be called.
      if (binding->is_wildcard && !source->functions.contains(key) &&
          !source->shows(key, scope_path(), file_.file_id_)) {
        continue;
      }
      return found;
    }
  }
  return {};
}

/// What `module` declares as `name` in `table`, as code in `file` sees it, or
/// null.
template <typename Ref>
[[nodiscard]] auto declared_in(const module_members &module,
                               member_table<Ref> table, const std::string &name,
                               file_id_type file) -> const Ref * {
  if constexpr (std::is_same_v<Ref, func_decl_ref>) {
    return module.find_function(name, file);
  } else {
    const auto &members = module.*table;
    const auto found = members.find(name);
    return found != members.end() ? &found->second : nullptr;
  }
}

template <typename Ref>
auto checker::find_by_path(member_table<Ref> table,
                           const std::vector<std::string> &path) const
    -> std::optional<scope_match<Ref>> {
  for (const auto &[owner, member] : readings_of_path(path)) {
    if (const auto *found = declared_in(*owner, table, member, file_.file_id_)) {
      return scope_match<Ref>{.ref = *found, .owner = owner};
    }
  }
  return std::nullopt;
}

template <typename Ref>
auto checker::find_by_name(member_table<Ref> table, std::string_view name) const
    -> std::optional<scope_match<Ref>> {
  return look_up_name(
      name, file_.module_,
      [&](const module_members &module,
          const std::string &member) -> std::optional<scope_match<Ref>> {
        const auto *found = declared_in(module, table, member, file_.file_id_);
        return found == nullptr
                   ? std::optional<scope_match<Ref>>{}
                   : scope_match<Ref>{.ref = *found, .owner = &module};
      });
}

template <typename Ref>
auto checker::find_declaration(member_table<Ref> table,
                               const std::vector<std::string> &path) const
    -> std::optional<scope_match<Ref>> {
  if (path.size() != 1) {
    return find_by_path(table, path);
  }
  if (auto found = find_by_name(table, path.front())) {
    return found;
  }
  return find_in_prelude(table, path.front());
}

template <typename Ref>
auto checker::find_in_prelude(member_table<Ref> table,
                              std::string_view name) const
    -> std::optional<scope_match<Ref>> {
  if (file_.file_no_prelude_) {
    return std::nullopt;
  }
  for (const auto module_name : k_prelude_reexport_modules) {
    if (const auto *source = index_.find_module(module_name)) {
      const auto &members = source->*table;
      if (const auto found = members.find(std::string(name));
          found != members.end() &&
          is_visible_from(found->second.decl->visibility, source->module_name,
                          found->second.file_id, file_.module_name_,
                          file_.file_id_)) {
        return scope_match<Ref>{.ref = found->second, .owner = source};
      }
    }
  }
  return std::nullopt;
}

/// Runs `body` with the context a bound that `trait` writes is read in: the
/// trait's module and file, its parameters as `args`, and `self` and its
/// associated types as those of `subject`.
template <typename Body>
auto checker::in_trait_bounds(const ast::trait_decl &trait, type_id subject,
                              const std::vector<type_id> &args, Body body)
    -> decltype(body(std::declval<const resolve_ctx &>())) {
  auto bindings = type_scope{};
  for (size_t i = 0; i < trait.type_params.size() && i < args.size(); ++i) {
    bindings.emplace(trait.type_params[i].name, args[i]);
  }
  const auto [home, file] = trait_home(trait);
  const auto ctx = resolve_ctx{.module = home,
                               .param_bindings = &bindings,
                               .use_type_param_stack = false,
                               .quiet = true};
  auto assoc_types = assoc_types_for(subject, trait, args);
  auto saved_self = std::exchange(function_.self_type_, subject);
  std::swap(function_.self_assoc_types_, assoc_types);
  auto result = in_scope_of(home, file, [&] { return body(ctx); });
  std::swap(function_.self_assoc_types_, assoc_types);
  function_.self_type_ = saved_self;
  return result;
}

template <typename Body>
auto checker::in_concept(const ast::concept_decl &concept_decl, type_id subject,
                         const std::vector<type_id> &args, Body body)
    -> std::optional<type_id> {
  auto bindings = type_scope{};
  for (size_t i = 0; i < concept_decl.params.size(); ++i) {
    const auto bound_to =
        i == 0 ? subject
               : (i - 1 < args.size() ? args[i - 1] : k_unknown_type);
    bindings.emplace(concept_decl.params[i].name, bound_to);
  }
  auto home = file_.module_;
  auto home_file = file_.file_id_;
  for (const auto &[module_name, members] : index_.modules) {
    if (const auto it = members.concepts.find(concept_decl.name);
        it != members.concepts.end() && it->second.decl == &concept_decl) {
      home = &members;
      home_file = it->second.file_id;
    }
  }
  const auto ctx = resolve_ctx{.module = home,
                               .param_bindings = &bindings,
                               .use_type_param_stack = false,
                               .quiet = true};
  return in_scope_of(home, home_file, [&]() -> std::optional<type_id> {
    for (const auto &constraint : concept_decl.constraints) {
      const auto *bound =
          ast::as<const ast::type_expr>(constraint.bound_or_expr.get());
      if (constraint.subject == nullptr || bound == nullptr) {
        continue;
      }
      if (auto found = body(constraint, *bound, ctx)) {
        return found;
      }
    }
    return std::nullopt;
  });
}

} // namespace cinder::semantic::detail
