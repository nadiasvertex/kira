#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

// ==========================================================================
//  Statements
// ==========================================================================

/// Human-readable phrase for a binding's origin, used in the "declared
/// here" note on an immutable-assignment error (e.g. "bound with `let`").
auto checker::binding_origin_description(binding_origin origin)
    -> std::string_view {
  switch (origin) {
  case binding_origin::let_binding:
    return "bound with `let`";
  case binding_origin::pattern_binding:
  case binding_origin::pattern_alias:
  case binding_origin::pattern_alias_mut:
    return "bound by a pattern";
  case binding_origin::ref_pattern:
    return "bound by a `&` pattern";
  case binding_origin::parameter:
    return "a parameter";
  case binding_origin::var_binding:
    return "declared with `var`";
  case binding_origin::mut_binding:
    return "declared with `mut`";
  case binding_origin::synthetic:
    return "introduced here";
  }
  return "bound here";
}

/// Checks an assignment statement: a plain identifier target must not be
/// `let`/pattern-bound; a computed target (field/index chain) is checked
/// for mutation through a `let`-bound root; a compound-assignment
/// operator (`+=` etc.) requires a numeric target; and the assigned
/// value's type is checked against the target's type.
/// If `target` is `v[i]` with `v` a user struct/sum/opaque, resolves the
/// write against `index_set` and answers the element type the assigned
/// value must have. `nullopt` for every other assignment shape, including
/// an index into a builtin container, which keeps its direct store.
auto checker::check_user_index_assignment(const ast::expr &target,
                                          bool compound)
    -> std::optional<type_id> {
  if (target.kind != ast::node_kind::index_expr) {
    return std::nullopt;
  }
  const auto &index = ast::cast<const ast::index_expr>(target);
  if (index.object == nullptr) {
    return std::nullopt;
  }
  // Chosen from the head alone; the instance waits for the elements
  // (`dispatch_index_when_settled`), and the assigned value is checked
  // against the element leaf, which is often what settles it.
  const auto object = base_shape(
      demand_shape(base_shape(infer_expr(*index.object, k_unknown_type))));
  const auto &entry = session_.types_.entry(object);
  const auto rigid = is_rigid_param(object);
  if (entry.kind != type_kind::struct_kind &&
      entry.kind != type_kind::sum_kind &&
      entry.kind != type_kind::opaque_kind && !rigid &&
      facts_of(object).empty()) {
    return std::nullopt;
  }
  const auto key = strip_refs(infer_key(index, object));
  const auto bounded =
      rigid ||
      (compound ? index_decided_by_bound(object, "index_mut", key) ||
                      index_decided_by_bound(object, "index_view_mut", key)
                : index_decided_by_bound(object, "index_set", key));
  if (!bounded && entry.kind != type_kind::struct_kind &&
      entry.kind != type_kind::sum_kind &&
      entry.kind != type_kind::opaque_kind) {
    return std::nullopt;
  }
  // `v[i] op= x` with no `at_mut` for this key reads the element and stores
  // the result, with `index_at` and `set_at`.
  const auto read_and_store = [&](type_id read, type_id stored) -> type_id {
    record_expr_type(target, stored);
    if (read == k_error_type || stored == k_error_type) {
      return k_error_type;
    }
    if (!session_.types_.is_unknown(key) && !value_is_copy(key)) {
      const auto shown = session_.types_.display(strip_refs(object));
      error_with_help(
          index.key()->span,
          std::format("`{}[...]` cannot be changed with this key", shown),
          std::format("`{}` may not be `copy`, and the key is used twice",
                      session_.types_.display(key)),
          std::format("The element is read with `index_at` and stored with "
                      "`set_at`, and each takes the key. Make the key's type "
                      "`copy`, or give `{}` the trait `index_mut`, which "
                      "changes the element in place.",
                      shown));
      return k_error_type;
    }
    type_mismatch(target.span, stored, strip_refs(read),
                  "from the value `set_at` stores");
    return stored;
  };
  if (bounded && compound) {
    // The element is read and written in place, so `index_mut` is enough.
    const auto borrowed =
        infer_bound_index_mut(index, object, key, target.span);
    const auto element =
        borrowed == k_error_type ? borrowed : strip_refs(borrowed);
    record_expr_type(target, element);
    return element;
  }
  if (bounded) {
    const auto element = infer_bound_index_set(index, object, key);
    record_expr_type(target, element);
    return element;
  }
  // `v[i] += x` reads and writes the element in place, through `at_mut`.
  const auto by_mut =
      compound ? mutable_index_method(strip_refs(object), key) : std::nullopt;
  const auto in_place =
      by_mut.has_value() && by_mut->trait == standard_trait("index_mut");
  if (compound && !in_place) {
    const auto stored = require_index_set_trait(index, object, key);
    return read_and_store(stored == k_error_type
                              ? stored
                              : require_index_trait(index, object, key),
                          stored);
  }
  if (in_place) {
    // The operator's method borrows the old value through `at_ref`.
    record_index_ref_dispatch(index, strip_refs(object), key);
  }
  const auto element =
      in_place ? strip_refs(require_index_mut_trait(index, object, key))
               : require_index_set_trait(index, object, key);
  record_expr_type(target, element);
  return element;
}

auto checker::assign_when_known(const ast::assign_stmt &stmt,
                                const open_wait &wait,
                                std::vector<const ast::expr *> parts) -> void {
  if (stmt.value != nullptr && !replayed_exprs_.contains(stmt.value.get())) {
    infer_expr(*stmt.value, k_unknown_type);
  }
  parts.push_back(stmt.value.get());
  check_when_known("an assignment", wait.subject, wait.enough, parts,
                   std::nullopt,
                   [this, &stmt]() -> void { check_assignment(stmt); });
}

auto checker::note_probe_compound(const ast::assign_stmt &stmt, type_id target)
    -> void {
  const auto op = ast::compound_assign_op(stmt.op);
  const auto trait =
      op.has_value() ? ast::overload_trait_of(*op) : std::string_view{};
  if (held_.probing == nullptr || trait.empty() || stmt.value == nullptr) {
    return;
  }
  const auto is_leaf = [this](type_id type) -> bool {
    return session_.types_.entry(type).kind == type_kind::type_var_kind;
  };
  const auto found = session_.node_types_.find(stmt.value.get());
  const auto value = found != session_.node_types_.end()
                         ? leaf_ctxt_.zonk(found->second)
                         : k_unknown_type;
  if (!is_leaf(leaf_ctxt_.zonk(target)) ||
      (!is_leaf(value) && !session_.types_.is_numeric(value))) {
    return;
  }
  // The operands of `x += y` agree, as those of `x + y` do.
  solve_leaves(target, value);
  note_probe_use(target, standard_trait(trait),
                 std::format("`{}=`", ast::binary_op_name(*op)), stmt.span);
  pending_method_calls_.back().accounted = true;
}

auto checker::writes_through_a_part(const ast::expr &target) -> bool {
  const auto points_elsewhere = [this](type_id type) -> bool {
    const auto kind = session_.types_.entry(settle(type)).kind;
    return kind == type_kind::ref_kind || kind == type_kind::ptr_kind;
  };
  const ast::expr *object = nullptr;
  if (const auto *field = ast::as<const ast::field_expr>(&target)) {
    object = field->object.get();
  } else if (const auto *index = ast::as<const ast::index_expr>(&target)) {
    object = index->object.get();
  } else if (const auto *path = ast::as<const ast::module_path_expr>(&target)) {
    // `h.p.n` is one node: follow its fields from the binding at its root.
    const auto *binding = lookup_value(path->segments.front());
    auto type = binding != nullptr ? settle(binding->type) : k_unknown_type;
    for (size_t i = 1; i < path->segments.size(); ++i) {
      if (points_elsewhere(type)) {
        return true;
      }
      const auto entry = session_.types_.entry(type);
      type = struct_field_type(entry, path->segments[i])
                 .value_or(k_unknown_type);
    }
    return false;
  }
  if (object == nullptr) {
    return false;
  }
  const auto found = session_.node_types_.find(object);
  return (found != session_.node_types_.end() &&
          points_elsewhere(found->second)) ||
         writes_through_a_part(*object);
}

auto checker::check_assignment(const ast::assign_stmt &stmt) -> void {
  auto target_type = k_unknown_type;

  if (stmt.target != nullptr) {
    if (stmt.target->kind == ast::node_kind::ident_expr) {
      const auto &ident = ast::cast<const ast::ident_expr>(*stmt.target);
      if (const auto *binding = lookup_value(ident.name)) {
        target_type = settle(binding->type);
        // Unlike the "not found" branch below, this path resolves the
        // target straight from the scope binding rather than through
        // `infer_expr`, so it needs its own persistence hook — see
        // `session_.node_types_`'s doc comment.
        record_expr_type(ident, binding->type);
        if (binding->origin == binding_origin::let_binding ||
            binding->origin == binding_origin::pattern_binding ||
            binding->origin == binding_origin::pattern_alias ||
            binding->origin == binding_origin::ref_pattern) {
          auto diag =
              diagnostic(diagnostic_level::error,
                         std::format("cannot assign to immutable binding `{}`",
                                     ident.name),
                         file_.file_id_);
          diag.with_label(ident.span, "this binding is immutable");
          diag.children.push_back(
              diagnostic(
                  diagnostic_level::note,
                  std::format("`{}` is {}", ident.name,
                              binding_origin_description(binding->origin)),
                  file_.file_id_)
                  .with_label(binding->span, "binding declared here"));
          if (binding->origin == binding_origin::pattern_alias &&
              value_is_copy(target_type)) {
            diag.with_help(std::format(
                "`{0}` is a copy of part of a value reached through a shared "
                "`&` reference, so assigning to it would not change that "
                "value. To change the copy, bind it as `mut {0}`.",
                ident.name));
          } else if (binding->origin == binding_origin::pattern_alias) {
            diag.with_help(std::format(
                "`{}` names part of a value reached through a shared `&` "
                "reference, which cannot be written through. Match on a "
                "`&mut` reference to write it.",
                ident.name));
          } else if (binding->origin == binding_origin::ref_pattern) {
            diag.with_help("A name below a `&` pattern only reads what the "
                           "reference points at. To change the value, bind "
                           "the reference itself, without the `&`.");
          } else if (binding->origin == binding_origin::pattern_binding) {
            diag.with_help(std::format(
                "Bind it as `mut {}` in the pattern to allow assignment.",
                ident.name));
          } else {
            diag.with_help(std::format(
                "Declare it with `var {}` to allow reassignment, or shadow "
                "it with a new `let`.",
                ident.name));
          }
          emit_diag(diag);
          mark_error();
        }
      } else {
        target_type =
            record_expr_type(ident, resolve_ident(ident, k_unknown_type));
      }
    } else {
      if (const auto assigned_element =
              check_user_index_assignment(*stmt.target,
                                          stmt.op != ast::assign_op::assign);
          assigned_element.has_value()) {
        // `v[i] = x` on a user type dispatches to `index_set`, and must not
        // go through `infer_expr` on the target: that would resolve the
        // same syntax as a *read* against `index`, reporting "has no
        // `index` impl" for a type whose only omission is the write half.
        // It is still a write to `v`, checked below like any other.
        target_type = *assigned_element;
      } else if (const auto *index =
                     ast::as<const ast::index_expr>(stmt.target.get());
                 index != nullptr && index->object != nullptr &&
                 has_open_shape(session_.node_types_.at(index->object.get()))) {
        // `p[i] = x` calls `index_set` or stores directly by what `p` is.
        infer_key(*index, session_.node_types_.at(index->object.get()));
        assign_when_known(
            stmt,
            open_wait{.subject = session_.node_types_.at(index->object.get())},
            {index->object.get(), index->key()});
        return;
      } else {
        target_type = infer_expr(*stmt.target, k_unknown_type);
      }
      if (const auto wait = place_wait(*stmt.target)) {
        assign_when_known(stmt, *wait, {stmt.target.get()});
        return;
      }
      auto root_name = std::string{};
      if (record_write_through_deref_mut(*stmt.target, "assign to")) {
        // Written through `deref_mut`; the handle's binding was checked.
      } else if (const auto handle = place_through_deref(*stmt.target)) {
        // The binding's mutability is beside the point: no binding makes
        // a write through `deref` legal.
        report_write_through_deref(stmt.target->span, *handle, "assign to");
      } else if (const auto root = place_of(*stmt.target).root;
                 !root.empty()) {
        root_name = root;
      } else if (stmt.target->kind == ast::node_kind::module_path_expr) {
        const auto &path = ast::cast<const ast::module_path_expr>(*stmt.target);
        if (!path.segments.empty()) {
          root_name = path.segments.front();
        }
      }
      if (!root_name.empty()) {
        const auto *binding = lookup_value(root_name);
        // A reference or raw pointer binding is *itself* immutable here —
        // what is being written is the pointee, and the right to write it
        // comes from the type, not from how the pointer was bound. `let p =
        // xs.as_mut_ptr()` followed by `p[0] = 1` changes `xs`, never `p`;
        // requiring `var p` would be asking the user to declare the wrong
        // thing mutable. A write through a `&T` or `*T` is refused by the
        // ownership check, which sees every kind of write
        // (`graph_builder::reject_place_write`).
        const auto binding_kind =
            binding != nullptr ? session_.types_.entry(binding->type).kind
                               : type_kind::unknown_kind;
        const auto writes_through_indirection =
            binding_kind == type_kind::ref_kind ||
            binding_kind == type_kind::ptr_kind ||
            writes_through_a_part(*stmt.target);
        if (binding != nullptr &&
            binding->origin == binding_origin::let_binding &&
            !writes_through_indirection) {
          error_with_help(
              stmt.target->span,
              std::format("cannot mutate `{}` — it is bound with `let`",
                          root_name),
              "mutation through an immutable binding",
              std::format("Declare `{}` with `var` to allow mutation.",
                          root_name));
        } else if (binding != nullptr &&
                   binding->origin == binding_origin::pattern_binding &&
                   !writes_through_indirection) {
          error_with_help(
              stmt.target->span,
              std::format("cannot mutate `{}` — it is bound by a pattern",
                          root_name),
              "mutation through an immutable binding",
              std::format("Bind it as `mut {}` in the pattern to allow "
                          "mutation.",
                          root_name));
        }
      }
    }
    // Everything known about the assigned place's root described the *old*
    // value. Drop it once the target is typed (its place record names the
    // root) and before the new value is checked, so nothing proved about
    // `x` or `s.a` before an `x = read()` or `s.a = read()` is used after it.
    if (const auto root = place_of(*stmt.target).root; !root.empty()) {
      invalidate_facts(root);
    }
  }

  if (session_.types_.entry(settle(target_type)).kind == type_kind::ref_kind) {
    check_assignment_to_reference(stmt, settle(target_type));
    return;
  }
  const auto op = ast::compound_assign_op(stmt.op);
  const auto takes_integers =
      op == ast::binary_op::shl || op == ast::binary_op::shr ||
      op == ast::binary_op::bit_and || op == ast::binary_op::bit_or ||
      op == ast::binary_op::bit_xor;
  const auto stripped = takes_integers
                            ? settle_as_integer(settle(strip_refs(target_type)))
                            : strip_refs(target_type);
  if (stmt.op != ast::assign_op::assign && has_open_shape(stripped)) {
    // `x += y` on a number needs `y` to be one too, and on anything else
    // calls the operator's method.
    if (leaf_ctxt_.is_open_number(settle(stripped)) && stmt.value != nullptr) {
      const auto found = infer_expr(*stmt.value, k_unknown_type);
      type_mismatch(stmt.value->span, stripped, found,
                    "from the assignment target", stmt.value.get());
      if (takes_integers) {
        // The number may still turn out to be a float.
        check_when_known("an assignment", stripped, known_enough::shape,
                         {stmt.target.get(), stmt.value.get()}, std::nullopt,
                         [this, &stmt]() -> void { check_assignment(stmt); });
      }
      return;
    }
    assign_when_known(stmt, open_wait{.subject = stripped},
                      {stmt.target.get()});
    note_probe_compound(stmt, stripped);
    return;
  }
  // A type parameter whose domain holds only numbers has the builtin
  // operators, as it does for `+` (`check_bound_arithmetic`).
  const auto numeric_target =
      session_.types_.is_numeric(stripped) ||
      (session_.types_.entry(stripped).kind == type_kind::type_param_kind &&
       domain_all(stripped, [&](type_id m) -> bool {
         return session_.types_.is_numeric(m);
       }));
  const auto overloaded = stmt.op != ast::assign_op::assign &&
                          !session_.types_.is_unknown(stripped) &&
                          !numeric_target;

  if (takes_integers && session_.types_.is_float(stripped)) {
    error(stmt.span,
          std::format("operator `{}=` requires integer operands, found `{}`",
                      ast::binary_op_name(*op),
                      session_.types_.display(stripped)),
          "not an integer value");
    if (stmt.value != nullptr) {
      infer_expr(*stmt.value, k_unknown_type);
    }
    return;
  }

  if (stmt.value != nullptr) {
    const auto found =
        infer_expr(*stmt.value, overloaded ? k_unknown_type : stripped);
    // `x += y` is `x = x + y`: the operands must agree exactly as they do
    // for `+`, since numbers never convert implicitly.
    if (overloaded) {
      check_compound_dispatch(
          stmt, stripped, session_.types_.is_never(found) ? stripped : found);
    } else if (stmt.op == ast::assign_op::assign || numeric_target) {
      type_mismatch(stmt.value->span, stripped, found,
                    "from the assignment target", stmt.value.get());
    }
  } else if (overloaded) {
    check_compound_dispatch(stmt, stripped, k_unknown_type);
  }
}

/// Assigning a reference to a place that holds one makes the place point at
/// the other value. The place is not what the reference points at, so
/// `slot = 5` with a `slot: &mut int32` has to say `*slot`.
auto checker::check_assignment_to_reference(const ast::assign_stmt &stmt,
                                            type_id target) -> void {
  const auto found = stmt.value != nullptr
                         ? settle(infer_expr(*stmt.value, target))
                         : k_unknown_type;
  if (found == k_error_type || stmt.target == nullptr) {
    return;
  }
  if (stmt.op == ast::assign_op::assign &&
      session_.types_.entry(found).kind == type_kind::ref_kind) {
    type_mismatch(stmt.value->span, target, found, "from the assignment target",
                  stmt.value.get());
    return;
  }
  auto written = std::string{};
  if (const auto *name = ast::as<const ast::ident_expr>(stmt.target.get())) {
    written = name->name;
  } else if (const auto *path =
                 ast::as<const ast::module_path_expr>(stmt.target.get())) {
    written = join_strings(path->segments, ".");
  }
  const auto place = written.empty() ? std::string("the place") : written;
  const auto &entry = session_.types_.entry(target);
  error_with_help(
      stmt.target->span,
      std::format("cannot assign to {}, which is a reference",
                  written.empty() ? "this" : std::format("`{}`", written)),
      "this holds a reference",
      entry.is_mut
          ? std::format("Write `*{}` to change the value it points to.", place)
          : std::string("A `&` reference only reads the value it points to. "
                        "Take a `&mut` to change it."));
}

auto checker::check_compound_dispatch(const ast::assign_stmt &stmt,
                                      type_id target, type_id value) -> void {
  const auto op = ast::compound_assign_op(stmt.op);
  const auto trait_name =
      op.has_value() ? ast::overload_trait_of(*op) : std::string_view{};
  const auto report = [&]() -> void {
    error(stmt.span,
          std::format("compound assignment requires a numeric target, or "
                      "one whose type implements the operator, found `{}`",
                      session_.types_.display(target)),
          trait_name.empty()
              ? std::string("not a numeric value")
              : std::format("`{}` does not implement `{}`",
                            session_.types_.display(target), trait_name));
  };
  if (trait_name.empty() || stmt.target == nullptr || stmt.value == nullptr) {
    report();
    return;
  }
  if (const auto awaited = operand_to_await(target, value)) {
    check_when_known("an assignment", *awaited, known_enough::shape,
                     {stmt.target.get(), stmt.value.get()},
                     std::vector<type_id>{},
                     [this, &stmt, target, value]() -> void {
                       check_compound_dispatch(stmt, target, settle(value));
                     });
    pending_method_calls_.back().accounted = true;
    relate_operands(*awaited, target, value, std::nullopt);
    return;
  }
  // An operator a bound decides is checked once against it, as `+` is
  // (`check_bound_arithmetic`).
  if (decided_by_bound(target, standard_trait(trait_name))) {
    const auto op_text = std::format("{}=", ast::binary_op_name(*op));
    const auto fact =
        require_bound_operator(stmt.span, target, trait_name, op_text);
    if (!fact.has_value()) {
      return;
    }
    const auto value_operand = strip_refs(settle(value));
    if (!session_.types_.is_unknown(value_operand) &&
        value_operand != k_error_type && value_operand != target) {
      type_mismatch(stmt.value->span, target, value,
                    std::format("from the `{}` target", trait_name),
                    stmt.value.get());
      return;
    }
    if (bound_assoc_type(*fact, target, "output") != target) {
      error(stmt.span,
            std::format("the bound `{}: {}` does not say that `{}` gives "
                        "a `{}`, so the result cannot be assigned back",
                        session_.types_.display(target),
                        display_fact(*fact), op_text,
                        session_.types_.display(target)),
            "the result is not the target's type");
      return;
    }
    // The template calls the trait's method through the bound; each
    // instance's replay records its impl's method instead.
    if (auto record = bound_method_call(target, *fact, trait_name,
                                        stmt.target.get())) {
      session_.compound_dispatches_[&stmt] = *std::move(record);
      record_operand_lending(*stmt.target, target);
      record_operand_lending(*stmt.value, target);
    }
    if (mentions_existential(target)) {
      with_revealed(target, [this, &stmt](type_id hidden) -> void {
        check_compound_dispatch(stmt, hidden, hidden);
      });
      return;
    }
  }
  // A template's target is still written in its parameters; each instance
  // dispatches its own.
  if (function_.current_template_ != nullptr &&
      (mentions_template_param(target) || mentions_template_param(value))) {
    defer_to_instances(
        stmt, [this, &stmt, target, value](instance_subst &subst) -> void {
          check_compound_dispatch(
              ast::cast<const ast::assign_stmt>(*clone_of(subst, &stmt)),
              reveal(substitute_type(target, subst)),
              reveal(substitute_type(value, subst)));
        });
    return;
  }
  // A `string` operand is the `str` it lends, as for `+`.
  const auto operand = session_.types_.is_owned_string(target)
                           ? session_.types_.builtin("str")
                           : target;
  const auto entry = session_.types_.entry(operand); // copy: may intern
  const method_entry *method = nullptr;
  // The standard trait, not a module's own trait of the same name.
  const auto *trait = standard_trait(trait_name);
  if (entry.kind == type_kind::struct_kind ||
      entry.kind == type_kind::sum_kind ||
      entry.kind == type_kind::opaque_kind ||
      entry.kind == type_kind::builtin_kind) {
    method = operator_method(operand, trait, trait_name);
  }
  if (method == nullptr || method->decl->params.size() != 2 ||
      param_name_of(method->decl->params.front()) != "self") {
    report();
    return;
  }
  // The value is the operator's other operand: the target's own type, or
  // for a `string` target a `string` or `str`.
  const auto value_operand = strip_refs(settle(value));
  if (!session_.types_.is_unknown(value_operand) &&
      value_operand != k_error_type && value_operand != operand &&
      !(session_.types_.is_str(operand) &&
        session_.types_.is_owned_string(value_operand))) {
    type_mismatch(stmt.value->span, target, value,
                  std::format("from the `{}` target", trait_name),
                  stmt.value.get());
    return;
  }
  // The result is assigned back as it is, with no conversion: a `str`
  // target cannot hold the new `string` that `+` makes.
  const auto result = settle(impl_method_result(operand, *method));
  if (!session_.types_.is_unknown(result) && result != k_error_type &&
      (!fits(target, result) ||
       classify_conversion(session_.types_, target, result) !=
           conversion_kind::none)) {
    const auto message =
        std::format("`{}` on a `{}` gives a `{}`, which cannot be assigned "
                    "back to it",
                    trait_name, session_.types_.display(target),
                    session_.types_.display(result));
    if (session_.types_.is_str(target) &&
        session_.types_.is_owned_string(result)) {
      error_with_help(stmt.span, message, "the result is not the target's type",
                      "A `str` only borrows text, and the joined text is a new "
                      "`string` with nothing to own it. Declare the target "
                      "`string` instead of `str`.");
    } else {
      error(stmt.span, message, "the result is not the target's type");
    }
    return;
  }
  const auto *callee =
      instantiate_impl_method_for(stmt, *method, entry, operand);
  session_.compound_dispatches_[&stmt] = resolved_callee{
      .decl = callee != nullptr ? callee : method->decl,
      .owner_module = method->owner->module_name,
      .impl_target_type = callee != nullptr ? "" : std::string(entry.name),
      .receiver = stmt.target.get()};
  record_operand_lending(*stmt.target, operand);
  record_operand_lending(*stmt.value, operand);
}

/// Checks one node in statement position. Returns the node's value type so
/// blocks can surface their tail expression; bindings extend the innermost
/// scope.
/// Checks one statement-position AST node and returns its value type
/// (used as the tail-expression type when it is the last node of a
/// block). Handles every statement kind directly; a bare expression or a
/// nested declaration in statement position falls through to
/// `infer_expr`/`check_item` respectively.
auto checker::check_body_node(const ast::node &node, type_id expected_tail)
    -> type_id {
  if (node.has_error) {
    return k_unknown_type;
  }
  const auto unit = session_.types_.builtin("unit");

  switch (node.kind) {
  case ast::node_kind::let_stmt: {
    const auto &stmt = ast::cast<const ast::let_stmt>(node);
    if (const auto *lambda = generic_lambda_of(stmt)) {
      bind_generic_lambda(stmt, *lambda);
      return unit;
    }
    if (stmt.pattern != nullptr &&
        stmt.pattern->kind == ast::node_kind::binding_pattern) {
      const auto &binding =
          ast::cast<const ast::binding_pattern>(*stmt.pattern);
      if (binding.is_mut &&
          report_mutable_generic_lambda(stmt.initializer.get(),
                                        stmt.type_annotation != nullptr,
                                        binding.name)) {
        bind_value(binding.name, k_error_type, binding_origin::mut_binding,
                   binding.span);
        return unit;
      }
    }
    auto declared = k_unknown_type;
    if (stmt.type_annotation != nullptr) {
      declared = resolve_type(*stmt.type_annotation, current_resolve_ctx());
    }
    auto found = k_unknown_type;
    if (stmt.initializer != nullptr) {
      found = infer_expr(*stmt.initializer, declared);
      record_through(*stmt.initializer, found);
      if (stmt.type_annotation != nullptr) {
        type_mismatch(stmt.initializer->span, declared, found,
                      "from the annotation", stmt.initializer.get());
      }
    }
    const auto binding_type =
        stmt.type_annotation != nullptr ? declared
                                        : settle_array_literals(found);
    if (!stmt.else_body.empty()) {
      const auto tail = check_body_nodes(stmt.else_body, k_unknown_type);
      require_leaving(stmt.else_body, tail);
    }
    if (stmt.pattern != nullptr) {
      if (stmt.pattern->kind == ast::node_kind::binding_pattern) {
        const auto &binding =
            ast::cast<const ast::binding_pattern>(*stmt.pattern);
        // Bypasses check_pattern (which records this itself at its own
        // call site), so record explicitly: a later pass (the move
        // checker) needs every plain `let` binding's type keyed by its
        // pattern node, the same way a destructured binding's is.
        record_expr_type(*stmt.pattern, binding_type);
        bind_value(binding.name, binding_type,
                   binding.is_mut ? binding_origin::mut_binding
                                  : binding_origin::let_binding,
                   binding.span);
        note_untyped_literal(binding.name, stmt.initializer.get(),
                             stmt.type_annotation != nullptr);
        // A `fn` or `task` value remembers what it carries, for when it
        // crosses to another task. A `let mut` could be given another.
        if (!binding.is_mut && stmt.initializer != nullptr &&
            hides_carried(binding_type) && !function_.scopes_.empty()) {
          if (const auto it = function_.scopes_.back().find(binding.name);
              it != function_.scopes_.back().end()) {
            it->second.carried = carried_by(*stmt.initializer);
          }
        }
        // An immutable binding's type is a permanent fact about it: a `let
        // i: index[n]` is an `i < n` for the rest of the block. (A `var` is
        // deliberately *not* assumed — see `check_assignment`, which has to
        // invalidate what assignment breaks.)
        if (!binding.is_mut) {
          assume_binding(binding.name, binding_type);
          if (!function_.scopes_.empty()) {
            if (const auto it = function_.scopes_.back().find(binding.name);
                it != function_.scopes_.back().end()) {
              it->second.initializer = stmt.initializer.get();
            }
          }
          // `let n = T.name()`: a later `static if n == "int8"` narrows
          // `T` exactly as `static if T.name() == "int8"` would.
          if (stmt.initializer != nullptr) {
            if (const auto reflected = reflected_name_of(*stmt.initializer);
                reflected.has_value() &&
                stmt.initializer->kind == ast::node_kind::call_expr) {
              function_.type_name_aliases_.insert_or_assign(binding.name,
                                                            *reflected);
            } else {
              function_.type_name_aliases_.erase(binding.name);
            }
          }
          // A later compile-time expression in this body may read the
          // binding: `std.limits.min`'s `let n = T.name()` followed by
          // `static if n == "int8": ...`. The initializer is evaluated
          // only when one does, and the binding has no compile-time value
          // if it cannot be.
          if (stmt.initializer != nullptr) {
            if (function_.in_comptime_only_function_) {
              session_.comptime_let_initializers_.insert_or_assign(
                  std::pair{binding.span.start, binding.span.end},
                  stmt.initializer.get());
            }
            comptime_eval_.bind_lazy_local(binding.name, *stmt.initializer);
            // An instance knows what the template could not: `T.name()`
            // is a string there.
            defer_to_instances(stmt,
                               [this, &stmt, name = binding.name](
                                   instance_subst &subst) -> void {
                                 comptime_eval_.bind_lazy_local(
                                     name,
                                     *clone_of(subst, stmt.initializer.get()));
                               });
          }
        }
      } else {
        // The bindings own what they bind unless the value is reached
        // through a reference (`let (a, b) = &mut pair`).
        if (stmt.else_body.empty()) {
          check_irrefutable_pattern(*stmt.pattern, binding_type,
                                    strip_refs(binding_type),
                                    binding_origin::let_binding,
                                    irrefutable_position::let_binding);
        } else {
          check_owning_pattern(*stmt.pattern, binding_type,
                               strip_refs(binding_type),
                               binding_origin::let_binding);
        }
      }
    }
    return unit;
  }

  case ast::node_kind::var_stmt: {
    const auto &stmt = ast::cast<const ast::var_stmt>(node);
    if (report_mutable_generic_lambda(stmt.initializer.get(),
                                      stmt.type_annotation != nullptr,
                                      stmt.name)) {
      record_expr_type(stmt, k_error_type);
      bind_value(stmt.name, k_error_type, binding_origin::var_binding,
                 stmt.span);
      return unit;
    }
    auto declared = k_unknown_type;
    if (stmt.type_annotation != nullptr) {
      declared = resolve_type(*stmt.type_annotation, current_resolve_ctx());
    }
    auto found = k_unknown_type;
    if (stmt.initializer != nullptr) {
      found = infer_expr(*stmt.initializer, declared);
      record_through(*stmt.initializer, found);
      if (stmt.type_annotation != nullptr) {
        type_mismatch(stmt.initializer->span, declared, found,
                      "from the annotation", stmt.initializer.get());
      }
    }
    const auto binding_type =
        stmt.type_annotation != nullptr ? declared
                                        : settle_array_literals(found);
    // `var` has no pattern node to key against, so key on the statement
    // itself — a later pass (the move checker) needs this binding's type
    // and node_types is keyed generically by `const ast::node *`.
    record_expr_type(stmt, binding_type);
    bind_value(stmt.name, binding_type, binding_origin::var_binding, stmt.span);
    note_untyped_literal(stmt.name, stmt.initializer.get(),
                         stmt.type_annotation != nullptr);
    return unit;
  }

  case ast::node_kind::assign_stmt:
    check_assignment(ast::cast<const ast::assign_stmt>(node));
    return unit;

  case ast::node_kind::expr_stmt: {
    const auto &stmt = ast::cast<const ast::expr_stmt>(node);
    if (const auto *yielded = ast::as<const ast::yield_expr>(stmt.expr.get())) {
      statement_yields_.insert(yielded);
    }
    return stmt.expr != nullptr ? infer_expr(*stmt.expr, expected_tail) : unit;
  }

  case ast::node_kind::return_stmt: {
    const auto &stmt = ast::cast<const ast::return_stmt>(node);
    if (reject_task_block_exit(stmt.span, "return")) {
      if (stmt.value != nullptr) {
        infer_expr(*stmt.value, k_unknown_type);
      }
      return session_.types_.builtin("never");
    }
    if (function_.in_generator_) {
      // A generator's only output channel is `yield`; `return` just marks
      // exhaustion (translates to the iterator's `next()` returning
      // `none` forever after), so a value here would have nowhere to go.
      if (stmt.value != nullptr) {
        error_with_help(
            stmt.span,
            "`return <value>` is not allowed inside a `generator def`",
            "generators have no second return channel",
            "Use `yield` to hand values back to the caller, and a bare "
            "`return` to end the generator early.");
      }
      return session_.types_.builtin("never");
    }
    if (stmt.value != nullptr) {
      const auto expected_for_value =
          function_.checking_existential_return_ ? k_unknown_type
          : function_.inferring_return_ ? expect_inferred_return(*stmt.value)
                                        : function_.return_type_;
      const auto found = infer_expr(*stmt.value, expected_for_value);
      if (function_.checking_existential_return_) {
        join_hidden_type(type_past_arm(*stmt.value, found), stmt.value->span);
        function_.existential_returns_.push_back(stmt.value.get());
      } else if (function_.inferring_return_) {
        note_inferred_return(type_past_arm(*stmt.value, found),
                             stmt.value->span, stmt.value.get());
      } else if (function_.return_annotated_ &&
                 !accept(found, function_.return_type_, stmt.value.get())) {
        if (report_deref_if_missing(stmt.value.get(), function_.return_type_,
                                    found)) {
          mark_error();
          return session_.types_.builtin("never");
        }
        auto diag = diagnostic(
            diagnostic_level::error,
            std::format("return type mismatch: expected `{}`, found `{}`",
                        session_.types_.display(function_.return_type_),
                        session_.types_.display(found)),
            file_.file_id_);
        diag.with_label(
            stmt.value->span,
            std::format("this returns `{}`", session_.types_.display(found)));
        diag.with_note(
            std::format("the enclosing function is declared to return `{}`",
                        session_.types_.display(function_.return_type_)));
        emit_diag(diag);
        mark_error();
      } else if (function_.return_annotated_) {
        // Structurally fine — but returning into a refined return type is
        // still a narrowing, and owes the same proof an argument would.
        check_narrowing(function_.return_type_, found, stmt.value.get(),
                        stmt.value->span, "for this returned value");
      }
    } else if (!function_.checking_existential_return_ &&
               function_.return_annotated_ &&
               !session_.types_.is_unit(function_.return_type_) &&
               !session_.types_.is_unknown(function_.return_type_)) {
      error_with_help(
          stmt.span,
          std::format("bare `return` in a function that returns `{}`",
                      session_.types_.display(function_.return_type_)),
          "missing return value",
          std::format("Return a `{}` value, or change the return type to "
                      "`unit`.",
                      session_.types_.display(function_.return_type_)));
    } else if (function_.inferring_return_) {
      note_inferred_return(session_.types_.builtin("unit"), stmt.span, nullptr);
    }
    return session_.types_.builtin("never");
  }

  case ast::node_kind::if_stmt: {
    // Mirrors `infer_if_expr` (used for `if` in ordinary expression
    // position, e.g. `return if cond: a else: b`) rather than always
    // typing to `unit`: an `if` used as a block's tail statement is
    // exactly as value-producing as `match` already is below — join each
    // branch's tail type against `expected_tail` the same way. When
    // `expected_tail` is `k_unknown_type` (this `if` is a genuine
    // mid-body statement, not a tail — see `check_body_nodes`, which
    // only ever passes a real `expected_tail` to the *last* item), this
    // still ends up `unit` exactly like before.
    const auto &stmt = ast::cast<const ast::if_stmt>(node);
    auto result = check_if_branches(stmt.branches, stmt.else_body, stmt.span,
                                    expected_tail);
    if (stmt.else_body.empty() &&
        session_.types_.entry(result).name == "never") {
      // No `else`: the untaken path always exists and is implicitly
      // `unit` — an `if` whose only branch(es) purely diverge (`return`/
      // `panic`/...) must not make the whole construct register as
      // `never` itself, or a later statement in the same block becomes
      // unreachable in the type system's eyes even though control
      // genuinely falls through when the condition is false. Concretely:
      // `if cond: return x` followed by more statements — `join_branch_type`
      // adopts the branch's `never` because `result` started as
      // `k_unknown_type` (see its "found is `never`" special case), which
      // is correct when there *is* an `else` (every path is spoken for)
      // but wrong here.
      result = unit;
    }
    return result != k_unknown_type ? result : unit;
  }

  case ast::node_kind::break_stmt:
  case ast::node_kind::continue_stmt: {
    // Both are only meaningful with a loop to act on. Outside one there is
    // nothing to exit or advance, so this is an error rather than a no-op.
    if (function_.loop_depth_ == 0) {
      const auto *word =
          node.kind == ast::node_kind::break_stmt ? "break" : "continue";
      error_with_help(
          node.span, std::format("`{}` is only allowed inside a loop", word),
          std::format("there is no enclosing `while` or `for` loop for this "
                      "`{}` to act on",
                      word),
          node.kind == ast::node_kind::break_stmt
              ? "To leave a function early, use `return` instead."
              : "`continue` skips to the next iteration of a loop; if you "
                "meant to skip the rest of a function, use `return`.");
    } else if (node.kind == ast::node_kind::break_stmt) {
      broken_loops_.insert(function_.loop_);
    }
    // `never`, like `return`: control does not fall through to whatever
    // follows, so this must not constrain a surrounding block's type.
    return session_.types_.builtin("never");
  }

  case ast::node_kind::while_stmt: {
    const auto &stmt = ast::cast<const ast::while_stmt>(node);
    if (stmt.condition != nullptr) {
      require_bool(*stmt.condition, "a `while` condition");
    }
    push_scope();
    if (stmt.let_expr != nullptr && stmt.let_pattern != nullptr) {
      const auto subject = infer_expr(*stmt.let_expr, k_unknown_type);
      record_through(*stmt.let_expr, subject);
      check_owning_pattern(*stmt.let_pattern, subject, strip_refs(subject),
                           binding_origin::pattern_binding);
    }
    ++function_.loop_depth_;
    const auto outer = std::exchange(function_.loop_, &node);
    check_body_nodes(stmt.body, k_unknown_type);
    function_.loop_ = outer;
    --function_.loop_depth_;
    pop_scope();
    return unit;
  }

  case ast::node_kind::scope_stmt: {
    const auto &stmt = ast::cast<const ast::scope_stmt>(node);
    const auto result = check_body_nodes(stmt.body, k_unknown_type);
    // Lowering wraps the body in a block and needs its (unit) type.
    record_expr_type(stmt, unit);
    return session_.types_.entry(result).name == "never" ? result : unit;
  }

  case ast::node_kind::for_stmt: {
    const auto &stmt = ast::cast<const ast::for_stmt>(node);
    auto element = k_unknown_type;
    if (stmt.iterable != nullptr) {
      element = resolve_loop_iterable(*stmt.iterable, stmt);
    }
    push_scope();
    {
      auto patterns = std::vector<const ast::pattern *>{};
      patterns.reserve(stmt.patterns.size());
      for (const auto &pattern : stmt.patterns) {
        patterns.push_back(pattern.get());
      }
      check_loop_head_patterns(patterns, element,
                               irrefutable_position::loop_head);
    }
    if (stmt.guard != nullptr) {
      require_bool(*stmt.guard, "a `for` guard");
    }
    ++function_.loop_depth_;
    const auto outer = std::exchange(function_.loop_, &node);
    check_body_nodes(stmt.body, k_unknown_type);
    function_.loop_ = outer;
    --function_.loop_depth_;
    pop_scope();
    return unit;
  }

  case ast::node_kind::match_stmt: {
    const auto &stmt = ast::cast<const ast::match_stmt>(node);
    const auto joined =
        check_match(stmt.subject.get(), stmt.arms, expected_tail, stmt.span);
    // Like an `if`, a `match` whose every arm leaves is left too.
    if (session_.types_.entry(joined).name == "never") {
      return joined;
    }
    return expected_tail != k_unknown_type ? expected_tail : unit;
  }

  case ast::node_kind::crew_stmt: {
    const auto &stmt = ast::cast<const ast::crew_stmt>(node);
    const auto result =
        check_crew(stmt.name, stmt.options, stmt.body, stmt.span);
    // The emitter reads whether anything runs after the crew.
    return record_expr_type(
        stmt, session_.types_.entry(result).name == "never" ? result : unit);
  }

  case ast::node_kind::splice_stmt: {
    const auto &stmt = ast::cast<const ast::splice_stmt>(node);
    if (stmt.expr == nullptr) {
      return unit;
    }
    const auto operand_type = as_comptime_expr(
        [&] { return infer_expr(*stmt.expr, k_unknown_type); });
    require_quote_value(operand_type, stmt.expr->span, "a spliced statement");
    // Reification, mirroring `splice_expr` above: a quoted statement
    // fragment is checked and grafted in directly; a quoted expression
    // fragment is accepted too (splicing `` `(f())` `` in statement
    // position is just an expression-statement, same as writing `f()`
    // there directly).
    const auto fragment_value = comptime_eval_.evaluate(*stmt.expr);
    if (fragment_value.is_error()) {
      return k_error_type;
    }
    if (fragment_value.kind == comptime::value_kind::stmt_fragment &&
        fragment_value.fragment != nullptr) {
      const auto fragment_type =
          check_body_node(*fragment_value.fragment, expected_tail);
      session_.spliced_fragments_[&node] = fragment_value.fragment;
      return fragment_type;
    }
    if (fragment_value.kind == comptime::value_kind::expr_fragment &&
        fragment_value.fragment != nullptr) {
      const auto *fragment_expr =
          ast::as<const ast::expr>(fragment_value.fragment);
      if (fragment_expr != nullptr) {
        const auto fragment_type = infer_expr(*fragment_expr, expected_tail);
        session_.spliced_fragments_[&node] = fragment_expr;
        return fragment_type;
      }
    }
    error_with_help(
        stmt.expr->span,
        std::format("a spliced statement must resolve to a quoted "
                    "statement or expression, found {}",
                    quote_fragment_kind_name(fragment_value.kind)),
        "this splice is used in statement position",
        "Only a value quoted with expression or statement content can be "
        "spliced here; a quoted definition belongs in item position "
        "instead.");
    return k_error_type;
  }

  case ast::node_kind::asm_stmt:
  case ast::node_kind::dep_decl:
    return unit;

  case ast::node_kind::static_decl: {
    const auto &decl = ast::cast<const ast::static_decl>(node);
    if (decl.decl_kind != ast::static_decl_kind::conditional_compilation) {
      if (decl.decl_kind == ast::static_decl_kind::for_inline) {
        cache_.static_for_expected_element_ = list_element_type(expected_tail);
      }
      check_item(node, /*at_module_scope=*/false);
      if (decl.decl_kind == ast::static_decl_kind::binding) {
        report_nested_declaration(decl);
        const auto found = cache_.static_types_.find(&decl);
        bind_value(decl.name,
                   found != cache_.static_types_.end() ? found->second
                                                       : k_error_type,
                   binding_origin::let_binding, decl.span);
        return unit;
      }
      // `static for pat in iter => yield_expr` evaluates to the list of
      // what it yields, like a `for ... =>` comprehension — so as a
      // function's tail statement it is the function's value.
      if (decl.decl_kind == ast::static_decl_kind::for_inline) {
        return record_static_for_inline(decl, expected_tail);
      }
      return unit;
    }
    // Mirrors `if_stmt` above: a `static if` used as a block's tail
    // statement is exactly as value-producing as `if`/`match` — only
    // which branch(es) get checked differs (real compile-time branch
    // selection when a condition value is available, versus joining
    // both like an ordinary `if`).
    const auto taken_branch = resolve_static_if_branch(decl);
    if (taken_branch.has_value()) {
      session_.static_if_taken_branch_.insert_or_assign(&decl, *taken_branch);
      const auto branch_type = check_body_nodes(
          *taken_branch ? decl.if_body : decl.else_body, expected_tail);
      return branch_type != k_unknown_type ? branch_type : unit;
    }
    defer_static_if(decl);
    if (const auto narrowed = check_narrowed_static_if(decl, expected_tail)) {
      auto joined = join_branch_type(expected_tail, narrowed->first, decl.span,
                                     "`static if`", false);
      if (!decl.else_body.empty()) {
        joined = join_branch_type(joined, narrowed->second, decl.span,
                                  "`static if`",
                                  branch_produces_value(narrowed->first));
      }
      if (decl.else_body.empty() &&
          session_.types_.entry(joined).name == "never") {
        joined = unit;
      }
      return joined != k_unknown_type ? joined : unit;
    }
    auto result = expected_tail;
    ++function_.in_speculative_static_branch_;
    const auto if_type = check_body_nodes(decl.if_body, expected_tail);
    result =
        join_branch_type(result, if_type,
                         decl.if_body.empty() || decl.if_body.back() == nullptr
                             ? decl.span
                             : decl.if_body.back()->span,
                         "`static if`", false);
    if (!decl.else_body.empty()) {
      const auto else_type = check_body_nodes(decl.else_body, expected_tail);
      result = join_branch_type(result, else_type,
                                decl.else_body.back() != nullptr
                                    ? decl.else_body.back()->span
                                    : decl.span,
                                "`static if`", branch_produces_value(if_type));
    }
    --function_.in_speculative_static_branch_;
    if (decl.else_body.empty() &&
        session_.types_.entry(result).name == "never") {
      // See the identical `if_stmt` comment above: a branch-only `static
      // if` with no `else` must not make the whole construct register as
      // `never` when its one branch purely diverges, or later statements
      // in the same block would wrongly become unreachable.
      result = unit;
    }
    return result != k_unknown_type ? result : unit;
  }

  default:
    // Nested declarations and bare expressions in statement position.
    if (const auto *expr = ast::as<const ast::expr>(&node)) {
      return infer_expr(*expr, expected_tail);
    }
    if (const auto *use = ast::as<const ast::use_decl>(&node);
        use != nullptr && function_.in_function_) {
      check_local_use(*use);
      return unit;
    }
    report_nested_declaration(node);
    return unit;
  }
}

auto checker::require_leaving(const std::vector<ast::ptr<ast::node>> &body,
                              type_id tail) -> void {
  const auto last = std::ranges::find_if(
      body | std::views::reverse,
      [](const auto &node) -> bool { return node != nullptr; });
  if (last == body.rend() || (*last)->has_error || tail == k_unknown_type ||
      tail == k_error_type || session_.types_.entry(tail).name == "never" ||
      never_ends(**last)) {
    return;
  }
  error_with_help(
      (*last)->span, "the `else` block of this `let` can end without leaving",
      "the statements after the `let` would run from here",
      "The names in the pattern have no value when it does not match, so end "
      "the block with `return`, `break`, `continue` or `panic(...)`.");
}

auto checker::bind_as_reported(const ast::node &node) -> void {
  const auto bind = [&](const std::string &name) -> void {
    bind_value(name, k_error_type, binding_origin::let_binding, node.span);
    function_.reported_undefined_.insert(std::format("type:{}", name));
  };
  switch (node.kind) {
  case ast::node_kind::func_decl:
    bind(ast::cast<const ast::func_decl>(node).name);
    return;
  case ast::node_kind::type_decl:
    bind(ast::cast<const ast::type_decl>(node).name);
    return;
  case ast::node_kind::trait_decl:
    bind(ast::cast<const ast::trait_decl>(node).name);
    return;
  case ast::node_kind::concept_decl:
    bind(ast::cast<const ast::concept_decl>(node).name);
    return;
  case ast::node_kind::signature_decl:
    bind(ast::cast<const ast::signature_decl>(node).name);
    return;
  case ast::node_kind::use_decl: {
    const auto &use = ast::cast<const ast::use_decl>(node);
    if (!use.selector.has_value()) {
      if (use.alias.has_value() || !use.path.empty()) {
        bind(use.alias.has_value() ? *use.alias : use.path.back());
      }
      return;
    }
    for (const auto &item : use.selector->items) {
      bind(item.alias.value_or(item.name));
    }
    return;
  }
  default:
    return;
  }
}

auto checker::report_nested_declaration(const ast::node &node) -> void {
  if (!function_.in_function_) {
    report_unbuilt(core::unbuilt::static_if_declaration, node.span);
    bind_as_reported(node);
    return;
  }
  const auto report = [&](std::string_view what, std::string_view help) {
    error_with_help(
        node.span,
        std::format("{} cannot be declared inside {} function", what,
                    node.kind == ast::node_kind::func_decl ? "another" : "a"),
        "declared inside a function", std::string(help));
  };
  switch (node.kind) {
  case ast::node_kind::func_decl: {
    const auto &decl = ast::cast<const ast::func_decl>(node);
    report("a function",
           std::format("Move `{0}` to the top level of the file. For a helper "
                       "that only this function uses, bind a lambda: `let {0} "
                       "= (x: int32) -> int32 => x + 1`.",
                       decl.name));
    break;
  }
  case ast::node_kind::type_decl:
    report("a type", "Move the `type` to the top level of the file.");
    break;
  case ast::node_kind::trait_decl:
    report("a trait", "Move the `trait` to the top level of the file.");
    break;
  case ast::node_kind::concept_decl:
    report("a concept", "Move the `concept` to the top level of the file.");
    break;
  case ast::node_kind::signature_decl:
    report("a signature", "Move the `signature` to the top level of the file.");
    break;
  case ast::node_kind::impl_decl:
    report("an `impl` block",
           "Move the `impl` to the top level of the file. It then holds for "
           "the type everywhere in the program.");
    break;
  case ast::node_kind::extend_decl:
    report("an `extend` block",
           "Move the `extend` to the top level of the file.");
    break;
  case ast::node_kind::static_decl:
    report("a `static let`",
           "Move the `static let` to the top level of the file. For a value "
           "that only this function uses, write `let`.");
    break;
  case ast::node_kind::sub_module_decl:
    report("a module", "Move the `module` to the top level of the file.");
    break;
  default:
    report("this", "Move the declaration to the top level of the file.");
    break;
  }
  bind_as_reported(node);
}

} // namespace cinder::semantic::detail
