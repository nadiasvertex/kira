#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/semantic/emit.h"
#include "src/core/nodes.h"
#include "src/parser/ast.h"
#include "src/semantic/checker_results.h"
#include "src/semantic/emit_source.h"
#include "src/semantic/instance_substitution.h"

/// Internal to the emitter (`emit.h`): the per-function builder that turns
/// one declaration's AST and the checker's side tables into a core function.
/// Split across `emit_expr.cpp` (expressions, places, calls),
/// `emit_stmt.cpp` (statements, blocks, functions, statics) and
/// `emit_pattern.cpp` (patterns and the forms that elaborate to `match`).
namespace cinder::core {

/// Why a construct could not be built. Becomes a `gap`.
struct failure {
  std::string construct;
  std::string detail;
  source_span span;
  /// The feature the program uses that the compiler does not build yet.
  std::optional<unbuilt> feature = std::nullopt;
  /// What the checker never settled. The user hears that it cannot be told
  /// (`report_gaps`).
  unsettled_part unsettled = unsettled_part::none;
  /// Only an instance can have this, and each is checked on its own, so a
  /// template that stops here is complete without its core.
  bool per_instance = false;
};

template <typename T> using result = std::expected<T, failure>;

/// The core signature of a declaration: what a `callee` names and what the
/// core `function` built from the same declaration holds.
struct signature {
  std::vector<type_id> params;
  /// What a caller sees: the task type of an `async def`.
  type_id result = k_unknown_type;
  /// What `return` takes in the body (`function::body_type`).
  type_id body = k_unknown_type;
  type_id yield_type = k_unknown_type;
  coroutine_kind coroutine = coroutine_kind::none;
  receiver_mode receiver = receiver_mode::none;
  type_id fn_type = k_unknown_type;
};

/// Every generic template of the program the emitter builds, to the type
/// ids of its type and value parameters (those of an enclosing generic
/// `impl`/`extend` first), in the order `function::generic_params` holds.
using template_table =
    std::unordered_map<const ast::func_decl *, std::vector<type_id>>;

/// The members of a struct or sum type: `shapes` for a closed type,
/// `open_shapes` for one that mentions a generic parameter. Null when the
/// checker recorded neither.
[[nodiscard]] inline auto find_shape(const emit_source &source,
                                     type_id type)
    -> const semantic::aggregate_shape * {
  if (const auto found = source.shapes.find(type);
      found != source.shapes.end()) {
    return &found->second;
  }
  if (const auto found = source.open_shapes.find(type);
      found != source.open_shapes.end()) {
    return &found->second;
  }
  if (source.add_shapes) {
    source.add_shapes();
    if (const auto found = source.shapes.find(type);
        found != source.shapes.end()) {
      return &found->second;
    }
    if (const auto found = source.open_shapes.find(type);
        found != source.open_shapes.end()) {
      return &found->second;
    }
  }
  return nullptr;
}

/// Builds the function `decl` as `name` in `module`. `generic_params` are the
/// parameters still open in a template's body (empty for anything else);
/// `templates` are the program's templates, so a call to another template
/// from a generic body is known as a decision deferred to the instances.
/// `stated` is what the bounds of its declaration and of its block say.
[[nodiscard]] auto build_function(const emit_source &source,
                                  const template_table &templates,
                                  const ast::func_decl &decl, std::string name,
                                  std::string module,
                                  std::vector<type_id> generic_params,
                                  const declared_bounds &stated,
                                  const emit_options &options)
    -> result<ptr<function>>;

/// Builds the compile-time expression `expr` as a function of its own
/// (`checker::emit_expression_for_comptime`).
[[nodiscard]] auto
build_expression_function(const emit_source &source,
                          const ast::expr &expr,
                          std::span<const expression_capture> captures,
                          std::string name, std::string module)
    -> result<ptr<function>>;

/// The declared `fn` type of an `intrinsic def`. `generic_params` are the
/// declaration's own parameters, which the type may mention.
[[nodiscard]] auto build_intrinsic_signature(
    const emit_source &source, const ast::func_decl &decl,
    std::vector<type_id> generic_params) -> result<type_id>;

/// The core of the whole program, as `checked_program::core` holds it:
/// every module's functions, then the module-level `static def`s, which only
/// the ownership check reads. A `static def` the compile-time VM ran is taken
/// out of `compile_time_cache` instead of emitted again.
[[nodiscard]] auto emit_program(const emit_source &source,
                                std::span<const semantic::parsed_module> inputs,
                                const std::vector<bool> &file_has_errors,
                                const emit_options &options,
                                std::map<std::string, module> *compile_time_cache)
    -> emitted_program;

/// Builds the function that gives a global's value (`static_global::init`).
[[nodiscard]] auto build_static_value(const emit_source &source,
                                      const semantic::static_global_def &def,
                                      std::string module, source_span span,
                                      const emit_options &options)
    -> result<ptr<function>>;

/// What a place is built for. A part of a user collection, `v[i]`, is
/// reached through `index_at`/`at_ref` when it is read and through `at_mut`
/// when it is written or mutably borrowed, and so is every place it is the base
/// of (`v[i].f = x`, `v[i][j] = x`). A range, `v[a..b]`, is a view and not a
/// part: it is a `slice_mut` where an element of it is written.
enum class place_access : std::uint8_t {
  read,
  mutate,
  /// An element of the place is mutated, and the place itself is only the way
  /// to it.
  mutate_elements,
};

[[nodiscard]] constexpr auto mutates(place_access access) -> bool {
  return access != place_access::read;
}

/// One function body being built. Every method reads the checker's records
/// for the AST node it is given and reports a `failure` when one is absent.
/// How an integer literal of the type `type_name` is spelled when its value
/// is `bits`, a negative value's two's complement. A literal has no sign: the
/// backends keep as many low bits as the type has. The pattern is 128 bits
/// wide for a 128-bit type and 64 bits otherwise, since the 64-bit paths
/// reject a spelling past `uint64`'s maximum.
[[nodiscard]] auto spell_integer_bits(std::string_view type_name,
                                      unsigned __int128 bits) -> std::string;

class body_builder {
public:
  explicit body_builder(const emit_source &source) : src_(source) {}

  [[nodiscard]] auto function_of(const ast::func_decl &decl, std::string name,
                                 std::string module) -> result<ptr<function>>;
  /// `body`, after the bindings of each destructuring parameter (the
  /// indices `destructured` of `written`, whose core parameters are
  /// `params`): a pattern `let` of each parameter, in order, whose arm holds
  /// the rest.
  [[nodiscard]] auto
  destructured_body(const std::vector<param> &params,
                    const std::vector<const ast::node *> &written,
                    std::span<const std::size_t> destructured,
                    type_id body_type,
                    const std::function<result<ptr<block>>()> &body)
      -> result<ptr<block>>;
  /// Opens `params` for the body about to be built: `settle` accepts a type
  /// that mentions them, and the function holds them in `generic_params`.
  /// Reads what bounds say about the open parameters.
  auto state_bounds(const declared_bounds &stated) -> void;
  auto open_generic_params(std::vector<type_id> params,
                           const template_table *templates) -> void;
  /// Whether `id` is a parameter open in this template, or an associated
  /// type of one.
  [[nodiscard]] auto is_open_param(type_id id) const -> bool;
  /// Whether `type` mentions a parameter open in this template: a decision
  /// about it (an operator, a literal's type, a cast) is the instances'.
  [[nodiscard]] auto is_open(type_id type) const -> bool;
  [[nodiscard]] auto is_open_operand(const ast::expr &operand) const -> bool;
  /// `is_open`, except for a raw pointer, which any instance treats alike,
  /// and a parameter limited to builtin scalars (`scalar_domain`).
  [[nodiscard]] auto is_open_scalar(type_id type) const -> bool;
  /// Whether `type`, references stripped, is a parameter of this body that
  /// a category bound limits to builtin scalars: a builtin operator, a
  /// literal or a cast typed by it means the same in every instance, so the
  /// template builds it (`function::domains`).
  [[nodiscard]] auto scalar_domain(type_id type) const -> bool;
  /// Whether a value of `type` copies: `emit_source::is_copy`, or a
  /// parameter an enclosing `static_if` arm knows is `copy`.
  [[nodiscard]] auto is_copy(type_id type) const -> bool;
  /// Whether the name with the drop schedule key `key` copies a part of type
  /// `type` it cannot take: what the function's template decides
  /// (`semantic::pattern_name`).
  [[nodiscard]] auto copies_part(const void *key, type_id type) const -> bool;
  /// A template's `static if` that only an instance decides, as a
  /// `static_if` holding both arms, each built under its facts; null when
  /// the checker recorded no arms for it.
  [[nodiscard]] auto static_if_of(const ast::static_decl &decl, type_id type,
                                  bool tail) -> result<ptr<expr>>;

  [[nodiscard]] auto reified(const semantic::reified_value &value,
                             source_span span) -> result<ptr<expr>>;

  // ---- types (emit_expr.cpp) --------------------------------------------
  [[nodiscard]] auto settle(type_id type, source_span span) -> result<type_id>;
  [[nodiscard]] auto type_of(const ast::node &node) -> result<type_id>;
  [[nodiscard]] auto signature_of(const ast::func_decl &decl)
      -> result<signature>;
  /// What `decl` states of its parameters and result (`callee::declared`).
  [[nodiscard]] auto declared_signature_of(const ast::func_decl &decl) const
      -> std::optional<callee::declared_signature>;
  [[nodiscard]] auto strip_refs(type_id type) const -> type_id;
  [[nodiscard]] auto unit_type() -> type_id;
  [[nodiscard]] auto is_ref(type_id type) const -> bool;

  // ---- places and values (emit_expr.cpp) ---------------------------------
  [[nodiscard]] auto place_of(const ast::expr &source,
                              place_access access = place_access::read)
      -> result<place>;
  /// The checker's record of the place `node` (`place_record`), settled.
  [[nodiscard]] auto place_record_of(const ast::node &node) const
      -> std::optional<semantic::place_record>;
  /// The index impl method `slot` of `index`, when the checker named one.
  [[nodiscard]] auto index_callee(const ast::index_expr &index,
                                  semantic::index_slot slot) const
      -> std::optional<semantic::resolved_callee>;
  /// `p` read through the reference layers `through` records (a
  /// `place_reach::through`); fails when there is no record or a layer is
  /// left.
  [[nodiscard]] auto read_through(place p,
                                  const std::optional<semantic::lending> &through,
                                  source_span span) -> result<place>;
  /// The reference layers recorded for reading through the place `node`.
  [[nodiscard]] auto through_of(const ast::node &node) const
      -> std::optional<semantic::lending>;
  /// `receiver_place(source, access)` read through its recorded reference
  /// layers: the value a field or a builtin method is found on.
  [[nodiscard]] auto member_place(const ast::expr &source,
                                  place_access access = place_access::read)
      -> result<place>;
  /// `p` through the handle steps `reach` records for `access`.
  [[nodiscard]] auto handle_steps(place p, const semantic::place_reach &reach,
                                  place_access access, source_span span)
      -> result<place>;
  /// `place_of(expr)` followed by the `deref` steps its place record holds.
  [[nodiscard]] auto receiver_place(const ast::expr &source,
                                    place_access access = place_access::read)
      -> result<place>;
  /// The value of `source`, keyed by `source` unless an inner expression it
  /// stands for (a parenthesized one, a splice) already keyed it: the
  /// ownership check names the innermost.
  [[nodiscard]] auto value_of(const ast::expr &source) -> result<ptr<expr>>;
  [[nodiscard]] auto value_of_node(const ast::expr &source)
      -> result<ptr<expr>>;
  /// `value_of(source)` made a `need` by the conversion the checker
  /// recorded at `source` (`convert`).
  [[nodiscard]] auto value_as(const ast::expr &source, type_id need)
      -> result<ptr<expr>>;
  /// The value of an operand a primitive operation reads (an operator, a
  /// cast, a range bound, an index's key, an awaited task), read through
  /// any references to it: the checker types these operands by their
  /// referent. `need` is the operand's type with its references removed.
  [[nodiscard]] auto operand_value(const ast::expr &source, type_id need)
      -> result<ptr<expr>>;
  /// The same for an operand that the operator's trait only lends
  /// (`eq(&self, &other)`), so a `some A` in it is not taken.
  [[nodiscard]] auto lent_operand(const ast::expr &source, type_id need)
      -> result<ptr<expr>>;
  /// Whether `value` stands where a `need` is wanted with no conversion: it is
  /// one, or it does not return and so has no value to convert.
  [[nodiscard]] auto fits_as_is(const expr &value, type_id need) const -> bool;
  /// `value` made a `need` by the conversion the checker recorded at
  /// `site`. Types that differ with no record are an internal error: the
  /// emitter never decides a conversion itself.
  [[nodiscard]] auto convert(ptr<expr> value, type_id need,
                             const ast::node &site) -> result<ptr<expr>>;
  /// The conversion recorded at `site`, settled.
  [[nodiscard]] auto conversion_at(const ast::node &site) const
      -> std::optional<semantic::conversion>;
  /// Writes out one conversion of `value` to `need`.
  [[nodiscard]] auto apply_conversion(ptr<expr> value, type_id need,
                                      semantic::conversion_kind kind)
      -> result<ptr<expr>>;
  /// `value`, which must already be a `need`. For the values the emitter
  /// places itself, where the checker decided no conversion.
  [[nodiscard]] auto exactly(ptr<expr> value, type_id need)
      -> result<ptr<expr>>;
  /// A piece of text for a `str` parameter of a call the emitter makes (an
  /// interpolation's join, a `std.fmt` helper): an owned `string` piece is
  /// lent as its `str`.
  [[nodiscard]] auto text_piece(ptr<expr> value, type_id need)
      -> result<ptr<expr>>;
  [[nodiscard]] auto use_of(place from, source_span span) -> ptr<expr>;
  [[nodiscard]] auto temporary(ptr<expr> value) -> place;
  /// The part an accessor call reaches (`place_root::accessor`).
  [[nodiscard]] auto accessed(ptr<expr> called) -> place;
  /// Calls an index impl's method on the receiver and key of an index.
  using element_call = std::function<result<ptr<expr>>(
      const semantic::resolved_callee &)>;
  /// Whether reading the element of type `type` that `index` names takes it,
  /// so that it is read in place rather than copied out by `index_at`.
  [[nodiscard]] auto takes_element(const ast::index_expr &index,
                                   type_id type) const -> bool;
  /// The element `index` reads through the `at_ref` or `index_at` recorded
  /// for it. None when neither is.
  [[nodiscard]] auto element_read(const ast::index_expr &index, type_id type,
                                  const element_call &call)
      -> result<std::optional<place>>;
  /// The element `index` changes, through the `at_mut` recorded for it, or the
  /// mutable view its `view_mut` gives when that is the way to the element
  /// changed. None when neither applies.
  [[nodiscard]] auto element_to_change(const ast::index_expr &index,
                                       type_id type, place_access access)
      -> result<std::optional<place>>;
  /// The place `value` reads, or a temporary holding it.
  [[nodiscard]] auto place_from_value(ptr<expr> value) -> place;
  auto add_deref(place &p) -> void;

  // ---- calls (emit_expr.cpp) ---------------------------------------------
  /// The value of an argument the call leaves out: the default `recorded` of
  /// parameter `index` of `target`, evaluated by the caller.
  [[nodiscard]] auto
  default_argument(const callee &target, std::size_t index,
                   const ast::expr &recorded, type_id param,
                   std::optional<semantic::param_passing> passing)
      -> result<ptr<expr>>;
  /// `default_argument` without the check that the default does not need itself.
  [[nodiscard]] auto
  read_default(const callee &target, std::size_t index,
                   const ast::expr &recorded, type_id param,
                   std::optional<semantic::param_passing> passing)
      -> result<ptr<expr>>;

  /// `ident` as the argument a call gives it, when it names a value
  /// parameter of the template whose default is being built.
  [[nodiscard]] auto default_value_param(const ast::ident_expr &ident)
      -> std::optional<result<ptr<expr>>>;

  /// The value argument `given` (a constant, or a sum over this template's
  /// own value parameters) as a value of `type`.
  [[nodiscard]] auto value_argument(type_id given, type_id type,
                                    source_span span) -> result<ptr<expr>>;

  /// The template arguments recorded for a call, in this body's parameters.
  [[nodiscard]] auto recorded_args(const semantic::resolved_callee &resolved)
      -> std::vector<type_id>;
  [[nodiscard]] auto callee_of(const semantic::resolved_callee &resolved,
                               source_span span) -> result<callee>;
  /// A call through a bound (`resolved_callee::bound`): the `trait_method`
  /// callee, with the trait's signature restated under the bound's `Self`,
  /// its trait arguments and the call's own.
  [[nodiscard]] auto trait_method_callee(
      const semantic::resolved_callee &resolved, source_span span)
      -> result<callee>;
  [[nodiscard]] auto argument(const ast::expr &arg, type_id param,
                              std::optional<semantic::param_passing> passing)
      -> result<ptr<expr>>;
  [[nodiscard]] auto argument_of(const ast::expr &arg, type_id param,
                                 std::optional<semantic::param_passing> passing)
      -> result<ptr<expr>>;
  /// The checker's lending for the receiver or dispatch operand `operand`.
  [[nodiscard]] auto lending_at(const ast::expr &operand)
      -> result<semantic::lending>;
  /// A receiver or an operand of an operator, index, interpolation or loop
  /// dispatch, passed as a `param` by its lending (`lending_at`). A shared
  /// reference the operand already is, is passed on as it is.
  [[nodiscard]] auto operand_argument(const ast::expr &operand, type_id param)
      -> result<ptr<expr>>;
  [[nodiscard]] auto operand_argument_of(const ast::expr &operand,
                                         type_id param) -> result<ptr<expr>>;
  /// `operand_argument` for the operand's place `p`, by its lending.
  [[nodiscard]] auto lend_place(place p, const semantic::lending &record,
                                type_id param, source_span span)
      -> result<ptr<expr>>;
  /// `p` read through `derefs` references, then lent as `param` when that is
  /// a reference (with its mutability) or passed as it is. A type that does
  /// not come out as `param` is an internal error.
  [[nodiscard]] auto lend(place p, std::size_t derefs, type_id param,
                          source_span span) -> result<ptr<expr>>;
  /// A temporary holding the `str` that the owned `string` `p` lends
  /// (`as_str`), read through `derefs` references first.
  [[nodiscard]] auto lent_str_place(place p, std::size_t derefs,
                                    source_span span) -> result<place>;
  /// The callee value of a call through a function value of type `fn_type`
  /// (rule C4): the value of a temporary, else a lending of the place.
  [[nodiscard]] auto function_value(const ast::expr &source, type_id fn_type)
      -> result<ptr<expr>>;
  [[nodiscard]] auto call_of(const ast::call_expr &call) -> result<ptr<expr>>;
  /// The call without the value before the dot, when its method takes no
  /// `self`.
  [[nodiscard]] auto call_alone(const ast::call_expr &call)
      -> result<ptr<expr>>;
  /// Evaluates `source` for what doing so does; nothing is moved out of it.
  [[nodiscard]] auto unused_value(const ast::expr &source) -> result<ptr<expr>>;
  /// `value`, after `first` was evaluated and dropped.
  [[nodiscard]] auto in_order(ptr<expr> first, ptr<expr> value,
                              source_span span) -> ptr<expr>;
  [[nodiscard]] auto builtin_method(const ast::call_expr &call,
                                    const ast::field_expr &field)
      -> std::optional<result<ptr<expr>>>;
  [[nodiscard]] auto intrinsic_call(std::string name, type_id type,
                                    ptr_vec<expr> args,
                                    std::vector<type_id> generic_args,
                                    source_span span) -> ptr<expr>;
  [[nodiscard]] auto direct_call(callee target, ptr_vec<expr> args,
                                 source_span span) -> ptr<expr>;
  /// A call to `resolved` with `receiver` and `rest` as its arguments, in
  /// parameter order, each passed as the callee's parameter type says.
  [[nodiscard]] auto dispatch_call(const semantic::resolved_callee &resolved,
                                   const ast::expr &receiver,
                                   std::vector<const ast::expr *> rest,
                                   source_span span) -> result<ptr<expr>>;
  [[nodiscard]] auto apply_deref_steps(place p,
                                       const std::vector<semantic::deref_step>
                                           &steps,
                                       const std::vector<semantic::deref_step>
                                           &reads,
                                       source_span span) -> result<place>;

  // ---- expressions (emit_expr.cpp) ---------------------------------------
  [[nodiscard]] auto literal_of(const ast::literal_expr &lit)
      -> result<ptr<expr>>;
  [[nodiscard]] auto ident_value(const ast::ident_expr &ident)
      -> result<ptr<expr>>;
  [[nodiscard]] auto static_value(const ast::expr &ref)
      -> std::optional<result<ptr<expr>>>;
  /// Whether the read `ref` of a reified static is a fresh value of its
  /// own wherever it is read: any read in a compile-time expression. A
  /// match subject that is a whole static the match may move out of is
  /// always one (`subject_of`).
  [[nodiscard]] auto fresh_static_read(const ast::expr &ref) -> bool;
  /// The fresh value of the reified static `name` (`static_global_defs`).
  /// A borrowed part of a reified static: the global, then `steps`.
  [[nodiscard]] auto static_part_place(const ast::expr &ref,
                                       const std::vector<std::string> &steps)
      -> result<place>;
  /// The value of the part `from` of a static's global, built again; null when
  /// `from` goes through more than fields and tuple elements.
  auto static_part_value(const place &from, source_span span) -> ptr<expr>;
  [[nodiscard]] auto static_global_value(const std::string &name,
                                         source_span span) -> result<ptr<expr>>;
  // ---- compile-time syntax (emit_expr.cpp) -------------------------------
  /// A `host_call` building syntax, in compile-time code; a gap elsewhere.
  [[nodiscard]] auto host_call_of(std::string operation, const void *subject,
                                  ptr_vec<expr> args, type_id type,
                                  source_span span) -> result<ptr<expr>>;
  [[nodiscard]] auto quote_of(const ast::quote_expr &quote)
      -> result<ptr<expr>>;
  /// `expr.<name>(args...)`, a builder of quoted syntax.
  [[nodiscard]] auto fragment_builder_of(const ast::call_expr &call,
                                         std::string_view name, type_id type)
      -> result<ptr<expr>>;
  /// A read of a `static` that holds syntax (`static_fragment_refs`).
  [[nodiscard]] auto static_fragment_of(const ast::expr &ref)
      -> std::optional<result<ptr<expr>>>;
  /// The refusal of a run-time read of the `static` `ref` names, which has
  /// no run-time value.
  [[nodiscard]] auto unreadable_static(const ast::expr &ref) const
      -> std::unexpected<failure>;
  [[nodiscard]] auto binary_of(const ast::binary_expr &bin)
      -> result<ptr<expr>>;
  [[nodiscard]] auto unary_of(const ast::unary_expr &un) -> result<ptr<expr>>;
  // ---- interpolation (emit_interp.cpp) ---------------------------------
  /// `"...{x:spec}..."`: each segment rendered by its `interp_dispatches`
  /// entry through `std.fmt`'s helpers, then joined with `rt_str_concat`,
  /// as lowering builds it.
  [[nodiscard]] auto interpolation_of(const ast::interpolated_string_expr &node)
      -> result<ptr<expr>>;
  /// A call of the `std.fmt` helper the checker named for a segment
  /// (`interp_dispatch::helper`).
  [[nodiscard]] auto fmt_call(const semantic::resolved_callee &helper,
                              ptr_vec<expr> args, source_span span)
      -> result<ptr<expr>>;
  [[nodiscard]] auto format_spec_of(const ast::interp_segment &seg,
                                    source_span span) -> result<ptr<expr>>;
  [[nodiscard]] auto await_of(const ast::await_expr &awaited)
      -> result<ptr<expr>>;
  /// The task an `async def` or a task block makes, as the checker
  /// recorded it (`task_types`).
  [[nodiscard]] auto task_of(const ast::node &task)
      -> result<semantic::task_record>;
  /// `&p[i]` / `&mut p[i]` on a raw pointer: the `ptr_offset` intrinsic.
  [[nodiscard]] auto element_address(const ast::unary_expr &un, type_id type)
      -> result<ptr<expr>>;
  /// The two values written in a range; the second is null for `a..`.
  [[nodiscard]] auto range_bounds(const ast::binary_expr &range)
      -> result<std::pair<ptr<expr>, ptr<expr>>>;
  /// A range as a value: a struct of `std.traits` built from its bounds.
  [[nodiscard]] auto range_value(const ast::binary_expr &range, type_id type)
      -> result<ptr<expr>>;
  /// Whether `type` is one of the range types of `std.traits`.
  [[nodiscard]] auto is_range(type_id type) const -> bool;
  /// `xs[a..b]` on an `array`, `slice`, `slice_mut` or `str`, whose recorded
  /// type is `type`: a temporary that holds the view, made by the
  /// `range_view` intrinsic over the container and the two bounds,
  /// `range_view_inclusive` for `xs[a..=b]`, `range_view_from` for `xs[a..]`,
  /// or `range_view_by` for a range that is not written in the brackets.
  [[nodiscard]] auto range_index(const ast::index_expr &index, type_id type,
                                 place_access access) -> result<place>;
  [[nodiscard]] auto struct_of(const ast::struct_expr &literal)
      -> result<ptr<expr>>;
  [[nodiscard]] auto tuple_of(const ast::tuple_expr &tuple)
      -> result<ptr<expr>>;
  [[nodiscard]] auto array_of(const ast::array_expr &array)
      -> result<ptr<expr>>;
  /// A read of the value parameter `n` that `array_type`'s length is
  /// (`array[T, n]`), or null when the length is anything else.
  [[nodiscard]] auto value_param_length(type_id array_type) -> ptr<value_param>;
  [[nodiscard]] auto array_value(const ast::array_expr &array, type_id type)
      -> result<ptr<expr>>;
  [[nodiscard]] auto variant_of(const std::string &name, type_id type,
                                const std::vector<const ast::expr *> &args,
                                source_span span) -> result<ptr<expr>>;
  [[nodiscard]] auto function_ref_of(const semantic::resolved_callee &resolved,
                                     source_span span) -> result<ptr<expr>>;
  [[nodiscard]] auto where_of(const ast::where_expr &where)
      -> result<ptr<expr>>;
  [[nodiscard]] auto ordering_to_bool(ptr<expr> ordering, ast::binary_op op,
                                      source_span span) -> result<ptr<expr>>;
  [[nodiscard]] auto variant_index(type_id type, std::string_view name,
                                   source_span span) -> result<std::size_t>;
  [[nodiscard]] auto bool_literal(bool value, source_span span) -> ptr<expr>;

  // ---- statements (emit_stmt.cpp) ----------------------------------------
  /// `stmts` as a block of type `type`. A non-unit block takes its last
  /// expression statement, or a trailing `if`/`match`, as its result.
  /// The block's key is `key_of(&stmts)`, the key of its scope.
  [[nodiscard]] auto block_of(const std::vector<ast::ptr<ast::node>> &stmts,
                              source_span span, type_id type)
      -> result<ptr<block>>;
  /// `block_of` for statements that are not a whole AST block (the rest of
  /// one after a `let ... else`): the block is no scope of its own.
  [[nodiscard]] auto block_from(std::span<const ast::ptr<ast::node>> stmts,
                                source_span span, type_id type,
                                const void *key) -> result<ptr<block>>;
  /// Appends `node`'s statements to `out`. A destructuring `let` is handled
  /// by `block_of`, which hands it the rest of its block.
  auto stmt_into(const ast::node &node, ptr_vec<stmt> &out) -> result<void>;
  [[nodiscard]] auto if_of(const std::vector<ast::if_branch> &branches,
                           const std::vector<ast::ptr<ast::node>> &else_body,
                           std::size_t index, source_span span, type_id type)
      -> result<ptr<expr>>;
  [[nodiscard]] auto expr_stmt_of(ptr<expr> value, source_span span)
      -> ptr<stmt>;
  auto assign_into(const ast::assign_stmt &assign, ptr_vec<stmt> &out)
      -> result<void>;
  /// What `op=` does to the old value of its target: a builtin operator, or
  /// the operator's method (`compound_dispatches`), with its other operand.
  struct compound_operation {
    type_id type = k_unknown_type; ///< The target's, and the result's.
    ast::binary_op binary;         ///< Read only without a `method`.
    std::optional<callee> method;
    ptr<expr> operand;
  };
  [[nodiscard]] auto compound_operation_of(const ast::assign_stmt &assign,
                                           type_id target_type)
      -> result<compound_operation>;
  /// `current op operand`.
  [[nodiscard]] auto compound_value(const ast::assign_stmt &assign,
                                    compound_operation operation,
                                    place current, ptr<expr> operand)
      -> result<ptr<expr>>;
  /// `v[i] = x`, or `v[i] op= x` on a type with no `index_mut` impl, through
  /// `set_at`.
  auto index_set_into(const ast::assign_stmt &assign,
                      const ast::index_expr &index,
                      const semantic::resolved_callee &set_at,
                      ptr_vec<stmt> &out) -> result<void>;
  /// Binds the value of an assignment, so that it is evaluated here.
  auto bind_value(ptr<expr> &value, ptr_vec<stmt> &out) -> void;
  /// `p`, whose own operands are bound, as a place that is only read: an
  /// accessor's call becomes the one that lends the same part with a `&`
  /// (`at_ref` for `at_mut`). None when the type has no such method, or a key
  /// is not `copy`.
  [[nodiscard]] auto read_copy(const place &p) -> result<std::optional<place>>;
  /// Appends a copy of the first `steps` steps of `p` to `copy`.
  auto copy_steps(const place &p, std::size_t steps, place &copy) -> void;
  /// Whether `source` gives one value however often it is evaluated: a
  /// literal, or a read of a local that never changes.
  [[nodiscard]] auto is_fixed(const expr &source) const -> bool;
  /// Appends `let name = value` to `out`, and gives the local's place.
  auto bind_part(std::string name, ptr<expr> value, source_span span,
                 ptr_vec<stmt> &out) -> place;
  /// Binds a subscript or a key that is not fixed. `locals_change` says
  /// whether what is evaluated between its uses may assign a `var`.
  auto bind_operand(ptr<expr> &operand, bool locals_change,
                    ptr_vec<stmt> &out) -> void;
  /// Binds each part of `target` that evaluating it again could repeat or
  /// change: a temporary root and each subscript that is not fixed. The parts
  /// are bound in the order they are written. An accessor's own operands are
  /// bound, and the call is left as the root.
  auto bind_impure_parts(place &target, bool locals_change, source_span span,
                         ptr_vec<stmt> &out) -> void;
  /// The place an accessor's call lends or passes on, which holds what it
  /// reaches. Null when `p` does not start at an accessor.
  [[nodiscard]] static auto accessor_receiver(const place &p) -> place *;
  auto bind_root(place &target, source_span span, ptr_vec<stmt> &out) -> void;
  /// Whether writing `target` may drop the value it holds. What a raw pointer
  /// points at is not dropped by a write.
  [[nodiscard]] auto replaces_owned(const place &target) const -> bool;
  /// Makes `target` a place that can be named again (`pure_copy`) and that is
  /// evaluated once: its parts, then `value`, then its accessors. Gives the
  /// places `target` is inside whose types have an invariant, innermost
  /// first, so that no borrow by an accessor is used after what it borrows.
  [[nodiscard]] auto fix_target(place &target, bool whole, ptr<expr> &value,
                                source_span span, ptr_vec<stmt> &out)
      -> std::vector<place>;
  auto bind_accessors(place &target, bool whole, source_span span,
                      ptr_vec<stmt> &out, std::vector<place> &checked) -> void;
  /// A copy of `p`, whose root is not a temporary and whose subscripts are
  /// literals or locals (`fix_target`).
  [[nodiscard]] auto pure_copy(const place &p) -> place;
  /// The same, of what `p`'s first `steps` steps reach.
  [[nodiscard]] auto pure_copy(const place &p, std::size_t steps) -> place;
  /// Whether `let` needs a `match` (a destructuring pattern or an `else`).
  [[nodiscard]] static auto is_pattern_let(const ast::node &node) -> bool;

  // ---- patterns (emit_pattern.cpp) ---------------------------------------
  [[nodiscard]] auto match_of(const ast::expr &subject,
                              const std::vector<ast::match_arm> &arms,
                              source_span span, type_id type)
      -> result<ptr<expr>>;
  /// What rule A2 and P4 say about a place, from its root and path: whether
  /// it could be moved out of, whether it is writable, and whether it was
  /// reached through a reference.
  struct access_state {
    bool movable = true;
    bool writable = false;
    bool through_ref = false;
  };
  [[nodiscard]] auto access_of(const place &p) const -> access_state;
  /// `state` after `step`, taken from a part of type `before`.
  auto walk_access(access_state &state, type_id before,
                   const projection &step) const -> void;
  /// What a pattern's bindings share: the names already given symbols in
  /// this arm (every `|` alternative binds the same symbols), and the access
  /// to the subject's place.
  struct binding_context {
    std::unordered_map<std::string, symbol_id> symbols;
    access_state subject_access;
    type_id subject_type = k_unknown_type;
    /// The `deref` steps `subject_of` added (`match_expr::subject_derefs`).
    std::size_t subject_derefs = 0;
    /// A destructuring parameter's pattern: a by-value parameter is always
    /// mutable, so every name it binds is too.
    bool parameter = false;
    /// The pattern being built is below a `&` pattern, whose names copy the
    /// `copy` parts of what the reference points at.
    bool below_ref = false;
    /// The pattern being built can match no value: it lists other than the
    /// number of elements the array has. Only an instance of a function that
    /// is generic over the length has such a pattern.
    bool impossible = false;
  };
  /// One arm alternative for `pattern` against a subject of type `subject`.
  [[nodiscard]] auto alternative_of(const ast::node &pattern, type_id subject,
                                    binding_context &context)
      -> result<pattern_alternative>;
  /// The arm alternatives of the pattern `build` builds, in any position: the
  /// product of the choices at each `|` that binds names, in source order. A
  /// `|` that binds none is a test like any other (`any_of`) and multiplies
  /// nothing. Empty when the pattern can match no value.
  using alternative_builder = std::function<result<pattern_alternative>()>;
  [[nodiscard]] auto alternatives_from(const alternative_builder &build,
                                       binding_context &context,
                                       source_span span)
      -> result<std::vector<pattern_alternative>>;
  /// `alternatives_from` for `pattern` against a subject of type `subject`.
  [[nodiscard]] auto alternatives_of(const ast::node &pattern, type_id subject,
                                     binding_context &context)
      -> result<std::vector<pattern_alternative>>;
  /// `subject` matched by `_`, for a form whose own pattern can match no
  /// value: `otherwise` runs, and what the pattern would have taken is
  /// dropped. `pattern` gives the `_` its key.
  [[nodiscard]] auto unmatched(place subject, const ast::expr &written,
                               const binding_context &context,
                               ptr<block> otherwise, const ast::node &pattern,
                               type_id type) -> ptr<match_expr>;
  /// The choices made at the `|`s of the alternative being built
  /// (`alternatives_from`): the alternative taken at each `|` met so far,
  /// and the `|`s this build met, in source order, with their sizes.
  struct or_choices {
    std::unordered_map<const ast::node *, std::size_t> taken;
    std::vector<std::pair<const ast::node *, std::size_t>> met;
  };
  /// The literal a pattern compares a value of type `type` with: `spelling`,
  /// or its negation. The checker has made sure that it fits.
  [[nodiscard]] auto tested_literal(type_id type, token_kind token,
                                    std::string_view spelling, bool negated,
                                    source_span span) const -> ptr<literal>;
  /// The test for `pattern` against the part at `path`, of type `type`.
  [[nodiscard]] auto test_of(const ast::node &pattern, type_id type,
                             const std::vector<projection> &path,
                             binding_context &context,
                             std::vector<pattern_binding> &bindings)
      -> result<pattern_test>;
  /// `test` as an array test of `elements`, each the element at its
  /// position.
  [[nodiscard]] auto array_test_of(
      const std::vector<ast::ptr<ast::pattern>> &elements,
      const std::vector<projection> &path, binding_context &context,
      std::vector<pattern_binding> &bindings, pattern_test test,
      source_span span) -> result<pattern_test>;
  /// A binding of the part at `path` under `name`.
  [[nodiscard]] auto binding_of(const std::string &name, const void *key,
                                bool is_mut, type_id type,
                                const std::vector<projection> &path,
                                source_span span, binding_context &context)
      -> pattern_binding;
  /// The subject of a matching form, dereferenced to the value it names.
  [[nodiscard]] auto subject_of(const ast::expr &subject,
                                binding_context &context) -> result<place>;
  /// An arm for `alternatives`, with `body` built in a scope holding their
  /// bindings. `pattern` is the AST pattern the arm matches, which gives
  /// the arm its key (`match_arm::key`) and its `disjoint` fact; null for
  /// an arm the elaboration made up.
  [[nodiscard]] auto
  arm_of(std::vector<pattern_alternative> alternatives,
         const ast::expr *guard,
         const std::function<result<ptr<block>>()> &body, source_span span,
         const ast::node *pattern) -> result<match_arm>;
  /// An arm that matches anything and runs `body`.
  [[nodiscard]] auto fallback_arm(type_id subject, ptr<block> body,
                                  source_span span) -> match_arm;
  [[nodiscard]] auto if_let_of(const std::vector<ast::if_branch> &branches,
                               const std::vector<ast::ptr<ast::node>> &else_body,
                               std::size_t index, source_span span,
                               type_id type) -> result<ptr<expr>>;
  [[nodiscard]] auto while_let_of(const ast::while_stmt &loop)
      -> result<ptr<stmt>>;
  /// A destructuring `let` or `let ... else`. `rest` are the statements
  /// after it in its block; they move into the matching arm, a block keyed
  /// `scope_key` like the block they came from.
  [[nodiscard]] auto let_pattern_of(const ast::let_stmt &let,
                                    std::span<const ast::ptr<ast::node>> rest,
                                    source_span block_span, type_id block_type,
                                    const void *scope_key)
      -> result<ptr<expr>>;
  [[nodiscard]] auto or_else_of(const ast::or_else_expr &or_else)
      -> result<ptr<expr>>;
  [[nodiscard]] auto try_of(const ast::try_expr &try_expr)
      -> result<ptr<expr>>;
  /// Declares `bindings` in the current scope.
  auto bind_all(const std::vector<pattern_binding> &bindings) -> void;

  // ---- loops (emit_loop.cpp) ---------------------------------------------
  /// Builds a loop body in the scope of the loop variables' bindings.
  using loop_body = std::function<result<ptr<block>>()>;
  /// A `let` of a synthesized local, declared in the current scope.
  [[nodiscard]] auto let_of(std::string name, type_id type, bool is_mut,
                            ptr<expr> value, source_span span) -> ptr<let>;
  [[nodiscard]] auto read_local(const let &bound, source_span span)
      -> ptr<expr>;
  [[nodiscard]] auto int_literal(std::uint64_t value, type_id type,
                                 source_span span) -> ptr<expr>;
  /// The test for a loop head's patterns (one pattern, or the elements of a
  /// tuple for `for k, v in ...`) against the part at `path`.
  [[nodiscard]] auto head_test(std::span<const ast::node *const> patterns,
                               type_id type,
                               const std::vector<projection> &path,
                               binding_context &context,
                               std::vector<pattern_binding> &bindings)
      -> result<pattern_test>;
  /// `match element: patterns => body`, one arm.
  [[nodiscard]] auto bind_element(place element,
                                  std::span<const ast::node *const> patterns,
                                  const loop_body &body, source_span span)
      -> result<ptr<expr>>;
  /// `while_loop{null, match next: @some(patterns) => body, _ => break}`.
  /// With `copied`, `next` yields `&element_type` and the patterns bind the
  /// element it refers to, by copy (`iterator_loop_dispatch::copy_elements`).
  [[nodiscard]] auto next_loop(ptr<expr> next, type_id element_type,
                               std::span<const ast::node *const> patterns,
                               const loop_body &body, source_span span,
                               bool copied = false)
      -> result<ptr<stmt>>;
  /// `while counter < bound: body`, stepping `counter` by one.
  [[nodiscard]] auto counting_loop(const let &counter, ptr<expr> bound,
                                   ptr<block> body, source_span span)
      -> ptr<while_loop>;
  /// The loop over `counter..=last`. It ends once `last` has been given,
  /// without a step past it, since `last` may be the largest value of its
  /// type: `let mut more = counter <= last; while more: body`, whose step is
  /// `more = counter < last; if more: counter += 1`.
  [[nodiscard]] auto closed_counting_loop(const let &counter, const let &last,
                                          ptr<block> body, source_span span)
      -> std::pair<ptr<let>, ptr<while_loop>>;
  /// The `len` intrinsic of a builtin container.
  [[nodiscard]] auto container_len(place container, source_span span)
      -> result<ptr<expr>>;
  /// One loop over `iterable` binding `patterns`, as a unit block holding
  /// the loop state and the `while_loop`. `dispatch` is the iterator record
  /// when the checker left one. `handle_key` (the loop's `iterable` member)
  /// keys the block and the iterator the loop holds; `loop_key` (the `for`
  /// statement or comprehension clause) keys the `while_loop`.
  [[nodiscard]] auto loop_of(const ast::expr &iterable,
                             std::span<const ast::node *const> patterns,
                             const semantic::iterator_loop_dispatch *dispatch,
                             const loop_body &body, source_span span,
                             const void *handle_key, const void *loop_key)
      -> result<ptr<expr>>;
  [[nodiscard]] auto guarded_body(const ast::expr *guard,
                                  const std::vector<ast::ptr<ast::node>> &stmts,
                                  source_span span) -> result<ptr<block>>;
  [[nodiscard]] auto for_of(const ast::for_stmt &loop) -> result<ptr<stmt>>;
  /// A call of a recorded `list[T]::new`/`push`, its arguments made to fit.
  [[nodiscard]] auto list_builder_call(const semantic::resolved_callee &resolved,
                                       ptr_vec<expr> args, source_span span)
      -> result<ptr<expr>>;
  [[nodiscard]] auto push_onto(const let &acc,
                               const semantic::comprehension_dispatch &dispatch,
                               ptr<expr> value, source_span span)
      -> result<ptr<stmt>>;
  [[nodiscard]] auto comprehension_of(const ast::for_expr &comprehension)
      -> result<ptr<expr>>;
  [[nodiscard]] auto runtime_fill_of(const ast::array_expr &array,
                                     const semantic::comprehension_dispatch
                                         &dispatch) -> result<ptr<expr>>;

  // ---- contracts and invariants (emit_contract.cpp) -----------------------
  [[nodiscard]] auto contract_check_of(const ast::expr &condition,
                                       std::string message, source_span span,
                                       contract_check::clause kind)
      -> result<ptr<stmt>>;
  /// The checks of the current function's run-time postconditions.
  auto post_checks_into(ptr_vec<stmt> &out) -> result<void>;
  /// `return value`, through the postconditions when there are any:
  /// `{ let return = value; <checks>; return return }`.
  /// `origin` is the AST node whose key the `return` jump carries.
  [[nodiscard]] auto return_of(ptr<expr> value, source_span span,
                               const void *origin = nullptr)
      -> result<ptr<stmt>>;
  /// Puts `decl`'s run-time preconditions first in `body`, and its
  /// postconditions on the exit by the body's end.
  auto contracts_into(const ast::func_decl &decl, block &body) -> result<void>;
  [[nodiscard]] auto invariant_of(type_id type) const -> const ast::expr *;
  /// `let self = self_value` and the check of `invariant` against it.
  [[nodiscard]] auto invariant_check_of(const ast::expr &invariant,
                                        ptr<expr> self_value, source_span span,
                                        ptr_vec<stmt> &out)
      -> result<symbol_id>;
  /// `value`, checked against its type's invariant when it has one:
  /// `{ let self = value; <check>; self }`.
  [[nodiscard]] auto checked_construction(ptr<expr> value) -> result<ptr<expr>>;
  /// The type `p` has after its first `steps` steps.
  [[nodiscard]] static auto type_after(const place &p, std::size_t steps)
      -> type_id;
  /// Whether `p` is a part of a value whose type has an invariant, however
  /// deep: a value the path goes through, or one an accessor starts from.
  /// `whole` counts `p` itself, for a place whose own parts are written.
  [[nodiscard]] auto inside_invariant(const place &p, bool whole) const -> bool;
  /// The check of each object's invariant against a borrow of it, after a
  /// write inside them (`fix_target`).
  auto invariant_checks_into(std::vector<place> objects, source_span span,
                             ptr_vec<stmt> &out) -> result<void>;

  // ---- the ends of borrows (emit_guard.cpp) -------------------------------
  /// Marks a borrow an assignment makes to reach its target: the assignment
  /// checks the objects around the target itself.
  static auto mark_checked(expr &receiver) -> void;
  /// Gives each `&mut` borrow in `made`, and each writable name a pattern
  /// gives to a part, the invariant checks of the objects around it
  /// (`borrow_guard`).
  auto guard_borrows(function &made) -> result<void>;
  auto guard_node(node &at, std::uint32_t &next) -> result<void>;
  /// The guards of the part reached by `p` and then `rest` (the path of a
  /// pattern's binding, or nothing). `whole` counts the part itself.
  auto guards_of(const place &p, std::span<const projection> rest, bool whole,
                 source_span span, std::uint32_t &next)
      -> result<ptr_vec<borrow_guard>>;
  /// One of them, whose object is `object` as `by` names it.
  auto guard_of(borrow_guard::naming by, const place &p,
                std::span<const projection> rest, std::size_t steps,
                type_id type, source_span span) -> result<ptr<borrow_guard>>;
  /// The last step of building `made`: its guards, and a key for each node
  /// that needs one.
  auto finish(function &made) -> result<void>;

  // ---- node keys (emit_stmt.cpp) ------------------------------------------
  /// The key of the core node built for AST node `source` (`node::key`);
  /// `none` for null. Each AST node has one key in a function, so the nodes
  /// that play its role for drops share it, except inside an unrolled
  /// `static for` iteration: the iteration's frame gives each node it has
  /// not met outside the iteration a key of the iteration's own.
  [[nodiscard]] auto key_of(const void *source) -> node_key;
  /// A key for a node no AST node stands for (a task block's capture).
  [[nodiscard]] auto fresh_key() -> node_key;

  // ---- static if / static for (emit_static.cpp) ---------------------------
  /// The value the checker folded `source` to in the current `static for`
  /// iteration, unless a local shadows the binding it reads.
  [[nodiscard]] auto static_fold(const ast::expr &source) const
      -> const semantic::reified_value *;
  /// The branch a `static if` takes: the current iteration's decision when
  /// it reads the loop bindings, else `static_if_taken_branch`.
  [[nodiscard]] auto static_if_taken(const ast::static_decl &decl)
      -> result<bool>;
  /// The same, or `nullopt` when only an instance of the template decides.
  [[nodiscard]] auto known_static_if(const ast::static_decl &decl) const
      -> std::optional<bool>;
  /// One unrolled iteration: a block of a `let` per binding with a run-time
  /// form, then `body` built with the iteration's folds and decisions. The
  /// iteration is built in a key frame of its own (`key_of`), so the copies
  /// of one body do not share keys. `source` is what `body` builds.
  [[nodiscard]] auto
  iteration_of(const semantic::static_for_iteration &iteration,
               source_span span, std::vector<const ast::node *> source,
               const std::function<result<ptr<expr>>()> &body)
      -> result<ptr<expr>>;
  auto static_for_block_into(const ast::static_decl &decl, ptr_vec<stmt> &out)
      -> result<void>;
  /// An inline `static for`: the list lowering builds with the recorded
  /// `new`/`push` pair, from the recorded elements or iterations.
  [[nodiscard]] auto static_for_inline_of(const ast::static_decl &decl)
      -> result<ptr<expr>>;
  /// A `static` statement in a body: assertion, `static if`, `static for`.
  auto static_decl_into(const ast::static_decl &decl, ptr_vec<stmt> &out)
      -> result<void>;
  /// A `static` statement as the value of a block of type `type`; none when
  /// the form has no value.
  [[nodiscard]] auto static_tail_of(const ast::static_decl &decl, type_id type)
      -> std::optional<result<ptr<expr>>>;

  // ---- scopes -------------------------------------------------------------
  struct local_info {
    symbol_id symbol = semantic::k_invalid_symbol_id;
    type_id type = k_unknown_type;
    /// A place rooted here is writable (P4).
    bool writable = false;
    /// The name is another place (an `alias` binding or a borrowed
    /// capture), so nothing moves out of it (A2).
    bool pinned = false;
    /// As `expr::hides_copy()`, for the value it names.
    bool hides_copy = false;
  };
  auto push_scope() -> void { scopes_.emplace_back(); }
  auto pop_scope() -> void { scopes_.pop_back(); }
  auto declare(const std::string &name, type_id type, bool writable = false,
               bool pinned = false) -> symbol_id;
  /// The local `name` names. Found outside a lambda being built, it is
  /// captured into each lambda it crosses.
  [[nodiscard]] auto lookup(const std::string &name)
      -> std::optional<local_info>;
  [[nodiscard]] auto mint() -> symbol_id { return next_symbol_++; }

  // ---- concurrency (emit_task.cpp) ---------------------------------------
  /// A crew whose body is being built: `crew_end` runs on every exit from it.
  struct open_crew {
    symbol_id symbol = 0;
    std::string name;
  };
  /// `task_block(fn() -> declared: body)`, the task an `async:` or `on(...)`
  /// block makes; its captures are the `task_capture` records under `key`.
  [[nodiscard]] auto task_block_of(const ast::expr &key,
                                   const std::vector<ast::ptr<ast::node>> &body,
                                   source_span span) -> result<ptr<expr>>;
  /// `on_cpu(task)` or `on_io(task)` typed `task_type`, the task made from
  /// the sender or body.
  [[nodiscard]] auto on_task_of(const ast::on_expr &on, type_id task_type)
      -> result<ptr<expr>>;
  /// `await` of `par`, `race` or `on(...)`; nullopt for any other operand.
  [[nodiscard]] auto await_task_form(const ast::await_expr &awaited)
      -> std::optional<result<ptr<expr>>>;
  /// `{ let name = crew_new(); body; crew_end(name) }`.
  /// `key` is the crew statement or expression.
  [[nodiscard]] auto crew_of(const void *key, const std::string &name,
                             const std::vector<ast::ptr<ast::node>> &body,
                             source_span span, type_id type)
      -> result<ptr<expr>>;
  [[nodiscard]] auto crew_end_of(const open_crew &crew, source_span span)
      -> ptr<stmt>;
  /// `crew_end` for each crew a jump leaves: all of them for a `return`,
  /// those inside the innermost loop for `break` and `continue`.
  auto crew_exits_into(bool loop_exit, source_span span, ptr_vec<stmt> &out)
      -> void;
  /// `spawn`, `get` and `errors` on a task or crew; nullopt for others.
  [[nodiscard]] auto task_method(const ast::call_expr &call,
                                 const ast::field_expr &field, type_id type)
      -> std::optional<result<ptr<expr>>>;
  std::vector<open_crew> open_crews_;
  std::size_t crews_outside_loop_ = 0;

  // ---- lambdas (emit_lambda.cpp) -----------------------------------------
  /// A lambda being built: where its scopes start, and the captures made so
  /// far. A name looked up from inside it and found below `scope_base` is
  /// captured, with a fresh symbol, the first time it is used (rule E10).
  struct lambda_frame {
    /// Null for a task block, whose captures `task_key` names.
    const ast::lambda_expr *source = nullptr;
    const void *task_key = nullptr;
    std::size_t scope_base = 0;
    std::vector<capture> captures;
    /// A name the body uses that its written capture list does not hold.
    std::optional<std::string> unlisted;
  };
  /// What makes `lambda` a copy of a generic lambda, if it is one.
  [[nodiscard]] auto generic_copy_of(const ast::lambda_expr &lambda)
      -> std::optional<semantic::generic_lambda_copy>;
  [[nodiscard]] auto lambda_of(const ast::lambda_expr &lambda)
      -> result<ptr<expr>>;
  /// Captures `outer` (found outside `frame`) into `frame` as `name`.
  auto capture_into(lambda_frame &frame, const std::string &name,
                    const local_info &outer) -> local_info;
  [[nodiscard]] auto capture_mode_of(const lambda_frame &frame,
                                     const std::string &name, type_id type,
                                     bool hides_copy) -> capture::mode;
  /// Decides each capture `capture_mode_of` left as a provisional move
  /// from what the built body does with it: moved when the body consumes
  /// it, else borrowed (mutably, for a lambda whose body changes it).
  auto settle_captures(lambda &made, bool task) const -> void;
  /// `let f = <generic lambda>`: one local per copy the checker made.
  [[nodiscard]] auto generic_lambda_let(const ast::let_stmt &let,
                                        const ast::lambda_expr &written,
                                        ptr_vec<stmt> &out) -> result<void>;
  /// The copies of the generic lambda `written` that the code being built
  /// uses, in the order the checker made them. The checker makes one copy
  /// per use as written; one iteration of a `static for`, or one instance of
  /// a template, holds only the uses its `static if`s keep.
  [[nodiscard]] auto copies_in_use(const ast::lambda_expr &written)
      -> std::vector<const ast::lambda_expr *>;
  /// Adds the copies `node` uses, as it will be built, to `lambda_uses_`.
  auto note_lambda_uses(const ast::node &node) -> void;
  /// The local name a use of a generic lambda's copy is declared under.
  [[nodiscard]] static auto copy_name(const std::string &name,
                                      const ast::lambda_expr &copy)
      -> std::string;


  /// Whether contracts and invariants are checked at run time
  /// (`emit_options::contract_checks`).
  bool contract_checks_ = true;
  const emit_source &src_;
  /// The code runs only while compiling (`emit_options::compile_time`).
  bool compile_time_ = false;
  /// Building a compile-time expression's function: every read of a
  /// reified static is a fresh value, as the old lowerer makes it.
  bool fresh_static_reads_ = false;
  std::string module_name_;
  std::vector<std::unordered_map<std::string, local_info>> scopes_;
  /// Set while `alternatives_of` builds an alternative; a nested `|` met
  /// with none set is outside a matching form's arm.
  or_choices *or_choices_ = nullptr;
  std::vector<lambda_frame> lambdas_;
  /// `function::has_captures`.
  bool has_captures_ = false;
  const ast::func_decl *decl_ = nullptr;
  /// Each generic lambda's name, to the local names of its copies.
  std::unordered_map<std::string, std::vector<std::string>>
      generic_lambda_names_;
  /// What is being built, as written: the function's body, or the innermost
  /// `static for` iteration's. A use of a local declared in it is in it.
  std::vector<const ast::node *> built_source_;
  /// The generic lambda copies used in `built_source_`, once asked for.
  std::optional<std::unordered_set<const ast::lambda_expr *>> lambda_uses_;
  /// The `static for` iterations being built, innermost last, and the
  /// folded reads of the innermost.
  std::vector<const semantic::static_for_iteration *> static_frames_;
  const std::unordered_map<const ast::expr *, semantic::reified_value>
      *static_folds_ = nullptr;
  /// The keys given so far (`key_of`), by the AST node each was given for:
  /// the function's, then one frame per unrolled `static for` iteration
  /// being built, innermost last.
  std::vector<std::unordered_map<const void *, node_key>> key_frames_{1};
  std::uint32_t next_key_ = 1;
  /// The run-time postconditions of the function being built; empty
  /// inside a lambda.
  std::vector<const ast::contract_clause *> post_contracts_;
  /// The parameters open in a template's body; empty otherwise.
  std::vector<type_id> generic_params_;
  /// What reads the part that an accessor's call (`place_root::accessor`)
  /// gives to be changed: `at_ref` for `at_mut`, `deref` for `deref_mut`.
  std::unordered_map<const expr *, semantic::resolved_callee> accessor_reads_;
  std::unordered_set<type_id> open_params_;
  /// An implicit generic's leaves, settled, and the type parameter standing
  /// for each (`implicit_signature::open_params`): `settle` reads each leaf
  /// as its parameter.
  /// While a callee's default is built (`default_argument`), it maps the
  /// callee's parameters to the call's arguments instead.
  semantic::detail::instance_subst implicit_leaves_;
  /// A default value of a template being built at a call in another
  /// template: the callee's parameters, the call's arguments for them, and
  /// how many scopes of this body are open around it. The default sees none
  /// of those.
  struct default_value_scope {
    std::vector<type_id> params;
    std::vector<type_id> args;
    std::size_t depth = 0;
  };
  std::optional<default_value_scope> default_scope_;
  /// The defaults being read, outermost first.
  std::vector<const ast::expr *> defaults_being_read_;
  /// The parameters that bounds limit to builtin types in this function.
  std::vector<generic_domain> domains_;
  /// The parameters known to be `copy` here and not in every body: those of
  /// the function's own bounds, then of the `static_if` arms being built.
  std::vector<type_id> copy_params_;
  /// The narrower domains of the `static_if` arms being built, innermost
  /// last.
  std::vector<std::pair<type_id, std::vector<type_id>>> arm_domains_;

  /// Whether `a` and `b` are one type here. Inside a `static if` arm, a
  /// parameter that can only be one type is that type, so an expression can
  /// be an `int64` where its place is a `T.item`.
  [[nodiscard]] auto same_here(type_id a, type_id b) const -> bool;
  const template_table *templates_ = nullptr;
  symbol_id next_symbol_ = 1;
  type_id body_type_ = k_unknown_type;
  type_id yield_type_ = k_unknown_type;
  std::unordered_map<const ast::func_decl *, signature> signatures_;
};

[[nodiscard]] inline auto fail(std::string construct, std::string detail,
                               source_span span) -> std::unexpected<failure> {
  return std::unexpected(failure{.construct = std::move(construct),
                                 .detail = std::move(detail),
                                 .span = span});
}

/// A failure for a feature the compiler does not build yet.
[[nodiscard]] inline auto fail_unbuilt(unbuilt feature, source_span span)
    -> std::unexpected<failure> {
  return std::unexpected(
      failure{.construct = std::string(describe(feature).what),
              .detail = "not supported yet",
              .span = span,
              .feature = feature});
}

/// The AST node kind's name, for a gap named after it.
[[nodiscard]] auto kind_name(ast::node_kind kind) -> std::string;

template <typename T, typename... Args>
[[nodiscard]] auto make_node(Args &&...args) -> ptr<T> {
  return std::make_unique<T>(std::forward<Args>(args)...);
}

} // namespace cinder::core

/// Unwraps a `result`, returning its failure from the enclosing function.
#define CORE_TRY(var, expr)                                                    \
  auto var##_result = (expr);                                                  \
  if (!var##_result.has_value()) {                                             \
    return std::unexpected(std::move(var##_result.error()));                   \
  }                                                                            \
  auto var = std::move(*var##_result)

/// Returns a `result<void>`'s failure from the enclosing function.
#define CORE_CHECK(expr)                                                       \
  do {                                                                         \
    auto core_check_result = (expr);                                           \
    if (!core_check_result.has_value()) {                                      \
      return std::unexpected(std::move(core_check_result.error()));            \
    }                                                                          \
  } while (false)
