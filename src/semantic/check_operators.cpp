#include "checker.h"
#include "src/parser/ast_traversal.h"
#include "src/util/integer_literal.h"

namespace cinder::semantic::detail {

// ==========================================================================
//  Literals
// ==========================================================================

/// Reports an error when an integer literal's value does not fit in its
/// target builtin type's range (a no-op for non-integer or non-builtin
/// targets, or when the literal's value could not be parsed). When
/// `negated` is set, the literal is the operand of a unary `-` that will
/// be applied to it: an unsigned target has no such value, and a signed
/// target's range extends one further (a
/// signed type's magnitude of its minimum value is one more than its
/// maximum, e.g. `int8` allows magnitude 128 here for `-128`).
auto checker::check_integer_fit(const ast::literal_expr &lit, type_id target,
                                bool negated) -> void {
  const auto &entry = session_.types_.entry(target);
  if (entry.kind != type_kind::builtin_kind) {
    return;
  }
  auto max_value = integer_max_value(entry.name);
  if (!max_value.has_value()) {
    return;
  }
  if (negated && !is_signed_integer_name(entry.name)) {
    report_negated_unsigned(lit.span, target, lit.value);
    return;
  }
  const auto is_negative_min = negated;
  if (is_negative_min) {
    *max_value += 1;
  }
  const auto value = util::parse_integer_literal_wide(lit.value);
  if (value.has_value() && *value <= *max_value) {
    return;
  }
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("integer literal `{}{}` does not fit in `{}`",
                             negated ? "-" : "", lit.value, entry.name),
                 file_.file_id_);
  diag.with_label(lit.span, std::format("too large for `{}`", entry.name));
  if (is_negative_min) {
    diag.with_note(std::format("the most negative `{}` value is -{}",
                               entry.name,
                               util::format_wide_decimal(*max_value)));
  } else {
    diag.with_note(std::format("the largest `{}` value is {}", entry.name,
                               util::format_wide_decimal(*max_value)));
  }
  diag.with_help("Use a wider integer type, or reduce the value.");
  emit_diag(diag);
  mark_error();
}

auto checker::is_unsigned_integer(type_id id) const -> bool {
  const auto shape = session_.types_.strip_refinement(id);
  return session_.types_.is_integer(shape) &&
         !is_signed_integer_name(session_.types_.entry(shape).name);
}

auto checker::report_negated_unsigned(source_span span, type_id operand,
                                      std::string_view literal) -> void {
  const auto shown = session_.types_.display(operand);
  const auto signed_name = signed_type_for(
      session_.types_.entry(session_.types_.strip_refinement(operand)).name);
  if (!literal.empty()) {
    error_with_help(
        span, std::format("`-{}` cannot be a `{}`", literal, shown),
        std::format("a `{}` is never below zero", shown),
        std::format("Use a signed type, like `{}`, for a number that may be "
                    "negative.",
                    signed_name));
    return;
  }
  error_with_help(
      span, std::format("unary `-` is not defined for `{}`", shown),
      std::format("a `{}` is never below zero, so it has no negative", shown),
      std::format("Convert it to a signed type first, like `-{}(...)`.",
                  signed_name));
}

auto checker::default_number(type_id open) -> type_id {
  return session_.types_.builtin(leaf_ctxt_.is_open_float(open) ? "float64"
                                                                : "int32");
}

auto checker::open_number_takes(type_id open, type_id type) -> bool {
  return leaf_ctxt_.is_open_float(open) ? session_.types_.is_float(type)
                                        : session_.types_.is_numeric(type);
}

auto checker::settle_as_integer(type_id type) -> type_id {
  return leaf_ctxt_.is_open_float(type) ? demand(type) : type;
}

/// A number literal nothing has yet said the type of.
///
/// Before it, this returned
/// `int32` on the spot — a decision made at the leaf, from no evidence,
/// and irrevocable. `int32` is usually right, which is exactly what made
/// it expensive: every place it was wrong became its own repair.
///
/// Now the literal mints a leaf and raises a `defaulting` obligation whose
/// candidate is `int32`. Real constraints — a later argument, a return, an
/// annotated binding — reach `type_mismatch` and solve it. `int32` is
/// applied only once the fixpoint has stalled, which is the whole meaning
/// of "last resort" and the reason the rule is now visible in a diagnostic
/// rather than implicit in the order the checker happened to walk.
///
/// A float literal is the same with `float64`, and its leaf takes only a
/// floating-point type.
///
/// Only when `expected` says *nothing*. An expected type that is wrong for
/// the literal (a struct, say) is still evidence — it is the mistake about
/// to be reported — so it keeps the old answer and the old message.
auto checker::open_number_literal(const ast::literal_expr &lit,
                                  type_id expected, bool negated) -> type_id {
  const auto is_float = lit.lit_kind == token_kind::float_lit;
  const auto fallback =
      session_.types_.builtin(is_float ? "float64" : "int32");
  if (!session_.types_.is_unknown(expected)) {
    if (!is_float) {
      check_integer_fit(lit, fallback, negated);
    }
    return fallback;
  }
  const auto where =
      source_location{.file_id = file_.file_id_, .span = lit.span};
  const auto leaf =
      is_float ? leaf_ctxt_.fresh_float("the type of this float literal", where)
               : leaf_ctxt_.fresh_number("the type of this integer literal",
                                         where);
  // Combined with an implicit parameter (`x + 1`), the literal says the
  // parameter is a number.
  note_probe_use(leaf, standard_concept(is_float ? "float" : "numeric"),
                 std::format("the literal `{}`", lit.value), lit.span);
  pending_leaf_values_.push_back(pending_leaf_literal_value{
      .literal = &lit,
      .leaf = leaf,
      .negated = negated,
      .file = file_.file_id_,
      .domains = held_.probing == nullptr && held_.diags == nullptr
                     ? std::optional{scoped_domains_}
                     : std::nullopt,
      .probed = held_.probing != nullptr,
      .held = held_.id,
      .current_template = function_.current_template_});
  leaf_queue_.add(infer::obligation{
      .kind = infer::obligation_kind::defaulting,
      .watches = {leaf},
      .goal = std::format("a type for the literal `{}`", lit.value),
      .why = infer::k_no_cause,
      .payload = static_cast<uint64_t>(fallback),
  });
  return leaf;
}

/// Types a literal expression. An integer or float literal adopts the
/// expected numeric type when one is given (checking integer fit),
/// otherwise defaults to `int32`/`float64` per the language's literal
/// defaulting rule. `negated` is set when this literal is the immediate
/// operand of a unary `-`, widening the accepted range for a signed
/// target's minimum value (see `check_integer_fit`).
auto checker::infer_literal(const ast::literal_expr &lit, type_id expected,
                            bool negated) -> type_id {
  switch (lit.lit_kind) {
  case token_kind::int_lit: {
    const auto stripped = strip_refs(expected);
    if (session_.types_.is_integer(stripped)) {
      check_integer_fit(lit, stripped, negated);
      return stripped;
    }
    if (session_.types_.is_float(stripped)) {
      return stripped;
    }
    // A type parameter of the body being checked (`return 7` in a `def
    // f[T]() -> T`) is not evidence the literal should default to `int32`:
    // the literal has to fit every type `T` can be (phase 9, rule 4).
    //
    // Only the body's *own* parameter (`is_rigid_param`): at an ordinary
    // call site like `identity(7)`, `expected` is also a type param —
    // `identity`'s own unsolved `T` — but there this literal's concrete
    // type (`int32`) is exactly what the call solves `T` from.
    if (is_rigid_param(stripped)) {
      return check_literal_as_param(lit, stripped, negated);
    }
    return open_number_literal(lit, stripped, negated);
  }
  case token_kind::float_lit: {
    const auto stripped = strip_refs(expected);
    if (session_.types_.is_float(stripped)) {
      return stripped;
    }
    if (is_rigid_param(stripped)) {
      return check_literal_as_param(lit, stripped, negated);
    }
    return open_number_literal(lit, stripped, negated);
  }
  case token_kind::string_lit:
    return session_.types_.builtin("str");
  case token_kind::char_lit:
    return session_.types_.builtin("char");
  case token_kind::kw_true:
  case token_kind::kw_false:
    return session_.types_.builtin("bool");
  case token_kind::kw_unit:
    return session_.types_.builtin("unit");
  default:
    return k_unknown_type;
  }
}

// ==========================================================================
//  Binary and unary operators
// ==========================================================================

/// A generic impl's signature is written in the block's parameters
/// (`impl[T: add] add for wrap[T]` returns `wrap[T]`), which `target` solves.
/// Its `self.output` is read as the impl means it (`read_self_of`).
auto checker::impl_method_result(type_id target, const method_entry &method)
    -> type_id {
  const auto declared = signature_return_type(*method.decl, method.owner,
                                              method.block_type_params);
  if (method.block_type_params == nullptr ||
      method.block_type_params->empty()) {
    return declared;
  }
  auto block = param_subst{};
  match_params(method.impl_target_pattern, target, block);
  solve_impl_value_params(method, target, block);
  return substitute_solved(declared, block);
}

/// For a user struct/sum/opaque operand, requires it to implement
/// `trait_name` (reporting a missing-impl error with an `impl`/`deriving`
/// hint otherwise); returns `unknown` for anything else. When `binary` is
/// an arithmetic operator being dispatched to a real overload method (see
/// `ast::overload_trait_of`), also records an `session_.operator_dispatches_`
/// entry so `hir::lower_binary` emits a call to that method instead of a raw
/// numeric opcode, and returns the method's real (impl-specific) return type
/// rather than `unknown`. `wire_dispatch` is true for `==`/`!=` too (dispatches
/// to `eq`), but false for ordering comparisons (`<`/`<=`/
/// `>`/`>=`), which always yield `bool` regardless of this function's
/// return value and have no overload-method dispatch of their own yet.
auto checker::require_operand_trait(const ast::binary_expr &binary,
                                    type_id operand,
                                    std::string_view trait_name,
                                    std::string_view op_name,
                                    bool wire_dispatch) -> type_id {
  const auto target = strip_refs(operand);
  const auto entry = session_.types_.entry(target);
  // The operator means the standard trait, not a module's own trait that
  // shares its name.
  const auto *trait = standard_trait(trait_name);
  if (entry.kind == type_kind::struct_kind ||
      entry.kind == type_kind::sum_kind ||
      entry.kind == type_kind::opaque_kind) {
    if (has_impl(target, trait)) {
      if (wire_dispatch && binary.lhs != nullptr) {
        if (const auto *method = trait_method(target, trait, {}, trait_name);
            method != nullptr && !method->decl->params.empty() &&
            param_name_of(method->decl->params.front()) == "self") {
          // An operator whose overload comes from an impl over a generic
          // target needs that impl compiled for *this* operand type before
          // the dispatch can name anything real — see
          // `instantiate_impl_method_for`. Without the instance,
          // `hir::lower_binary` composes `wrap::eq`, which is the
          // uncompiled template.
          const auto *callee =
              instantiate_impl_method_for(binary, *method, entry, target);
          session_.operator_dispatches_[&binary] = resolved_callee{
              .decl = callee != nullptr ? callee : method->decl,
              .owner_module = method->owner->module_name,
              .impl_target_type = callee != nullptr ? "" : entry.name,
              .receiver = binary.lhs.get()};
          if (callee == nullptr) {
            // In a template, the impl's own method at the operand's
            // arguments.
            session_.operator_dispatches_[&binary].template_args =
                dispatch_template_args(*method, target, generic_solution{});
          }
          record_binary_lendings(binary, target);
          return impl_method_result(target, *method);
        }
      }
      return k_unknown_type; // operator impl decides the result type
    }
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("operator `{}` is not defined for type `{}`", op_name,
                    entry.name),
        file_.file_id_);
    diag.with_label(binary.span,
                    std::format("`{}` does not implement the `{}` trait",
                                entry.name, trait_name));
    if (const auto *other =
            trait != nullptr ? same_name_impl_trait(target, *trait) : nullptr) {
      diag.with_note(
          same_name_trait_note(*other, std::format("`{}`", op_name)));
    }
    diag.with_help(std::format("Add `impl {} for {}` (or `deriving {}` where "
                               "applicable) to support this operator.",
                               trait_name, entry.name, trait_name));
    emit_diag(diag);
    mark_error();
    return k_error_type;
  }
  if (is_structural_comparand(entry) &&
      (trait_name == "eq" || trait_name == "ord")) {
    return require_structural_operator(binary, target, trait_name, op_name,
                                       wire_dispatch);
  }
  if (entry.kind == type_kind::builtin_kind) {
    // Only comparisons reach here with `eq`/`ord`; every other trait is an
    // arithmetic operator's (`ast::overload_trait_of`).
    const auto arithmetic = trait_name != "eq" && trait_name != "ord";
    // A builtin number has every operator primitively, and `bool`/`char`
    // have the comparisons. Their `impl eq`/`impl add`/...
    // (`traits.scalar.cn`) are written *with* that operator, so
    // dispatching to the impl would call itself forever.
    if (session_.types_.is_numeric(target)) {
      return k_unknown_type;
    }
    if (session_.types_.is_boolean(target) || entry.name == "char") {
      if (!arithmetic) {
        return k_unknown_type;
      }
      report_non_numeric_arithmetic(binary, op_name, target);
      return k_error_type;
    }
    if (wire_dispatch && binary.lhs != nullptr) {
      // An extension method on the builtin type, or an impl on it
      // (`impl add for str`).
      if (const auto *method = operator_method(target, trait, trait_name);
          method != nullptr && !method->decl->params.empty() &&
          param_name_of(method->decl->params.front()) == "self") {
        session_.operator_dispatches_[&binary] =
            resolved_callee{.decl = method->decl,
                            .owner_module = method->owner->module_name,
                            .impl_target_type = entry.name,
                            .receiver = binary.lhs.get()};
        record_binary_lendings(binary, target);
        return impl_method_result(target, *method);
      }
    }
    if (arithmetic) {
      // No impl or extension supplies the operator, and lowering has no
      // primitive one to fall back on.
      report_non_numeric_arithmetic(binary, op_name, target);
      return k_error_type;
    }
    if (session_.types_.is_unit(target)) {
      report_incomparable(binary, op_name, target);
      return k_error_type;
    }
    return k_unknown_type; // comparisons of other builtins are primitive
  }
  // A task or generator is a handle to a computation, not a value: `a + b`
  // on two tasks means `await a + await b`, which the program has to say.
  if (entry.kind == type_kind::builtin_generic_kind &&
      (entry.name == "task" || entry.name == "generator") &&
      trait_name != "eq" && trait_name != "ord") {
    error_with_help(
        binary.span,
        std::format("operator `{}` is not defined for `{}`", op_name,
                    session_.types_.display(target)),
        std::format("`{}` is a handle to a computation, not a number",
                    entry.name),
        entry.name == "task"
            ? std::string(
                  "Await each task first, e.g. `(await a) + (await b)`.")
            : std::string(
                  "Take a value from the generator first, e.g. `.next()`."));
    return k_error_type;
  }
  if (entry.kind == type_kind::ptr_kind && trait_name == "eq") {
    return k_unknown_type; // two addresses, compared as they are
  }
  if ((trait_name == "eq" || trait_name == "ord") &&
      (entry.kind == type_kind::fn_kind || entry.kind == type_kind::ptr_kind ||
       entry.kind == type_kind::builtin_generic_kind)) {
    report_incomparable(binary, op_name, target);
    return k_error_type;
  }
  if (entry.kind == type_kind::ptr_kind) {
    report_non_numeric_arithmetic(binary, op_name, target);
    return k_error_type;
  }
  return k_unknown_type;
}

/// Reports a comparison of two values of a built-in type that does not have
/// it, and that no program can give one.
auto checker::report_incomparable(const ast::binary_expr &binary,
                                  std::string_view op_name, type_id operand)
    -> void {
  const auto &entry = session_.types_.entry(operand);
  const auto is_slice = entry.name == "slice" || entry.name == "slice_mut";
  error_with_help(
      binary.span,
      std::format("operator `{}` is not defined for `{}`", op_name,
                  session_.types_.display(operand)),
      entry.kind == type_kind::fn_kind    ? "functions cannot be compared"
      : entry.kind == type_kind::ptr_kind ? "raw pointers have no order"
      : session_.types_.is_unit(operand)
          ? "`unit` has only one value"
          : std::format("a `{}` cannot be compared", entry.name),
      entry.kind == type_kind::fn_kind
          ? "Compare what the functions return, or compare a value that says "
            "which function was chosen."
      : entry.kind == type_kind::ptr_kind
          ? "`==` and `!=` say whether two pointers hold one address. For an "
            "order, compare the positions they were made from."
      : is_slice ? "Compare the elements one at a time in a loop."
                 : "Compare the values it gives or holds instead.");
}

auto checker::is_structural_comparand(const type_entry &entry) -> bool {
  return entry.kind == type_kind::tuple_kind ||
         entry.kind == type_kind::array_kind ||
         (entry.kind == type_kind::builtin_generic_kind &&
          (entry.name == "option" || entry.name == "result"));
}

auto checker::require_structural_operator(const ast::binary_expr &binary,
                                          type_id target,
                                          std::string_view trait_name,
                                          std::string_view op_name,
                                          bool wire_dispatch) -> type_id {
  // `(1, 2) == (1, 3)` before the literals have their type: the instance
  // to call is `(int32, int32)`'s or `(int64, int64)`'s, so it is named
  // once they settle.
  if (mentions_type_var(target)) {
    defer_method_call(std::format("the `{}` operator", op_name), target,
                      std::vector<type_id>{},
                      [this, &binary, trait = std::string(trait_name),
                       op = std::string(op_name),
                       wire_dispatch](type_id settled) -> void {
                        (void)require_operand_trait(binary, settled, trait, op,
                                                    wire_dispatch);
                      });
    return k_unknown_type;
  }
  const auto shown = session_.types_.display(target);
  const auto entry = session_.types_.entry(target);
  const auto noun = structural_noun(entry);
  if (trait_name != "eq") {
    auto help = std::format("{} has `==` and `!=`, but no order is defined "
                            "on it. Compare the parts you mean to order by.",
                            noun);
    help[0] =
        static_cast<char>(std::toupper(static_cast<unsigned char>(help[0])));
    error_with_help(
        binary.span,
        std::format("operator `{}` is not defined for `{}`", op_name, shown),
        std::format("{} has no order", noun), help);
    return k_error_type;
  }
  const auto match = find_impl(target, standard_trait("eq"));
  const auto *method =
      match.has_value() ? impl_method(target, *match->impl, "eq") : nullptr;
  if (method == nullptr) {
    error_with_help(
        binary.span,
        std::format("operator `{}` is not defined for `{}`", op_name, shown),
        entry.kind == type_kind::tuple_kind
            ? std::format("this tuple has {} elements", entry.args.size())
            : std::format("`{}` does not implement `eq`", shown),
        entry.kind == type_kind::tuple_kind
            ? std::string("`==` on tuples is defined for up to 12 elements. "
                          "Compare the elements, or use a struct with "
                          "`deriving eq`.")
            : std::format("Compare the parts of {} yourself.", noun));
    return k_error_type;
  }
  if (const auto unmet = unmet_impl_bound(*match)) {
    error_with_help(
        binary.span,
        std::format("operator `{}` is not defined for `{}`", op_name, shown),
        std::format("`{}` has no `{}`", session_.types_.display(unmet->first),
                    unmet->second),
        structural_unmet_help(entry, unmet->first, unmet->second));
    return k_error_type;
  }
  // A template's operand is still written in its parameters; each instance
  // wires its own (`defer_operator_dispatch`).
  if (!wire_dispatch || binary.lhs == nullptr ||
      mentions_template_param(target)) {
    return k_unknown_type;
  }
  const auto *callee =
      instantiate_impl_method_for(binary, *method, entry, target);
  session_.operator_dispatches_[&binary] =
      resolved_callee{.decl = callee != nullptr ? callee : method->decl,
                      .owner_module = method->owner->module_name,
                      .impl_target_type = callee != nullptr ? "" : entry.name,
                      .receiver = binary.lhs.get()};
  record_binary_lendings(binary, target);
  return impl_method_result(target, *method);
}

auto checker::structural_noun(const type_entry &entry) -> std::string {
  switch (entry.kind) {
  case type_kind::tuple_kind:
    return "a tuple";
  case type_kind::array_kind:
    return "an array";
  default:
    return std::format("{} `{}`", entry.name == "option" ? "an" : "a",
                       entry.name);
  }
}

auto checker::structural_parts(const type_entry &entry) -> std::string_view {
  return entry.kind == type_kind::tuple_kind ||
                 entry.kind == type_kind::array_kind
             ? "element by element"
             : "the values inside";
}

auto checker::structural_unmet_help(const type_entry &entry, type_id element,
                                    std::string_view trait_name)
    -> std::string {
  const auto shown = session_.types_.display(element);
  auto help = std::format(
      "{} has `{}` when what it holds does: it compares {}, so `{}` needs "
      "`{}`, and it does not implement it.",
      structural_noun(entry), trait_name, structural_parts(entry), shown,
      trait_name);
  if (const auto &held = session_.types_.entry(strip_refs(element));
      held.decl != nullptr && (held.kind == type_kind::struct_kind ||
                               held.kind == type_kind::sum_kind)) {
    help += std::format(" Add `deriving {}` to `{}`, or write `impl {} for "
                        "{}:`.",
                        trait_name, held.name, trait_name, held.name);
  }
  help[0] =
      static_cast<char>(std::toupper(static_cast<unsigned char>(help[0])));
  return help;
}

/// `true + true`, `'a' * 2`, `"a" - "b"`: an arithmetic operator on a
/// builtin that has neither the operator primitively nor an impl of its
/// trait.
auto checker::report_non_numeric_arithmetic(const ast::binary_expr &binary,
                                            std::string_view op_name,
                                            type_id operand) -> void {
  const auto shown = session_.types_.display(operand);
  error_with_help(
      binary.span,
      std::format("operator `{}` requires numeric operands, found `{}`",
                  op_name, shown),
      std::format("`{}` is not a number and does not implement `{}`", shown,
                  ast::overload_trait_of(binary.op)),
      session_.types_.is_boolean(operand)
          ? std::string("Combine `bool` values with `and`/`or`/`not`, or "
                        "convert explicitly, e.g. `int32(flag)`.")
          : std::format("Convert the operand to a number first, e.g. "
                        "`int32(...)`, or use a type that implements `{}`.",
                        ast::overload_trait_of(binary.op)));
}

/// Types an arithmetic operator (`+`, `-`, `*`, `/`, `%` and their
/// wrapping/saturating forms): both operands must be the same numeric
/// type, or (for non-numeric operands) must implement the operator's
/// overload trait. Reports a mismatched-numeric-types error rather than
/// converting either side, since Cinder never converts numbers implicitly.
/// Arithmetic whose operands are both still the leaf `open`: the result is
/// that leaf, and the operator is chosen once it settles.
///
/// Checked again then exactly as it would have been now — a number needs
/// nothing further; anything else must implement the operator's trait,
/// which also wires the dispatch (`str + str` reaches `str::add`). A
/// literal's leaf never reaches the second case: its default is a number,
/// and a non-number meeting it is refused where they meet.
auto checker::open_operator_result(type_id open) -> type_id {
  // An operand that is only a leaf (`a + 2`) settles to the result's own
  // type. A declared type with open arguments (`held[?]`) may have an impl
  // whose `output` is something else, so its result waits for the operator.
  if (session_.types_.entry(base_shape(open)).decl == nullptr) {
    return open;
  }
  return leaf_ctxt_.fresh_type(
      "the result of an operator",
      source_location{.file_id = file_.file_id_,
                      .span = source_span::dummy()});
}

auto checker::defer_open_arithmetic(const ast::binary_expr &binary,
                                    type_id open) -> type_id {
  const auto result = open_operator_result(open);
  const auto binds = result == open ? std::vector<type_id>{}
                                    : std::vector<type_id>{result};
  defer_method_call(
      std::format("the `{}` operator", ast::binary_op_name(binary.op)), open,
      binds, [this, &binary, open, result](type_id settled) -> void {
        const auto operand = base_shape(settled);
        if (mentions_type_param(operand)) {
          defer_operator_dispatch(binary, operand, operator_kind::arithmetic);
          return;
        }
        if (session_.types_.is_numeric(operand) ||
            session_.types_.is_unknown(operand)) {
          return;
        }
        const auto op_name = ast::binary_op_name(binary.op);
        const auto trait_name = ast::overload_trait_of(binary.op);
        if (!trait_name.empty()) {
          const auto output = require_operand_trait(
              binary, operand, trait_name, op_name, /*wire_dispatch=*/true);
          if (result != open && output != k_unknown_type) {
            solve_leaves(output, result);
          }
          return;
        }
        error(binary.span,
              std::format("operator `{}` requires numeric operands, found `{}`",
                          op_name, session_.types_.display(operand)),
              "not a numeric value");
      });
  // In a probed body the operator implies its trait on the operand.
  if (const auto trait = ast::overload_trait_of(binary.op);
      held_.probing != nullptr && !trait.empty()) {
    note_probe_use(open, standard_trait(trait),
                   std::format("`{}`", ast::binary_op_name(binary.op)),
                   binary.span);
    pending_method_calls_.back().accounted = true;
  }
  return result;
}

/// A template's operator whose implementation depends on its parameters —
/// `a + b` on a `T` is the builtin add for `int32` and `money::add` for
/// `money` — wired by each instance for its own operand type.
auto checker::defer_operator_dispatch(const ast::binary_expr &binary,
                                      type_id lhs, operator_kind kind) -> void {
  // What a `some add` hides is deferred, not the `some add` (`name_operator`).
  if (function_.current_template_ == nullptr ||
      !mentions_template_param(lhs) || mentions_existential(lhs)) {
    return;
  }
  defer_to_instances(
      binary, [this, &binary, lhs, kind](instance_subst &subst) -> void {
        const auto &clone = *clone_of(subst, &binary);
        const auto substituted = substitute_type(lhs, subst);
        const auto operand = base_shape(substituted);
        if (session_.types_.is_unknown(operand) ||
            mentions_template_param(operand)) {
          return;
        }
        const auto op_name = ast::binary_op_name(clone.op);
        // Bounds refuse a `&int32` for `T: ord` at the call, but not every
        // instance is reached through a checked bound (a method's own
        // `where` is not checked at its call yet). Lowered, the operator
        // would work on the addresses, so the instance refuses it here.
        if (needs_explicit_deref(substituted)) {
          const auto shown = session_.types_.display(substituted);
          error_with_help(
              clone.span,
              std::format("operator `{}` is not defined for `{}`", op_name,
                          shown),
              std::format("this instance has `{}` operands", shown),
              std::format("`{}` is the address of a number, and the "
                          "operator would work on the address. Instantiate "
                          "with the number itself: dereference the "
                          "reference with `*` where it is produced.",
                          shown));
          return;
        }
        wire_operator(clone, operand, kind);
      });
}

auto checker::wire_operator(const ast::binary_expr &binary, type_id operand,
                            operator_kind kind) -> void {
  const auto op_name = ast::binary_op_name(binary.op);
  switch (kind) {
  case operator_kind::arithmetic: {
    const auto trait_name = ast::overload_trait_of(binary.op);
    if (!session_.types_.is_numeric(operand) && !trait_name.empty()) {
      (void)require_operand_trait(binary, operand, trait_name, op_name,
                                  /*wire_dispatch=*/true);
    }
    return;
  }
  case operator_kind::equality:
    (void)require_operand_trait(binary, operand, "eq", op_name,
                                /*wire_dispatch=*/true);
    wire_str_equality_dispatch(binary, operand);
    return;
  case operator_kind::ordering:
    (void)require_operand_trait(binary, operand, "ord", op_name,
                                /*wire_dispatch=*/false);
    wire_ord_dispatch(binary, operand);
    return;
  }
}

auto checker::name_operator(const ast::binary_expr &binary, type_id operand,
                            operator_kind kind) -> void {
  defer_operator_dispatch(binary, operand, kind);
  if (only_bounds_say(operand)) {
    const auto name = kind == operator_kind::arithmetic
                          ? ast::overload_trait_of(binary.op)
                      : kind == operator_kind::equality ? "eq"
                                                        : "ord";
    if (const auto fact = fact_on(operand, standard_trait(name))) {
      record_bound_operator(binary, operand, *fact,
                            kind == operator_kind::ordering ? "cmp" : name);
    }
    return;
  }
  wire_operator(binary, base_shape(operand), kind);
}

/// An operand that does not return fits beside any other: the operator is
/// checked as if it had the type of the other one. Two of them say no type.
auto checker::read_as_other(type_id &lhs, type_id &rhs) const -> void {
  if (session_.types_.is_never(rhs)) {
    rhs = lhs;
  } else if (session_.types_.is_never(lhs)) {
    lhs = rhs;
  }
}

auto checker::infer_arithmetic(const ast::binary_expr &binary, type_id expected)
    -> type_id {
  // Operands participate as their *base* type: a `positive` is an `int32`
  // to `+`, and `p + 1` is an `int32`, not a `positive` — arithmetic does
  // not carry a predicate through it, and pretending otherwise would be
  // unsound (`p + 1` overflows to a negative). Widening is free; this is
  // where it is free (`spec/dependent-types-design.md` §3.1).
  // A type parameter of the body being checked isn't `is_numeric`, but it
  // still has to reach `infer_literal` as the expected type, not collapse
  // to `k_unknown_type`: only there is a literal checked against every
  // type `T` can be instead of defaulting to `int32`. Only the body's own
  // parameter (`is_rigid_param`): at an ordinary call site the expected
  // type can also be the callee's unsolved `T`, and there a literal
  // operand's concrete type is exactly what solves it — see the matching
  // guard in `infer_literal`.
  const auto stripped_expected = strip_refs(expected);
  const auto numeric_expected = session_.types_.is_numeric(stripped_expected) ||
                                        is_rigid_param(stripped_expected)
                                    ? base_shape(expected)
                                    : k_unknown_type;
  // Kept undecorated as well as stripped. `base_shape` drops the `&`, and
  // for an aggregate that is exactly right — its value already is the
  // address, so `&p + &q` is `p + q`. For a number it is not: the `&` is a
  // materialized address, and stripping it here compiles an add on the
  // pointer. See `type_table::reference_is_transparent`.
  const auto raw_lhs = binary.lhs != nullptr
                           ? infer_expr(*binary.lhs, numeric_expected)
                           : k_unknown_type;
  const auto lhs = base_shape(raw_lhs);
  const auto rhs_expected =
      session_.types_.is_numeric(lhs) ||
              session_.types_.entry(lhs).kind == type_kind::type_param_kind ||
              promised_facts(lhs).domain.has_value()
          ? lhs
          : numeric_expected;
  const auto raw_rhs = binary.rhs != nullptr
                           ? infer_expr(*binary.rhs, rhs_expected)
                           : k_unknown_type;
  auto rhs = base_shape(raw_rhs);
  // The operands are tied together first (`a / b` says they agree). What
  // is still open after that is *not* defaulted here: `let b = a + 2`
  // followed by `let c: int64 = b` says what `a` is, one statement later
  // (phase 11, defect 2). The operator is chosen from the operand type,
  // so that choice waits — see `defer_open_arithmetic` below.
  auto lhs_settled = lhs;
  if (const auto awaited = operand_to_await(lhs, rhs)) {
    const auto result = infer_when_known(
        binary, std::format("the `{}` operator", ast::binary_op_name(binary.op)),
        *awaited, known_enough::shape, {binary.lhs.get(), binary.rhs.get()});
    pending_method_calls_.back().accounted = true;
    relate_operands(*awaited, lhs, rhs, result);
    return result;
  }
  if (leaf_ctxt_.meta_count() != 0) {
    solve_leaves(lhs_settled, rhs);
    lhs_settled = leaf_ctxt_.zonk(lhs_settled);
    rhs = leaf_ctxt_.zonk(rhs);
  }
  read_as_other(lhs_settled, rhs);
  // A `string` operand is the `str` it lends: `str`'s `add` joins them.
  const auto lhs_final = session_.types_.is_owned_string(lhs_settled)
                             ? session_.types_.builtin("str")
                             : lhs_settled;
  const auto op_name = ast::binary_op_name(binary.op);
  if (binary.lhs != nullptr && !require_explicit_deref(*binary.lhs, raw_lhs)) {
    return k_error_type;
  }
  if (binary.rhs != nullptr && !require_explicit_deref(*binary.rhs, raw_rhs)) {
    return k_error_type;
  }

  // An unannotated parameter's leaf is no exception: `x + 1` is the type
  // of `x`, which is what makes it the implicit generic's result type
  // (`link_open_param_call`). The operator is chosen per instance.
  if (leaf_ctxt_.meta_count() != 0) {
    if (mentions_type_var(lhs_final)) {
      return defer_open_arithmetic(binary, lhs_final);
    }
    if (mentions_type_var(rhs)) {
      return defer_open_arithmetic(binary, rhs);
    }
  }

  defer_operator_dispatch(binary, lhs_final, operator_kind::arithmetic);
  // An operand whose type a bound is on is justified by the bound, here, rather than waiting for an instance to find out (phase 9).
  if (const auto *trait = standard_trait(ast::overload_trait_of(binary.op));
      decided_by_bound(lhs_final, trait) || decided_by_bound(rhs, trait)) {
    return check_bound_arithmetic(binary, lhs_final, rhs);
  }
  if (session_.types_.is_unknown(lhs_final) ||
      session_.types_.is_unknown(rhs)) {
    return session_.types_.is_numeric(lhs_final) ? lhs_final
           : session_.types_.is_numeric(rhs)     ? rhs
                                                 : k_unknown_type;
  }

  const auto trait_name = ast::overload_trait_of(binary.op);
  if (!session_.types_.is_numeric(lhs_final)) {
    if (!trait_name.empty()) {
      return require_operand_trait(binary, lhs_final, trait_name, op_name,
                                   /*wire_dispatch=*/true);
    }
    error(binary.span,
          std::format("operator `{}` requires numeric operands, found `{}`",
                      op_name, session_.types_.display(lhs_final)),
          "not a numeric value");
    return k_error_type;
  }
  if (!session_.types_.is_numeric(rhs)) {
    error(binary.rhs->span,
          std::format("operator `{}` requires numeric operands, found `{}`",
                      op_name, session_.types_.display(rhs)),
          "not a numeric value");
    return k_error_type;
  }
  if (lhs_final != rhs) {
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("mismatched numeric types `{}` and `{}` in `{}` "
                               "expression",
                               session_.types_.display(lhs_final),
                               session_.types_.display(rhs), op_name),
                   file_.file_id_);
    diag.with_label(binary.span, "operands must have the same numeric type");
    diag.with_help(std::format(
        " Cinder never converts numbers implicitly; convert one side "
        "explicitly, e.g. `{}(...)`.",
        session_.types_.display(lhs_final)));
    emit_diag(diag);
    mark_error();
    return k_error_type;
  }
  return lhs_final;
}

/// Types `==`/`!=` (`is_equality`) or `<`/`<=`/`>`/`>=`: operands must be
/// mutually compatible types, and (for a user struct/sum operand) must
/// implement `eq`/`ord`. Always yields `bool`. For `==`/`!=` against a
/// struct/sum/opaque operand, also wires a real `eq` method dispatch
/// (mirrors arithmetic operators); `ord` has no dispatch of its own yet
/// (`<`/`<=`/`>`/`>=` would need to translate `cmp()`'s `ordering` result,
/// not just call through).
auto checker::infer_comparison(const ast::binary_expr &binary, bool is_equality)
    -> type_id {
  // Comparison, like arithmetic, sees a refined value as its base — an
  // `index[n]` compares against a `usize` without ceremony, and the trait
  // lookup below (`ord`/`eq`) is asked of `usize`, which is what actually
  // implements it.
  // A `string` compares as the `str` it lends (ch. 7).
  const auto as_view = [this](type_id t) -> type_id {
    return session_.types_.is_owned_string(t) ? session_.types_.builtin("str")
                                              : t;
  };
  const auto operands = std::vector<const ast::node *>{binary.lhs.get(),
                                                       binary.rhs.get()};
  const auto raw = check_alike(
      operands, k_unknown_type, part_hint::all,
      [&](size_t part, type_id wanted) -> type_id {
        const auto &operand = part == 0 ? binary.lhs : binary.rhs;
        return operand != nullptr
                   ? infer_expr(*operand, as_view(base_shape(wanted)))
                   : k_unknown_type;
      });
  const auto raw_lhs = raw[0];
  const auto raw_rhs = raw[1];
  auto lhs = as_view(base_shape(raw_lhs));
  auto rhs = as_view(base_shape(raw_rhs));
  const auto check_once_known = [&](type_id subject) -> void {
    check_when_known(std::format("`{}`", ast::binary_op_name(binary.op)),
                     subject, known_enough::shape,
                     {binary.lhs.get(), binary.rhs.get()},
                     std::vector<type_id>{},
                     [this, &binary, is_equality]() -> void {
                       (void)infer_comparison(binary, is_equality);
                     });
    pending_method_calls_.back().accounted = true;
  };
  if (const auto awaited = operand_to_await(lhs, rhs)) {
    check_once_known(*awaited);
    relate_operands(*awaited, lhs, rhs, std::nullopt);
    return session_.types_.builtin("bool");
  }
  // The operands are one type (`i == 7` says `7` is whatever `i` is), so
  // their leaves are tied now. A later use that solves `i` then solves the
  // literal too, instead of leaving it at its `int32` default.
  if (leaf_ctxt_.meta_count() != 0) {
    solve_leaves(lhs, rhs);
    lhs = leaf_ctxt_.zonk(lhs);
    rhs = leaf_ctxt_.zonk(rhs);
  }
  read_as_other(lhs, rhs);
  const auto bool_type = session_.types_.builtin("bool");
  if (has_open_shape(lhs)) {
    note_probe_use(lhs, standard_trait(is_equality ? "eq" : "ord"),
                   std::format("`{}`", ast::binary_op_name(binary.op)),
                   binary.span);
    check_once_known(lhs);
    return bool_type;
  }
  // A `&int32` operand is an address, and comparing it compiles a compare
  // of the address — the same trap arithmetic reports (`infer_arithmetic`).
  if (binary.lhs != nullptr && !require_explicit_deref(*binary.lhs, raw_lhs)) {
    return bool_type;
  }
  if (binary.rhs != nullptr && !require_explicit_deref(*binary.rhs, raw_rhs)) {
    return bool_type;
  }
  defer_operator_dispatch(binary, lhs,
                          is_equality ? operator_kind::equality
                                      : operator_kind::ordering);
  const auto *compares = standard_trait(is_equality ? "eq" : "ord");
  const auto rigid_lhs = decided_by_bound(lhs, compares);
  if (rigid_lhs || decided_by_bound(rhs, compares)) {
    const auto subject = rigid_lhs ? lhs : rhs;
    const auto other = rigid_lhs ? rhs : lhs;
    const auto op_name = ast::binary_op_name(binary.op);
    const auto builtin_comparable = domain_all(subject, [&](type_id m) -> bool {
      return is_equality
                 ? session_.types_.entry(m).kind == type_kind::builtin_kind
                 : session_.types_.is_numeric(m) ||
                       session_.types_.entry(m).name == "char";
    });
    if (!builtin_comparable) {
      const auto fact = require_bound_operator(
          binary.span, subject, is_equality ? "eq" : "ord", op_name);
      if (!fact.has_value()) {
        return bool_type;
      }
      if (rigid_lhs && (session_.types_.is_unknown(other) || other == subject)) {
        record_bound_operator(binary, subject, *fact,
                              is_equality ? "eq" : "cmp");
        if (mentions_existential(subject)) {
          with_revealed(
              subject, [this, &binary, is_equality](type_id operand) -> void {
                name_operator(binary, operand,
                              is_equality ? operator_kind::equality
                                          : operator_kind::ordering);
              });
        }
      }
    }
    if (!session_.types_.is_unknown(other) && other != subject) {
      error(binary.span,
            std::format("cannot compare `{}` with `{}`",
                        session_.types_.display(lhs),
                        session_.types_.display(rhs)),
            "operands have different types");
    }
    return bool_type;
  }
  if (session_.types_.is_unknown(lhs) || session_.types_.is_unknown(rhs)) {
    return bool_type;
  }
  if (!session_.types_.compatible(lhs, rhs) &&
      !session_.types_.compatible(rhs, lhs)) {
    error(binary.span,
          std::format("cannot compare `{}` with `{}`",
                      session_.types_.display(lhs),
                      session_.types_.display(rhs)),
          "operands have different types");
    return bool_type;
  }
  const auto choose = [this, &binary, is_equality](type_id operand) -> void {
    require_operand_trait(binary, operand, is_equality ? "eq" : "ord",
                          ast::binary_op_name(binary.op),
                          /*wire_dispatch=*/is_equality);
    if (is_equality) {
      wire_str_equality_dispatch(binary, operand);
    } else {
      wire_ord_dispatch(binary, operand);
    }
  };
  // `held { a: 1 } == ...` before the literal has its type: `held[int32]`
  // and `held[int64]` can have different impls, so the choice waits.
  if (session_.types_.entry(strip_refs(lhs)).decl != nullptr &&
      mentions_type_var(lhs)) {
    defer_method_call(
        std::format("the `{}` operator", ast::binary_op_name(binary.op)), lhs,
        std::vector<type_id>{}, choose);
    return bool_type;
  }
  choose(lhs);
  return bool_type;
}

/// Wires `<`/`<=`/`>`/`>=` between two operands implementing `ord` to a
/// real call of their `cmp` method — `require_operand_trait`'s dispatch
/// wiring assumes the operator's own name is the method to call (true for
/// `eq`/`add`/...), which doesn't hold for `ord`: the trait's one method
/// is `cmp`, returning `ordering`, not a same-named boolean method. Uses
/// the same `session_.operator_dispatches_` map so `hir::lower_binary` needs no
/// new bookkeeping to *find* the dispatch, only new bookkeeping to *use* it —
/// translating the returned `ordering` into `bool` per `binary.op` is
/// lowering's job, so `cmp`'s resolved return type is stashed alongside it
/// in `session_.ord_dispatch_result_types_` (lowering has no type-resolution
/// machinery of its own to derive it from `method->decl->return_type`).
auto checker::wire_ord_dispatch(const ast::binary_expr &binary, type_id lhs)
    -> void {
  if (binary.lhs == nullptr) {
    return;
  }
  const auto target = strip_refs(lhs);
  const auto &entry = session_.types_.entry(target);
  const auto is_self_method = [this](const method_entry *method) -> bool {
    return method != nullptr && !method->decl->params.empty() &&
           param_name_of(method->decl->params.front()) == "self";
  };
  const method_entry *method = nullptr;
  // A builtin number or `char` orders primitively. Its `impl ord`
  // (`traits.scalar.cn`) is written *with* `<`, so dispatching `<` to it
  // would call itself forever.
  if (session_.types_.is_numeric(target) ||
      session_.types_.is_boolean(target) ||
      (entry.kind == type_kind::builtin_kind && entry.name == "char")) {
    return;
  }
  if (entry.kind == type_kind::struct_kind ||
      entry.kind == type_kind::sum_kind ||
      entry.kind == type_kind::opaque_kind ||
      entry.kind == type_kind::builtin_kind) {
    method = operator_method(target, standard_trait("ord"), "cmp");
  }
  if (!is_self_method(method)) {
    return;
  }
  // As in `require_operand_trait`: a `cmp` reached through an impl over a
  // generic target only exists once compiled for this operand type.
  const auto *callee =
      instantiate_impl_method_for(binary, *method, entry, target);
  session_.operator_dispatches_[&binary] =
      resolved_callee{.decl = callee != nullptr ? callee : method->decl,
                      .owner_module = method->owner->module_name,
                      .impl_target_type = callee != nullptr ? "" : entry.name,
                      .receiver = binary.lhs.get()};
  record_binary_lendings(binary, target);
  session_.ord_dispatch_result_types_[&binary] =
      impl_method_result(target, *method);
}

/// Wires `==`/`!=` between two `str` operands to a real call of
/// `std.string`'s `str::eq` extend method (`rt_str_eq`-backed). `str` values
/// are heap blocks, not scalars, so `==` cannot compare them directly.
/// Recorded through
/// the same `session_.operator_dispatches_` map arithmetic operators use;
/// `hir::lower_binary` negates the call's result for `!=` itself (it
/// already has `bin.op`, so no extra bookkeeping is needed here). A
/// no-op for anything but two `str` operands — every other builtin
/// scalar already has real `==`/`!=` codegen.
auto checker::wire_str_equality_dispatch(const ast::binary_expr &binary,
                                         type_id lhs) -> void {
  const auto entry = session_.types_.entry(strip_refs(lhs));
  if (entry.kind != type_kind::builtin_kind || entry.name != "str" ||
      binary.lhs == nullptr) {
    return;
  }
  const auto found = resolve_method(entry, strip_refs(lhs), "eq",
                                    is_library_extension);
  if (found.origin != method_origin::builtin_extend) {
    return;
  }
  const auto *method = found.method;
  session_.operator_dispatches_[&binary] =
      resolved_callee{.decl = method->decl,
                      .owner_module = method->owner->module_name,
                      .impl_target_type = entry.name,
                      .receiver = binary.lhs.get()};
  record_binary_lendings(binary, strip_refs(lhs));
}

auto checker::record_binary_lendings(const ast::binary_expr &binary,
                                     type_id target) -> void {
  // Each operand is passed at the operator's `Self`, which the trait
  // borrows: `other: &self`.
  if (binary.lhs != nullptr) {
    record_operand_lending(*binary.lhs, target);
  }
  if (binary.rhs != nullptr) {
    record_operand_lending(*binary.rhs, target);
  }
}

/// Infers `expr` expecting `bool` and reports an error if it isn't —
/// Cinder has no truthiness, so every condition must be an explicit `bool`.
/// A condition that does not return, like `panic("no")`, is accepted: `never`
/// stands wherever a value is wanted.
auto checker::require_bool(const ast::expr &expr, std::string_view context,
                           bool suggest_or_else) -> void {
  const auto found =
      settle_as_bool(infer_expr(expr, session_.types_.builtin("bool")));
  if (!session_.types_.is_unknown(found) &&
      !session_.types_.is_boolean(found) && !session_.types_.is_never(found)) {
    const auto &entry = session_.types_.entry(found);
    const auto is_wrapper = entry.kind == type_kind::builtin_generic_kind &&
                            (entry.name == "option" || entry.name == "result");
    auto help = std::string{
        " Cinder has no truthiness; write an explicit comparison such as "
        "`x != 0` or `!list.is_empty()`."};
    if (suggest_or_else && is_wrapper) {
      help += std::format(
          " Did you mean `or else`? `x or else y` gives the value inside "
          "the `{}`, or `y` when there is none.",
          entry.name);
    }
    error_with_help(expr.span,
                    std::format("{} must be `bool`, found `{}`", context,
                                session_.types_.display(found)),
                    "expected `bool` here", help);
  }
}

/// Reports an error unless `found` names one of the four quote-value
/// types (`expr`/`stmt`/`def_expr`/`type_expr`) — used at a splice site,
/// where the operand must be quoted syntax, not an ordinary value like
/// `~(42)`. `unknown`/`error` are accepted so one upstream gap doesn't
/// cascade into a second, redundant diagnostic here.
/// Human-readable name for a compile-time quote-fragment kind, used in
/// splice-position mismatch diagnostics (e.g. splicing a quoted statement
/// where only a quoted expression is usable).
auto checker::quote_fragment_kind_name(comptime::value_kind kind)
    -> std::string_view {
  switch (kind) {
  case comptime::value_kind::expr_fragment:
    return "a quoted expression";
  case comptime::value_kind::stmt_fragment:
    return "a quoted statement";
  case comptime::value_kind::def_expr_fragment:
    return "a quoted definition";
  case comptime::value_kind::type_expr_fragment:
    return "a quoted type";
  default:
    return "a non-quote value";
  }
}

auto checker::require_quote_value(type_id raw_found, source_span span,
                                  std::string_view context) -> void {
  // A splice operand has to be a type: `~(42)` is an integer literal that
  // nothing else constrains, so its default is owed here.
  const auto found = demand(raw_found);
  if (session_.types_.is_unknown(found)) {
    return;
  }
  const auto &entry = session_.types_.entry(found);
  if (entry.kind == type_kind::builtin_kind &&
      (entry.name == "expr" || entry.name == "stmt" ||
       entry.name == "def_expr" || entry.name == "type_expr")) {
    return;
  }
  error_with_help(
      span,
      std::format("{} must be a quoted fragment (`expr`, `stmt`, or "
                  "`def_expr`), found `{}`",
                  context, session_.types_.display(found)),
      "expected quoted syntax here",
      "`~` splices previously-captured syntax (from a backtick quote "
      "`` `(...)` ``) back into code; it does not evaluate an arbitrary "
      "compile-time value.");
}

/// Dispatches a binary expression to the appropriate typing rule for its
/// operator family: arithmetic, equality/ordering comparison, logical
/// (`and`/`or`, requiring `bool` operands), bitwise/shift (requiring
/// integer operands), or ranges.
/// Whether the ends of the range `binary` are numbers or characters of one
/// type, reporting ends that are not. An open end is judged where it is
/// settled.
auto checker::check_range_bounds(const ast::binary_expr &binary, type_id lhs,
                                 type_id rhs) -> bool {
  lhs = base_shape(lhs);
  rhs = base_shape(rhs);
  for (const auto &[bound, type] :
       {std::pair{binary.lhs.get(), lhs}, std::pair{binary.rhs.get(), rhs}}) {
    if (bound == nullptr || is_range_end(type)) {
      continue;
    }
    const auto shown = session_.types_.display(type);
    error_with_help(
        bound->span,
        std::format("a range needs numbers or characters at its ends, found "
                    "`{}`",
                    shown),
        "not a number or a character",
        is_rigid_param(type)
            ? std::format("Add a bound that holds only numbers, like `{}: "
                          "integer`.",
                          shown)
            : std::string("Write numbers or characters, like `0..10` or "
                          "`'a'..='z'`."));
    return false;
  }
  if (lhs != rhs && !session_.types_.is_unknown(lhs) &&
      !session_.types_.is_unknown(rhs)) {
    const auto from = session_.types_.display(rhs);
    const auto to = session_.types_.display(lhs);
    error_with_help(
        binary.span,
        std::format("a range needs two bounds of one type, found `{}` and "
                    "`{}`",
                    to, from),
        "bounds have different types",
        std::format("Convert one of them, like `(...) as {}`.", to));
    return false;
  }
  return true;
}

/// Whether the builtin `type` holds no "next" value for one of its values: a
/// float, or a type parameter that can be one.
auto checker::can_be_float(type_id type) -> bool {
  const auto settled =
      session_.types_.strip_refinement(strip_refs(settle(type)));
  if (is_rigid_param(settled)) {
    const auto domain = domain_of(settled);
    return domain.has_value() &&
           std::ranges::any_of(*domain, [&](type_id member) -> bool {
             return session_.types_.is_float(member);
           });
  }
  return leaf_ctxt_.is_open_float(settled) || session_.types_.is_float(settled);
}

/// Whether a loop can go from each value of a range of `element` to the next.
/// Reports it when it cannot, now or once the ends are known.
auto checker::require_next_value(const ast::expr &range, type_id element)
    -> bool {
  if (can_be_float(element)) {
    const auto shown = session_.types_.display(demand(element));
    error_with_help(
        range.span, std::format("cannot loop over a range of `{}`", shown),
        std::format("a `{}` has no next value to go to", shown),
        is_rigid_param(strip_refs(settle(element)))
            ? std::format("Add a bound that holds only integers, like `{}: "
                          "integer`.",
                          shown)
            : std::string("Loop over integers and compute each value from "
                          "them, like `for i in 0..10:` with `let x = (i as "
                          "float64) * 0.1`."));
    return false;
  }
  if (has_open_shape(element)) {
    check_when_known("a range", element, known_enough::shape, {},
                     std::vector<type_id>{},
                     [this, &range, element]() -> void {
                       (void)require_next_value(range, settle(element));
                     });
  }
  return true;
}

/// `x | f`, the pipe as it was spelled before `|` was only bitwise or.
/// Reports it when what is on the right is a function.
auto checker::report_old_pipe(const ast::binary_expr &binary, type_id rhs)
    -> bool {
  if (binary.op != ast::binary_op::bit_or ||
      session_.types_.entry(rhs).kind != type_kind::fn_kind) {
    return false;
  }
  error_with_help(binary.span,
                  "operator `|` requires integer operands, found a function",
                  "`|` is the bitwise or of two integers",
                  "The pipe operator is written `|>`.");
  return true;
}

/// `x in c`. The parser wrote it as a call that lends `x` and `c`, or `x` and
/// the two ends of a range, and named no function: the one it means is in
/// `std.membership`, whatever the module calls its own.
auto checker::infer_membership(const ast::call_expr &call) -> type_id {
  const auto name = call.form == ast::call_form::membership ? "is_member"
                    : call.form == ast::call_form::in_range ? "in_range"
                                                            : "in_closed_range";
  const auto *home = index_.find_module("std.membership");
  const auto found = home != nullptr ? home->functions.find(name)
                                     : decltype(home->functions.end()){};
  if (home == nullptr || found == home->functions.end()) {
    infer_call_args_loosely(call);
    error_with_help(call.span,
                    "`in` needs `std.membership`, which is not in this program",
                    "the function this operator calls is not there",
                    "Compile with the standard library.");
    return k_error_type;
  }
  if (call.form == ast::call_form::membership) {
    type_membership_literal(call);
  }
  const auto result =
      check_function_call(call, *call.callee,
                          callable_lookup{.decl = found->second.decl,
                                          .owner = home,
                                          .file_id = found->second.file_id},
                          /*explicit_args=*/{});
  return result == k_error_type ? k_error_type
                                : session_.types_.builtin("bool");
}

auto checker::type_membership_literal(const ast::call_expr &call) -> void {
  if (call.args.size() != 2) {
    return;
  }
  const auto &item = *call.args[0].value;
  const auto &container = *call.args[1].value;
  const auto check = [&](const ast::expr &operand, type_id expected) -> type_id {
    const auto type = infer_expr(operand, expected);
    replayed_exprs_.insert_or_assign(&operand, type);
    return type;
  };
  // A container written here says what it holds when one of its elements does.
  const auto elements_typed_by = [&]() -> type_source {
    const auto *written = ungrouped(container);
    if (const auto *lent = ast::as<const ast::unary_expr>(written);
        lent != nullptr && lent->operand != nullptr) {
      written = ungrouped(*lent->operand);
    }
    const auto *array = ast::as<const ast::array_expr>(written);
    if (array == nullptr || array->elements.empty()) {
      return typed_by(container);
    }
    return std::ranges::min(array->elements |
                            std::views::transform([](const auto &element) {
                              return typed_by(*element);
                            }));
  };
  const auto by_item = typed_by(item);
  const auto by_container = elements_typed_by();
  if (by_item < by_container) {
    const auto wanted = resolve_list_type(strip_refs(check(item, k_unknown_type)));
    if (literal_takes_type(container, wanted)) {
      (void)check(container, wanted);
    }
  } else if (by_container < by_item) {
    const auto wanted = list_element_type(check(container, k_unknown_type));
    if (literal_takes_type(item, wanted)) {
      (void)check(item, wanted);
    }
  }
}

/// An operand of `in` whose type is `found` where the others say it is
/// `expected`.
auto checker::report_membership_mismatch(const ast::call_expr &call,
                                         const ast::expr &operand,
                                         type_id expected, type_id found)
    -> void {
  const auto want = strip_refs(settle(expected));
  const auto have = strip_refs(settle(found));
  const auto wanted = session_.types_.display(want);
  const auto shown = session_.types_.display(have);
  error_with_help(
      operand.span,
      call.form == ast::call_form::membership
          ? std::format("`in` looks for `{}` here, found `{}`", wanted, shown)
          : std::format("`in` compares a value with the ends of a range of one "
                        "type, found `{}` and `{}`",
                        wanted, shown),
      std::format("this is `{}`", shown),
      session_.types_.is_numeric(want) && session_.types_.is_numeric(have)
          ? std::format("Convert one of them, like `(...) as {}`.", wanted)
          : std::format("Use a value of type `{}`.", wanted));
}

/// Whether a value of `type` can be an end of a range after `in`: a number or
/// a character, as in a range pattern.
auto checker::is_range_end(type_id type) -> bool {
  const auto is_end = [&](type_id m) -> bool {
    return session_.types_.is_numeric(m) ||
           session_.types_.entry(m).name == "char";
  };
  const auto settled = session_.types_.strip_refinement(settle(type));
  return session_.types_.is_unknown(settled) || is_end(settled) ||
         (is_rigid_param(settled) && domain_all(settled, is_end));
}

/// Says why `in` has no meaning for these operands, in the operator's terms:
/// `subject` misses the bound of the `std.membership` function it calls.
auto checker::report_membership_unmet(const ast::call_expr &call,
                                      type_id subject, type_id item) -> void {
  const auto shown = session_.types_.display(subject);
  if (call.form != ast::call_form::membership) {
    error_with_help(
        call.span,
        std::format("a range after `in` needs numbers or characters, found "
                    "`{}`",
                    shown),
        "not a number or a character",
        is_rigid_param(subject)
            ? std::format("Add a bound that holds only numbers, like `{}: "
                          "numeric`.",
                          shown)
            : std::string("For another type that has an order, compare with "
                          "both ends, like `a <= x and x < b`."));
    return;
  }
  const auto item_shown = session_.types_.display(item);
  const auto *trait = standard_trait("contains");
  const auto wanted = std::format("contains[{}]", item_shown);
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("`in` cannot look for `{}` in `{}`", item_shown, shown),
      file_.file_id_);
  diag.with_label(call.span,
                  std::format("`{}` does not implement `{}`", shown, wanted));
  if (is_rigid_param(subject)) {
    diag.with_help(std::format(
        "`{0}` is a type parameter here, so it has only what its bounds "
        "promise. Add the bound: `{0}: {1}`.",
        shown, wanted));
    emit_diag(diag);
    mark_error();
    return;
  }
  // An impl that is there, for items of this type, and misses a bound of its
  // own: `eq` on the elements.
  for (const auto &match : impls_for(subject, trait, {item})) {
    if (const auto unmet = unmet_impl_bound(match)) {
      const auto missing = session_.types_.display(unmet->first);
      diag.with_note(std::format("`in` compares each element, and `{}` does "
                                 "not implement `{}`",
                                 missing, unmet->second));
      diag.with_help(
          is_rigid_param(strip_refs(unmet->first))
              ? std::format("Add the bound: `{}: {}`.", missing, unmet->second)
              : std::format("Add `deriving {0}` to `{1}`, or write "
                            "`impl {0} for {1}:`.",
                            unmet->second, missing));
      emit_diag(diag);
      mark_error();
      return;
    }
  }
  auto has = std::vector<std::string>{};
  for (const auto &match : impls_for(subject, trait)) {
    if (!match.args.empty()) {
      has.push_back(
          std::format("`{}`", session_.types_.display(match.args.front())));
    }
  }
  std::ranges::sort(has);
  if (has.empty()) {
    diag.with_help(std::format("Write `impl {} for {}:` with a method `def "
                               "contains(self, item: &{}) -> bool`.",
                               wanted, shown, item_shown));
  } else {
    diag.with_note(std::format("`{}` can be asked for {}", shown,
                               join_strings(has, ", ")));
    diag.with_help("Convert the value on the left to a type the one on the "
                   "right can be asked for.");
  }
  emit_diag(diag);
  mark_error();
}

auto checker::infer_binary(const ast::binary_expr &binary, type_id expected)
    -> type_id {
  switch (binary.op) {
  case ast::binary_op::add:
  case ast::binary_op::sub:
  case ast::binary_op::mul:
  case ast::binary_op::div:
  case ast::binary_op::mod:
  case ast::binary_op::add_wrap:
  case ast::binary_op::sub_wrap:
  case ast::binary_op::mul_wrap:
  case ast::binary_op::add_sat:
  case ast::binary_op::sub_sat:
  case ast::binary_op::mul_sat:
    return infer_arithmetic(binary, expected);

  case ast::binary_op::eq_eq:
  case ast::binary_op::bang_eq:
    return infer_comparison(binary, true);
  case ast::binary_op::lt:
  case ast::binary_op::lt_eq:
  case ast::binary_op::gt:
  case ast::binary_op::gt_eq:
    return infer_comparison(binary, false);

  case ast::binary_op::logical_and:
  case ast::binary_op::logical_or:
    if (binary.lhs != nullptr) {
      require_bool(*binary.lhs, "the left operand of a logical operator",
                   /*suggest_or_else=*/true);
    }
    if (binary.rhs != nullptr) {
      require_bool(*binary.rhs, "the right operand of a logical operator",
                   /*suggest_or_else=*/true);
    }
    return session_.types_.builtin("bool");

  case ast::binary_op::shl:
  case ast::binary_op::shr:
  case ast::binary_op::bit_and:
  case ast::binary_op::bit_or:
  case ast::binary_op::bit_xor: {
    const auto is_shift =
        binary.op == ast::binary_op::shl || binary.op == ast::binary_op::shr;
    auto lhs = binary.lhs != nullptr
                   ? strip_refs(infer_expr(*binary.lhs, expected))
                   : k_unknown_type;
    auto rhs = binary.rhs != nullptr ? strip_refs(infer_expr(*binary.rhs, lhs))
                                     : k_unknown_type;
    const auto waits = [this](type_id operand) -> bool {
      return has_open_shape(operand) && !leaf_ctxt_.is_open_number(operand);
    };
    if (!is_shift && !waits(lhs) && !waits(rhs)) {
      // Both operands are one type, so a literal takes the other's.
      solve_leaves(lhs, rhs);
      lhs = settle(lhs);
      rhs = settle(rhs);
    }
    read_as_other(lhs, rhs);
    lhs = settle_as_integer(lhs);
    rhs = settle_as_integer(rhs);
    for (const auto operand : {lhs, rhs}) {
      if (is_rigid_param(operand) &&
          domain_all(operand, [&](type_id m) -> bool {
            return session_.types_.is_integer(m);
          })) {
        continue;
      }
      if (!session_.types_.is_unknown(operand) &&
          !session_.types_.is_integer(operand)) {
        if (report_old_pipe(binary, rhs)) {
          return k_error_type;
        }
        error(binary.span,
              std::format("operator `{}` requires integer operands, found "
                          "`{}`",
                          ast::binary_op_name(binary.op),
                          session_.types_.display(operand)),
              "not an integer value");
        return k_error_type;
      }
    }
    if (has_open_shape(lhs) || has_open_shape(rhs)) {
      check_when_known(std::format("`{}`", ast::binary_op_name(binary.op)),
                       has_open_shape(lhs) ? lhs : rhs, known_enough::shape,
                       {binary.lhs.get(), binary.rhs.get()},
                       std::vector<type_id>{}, [this, &binary]() -> void {
                         (void)infer_binary(binary, k_unknown_type);
                       });
      return session_.types_.is_integer(rhs) ? rhs : lhs;
    }
    if (!is_shift && lhs != rhs && !session_.types_.is_unknown(lhs) &&
        !session_.types_.is_unknown(rhs)) {
      const auto from = session_.types_.display(rhs);
      const auto to = session_.types_.display(lhs);
      error_with_help(
          binary.span,
          std::format("operator `{}` needs two operands of one type, found "
                      "`{}` and `{}`",
                      ast::binary_op_name(binary.op), to, from),
          "operands have different types",
          std::format("Convert one of them, like `(...) as {}`.", to));
      return k_error_type;
    }
    return session_.types_.is_integer(lhs) ? lhs : rhs;
  }

  case ast::binary_op::range:
  case ast::binary_op::range_inclusive: {
    // An expected `range[E]` seeds *both* bounds with `E`. Without it the
    // left bound is inferred blind, so `0..n` with `n: usize` takes its
    // element type from the bare literal `0` — an `int32` — and comes out
    // as `range[int32]` even where a `range[usize]` was asked for. That
    // matters now that a range can select an impl (`index[range[usize]]`):
    // an element type decided by which side happens to be a literal would
    // pick the wrong one, or none.
    const auto hint = range_element_type(expected).value_or(k_unknown_type);
    auto lhs = binary.lhs != nullptr ? strip_refs(infer_expr(*binary.lhs, hint))
                                     : k_unknown_type;
    auto rhs =
        binary.rhs != nullptr
            ? strip_refs(infer_expr(
                  *binary.rhs, session_.types_.is_unknown(hint) ? lhs : hint))
            : k_unknown_type;
    // Both bounds name the one element type, so tie them before choosing:
    // `0..10` is two literal leaves that must agree, and the range is a
    // `range[?a]` whose `?a` a use of the loop variable (or, failing
    // that, the last resort) settles.
    solve_leaves(lhs, rhs);
    // An end nothing has typed yet, like `from` after `let from = 2`, takes
    // the type asked for.
    if (const auto open = settle(lhs); is_range_end(hint) &&
                                       !session_.types_.is_unknown(hint) &&
                                       leaf_ctxt_.is_open_number(open)) {
      solve_leaves(hint, open);
    }
    lhs = settle(lhs);
    rhs = settle(rhs);
    read_as_other(lhs, rhs);
    if (!check_range_bounds(binary, lhs, rhs)) {
      return k_error_type;
    }
    // The bounds decide, not the hint: `i..j` with `int32` bounds is a
    // `range[int32]` wherever it is written.
    const auto is_known = [&](type_id type) -> bool {
      return type != k_unknown_type && !session_.types_.is_unknown(type) &&
             is_range_end(type);
    };
    const auto element = is_known(lhs)                   ? lhs
                         : is_known(rhs)                 ? rhs
                         : leaf_ctxt_.is_open_float(lhs) ? lhs
                         : is_known(hint)                ? hint
                         : has_open_shape(lhs)           ? lhs
                         : has_open_shape(rhs)           ? rhs
                                                         : k_unknown_type;
    return resolve_range_type(element, binary);
  }

  }
  return k_unknown_type;
}

/// Types a unary operator: `-` requires (and preserves) a numeric
/// operand, `not` requires and yields `bool`, `~` requires (and preserves)
/// an integer operand, `*` (deref) unwraps a pointer/reference, and
/// `&`/`&mut` wrap the operand in a reference type.
/// `&p[i]` / `&mut p[i]` where `p` is a raw pointer: the *offset address*,
/// `p + i`, and so a pointer again rather than a borrow
/// (`spec/specification/03-advanced/38-machine-layer.md`: "`&p[i]` is the
/// offset address"). Typing it as `&T` instead left the machine layer
/// with no way to express pointer arithmetic at all — the one thing a
/// raw pointer is for. `nullopt` when this isn't that shape, leaving the
/// ordinary borrow rules to run.
/// An expected `&T`/`&mut T` wins over it: a reference to the element and
/// an offset address are the same address at runtime, and an `index_mut`
/// impl body writing `&mut self.data[i]` against a declared `&mut T` means
/// the reference. Only where no reference is expected does the
/// machine-layer reading apply.
auto checker::raw_pointer_element_address(const ast::unary_expr &unary,
                                          type_id expected)
    -> std::optional<type_id> {
  const auto *index_node =
      ast::as<const ast::index_expr>(ast::without_groups(unary.operand.get()));
  if (index_node == nullptr) {
    return std::nullopt;
  }
  if (session_.types_.entry(expected).kind == type_kind::ref_kind) {
    return std::nullopt;
  }
  const auto &index = *index_node;
  if (index.object == nullptr) {
    return std::nullopt;
  }
  const auto object =
      strip_refs(base_shape(infer_expr(*index.object, k_unknown_type)));
  const auto &entry = session_.types_.entry(object);
  if (entry.kind != type_kind::ptr_kind) {
    return std::nullopt;
  }
  // The offset address carries the pointer's own mutability: `&p[i]` on a
  // `*mut T` is a `*mut T`, on a `*T` a `*T`. `&` and `&mut` agree here
  // because neither is a borrow — an address into raw memory is as
  // writable as the pointer it came from, no more and no less.
  return session_.types_.ptr_to(entry.result, entry.is_mut);
}

auto checker::check_neg_operand(const ast::unary_expr &unary, type_id target)
    -> type_id {
  if (is_unsigned_integer(target)) {
    report_negated_unsigned(unary.span, target);
    return k_error_type;
  }
  if (session_.types_.is_numeric(target)) {
    return target;
  }
  const auto entry = session_.types_.entry(target);
  // The operator means the standard trait, not a module's own `neg`.
  const auto *trait = standard_trait("neg");
  const auto declared = entry.kind == type_kind::struct_kind ||
                        entry.kind == type_kind::sum_kind ||
                        entry.kind == type_kind::opaque_kind;
  const auto *method = operator_method(target, trait, "neg");
  if (method != nullptr && unary.operand != nullptr &&
      !method->decl->params.empty() &&
      param_name_of(method->decl->params.front()) == "self") {
    // An impl over a generic target is compiled for this operand type
    // first, so the call names a real function (as for a binary operator).
    const auto *callee =
        instantiate_impl_method_for(unary, *method, entry, target);
    session_.operator_dispatches_[&unary] = resolved_callee{
        .decl = callee != nullptr ? callee : method->decl,
        .owner_module = method->owner->module_name,
        .impl_target_type = callee != nullptr ? "" : entry.name,
        .receiver = unary.operand.get()};
    if (callee == nullptr) {
      session_.operator_dispatches_[&unary].template_args =
          dispatch_template_args(*method, target, generic_solution{});
    }
    record_operand_lending(*unary.operand, target);
    const auto output = impl_method_result(target, *method);
    return output == k_unknown_type ? target : output;
  }
  const auto shown = session_.types_.display(target);
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("unary `-` requires a numeric operand, found `{}`", shown),
      file_.file_id_);
  diag.with_label(unary.span,
                  std::format("`{}` is not a number and does not implement "
                              "`neg`",
                              shown));
  if (const auto *other =
          trait != nullptr ? same_name_impl_trait(target, *trait) : nullptr) {
    diag.with_note(same_name_trait_note(*other, "unary `-`"));
  }
  if (declared) {
    diag.with_help(std::format("Add `impl neg for {}` to support unary `-`.",
                               entry.name));
  }
  emit_diag(diag);
  mark_error();
  return k_error_type;
}

auto checker::defer_neg_dispatch(const ast::unary_expr &unary, type_id operand)
    -> void {
  if (function_.current_template_ == nullptr ||
      !mentions_template_param(operand)) {
    return;
  }
  defer_to_instances(
      unary, [this, &unary, operand](instance_subst &subst) -> void {
        const auto &clone = *clone_of(subst, &unary);
        const auto target =
            strip_refs(base_shape(substitute_type(operand, subst)));
        if (session_.types_.is_unknown(target) ||
            mentions_template_param(target)) {
          return;
        }
        (void)check_neg_operand(clone, target);
      });
}

auto checker::borrow_decided_by_bound(const ast::index_expr &index) -> bool {
  const auto object = strip_refs(infer_expr(*index.object, k_unknown_type));
  if (only_bounds_say(object)) {
    return is_rigid_param(object);
  }
  if (facts_of(object).empty()) {
    return false;
  }
  const auto key = strip_refs(infer_key(index, object));
  return index_decided_by_bound(object, "index_mut", key) ||
         index_decided_by_bound(object, "index_view_mut", key);
}

auto checker::record_place_type(const ast::expr &place, type_id type) -> void {
  record_expr_type(place, type);
  if (const auto *group = ast::as<const ast::group_expr>(&place);
      group != nullptr && group->inner != nullptr) {
    record_place_type(*group->inner, type);
  }
}

auto checker::infer_unary(const ast::unary_expr &unary, type_id expected)
    -> type_id {
  // `-<number literal>` is checked as a unit rather than inferring the
  // literal generically first: an integer literal's *magnitude* (e.g.
  // `128`) is one more than its type's positive max when it names that
  // type's minimum value (e.g. `-128` as `int8`), so the fit check must know
  // a negation is about to apply before it runs, not after.
  if (unary.op == ast::unary_op::neg && unary.operand != nullptr) {
    if (const auto *lit = ast::as<const ast::literal_expr>(unary.operand.get());
        lit != nullptr && (lit->lit_kind == token_kind::int_lit ||
                           lit->lit_kind == token_kind::float_lit)) {
      const auto result_type = infer_literal(*lit, expected, /*negated=*/true);
      record_expr_type(*lit, result_type);
      return result_type;
    }
    // `-<int literal> as <Type>` parses as `-(<int literal> as <Type>)`
    // (`as` binds tighter than unary `-`), so the literal's immediate
    // parent is the cast, not this unary node. Without this, the cast's
    // own operand check (which never sees `negated`) rejects e.g.
    // `-2147483648 as int32` as a positive-value overflow even though
    // `-2147483648` is exactly `int32::min`.
    if (const auto *cast = ast::as<const ast::cast_expr>(unary.operand.get());
        cast != nullptr && cast->operand != nullptr) {
      if (const auto *lit =
              ast::as<const ast::literal_expr>(cast->operand.get());
          lit != nullptr && lit->lit_kind == token_kind::int_lit) {
        const auto target =
            cast->target_type != nullptr
                ? resolve_type(*cast->target_type, current_resolve_ctx())
                : expected;
        const auto result_type = infer_literal(*lit, target,
                                               /*negated=*/true);
        record_expr_type(*lit, result_type);
        record_expr_type(*cast, result_type);
        return result_type;
      }
    }
  }
  // Parentheses around a place do not change what `&` or `&mut` lends.
  const auto *place = ast::without_groups(unary.operand.get());
  if (const auto *index = ast::as<const ast::index_expr>(place);
      unary.op == ast::unary_op::addr_of_mut && index != nullptr &&
      index->object != nullptr &&
      borrow_decided_by_bound(*index)) {
    // The operand is not read: the element is borrowed through the bound,
    // whether or not it is `copy`.
    const auto object = strip_refs(infer_expr(*index->object, k_unknown_type));
    const auto key = strip_refs(infer_key(*index, object));
    if (const auto root = place_of(*index).root; !root.empty()) {
      invalidate_facts(root);
    }
    const auto borrowed =
        infer_bound_index_mut(*index, object, key, unary.span);
    record_place_type(*unary.operand, borrowed);
    return borrowed;
  }
  if (unary.op == ast::unary_op::addr_of) {
    cache_.borrowed_operand_ = place;
  }
  const auto operand =
      unary.operand != nullptr
          ? infer_expr(*unary.operand,
                       unary.op == ast::unary_op::neg ? expected
                       : literal_takes_type(unary, expected)
                           ? strip_refs(settle(expected))
                           : k_unknown_type)
          : k_unknown_type;
  if (operand == k_error_type) {
    return k_error_type; // Its own report is enough.
  }
  // `not` is defined on `bool` alone, so it fixes an open operand to `bool`,
  // as passing it to a `bool` parameter would.
  const auto stripped = unary.op == ast::unary_op::logical_not
                            ? settle_as_bool(operand)
                            : strip_refs(operand);
  const auto open_operand = has_open_shape(stripped);
  if (held_.probing != nullptr && open_operand &&
      unary.op == ast::unary_op::bit_not) {
    note_probe_use(stripped, standard_concept("integer"), "`~`", unary.span);
  }

  switch (unary.op) {
  case ast::unary_op::neg:
    if (mentions_type_var(leaf_ctxt_.zonk(stripped))) {
      // The operator is chosen once the operand settles: the builtin one for
      // a number, an impl's `neg` otherwise. In a probed body it implies
      // `neg` on the operand.
      const auto result = open_operator_result(stripped);
      const auto binds = result == stripped ? std::vector<type_id>{}
                                            : std::vector<type_id>{result};
      defer_method_call(
          "unary `-`", stripped, binds,
          [this, &unary, stripped, result](type_id settled) -> void {
            const auto target = strip_refs(base_shape(settled));
            if (mentions_type_param(target)) {
              defer_neg_dispatch(unary, target);
              return;
            }
            if (session_.types_.is_unknown(target)) {
              return;
            }
            const auto output = check_neg_operand(unary, target);
            if (result != stripped && output != k_unknown_type) {
              solve_leaves(output, result);
            }
          });
      if (held_.probing != nullptr) {
        note_probe_use(stripped, standard_trait("neg"), "unary `-`",
                       unary.span);
        pending_method_calls_.back().accounted = true;
      }
      return result;
    }
    if (decided_by_bound(stripped, standard_trait("neg"))) {
      if (domain_all(stripped, [&](type_id m) -> bool {
            return session_.types_.is_float(m) ||
                   is_signed_integer_name(session_.types_.entry(m).name);
          })) {
        return stripped;
      }
      const auto fact =
          require_bound_operator(unary.span, stripped, "neg", "-");
      if (!fact.has_value()) {
        return k_error_type;
      }
      // A call of `neg` through the bound, which the template builds; each
      // instance names its own operator.
      if (auto record = bound_method_call(stripped, *fact, "neg",
                                          unary.operand.get())) {
        session_.operator_dispatches_[&unary] = *std::move(record);
        record_operand_lending(*unary.operand, stripped);
      }
      if (mentions_existential(stripped)) {
        with_revealed(stripped, [this, &unary](type_id operand) -> void {
          defer_neg_dispatch(unary, operand);
          (void)check_neg_operand(unary, operand);
        });
      } else {
        defer_neg_dispatch(unary, stripped);
      }
      const auto output = bound_assoc_type(*fact, stripped, "output");
      return output == k_unknown_type ? stripped : output;
    }
    if (session_.types_.is_unknown(stripped)) {
      return stripped;
    }
    // An operand written in a template's parameters (`-w` on a `wrap[T]`)
    // names a generic impl's method; each instance names its own.
    defer_neg_dispatch(unary, stripped);
    return check_neg_operand(unary, leaf_ctxt_.zonk(stripped));
  case ast::unary_op::logical_not:
    if (!session_.types_.is_unknown(stripped) &&
        !session_.types_.is_boolean(stripped)) {
      error(unary.span,
            std::format("`not` requires a `bool` operand, found `{}`",
                        session_.types_.display(stripped)),
            "expected `bool` here");
    }
    return session_.types_.builtin("bool");
  case ast::unary_op::bit_not: {
    const auto integer = settle_as_integer(stripped);
    if (!session_.types_.is_unknown(integer) &&
        !session_.types_.is_integer(integer)) {
      error(unary.span,
            std::format("`~` requires an integer operand, found `{}`",
                        session_.types_.display(integer)),
            "not an integer value");
    }
    return integer;
  }
  case ast::unary_op::deref: {
    // What a deref reads is chosen by the operand's head — a borrow, a
    // pointer — so a head still open is owed its answer now. A reference's
    // head is its own: `demand_shape` looks through references, and would
    // spend a default on the pointee (`*m = 7` with `m: &mut list-element`
    // settling the element to `int32` before a later annotation is heard).
    const auto zonked = leaf_ctxt_.zonk(operand);
    const auto shaped =
        session_.types_.entry(zonked).kind == type_kind::ref_kind
            ? zonked
            : demand_shape(operand);
    const auto &entry = session_.types_.entry(shaped);
    if (entry.kind == type_kind::type_var_kind) {
      return infer_when_known(unary, "`*`", shaped, known_enough::shape,
                              {unary.operand.get()});
    }
    if (entry.kind == type_kind::ptr_kind) {
      require_machine_context(unary.span, "dereferencing a raw pointer");
      return entry.result;
    }
    if (entry.kind == type_kind::ref_kind) {
      // A `&T`/`&mut T` is a checked borrow, not raw memory — never gated.
      return entry.result;
    }
    // A handle that implements `deref` (spec ch. 18): `*h` reads the
    // target `h.deref()` lends.
    if (unary.operand != nullptr) {
      if (const auto target =
              deref_operator_target(*unary.operand, stripped, unary.span)) {
        return *target;
      }
    }
    if (cannot_be_dereferenced(entry) || is_rigid_param(stripped)) {
      report_deref_of_non_reference(unary, stripped);
      return k_error_type;
    }
    return k_unknown_type;
  }
  case ast::unary_op::addr_of: {
    if (const auto offset = raw_pointer_element_address(unary, expected)) {
      return *offset;
    }
    // `&v[i]` on a user type: `v[i]` alone already dispatched to `index`'s
    // `index_at` (an ordinary read) by the `infer_expr` call above — but an
    // enclosing `&` means a read-only interior reference was wanted
    // instead, which only `index_ref`'s `at_ref` can hand out (a user
    // type has no directly addressable element the way a list/array/slice
    // does). Re-dispatch here rather than in `infer_index`, which has no
    // way to know about this enclosing `&` at the point it runs — the
    // mirror of `addr_of_mut`'s identical `index_mut` re-dispatch below
    // (spec/todo.md item 17).
    //
    // Guarded to skip a range-index read (`v[a..b]`, already typed
    // `slice[T]` by the plain read above): a sub-view is already a
    // complete, already-immutable value with nothing to re-borrow, the
    // same reason `index_ref` documents no impl exists for a range key —
    // `&v[a..b]` should stay a plain `&slice[T]`, not misfire into
    // `index_ref`'s single-element `at_ref` and report a bogus key-type
    // mismatch.
    const auto &stripped_entry_for_index = session_.types_.entry(stripped);
    if (place != nullptr && place->kind == ast::node_kind::index_expr &&
        !(stripped_entry_for_index.kind == type_kind::builtin_generic_kind &&
          stripped_entry_for_index.name == "slice")) {
      const auto &index = ast::cast<const ast::index_expr>(*place);
      if (index.object != nullptr) {
        // Chosen from the head alone; the instance waits for the
        // elements (`dispatch_index_when_settled`).
        const auto object_type =
            base_shape(demand_shape(
                base_shape(infer_expr(*index.object, k_unknown_type))));
        if (has_open_shape(object_type)) {
          return infer_when_known(unary, "`&` on an element", object_type,
                                  known_enough::shape,
                                  {unary.operand.get(), &index,
                                   index.object.get(), index.key()});
        }
        const auto &object_entry =
            session_.types_.entry(strip_refs(object_type));
        if (object_entry.kind == type_kind::struct_kind ||
            object_entry.kind == type_kind::sum_kind ||
            object_entry.kind == type_kind::opaque_kind) {
          if (stripped == k_error_type) {
            // The read dispatch this `&` sits on top of already rejected
            // the key (`report_index_key`); re-dispatching against
            // `index_ref` would report the same mismatch a second time in
            // the trait's own words.
            return k_error_type;
          }
          if (has_impl(object_type, standard_trait("index_ref"))) {
            const auto result = require_index_ref_trait(
                index, object_type, recorded_key_type(index));
            if (!session_.types_.is_unknown(result)) {
              record_place_type(*unary.operand, result);
              // `at_ref`'s `&T` is the address of the element, so it
              // stands as the whole `&v[i]`.
              return result;
            }
          } else if (has_impl(object_type, standard_trait("index"))) {
            error_with_help(
                unary.span,
                std::format("cannot borrow `{}[...]` this way",
                            session_.types_.display(strip_refs(object_type))),
                std::format(
                    "`{}` can be read at an index but has no `index_ref` "
                    "impl",
                    session_.types_.display(strip_refs(object_type))),
                std::format(
                    "Taking an interior reference is a separate capability "
                    "from reading by value. Add:\n\n    impl "
                    "index_ref[usize] for {}:\n"
                    "        def at_ref(self, i: usize) -> &...:\n"
                    "            ...",
                    object_entry.name));
            return k_error_type;
          }
        }
      }
    }
    return session_.types_.ref_to(stripped, false);
  }
  case ast::unary_op::addr_of_mut: {
    if (const auto offset = raw_pointer_element_address(unary, expected)) {
      return *offset;
    }
    if (unary.operand != nullptr) {
      if (const auto wait = place_wait(*unary.operand)) {
        auto parts = std::vector<const ast::expr *>{unary.operand.get()};
        if (const auto *index =
                ast::as<const ast::index_expr>(place)) {
          parts.push_back(index);
          parts.push_back(index->object.get());
          parts.push_back(index->key());
        }
        return infer_when_known(unary, "`&mut`", wait->subject, wait->enough,
                                parts);
      }
    }
    // Lending a value mutably hands someone else the right to change it, so
    // nothing known about it survives the loan. The design doc is explicit
    // that narrowing does not flow through an `&mut`
    // (`spec/dependent-types-design.md` §5.1); this is where that is
    // enforced, rather than by trying to track what the callee does.
    if (unary.operand != nullptr) {
      if (const auto root = place_of(*unary.operand).root; !root.empty()) {
        invalidate_facts(root);
      }
      if (record_write_through_deref_mut(*unary.operand, "mutably borrow")) {
        // Borrowed through `deref_mut`.
      } else if (const auto handle = place_through_deref(*unary.operand)) {
        report_write_through_deref(unary.span, *handle, "mutably borrow");
        return k_error_type;
      }
    }
    // `&mut container[a..b]` — `infer_index`'s range-slice result is
    // always the immutable `slice[T]` (the same range-index expression
    // written bare, or under a plain `&`, should stay immutable) — but
    // wrapped directly in `&mut`, the intent is a mutable sub-view, so
    // upgrade it to `slice_mut[T]` here rather than teaching `infer_index`
    // about an enclosing-expression context it otherwise has no reason to
    // know about.
    if (place != nullptr && place->kind == ast::node_kind::index_expr) {
      // A user type (a `list`) hands out its mutable sub-view through its
      // own `index_view_mut`, below; only a builtin container is upgraded here.
      const auto user_object = [&] -> bool {
        const auto &operand_index =
            ast::cast<const ast::index_expr>(*place);
        if (operand_index.object == nullptr) {
          return false;
        }
        const auto found =
            session_.node_types_.find(operand_index.object.get());
        if (found == session_.node_types_.end()) {
          return false;
        }
        const auto user_type = strip_refs(settle(found->second));
        const auto entry = session_.types_.entry(user_type);
        return (entry.kind == type_kind::struct_kind ||
                entry.kind == type_kind::sum_kind ||
                entry.kind == type_kind::opaque_kind) &&
               (has_impl(user_type, standard_trait("index_mut")) ||
                has_impl(user_type, standard_trait("index_view_mut")));
      };
      const auto &stripped_entry = session_.types_.entry(stripped);
      if (stripped_entry.kind == type_kind::builtin_generic_kind &&
          stripped_entry.name == "slice" && !user_object()) {
        const auto element = stripped_entry.args.empty()
                                 ? k_unknown_type
                                 : stripped_entry.args[0];
        const auto view =
            session_.types_.builtin_generic("slice_mut", {element});
        // The sub-view itself is the mutable one, so lowering builds a
        // `slice_mut[T]` and lends it.
        record_place_type(*unary.operand, view);
        return session_.types_.ref_to(view, true);
      }
      // `&mut v[i]` on a user type: `v[i]` alone already dispatched to
      // `index`'s `index_at` (an ordinary read) by the `infer_expr` call above
      // — but an enclosing `&mut` means a mutable interior reference was wanted
      // instead, which only `index_mut`'s `at_mut` can hand out (a user type
      // has no directly addressable element the way a list/array/slice does).
      // Re-dispatch here rather than in `infer_index`, which has no way to know
      // about this enclosing
      // `&mut` at the point it runs.
      const auto &index = ast::cast<const ast::index_expr>(*place);
      if (index.object != nullptr) {
        // Chosen from the head alone; the instance waits for the
        // elements (`dispatch_index_when_settled`).
        const auto object_type =
            base_shape(demand_shape(
                base_shape(infer_expr(*index.object, k_unknown_type))));
        const auto &object_entry =
            session_.types_.entry(strip_refs(object_type));
        if (object_entry.kind == type_kind::struct_kind ||
            object_entry.kind == type_kind::sum_kind ||
            object_entry.kind == type_kind::opaque_kind) {
          if (stripped == k_error_type) {
            // The read dispatch this `&mut` sits on top of already
            // rejected the key (`report_index_key`); re-dispatching against
            // `index_mut` would report the same mismatch a second time in
            // the trait's own words.
            return k_error_type;
          }
          if (has_impl(object_type, standard_trait("index_mut")) ||
              has_impl(object_type, standard_trait("index_view_mut"))) {
            const auto result = require_index_mut_trait(
                index, object_type, recorded_key_type(index));
            if (!session_.types_.is_unknown(result)) {
              record_place_type(*unary.operand, result);
              return result;
            }
          } else if (has_impl(object_type, standard_trait("index"))) {
            error_with_help(
                unary.span,
                std::format("cannot borrow `{}[...]` mutably",
                            session_.types_.display(strip_refs(object_type))),
                std::format(
                    "`{}` can be read at an index but has no `index_mut` "
                    "impl",
                    session_.types_.display(strip_refs(object_type))),
                std::format("Taking a mutable interior reference is a separate "
                            "capability from reading. Add:\n\n    impl "
                            "index_mut[usize] for {}:\n"
                            "        def at_mut(mut self, i: usize) -> "
                            "&mut ...:\n            ...",
                            object_entry.name));
            return k_error_type;
          }
        }
      }
    }
    // `&mut r` with an `r` that holds a reference lends what `r` points at,
    // unless a `&mut` to the reference itself is asked for.
    const auto &wanted = session_.types_.entry(settle(expected));
    if (wanted.kind == type_kind::ref_kind && wanted.is_mut &&
        session_.types_.entry(settle(wanted.result)).kind ==
            type_kind::ref_kind &&
        session_.types_.entry(settle(operand)).kind == type_kind::ref_kind) {
      return session_.types_.ref_to(settle(operand), true);
    }
    return session_.types_.ref_to(stripped, true);
  }
  }
  return k_unknown_type;
}

} // namespace cinder::semantic::detail
