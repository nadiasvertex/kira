#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "src/core/nodes.h"
#include "src/core/program.h"
#include "src/parser/ast.h"
#include "src/semantic/aggregate_shape.h"
#include "src/semantic/checker_facts.h"
#include "src/semantic/instantiation_notes.h"
#include "src/semantic/program_override.h"
#include "src/semantic/conversion.h"
#include "src/semantic/type_table.h"

namespace cinder::semantic {

// ==========================================================================
//  Checker results — what the checker hands to later stages.
// ==========================================================================


/// The persisted result of type-checking one session: the interned
/// `type_table` every `type_id` below indexes into, plus the resolved type
/// of every expression node the checker actually visited. Several
/// non-expression declaration nodes are recorded in `node_types` too, since
/// a later pass needs their types but they never pass through `infer_expr`:
/// a function parameter's `pattern` node (keyed by `param.pattern.get()`),
/// a function's declared return-type node (keyed by
/// `decl.return_type.get()`), and every `ast::pattern` node checked via
/// `check_pattern` (keyed by the pattern node itself, recording the type of
/// the value it matches) — all recorded in `check_function`/`check_pattern`.
/// Two shorthand shapes have no node to key against, for the same reason:
/// a struct pattern's shorthand field (`{x}`, matching
/// `ast::field_pattern.pattern == nullptr`) binds a name straight from a
/// plain struct field with no dedicated sub-pattern node, and a struct
/// *literal*'s shorthand field (`{x}`, matching
/// `ast::struct_field_init.value == nullptr`) reads an in-scope value the
/// same way with no dedicated value node — so each is recorded separately,
/// in `struct_pattern_field_types` (keyed by the owning `ast::field_pattern`)
/// and `struct_literal_field_types` (keyed by the owning
/// `ast::struct_field_init`) respectively; neither key type is itself an
/// `ast::node`, but both are stable for the AST's lifetime. A node the
/// checker never reached (inside a file already marked failing, or simply
/// never checked) has no entry in any of these maps — look it up with
/// `.find`, not `.at`. This is what a later typed-lowering pass reads
/// instead of re-deriving types from the AST a second time.
/// Per-call-site argument-to-parameter mapping, written by `check_call`
/// for every call it checks. Only a call to a declaration (a free function,
/// a method, or a trait default body) can use named arguments and
/// defaults, since a bare `fn(...)`-typed callee has no parameter names.
/// `args_by_param[i]` is the AST expression supplying the i-th declared
/// parameter (in the same order `signature_params` produces, i.e. with
/// `self` already skipped for a method call) — whichever call argument
/// that turned out to be, positional or named; null means the argument was
/// omitted and the parameter's default value applies.
///
/// `defaults_by_param[i]` is that parameter's declared default-value
/// expression (null when it has none), and `param_names[i]` its spelling.
/// Both are copied from the callee's signature at the point the call is
/// checked because lowering has no route back to the declaration a call
/// resolved against for every call form — and an omitted argument is lowered
/// by lowering the callee's default expression right here at the call site
/// (see `lower_call`), which needs exactly these two pieces.
///
/// `passing_by_param[i]` is how that parameter receives its argument — by
/// value, or through a `&`/`&mut` reference (a bare place passed there is
/// implicitly borrowed). Recorded here, once, from the parameter's declared
/// type, so the ownership checker never re-derives a call's passing modes
/// from the callee's syntax.
enum class param_passing : std::uint8_t {
  by_value,   ///< The argument is moved (or copied) into the callee.
  shared_ref, ///< `&T`: the argument is lent for the call.
  mut_ref,    ///< `&mut T`: the argument is lent mutably for the call.
};

struct call_argument_mapping {
  std::vector<const ast::expr *> args_by_param;
  std::vector<const ast::expr *> defaults_by_param;
  std::vector<std::string> param_names;
  std::vector<param_passing> passing_by_param;
};

/// A `static if` in a template whose condition only an instance decides:
/// the core holds both arms (S7), each with what its condition lets it
/// assume of a type parameter. `then_domain` and `else_domain` narrow
/// `param`'s builtin domain (`T.kind() == ...`, `is_integer[T]()`);
/// `then_copy` lists the parameters the then arm knows are `copy`
/// (`implements[T, copy]()`, or a domain of copy scalars).
struct static_if_arms {
  type_id param = k_unknown_type;
  std::optional<std::vector<type_id>> then_domain;
  std::optional<std::vector<type_id>> else_domain;
  std::vector<type_id> then_copy;
  std::vector<type_id> else_copy;
  /// The bound an `implements[T, Tr]()` condition gives its taken arm.
  std::vector<core::bound> then_bounds;
};

/// An implicit generic's signature (`def double(x): return x + x`), as its
/// probe left it: each unannotated parameter's leaf (`k_unknown_type` for
/// the rest) and the result type in terms of them. The leaves — inference
/// variables — are the function's implicit type parameters.
struct implicit_signature {
  std::vector<type_id> params;
  type_id result = k_unknown_type;
  /// Each leaf of the signature, in first-seen order, and the type parameter
  /// that stands for it when the template itself is built: the leaves stay
  /// inference variables to the checker, but the core holds no inference
  /// variable (rule T1), so the template's core names these parameters
  /// instead (`typeof(x)` for the leaf of a parameter `x`).
  std::vector<std::pair<type_id, type_id>> open_params;
  /// The bounds the body's uses imply on those parameters (chapter 4,
  /// "Bounds of implicit generics"), as satisfaction terms over the
  /// parameters in `open_params`.
  std::vector<core::bound> bounds;
  /// For each term of `bounds`, the use that implied it, for a message:
  /// `` `+` `` and where it is.
  struct bound_use {
    std::string use;
    source_span span;
    file_id_type file = 0;
  };
  std::vector<bound_use> bound_uses;
  /// The body has a use no bound describes (a field read, a method no one
  /// trait declares), so it is checked once per argument type, when a
  /// call asks for it, rather than once against `bounds`.
  bool per_instance = true;
};


/// One implicit `deref()` call that member lookup inserted: a field or method
/// was not found on the receiver's own type, so it was looked up on the
/// target of the receiver type's `std.traits.deref` impl instead
/// (`spec/specification/02-intermediate/18-traits.md`, `deref`). `callee` is
/// that impl's `deref` method, with `receiver` unset (the receiver is
/// whatever the step is applied to); `callee_type` is its `fn` type and
/// `result` the `&target` it returns.
struct deref_step {
  resolved_callee callee;
  type_id callee_type = 0;
  type_id result = 0;
  /// The references the step's receiver is read through before it is lent
  /// to `deref`: the receiver's own for the first step, none after.
  std::uint8_t receiver_derefs = 0;
};

/// How a place is reached by what uses it: the `deref` calls run on its
/// value (`deref`, or `deref_mut` when the place is written), then the
/// reference layers read through (`through`, whose `derefs` count is
/// decided from the type the place has after those calls).
struct place_reach {
  std::vector<deref_step> deref;
  std::vector<deref_step> deref_mut;
  std::optional<lending> through;
};

/// A name a pattern binds, as the function's template sees it. Whether the
/// name copies its part or borrows it is decided once, for the template, whose
/// body the ownership check reads: an instance with `T := int32` still borrows
/// a part of type `T`.
struct pattern_name {
  type_id type = k_unknown_type;
  /// The type parameters a `static if` around the pattern knows are `copy`.
  std::vector<type_id> copy_params;
};

/// What a place expression is reached from, recorded when it is typed:
/// the name of the binding it is rooted at through member, element and
/// group steps (`a` in `a.b[0].c` or the dotted path `a.b`; none through a
/// `*`), and the nearest handle whose
/// `deref` it goes through (`g` in `g.x.y = v`). The checker's mutability
/// checks read it (`checker::place_of`); instances do not copy it, since
/// they do not repeat those checks.
struct place_origin {
  std::string_view root;
  /// The receiver with `deref` steps nearest the place, counting the
  /// steps a template leaves to its instances.
  const ast::expr *handle = nullptr;
  /// The handle type of the nearest receiver whose `deref` steps are
  /// recorded (`config.port`): a write there only has a shared reference.
  std::optional<type_id> shared_handle;
};

/// The checker's record of a place expression (`checker::place_of`), read
/// by its mutability checks and by the emitter. Keyed by the expression:
/// `base` says how the expression is reached as the base of a member,
/// element, `*`, call or `match`; a dotted path has one `segments` entry
/// per segment (the first unused); an index of a user collection names the
/// impl methods its reads and writes call.
struct place_record {
  place_origin origin;
  place_reach base;
  std::vector<place_reach> segments;
  std::optional<resolved_callee> index_at;
  std::optional<resolved_callee> at_ref;
  std::optional<resolved_callee> at_mut;
  std::optional<resolved_callee> set_at;
};

/// One of the index impl methods a `place_record` names.
using index_slot = std::optional<resolved_callee> place_record::*;

/// The resolved `next`-method dispatch for a `for x in it: ...` loop whose
/// iterable is a user type implementing `std.iter.iterator[T]` — recorded by
/// `check_body_node`'s `for_stmt` case (lowering has no way to redo the method
/// lookup itself) and read by `hir::lower_iterator_loop`, which synthesizes
/// the `it.next()` method call from it.
/// `decl`/`owner_module`/`impl_target_type` carry the same meaning as the
/// matching `resolved_callee` fields (the mangled call `hir::lower_call` would
/// emit for a hand-written `it.next()` is `impl_target_type::next`);
/// `element_type` is the `T` the loop variable binds.
/// A sequence literal that constructs a user collection through its
/// `std.traits.from_array` impl: the constructor to call, and the
/// `array[T, n]` type the literal itself still has. Lowering needs the array
/// type explicitly because the *expression's* checked type is now the
/// collection, not the array it is built from.
struct array_literal_conversion {
  resolved_callee callee;
  type_id array_type = 0;
};


/// The resolved `list[T]::new`/`list[T]::push` calls a `for ... => yield`
/// comprehension (`checker::infer_for_expr`) desugars into — see
/// `hir::lower_for_expr`. Recorded once at type-checking time because
/// nothing in the source names either call (the comprehension syntax is the
/// whole of it), the same reason `array_literal_conversion` exists for
/// literal-to-constructor calls.
struct comprehension_dispatch {
  resolved_callee new_callee;
  resolved_callee push_callee;
  type_id list_type = 0;
};

/// One iteration of an inline `static for` whose yield runs at run time
/// (`core::emit_source::static_for_iterations`).
struct static_for_iteration {
  /// Each loop binding whose value has a run-time form, with that value:
  /// lowered as a `let` in front of this iteration's copy of the body.
  std::vector<std::pair<std::string, reified_value>> bindings;
  /// Reads in the body rooted at a loop binding with no run-time form (a
  /// `field_info`'s `f.name`), and calls of a `static def` that read the
  /// bindings, each replaced by the value it evaluated to.
  std::unordered_map<const ast::expr *, reified_value> folded;
  /// Each block `static for` directly inside this one's body, unrolled with
  /// this iteration's bindings in place.
  std::vector<
      std::pair<const ast::static_decl *, std::vector<static_for_iteration>>>
      nested{};
  /// The branch each `static if` in this one's body takes in this
  /// iteration, when its condition reads the loop bindings. A nested block
  /// `static for`'s iterations hold the decisions for its own body.
  std::unordered_map<const ast::static_decl *, bool> static_ifs;
};

struct iterator_loop_dispatch {
  const ast::func_decl *decl = nullptr;
  std::string owner_module{};
  std::string impl_target_type{};
  type_id element_type = 0;
  /// Set when the loop's iterable is not itself an iterator but implements
  /// `std.iter.into_iterator[T]` — the `into_iter` method to call *once*,
  /// before the loop, to obtain the thing `decl` (`next`) is then called on.
  /// Null for a type that is directly iterable, which is the common case and
  /// the one that existed before.
  ///
  /// This is what lets a *collection* be iterated, as opposed to only an
  /// iterator: `for x in v` over a `vector[T]` has nowhere to put a `next`,
  /// because the collection is not consumed by iterating it.
  const ast::func_decl *adapter_decl = nullptr;
  std::string adapter_owner_module{};
  std::string adapter_impl_target_type{};
  /// The iterator type `adapter_decl` returns — the type of the loop's
  /// internal handle once the emitter has run. Meaningless when
  /// `adapter_decl` is null.
  type_id adapter_result_type = 0;
  /// Set when `adapter_decl` is the `iter`/`iter_mut` that `for x in &v` /
  /// `for x in &mut v` reaches: it borrows the collection rather than
  /// consuming it, so the loop moves nothing out of a reference.
  bool adapter_borrows = false;
  /// Set when the loop's iterable is a reference to a collection whose own
  /// route is the consuming `into_iter` (`for x in xs` with
  /// `xs: &list[int32]`): the loop calls the borrowing `iter` instead, and
  /// each element is copied out of the `&T` it yields. `element_type` is
  /// then the copied `T`, which the checker requires to be `copy`.
  bool copy_elements = false;
  /// Inside a template, when `decl` or `adapter_decl` is itself a template:
  /// its arguments in the template's parameters
  /// (`resolved_callee::template_args`). Empty everywhere else.
  std::vector<type_id> template_args{};
  std::vector<type_id> adapter_template_args{};
  /// Inside a template, a loop over a parameter bounded by
  /// `std.iter.iterator[E]` calls `next` through the bound: `decl` is the
  /// trait's method (`resolved_callee::bound`). Each instance's record names
  /// the impl's method instead.
  std::optional<bound_call> bound{};
  /// The same for `adapter_decl`, over a parameter bounded by
  /// `std.iter.into_iterator[E]` whose `iter` is bounded by `iterator[E]`:
  /// `bound` is then a call on that associated type.
  std::optional<bound_call> adapter_bound{};
};

/// One argument of the `std.fmt` helper a segment calls, in order
/// (`interp_dispatch::helper_args`).
struct interp_argument {
  enum class kind_t : uint8_t {
    value,     ///< The segment's value, cast to `type` when it differs.
    rendered,  ///< The `string` the segment's trait method returned.
    spec,      ///< The `format_spec` built from the written spec.
    precision, ///< The written precision as a `usize`, else `number`.
    integer,   ///< `number` as `type`.
    boolean,   ///< `flag`.
    text,      ///< `text` as a `str`.
  };
  kind_t kind = kind_t::value;
  type_id type = 0;
  std::uint64_t number = 0;
  bool flag = false;
  std::string text{};
};

/// How one interpolation segment's embedded expression
/// (`ast::interp_segment::value`, `spec/string-formatting-design.md`) should
/// render at runtime — resolved once by `check.cpp`'s interpolation
/// capability check so `hir::lower` never has to re-derive which style
/// (builtin intrinsic vs. a real trait method) a segment's format-spec type
/// char selected.
///
/// `helper` is the `std.fmt` function the segment calls (`fmt_show_i64`,
/// `fmt_radix_u64`, `pad_str`, ...), named by the checker where it decides
/// the dispatch, with the arguments it takes. Its `decl` is null when the
/// helper depends on a type the checker cannot name one for yet (a type
/// parameter in a template), or when `std.fmt` is not compiled.
struct interp_dispatch {
  enum class kind_t : uint8_t {
    builtin_show,  ///< *(none)*/`s` on a builtin primitive.
    builtin_debug, ///< `?` on a builtin primitive.
    builtin_radix, ///< `d`/`x`/`X`/`o`/`b` on a builtin integer.
    builtin_float, ///< `e`/`E`/`f`/`g`/`G` on a builtin float.
    builtin_char,  ///< `c` on a builtin integer (codepoint source).
    trait_method,  ///< `show`/`debug`/`hex`/`octal`/`binary` via a real
                   ///< user-defined `impl`, resolved the same way
                   ///< `resolved_callee` records an ordinary method call.
  };
  kind_t kind = kind_t::builtin_show;
  char type_char = 0;     ///< The format spec's type char, or `0` for *(none)*.
  type_id value_type = 0; ///< The segment expression's resolved static type.
  /// Valid when `kind == trait_method`, same meaning as `resolved_callee`.
  const ast::func_decl *decl = nullptr;
  std::string owner_module;
  std::string impl_target_type;
  resolved_callee helper{};
  std::vector<interp_argument> helper_args{};
  /// A template's segment of a parameter type that formats through its
  /// bound (`T: debug`): `decl` is the trait's method, called through this
  /// bound. An instance's replay records the impl's method instead.
  std::optional<bound_call> bound;
  /// The arguments of `decl`'s template in a template's segment of a generic
  /// type (`w[T]`), as in `resolved_callee`.
  std::vector<type_id> template_args{};
};

/// Whether `decl` is the entry `main`. An `async` one is called by the
/// runtime and not awaited, so it keeps the type its body returns.
[[nodiscard]] inline auto is_entry_main(const ast::func_decl &decl) -> bool {
  return decl.name == "main" && !decl.in_sub_module && decl.params.empty() &&
         decl.type_params.empty();
}

/// The task an `async def` call or a task block (`async:`, `on(ctx):`)
/// makes, as the checker computed it (`task_of_declared_result`): `body` is
/// the type the body returns, and `task` the `task[T, E, io]` it is run as.
struct task_record {
  type_id body = 0;
  type_id task = 0;
};

/// The persisted result of type-checking one session: the interned
/// `type_table` every `type_id` below indexes into, plus the resolved type
/// of every expression node the checker actually visited. Several
/// non-expression declaration nodes are recorded in `node_types` too, since
/// a later pass needs their types but they never pass through `infer_expr`:
/// a function parameter's `pattern` node (keyed by `param.pattern.get()`),
/// a function's declared return-type node (keyed by
/// `decl.return_type.get()`), and every `ast::pattern` node checked via
/// `check_pattern` (keyed by the pattern node itself, recording the type of
/// the value it matches) — all recorded in `check_function`/`check_pattern`.
/// Two shorthand shapes have no node to key against, for the same reason:
/// a struct pattern's shorthand field (`{x}`, matching
/// `ast::field_pattern.pattern == nullptr`) binds a name straight from a
/// plain struct field with no dedicated sub-pattern node, and a struct
/// *literal*'s shorthand field (`{x}`, matching
/// `ast::struct_field_init.value == nullptr`) reads an in-scope value the
/// same way with no dedicated value node — so each is recorded separately,
/// in `struct_pattern_field_types` (keyed by the owning `ast::field_pattern`)
/// and `struct_literal_field_types` (keyed by the owning
/// `ast::struct_field_init`) respectively; neither key type is itself an
/// `ast::node`, but both are stable for the AST's lifetime. A node the
/// checker never reached (inside a file already marked failing, or simply
/// never checked) has no entry in any of these maps — look it up with
/// `.find`, not `.at`. This is what a later typed-lowering pass reads
/// instead of re-deriving types from the AST a second time.
/// A trait-default method body cloned and type-checked concretely for one
/// impl that doesn't override it — see `checker::build_method_table`
/// (`check.cpp`), the only place these are created. `decl` is owned by the
/// checker's `synthesized_decls_` list, moved into `checker_output` by
/// `finish` so it outlives the checker; `hir::lower_module` lowers each
/// one whose `owner_module` matches the module it's currently lowering, the
/// same way it lowers every other impl member, naming it
/// `target_type_name::<decl->name>`.
struct synthesized_method {
  const ast::func_decl *decl = nullptr;
  std::string target_type_name;
  std::string owner_module;
  /// A generic impl's parameters, when the copy is a template over them:
  /// it is not lowered itself, and each call names an instance of it
  /// (`const_generic_instances`), as for a written method of that impl.
  const std::vector<ast::type_param> *block_type_params = nullptr;
  /// The type does not meet what the method's `where` asks of `self`, so
  /// nothing can call this copy and its body was not checked.
  bool unusable = false;
};

/// One item-level splice (`~expr` used directly among a file/module's
/// top-level items, as opposed to inside a function body) that resolved to
/// an injected `impl` block — see `checker::resolve_item_splices`
/// (`check.cpp`), which runs before `build_method_table`/
/// `validate_impl_coherence` so the injected impl's methods participate in
/// ordinary method lookup and coherence checking exactly like an impl
/// written directly in source. `impl` is owned by whichever file's AST the
/// quoted content came from (an ordinary quote fragment, per `quote_expr::
/// parsed_body`'s doc comment — no separate arena needed). `hir::lower_
/// module` lowers each one whose `owner_module` matches the module it's
/// currently lowering, the same way it lowers `synthesized_trait_defaults`
/// above, since the injected impl has no item of its own in any file's
/// `items` to walk.
struct synthesized_item_splice {
  const ast::impl_decl *impl = nullptr;
  std::string owner_module;
  /// A `deriving` clause's impl only: the deriving type's span. The impl's
  /// own spans are in `src/std/deriving.cn`, so a diagnostic in it is
  /// reported here instead.
  std::optional<source_span> derived_from{};
};

/// One monomorphized instance of a function generic over compile-time *value*
/// parameters only (`def get[n: usize](v: array[int32, n], i: index[n])`) —
/// see `checker::find_or_check_generic_instance`, the only place
/// these are created.
///
/// A value parameter has no runtime existence: `n` is not passed, and code
/// that mentions it (`index[n]`'s bound, a `for i in 0..n`, the runtime check
/// an `index[n].try_from(raw)` compiles into) can only be emitted once `n` is
/// a real number. So the template itself is never lowered; instead each call
/// site whose arguments pin `n` down to a constant gets an instance — a clone
/// of the declaration, re-checked with `n` bound to that constant, named
/// `get$3` and lowered like any other function. `decl` is owned by
/// `checker_output::synthesized_decls`, and its `name` is already the mangled
/// instance name, so `hir::lower_call` needs nothing beyond the ordinary
/// `resolved_callee` the call site records against it.
struct const_generic_instance {
  const ast::func_decl *decl = nullptr;
  std::string owner_module;
};

/// A copy of a function that is checked per instance (chapter 4), at the
/// types a generic caller calls it with: `first_of(xs)` with `xs: &list[T]`
/// makes one whose parameter is a `&list[T]`. It gives the caller the call's
/// result type and ownership summary. It is never lowered, and what is wrong
/// with it is reported in the instances (`check_symbolic_instances.cpp`).
struct symbolic_instance {
  const ast::func_decl *decl = nullptr;
  std::string owner_module;
  /// The template whose parameters the copy is written in: the caller, or
  /// the caller of the symbolic instance that makes the call.
  const ast::func_decl *root = nullptr;
  /// What the `static if`s around the calls add to what `root` says of its
  /// parameters.
  std::vector<core::generic_domain> domains{};
  std::vector<type_id> copy_params{};
  /// Its body, checked at these types, has no error.
  bool checked = false;
  bool failed = false;
  /// Made to say what a call returns whose argument types are not settled
  /// (`checker::state_open_result`), or for a call in such a copy. No call
  /// names it, so it has no core.
  bool for_result = false;
  /// The first copy of the chain of calls that asked for this one.
  const ast::func_decl *origin = nullptr;

  [[nodiscard]] auto usable() const -> bool { return checked && !failed; }
};

/// One `def` cloned into a materialized functor instantiation — see
/// `checker::materialize_functor` (`check.cpp`), the only place these are
/// created. A parameterized `module m[P: sig]` has no runtime form of its
/// own; each `use m[args]` instantiation clones the body's `def`s, checks
/// them concretely with the module parameter bound as an import alias, and
/// records one of these per clone. `owner_module` is the *synthetic* module
/// name (the sanitized instantiation key) — the same name a `db.f(...)` call
/// site records as its callee's `owner_module`, so `lower_functor_modules`
/// groups the clones under it into a standalone `hir_module` that
/// cross-module dispatch then finds by name, exactly as it would a
/// hand-written top-level module in its own file. `decl` is owned by
/// `checker_output::synthesized_functor_nodes`.
struct functor_instance {
  const ast::func_decl *decl = nullptr;
  std::string owner_module{};
  /// Non-empty when `decl` is a method of a functor-body `impl`/`extend`
  /// block: the bare name of the target type, so `lower_functor_modules`
  /// emits the method as `impl_target::decl->name` — the same key a
  /// `receiver.method()` call site records for it — instead of a bare
  /// free-function name. Empty for an ordinary functor-body `def`.
  std::string impl_target{};
  /// That block's type parameters; null for a `def` or a block with none.
  const std::vector<ast::type_param> *block_type_params = nullptr;
};

/// Type ids for `std.fmt`'s runtime-support types (`src/std/fmt.cn`),
/// resolved once after checking finishes and handed to `hir::lower` so it
/// can build `format_spec` struct literals for interpolation lowering
/// without a name-based lookup of its own — `type_table` only
/// supports looking a user type up via its declaring `ast::type_decl`, which
/// lowering has no route to independent of an AST node it's already
/// visiting (see `interp_dispatch`'s use in `hir::lower`). Left as
/// `k_unknown_type` (0) if `std.fmt` wasn't part of the session — lowering
/// only reads these when a `interp_dispatch` entry exists, and one can only
/// exist if a source file had string interpolation, which the driver never
/// allows without also injecting `std.fmt` (`inject_stdlib_prelude`).
/// A compile-time type-reflection call (`T.name()`) whose subject is one of
/// the enclosing function's own type parameters, resolved once that
/// parameter is bound to a concrete type inside a monomorphized instance —
/// see the `lookup_type_param` branch of `checker::infer_call` (`check.cpp`).
///
/// Reflection (`T.name()`/`T.fields()`/`T.field_count()`) otherwise only
/// evaluates inside `static` constructs, via `comptime::evaluator` — that
/// evaluator has no notion of "the type a generic instance's own parameter
/// was monomorphized with," since it is a wholly separate subsystem from the
/// checker's per-instance `type_param_slots_` binding. So a reflection call
/// on a type parameter, written in *ordinary* (non-static) code, type-checks
/// fine (the checker already knows the concrete type once inside a checked
/// instance) but has nothing backing it at lowering time — this record is
/// exactly that missing backing: `hir::lower` folds the call straight into
/// the recorded name rather than trying to lower a call to something with no
/// runtime existence. Absent for a reflection call on a real declared type
/// (`point.name()`), which is unrelated (and unsupported outside `static`
/// contexts, same as ever) — only a type *parameter*'s answer is knowable
/// purely from which instance is being checked.
struct type_param_reflection {
  std::string type_name;
};

/// A reflection query on a type parameter in a template body (`T.name()`,
/// `T.kind()`, `T.fields()`, ...): each instance folds it to a constant,
/// and the template's core reads it as the `type_<method>` intrinsic over
/// `subject`.
struct type_query {
  std::string method;
  type_id subject = k_unknown_type;
};


/// Which question a `core::emit_source::layout_queries` entry asks about its
/// operand type.
enum class layout_query_kind : uint8_t {
  size_of,  ///< `size_of[T]()` — the bytes one `T` occupies.
  align_of, ///< `align_of[T]()` — the byte boundary a `T` must start on.
  /// `needs_drop[T]()` — whether dropping a `T` does anything. Answered from
  /// `checker_output::drop_plans`, which is only complete after checking
  /// ends.
  needs_drop,
};

/// A resolved `size_of[T]()` / `align_of[T]()` — which type, which question.
struct layout_query {
  type_id operand = 0;
  layout_query_kind kind = layout_query_kind::size_of;
};

/// A resolved `uninit[T, N]()` — `N` slots, each sized and aligned for `T`.
struct stack_buffer_request {
  type_id element = 0;
  uint64_t count = 0;
};

/// Where a copy of a generic lambda (`let f = (x) => ...` with an
/// unannotated parameter) was asked for: the lambda's name and the use that
/// needed the copy. The ownership check reads it to explain a capture each
/// copy moves.
struct generic_lambda_origin {
  std::string name;
  source_span span;
};

/// What the checker leaves for the stages after it, once it is gone: the
/// core it emitted, the tables `core::program_facts` reads, and the syntax
/// it made that the core points into (the bodies of synthesized and cloned
/// declarations, lambdas, fragments and literals).
struct checker_output {
  /// The core, emitted when checking found no error; empty otherwise.
  core::emitted_program core{};

  type_table types{};
  /// Concrete struct fields and sum payloads of every settled instance, for
  /// `runtime::value_layouts`; see `aggregate_shape.h`.
  aggregate_shapes shapes{};
  /// Member types of struct and sum types that mention a generic parameter
  /// (`pair[T]` inside a generic body), in terms of those parameters. Kept
  /// apart from `shapes` because no layout exists for them.
  aggregate_shapes open_shapes{};
  /// Every type found droppable; see `drop_plan`.
  std::unordered_map<type_id, drop_plan> drop_plans{};
  /// Each trait method whose declared signature settles in the trait's own
  /// terms; see `trait_method_signature`.
  std::unordered_map<const ast::func_decl *, trait_method_signature>
      trait_method_signatures{};
  /// The trait method each method of a trait impl implements, by the impl
  /// method's declaration.
  std::unordered_map<const ast::func_decl *, const ast::func_decl *>
      impl_trait_methods{};
  /// Which types carry borrows and copy; see `type_classes`.
  type_classes classes{};
  /// The top-level statics stored as globals, by declaration, and the
  /// module that owns each by name.
  std::unordered_map<const ast::static_decl *, static_global_def>
      static_global_defs{};
  std::unordered_map<std::string, std::string> static_global_owners{};
  fmt_runtime_types fmt_types{};
  /// Where the library reached a method of the program by name; see
  /// `program_override`.
  std::vector<program_override> overrides{};
  /// The calls that led to each instance, outermost first.
  std::unordered_map<const ast::func_decl *, std::vector<instantiation_frame>>
      instance_sites{};
  /// The impl table and the trait and concept definitions; see
  /// `core::bound_table`.
  core::bound_table bounds{};

  ast::ptr_vec<ast::func_decl> synthesized_decls{};
  ast::ptr_vec<ast::expr> synthesized_lambdas{};
  ast::ptr_vec<ast::node> synthesized_functor_nodes{};
  ast::ptr_vec<ast::type_expr> synthesized_types{};
  ast::ptr_vec<ast::node> synthesized_fragments{};
  ast::ptr_vec<ast::expr> static_conversion_literals{};
  /// Keeps the declarations of the globals that references in static values
  /// point at alive: they are keys of `static_global_defs`.
  ast::ptr_vec<ast::static_decl> static_referents{};
};

} // namespace cinder::semantic
