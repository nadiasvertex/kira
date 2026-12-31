#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

namespace {

/// Whether `decl` has a parameter other than `self` with no written type.
auto leaves_type_open(const ast::func_decl &decl) -> bool {
  return std::ranges::any_of(
      decl.params | std::views::drop(
                        declared_receiver(decl) == receiver_mode::none ? 0 : 1),
      [](const ast::param &param) -> bool {
        return param.type_annotation == nullptr;
      });
}

} // namespace

// ==========================================================================
//  Declarations
// ==========================================================================

/// Checks an `intrinsic def` declaration: its name must be one the
/// compiler's backends actually implement (see `src/intrinsics.h` and
/// `spec/stdlib.md`), it must sit at module scope rather than inside a
/// trait/impl, and — since there is no body to infer from — every
/// parameter and the return type must be explicitly annotated.
auto checker::check_intrinsic_decl(const ast::func_decl &decl,
                                   bool at_module_scope) -> void {
  if (!at_module_scope) {
    error_with_help(
        decl.span,
        std::format("`intrinsic def {}` must be a module-level declaration",
                    decl.name),
        "intrinsic declarations cannot be a trait or impl member",
        "Move this declaration to module scope. A trait or impl method "
        "can call a module-level intrinsic from its body instead.");
  }

  if (!is_known_intrinsic(decl.name)) {
    auto candidates = std::vector<std::string>{};
    candidates.reserve(known_intrinsic_names.size());
    for (const auto known : known_intrinsic_names) {
      candidates.emplace_back(known);
    }
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("`{}` is not a recognized intrinsic", decl.name),
                   file_.file_id_);
    diag.with_label(decl.span, "no backend implements this name");
    if (const auto suggestion = best_suggestion(decl.name, candidates)) {
      diag.with_help(std::format("did you mean `{}`?", *suggestion));
    } else {
      diag.with_help(
          "see spec/specification/stdlib/ for the modules that declare "
          "recognized intrinsics");
    }
    emit_diag(diag);
    mark_error();
  }

  for (const auto &param : decl.params) {
    if (param.type_annotation == nullptr) {
      error_with_help(
          param.span,
          std::format("intrinsic `{}` must annotate every parameter",
                      decl.name),
          "missing type annotation",
          "An intrinsic has no body for the compiler to infer types "
          "from — every parameter needs an explicit type.");
    }
  }
  if (decl.return_type == nullptr) {
    error_with_help(
        decl.span,
        std::format("intrinsic `{}` must annotate its return type", decl.name),
        "missing return type",
        "An intrinsic has no body for the compiler to infer a return "
        "type from — add `-> Type`.");
  }
}

/// True when a block's final statement guarantees the enclosing
/// function's result is produced on every control-flow path through it —
/// by `return`ing, or by every branch of a tail `if`/`match` doing so.
///
/// Deliberately permissive: any statement kind this doesn't recognize
/// counts as providing a value, because nested branch/arm tails are
/// already join-checked against the expected type (`join_branch_type`,
/// `check_match`) and diagnosed there. This predicate exists to close
/// the holes typing alone can't see: a tail `if` with no `else` (its
/// statement typing seeds the branch join with `expected_tail`, so the
/// missing fall-through path never surfaces as a mismatch), and the same
/// shape nested inside branch or arm tails.
auto checker::block_provides_function_value(
    const std::vector<ast::ptr<ast::node>> &stmts) -> bool {
  for (const auto &item : stmts | std::views::reverse) {
    if (item != nullptr) {
      return node_provides_function_value(*item);
    }
  }
  // An empty (or fully recovered-away) block: stay permissive — the
  // parser has already complained about whatever went missing.
  return true;
}

/// The one unit-typed statement control never falls past: the loop can only
/// be left by `return`ing out of the enclosing function.
auto checker::never_ends(const ast::node &node) const -> bool {
  const auto *stmt = ast::as<const ast::while_stmt>(&node);
  if (stmt == nullptr) {
    return false;
  }
  const auto *condition =
      ast::as<const ast::literal_expr>(stmt->condition.get());
  return condition != nullptr && condition->lit_kind == token_kind::kw_true &&
         !broken_loops_.contains(&node);
}

auto checker::can_end_without_value(
    const std::vector<ast::ptr<ast::node>> &stmts, type_id tail) const -> bool {
  // Either the tail statement produces `unit` outright (the body ends in a
  // `let`, or in a loop that ends), or a tail `if`/`match` leaves some path,
  // typically a missing `else`, that returns nothing.
  return session_.types_.is_unit(tail)
             ? stmts.empty() || stmts.back() == nullptr ||
                   !never_ends(*stmts.back())
             : !block_provides_function_value(stmts);
}

auto checker::require_inferred_value(
    const std::string &owner, const std::vector<ast::ptr<ast::node>> &stmts,
    source_span span, type_id tail) -> void {
  const auto result = settle(function_.inferred_return_);
  if (!function_.inferred_return_seen_ || session_.types_.is_unit(result) ||
      result == k_unknown_type || result == k_error_type ||
      tail == k_unknown_type || tail == k_error_type ||
      !can_end_without_value(stmts, tail)) {
    return;
  }
  report_missing_value(
      owner,
      !stmts.empty() && stmts.back() != nullptr ? stmts.back()->span : span,
      result, nullptr);
}

auto checker::report_missing_value(const std::string &owner, source_span end,
                                   type_id promised,
                                   const ast::type_expr *annotation) -> void {
  const auto type = session_.types_.display(demand(promised));
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("{} {} `{}`, but not every path through its body returns a "
                  "value",
                  owner,
                  annotation != nullptr ? "is declared to return" : "returns",
                  type),
      file_.file_id_);
  diag.with_label(
      end, std::format("control can reach the end of the {} from "
                       "here without a value",
                       owner.starts_with("function") ? "function" : "lambda"));
  if (annotation != nullptr) {
    diag.with_label(annotation->span, std::format("`{}` promised here", type));
  }
  diag.with_help(std::format(
      "Make every path produce a `{}`: add a `return`, cover the missing "
      "`else` or `match` arm, or make the final statement an expression of "
      "that type.{}",
      type,
      annotation != nullptr ? " If it has nothing to return, change the return "
                              "type to `unit`."
                            : ""));
  emit_diag(diag);
  mark_error();
}

/// See `block_provides_function_value` — the per-statement half of the
/// recursion.
auto checker::node_provides_function_value(const ast::node &node) -> bool {
  switch (node.kind) {
  case ast::node_kind::return_stmt:
    return true;
  case ast::node_kind::if_stmt: {
    const auto &stmt = ast::cast<const ast::if_stmt>(node);
    return !stmt.else_body.empty() &&
           std::ranges::all_of(stmt.branches,
                               [](const ast::if_branch &branch) -> bool {
                                 return block_provides_function_value(
                                     branch.body);
                               }) &&
           block_provides_function_value(stmt.else_body);
  }
  case ast::node_kind::match_stmt: {
    const auto &stmt = ast::cast<const ast::match_stmt>(node);
    // Compact `=> expr` arms always produce a value; recovered arms have
    // already been diagnosed.
    return std::ranges::all_of(
        stmt.arms, [](const ast::match_arm &arm) -> bool {
          return arm.body_expr != nullptr || arm.has_error ||
                 block_provides_function_value(arm.body_stmts);
        });
  }
  case ast::node_kind::static_decl: {
    const auto &stmt = ast::cast<const ast::static_decl>(node);
    if (stmt.decl_kind != ast::static_decl_kind::conditional_compilation) {
      return true;
    }
    return !stmt.else_body.empty() &&
           block_provides_function_value(stmt.if_body) &&
           block_provides_function_value(stmt.else_body);
  }
  default:
    return true;
  }
}

/// Checks a function/method declaration end to end: enforces the
/// `pub`-must-annotate rule (`at_module_scope`), binds type parameters
/// and value parameters (including a leading `self` typed from
/// `function_.self_type_`) into a fresh scope stack, checks contract conditions
/// under purity enforcement, and checks the body against the declared or
/// inferred return type. Saves and restores all per-function state
/// (scopes, return type, undefined-name dedup) so nested/sibling checks
/// don't see stale state.
auto checker::check_function(const ast::func_decl &decl, bool at_module_scope)
    -> void {
  if (early_checked_.contains(&decl) &&
      return_inference_started_.contains(&decl) &&
      inferred_returns_.contains(&decl)) {
    return;
  }
  // A function with an unannotated parameter is checked once against that
  // parameter's leaf to find out whether the body pins it. The answer is
  // only known afterwards, and what the body says about a still-open leaf
  // is not evidence of a mistake — `bits(x)` on an open `x` is exactly a
  // call waiting for its instance — so the diagnostics of that first check
  // are held. If the body pinned every parameter the function is ordinary
  // and they are emitted (`finish_param_probes`); if one stayed open, each
  // instance is checked against a concrete type and reports for real.
  if (decl.has_error || held_.diags != nullptr ||
      decl.modifiers.is_intrinsic ||
      !has_unannotated_params(decl) ||
      !cache_.never_probe_.insert(&decl).second) {
    check_function_impl(decl, at_module_scope);
    return;
  }
  auto held = std::vector<diagnostic>{};
  // Kept to check the body again as a template, if it turns out to be an
  // implicit generic with bounds. Only a function declared outside any
  // other body and outside an instance: a nested one's scope is gone by
  // then, and it is checked per instance. A file's own scope is the one
  // its items are checked in.
  if (function_.scopes_.size() <= 1 && session_.instantiation_sites_.empty()) {
    implicit_recheck_contexts_.insert_or_assign(
        &decl, implicit_recheck{.context = capture_body_context(),
                                .file = file_.file_id_,
                                .module = file_.module_,
                                .module_name = file_.module_name_,
                                .current_template = function_.current_template_,
                                .scoped_facts = scoped_facts_,
                                .scoped_domains = scoped_domains_,
                                .at_module_scope = at_module_scope,
                                .probe_held_errors = false});
  }
  const auto held_id = with_held_check(held, &decl, [&]() -> void {
    check_function_impl(decl, at_module_scope);
  });
  if (const auto context = implicit_recheck_contexts_.find(&decl);
      context != implicit_recheck_contexts_.end()) {
    context->second.probe_held_errors =
        std::ranges::any_of(held, [](const diagnostic &diag) -> bool {
          return diag.level == diagnostic_level::error;
        });
  }
  unclassified_param_decls_.push_back(
      unclassified_param_decl{.decl = &decl, .held = held_id});
  if (!held.empty()) {
    param_probes_.push_back(param_probe{
        .decl = &decl, .diags = std::move(held), .file = file_.file_id_});
  }
}

/// Whether the default of `param`, or its type, names `self` or a parameter
/// in the brackets of the trait method `method` or its `trait`.
auto checker::trait_default_is_open(const ast::param &param,
                                    const ast::func_decl &method,
                                    const ast::trait_decl &trait) -> bool {
  const auto names = [&](std::string_view name) -> bool {
    return name == "self" ||
           std::ranges::contains(method.type_params, name,
                                 &ast::type_param::name) ||
           std::ranges::contains(trait.type_params, name,
                                 &ast::type_param::name);
  };
  auto found = false;
  const auto look = [&](const ast::node &node) -> bool {
    if (const auto *ident = ast::as<const ast::ident_expr>(&node)) {
      found = found || names(ident->name);
    } else if (const auto *named = ast::as<const ast::named_type>(&node)) {
      found = found || (!named->path.empty() && names(named->path.front()));
    }
    return !found;
  };
  if (param.type_annotation != nullptr) {
    ast::walk(*param.type_annotation, look);
  }
  ast::walk(*param.default_value, look);
  return found;
}

/// Reports a call through a bound that leaves out an argument whose default
/// depends on the trait's parameters: the call does not know the impl, and
/// the trait's default is written for every one.
auto checker::reject_open_trait_defaults(const ast::call_expr &call,
                                         const call_callee &callee) -> void {
  const auto mapping = session_.call_argument_mappings_.find(&call);
  if (callee.form != callee_form::bound_member || callee.trait == nullptr ||
      mapping == session_.call_argument_mappings_.end()) {
    return;
  }
  const auto &map = mapping->second;
  for (size_t i = 0; i < map.args_by_param.size(); ++i) {
    const auto *value = map.defaults_by_param[i];
    if (map.args_by_param[i] != nullptr || value == nullptr) {
      continue;
    }
    const auto param =
        std::ranges::find_if(callee.decl->params, [&](const auto &item) {
          return item.default_value.get() == value;
        });
    if (param != callee.decl->params.end() &&
        trait_default_is_open(*param, *callee.decl, *callee.trait)) {
      report_unbuilt(core::unbuilt::generic_default, call.span);
      mark_error();
      return;
    }
  }
}

/// Emits the held diagnostics of every probed function whose parameters
/// the body fully determined, and drops the rest.
auto checker::finish_param_probes() -> void {
  auto pending = std::vector<param_probe>{};
  pending.swap(param_probes_);
  const auto saved_file = file_.file_id_;
  for (auto &probe : pending) {
    const auto found = open_param_decls_.find(probe.decl);
    if (found != open_param_decls_.end() && found->second) {
      continue;
    }
    file_.file_id_ = probe.file;
    for (const auto &diag : probe.diags) {
      emit_diag(diag);
      mark_error();
    }
  }
  file_.file_id_ = saved_file;
}

auto checker::check_function_impl(const ast::func_decl &decl,
                                  bool at_module_scope) -> void {
  if (decl.has_error) {
    return;
  }
  const auto entered = bodies_in_progress_.insert(&decl).second;
  result_frames_.push_back(
      result_frame{.decl = &decl, .reaches = result_frames_.size()});

  if (at_module_scope && decl.visibility == ast::visibility::pub) {
    auto unannotated = false;
    for (size_t i = 0; i < decl.params.size(); ++i) {
      if (decl.params[i].type_annotation == nullptr &&
          !(i == 0 && param_name_of(decl.params[i]) == "self")) {
        unannotated = true;
      }
    }
    if (unannotated || decl.return_type == nullptr) {
      error_with_help(
          decl.span,
          std::format("public function `{}` must annotate its parameters "
                      "and return type",
                      decl.name),
          "exported signature is incomplete",
          "An exported function is a contract other code depends on; "
          "inference is for code inside your module.");
    }
  }

  if (decl.modifiers.is_intrinsic) {
    check_intrinsic_decl(decl, at_module_scope);
  }

  // Everything a body can change is per-function state. It is moved out
  // here and moved back on exit, so no field can be missed. What the caller
  // set up for this body (its `Self`, its type parameters, and the contract
  // and reachability flags) carries over into the fresh state.
  auto outer = std::move(function_);
  const auto *outer_uses = file_.file_id_.uses();
  file_.file_id_.set_uses(nullptr);
  function_ = function_state{
      .type_params_ = outer.type_params_,
      .self_type_ = outer.self_type_,
      .owns_self_ = declared_receiver(decl) == receiver_mode::consuming,
      .self_assoc_types_ = outer.self_assoc_types_,
      .in_contract_ = outer.in_contract_,
      .in_postcondition_ = outer.in_postcondition_,
      .in_speculative_static_branch_ = outer.in_speculative_static_branch_,
      .in_known_unreachable_code_ = outer.in_known_unreachable_code_,
      .default_of_ = outer.default_of_,
      .current_template_ = outer.current_template_,
  };
  note_projections(decl, session_.enclosing_block_type_params_);
  push_type_params(decl.type_params);
  const auto own_facts = declaration_facts{*this};
  record_declared_facts(decl.type_params, &decl.where_constraints);
  // Every call inside a comptime-only `static def`'s own body (template or
  // instantiated clone alike — see `session_.comptime_only_functions_`'s doc
  // comment) is already reachable through direct evaluator execution
  // (`comptime::evaluator::eval_call`/`call_function`) whenever this
  // function is actually invoked at compile time; it is never lowered
  // itself. Constant-folding a nested call here too would be redundant at
  // best, and at worst would hand `comptime_eval_.evaluate` an argument
  // expression that only makes sense against this function's own abstract
  // template parameters or runtime locals — not something compile-time
  // evaluable on its own — and spuriously report an error. See
  // `try_fold_comptime_only_call`.
  function_.in_comptime_only_function_ =
      session_.comptime_only_functions_.contains(&decl);
  function_.in_static_def_ =
      decl.modifiers.is_static && function_.self_type_ == k_unknown_type;
  function_.in_machine_function_ = decl.modifiers.is_machine;
  // A parameter of this function's own with no answer in
  // `session_.const_param_slots_`/`session_.type_param_slots_` is still a
  // symbol here, so this check is its template's: an error in it means no
  // instance of it is ever made (`failed_templates_`).
  const auto errors_before_body = errors_emitted_;
  const auto checking_template =
      std::ranges::any_of(decl.type_params, [this](const auto &param) -> bool {
        return !param.name.empty() &&
               !(param.is_value_param ? session_.const_param_slots_
                                      : session_.type_param_slots_)
                    .contains(param.name);
      });
  // A body with any parameter still abstract is a template: its records
  // are written in those parameters, and every decision that needs them
  // concrete is deferred to its instances (`defer_to_instances`).
  // So is a trait's default body, which is written for any `self`.
  const auto over_self = !session_.types_.is_unknown(function_.self_type_) &&
                         session_.types_.entry(function_.self_type_).kind ==
                             type_kind::type_param_kind;
  const auto is_template = over_self || in_abstract_type_param_scope();
  if (is_template) {
    function_.current_template_ = &decl;
    template_elaborations_[&decl].clear();
    auto &abstract = template_abstract_params_[&decl];
    abstract.clear();
    if (over_self) {
      abstract.emplace("self", function_.self_type_);
    }
    for (const auto &scope : function_.type_params_) {
      for (const auto &[name, id] : scope) {
        // Under the parameter's own name, which the instance's answers go
        // by: in a trait's default, the trait's `A` can be a name for the
        // impl's `T`.
        const auto &entry = session_.types_.entry(id);
        if (entry.kind == type_kind::type_param_kind) {
          abstract.insert_or_assign(
              std::string(entry.name.empty() ? name : entry.name), id);
        }
      }
    }
  }
  // Bind each of this instantiation's own type parameters into the
  // compile-time evaluator's locals as a `type_value` (`comptime::value`),
  // so a `static if`/`static assert` condition *inside this function's own
  // body* can reflect on its own type parameter (e.g. `T.name()`,
  // `is_integer[T]()`) the same way ordinary body statements already can
  // via `session_.type_param_reflections_` (`type_param_comptime_values`,
  // above). Pushed/popped unconditionally (empty when this is the template pass
  // or none of the type params are types) to keep the evaluator's locals stack
  // symmetric with `function_.scopes_`/`function_.capture_barriers_` above.
  auto type_param_values =
      type_param_comptime_values(decl.type_params, session_.type_param_slots_);
  comptime_eval_.push_locals(
      {type_param_values.begin(), type_param_values.end()});
  // Barriers index into `function_.scopes_`, so they have to travel with it: a
  // stale `scope_floor` left behind here would refuse names in the fresh stack.
  push_scope();
  // A function proves things only from what *its own* signature and body
  // establish; a sibling's facts are not in scope here any more than its
  // locals are.

  bind_value_params(decl.type_params);
  if (session_.enclosing_block_type_params_ != nullptr) {
    bind_value_params(*session_.enclosing_block_type_params_);
  }

  report_repeated_params(decl.params);
  const auto &inferred_types = param_types_for(decl, file_.module_);
  for (size_t i = 0; i < decl.params.size(); ++i) {
    const auto &param = decl.params[i];
    auto type = k_unknown_type;
    if (param.type_annotation != nullptr) {
      // `current_resolve_ctx()` leaves `existential_allowed` at its
      // default `false`, so a `some Trait[Args]` annotation here is
      // rejected by `resolve_existential_type` itself with a clear
      // "not allowed here" diagnostic — parameters get no dedicated
      // message of their own.
      type = resolve_type(*param.type_annotation, declared_resolve_ctx());
      if (i == 0 && declared_receiver(decl) != receiver_mode::none &&
          !check_self_annotation(decl, type)) {
        type = k_error_type;
      }
    } else if (i == 0 && param_name_of(param) == "self") {
      type = lent_self_type(declared_receiver(decl));
    } else if (i < inferred_types.size()) {
      type = inferred_types[i];
    }
    if (param.pattern != nullptr) {
      // Parameters aren't expressions, so `infer_expr`'s chokepoint never
      // sees them; record the resolved type here so a later lowering pass
      // can read a parameter's declared type
      // without re-running `resolve_type`'s module-context machinery.
      record_expr_type(*param.pattern, type);
      if (param.pattern->kind == ast::node_kind::binding_pattern) {
        const auto &binding =
            ast::cast<const ast::binding_pattern>(*param.pattern);
        bind_value(binding.name, type, binding_origin::parameter, param.span);
      } else {
        // A by-value parameter's parts are the function's own, and may
        // change like the parameter itself.
        if (param.type_annotation == nullptr) {
          // A `pub` function without its types is reported as a whole above.
          if (!at_module_scope || decl.visibility != ast::visibility::pub) {
            report_untyped_pattern_parameter(*param.pattern,
                                             /*of_lambda=*/false);
          }
          type = k_error_type;
        }
        check_irrefutable_pattern(*param.pattern, type, type,
                                  binding_origin::parameter,
                                  irrefutable_position::parameter);
        // A pattern records the type it matches, which is what a reference
        // points at; the parameter is the reference.
        record_expr_type(*param.pattern, type);
      }
    }
    if (param.default_value != nullptr) {
      const auto saved_default = std::exchange(
          function_.default_value_,
          function_state::default_value_scope{
              .decl = &decl, .depth = function_.scopes_.size() - 1});
      const auto found = infer_expr(*param.default_value, type);
      function_.default_value_ = saved_default;
      type_mismatch(param.default_value->span, type, found,
                    "for this default value", nullptr,
                    param.default_value.get());
    }
  }

  function_.inferred_return_seen_ = false;
  function_.return_annotated_ = decl.return_type != nullptr;
  // A template infers its result too, written in its own parameters
  // (`def identity[T](x: T):` returns a `T`): an instance's result is that
  // type under the instance's substitution (phase 9.7).
  function_.inferring_return_ = !function_.return_annotated_ &&
                                !decl.modifiers.is_generator &&
                                !decl.modifiers.is_intrinsic;
  function_.inferred_return_ = k_unknown_type;
  auto return_ctx = declared_resolve_ctx();
  return_ctx.existential_allowed = true;
  return_ctx.returned_by = &decl;
  return_ctx.returned_block = session_.enclosing_block_type_params_;
  return_ctx.is_generator_return = decl.modifiers.is_generator;
  function_.return_type_ = function_.return_annotated_
                               ? resolve_type(*decl.return_type, return_ctx)
                               : k_unknown_type;
  if (session_.types_.entry(function_.return_type_).kind !=
          type_kind::existential_kind &&
      mentions_existential(function_.return_type_)) {
    error_with_help(
        decl.return_type->span,
        std::format("`some` cannot be inside another type in what `{}` returns",
                    decl.name),
        std::format("this is `{}`",
                    session_.types_.display(function_.return_type_)),
        "`some Trait` hides the type of the whole result, which the compiler "
        "reads off the function's body. Name the type of this part instead.");
    function_.return_type_ = k_error_type;
  }
  if (decl.return_type != nullptr) {
    // Same rationale as the parameter loop above: a declared return type
    // is resolved from a `type_expr`, not an expression, so it needs its
    // own persistence hook for lowering to read.
    record_expr_type(*decl.return_type, function_.return_type_);
  }

  // The task a call of an `async def` makes, which the emitter gives the
  // function as its result. The entry `async def main()` is called by the
  // runtime and keeps the type it declares (`signature_return_type`).
  if (decl.modifiers.is_async && function_.return_annotated_ &&
      !is_entry_main(decl)) {
    session_.task_types_[&decl] = task_record{
        .body = function_.return_type_,
        .task = task_of_declared_result(function_.return_type_)};
  }

  if (decl.modifiers.is_async && !decl.modifiers.is_intrinsic) {
    if (decl.modifiers.is_generator) {
      report_unbuilt(core::unbuilt::async_generator, decl.span);
    }
    if (!decl.contracts.empty()) {
      report_unbuilt(core::unbuilt::async_contract,
                     decl.contracts.front().span);
    }
  }

  function_.in_function_ = true;
  function_.in_generator_ = decl.modifiers.is_generator;
  function_.in_async_ = decl.modifiers.is_async;
  function_.async_context_ =
      decl.modifiers.is_async ? session_.types_.builtin("io") : k_unknown_type;
  function_.generator_item_type_ = k_unknown_type;
  if (function_.in_generator_) {
    // `return_ctx.is_generator_return` (set above) already made
    // `resolve_type` resolve `some iterator[T]` straight to the concrete
    // `generator[T]` — see `resolve_existential_type`'s doc comment —
    // so `function_.return_type_` here is never the general opaque wrapper.
    const auto &return_entry = session_.types_.entry(function_.return_type_);
    const auto is_generator_type =
        function_.return_annotated_ &&
        return_entry.kind == type_kind::builtin_generic_kind &&
        return_entry.name == "generator" && !return_entry.args.empty();
    if (is_generator_type) {
      function_.generator_item_type_ = return_entry.args.front();
    } else {
      error_with_help(
          decl.span,
          std::format("generator `{}` must declare a `some iterator[T]` "
                      "return type",
                      decl.name),
          "missing or invalid generator return type",
          "Write `-> some iterator[T]`, naming the type of value each "
          "`yield` produces.");
    }
    if (decl.body_expr != nullptr) {
      error_with_help(
          decl.span,
          std::format("generator `{}` cannot use a compact expression body",
                      decl.name),
          "expression-bodied generators aren't supported",
          "Give the generator an indented block body and `yield` values "
          "from inside it.");
    }
  }

  // A general `some Trait[Args]` existential return type (not the
  // generator sugar above): the body's concrete return points are
  // inferred and joined via `join_branch_type` into
  // `function_.existential_underlying_` rather than checked against
  // `function_.return_type_` directly, since `function_.return_type_` is the
  // fresh opaque id itself — no concrete expression could ever match it.
  function_.checking_existential_return_ = false;
  function_.existential_underlying_ = k_unknown_type;
  function_.existential_returns_.clear();
  const auto existential_return_id = function_.return_type_;
  if (!function_.in_generator_ && function_.return_annotated_ &&
      session_.types_.entry(function_.return_type_).kind ==
          type_kind::existential_kind) {
    function_.checking_existential_return_ = true;
  }

  for (const auto &constraint : decl.where_constraints) {
    if (constraint.subject != nullptr) {
      resolve_type(*constraint.subject, current_resolve_ctx());
    }
    if (constraint.bound_or_type != nullptr) {
      resolve_type(*constraint.bound_or_type, bound_resolve_ctx());
    }
  }
  report_copy_bounds(decl.where_constraints);

  function_.in_contract_ = true;
  for (const auto &contract : decl.contracts) {
    // A generator has no single exit a `post` could describe. Its body runs
    // in steps and hands values out through `yield`; `return` there means
    // "exhausted", not "here is the result", and the value the *call*
    // produces is the generator object itself, which the body never names.
    // A `pre` still means exactly what it always meant — a condition on the
    // arguments, checked once before the body starts — so only the `post`
    // face is refused, and it is refused here, where the declaration is,
    // rather than later where only the lowering is visible.
    if (function_.in_generator_ && !contract.is_pre) {
      error_with_help(
          contract.span,
          std::format("a `post` condition cannot be written on the "
                      "`generator def` `{}`",
                      decl.name),
          "a generator has no single result to describe",
          "A generator's body runs in steps and produces its values with "
          "`yield`; `return` inside it means the generator is exhausted, "
          "not that it is handing back a result. Constrain the arguments "
          "with a `pre` condition, or check each produced value in the "
          "body before yielding it.");
      continue;
    }
    if (contract.condition != nullptr && !contract.condition->has_error) {
      function_.in_postcondition_ = !contract.is_pre;
      require_bool(*contract.condition, "a contract condition");
    }
  }
  function_.in_postcondition_ = false;
  function_.in_contract_ = false;

  // Only now, with every parameter bound and every contract checked, is
  // there anything to assume — `assume_binding` reads the parameters' types
  // back out of the scope the loop above filled in.
  collect_function_facts(decl);

  if (function_.in_generator_) {
    // A generator body's tail statement isn't a return value the way an
    // ordinary function's is — its only output channel is `yield`
    // (checked in place via `infer_yield`, which reads
    // `function_.generator_item_type_` directly) — so there's nothing to
    // compare against `function_.return_type_` here.
    if (decl.body_expr == nullptr) {
      check_body_nodes(decl.body_stmts, k_unknown_type);
    }
  } else if (decl.body_expr != nullptr) {
    const auto expected_for_body =
        function_.checking_existential_return_
            ? k_unknown_type
            : (function_.return_annotated_ ? function_.return_type_
                                           : k_unknown_type);
    const auto found = infer_expr(*decl.body_expr, expected_for_body);
    if (function_.checking_existential_return_) {
      join_hidden_type(found, decl.body_expr->span);
      function_.existential_returns_.push_back(decl.body_expr.get());
    } else if (function_.return_annotated_) {
      type_mismatch(decl.body_expr->span, function_.return_type_, found,
                    "as the function result", decl.body_expr.get());
    } else if (function_.inferring_return_) {
      note_inferred_return(found, decl.body_expr->span, decl.body_expr.get());
    }
  } else if (!decl.body_stmts.empty()) {
    const auto expected_for_body =
        function_.checking_existential_return_
            ? k_unknown_type
        : function_.return_annotated_ ? function_.return_type_
        : function_.inferring_return_ ? expect_inferred_tail(decl.body_stmts)
                                      : k_unknown_type;
    const auto tail = check_body_nodes(decl.body_stmts, expected_for_body);
    if (function_.inferring_return_ && !session_.types_.is_unit(tail)) {
      note_inferred_return(tail,
                           decl.body_stmts.back() != nullptr
                               ? decl.body_stmts.back()->span
                               : decl.span,
                           nullptr);
    }
    // A path that ends without a value beside a call of a function whose
    // result is not known yet (`if n > 0: f(n - 1)`): only `unit` fits both.
    if (const auto open = settle(tail);
        function_.inferring_return_ &&
        session_.types_.entry(open).kind == type_kind::type_var_kind &&
        !leaf_ctxt_.is_open_number(open) &&
        can_end_without_value(decl.body_stmts, tail)) {
      note_inferred_return(session_.types_.builtin("unit"),
                           decl.body_stmts.back()->span, nullptr);
    }
    if (function_.inferring_return_) {
      function_.inferred_return_ =
          settle_array_literals(function_.inferred_return_);
      require_inferred_value(std::format("function `{}`", decl.name),
                             decl.body_stmts, decl.span, tail);
    }
    if (function_.checking_existential_return_) {
      // A type that is still open is asked for below.
      if (!session_.types_.is_unit(tail) && !is_absent(tail)) {
        join_hidden_type(tail, decl.body_stmts.back() != nullptr
                                   ? decl.body_stmts.back()->span
                                   : decl.span);
      }
    } else if (function_.return_annotated_ &&
               !session_.types_.is_unit(function_.return_type_) &&
               !session_.types_.is_unknown(function_.return_type_) &&
               tail != k_unknown_type && tail != k_error_type) {
      const auto tail_span = decl.body_stmts.back() != nullptr
                                 ? decl.body_stmts.back()->span
                                 : decl.span;
      if (!session_.types_.is_unit(tail) &&
          !accept(tail, function_.return_type_, nullptr)) {
        error(tail_span,
              std::format("function `{}` returns `{}`, but its final "
                          "expression has type `{}`",
                          decl.name,
                          session_.types_.display(function_.return_type_),
                          session_.types_.display(demand(tail))),
              "mismatched final expression");
      } else if (can_end_without_value(decl.body_stmts, tail)) {
        report_missing_value(std::format("function `{}`", decl.name), tail_span,
                             function_.return_type_, decl.return_type.get());
      }
    }
    if (!function_.checking_existential_return_) {
      record_tail_conversions(decl.body_stmts,
                              function_.inferring_return_
                                  ? function_.inferred_return_
                                  : function_.return_type_);
    }
  }

  if (function_.checking_existential_return_) {
    const auto open = settle(function_.existential_underlying_);
    const auto unanswered =
        open != k_unknown_type && open != k_error_type &&
        session_.types_.is_unknown(open) &&
        answers_missing(decl,
                        type_entry{session_.types_.entry(existential_return_id)},
                        open);
    // A literal's type has to be settled here: the body is checked once, so
    // nothing later can choose it.
    const auto underlying = unanswered ? k_error_type : demand(open);
    if (unanswered) {
      // Reported.
    } else if (session_.types_.is_unknown(underlying)) {
      error_with_help(
          decl.span,
          std::format("could not infer a concrete return type for `{}`",
                      decl.name),
          "existential return type has no concrete value",
          "An existential return type still needs a real value flowing "
          "out of the function on every path — return or produce a "
          "concrete value, not just `panic`/an infinite loop.");
    } else {
      // Each return point gives the underlying type, converted to it as
      // the branches of a conditional are.
      for (const auto *value : function_.existential_returns_) {
        if (const auto found = session_.node_types_.find(value);
            found != session_.node_types_.end()) {
          record_conversion(*value, underlying, settle(found->second));
        }
      }
      record_tail_conversions(decl.body_stmts, underlying);
      record_hidden_type(decl, existential_return_id, underlying);
    }
  }

  if (function_.inferring_return_) {
    // No value on any path means the function returns `unit`.
    const auto found = function_.inferred_return_seen_
                           ? function_.inferred_return_
                           : session_.types_.builtin("unit");
    if (const auto own = recursive_returns_.find(&decl);
        own != recursive_returns_.end()) {
      solve_leaves(own->second, found);
    }
    settle_group_results();
    const auto &frame = result_frames_.back();
    // What a call of an `async def` gives is a task, which its callers need
    // now, and a function with an unannotated parameter answers by its
    // signature (`classify_param_decls`), so neither waits for its group.
    if (frame.reaches + 1 < result_frames_.size() &&
        !decl.modifiers.is_async && !has_unannotated_params(decl) &&
        mentions_type_var(settle(found))) {
      recursive_returns_.try_emplace(&decl, found);
      group_results_.push_back(group_result{.decl = &decl,
                                            .result = found,
                                            .reaches = frame.reaches,
                                            .file = file_.file_id_,
                                            .module = file_.module_});
    } else {
      auto result = settle(found);
      // A result that still hangs on one of the function's own parameters
      // (`x + x` over an open `x`) is not defaulted: the parameter is what
      // makes the function generic, and each instance answers for itself.
      // Anything else still open is a literal, which nothing later can pin:
      // the body compiles once.
      auto vars = std::vector<type_id>{};
      auto seen = std::unordered_set<type_id>{};
      collect_type_vars(result, vars, seen);
      auto param_vars = std::vector<type_id>{};
      if (const auto params = cache_.inferred_param_types_.find(&decl);
          params != cache_.inferred_param_types_.end()) {
        auto param_seen = std::unordered_set<type_id>{};
        for (const auto param : params->second) {
          collect_type_vars(settle(param), param_vars, param_seen);
        }
      }
      const auto hangs_on_param =
          std::ranges::any_of(vars, [&](type_id v) -> bool {
            return std::ranges::contains(param_vars, v);
          });
      if (!vars.empty() && !hangs_on_param) {
        if (!param_vars.empty() &&
            std::ranges::any_of(vars, [&](type_id v) -> bool {
              return waits_on_parameter(decl, v);
            })) {
          defaulted_results_.insert(&decl);
        }
        result = demand(result);
      } else {
        // `return (x, 1)`: a literal beside a parameter is settled on its
        // own, so that the signature mentions only the parameters.
        for (const auto v : vars) {
          if (leaf_ctxt_.is_open_number(v) &&
              !std::ranges::contains(param_vars, v)) {
            (void)leaf_ctxt_.bind(v, default_number(v), infer::k_no_cause);
          }
        }
        result = settle(result);
      }
      // What a call of an `async def` gives is the task, so that is the
      // result every caller reads; the body's own type stays in the task's
      // record.
      if (decl.modifiers.is_async && !is_entry_main(decl) &&
          result != k_unknown_type && result != k_error_type) {
        const auto task = task_of_declared_result(result);
        session_.task_types_[&decl] =
            task_record{.body = result, .task = task};
        result = task;
      }
      store_inferred_return(decl, result);
      settle_restated_results(/*with_leaves=*/false);
    }
  }
  // Every checked body, not only templates: an instance of a method of
  // `impl ... for boxed[int32]` is named per receiver but has nothing to
  // substitute, so its records are the body's own, copied.
  instances_.template_checked(decl, checking_template &&
                                        errors_emitted_ != errors_before_body);
  pop_type_params();
  function_ = std::move(outer);
  file_.file_id_.set_uses(outer_uses);
  comptime_eval_.pop_locals();
  if (entered) {
    bodies_in_progress_.erase(&decl);
  }
  const auto reaches = result_frames_.back().reaches;
  result_frames_.pop_back();
  if (!result_frames_.empty()) {
    auto &outer_frame = result_frames_.back();
    outer_frame.reaches = std::min(outer_frame.reaches, reaches);
  }

  // A `def` nested inside another function's body is invisible to
  // `file_.module_->functions` (only module-scope items are indexed there), so
  // without this it can never be found by name — neither by sibling
  // statements after it nor, via the borrow-checker's own walk, anywhere
  // at all. Bind it into the enclosing scope, the same way `let`/`var`
  // introduce a name, so `lookup_value` finds it exactly like any other
  // local.
  if (!at_module_scope && !decl.name.empty()) {
    bind_value(decl.name, fn_type_of(decl, file_.module_),
               binding_origin::let_binding, decl.span);
  }
}

/// Adds the type of one returned value to what the function's `some Trait`
/// hides. A call of the function itself gives the same type, so it adds
/// nothing.
auto checker::join_hidden_type(type_id found, source_span span) -> void {
  if (settle(found) == function_.return_type_) {
    return;
  }
  function_.existential_underlying_ = join_branch_type(
      function_.existential_underlying_, found, span, "existential return");
}

/// Reports a `some Trait` whose type depends on a parameter that `decl` writes
/// no type for. Such a parameter is not one of the answers the type is made
/// for.
auto checker::answers_missing(const ast::func_decl &decl,
                              const type_entry &existential, type_id underlying)
    -> bool {
  auto answered = param_subst{};
  for (const auto arg : existential.args) {
    answered.emplace(arg, session_.types_.builtin("unit"));
  }
  const auto unwritten =
      std::ranges::find_if(decl.params, [&](const ast::param &param) -> bool {
        return param.type_annotation == nullptr && param_name_of(param) != "self";
      });
  const auto left = substitute_solved(underlying, answered);
  if (unwritten != decl.params.end() &&
      (mentions_type_param(left) || mentions_type_var(left))) {
    error_with_help(
        unwritten->span,
        std::format("the type `{}` returns depends on `{}`, which has no "
                    "written type",
                    decl.name, param_name_of(*unwritten)),
        "write this parameter's type",
        std::format("`{0}` stands for one type for each type the parameters "
                    "are written with. Give the parameter a type of its own: "
                    "`def {1}[T: ...]({2}: T) -> {0}`.",
                    existential.name, decl.name, param_name_of(*unwritten)));
    return true;
  }
  return false;
}

/// Records that the `some Trait` that `decl` returns is `underlying`, and
/// checks that it is what the bound promises.
auto checker::record_hidden_type(const ast::func_decl &decl,
                                 type_id existential, type_id underlying)
    -> void {
  if (underlying == k_error_type) {
    return;
  }
  const auto entry = session_.types_.entry(existential); // copy: may intern
  if (answers_missing(decl, entry, underlying)) {
    return;
  }
  // Seen through the types other functions hide, so that two functions whose
  // results hold each other's are found too.
  if (writes_existential(reveal(underlying), entry.written)) {
    error_with_help(
        decl.return_type->span,
        std::format("the type `{}` returns contains itself", decl.name),
        std::format("this stands for `{}`", session_.types_.display(underlying)),
        "Each call of the function gives a value of one and the same type, so "
        "a value that holds the result of another call would be of a type "
        "without end. Return a type you name, which can hold itself in a "
        "`list`.");
    return;
  }
  if (!session_.types_.is_unknown(entry.result) && entry.result != underlying) {
    error_with_help(
        decl.return_type->span,
        std::format("`{}` returns a different type for different arguments",
                    decl.name),
        std::format("`{}` in one call and `{}` in another",
                    session_.types_.display(entry.result),
                    session_.types_.display(underlying)),
        std::format("`{}` is one type for all calls with the same type "
                    "arguments. Write the types of the parameters, using a "
                    "type parameter for the one that varies.",
                    entry.name));
    return;
  }
  session_.types_.mutable_entry(existential).result = underlying;
  if (const auto source = cache_.existential_sources_.find(entry.written);
      source != cache_.existential_sources_.end() &&
      source->second.decl == &decl) {
    source->second.hidden = underlying;
  }
  for (const auto &required : entry.existential_bound) {
    if (required.is_copy && !value_is_copy(underlying)) {
      error_with_help(
          decl.return_type->span,
          std::format("`{}` is not `copy` as the bound promises",
                      session_.types_.display(underlying)),
          "existential bound not satisfied",
          "Return a type that is `copy`, or take `copy` out of the bound: the "
          "value then moves.");
    }
    if (required.concept_decl != nullptr &&
        !satisfies_concept(underlying, *required.concept_decl)) {
      error_with_help(
          decl.return_type->span,
          std::format("`{}` is not `{}` as the bound promises",
                      session_.types_.display(underlying),
                      required.trait_name),
          "existential bound not satisfied",
          std::format("Return a type that is `{0}`, or take `{0}` out of the "
                      "bound.",
                      required.trait_name));
    }
    if (required.trait == nullptr) {
      continue;
    }
    if (satisfies_trait(underlying, *required.trait, required.trait_args)) {
      continue;
    }
    const auto help = assoc_override_help(underlying, *required.trait,
                                          required.trait_args);
    error_with_help(
        decl.return_type->span,
        std::format("`{}` does not implement `{}`{}",
                    session_.types_.display(underlying), required.trait_name,
                    help.has_value() ? " as the bound promises" : ""),
        "existential bound not satisfied",
        help.value_or(std::format(
            "Add `impl {} for {}: ...` providing the trait's methods, or "
            "return a type that already implements it.",
            required.trait_name, session_.types_.display(underlying))));
  }
}

/// Checks a `type` declaration: validates its `deriving` clause against
/// the derivable-trait allowlist, checks for duplicate struct fields or
/// sum variants, resolves every field/variant-payload/alias type, and (for
/// an `invariant` clause) checks it as a `bool` contract with `self`
/// bound to the type being declared.
auto checker::check_type_decl(const ast::type_decl &decl) -> void {
  push_type_params(decl.type_params);
  const auto own_facts = declaration_facts{*this};
  record_declared_facts(decl.type_params, nullptr);

  for (const auto &derived : decl.deriving) {
    if (derived != "eq" && derived != "ord" && derived != "show" &&
        derived != "hash" && derived != "debug") {
      error_with_help(
          decl.span,
          std::format("cannot derive `{}` for `{}`", derived, decl.name),
          "not a derivable trait",
          "The derivable traits are `eq`, `ord`, `show`, `hash`, and "
          "`debug`; implement other traits with an explicit `impl` "
          "block.");
    }
  }

  if (decl.modifiers.is_packed && decl.definition != nullptr &&
      decl.definition->kind != ast::node_kind::struct_type_def) {
    const auto *kind_name = [&]() -> const char * {
      switch (decl.definition->kind) {
      case ast::node_kind::sum_type_def:
        return "a sum type";
      case ast::node_kind::refinement_type:
        return "a refinement type";
      default:
        return "a type alias";
      }
    }();
    error_with_help(
        decl.span,
        std::format("`packed` only applies to struct types; `{}` is {}",
                    decl.name, kind_name),
        "has no field layout to pack",
        "Remove `packed` here — only a struct-shaped `type` declaration "
        "has fields whose byte layout `packed` controls.");
  }

  if (decl.definition != nullptr) {
    switch (decl.definition->kind) {
    case ast::node_kind::struct_type_def: {
      const auto &body =
          ast::cast<const ast::struct_type_def>(*decl.definition).body;
      auto seen = std::unordered_set<std::string>{};
      for (const auto &field : body.fields) {
        if (!field.name.empty() && !seen.insert(field.name).second) {
          error(field.span,
                std::format("duplicate field `{}` in struct `{}`", field.name,
                            decl.name),
                "field declared more than once");
        }
        if (field.type != nullptr) {
          resolve_type(*field.type, declared_resolve_ctx());
        }
      }
      break;
    }
    case ast::node_kind::sum_type_def: {
      const auto &body =
          ast::cast<const ast::sum_type_def>(*decl.definition).body;
      auto seen = std::unordered_set<std::string>{};
      for (const auto &variant : body.variants) {
        if (!variant.name.empty() && !seen.insert(variant.name).second) {
          error(variant.span,
                std::format("duplicate variant `@{}` in sum type `{}`",
                            variant.name, decl.name),
                "variant declared more than once");
        }
        for (const auto &payload : variant.payload_types) {
          if (payload != nullptr) {
            resolve_type(*payload, declared_resolve_ctx());
          }
        }
      }
      break;
    }
    case ast::node_kind::refinement_type: {
      const auto &refinement =
          ast::cast<const ast::refinement_type>(*decl.definition);
      const auto base =
          refinement.base != nullptr
              ? resolve_type(*refinement.base, current_resolve_ctx())
              : k_unknown_type;
      if (refinement.predicate != nullptr && !refinement.predicate->has_error) {
        if (const auto *predicate =
                ast::as<const ast::expr>(refinement.predicate.get())) {
          push_scope();
          const auto saved_self = function_.self_type_;
          function_.self_type_ = base;
          bind_value("self", base, binding_origin::parameter, decl.span);
          // The declaration's value parameters are ordinary values inside
          // its predicate — `index[n]`'s `self < n` reads `n` as a `usize`,
          // not as a type. Same rule as a `def`'s value parameters inside
          // its body (`check_function`).
          bind_value_params(decl.type_params);
          // A refinement predicate is a contract on a value, and lives
          // under the same purity rule as `pre`/`post`: it must be a
          // question about the value, not an action taken on the way past.
          function_.in_contract_ = true;
          require_bool(*predicate, "a refinement predicate");
          function_.in_contract_ = false;
          function_.self_type_ = saved_self;
          pop_scope();
        }
      }
      break;
    }
    default:
      if (const auto *type =
              ast::as<const ast::type_expr>(decl.definition.get())) {
        resolve_type(*type, declared_resolve_ctx());
      }
      break;
    }
  }

  if (decl.invariant != nullptr && !decl.invariant->has_error) {
    push_scope();
    const auto saved_self = function_.self_type_;
    function_.self_type_ = make_user_type(decl, file_.module_name_, {});
    // The invariant reads the value through a shared borrow, as a method's
    // `self` does, both after construction and after a field write.
    bind_value("self", session_.types_.ref_to(function_.self_type_, false),
               binding_origin::parameter, decl.span);
    function_.in_contract_ = true;
    require_bool(*decl.invariant, "a type invariant");
    function_.in_contract_ = false;
    function_.self_type_ = saved_self;
    pop_scope();
  }

  pop_type_params();
}

/// Reports an `index_mut` impl that sets `output_mut` to something other
/// than what the trait says it is, a `&mut` of what `index` reads.
auto checker::check_index_mut_output(const ast::associated_type_def &def,
                                     type_id set, std::string_view target,
                                     type_id key) -> void {
  const auto fixed = function_.self_assoc_types_.find(def.name);
  if (fixed == function_.self_assoc_types_.end() || fixed->second == set ||
      mentions_unknown(fixed->second) || mentions_unknown(set)) {
    return;
  }
  const auto shown_key = session_.types_.display(key);
  error_with_help(
      def.span,
      std::format("`output_mut` of `index_mut` is `{}`, not `{}`",
                  session_.types_.display(fixed->second),
                  session_.types_.display(set)),
      "an impl does not choose this type",
      std::format("The trait sets it to a `&mut` of the type that `index` "
                  "reads, so leave this line out. To hand out a mutable view, "
                  "implement `index_view_mut`:\n\n    impl "
                  "index_view_mut[{0}] for {1}:\n        type view = {2}\n"
                  "        def view_mut(mut self, i: {0}) -> {2}:\n"
                  "            ...",
                  shown_key, target, session_.types_.display(set)));
}

/// Reports an `impl` that is not `impl <trait> for <type>`, so that it would
/// have no effect: one that names no trait, or no type to implement it for.
/// `named` is what stands after `impl`.
auto checker::report_impl_header(const ast::impl_decl &decl,
                                 const ast::trait_decl *trait, type_id named)
    -> void {
  if (trait != nullptr) {
    error_with_help(
        decl.trait_type->span,
        std::format("this `impl` does not say which type gets `{}`",
                    trait->name),
        "a trait, with no type after it",
        std::format("Name the type after `for`, like `impl {} for point:`.",
                    trait->name));
    return;
  }
  const auto &written = ast::cast<const ast::named_type>(*decl.trait_type);
  if (find_concept_decl(written.path).has_value()) {
    error_with_help(
        written.span,
        std::format("`{}` is a concept, not a trait", written.path.back()),
        "an `impl` names a trait here",
        "A type has a concept by meeting its conditions, with no `impl`.");
    return;
  }
  const auto shown = session_.types_.display(named);
  error_with_help(
      written.span, std::format("`{}` is a type, not a trait", shown),
      "an `impl` names a trait here",
      decl.for_type != nullptr
          ? std::string("Name a trait before `for`, like `impl show for "
                        "point:`.")
          : std::format("To add methods to `{0}`, write `extend{1} {0}:`. To "
                        "give it a trait, write `impl{1} <trait> for {0}:`.",
                        shown, decl.type_params.empty() ? "" : "[...]"));
}

auto checker::report_reference_target(const ast::type_expr *written,
                                      type_id target) -> void {
  if (written == nullptr ||
      session_.types_.entry(settle(target)).kind != type_kind::ref_kind) {
    return;
  }
  const auto shown = session_.types_.display(settle(target));
  error_with_help(
      written->span,
      std::format("a block of methods cannot be for a reference, like `{}`",
                  shown),
      "a reference, not the type it points to",
      std::format("Write the block for `{}`. A method that takes `self` or "
                  "`mut self` borrows the value, so it can be called on a "
                  "`{}` as well.",
                  session_.types_.display(strip_refs(settle(target))), shown));
}

/// Checks an `impl` block: resolves its trait and its target type, reporting
/// a header that lacks one of them (`report_impl_header`); when the trait is known,
/// checks member completeness/extras via `check_impl_members`; then checks
/// every member declaration (methods, associated types) with
/// `function_.self_type_` bound to the impl's target.
auto checker::check_impl_decl(const ast::impl_decl &decl) -> void {
  const auto *const only = std::exchange(only_method_, nullptr);
  push_type_params(decl.type_params);
  const auto own_facts = declaration_facts{*this};
  record_declared_facts(decl.type_params, &decl.where_constraints);

  // The trait resolves first: its parameter's *kind* directs how the
  // `for` target is read — `impl monad for option` names the constructor
  // `option`, while `impl show for option` would name an instantiation.
  const ast::trait_decl *trait_decl = nullptr;
  const module_members *trait_owner = nullptr;
  auto trait_name = std::string{};
  if (decl.trait_type != nullptr) {
    const auto errors_before = diag_.error_count();
    const auto named = resolve_type(*decl.trait_type, bound_resolve_ctx());
    if (const auto *found =
            trait_of_impl(impl_ref{.decl = &decl,
                                   .module_name = file_.module_name_,
                                   .file_id = file_.file_id_})) {
      trait_decl = found;
      trait_owner = trait_home(*found).first;
      trait_name = trait_decl->name;
    }
    if (diag_.error_count() == errors_before &&
        (trait_decl == nullptr || decl.for_type == nullptr)) {
      report_impl_header(decl, trait_decl, named);
      pop_type_params();
      return;
    }
  }

  auto target_ctx = current_resolve_ctx();
  const auto *hk_param =
      trait_decl != nullptr && !trait_decl->type_params.empty() &&
              trait_decl->type_params.front().higher_kinded_arity > 0
          ? &trait_decl->type_params.front()
          : nullptr;
  if (hk_param != nullptr) {
    target_ctx.expected_ctor_arity = hk_param->higher_kinded_arity;
  }
  const auto written = decl.for_type != nullptr
                           ? resolve_type(*decl.for_type, target_ctx)
                           : k_unknown_type;
  report_reference_target(decl.for_type.get(), written);
  const auto target = strip_refs(written);
  const auto &target_entry = session_.types_.entry(target);

  // A higher-kinded trait is only implementable *for a constructor*: a
  // plain type has the wrong kind. (A wrong-arity constructor was already
  // diagnosed during resolution — `check_ctor_against_expected`.)
  if (hk_param != nullptr && decl.for_type != nullptr &&
      !session_.types_.is_unknown(target) &&
      target_entry.kind == type_kind::type_param_kind &&
      target_entry.ctor_arity == hk_param->higher_kinded_arity) {
    error_with_help(
        decl.for_type->span,
        std::format("an impl of `{}` for every constructor is not supported "
                    "yet",
                    trait_name),
        "a parameter, not a constructor",
        std::format("Implement `{}` for each constructor by name, like `impl "
                    "{} for option:`.",
                    trait_name, trait_name));
  } else if (hk_param != nullptr && decl.for_type != nullptr &&
             !session_.types_.is_unknown(target) &&
             target_entry.kind != type_kind::ctor_ref_kind) {
    error_with_help(
        decl.for_type->span,
        std::format("trait `{}` abstracts over a type constructor, but "
                    "`{}` is a plain type",
                    trait_name, session_.types_.display(target)),
        "impl target has the wrong kind",
        std::format("`{}` declares its parameter as `{}[{}]`, so it is "
                    "implemented for a name that still *takes* type "
                    "arguments — `option` or `list`, say — not for an "
                    "already-complete type.",
                    trait_name, hk_param->name,
                    hk_param->higher_kinded_arity == 1 ? "_" : "_, _"));
  }

  if (trait_decl != nullptr) {
    check_impl_members(decl, *trait_decl, trait_name, target_entry);
  }

  for (const auto &constraint : decl.where_constraints) {
    if (constraint.subject != nullptr) {
      resolve_type(*constraint.subject, current_resolve_ctx());
    }
    if (constraint.bound_or_type != nullptr) {
      resolve_type(*constraint.bound_or_type, bound_resolve_ctx());
    }
  }
  report_copy_bounds(decl.where_constraints);

  const auto saved_self = function_.self_type_;
  const auto saved_assoc = function_.self_assoc_types_;
  function_.self_type_ = target;
  function_.self_assoc_types_.clear();

  auto trait_args = std::vector<type_id>{};
  if (const auto *named =
          ast::as<const ast::named_type>(decl.trait_type.get())) {
    auto ctx = current_resolve_ctx();
    ctx.quiet = true;
    trait_args = trait_decl != nullptr
                     ? resolve_trait_args(*trait_decl, *named, ctx)
                     : resolve_type_args(named->type_args, ctx);
  }
  // An impl whose header cannot be read was reported there.
  const auto readable = trait_decl != nullptr && hk_param == nullptr &&
                        !session_.types_.is_unknown(target) &&
                        trait_args.size() == trait_decl->type_params.size();

  // Populate `self.<name>` associated-type references (impl-defined first,
  // falling back to the trait's default) before checking any method body,
  // since a method may reference an associated type defined later in the
  // same impl.
  if (trait_decl != nullptr) {
    for (const auto &item : trait_decl->items) {
      if (const auto *assoc =
              ast::as<const ast::associated_type_decl_node>(item.get());
          assoc != nullptr && assoc->value.default_type != nullptr) {
        function_.self_assoc_types_.emplace(
            assoc->value.name,
            readable ? bound_assoc_type(
                           type_fact{.trait = trait_decl, .args = trait_args},
                           target, assoc->value.name)
                     : resolve_type(*assoc->value.default_type,
                                    current_resolve_ctx()));
      }
    }
  }
  for (const auto &item : decl.items) {
    if (item == nullptr || item->has_error ||
        item->kind != ast::node_kind::associated_type_def_node) {
      continue;
    }
    const auto &assoc = ast::cast<const ast::associated_type_def_node>(*item);
    const auto resolved =
        assoc.value.type != nullptr
            ? resolve_type(*assoc.value.type, current_resolve_ctx())
            : k_unknown_type;
    if (readable && only == nullptr &&
        trait_decl == standard_trait("index_mut") &&
        assoc.value.name == "output_mut") {
      check_index_mut_output(assoc.value, resolved, target_entry.name,
                             trait_args.front());
    }
    function_.self_assoc_types_.insert_or_assign(assoc.value.name, resolved);
  }
  if (readable) {
    // What the trait `requires` is the impl's too: `index_ref`'s `at_ref`
    // returns a reference to `index`'s `self.output`.
    for (const auto &[name, type] :
         assoc_types_for(target, *trait_decl, trait_args)) {
      function_.self_assoc_types_.try_emplace(name, type);
    }
  }

  if (readable && only == nullptr) {
    check_assoc_bounds(decl, *trait_decl, target, trait_args);
  }

  // After `function_.self_type_` and the associated types are bound, so the
  // trait's
  // `&self` and `self.output` read as this impl's types.
  if (trait_decl != nullptr && hk_param == nullptr) {
    check_impl_signatures(decl, *trait_decl, trait_owner, trait_name);
  }

  const auto saved_block_type_params = session_.enclosing_block_type_params_;
  session_.enclosing_block_type_params_ = &decl.type_params;
  for (const auto &item : decl.items) {
    if (item == nullptr || item->has_error ||
        (only != nullptr && item.get() != only)) {
      continue;
    }
    if (item->kind == ast::node_kind::func_decl) {
      check_function(ast::cast<const ast::func_decl>(*item),
                     /*at_module_scope=*/false);
    } else if (item->kind == ast::node_kind::associated_type_def_node) {
      // Already resolved above.
    } else {
      check_item(*item, /*at_module_scope=*/false);
    }
  }
  session_.enclosing_block_type_params_ = saved_block_type_params;
  function_.self_type_ = saved_self;
  function_.self_assoc_types_ = saved_assoc;
  pop_type_params();
}

/// Checks an `extend` block: resolves its target type and checks each
/// method with `function_.self_type_` bound to it. Unlike `check_impl_decl`,
/// there is no trait to satisfy, so there is no coherence, completeness, or
/// `requires` checking — `extend` makes no conformance claim, so it needs
/// none of that bookkeeping.
auto checker::check_extend_decl(const ast::extend_decl &decl) -> void {
  const auto *const only = std::exchange(only_method_, nullptr);
  // A parameterized block's parameters scope its target type *and* every
  // member, so they go on the stack before the target resolves — otherwise
  // `extend[T] holder[T]` cannot even name `T` in its own `extend` clause.
  push_type_params(decl.type_params);
  const auto own_facts = declaration_facts{*this};
  record_declared_facts(decl.type_params, nullptr);
  const auto written =
      decl.for_type != nullptr
          ? resolve_type(*decl.for_type, current_resolve_ctx())
          : k_unknown_type;
  report_reference_target(decl.for_type.get(), written);
  const auto target = strip_refs(written);

  // `extend gen:` where `gen` is generic: the target names a constructor
  // that still takes arguments, so no member can say what `self`'s fields
  // hold. This used to type-check and then die in lowering on the first use
  // of a field ("no concrete checked type is available for this node"),
  // which told the user nothing about the actual mistake.
  const auto &target_entry = session_.types_.entry(target);
  const auto target_is_unapplied_ctor =
      target_entry.kind == type_kind::ctor_ref_kind ||
      (target_entry.decl != nullptr &&
       !target_entry.decl->type_params.empty() && target_entry.args.empty());
  if (decl.type_params.empty() && decl.for_type != nullptr &&
      target_is_unapplied_ctor) {
    const auto name = std::string(target_entry.name);
    error_with_help(
        decl.for_type->span,
        std::format("`{}` still takes type arguments, so `extend {}:` does "
                    "not name a type to extend",
                    name, name),
        "extend target is a type constructor, not a type",
        std::format(
            "Give the block its own parameter and pass it along — "
            "`extend[T] {}[T]:` — to add methods to every `{}`, or name one "
            "instantiation, as in `extend {}[int32]:`.",
            name, name, name));
  }

  if (is_blanket_target(target)) {
    error_with_help(
        decl.for_type->span,
        "an `extend` block cannot add methods to every type",
        "a type parameter, not a type",
        std::format("Declare the methods in a trait and implement that for "
                    "every type: `trait my_methods:` with the signatures, and "
                    "`impl[...] my_methods for {}:` with the bodies.",
                    session_.types_.display(target)));
  }

  const auto saved_self = function_.self_type_;
  function_.self_type_ = target;
  const auto saved_block_type_params = session_.enclosing_block_type_params_;
  session_.enclosing_block_type_params_ = &decl.type_params;
  for (const auto &item : decl.items) {
    if (item == nullptr || item->has_error ||
        (only != nullptr && item.get() != only)) {
      continue;
    }
    if (item->kind == ast::node_kind::func_decl) {
      check_function(ast::cast<const ast::func_decl>(*item),
                     /*at_module_scope=*/false);
    }
  }
  session_.enclosing_block_type_params_ = saved_block_type_params;
  function_.self_type_ = saved_self;
  pop_type_params();
}

/// How a parameter type passes its value, read off the written type:
/// owned, `&`, `&mut`, or a bare `mut` view.
auto checker::passing_mode(const ast::type_expr *type) -> std::string_view {
  if (type == nullptr) {
    return "";
  }
  if (type->kind == ast::node_kind::ref_type) {
    return ast::cast<const ast::ref_type>(*type).is_mut ? "&mut" : "&";
  }
  if (type->kind == ast::node_kind::mut_type) {
    return "mut";
  }
  return "owned";
}

/// Checks that each impl method's parameters and return type are the ones
/// its trait declares. A caller reaching the method through the trait (an
/// operator, a `where T: eq` bound) passes what the trait says, so any
/// difference is a mismatch between what the caller hands over and what
/// the body does with it. Passing mode matters most: an impl taking
/// `other: t` where the trait says `&self` would drop a value the caller
/// still owns.
///
/// Runs with `function_.self_type_` and `function_.self_assoc_types_` bound to
/// the impl. Full types are compared only when both sides resolve to known
/// types, with the method's own type parameters matched by position; otherwise
/// only the passing mode is compared.
auto checker::check_impl_signatures(const ast::impl_decl &impl,
                                    const ast::trait_decl &trait,
                                    const module_members *trait_owner,
                                    std::string_view trait_name) -> void {
  auto trait_bindings = type_scope{};
  auto trait_args_known = true;
  if (!trait.type_params.empty()) {
    const auto *named =
        impl.trait_type != nullptr &&
                impl.trait_type->kind == ast::node_kind::named_type
            ? &ast::cast<const ast::named_type>(*impl.trait_type)
            : nullptr;
    if (named == nullptr ||
        named->type_args.size() != trait.type_params.size()) {
      trait_args_known = false;
    } else {
      auto quiet_ctx = current_resolve_ctx();
      quiet_ctx.quiet = true;
      for (size_t i = 0; i < trait.type_params.size(); ++i) {
        const auto *argument =
            ast::as<const ast::type_expr>(named->type_args[i].value.get());
        if (argument == nullptr) {
          trait_args_known = false;
          break;
        }
        trait_bindings.emplace(trait.type_params[i].name,
                               resolve_type(*argument, quiet_ctx));
      }
    }
  }
  const auto trait_scope = resolve_ctx{.module = trait_owner,
                                       .param_bindings = nullptr,
                                     .use_type_param_stack = false,
                                     .quiet = true};
  auto own_scope = current_resolve_ctx();
  own_scope.quiet = true;
  const auto known = [&](type_id type) -> bool {
    return !mentions_unknown(type);
  };

  for (const auto &item : impl.items) {
    if (item == nullptr || item->has_error ||
        item->kind != ast::node_kind::func_decl) {
      continue;
    }
    const auto &fn = ast::cast<const ast::func_decl>(*item);
    if (fn.body_expr == nullptr && fn.body_stmts.empty() &&
        !fn.modifiers.is_intrinsic) {
      error_with_help(fn.span, std::format("method `{}` has no body", fn.name),
                      "only its first line is written",
                      "An `impl` says what each method does. End the line with "
                      "`:` and write the body below it.");
    }
    const ast::func_decl *declared = nullptr;
    for (const auto &trait_item : trait.items) {
      if (trait_item != nullptr &&
          trait_item->kind == ast::node_kind::func_decl &&
          ast::cast<const ast::func_decl>(*trait_item).name == fn.name) {
        declared = &ast::cast<const ast::func_decl>(*trait_item);
        break;
      }
    }
    // A missing member or a parameter-count mismatch is reported by
    // `check_impl_members`.
    if (declared == nullptr || declared->params.size() != fn.params.size()) {
      continue;
    }
    // An unannotated parameter may stand for one of the trait's brackets
    // (chapter 4), so only a method that writes every type is counted.
    const auto same_params =
        fn.type_params.size() == declared->type_params.size() &&
        std::ranges::equal(fn.type_params, declared->type_params, {},
                           &ast::type_param::higher_kinded_arity,
                           &ast::type_param::higher_kinded_arity);
    if (!same_params && !leaves_type_open(fn) && !leaves_type_open(*declared)) {
      report_impl_type_params(fn, *declared, trait_name);
      continue;
    }
    // The trait's `U` is the impl's parameter in the same place, whatever
    // its name.
    auto trait_types = trait_bindings;
    auto own_types = type_scope{};
    for (size_t i = 0; same_params && i < fn.type_params.size(); ++i) {
      const auto id = param_id(fn.type_params[i]);
      trait_types.insert_or_assign(declared->type_params[i].name, id);
      own_types.insert_or_assign(fn.type_params[i].name, id);
    }
    auto trait_ctx = trait_scope;
    trait_ctx.param_bindings = &trait_types;
    auto impl_ctx = own_scope;
    impl_ctx.param_bindings = &own_types;
    const auto compare_types = trait_args_known && same_params;
    if (compare_types) {
      auto args = std::vector<type_id>{};
      for (const auto &param : trait.type_params) {
        args.push_back(trait_bindings.at(param.name));
      }
      check_impl_method_bounds(fn, *declared, trait, args);
    }

    for (size_t i = 0; i < fn.params.size(); ++i) {
      const auto &param = fn.params[i];
      const auto &expected = declared->params[i];
      const auto name = param_name_of(param);
      if (name == "self" && param_name_of(expected) == "self") {
        const auto mode = declared_receiver(fn);
        const auto declared_mode = declared_receiver(*declared);
        if (mode != declared_mode) {
          const auto spell = [](receiver_mode m) -> std::string_view {
            return m == receiver_mode::consuming   ? "self: self"
                   : m == receiver_mode::exclusive ? "mut self"
                                                   : "self";
          };
          error_with_help(
              param.span,
              std::format("method `{}` takes `{}`, but trait `{}` declares "
                          "it with `{}`",
                          fn.name, spell(mode), trait_name,
                          spell(declared_mode)),
              "receiver differs from the trait",
              std::format("Write `{}` here. {}Code that calls `{}` through "
                          "the trait passes the receiver the way the trait "
                          "declares it.",
                          spell(declared_mode),
                          declared_mode == receiver_mode::consuming
                              ? "It takes ownership of the value, while "
                                "`self` alone only borrows it. "
                          : mode == receiver_mode::consuming
                              ? "The trait only lends the value, so the "
                                "method cannot take ownership of it. "
                              : "",
                          fn.name));
        }
        continue;
      }
      if (param_name_of(expected) == "self") {
        const auto written = param_name_of(param);
        error_with_help(
            param.span,
            std::format("method `{}` takes no `self`, but trait `{}` declares "
                        "it with one",
                        fn.name, trait_name),
            "receiver differs from the trait",
            std::format("Write `self` here{}. Code that calls `{}` through "
                        "the trait lends the method its receiver.",
                        written.empty()
                            ? std::string{}
                            : std::format(" in place of `{}`", written),
                        fn.name));
        continue;
      }
      if (param.type_annotation == nullptr ||
          expected.type_annotation == nullptr) {
        continue;
      }
      const auto expected_type =
          compare_types ? resolve_type(*expected.type_annotation, trait_ctx)
                        : k_unknown_type;
      const auto written_type =
          compare_types ? resolve_type(*param.type_annotation, impl_ctx)
                        : k_unknown_type;
      const auto both_known = known(expected_type) && known(written_type);
      const auto mode = passing_mode(param.type_annotation.get());
      const auto expected_mode = passing_mode(expected.type_annotation.get());
      if (both_known ? expected_type == written_type : mode == expected_mode) {
        continue;
      }
      const auto label_name = name.empty()
                                  ? std::format("parameter {}", i + 1)
                                  : std::format("parameter `{}`", name);
      const auto found_text = both_known ? session_.types_.display(written_type)
                                         : std::string(mode);
      const auto expected_text = both_known
                                     ? session_.types_.display(expected_type)
                                     : std::string(expected_mode);
      auto help = std::format(
          "Write `{}` here, as the trait does. Code that calls `{}` through "
          "the trait passes this argument as `{}`, so the method has to "
          "accept exactly that.",
          expected_text, fn.name, expected_text);
      if (mode != expected_mode) {
        help += expected_mode == "owned"
                    ? " The trait hands the value over, so the method owns "
                      "it."
                    : " A reference only borrows the value: the caller "
                      "keeps it, and the method must not drop it.";
      }
      error_with_help(
          param.type_annotation->span,
          std::format("{} of `{}` has type `{}`, but trait `{}` declares "
                      "it as `{}`",
                      label_name, fn.name, found_text, trait_name,
                      expected_text),
          "parameter type differs from the trait", help);
    }

    // A trait method with neither a body nor a result type returns `unit`.
    if (compare_types && fn.return_type == nullptr &&
        (declared->return_type != nullptr ||
         (declared->body_expr == nullptr && declared->body_stmts.empty()))) {
      const auto expected =
          declared->return_type != nullptr
              ? resolve_type(*declared->return_type, trait_ctx)
              : session_.types_.builtin("unit");
      if (known(expected)) {
        trait_results_.insert_or_assign(
            &fn, trait_result{.type = expected,
                              .trait_name = std::string(trait_name)});
        require_trait_result(fn);
      }
    }
    if (compare_types && fn.return_type != nullptr &&
        declared->return_type != nullptr) {
      const auto expected_type =
          resolve_type(*declared->return_type, trait_ctx);
      const auto written_type = resolve_type(*fn.return_type, impl_ctx);
      if (known(expected_type) && known(written_type) &&
          expected_type != written_type) {
        error_with_help(
            fn.return_type->span,
            std::format("method `{}` returns `{}`, but trait `{}` declares "
                        "it to return `{}`",
                        fn.name, session_.types_.display(written_type),
                        trait_name, session_.types_.display(expected_type)),
            "return type differs from the trait",
            std::format("Write `-> {}` here. Code that calls `{}` through "
                        "the trait reads its result as `{}`.",
                        session_.types_.display(expected_type), fn.name,
                        session_.types_.display(expected_type)));
      }
    }
  }
}

auto checker::report_impl_type_params(const ast::func_decl &fn,
                                      const ast::func_decl &declared,
                                      std::string_view trait_name) -> void {
  auto brackets = std::string{};
  for (const auto &param : declared.type_params) {
    brackets += (brackets.empty() ? "" : ", ") + param.name;
  }
  const auto count = [](size_t n) -> std::string {
    return n == 0 ? std::string("no type parameters")
                  : std::format("{} type parameter{}", n, n == 1 ? "" : "s");
  };
  error_with_help(
      fn.span,
      std::format("method `{}` has {}, but trait `{}` declares it with {}",
                  fn.name, count(fn.type_params.size()), trait_name,
                  count(declared.type_params.size())),
      "type parameters differ from the trait",
      brackets.empty()
          ? std::format("Write `def {}` without brackets, as the trait does.",
                        fn.name)
          : std::format("Write `def {}[{}]`, as the trait does. Code that "
                        "calls `{}` through the trait chooses these types, so "
                        "the method has to work for every one of them.",
                        fn.name, brackets, fn.name));
}

auto checker::check_impl_method_bounds(const ast::func_decl &fn,
                                       const ast::func_decl &declared,
                                       const ast::trait_decl &trait,
                                       const std::vector<type_id> &trait_args)
    -> void {
  const auto bounded = [](const ast::type_param &param) -> bool {
    return param.bound_or_type != nullptr;
  };
  if (std::ranges::none_of(fn.type_params, bounded) &&
      fn.where_constraints.empty()) {
    return;
  }
  // What a call through a bound knows: the impl's own bounds, and what the
  // trait's method says of its parameters, read with the impl's arguments.
  // Said of the trait's own parameters, and only while this method is
  // compared with it.
  const auto saved_facts = declared_facts_;
  const auto saved_scoped = scoped_facts_;
  const auto saved_noted = assoc_bounds_noted_;
  auto own = type_scope{};
  for (size_t i = 0; i < fn.type_params.size(); ++i) {
    const auto id = param_id(declared.type_params[i]);
    own.insert_or_assign(fn.type_params[i].name, id);
    declared_facts_.erase(id);
  }
  // In scope, so that the bounds are asked of them as of any parameter of the
  // code being checked (`is_rigid_param`), under the names the impl uses.
  function_.type_params_.push_back(std::move(own));
  in_trait_bounds(
      trait, function_.self_type_, trait_args,
      [&](const resolve_ctx &ctx) -> bool {
        auto bindings = *ctx.param_bindings;
        for (const auto &param : declared.type_params) {
          bindings.insert_or_assign(param.name, param_id(param));
        }
        auto in = ctx;
        in.param_bindings = &bindings;
        for (const auto &param : declared.type_params) {
          if (param.bound_or_type != nullptr &&
              (!param.is_value_param ||
               names_trait_or_concept(*param.bound_or_type))) {
            add_bound_facts(param_id(param), *param.bound_or_type, in);
          }
        }
        for (const auto &constraint : declared.where_constraints) {
          if (constraint.subject != nullptr &&
              constraint.bound_or_type != nullptr) {
            const auto subject = resolve_type(*constraint.subject, in);
            if (!session_.types_.is_unknown(strip_refs(subject))) {
              add_bound_facts(subject, *constraint.bound_or_type, in);
            }
          }
        }
        return true;
      });
  auto ctx = current_resolve_ctx();
  ctx.quiet = true;
  const auto check = [&](type_id subject, const std::string &spelled,
                         const ast::type_expr &bound) -> bool {
    const auto missing = bound_holds(subject, bound, ctx);
    if (missing.empty()) {
      return true;
    }
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("method `{}` needs `{}: {}`, but trait `{}` does not ask "
                    "for it",
                    fn.name, spelled, missing.front(), trait.name),
        file_.file_id_);
    diag.with_label(bound.span, "stricter than the trait");
    diag.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("the trait declares `{}` here", fn.name),
                   trait_home(trait).second)
            .with_label(declared.span, "callers through the trait see this"));
    diag.with_note(std::format(
        "code with a bound `T: {0}` calls `{1}` by what the trait says, with "
        "any type the trait allows, so every impl has to accept them all",
        trait.name, fn.name));
    diag.with_help(std::format(
        "Remove `{}` here and write the body without it, or add the bound to "
        "`{}` in trait `{}`, so that every caller has to meet it.",
        missing.front(), fn.name, trait.name));
    emit_diag(diag);
    mark_error();
    return false;
  };
  auto held = true;
  for (size_t i = 0; held && i < fn.type_params.size(); ++i) {
    const auto &param = fn.type_params[i];
    if (param.bound_or_type != nullptr &&
        (!param.is_value_param ||
         names_trait_or_concept(*param.bound_or_type))) {
      held = check(param_id(declared.type_params[i]), param.name,
                   *param.bound_or_type);
    }
  }
  for (const auto &constraint : fn.where_constraints) {
    if (held && constraint.subject != nullptr &&
        constraint.bound_or_type != nullptr) {
      const auto subject = resolve_type(*constraint.subject, ctx);
      held = check(subject, session_.types_.display(subject),
                   *constraint.bound_or_type);
    }
  }
  function_.type_params_.pop_back();
  declared_facts_ = saved_facts;
  scoped_facts_ = saved_scoped;
  assoc_bounds_noted_ = saved_noted;
}

auto checker::require_trait_result(const ast::func_decl &fn) -> void {
  const auto wanted = trait_results_.find(&fn);
  const auto found = inferred_returns_.find(&fn);
  if (wanted == trait_results_.end() || found == inferred_returns_.end()) {
    return;
  }
  // An `async def` is compared by what its body returns, as it is written.
  const auto task = session_.task_types_.find(&fn);
  const auto returned =
      task != session_.task_types_.end() ? task->second.body : found->second;
  if (mentions_unknown(returned) || returned == k_error_type ||
      returned == wanted->second.type) {
    return;
  }
  const auto expected = session_.types_.display(wanted->second.type);
  error_with_help(
      fn.span,
      std::format("method `{}` returns `{}`, but trait `{}` declares it to "
                  "return `{}`",
                  fn.name, session_.types_.display(returned),
                  wanted->second.trait_name, expected),
      "return type differs from the trait",
      std::format("Write `-> {}` after the parameters. Code that calls `{}` "
                  "through the trait reads its result as `{}`.",
                  expected, fn.name, expected));
}

/// Validates an impl's members against its trait's requirements: every
/// non-default trait method must be implemented, every associated type
/// without a default must be defined, every impl method must actually be
/// a trait member with a matching parameter count, and every trait
/// `requires` obligation must already be satisfied by the target type.
auto checker::check_impl_members(const ast::impl_decl &impl,
                                 const ast::trait_decl &trait,
                                 std::string_view trait_name,
                                 const type_entry &target) -> void {
  auto impl_methods = std::unordered_map<std::string, const ast::func_decl *>{};
  auto impl_assoc_types = std::unordered_set<std::string>{};
  for (const auto &item : impl.items) {
    if (item == nullptr || item->has_error) {
      continue;
    }
    if (item->kind == ast::node_kind::func_decl) {
      const auto &fn = ast::cast<const ast::func_decl>(*item);
      impl_methods.emplace(fn.name, &fn);
    } else if (item->kind == ast::node_kind::associated_type_def_node) {
      impl_assoc_types.insert(
          ast::cast<const ast::associated_type_def_node>(*item).value.name);
    }
  }

  auto trait_methods =
      std::unordered_map<std::string, const ast::func_decl *>{};
  auto missing_methods = std::string{};
  auto missing_assoc = std::string{};
  for (const auto &item : trait.items) {
    if (item == nullptr) {
      continue;
    }
    if (item->kind == ast::node_kind::func_decl) {
      const auto &fn = ast::cast<const ast::func_decl>(*item);
      trait_methods.emplace(fn.name, &fn);
      const auto has_default =
          fn.body_expr != nullptr || !fn.body_stmts.empty();
      if (!has_default && !impl_methods.contains(fn.name)) {
        if (!missing_methods.empty()) {
          missing_methods += ", ";
        }
        missing_methods += std::format("`{}`", fn.name);
      }
    } else if (item->kind == ast::node_kind::associated_type_decl_node) {
      const auto &assoc =
          ast::cast<const ast::associated_type_decl_node>(*item);
      if (assoc.value.default_type == nullptr &&
          !impl_assoc_types.contains(assoc.value.name)) {
        if (!missing_assoc.empty()) {
          missing_assoc += ", ";
        }
        missing_assoc += std::format("`{}`", assoc.value.name);
      }
    }
  }

  for (const auto &[name, method] : impl_methods) {
    if (const auto found = trait_methods.find(name);
        found != trait_methods.end()) {
      impl_trait_methods_.insert_or_assign(method, found->second);
    }
  }

  const auto target_name = target.decl != nullptr ? target.decl->name
                           : !target.name.empty()
                               ? target.name
                               : session_.types_.display(k_unknown_type);

  if (!missing_methods.empty()) {
    error_with_help(
        impl.span,
        std::format("implementation of trait `{}` for `{}` is missing "
                    "method{} {}",
                    trait_name, target_name,
                    missing_methods.find(',') != std::string::npos ? "s" : "",
                    missing_methods),
        "incomplete trait implementation",
        "Every trait method without a default body must be implemented.");
  }
  if (!missing_assoc.empty()) {
    error_with_help(
        impl.span,
        std::format("implementation of trait `{}` for `{}` is missing "
                    "associated type{} {}",
                    trait_name, target_name,
                    missing_assoc.find(',') != std::string::npos ? "s" : "",
                    missing_assoc),
        "incomplete trait implementation",
        "Define the associated type with `type name = ...` inside the "
        "impl.");
  }

  for (const auto &[name, fn] : impl_methods) {
    const auto it = trait_methods.find(name);
    if (it == trait_methods.end()) {
      error_with_help(
          fn->span,
          std::format("`{}` is not a member of trait `{}`", name, trait_name),
          "unexpected method in trait implementation",
          std::format("Move `{}` into an inherent `impl {}:` block, or add "
                      "it to the trait.",
                      name, target_name));
      continue;
    }
    if (fn->params.size() != it->second->params.size()) {
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("method `{}` takes {} parameter{}, but trait `{}` "
                      "declares it with {}",
                      name, fn->params.size(),
                      fn->params.size() == 1 ? "" : "s", trait_name,
                      it->second->params.size()),
          file_.file_id_);
      diag.with_label(fn->span, "signature differs from the trait");
      emit_diag(diag);
      mark_error();
    }
  }

  // `requires` obligations: implementing this trait demands the others.
  // Constructor targets (`impl monad for option`) participate too.
  const auto known = impl_of_decl_.find(&impl);
  if (trait.requires_bound.has_value() && known != impl_of_decl_.end() &&
      read_impl_header(*known->second)) {
    const auto &header = *known->second;
    for (const auto &term : trait.requires_bound->terms) {
      if (term.type == nullptr ||
          term.type->kind != ast::node_kind::named_type) {
        continue;
      }
      const auto &named = ast::cast<const ast::named_type>(*term.type);
      if (named.path.empty()) {
        continue;
      }
      const auto [home, file] = trait_home(trait);
      if (in_scope_of(home, file, [&] { return names_copy(named); })) {
        if (!type_is_copy(header.target)) {
          report_required_copy(impl, trait, header.target);
        }
        continue;
      }
      const auto declared =
          in_scope_of(home, file, [&] { return find_trait_decl(named.path); });
      if (!declared.has_value() && in_scope_of(home, file, [&] {
            return find_concept_decl(named.path).has_value();
          })) {
        continue; // Reported at the trait.
      }
      // What is required is stated over the trait's own arguments:
      // `index_mut[int64]` needs `index[int64]`, and an `index[usize]` is not
      // it.
      auto needed = std::vector<type_id>{};
      if (header.args.size() == trait.type_params.size()) {
        needed = in_trait_bounds(
            trait, header.target, header.args, [&](const resolve_ctx &ctx) {
              return declared.has_value()
                         ? resolve_trait_args(*declared->ref.decl, named, ctx)
                         : resolve_type_args(named.type_args, ctx);
            });
      }
      const auto *required_trait =
          declared.has_value() ? declared->ref.decl : nullptr;
      // A type parameter has what its bounds say, which `has_impl` does not
      // look at.
      if (has_impl(header.target, required_trait, needed) ||
          (required_trait != nullptr &&
           target.kind != type_kind::ctor_ref_kind && target.decl == nullptr &&
           satisfies_trait(header.target, *required_trait, needed))) {
        continue;
      }
      const auto required = required_trait == nullptr
                                ? named.path.back()
                                : display_fact(type_fact{
                                      .trait = required_trait, .args = needed});
      const auto derived = session_.derived_impl_origin_spans_.contains(&impl);
      error_with_help(
          impl_report_span(impl),
          std::format("trait `{}` requires `{}`, but `{}` does not "
                      "implement it",
                      trait_name, required, target_name),
          derived ? "this `deriving` clause implements `" +
                        std::string(trait_name) + "`"
                  : "unsatisfied trait requirement",
          derived ? std::format("Add `{}` to this `deriving` clause (`{}` "
                                "is derived from the same field list), or "
                                "write `impl {} for {}` by hand.",
                                required, required, required, target_name)
          : is_blanket_target(header.target)
              ? std::format("Add the bound, as in `impl[{0}: {1}]`, so that "
                            "the impl is only for types that have `{1}`.",
                            target_name, required)
                  : std::format("Add `impl {} for {}` (or derive it) before "
                                "implementing `{}`.",
                                required, target_name, trait_name));
    }
  }
}

auto checker::report_required_copy(const ast::impl_decl &impl,
                                   const ast::trait_decl &trait, type_id target)
    -> void {
  const auto shown = session_.types_.display(target);
  error_with_help(
      impl_report_span(impl),
      std::format("trait `{}` requires `copy`, but `{}` is not `copy`",
                  trait.name, shown),
      "unsatisfied trait requirement",
      is_blanket_target(target)
          ? std::format("Add the bound, as in `impl[{}: copy]`, so that the "
                        "impl is only for types that are `copy`.",
                        shown)
          : std::format(
                "Only the builtin scalars, `str`, `&T`, raw pointers and the "
                "read-only views are `copy`, with the sums and ranges made of "
                "them. A value of any other type moves. Implement `{}` for "
                "one of those, or take `copy` out of its `requires`.",
                trait.name));
}

/// Checks a `trait` declaration: binds its type parameters and a
/// self-referential `self` type parameter, resolves its `requires` bound
/// and associated-type defaults, and checks each method declaration
/// (including any default body) as an ordinary function.
namespace {

/// The `some` in what `method` is written to return. A generator's is not
/// counted: every generator of one item type has the same type, whichever
/// impl it is of.
[[nodiscard]] auto some_in_result(const ast::func_decl &method)
    -> const ast::node * {
  const ast::node *found = nullptr;
  if (method.return_type != nullptr && !method.modifiers.is_generator) {
    ast::walk(*method.return_type, [&](const ast::node &part) -> bool {
      if (found == nullptr && part.kind == ast::node_kind::existential_type) {
        found = &part;
      }
      return found == nullptr;
    });
  }
  return found;
}

} // namespace

auto checker::refuse_some_result(const ast::trait_decl &trait,
                                 const ast::func_decl &method,
                                 const ast::node &some) -> void {
  // `some show` reads as the bound of the associated type to write instead.
  auto bound = std::string("...");
  if (&some == method.return_type.get()) {
    const auto shown = session_.types_.display(
        signature_return_type(method, file_.module_, &trait.type_params));
    if (shown.starts_with("some ")) {
      bound = shown.substr(std::string_view("some ").size());
    }
  }
  error_with_help(
      some.span, "a method of a trait cannot return `some`",
      std::format("each impl of `{}` would hide a type of its own here",
                  trait.name),
      std::format("Give the trait an associated type and return that. Write "
                  "`type {0}_result: {1}` in `{2}`, and `self.{0}_result` in "
                  "place of the `some`. Each impl then says which type it is.",
                  method.name, bound, trait.name));
}

auto checker::check_trait_decl(const ast::trait_decl &decl) -> void {
  const auto *const only = std::exchange(only_method_, nullptr);
  push_type_params(decl.type_params);
  const auto saved_self = function_.self_type_;
  const auto saved_assoc = function_.self_assoc_types_;
  function_.self_type_ = session_.types_.type_param("self");
  function_.self_assoc_types_.clear();
  const auto own_facts = declaration_facts{*this};
  record_declared_facts(decl.type_params, nullptr);
  // Inside its own body a trait's `self` implements the trait itself, at
  // its own parameters — which is what lets a default method call its
  // siblings — and everything the trait `requires`.
  auto self_args = std::vector<type_id>{};
  for (const auto &param : decl.type_params) {
    self_args.push_back(session_.types_.type_param(
        param.name, param.higher_kinded_arity, &param));
  }
  auto self_facts = std::vector<type_fact>{};
  add_fact_closure(decl, self_args, self_facts);
  scoped_facts_.emplace_back(function_.self_type_,
                             type_facts{.traits = std::move(self_facts)});
  if (requires_copy(decl)) {
    // The default bodies are built with `self` as a parameter that copies.
    auto &copied = declared_bounds_[&decl.type_params].copy_params;
    if (!std::ranges::contains(copied, function_.self_type_)) {
      copied.push_back(function_.self_type_);
    }
  }
  if (const auto subject = trait_subject(decl);
      subject != function_.self_type_) {
    // What implements it is a constructor, so `F` has its static methods.
    // A bound on a constructor is written without arguments (`M: monad`).
    auto constructor_facts = std::vector<type_fact>{};
    add_fact_closure(decl, {}, constructor_facts);
    scoped_facts_.emplace_back(
        subject, type_facts{.traits = std::move(constructor_facts)});
  }

  if (decl.requires_bound.has_value()) {
    for (const auto &term : decl.requires_bound->terms) {
      if (term.type == nullptr) {
        continue;
      }
      resolve_type(*term.type, bound_resolve_ctx());
      const auto *named = ast::as<const ast::named_type>(term.type.get());
      if (named != nullptr && !named->path.empty() && !names_copy(*named) &&
          !find_trait_decl(named->path).has_value() &&
          find_concept_decl(named->path).has_value()) {
        const auto &name = named->path.back();
        error_with_help(
            named->span,
            std::format("a trait cannot require `{}`, which is a concept",
                        name),
            "expected a trait or `copy`",
            std::format("`requires` names the traits that a type must also "
                        "implement. Put the bound where the trait is used, as "
                        "in `[T: {} + {}]`.",
                        decl.name, name));
      }
    }
  }

  // `self.<name>` in any member, which can name an associated type declared
  // later in the trait: its default, or `self`'s projection.
  function_.self_assoc_types_ =
      assoc_types_for(function_.self_type_, decl, self_args);
  for (const auto &item : decl.items) {
    if (const auto *assoc =
            ast::as<const ast::associated_type_decl_node>(item.get());
        assoc != nullptr && assoc->value.bound != nullptr) {
      resolve_type(*assoc->value.bound, bound_resolve_ctx());
    }
  }

  const auto saved_block_type_params = session_.enclosing_block_type_params_;
  session_.enclosing_block_type_params_ = &decl.type_params;
  for (const auto &item : decl.items) {
    if (item == nullptr || item->has_error ||
        (only != nullptr && item.get() != only)) {
      continue;
    }
    if (item->kind == ast::node_kind::func_decl) {
      const auto &method = ast::cast<const ast::func_decl>(*item);
      record_trait_method_signature(decl, method);
      if (const auto *some = some_in_result(method); some != nullptr) {
        if (only == nullptr) {
          refuse_some_result(decl, method, *some);
        }
        continue;
      }
      check_function(method, /*at_module_scope=*/false);
      if (method.return_type == nullptr) {
        // The body has said what it returns.
        record_trait_method_signature(decl, method);
      }
    }
  }
  session_.enclosing_block_type_params_ = saved_block_type_params;

  function_.self_type_ = saved_self;
  function_.self_assoc_types_ = saved_assoc;
  pop_type_params();
}

auto checker::is_settled_type(type_id id) -> bool {
  const auto entry = session_.types_.entry(id); // copy: callers may intern
  switch (entry.kind) {
  case type_kind::unknown_kind:
  case type_kind::error_kind:
  case type_kind::type_var_kind:
    return false;
  default:
    break;
  }
  const auto has_result =
      entry.kind == type_kind::fn_kind || entry.kind == type_kind::ref_kind ||
      entry.kind == type_kind::ptr_kind ||
      entry.kind == type_kind::array_kind ||
      entry.kind == type_kind::param_app_kind;
  return (!has_result || is_settled_type(entry.result)) &&
         std::ranges::all_of(entry.args, [this](type_id arg) -> bool {
           return is_settled_type(arg);
         });
}

auto checker::record_trait_method_signature_early(
    const ast::trait_decl &trait, const ast::func_decl &method,
    const module_members *owner, file_id_type file) -> void {
  const auto saved_module = file_.module_;
  const auto saved_file = file_.file_id_;
  const auto saved_self = function_.self_type_;
  const auto saved_block_type_params = session_.enclosing_block_type_params_;
  file_.module_ = owner;
  file_.file_id_ = file;
  function_.self_type_ = session_.types_.type_param("self");
  session_.enclosing_block_type_params_ = &trait.type_params;
  push_type_params(trait.type_params);
  record_trait_method_signature(trait, method);
  pop_type_params();
  session_.enclosing_block_type_params_ = saved_block_type_params;
  function_.self_type_ = saved_self;
  file_.file_id_ = saved_file;
  file_.module_ = saved_module;
}

auto checker::record_trait_method_signature(const ast::trait_decl &trait,
                                            const ast::func_decl &method)
    -> void {
  auto &types = session_.types_;
  const auto self = function_.self_type_;
  // What a call through a bound sees of `add(self, other: &self) ->
  // self.output`: `output`'s default, which a bound fixes it to, or `self`'s
  // projection when it has none.
  auto self_args = std::vector<type_id>{};
  for (const auto &param : trait.type_params) {
    self_args.push_back(
        types.type_param(param.name, param.higher_kinded_arity, &param));
  }
  const auto saved_assoc = std::exchange(
      function_.self_assoc_types_, assoc_types_for(self, trait, self_args));
  const auto receiver = declared_receiver(method);
  const auto has_self = receiver != receiver_mode::none;
  auto params = signature_params(method, file_.module_, /*skip_self=*/has_self,
                                 &trait.type_params);
  // A default body with no written result type is inferred when the body is
  // checked; such a method has no entry before. Without a body it returns
  // `unit`.
  const auto has_body =
      method.body_expr != nullptr || !method.body_stmts.empty();
  auto result = types.builtin("unit");
  if (method.return_type != nullptr) {
    result = signature_return_type(method, file_.module_, &trait.type_params);
  } else if (has_body) {
    const auto inferred = inferred_returns_.find(&method);
    result = inferred != inferred_returns_.end() ? settle(inferred->second)
                                                 : k_unknown_type;
  }
  function_.self_assoc_types_ = saved_assoc;

  // An unannotated parameter that the body leaves open is a parameter in
  // brackets of the method, named by its implicit signature.
  const auto implicit = implicit_signatures_.find(&method);
  if (implicit != implicit_signatures_.end()) {
    auto opened = param_subst{};
    for (const auto &[leaf, param] : implicit->second.open_params) {
      opened.emplace(leaf_ctxt_.zonk(leaf), param);
    }
    const auto in_params = [&](type_id type) -> type_id {
      return substitute_solved(settle(type), opened);
    };
    const auto first = has_self ? std::size_t{1} : std::size_t{0};
    for (std::size_t i = 0; i < params.size(); ++i) {
      if (method.params[i + first].type_annotation == nullptr) {
        params[i].type = in_params(implicit->second.params[i + first]);
      }
    }
    if (method.return_type == nullptr) {
      result = in_params(implicit->second.result);
    }
  }

  if (!is_settled_type(result)) {
    return;
  }
  auto param_types = std::vector<type_id>{};
  if (has_self) {
    // A `self` of another type is reported where the method is checked.
    param_types.push_back(
        receiver == receiver_mode::consuming
            ? self
            : types.ref_to(self, receiver == receiver_mode::exclusive));
  }
  for (const auto &param : params) {
    if (!is_settled_type(param.type)) {
      return;
    }
    param_types.push_back(param.type);
  }
  auto generic_params = std::vector<type_id>{self};
  for (const auto &param : trait.type_params) {
    generic_params.push_back(param_id(param));
  }
  for (const auto &param : method.type_params) {
    generic_params.push_back(param_id(param));
  }
  if (implicit != implicit_signatures_.end()) {
    for (const auto &[leaf, param] : implicit->second.open_params) {
      generic_params.push_back(param);
    }
  }
  trait_method_signatures_.insert_or_assign(
      &method,
      trait_method_signature{
          .trait = &trait,
          .trait_name = trait.name,
          .owner_module =
              file_.module_ != nullptr ? file_.module_->module_name : "",
          .generic_params = std::move(generic_params),
          .signature = types.fn_of(std::move(param_types), result),
          .receiver = receiver});
}

/// Checks a `concept` declaration: binds its parameters as generic type
/// parameters, then resolves each constraint's subject and (whether it's
/// a trait/concept bound or a compile-time value expression) its
/// bound-or-expression payload.
auto checker::check_concept_decl(const ast::concept_decl &decl) -> void {
  auto param_scope = type_scope{};
  for (const auto &param : decl.params) {
    if (!param.name.empty()) {
      // A concept parameter is its own node kind with no `ast::type_param`
      // to key on, so these keep the by-name identity.
      param_scope.emplace(
          param.name,
          session_.types_.type_param(param.name, param.higher_kinded_arity));
    }
  }
  function_.type_params_.push_back(std::move(param_scope));

  for (const auto &constraint : decl.constraints) {
    if (constraint.subject != nullptr) {
      resolve_type(*constraint.subject, current_resolve_ctx());
    }
    if (constraint.bound_or_expr != nullptr &&
        !constraint.bound_or_expr->has_error) {
      if (const auto *type =
              ast::as<const ast::type_expr>(constraint.bound_or_expr.get())) {
        resolve_type(*type, bound_resolve_ctx());
      } else if (const auto *expr =
                     ast::as<const ast::expr>(constraint.bound_or_expr.get())) {
        push_scope();
        infer_expr(*expr, k_unknown_type);
        pop_scope();
      }
    }
  }

  pop_type_params();
}

/// Checks a `signature` declaration for well-formedness: each abstract
/// `type` member is bound as an opaque type parameter (so later members may
/// reference it, e.g. `def connect(url: str) -> conn`), then every `def`
/// member's signature and every required `static`'s type is resolved. A
/// signature is never a type and never enters `type_table`; it only
/// describes the shape a module must have to satisfy it
/// (`spec/module-values-design.md` §3).
auto checker::check_signature_decl(const ast::signature_decl &decl) -> void {
  auto param_scope = type_scope{};
  for (const auto &item : decl.items) {
    if (item == nullptr || item->has_error ||
        item->kind != ast::node_kind::associated_type_decl_node) {
      continue;
    }
    const auto &assoc = ast::cast<const ast::associated_type_decl_node>(*item);
    if (!assoc.value.name.empty()) {
      param_scope.emplace(assoc.value.name,
                          session_.types_.type_param(assoc.value.name));
    }
  }
  function_.type_params_.push_back(std::move(param_scope));

  for (const auto &item : decl.items) {
    if (item == nullptr || item->has_error) {
      continue;
    }
    if (item->kind == ast::node_kind::func_decl) {
      check_function(ast::cast<const ast::func_decl>(*item),
                     /*at_module_scope=*/false);
    } else if (item->kind == ast::node_kind::static_decl) {
      const auto &stat = ast::cast<const ast::static_decl>(*item);
      if (stat.type_annotation != nullptr) {
        resolve_type(*stat.type_annotation, current_resolve_ctx());
      }
    }
  }

  pop_type_params();
}

/// Resolves the `signature` a module-parameter bound names, or `nullptr` if
/// the bound is not a single-signature bound. `DB: backend` stores its bound
/// as a `bound_type` wrapping one term whose `named_type` path names the
/// signature.
auto checker::resolve_bound_signature(const ast::type_expr &bound_expr) const
    -> const ast::signature_decl * {
  const ast::named_type *named = nullptr;
  if (const auto *bt = ast::as<const ast::bound_type>(&bound_expr)) {
    if (bt->value.terms.size() == 1 && bt->value.terms.front().type) {
      named =
          ast::as<const ast::named_type>(bt->value.terms.front().type.get());
    }
  } else if (const auto *nt = ast::as<const ast::named_type>(&bound_expr)) {
    named = nt;
  }
  if (named == nullptr || named->path.empty()) {
    return nullptr;
  }
  const auto found = find_declaration(&module_members::signatures, named->path);
  return found.has_value() ? found->ref.decl : nullptr;
}

/// Resolves the functor a `use m[args]` path names, or `nullopt` if no
/// parameterized module by that name is in scope.
auto checker::resolve_functor(const std::vector<std::string> &path) const
    -> std::optional<resolved_functor> {
  if (path.empty()) {
    return std::nullopt;
  }
  const auto found = find_declaration(&module_members::functors, path);
  if (!found.has_value()) {
    return std::nullopt;
  }
  return resolved_functor{.ref =
                              &found->owner->functors.at(found->ref.decl->name),
                          .owner = found->owner};
}

/// Resolves a module named by a functor argument (a `named_type` path),
/// trying the path as written, relative to the current module, then through
/// an import.
auto checker::resolve_arg_module(const ast::named_type &nt) const
    -> const module_members * {
  if (nt.path.empty()) {
    return nullptr;
  }
  const auto named_by =
      [&](const std::vector<std::string> &path) -> const module_members * {
    return index_.find_module(join_strings(index_.resolve_path(path), "."));
  };
  if (nt.path.front() == "super") {
    const auto absolute = absolute_module_path(nt.path, scope_path());
    return absolute.has_value() ? named_by(*absolute) : nullptr;
  }
  if (const auto *module = named_by(nt.path)) {
    return module;
  }
  auto relative = split_module_name(scope_path());
  relative.insert(relative.end(), nt.path.begin(), nt.path.end());
  if (const auto *module = named_by(relative)) {
    return module;
  }
  // An imported module: `use pkg.postgres` binds `postgres` to that module.
  if (const auto *binding = find_import(nt.path.front())) {
    auto imported = import_target(*binding);
    imported.insert(imported.end(), nt.path.begin() + 1, nt.path.end());
    return named_by(imported);
  }
  return nullptr;
}

/// Whether two resolved types are compatible for structural satisfaction:
/// equal by interned id, or one is `k_unknown`/`k_error` so we don't cascade
/// a knowledge gap into a spurious mismatch.
auto checker::types_satisfy(type_id want, type_id got) const -> bool {
  if (want == k_unknown_type || got == k_unknown_type || want == k_error_type ||
      got == k_error_type) {
    return true;
  }
  return want == got;
}

/// Structural signature satisfaction: whether `mod` provides every member
/// `sig` requires, each `pub`. Collects *every* failure into `failures`
/// (concept-quality diagnostics list them all) and returns whether the set
/// is empty. Checks member existence, visibility, function arity, and — under
/// the abstract-type binding — deep parameter/return-type equality
/// (`spec/module-values-design.md` §3). Each abstract signature type
/// (`type conn`) binds to the module's concrete same-named type simply by
/// resolving the signature's types in the module's own resolve context, where
/// `conn` names the module's `pub type conn`.
auto checker::module_satisfies_signature(const module_members &mod,
                                         const ast::signature_decl &sig,
                                         std::vector<std::string> &failures)
    -> bool {
  // Resolve a signature type expression against the argument module, quietly
  // (the module and signature were already checked at their own sites, so no
  // fresh diagnostics belong here). Abstract types resolve to the module's
  // concrete same-named types by virtue of the module context.
  const auto resolve_in_module = [&](const ast::type_expr &t) -> type_id {
    return resolve_type(t, resolve_ctx{.module = &mod,
                                       .param_bindings = nullptr,
                                       .use_type_param_stack = false,
                                       .quiet = true});
  };
  for (const auto &item : sig.items) {
    if (item == nullptr || item->has_error) {
      continue;
    }
    switch (item->kind) {
    case ast::node_kind::associated_type_decl_node: {
      const auto &assoc =
          ast::cast<const ast::associated_type_decl_node>(*item);
      const auto it = mod.types.find(assoc.value.name);
      if (it == mod.types.end()) {
        failures.push_back(std::format("missing type `{}`", assoc.value.name));
      } else if (it->second.decl->visibility != ast::visibility::pub) {
        failures.push_back(std::format("type `{}` is provided but not `pub`",
                                       assoc.value.name));
      }
      break;
    }
    case ast::node_kind::func_decl: {
      const auto &fn = ast::cast<const ast::func_decl>(*item);
      const auto it = mod.functions.find(fn.name);
      if (it == mod.functions.end()) {
        failures.push_back(std::format("missing function `{}`", fn.name));
      } else if (it->second.decl->visibility != ast::visibility::pub) {
        failures.push_back(
            std::format("function `{}` is provided but not `pub`", fn.name));
      } else if (it->second.decl->params.size() != fn.params.size()) {
        failures.push_back(std::format(
            "function `{}` takes {} parameter(s), but the signature requires "
            "{}",
            fn.name, it->second.decl->params.size(), fn.params.size()));
      } else {
        // Same arity and `pub`: check each parameter and the return type
        // match under the abstract-type binding.
        const auto &have = *it->second.decl;
        for (size_t p = 0; p < fn.params.size(); ++p) {
          if (fn.params[p].type_annotation == nullptr ||
              have.params[p].type_annotation == nullptr) {
            continue;
          }
          const auto want = resolve_in_module(*fn.params[p].type_annotation);
          const auto got = resolve_in_module(*have.params[p].type_annotation);
          if (!types_satisfy(want, got)) {
            failures.push_back(std::format(
                "function `{}` parameter {} has type `{}`, but the signature "
                "requires `{}`",
                fn.name, p + 1, session_.types_.display(got),
                session_.types_.display(want)));
          }
        }
        if (fn.return_type != nullptr && have.return_type != nullptr) {
          const auto want = resolve_in_module(*fn.return_type);
          const auto got = resolve_in_module(*have.return_type);
          if (!types_satisfy(want, got)) {
            failures.push_back(std::format(
                "function `{}` returns `{}`, but the signature requires `{}`",
                fn.name, session_.types_.display(got),
                session_.types_.display(want)));
          }
        }
      }
      break;
    }
    case ast::node_kind::static_decl: {
      const auto &stat = ast::cast<const ast::static_decl>(*item);
      const auto it = mod.statics.find(stat.name);
      if (it == mod.statics.end()) {
        failures.push_back(
            std::format("missing constant `static {}`", stat.name));
      } else if (it->second.decl->visibility != ast::visibility::pub) {
        failures.push_back(
            std::format("constant `{}` is provided but not `pub`", stat.name));
      } else if (stat.type_annotation != nullptr &&
                 it->second.decl->type_annotation != nullptr) {
        const auto want = resolve_in_module(*stat.type_annotation);
        const auto got = resolve_in_module(*it->second.decl->type_annotation);
        if (!types_satisfy(want, got)) {
          failures.push_back(std::format(
              "constant `{}` has type `{}`, but the signature requires `{}`",
              stat.name, session_.types_.display(got),
              session_.types_.display(want)));
        }
      }
      break;
    }
    default:
      break;
    }
  }
  return failures.empty();
}

/// Whether a parameter of a parameterized module takes a module: whether its
/// bound names a signature. `DB: backend` reads like a value parameter
/// (`n: usize`), so the parser cannot tell the two apart.
auto checker::is_module_param(const ast::type_param &param) const -> bool {
  return param.bound_or_type != nullptr &&
         resolve_bound_signature(*param.bound_or_type) != nullptr;
}

/// Reports each parameter of a parameterized module that is not a module.
auto checker::check_module_params(const ast::sub_module_decl &decl) -> void {
  for (const auto &param : decl.type_params) {
    if (is_module_param(param)) {
      continue;
    }
    error_with_help(
        param.span,
        std::format("the parameter `{}` of the module `{}` is not a module",
                    param.name, decl.name),
        param.bound_or_type == nullptr ? "has no signature"
                                       : "this is not a signature",
        std::format("A parameterized module takes modules only. Give `{0}` a "
                    "`signature` that lists what the module needs, like "
                    "`{0}: backend`. For a type or a value parameter, put the "
                    "brackets on the functions and types that use it.",
                    param.name));
  }
}

/// Validates a functor instantiation `use m[args]`: resolves the functor,
/// checks argument arity, and — for each module parameter bounded by a
/// signature — checks its argument module `satisfies` the bound with
/// concept-quality diagnostics. Materializing the instantiated module (so
/// its members become usable through the alias) is the next phase; until
/// then a satisfied instantiation reports that its elaboration is pending.
auto checker::check_functor_instantiation(const ast::use_decl &decl) -> void {
  auto &reported = functor_.reported_aliases_[file_.file_id_];
  reported.insert(instance_alias(decl, decl.path.back()));
  const auto functor = resolve_functor(decl.path);
  if (!functor.has_value()) {
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("no parameterized module named `{}` is in scope",
                               join_strings(decl.path, ".")),
                   file_.file_id_);
    diag.with_label(decl.span, "instantiated here");
    diag.with_help(
        "`use path[args]` instantiates a parameterized module (a `module "
        "name[...]:` declaration). Check the name and that the module is "
        "imported.");
    emit_diag(diag);
    mark_file_error();
    return;
  }

  const auto &fdecl = *functor->ref->decl;
  if (decl.instantiation_args.size() != fdecl.type_params.size()) {
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("parameterized module `{}` takes {} argument(s), but {} "
                    "were supplied",
                    fdecl.name, fdecl.type_params.size(),
                    decl.instantiation_args.size()),
        file_.file_id_);
    diag.with_label(decl.span, "in this instantiation");
    emit_diag(diag);
    mark_file_error();
    return;
  }

  // The module's declaration was reported (`check_module_params`).
  if (std::ranges::any_of(fdecl.type_params, [&](const auto &param) -> bool {
        return !is_module_param(param);
      })) {
    return;
  }

  // Resolve each module parameter's argument and check satisfaction. Each
  // binding maps the parameter name to the argument module, which becomes an
  // import alias inside the instantiated body.
  std::vector<functor_arg_binding> module_bindings;
  std::vector<std::string> arg_key_parts;
  bool all_ok = true;
  for (size_t i = 0; i < fdecl.type_params.size(); ++i) {
    const auto &param = fdecl.type_params[i];
    const auto &arg = decl.instantiation_args[i];
    const auto *sig = in_scope_of(functor->owner, functor->ref->file_id, [&] {
      return resolve_bound_signature(*param.bound_or_type);
    });
    const auto *arg_named =
        arg.value != nullptr ? ast::as<const ast::named_type>(arg.value.get())
                             : nullptr;
    const module_members *arg_mod =
        arg_named != nullptr ? resolve_arg_module(*arg_named) : nullptr;
    if (arg_mod == nullptr) {
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("argument for module parameter `{}` must be a module "
                      "satisfying signature `{}`",
                      param.name, sig->name),
          file_.file_id_);
      diag.with_label(arg.span, "not a module");
      emit_diag(diag);
      all_ok = false;
      arg_key_parts.emplace_back("?");
      continue;
    }
    std::vector<std::string> failures;
    if (!module_satisfies_signature(*arg_mod, *sig, failures)) {
      auto diag =
          diagnostic(diagnostic_level::error,
                     std::format("module `{}` does not satisfy signature `{}`",
                                 arg_mod->module_name, sig->name),
                     file_.file_id_);
      diag.with_label(arg.span, "used here");
      for (const auto &failure : failures) {
        diag.children.emplace_back(diagnostic_level::note, failure,
                                   file_.file_id_);
      }
      diag.with_help(std::format(
          "A module satisfies `{}` structurally: it must provide each "
          "required `type`, `def`, and `static` as a `pub` member. Add or "
          "expose the members listed above.",
          sig->name));
      emit_diag(diag);
      all_ok = false;
      arg_key_parts.emplace_back("?");
      continue;
    }
    module_bindings.push_back(
        {.param_name = param.name, .arg_module_name = arg_mod->module_name});
    arg_key_parts.push_back(arg_mod->module_name);
  }

  if (!all_ok) {
    mark_file_error();
    return;
  }

  // Canonical instantiation key: functor's fully-qualified name plus each
  // argument's canonical module name. Memoized session-wide so two imports
  // of `audited[postgres]` share one module identity (applicative functor).
  const auto instantiation_key = std::format(
      "{}[{}]", append_module_name(functor->owner->module_name, fdecl.name),
      join_strings(arg_key_parts, ","));

  const auto alias_name = instance_alias(decl, fdecl.name);

  auto synth_it = functor_.functor_instances_.find(instantiation_key);
  if (synth_it == functor_.functor_instances_.end()) {
    const auto synth_name = materialize_functor(
        fdecl, *functor, module_bindings, instantiation_key, decl.span);
    if (!synth_name.has_value()) {
      // A body construct beyond v1 materialization; a diagnostic was already
      // emitted by `materialize_functor`.
      mark_file_error();
      return;
    }
    synth_it =
        functor_.functor_instances_.emplace(instantiation_key, *synth_name)
            .first;
  }

  reported.erase(alias_name);
  // Bind the alias in the importing file to the instantiated module so
  // `db.query(...)` resolves to its members.
  index_.imports[file_.file_id_].push_back(import_binding{
      .local_name = alias_name,
      .path = split_module_name(synth_it->second),
      .leaf_name = {},
      .is_wildcard = false,
      .span = decl.span,
      .scope = file_.module_name_,
  });
  cache_.imports_in_scope_.clear();
  cache_.used_modules_.clear();
}

/// Turns an instantiation key into a dotted-path-free module name usable as
/// a `program_index` key and in `import_binding::path` (which is split/
/// joined on `.`). Non-identifier characters become `_`.
auto checker::sanitize_module_name(std::string_view key) -> std::string {
  std::string out;
  out.reserve(key.size());
  for (const char c : key) {
    out.push_back((std::isalnum(static_cast<unsigned char>(c)) != 0) ? c : '_');
  }
  return out;
}

/// The bare target-type name of an `impl`/`extend` block's `for` type
/// (`impl show for handle` → `handle`), used both as the coherence/method-
/// table key and as the `functor_instance::impl_target` HIR lowering name.
auto checker::impl_target_name(const ast::type_expr *for_type) -> std::string {
  if (const auto *named = ast::as<const ast::named_type>(for_type);
      named != nullptr && !named->path.empty()) {
    return named->path.back();
  }
  return {};
}

/// Materializes a functor instantiation: clones each supported member of the
/// body (giving the instance distinct node identity for per-instantiation
/// type checking) and registers them under a fresh synthetic module so its
/// `impl`/`extend` members join the method table and coherence check. Body
/// *checking* is deferred (a `pending_functor_body` is recorded) until after
/// `build_method_table`/`validate_impl_coherence`. Returns the synthetic
/// module name, or `nullopt` if the body uses a construct materialization
/// does not support (a diagnostic is emitted). See
/// `spec/module-values-design.md` §4.
auto checker::materialize_functor(
    const ast::sub_module_decl &fdecl, const resolved_functor &functor,
    const std::vector<functor_arg_binding> &module_bindings,
    const std::string &instantiation_key, source_span use_span)
    -> std::optional<std::string> {
  // Two instantiations can be spelled alike once sanitized (`m[a.b]` and
  // `m[a_b]`), and each is a module of its own.
  auto synth_name = sanitize_module_name(instantiation_key);
  for (auto copy = 2; index_.modules.contains(synth_name); ++copy) {
    synth_name =
        std::format("{}_{}", sanitize_module_name(instantiation_key), copy);
  }

  // Clone each member of the functor body. Materialization covers `def`,
  // `type`, `static` (binding), `impl`, `extend`, and `trait` members;
  // anything else (a non-binding `static` form, an inline submodule) falls
  // back with a clear diagnostic rather than a partial module. A clone gives
  // each instantiation distinct node identity so `session_.node_types_` and
  // diagnostics stay per-instantiation, while projections through a module
  // parameter (`DB.conn`, `DB.query(...)`) resolve via the import aliases
  // bound at check time.
  const auto reject_member = [&](source_span span,
                                 std::string_view what) -> void {
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("instantiating `{}` is not supported yet: {}",
                               fdecl.name, what),
                   file_.file_id_);
    diag.with_label(use_span, "in this instantiation");
    diag.with_label(span, "unsupported functor-body member");
    diag.with_help(
        "materialization of a parameterized module supports `def`, `type`, "
        "`static` (binding), `impl`, `extend`, and `trait` members.");
    emit_diag(diag);
  };

  std::vector<const ast::use_decl *> uses;
  std::vector<const ast::func_decl *> cloned_funcs;
  std::vector<const ast::type_decl *> cloned_types;
  std::vector<const ast::static_decl *> cloned_statics;
  std::vector<const ast::impl_decl *> cloned_impls;
  std::vector<const ast::extend_decl *> cloned_extends;
  std::vector<const ast::trait_decl *> cloned_traits;
  for (const auto &item : fdecl.items) {
    if (item == nullptr || item->has_error) {
      continue;
    }
    switch (item->kind) {
    case ast::node_kind::use_decl: {
      const auto &use = ast::cast<const ast::use_decl>(*item);
      if (!use.instantiation_args.empty()) {
        reject_member(use.span,
                      "its body instantiates another parameterized module");
        return std::nullopt;
      }
      uses.push_back(&use);
      break;
    }
    case ast::node_kind::module_decl:
      continue;
    case ast::node_kind::func_decl: {
      const auto &fn = ast::cast<const ast::func_decl>(*item);
      auto cloned = ast::clone_func_decl(fn);
      if (!cloned.has_value()) {
        reject_member(fn.span, cloned.error().message);
        return std::nullopt;
      }
      auto *raw = cloned->get();
      functor_.synthetic_nodes_.push_back(
          ast::ptr<ast::node>(std::move(*cloned)));
      cloned_funcs.push_back(raw);
      break;
    }
    case ast::node_kind::type_decl: {
      const auto &td = ast::cast<const ast::type_decl>(*item);
      auto cloned = ast::clone_type_decl(td);
      if (!cloned.has_value()) {
        reject_member(td.span, cloned.error().message);
        return std::nullopt;
      }
      auto *raw = cloned->get();
      functor_.synthetic_nodes_.push_back(
          ast::ptr<ast::node>(std::move(*cloned)));
      cloned_types.push_back(raw);
      break;
    }
    case ast::node_kind::static_decl: {
      const auto &sd = ast::cast<const ast::static_decl>(*item);
      if (sd.decl_kind != ast::static_decl_kind::binding) {
        reject_member(sd.span, "its body contains a non-binding `static` form");
        return std::nullopt;
      }
      auto cloned = ast::clone_static_decl(sd);
      if (!cloned.has_value()) {
        reject_member(sd.span, cloned.error().message);
        return std::nullopt;
      }
      auto *raw = cloned->get();
      functor_.synthetic_nodes_.push_back(
          ast::ptr<ast::node>(std::move(*cloned)));
      cloned_statics.push_back(raw);
      break;
    }
    case ast::node_kind::impl_decl: {
      const auto &id = ast::cast<const ast::impl_decl>(*item);
      auto cloned = ast::clone_impl_decl(id);
      if (!cloned.has_value()) {
        reject_member(id.span, cloned.error().message);
        return std::nullopt;
      }
      auto *raw = cloned->get();
      functor_.synthetic_nodes_.push_back(
          ast::ptr<ast::node>(std::move(*cloned)));
      cloned_impls.push_back(raw);
      break;
    }
    case ast::node_kind::extend_decl: {
      const auto &ed = ast::cast<const ast::extend_decl>(*item);
      auto cloned = ast::clone_extend_decl(ed);
      if (!cloned.has_value()) {
        reject_member(ed.span, cloned.error().message);
        return std::nullopt;
      }
      auto *raw = cloned->get();
      functor_.synthetic_nodes_.push_back(
          ast::ptr<ast::node>(std::move(*cloned)));
      cloned_extends.push_back(raw);
      break;
    }
    case ast::node_kind::trait_decl: {
      const auto &tr = ast::cast<const ast::trait_decl>(*item);
      auto cloned = ast::clone_trait_decl(tr);
      if (!cloned.has_value()) {
        reject_member(tr.span, cloned.error().message);
        return std::nullopt;
      }
      auto *raw = cloned->get();
      functor_.synthetic_nodes_.push_back(
          ast::ptr<ast::node>(std::move(*cloned)));
      cloned_traits.push_back(raw);
      break;
    }
    default:
      reject_member(item->span,
                    "its body contains a member that is not a `def`, "
                    "`type`, `static`, `impl`, `extend`, or `trait`");
      return std::nullopt;
    }
  }

  // Register the synthetic module and its members in the program index.
  // Types, traits, and statics are registered before functions so a
  // function's return type (`-> row`), a static reference, or a trait bound
  // resolves against them.
  auto &synth = index_.modules[synth_name];
  synth.module_name = synth_name;
  // The members keep their lexical scope: a name declared beside the functor
  // (a sibling `trait`, `type`, ...) resolves, and each module parameter is
  // its argument module, so `DB.conn` and `DB.query(...)` do, wherever a
  // member or its signature is read from.
  const auto file = functor.ref->file_id;
  synth.functor_owner = functor.owner->module_name;
  synth.functor_path = append_module_name(synth.functor_owner, fdecl.name);
  const auto import = [&](import_binding binding) -> void {
    binding.span = source_span::dummy();
    synth.functor_imports.append_range(
        index_.settle_import(std::move(binding), file));
  };
  import({.local_name = {},
          .path = split_module_name(synth.functor_owner),
          .leaf_name = {},
          .is_wildcard = true,
          .span = {},
          .scope = synth.functor_path});
  for (const auto &binding : module_bindings) {
    import({.local_name = binding.param_name,
            .path = split_module_name(binding.arg_module_name),
            .leaf_name = {},
            .is_wildcard = false,
            .span = {},
            .scope = synth.functor_path});
  }
  for (const auto *use : uses) {
    for (auto &binding : bindings_of_use(*use, synth.functor_path)) {
      // `use DB.{conn}` starts at a module parameter: the argument module.
      const auto param =
          std::ranges::find(module_bindings, binding.path.front(),
                            &functor_arg_binding::param_name);
      if (param != module_bindings.end()) {
        auto path = split_module_name(param->arg_module_name);
        path.insert(path.end(), binding.path.begin() + 1, binding.path.end());
        binding.path = std::move(path);
        const auto record =
            use_decl_record{.decl = use,
                            .importer_module_name = synth.functor_path,
                            .location = {.file_id = file, .span = use->span},
                            .file_id = file};
        if (session_contains_module(*session_.session_index_,
                                    param->arg_module_name) &&
            !validate_import(binding, record, graph(), diag_,
                             file_has_errors_)) {
          continue;
        }
      }
      if (use->visibility == ast::visibility::pub) {
        synth.reexports.push_back(binding);
      }
      import(std::move(binding));
    }
  }
  for (const auto *tr : cloned_traits) {
    synth.traits.insert_or_assign(
        tr->name, trait_decl_ref{.decl = tr, .file_id = functor.ref->file_id});
  }
  for (const auto *td : cloned_types) {
    synth.types.insert_or_assign(
        td->name, type_decl_ref{.decl = td, .file_id = functor.ref->file_id});
    if (td->definition != nullptr &&
        td->definition->kind == ast::node_kind::sum_type_def) {
      const auto &sum = ast::cast<const ast::sum_type_def>(*td->definition);
      for (const auto &variant : sum.body.variants) {
        if (!variant.name.empty()) {
          synth.variants.insert_or_assign(
              variant.name, variant_ref{.sum_decl = td, .variant = &variant});
        }
      }
    }
  }
  for (const auto *sd : cloned_statics) {
    synth.statics.insert_or_assign(
        sd->name, static_decl_ref{.decl = sd, .file_id = functor.ref->file_id});
  }
  for (const auto *fn : cloned_funcs) {
    synth.functions.insert_or_assign(
        fn->name, func_decl_ref{.decl = fn, .file_id = functor.ref->file_id});
    // Record the clone for HIR lowering: `hir::lower_functor_modules` builds
    // a standalone `hir_module` named `synth_name` from every clone tagged
    // with it, so a `db.f(...)` call site's cross-module dispatch finds it.
    // Only `def`s lower to runtime code; `type` members are compile-time and
    // a `static` is read as its value at each reference (`static_values`).
    functor_.functor_instance_decls_.push_back(
        functor_instance{.decl = fn, .owner_module = synth_name});
  }
  // Register `impl`/`extend` blocks so `build_method_table` and
  // `validate_impl_coherence` (which run right after this pass) see them, and
  // record each method as an `impl_target::method` HIR instance so it lowers
  // to runtime code within the synthetic module.
  for (const auto *id : cloned_impls) {
    synth.impls.push_back(impl_ref{.decl = id,
                                   .module_name = synth_name,
                                   .file_id = functor.ref->file_id});
    const auto target = impl_target_name(id->for_type.get());
    for (const auto &member : id->items) {
      if (member != nullptr && member->kind == ast::node_kind::func_decl) {
        functor_.functor_instance_decls_.push_back(
            functor_instance{.decl = &ast::cast<const ast::func_decl>(*member),
                             .owner_module = synth_name,
                             .impl_target = target,
                             .block_type_params = id->type_params.empty()
                                                      ? nullptr
                                                      : &id->type_params});
      }
    }
  }
  for (const auto *ed : cloned_extends) {
    synth.extends.push_back(extend_ref{.decl = ed,
                                       .module_name = synth_name,
                                       .file_id = functor.ref->file_id});
    const auto target = impl_target_name(ed->for_type.get());
    for (const auto &member : ed->items) {
      if (member != nullptr && member->kind == ast::node_kind::func_decl) {
        functor_.functor_instance_decls_.push_back(
            functor_instance{.decl = &ast::cast<const ast::func_decl>(*member),
                             .owner_module = synth_name,
                             .impl_target = target,
                             .block_type_params = ed->type_params.empty()
                                                      ? nullptr
                                                      : &ed->type_params});
      }
    }
  }

  // Defer body checking until after the method table and coherence build:
  // a method call inside the body must resolve against a complete table.
  functor_.pending_functor_bodies_.push_back(
      pending_functor_body{.synth_name = synth_name,
                           .owner_module = functor.owner->module_name,
                           .functor_file = functor.ref->file_id,
                           .module_bindings = module_bindings,
                           .types = std::move(cloned_types),
                           .statics = std::move(cloned_statics),
                           .funcs = std::move(cloned_funcs),
                           .impls = std::move(cloned_impls),
                           .extends = std::move(cloned_extends),
                           .traits = std::move(cloned_traits)});
  return synth_name;
}

/// Checks every deferred functor-instantiation body (recorded by
/// `materialize_functor`), after the method table and coherence build, each
/// in its synthetic module, whose `functor_imports` name the arguments.
auto checker::check_pending_functor_bodies() -> void {
  const auto *saved_module = file_.module_;
  const auto saved_module_name = file_.module_name_;
  const auto saved_file_id = file_.file_id_;
  for (const auto &pending : functor_.pending_functor_bodies_) {
    const auto synth_it = index_.modules.find(pending.synth_name);
    if (synth_it == index_.modules.end()) {
      continue;
    }
    const auto *synth = &synth_it->second;
    file_.module_ = synth;
    file_.module_name_ = pending.synth_name;
    file_.file_id_ = pending.functor_file;
    for (const auto *tr : pending.traits) {
      check_trait_decl(*tr);
    }
    for (const auto *td : pending.types) {
      check_type_decl(*td);
    }
    for (const auto *sd : pending.statics) {
      check_static_decl(*sd);
    }
    for (const auto *fn : pending.funcs) {
      check_function(*fn, /*at_module_scope=*/true);
    }
    for (const auto *id : pending.impls) {
      check_impl_decl(*id);
    }
    for (const auto *ed : pending.extends) {
      check_extend_decl(*ed);
    }
  }
  file_.module_ = saved_module;
  file_.module_name_ = saved_module_name;
  file_.file_id_ = saved_file_id;
}

/// Checks one module/trait/impl-scope item, dispatching to the
/// appropriate check_* function for its declaration kind; a nested inline
/// submodule recurses with the module context switched to the submodule,
/// and anything else (a bare statement reached via unusual nesting) falls
/// through to `check_body_node`.
auto checker::check_item(const ast::node &item, bool at_module_scope) -> void {
  if (item.has_error) {
    return;
  }
  // Compile-time code already needed this item and checked it out of turn.
  if (items_checked_early_.contains(&item) && checking_item_early_ != &item) {
    return;
  }
  switch (item.kind) {
  case ast::node_kind::func_decl:
    check_function(ast::cast<const ast::func_decl>(item), at_module_scope);
    return;
  case ast::node_kind::type_decl:
    check_type_decl(ast::cast<const ast::type_decl>(item));
    return;
  case ast::node_kind::trait_decl:
    check_trait_decl(ast::cast<const ast::trait_decl>(item));
    return;
  case ast::node_kind::impl_decl:
    check_impl_decl(ast::cast<const ast::impl_decl>(item));
    return;
  case ast::node_kind::extend_decl:
    check_extend_decl(ast::cast<const ast::extend_decl>(item));
    return;
  case ast::node_kind::concept_decl:
    check_concept_decl(ast::cast<const ast::concept_decl>(item));
    return;
  case ast::node_kind::signature_decl:
    check_signature_decl(ast::cast<const ast::signature_decl>(item));
    return;
  case ast::node_kind::static_decl:
    check_static_decl(ast::cast<const ast::static_decl>(item),
                      /*in_body=*/!at_module_scope);
    return;
  case ast::node_kind::sub_module_decl: {
    const auto &decl = ast::cast<const ast::sub_module_decl>(item);
    if (decl.is_functor()) {
      // A functor's body is not elaborated as written — it is type-checked
      // per instantiation, after substituting the module arguments (see
      // `spec/module-values-design.md` §4). Checking it here, with the
      // parameters unbound, would report spurious `DB.conn`-style errors.
      check_module_params(decl);
      return;
    }
    if (decl.items.empty()) {
      return;
    }
    const auto saved_module_name = file_.module_name_;
    const auto *saved_module = file_.module_;
    file_.module_name_ = append_module_name(file_.module_name_, decl.name);
    file_.module_ = index_.find_module(file_.module_name_);
    push_scope();
    for (const auto &child : decl.items) {
      if (child == nullptr || child->has_error) {
        continue;
      }
      if (const auto it = session_.item_splice_impls_.find(child.get());
          it != session_.item_splice_impls_.end()) {
        check_item(*it->second, /*at_module_scope=*/true);
        continue;
      }
      if (const auto *expr = ast::as<const ast::expr>(child.get());
          expr != nullptr || ast::as<const ast::stmt>(child.get()) != nullptr) {
        check_body_node(*child, k_unknown_type);
      } else {
        check_item(*child, /*at_module_scope=*/true);
      }
      if (const auto it = session_.derived_trait_impls_.find(child.get());
          it != session_.derived_trait_impls_.end()) {
        for (const auto *impl : it->second) {
          check_item(*impl, /*at_module_scope=*/true);
        }
      }
    }
    pop_scope();
    file_.module_name_ = saved_module_name;
    file_.module_ = saved_module;
    return;
  }
  case ast::node_kind::use_decl:
  // Functor instantiations (`use m[args]`) are materialized in a pre-pass
  // (`discover_functor_instantiations`) before the method-table/coherence
  // build, not here — see `run_impl`. An ordinary `use`, a `dep`, and a
  // `module` header all need no per-item checking.
  case ast::node_kind::dep_decl:
  case ast::node_kind::module_decl:
    return;
  default:
    check_body_node(item, k_unknown_type);
    return;
  }
}

// ==========================================================================
//  Impl coherence (session-wide)
// ==========================================================================

/// Session-wide coherence check: for every trait impl in every module,
/// compares its target and trait arguments with the impls of the same trait
/// already seen, and reports a duplicate-implementation error (with both
/// locations) when both can apply to one type. Inherent impls (no trait) are
/// skipped since they cannot conflict by construction.
auto checker::validate_impl_coherence() -> void {
  for (const auto &[module_name, members] : index_.modules) {
    for (const auto &impl : members.impls) {
      record_impl_coherence(impl);
    }
  }
}

auto checker::validate_extend_methods() -> void {
  struct method_record {
    type_id target;
    const ast::func_decl *decl;
    const extend_ref *block;
  };
  for (const auto &[module_name, members] : index_.modules) {
    auto methods = std::map<std::pair<std::string, std::string>,
                            std::vector<method_record>>{};
    for (const auto &ext : members.extends) {
      const auto missing_before = cache_.missing_constants_;
      const auto target = strip_refs(resolve_extend_target(ext));
      if (cache_.missing_constants_ != missing_before) {
        report_unbuilt(core::unbuilt::early_value_in_type, ext.file_id,
                       ext.decl->for_type->span);
        continue;
      }
      if (ext.decl->has_error || session_.types_.is_unknown(target)) {
        continue;
      }
      const auto type_key = type_key_of(session_.types_.entry(target));
      for (const auto &item : ext.decl->items) {
        const auto *method = ast::as<const ast::func_decl>(item.get());
        if (method == nullptr || method->has_error) {
          continue;
        }
        auto &seen = methods[{type_key, method->name}];
        const auto previous =
            std::ranges::find_if(seen, [&](const method_record &one) -> bool {
              return one.block != &ext &&
                     impl_headers_overlap({one.target}, {target});
            });
        if (previous != seen.end()) {
          const auto type = session_.types_.display(target);
          auto repeated =
              diagnostic(diagnostic_level::error,
                         std::format("`{}` has two functions named `{}`", type,
                                     method->name),
                         ext.file_id);
          repeated.with_label(method->span, "repeats the name");
          repeated.children.push_back(
              diagnostic(
                  diagnostic_level::note,
                  std::format("`{}` is first declared here", method->name),
                  previous->block->file_id)
                  .with_label(previous->decl->span,
                              "in another `extend` block"));
          repeated.with_help("A call says only the name, so it could not tell "
                             "the two apart. Rename or remove one of them.");
          emit_diag(repeated);
          if (static_cast<size_t>(ext.file_id) < file_has_errors_.size()) {
            file_has_errors_[ext.file_id] = true;
          }
        }
        seen.push_back({.target = target, .decl = method, .block = &ext});
      }
    }
  }
}

auto checker::display_impl(const impl_record &record) -> std::string {
  return std::format(
      "impl {} for {}",
      display_fact(type_fact{.trait = record.trait, .args = record.args}),
      session_.types_.display(record.target));
}

auto checker::report_orphan_impl(const impl_record &record,
                                 const impl_record *clash) -> bool {
  const auto here = in_standard_library(record.ref.module_name);
  const auto *home = trait_home(*record.trait).first;
  if (home == nullptr || in_standard_library(home->module_name) == here) {
    return false;
  }
  // A type without a declaration (`int32`, a tuple, `option`) is the
  // library's, and a type parameter is nobody's.
  const auto every_type = is_blanket_target(record.target);
  const auto &target = session_.types_.entry(record.target);
  const auto of_library =
      target.decl == nullptr || in_standard_library(target.module_name);
  if (!every_type && of_library == here) {
    return false;
  }
  const auto &impl = *record.ref.decl;
  const auto trait =
      display_fact(type_fact{.trait = record.trait, .args = record.args});
  const auto type = session_.types_.display(record.target);
  auto diag = diagnostic(
      diagnostic_level::error,
      every_type
          ? std::format("`{}` cannot be implemented for every type here", trait)
          : std::format("`{}` cannot be implemented for `{}` here", trait,
                        type),
      record.ref.file_id);
  diag.with_label(impl.trait_type->span, "a trait of the standard library");
  if (every_type) {
    diag.with_note(
        "An impl belongs with its trait or its type. A type parameter is "
        "nobody's type, so an impl for every type belongs with the trait: "
        "elsewhere it would conflict with the impls other code has.");
    diag.with_help(std::format(
        "Declare a trait of your own and implement that for every type, or "
        "implement `{}` for your own types one by one.",
        trait));
  } else {
    if (impl.for_type != nullptr) {
      diag.with_label(impl.for_type->span,
                      target.decl == nullptr
                          ? "a type of the language"
                          : "a type of the standard library");
    }
    if (clash != nullptr) {
      diag.children.push_back(
          diagnostic(diagnostic_level::note,
                     std::format("`{}` is implemented for `{}` already", trait,
                                 session_.types_.display(clash->target)),
                     clash->ref.file_id)
              .with_label(clash->ref.decl->span, "this one serves the type"));
    }
    diag.with_note(
        "An impl belongs with its trait or its type, so that no two packages "
        "can give one type the same trait. The program declares neither of "
        "these.");
    diag.with_help(std::format(
        "Wrap the type in one of your own and implement `{0}` for that, as in "
        "`type my_type = {{ inner: {1} }}` and `impl {0} for my_type:`. To "
        "add only methods, write `extend {1}:` or declare a trait of your "
        "own.",
        trait, type));
  }
  emit_diag(diag);
  if (static_cast<size_t>(record.ref.file_id) < file_has_errors_.size()) {
    file_has_errors_[record.ref.file_id] = true;
  }
  return true;
}

/// Records one `impl` for `validate_impl_coherence`, reporting it if it
/// conflicts with one already recorded.
auto checker::record_impl_coherence(const impl_ref &impl) -> void {
  const auto *members = index_.find_module(impl.module_name);
  auto *record = members != nullptr && !impl.decl->has_error
                     ? add_impl_record(*members, impl)
                     : nullptr;
  const auto readable = record != nullptr && read_impl_header(*record);
  if (record != nullptr && record->needs_early_value) {
    report_unbuilt(core::unbuilt::early_value_in_type, impl.file_id,
                   impl.decl->for_type != nullptr
                       ? impl.decl->trait_type->span.merge(
                             impl.decl->for_type->span)
                       : impl.decl->trait_type->span);
    return;
  }
  if (!readable ||
      (session_.types_.is_unknown(record->target) &&
       !is_blanket_target(record->target))) {
    return; // an inherent impl, or one whose header is reported elsewhere
  }
  const auto target = record->target;
  const auto &trait_name = record->trait->name;
  const auto header_of = [](const impl_record &one) -> std::vector<type_id> {
    auto header = std::vector<type_id>{one.target};
    header.insert(header.end(), one.args.begin(), one.args.end());
    return header;
  };
  // `index[usize]` and `index[range[usize]]` on one type are two
  // capabilities, not two impls of one, so the arguments count as much as
  // the target. Every impl is compared with every other: a blanket `impl[T]
  // get_it[T] for boxed[T]` answers `boxed[int32].get()` as much as an
  // `impl get_it[int32] for boxed[int32]` does.
  auto &recorded = coherent_impls_[record->trait];
  const auto found =
      std::ranges::find_if(recorded, [&](const impl_record *seen) -> bool {
        // The key only saves work: two declared types are never one.
        const auto &one = session_.types_.entry(seen->target);
        const auto &other = session_.types_.entry(target);
        return (is_blanket_target(seen->target) || is_blanket_target(target) ||
                type_key_of(one) == type_key_of(other)) &&
               impl_headers_overlap(header_of(*seen), header_of(*record));
      });
  const auto *clash = found == recorded.end() ? nullptr : *found;
  if (report_orphan_impl(*record, clash)) {
    return;
  }
  recorded.push_back(record);
  if (clash == nullptr) {
    return;
  }
  auto duplicate =
      diagnostic(diagnostic_level::error,
                 std::format("duplicate implementation of trait `{}` for `{}`",
                             trait_name, session_.types_.display(target)),
                 impl.file_id);
  duplicate.with_label(impl.decl->span, "conflicting implementation");
  duplicate.children.push_back(
      diagnostic(diagnostic_level::note,
                 std::format("`{}` was first implemented for `{}` here",
                             trait_name,
                             session_.types_.display(clash->target)),
                 clash->ref.file_id)
          .with_label(clash->ref.decl->span, "previous implementation"));
  if (is_blanket_target(target) || is_blanket_target(clash->target)) {
    const auto both = is_blanket_target(target) &&
                      is_blanket_target(clash->target);
    const auto bounded = [](const impl_record &one) -> bool {
      return !one.ref.decl->where_constraints.empty() ||
             std::ranges::any_of(one.ref.decl->type_params,
                                 [](const ast::type_param &param) -> bool {
                                   return !param.is_value_param &&
                                          param.bound_or_type != nullptr;
                                 });
    };
    const auto &blanket = is_blanket_target(target) ? *record : *clash;
    const auto &other = &blanket == record ? *clash : *record;
    duplicate.with_note(
        both ? std::format("`{}` and `{}` are both for every type",
                           display_impl(*record), display_impl(*clash))
             : std::format("`{}` covers `{}` too", display_impl(blanket),
                           session_.types_.display(other.target)));
    if (bounded(blanket) || (both && bounded(other))) {
      duplicate.with_note(
          "A bound does not keep the two apart: a type that does not meet it "
          "today can be given the trait later, in another module.");
    }
    duplicate.with_help(
        "A program contains at most one implementation of a trait for a "
        "type, and a specific one does not replace a general one. Remove one "
        "of these, or implement a trait of its own for the special case.");
  } else {
    duplicate.with_help(
        "A program contains at most one implementation of a trait for a "
        "type; remove or merge one of these.");
  }
  emit_diag(duplicate);
  if (static_cast<size_t>(impl.file_id) < file_has_errors_.size()) {
    file_has_errors_[impl.file_id] = true;
  }
}

} // namespace cinder::semantic::detail
