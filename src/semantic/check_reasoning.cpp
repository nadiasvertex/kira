#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

/// The id `param` is interned as, and so its key in a `param_subst`.
auto checker::param_id(const ast::type_param &param) -> type_id {
  return session_.types_.type_param(param.name, param.higher_kinded_arity,
                                    &param);
}

/// The polynomial variable standing for the value parameter interned as
/// `param` — keyed on the declaration, so a callee's `n` and its caller's
/// `n` are two unknowns (`poly_param_var`).
auto checker::value_var(type_id param) -> std::string {
  return poly_param_var(session_.types_.entry(param).name, param);
}

/// `id` as a value slot: a bare value parameter becomes the polynomial
/// over its variable, the one representation a value slot has. Anything
/// else comes back unchanged. The unlabelled-slot convention applies — no
/// declaration says what the value's type is, so it is `usize`.
auto checker::as_value_slot(type_id id) -> type_id {
  const auto &entry = session_.types_.entry(id);
  if (entry.kind != type_kind::type_param_kind || !entry.is_value_param) {
    return id;
  }
  return session_.types_.symbolic_value(session_.types_.usize_type(),
                                        poly_variable(value_var(id)));
}

/// The solver variable a bare name in a predicate or condition stands for:
/// an in-scope value parameter is its declaration's variable, anything else
/// (a local, a parameter) keys on its spelling.
auto checker::ident_var(const std::string &name) -> std::string {
  if (const auto param = lookup_type_param(name);
      param.has_value() &&
      session_.types_.entry(*param).kind == type_kind::type_param_kind) {
    return value_var(*param);
  }
  return name;
}

/// A solution read back as a scope: each parameter's spelling to its
/// answer, for resolving a body written in those spellings.
auto checker::bindings_by_name(const param_subst &bindings) -> type_scope {
  auto scope = type_scope{};
  for (const auto &[param, solved] : bindings) {
    scope.insert_or_assign(session_.types_.entry(param).name, solved);
  }
  return scope;
}

/// Predicate translation lives in `predicate_translator`; the checker only
/// supplies how a bare name resolves to a solver variable.
auto checker::translator() -> predicate_translator {
  return predicate_translator{
      [this](const std::string &name) { return ident_var(name); }};
}

auto checker::atom_key(const ast::expr &expr, const predicate_subst &subst)
    -> std::optional<std::string> {
  return translator().atom_key(expr, subst);
}

auto checker::solver_poly(const ast::expr &expr, const predicate_subst &subst)
    -> std::optional<linear_poly> {
  return translator().solver_poly(expr, subst);
}

auto checker::describe(const ast::expr &expr, const predicate_subst &subst)
    -> std::string {
  return translator().describe(expr, subst);
}

auto checker::goal_from(const ast::expr &expr, const predicate_subst &subst,
                        bool negated) -> goal_form {
  return translator().goal_from(expr, subst, negated);
}

auto checker::facts_from(const ast::expr &expr, const predicate_subst &subst,
                         bool negated) -> fact_set {
  return translator().facts_from(expr, subst, negated);
}

/// The narrowing engine over this function's facts.
auto checker::fact_engine() -> narrowing_engine {
  return narrowing_engine{session_.types_, translator(), function_.facts_};
}

auto checker::known_facts_note(const goal_form &goal)
    -> std::optional<std::string> {
  return fact_engine().known_facts_note(goal);
}

auto checker::goal_label(const goal_form &goal, std::string_view fallback)
    -> std::string {
  return narrowing_engine::goal_label(goal, fallback);
}

/// Reports a narrowing the facts cannot discharge. Proved: silent.
/// Refuted: an error, because the code is wrong on every path that reaches
/// it. Unproven: the graceful path — a diagnostic naming the goal, the
/// facts, and both routes out.
auto checker::check_narrowing(type_id expected, type_id found,
                              const ast::expr *value, source_span span,
                              std::string_view context,
                              const value_bindings *solved) -> void {
  const auto failure = fact_engine().check(expected, found, value, solved);
  if (!failure.has_value()) {
    return;
  }
  const auto refuted = failure->outcome == proof_result::refuted;
  const auto &refined_name = failure->refined_name;
  const auto message =
      refuted
          ? std::format("`{}` is never true here, so this value can never "
                        "be a `{}`",
                        failure->goal_text, refined_name)
          : std::format("cannot prove `{}` {}", failure->goal_text, context);

  auto diag = diagnostic(diagnostic_level::error, message, file_.file_id_);
  diag.with_label(span, std::format("expected `{}`, found `{}`", refined_name,
                                    session_.types_.display(found)));
  if (failure->known_note.has_value()) {
    diag.children.emplace_back(diagnostic_level::note, *failure->known_note,
                               file_.file_id_);
  }
  if (refuted) {
    diag.with_help(std::format(
        "This isn't a gap in the compiler's reasoning — the facts in scope "
        "rule the predicate out. Either the value or the `{}` bound is "
        "wrong.",
        refined_name));
  } else {
    diag.with_help(std::format(
        "Either constrain the value upstream — take it as a `{}` in the "
        "first place, or add a `pre` that says so — or prove it here:\n"
        "    if let @some(proof) = {}.try_from(<value>):\n"
        "        ...\n"
        "which turns the `{}` into a `{}` by checking the predicate at "
        "runtime.",
        refined_name, refined_name, failure->base_name, refined_name));
  }
  emit_diag(diag);
  mark_error();
}

auto checker::assume_binding(std::string_view name, type_id type) -> void {
  fact_engine().assume_binding(name, type);
}

auto checker::assume_condition(const ast::expr *condition, bool negated)
    -> void {
  fact_engine().assume_condition(condition, negated);
}

auto checker::invalidate_facts(std::string_view name) -> void {
  fact_engine().invalidate(name);
}

/// Builds the facts that hold on entry to a function body: value-parameter
/// domains, then each parameter's type, then the preconditions. A `pre` is
/// an *obligation* at every call site and a *fact* inside the callee — that
/// duality is the whole of contract reasoning, and this is the half of it
/// that assumes. A `pre` that follows from what is already known needs no
/// run-time check (`core::emit_source::elided_contracts`).
auto checker::collect_function_facts(const ast::func_decl &decl) -> void {
  auto engine = fact_engine();
  for (const auto &param : decl.type_params) {
    if (!param.is_value_param || param.name.empty()) {
      continue;
    }
    const auto declared =
        param.bound_or_type != nullptr
            ? resolve_type(*param.bound_or_type, current_resolve_ctx())
            : session_.types_.usize_type();
    const auto &entry = session_.types_.entry(declared);
    const auto unsigned_domain =
        entry.kind == type_kind::builtin_kind &&
        (entry.name.starts_with("uint") || entry.name == "usize" ||
         entry.name == "byte");
    if (unsigned_domain) {
      engine.assume_non_negative(value_var(param_id(param)),
                                 std::format("{} >= 0", param.name));
    }
  }

  for (const auto &param : decl.params) {
    if (param.pattern == nullptr ||
        param.pattern->kind != ast::node_kind::binding_pattern) {
      continue;
    }
    const auto &binding = ast::cast<const ast::binding_pattern>(*param.pattern);
    if (const auto *found = lookup_value(binding.name)) {
      engine.assume_binding(binding.name, found->type);
    }
  }

  for (const auto &contract : decl.contracts) {
    if (!contract.is_pre || contract.condition == nullptr ||
        contract.condition->has_error) {
      continue;
    }
    if (engine.assume_precondition(*contract.condition)) {
      session_.elided_contracts_.insert(&contract);
    }
  }
}

/// Solves a callee's value parameters against a concrete argument type:
/// matching `array[T, n]` against `array[int32, 4]` binds `n := 4`;
/// matching `vec[T, n + 1]` against a caller's `vec[int32, m + 1]` binds
/// `n := m`. What `out` already holds is substituted rather than solved
/// again, and a new answer never displaces an old one: a conflicting second
/// answer means the call is already ill-typed (`compatible` says so), and
/// guessing between them would only add a confusing second diagnostic.
///
/// This is what makes a dependent signature usable from outside itself. The
/// callee's `index[n]` means nothing at a call site until `n` is known, and
/// this is where it becomes known — from the *other* argument, which is
/// exactly how `safe_get(v, i)` ties the index to the array.
auto checker::match_value_params(type_id param, type_id argument,
                                 value_bindings &out) -> void {
  for (auto &[var, value] :
       infer::match_pattern(session_.types_, param, argument, out).values) {
    out.try_emplace(var, std::move(value));
  }
}

/// Builds the candidate name list for "did you mean" suggestions on an
/// undefined type: common builtins plus every type/trait/concept in the
/// current module and every in-scope generic parameter.
auto checker::type_name_candidates() -> std::vector<std::string> {
  auto candidates = std::vector<std::string>{
      "bool", "int32", "int64",  "float64", "str",   "char",
      "unit", "list",  "option", "result",  "usize", "byte",
  };
  if (file_.module_ != nullptr) {
    for (const auto &[name, decl] : file_.module_->types) {
      candidates.push_back(name);
    }
    for (const auto &[name, decl] : file_.module_->traits) {
      candidates.push_back(name);
    }
    for (const auto &[name, decl] : file_.module_->concepts) {
      candidates.push_back(name);
    }
  }
  for (const auto &scope : function_.type_params_) {
    for (const auto &[name, id] : scope) {
      candidates.push_back(name);
    }
  }
  return candidates;
}

/// Emits "undefined type" once per distinct name per file (via
/// `function_.reported_undefined_`), with a suggestion or a declare/import
/// hint.
auto checker::emit_undefined_type(const ast::named_type &named,
                                  std::string_view name) -> void {
  if (!function_.reported_undefined_.insert(std::format("type:{}", name))
           .second) {
    return;
  }
  // `tname[some_local]()`: the name is in scope, as a value. Saying it is
  // "not found" would send the reader looking for a missing declaration.
  if (lookup_value(name) != nullptr) {
    auto diag = diagnostic(diagnostic_level::error,
                           std::format("`{}` is a value, not a type", name),
                           file_.file_id_);
    diag.with_label(named.span, "expected a type here");
    diag.with_help(std::format(
        "`{}` is a local binding. Write a type name in this position, such "
        "as `int32` or a declared `type`.",
        name));
    emit_diag(diag);
    mark_error();
    return;
  }
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("undefined type `{}`", name), file_.file_id_);
  diag.with_label(named.span, "not found in this scope");
  if (const auto suggestion = best_suggestion(name, type_name_candidates())) {
    diag.with_help(std::format("did you mean `{}`?", *suggestion));
  } else {
    diag.with_help(std::format(
        "Declare `type {}` in module `{}`, or import it with `use`.", name,
        file_.module_name_));
  }
  emit_diag(diag);
  mark_error();
}

/// Checks generic-argument arity against `decl.type_params` (when
/// arguments were written at all — omitting them entirely is allowed and
/// leaves parameters `unknown`), then builds the instantiated type.
auto checker::instantiate_user_type(const ast::type_decl &decl,
                                    std::string_view owner_module,
                                    const ast::named_type &named,
                                    const resolve_ctx &ctx) -> type_id {
  // Kind-directed: a bare generic user type filling a higher-kinded slot
  // names the constructor itself, exactly as a bare prelude generic does.
  if (named.type_args.empty() && ctx.expected_ctor_arity.has_value() &&
      !decl.type_params.empty()) {
    return check_ctor_against_expected(
        session_.types_.ctor_ref(decl.name, owner_module, &decl,
                                 decl.type_params.size()),
        decl.name, decl.type_params.size(), named.span, ctx);
  }
  if (missing_type_arguments(named, decl.type_params.size(), ctx)) {
    return k_error_type;
  }
  const auto args = resolve_type_args(named.type_args, ctx, &decl.type_params);

  if (!ctx.quiet && !named.type_args.empty() &&
      named.type_args.size() != decl.type_params.size()) {
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("type `{}` expects {} type argument{}, found {}",
                               decl.name, decl.type_params.size(),
                               decl.type_params.size() == 1 ? "" : "s",
                               named.type_args.size()),
                   file_.file_id_);
    diag.with_label(named.span, "wrong number of type arguments");
    emit_diag(diag);
    mark_error();
    return k_error_type;
  }
  if (!ctx.quiet && !check_type_bounds(decl, owner_module, args, [&](size_t i) {
        return i < named.type_args.size() ? named.type_args[i].span
                                          : named.span;
      })) {
    return k_error_type;
  }

  return make_user_type(decl, owner_module, args);
}

/// Checks the bounds `decl` puts on its parameters against the arguments
/// it is given, and reports the first that does not hold at `span_of` that
/// argument. A field typed `S.item` has no type at an `S` without the bound.
auto checker::check_type_bounds(
    const ast::type_decl &decl, std::string_view owner_module,
    const std::vector<type_id> &args,
    const std::function<source_span(size_t)> &span_of) -> bool {
  for (size_t i = 0; i < args.size() && i < decl.type_params.size(); ++i) {
    const auto &param = decl.type_params[i];
    const auto subject = settle(args[i]);
    if (param.bound_or_type == nullptr || !is_settled_type(subject)) {
      continue;
    }
    const auto missing = [&] -> std::vector<std::string> {
      const auto scope = declaring_scope_of(&decl, owner_module);
      if (param.is_value_param &&
          !names_trait_or_concept(*param.bound_or_type)) {
        return {};
      }
      auto bindings = bindings_for_decl(decl, args);
      return bound_holds(subject, *param.bound_or_type,
                         resolve_ctx{.module = file_.module_,
                                     .param_bindings = &bindings,
                                     .use_type_param_stack = false,
                                     .quiet = true});
    }();
    if (missing.empty()) {
      continue;
    }
    const auto shown = session_.types_.display(subject);
    error_with_help(
        span_of(i),
        std::format("`{}` needs `{}: {}`, and `{}` does not satisfy it",
                    decl.name, param.name, missing.front(), shown),
        std::format("`{}` is `{}` here", param.name, shown),
        is_rigid_param(subject)
            ? std::format("Bound `{0}` where it is declared: `{0}: {1}`.",
                          shown, missing.front())
            : std::format("Use a type that implements `{}`, or implement it "
                          "for `{}`.",
                          missing.front(), shown));
    return false;
  }
  return true;
}

/// The parameter substitution a declaration's own body is resolved under:
/// each declared parameter bound to the argument supplied for it (or left
/// `unknown` when the caller wrote no arguments at all, which is legal).
auto checker::bindings_for_decl(const ast::type_decl &decl,
                                const std::vector<type_id> &args)
    -> type_scope {
  auto bindings = type_scope{};
  for (size_t i = 0; i < decl.type_params.size(); ++i) {
    bindings.emplace(decl.type_params[i].name,
                     i < args.size() ? args[i] : k_unknown_type);
  }
  return bindings;
}

/// Mints the nominal type of a refinement *declaration*
/// (`type index[n: usize] = usize where self < n`). Declaration-nominal, so
/// `index[n]` is spelled `index[n]` in every diagnostic and stays distinct
/// from any other refinement of `usize` — while the predicate rides along
/// on the type entry for the solver, which sees straight through the name
/// (`spec/dependent-types-design.md` §3).
auto checker::make_refinement_type(const ast::type_decl &decl,
                                   std::string_view owner_module,
                                   std::vector<type_id> args) -> type_id {
  const auto &refinement =
      ast::cast<const ast::refinement_type>(*decl.definition);

  auto bindings = bindings_for_decl(decl, args);
  const auto *owner = index_.find_module(owner_module);
  const auto ctx =
      resolve_ctx{.module = owner != nullptr ? owner : file_.module_,
                  .param_bindings = &bindings,
                  .use_type_param_stack = false,
                  .quiet = true};
  const auto scope = declaring_scope_of(&decl, owner_module);
  const auto base = refinement.base != nullptr
                        ? resolve_type(*refinement.base, ctx)
                        : k_unknown_type;

  auto display_name = decl.name;
  if (!args.empty()) {
    display_name += '[';
    for (size_t i = 0; i < args.size(); ++i) {
      if (i != 0) {
        display_name += ", ";
      }
      display_name += session_.types_.display(args[i]);
    }
    display_name += ']';
  }

  const auto *predicate = ast::as<const ast::expr>(refinement.predicate.get());
  return session_.types_.refinement_of(
      &decl, display_name, owner_module, base, std::move(args),
      predicate != nullptr && !predicate->has_error ? predicate : nullptr);
}

/// Builds a user type id, expanding alias declarations to their target.
auto checker::make_user_type(const ast::type_decl &decl,
                             std::string_view owner_module,
                             std::vector<type_id> args) -> type_id {
  const auto is_struct_or_sum =
      decl.definition != nullptr &&
      (decl.definition->kind == ast::node_kind::struct_type_def ||
       decl.definition->kind == ast::node_kind::sum_type_def);
  if (is_struct_or_sum || decl.definition == nullptr) {
    return session_.types_.user_type(decl, owner_module, std::move(args));
  }

  // A refinement declaration is a type in its own right, not an alias for
  // its base — that is the whole of Phase 2.
  if (decl.definition->kind == ast::node_kind::refinement_type) {
    if (!cache_.aliases_in_progress_.insert(&decl).second) {
      cache_.endless_aliases_.insert(&decl);
      return k_unknown_type; // Reported by `report_endless_aliases`.
    }
    const auto result = make_refinement_type(decl, owner_module, args);
    cache_.aliases_in_progress_.erase(&decl);
    return result;
  }

  // Alias (`type meters = float64`) — expand to the target.
  if (!cache_.aliases_in_progress_.insert(&decl).second) {
    cache_.endless_aliases_.insert(&decl);
    return k_unknown_type; // Reported by `report_endless_aliases`.
  }
  auto param_bindings = bindings_for_decl(decl, args);
  const auto *owner = index_.find_module(owner_module);
  auto ctx = resolve_ctx{.module = owner != nullptr ? owner : file_.module_,
                         .param_bindings = &param_bindings,
                         .use_type_param_stack = false,
                         .quiet = true};
  const auto scope = declaring_scope_of(&decl, owner_module);
  auto resolved = k_unknown_type;
  switch (decl.definition->kind) {
  case ast::node_kind::named_type:
  case ast::node_kind::tuple_type:
  case ast::node_kind::slice_type:
  case ast::node_kind::array_type:
  case ast::node_kind::ref_type:
  case ast::node_kind::ptr_type:
  case ast::node_kind::fn_type:
  case ast::node_kind::quote_type:
  case ast::node_kind::union_type:
  case ast::node_kind::refinement_type:
  case ast::node_kind::bound_type:
    resolved =
        resolve_type(ast::cast<const ast::type_expr>(*decl.definition), ctx);
    break;
  default:
    break;
  }
  cache_.aliases_in_progress_.erase(&decl);
  return resolved;
}

/// `ctx` with any constructor expectation cleared, for resolving the
/// *arguments* of an application — an argument position is an ordinary
/// type position even when the application itself fills a higher-kinded
/// slot.
auto checker::argument_ctx(const resolve_ctx &ctx) -> resolve_ctx {
  auto inner = ctx;
  inner.expected_ctor_arity = std::nullopt;
  return inner;
}

/// Checks a resolved constructor (or constructor-kinded parameter) against
/// the arity the surrounding higher-kinded slot expects. Returns the
/// constructor's own id on a match; otherwise explains the kind mismatch —
/// what was required, what was found, and how to bridge the gap — and
/// returns `k_error_type`.
auto checker::check_ctor_against_expected(type_id head, std::string_view name,
                                          size_t arity, source_span span,
                                          const resolve_ctx &ctx) -> type_id {
  const auto expected = *ctx.expected_ctor_arity;
  if (arity == expected) {
    return head;
  }
  if (!ctx.quiet) {
    const auto placeholders = [](size_t n) -> std::string {
      auto out = std::string{"[_"};
      for (size_t i = 1; i < n; ++i) {
        out += ", _";
      }
      return out + "]";
    };
    error_with_help(
        span,
        std::format("`{}` takes {} type argument{}, but this position "
                    "requires a {}-argument type constructor (`{}`)",
                    name, arity, arity == 1 ? "" : "s", expected,
                    placeholders(expected)),
        "type constructor of the wrong kind",
        std::format("A higher-kinded parameter is satisfied only by a "
                    "constructor of exactly matching arity. Wrap `{}` in a "
                    "dedicated {}-parameter struct or sum type and use "
                    "that wrapper here instead.",
                    name, expected));
  }
  return ctx.quiet ? k_unknown_type : k_error_type;
}

/// Finishes resolving a name that resolved to an in-scope generic
/// parameter (possibly higher-kinded) or to a constructor substituted for
/// one (trait-default monomorphization binding `F := option`). This is
/// where every kind rule is enforced: a kind-`*` parameter takes no
/// arguments, a constructor parameter used bare is not a type, and an
/// application must supply exactly the declared arity. Applying a
/// *concrete* constructor re-enters the ordinary interning path, so
/// `F[A]` under `F := option` yields the same `type_id` ordinary
/// `option[A]` code gets — the id-equality invariant substitution must
/// preserve.
auto checker::apply_resolved_head(type_id head, const ast::named_type &named,
                                  const resolve_ctx &ctx) -> type_id {
  // Copied, not referenced: interning below can push new entries.
  const auto entry = session_.types_.entry(head);

  if (entry.kind == type_kind::ctor_ref_kind) {
    if (named.type_args.empty()) {
      if (ctx.expected_ctor_arity.has_value()) {
        return check_ctor_against_expected(head, entry.name, entry.ctor_arity,
                                           named.span, ctx);
      }
      if (!ctx.quiet) {
        error_with_help(
            named.span,
            std::format("`{}` is a type constructor, not a type", entry.name),
            "unapplied type constructor in type position",
            std::format("Apply it to {} type argument{} — e.g. "
                        "`{}[...]` — to name a concrete type.",
                        entry.ctor_arity, entry.ctor_arity == 1 ? "" : "s",
                        entry.name));
      }
      return ctx.quiet ? k_unknown_type : k_error_type;
    }
    if (named.type_args.size() != entry.ctor_arity) {
      if (!ctx.quiet) {
        error(named.span,
              std::format("type `{}` expects {} type argument{}, found {}",
                          entry.name, entry.ctor_arity,
                          entry.ctor_arity == 1 ? "" : "s",
                          named.type_args.size()),
              "wrong number of type arguments");
      }
      return ctx.quiet ? k_unknown_type : k_error_type;
    }
    if (entry.decl != nullptr) {
      return instantiate_user_type(*entry.decl, entry.module_name, named,
                                   argument_ctx(ctx));
    }
    return session_.types_.builtin_generic(
        entry.name, resolve_type_args(named.type_args, argument_ctx(ctx)));
  }

  if (entry.kind != type_kind::type_param_kind) {
    // A value-parameter slot or an already-substituted concrete type —
    // nothing kind-shaped to check here.
    return head;
  }

  const auto arity = entry.ctor_arity;
  if (named.type_args.empty()) {
    if (arity == 0) {
      return head;
    }
    if (ctx.expected_ctor_arity.has_value()) {
      return check_ctor_against_expected(head, entry.name, arity, named.span,
                                         ctx);
    }
    if (!ctx.quiet) {
      error_with_help(
          named.span,
          std::format("`{}` is a {}-argument type constructor, not a type",
                      entry.name, arity),
          "higher-kinded parameter used as a type",
          std::format("`{}` was declared as `{}[{}]`, so it names a type "
                      "only once applied — write `{}[...]` with {} type "
                      "argument{}.",
                      entry.name, entry.name, arity == 1 ? "_" : "_, _",
                      entry.name, arity, arity == 1 ? "" : "s"));
    }
    return ctx.quiet ? k_unknown_type : k_error_type;
  }

  if (arity == 0) {
    if (!ctx.quiet) {
      error_with_help(
          named.span,
          std::format("type parameter `{}` does not take type arguments",
                      entry.name),
          "kind mismatch: applying an ordinary type parameter",
          std::format("`{}` stands for a complete type. If it should stand "
                      "for a type *constructor* like `option`, declare it "
                      "higher-kinded: `{}[_]`.",
                      entry.name, entry.name));
    }
    return ctx.quiet ? k_unknown_type : k_error_type;
  }
  if (named.type_args.size() != arity) {
    if (!ctx.quiet) {
      error(named.span,
            std::format("`{}` expects {} type argument{}, found {}", entry.name,
                        arity, arity == 1 ? "" : "s", named.type_args.size()),
            "wrong number of type arguments");
    }
    return ctx.quiet ? k_unknown_type : k_error_type;
  }
  return session_.types_.param_app(
      head, resolve_type_args(named.type_args, argument_ctx(ctx)));
}

/// `T.item`, where `T` is a type parameter in scope: the associated type
/// `item` of the trait `T` is bounded by. None when the first name is not a
/// type parameter.
auto checker::resolve_projection(const ast::named_type &named,
                                 const resolve_ctx &ctx)
    -> std::optional<type_id> {
  const auto lookup = [&](std::string_view name) -> std::optional<type_id> {
    if (ctx.param_bindings != nullptr) {
      if (const auto it = ctx.param_bindings->find(std::string(name));
          it != ctx.param_bindings->end()) {
        return it->second;
      }
    }
    return ctx.use_type_param_stack ? lookup_type_param(std::string(name))
                                    : std::nullopt;
  };
  const auto head = lookup(named.path.front());
  if (!head.has_value()) {
    return std::nullopt;
  }
  if (session_.types_.is_unknown(*head) &&
      session_.types_.entry(*head).kind != type_kind::type_var_kind) {
    return k_unknown_type;
  }
  if (const auto site = projection_sites_.find(&named);
      site != projection_sites_.end()) {
    // Also an instance's signature, where `T` is answered and no bound is
    // left to find the trait by.
    auto answers = param_subst{};
    const auto answer = [&](auto &self, type_id at) -> void {
      const auto part = session_.types_.entry(at); // copy: recursion interns
      if (part.kind == type_kind::type_param_kind && part.trait == nullptr) {
        if (const auto known = lookup(part.name)) {
          answers.insert_or_assign(at, *known);
        }
        return;
      }
      for (const auto arg : part.args) {
        self(self, arg);
      }
      if (part.result != k_unknown_type) {
        self(self, part.result);
      }
    };
    const auto steps = site->second; // copy: projecting can record sites
    auto at = *head;
    for (const auto &step : steps) {
      auto args = std::vector<type_id>{};
      for (const auto arg : step.args) {
        answer(answer, arg);
        args.push_back(substitute_solved(arg, answers));
      }
      at = project(at, *step.trait, args, step.assoc);
    }
    return at;
  }
  auto steps = std::vector<projection_step>{};
  auto at = *head;
  auto shown = named.path.front();
  for (const auto &assoc : named.path | std::views::drop(1)) {
    if (session_.types_.entry(at).kind != type_kind::type_param_kind) {
      return k_unknown_type;
    }
    const auto from = facts_declaring(at, assoc);
    if (from.size() != 1) {
      if (ctx.quiet) {
        return k_unknown_type;
      }
      report_projection(named.span, shown, assoc, from);
      return k_error_type;
    }
    at = project(at, *from.front().trait, from.front().args, assoc);
    steps.push_back(projection_step{.trait = from.front().trait,
                                    .args = from.front().args,
                                    .assoc = assoc});
    shown += "." + assoc;
  }
  projection_sites_.insert_or_assign(&named, std::move(steps));
  return at;
}

/// The bounds on `param` whose trait declares the associated type `assoc`.
auto checker::facts_declaring(type_id param, std::string_view assoc)
    -> std::vector<type_fact> {
  auto from = std::vector<type_fact>{};
  for (auto &fact : facts_of(param)) {
    const auto declares = std::ranges::any_of(
        fact.trait->items, [&](const ast::ptr<ast::node> &item) -> bool {
          return item != nullptr &&
                 item->kind == ast::node_kind::associated_type_decl_node &&
                 ast::cast<const ast::associated_type_decl_node>(*item)
                         .value.name == assoc;
        });
    if (declares) {
      from.push_back(std::move(fact));
    }
  }
  return from;
}

/// Reports `subject.assoc`, which no bound on `subject` declares, or more
/// than one (`from`).
auto checker::report_projection(source_span span, std::string_view subject,
                                std::string_view assoc,
                                const std::vector<type_fact> &from) -> void {
  if (from.empty()) {
    error_with_help(
        span,
        std::format("no bound on `{}` has an associated type `{}`", subject,
                    assoc),
        "unknown associated type",
        std::format("`{0}.{1}` is the type that a trait's `type {1}` stands "
                    "for on `{0}`. Bound `{0}` by the trait that declares it.",
                    subject, assoc));
    return;
  }
  error_with_help(
      span, std::format("`{}.{}` can mean two types", subject, assoc),
      "more than one bound has this associated type",
      std::format("`{}` and `{}` both declare `type {}`. Keep one of these "
                  "bounds on `{}`, or rename one of the associated types.",
                  display_fact(from[0]), display_fact(from[1]), assoc,
                  subject));
}

auto checker::assoc_types_for(type_id subject, const ast::trait_decl &trait,
                              const std::vector<type_id> &args,
                              std::string_view except) -> type_scope {
  // The trait's own first, then what it requires: `index_ref`'s
  // `self.output` is `index`'s.
  auto facts = std::vector<type_fact>{};
  add_fact_closure(trait, args, facts);
  auto out = type_scope{};
  for (const auto &fact : facts) {
    for (const auto &item : fact.trait->items) {
      if (item == nullptr ||
          item->kind != ast::node_kind::associated_type_decl_node) {
        continue;
      }
      const auto &name =
          ast::cast<const ast::associated_type_decl_node>(*item).value.name;
      if (!out.contains(name) && (fact.trait != &trait || name != except)) {
        out.emplace(name, project(subject, *fact.trait, fact.args, name));
      }
    }
  }
  return out;
}

/// Resolves each `T.item` below `roots` whose `T` is one of `block` or
/// `own`, with those parameters and their bounds in scope. Runs in the
/// module and file the types are written in.
auto checker::record_projection_sites(
    const std::vector<const ast::node *> &roots,
    const std::vector<ast::type_param> *block,
    const std::vector<ast::where_constraint> *block_where,
    const std::vector<ast::type_param> *own,
    const std::vector<ast::where_constraint> *own_where) -> void {
  const auto declares = [](const std::vector<ast::type_param> *params,
                           const std::string &name) -> bool {
    return params != nullptr &&
           std::ranges::any_of(*params, [&](const ast::type_param &param) {
             return param.name == name;
           });
  };
  auto sites = std::vector<const ast::named_type *>{};
  const auto visit = [&](auto &self, const ast::node &node) -> void {
    if (const auto *named = ast::as<const ast::named_type>(&node);
        named != nullptr && named->path.size() > 1 &&
        (declares(block, named->path.front()) ||
         declares(own, named->path.front()))) {
      sites.push_back(named);
    }
    ast::for_each_child(node,
                        [&](const auto &child) -> void { self(self, child); });
  };
  for (const auto *root : roots) {
    if (root != nullptr) {
      visit(visit, *root);
    }
  }
  if (sites.empty()) {
    return;
  }
  auto outer = std::exchange(function_, function_state{});
  auto type_slots = std::exchange(session_.type_param_slots_, {});
  auto const_slots = std::exchange(session_.const_param_slots_, {});
  auto values = std::exchange(session_.const_param_values_, {});
  if (block != nullptr) {
    push_type_params(*block);
    record_declared_facts(*block, block_where);
  }
  if (own != nullptr) {
    push_type_params(*own);
    record_declared_facts(*own, own_where);
  }
  auto ctx = current_resolve_ctx();
  ctx.quiet = true;
  for (const auto *site : sites) {
    (void)resolve_projection(*site, ctx);
  }
  session_.type_param_slots_ = std::move(type_slots);
  session_.const_param_slots_ = std::move(const_slots);
  session_.const_param_values_ = std::move(values);
  function_ = std::move(outer);
}

auto checker::note_projections(const ast::func_decl &decl,
                               const std::vector<ast::type_param> *block_params)
    -> void {
  if (!projections_noted_.insert(&decl).second) {
    return;
  }
  auto roots = std::vector<const ast::node *>{decl.return_type.get()};
  for (const auto &param : decl.params) {
    roots.push_back(param.type_annotation.get());
  }
  for (const auto &constraint : decl.where_constraints) {
    roots.push_back(constraint.subject.get());
    roots.push_back(constraint.bound_or_type.get());
  }
  const std::vector<ast::where_constraint> *block_where = nullptr;
  if (block_params != nullptr) {
    for (const auto &[name, members] : index_.modules) {
      for (const auto &impl : members.impls) {
        if (&impl.decl->type_params == block_params) {
          block_where = &impl.decl->where_constraints;
        }
      }
    }
  }
  in_declaring_context(decl, [&] -> bool {
    record_projection_sites(roots, block_params, block_where, &decl.type_params,
                            &decl.where_constraints);
    return true;
  });
}

auto checker::note_impl_projections(const impl_ref &impl) -> void {
  if (!projections_noted_.insert(impl.decl).second) {
    return;
  }
  auto roots = std::vector<const ast::node *>{impl.decl->for_type.get(),
                                              impl.decl->trait_type.get()};
  for (const auto &constraint : impl.decl->where_constraints) {
    roots.push_back(constraint.subject.get());
    roots.push_back(constraint.bound_or_type.get());
  }
  for (const auto &item : impl.decl->items) {
    if (const auto *def =
            ast::as<const ast::associated_type_def_node>(item.get())) {
      roots.push_back(def->value.type.get());
    }
  }
  const auto scope = declaring_scope(
      *this, index_.find_module(impl.module_name), impl.file_id);
  record_projection_sites(roots, &impl.decl->type_params,
                          &impl.decl->where_constraints, nullptr, nullptr);
}

auto checker::note_type_projections(const ast::type_decl &decl,
                                    const module_members &module,
                                    std::optional<file_id_type> file) -> void {
  if (!projections_noted_.insert(&decl).second) {
    return;
  }
  const auto scope = declaring_scope(*this, &module, file);
  record_projection_sites({decl.definition.get()}, &decl.type_params, nullptr,
                          nullptr, nullptr);
}

auto checker::copy_projection_sites(const ast::clone_map &pairs) -> void {
  auto copied = std::vector<
      std::pair<const ast::named_type *, std::vector<projection_step>>>{};
  for (const auto &[written, steps] : projection_sites_) {
    if (const auto found = pairs.find(written); found != pairs.end()) {
      copied.emplace_back(static_cast<const ast::named_type *>(found->second),
                          steps);
    }
  }
  for (auto &[clone, steps] : copied) {
    projection_sites_.insert_or_assign(clone, std::move(steps));
  }
}

/// Resolves a named-type reference through, in order: a session-owned
/// multi-segment path; an in-scope generic parameter or substitution;
/// `self`; a builtin scalar or prelude container; the current module's
/// declarations; an imported name; a prelude trait used in bound position;
/// or (failing all of that) reports an undefined-type error, unless
/// suppressed by `ctx.quiet` or an external wildcard import that might
/// plausibly supply the name.
auto checker::resolve_named_type(const ast::named_type &named,
                                 const resolve_ctx &ctx) -> type_id {
  if (named.path.empty()) {
    return k_unknown_type;
  }

  if (named.path.size() == 2 && named.path.front() == "self") {
    // `self.output` — an associated-type reference, not a module path.
    if (const auto it = function_.self_assoc_types_.find(named.path.back());
        it != function_.self_assoc_types_.end()) {
      return it->second;
    }
    return k_unknown_type;
  }

  if (named.path.size() > 1) {
    if (const auto projected = resolve_projection(named, ctx)) {
      return *projected;
    }
  }

  if (named.path.size() > 1) {
    if (const auto found = find_type_decl_by_path(named.path)) {
      return instantiate_user_type(*found->first, found->second, named, ctx);
    }
    return names_trait_or_concept(named) ? unresolved_trait_name(named, ctx)
                                         : k_unknown_type;
  }

  const auto &name = named.path.front();

  // Generic parameters in scope. `apply_resolved_head` owns every kind
  // rule: bare kind-`*` params pass through, `F[A]` becomes a parameter
  // application (or, under a concrete substitution, the real applied
  // type), and misuse gets a kind diagnostic.
  if (ctx.param_bindings != nullptr) {
    if (const auto it = ctx.param_bindings->find(name);
        it != ctx.param_bindings->end()) {
      return apply_resolved_head(it->second, named, ctx);
    }
  }
  if (ctx.use_type_param_stack) {
    if (const auto param = lookup_type_param(name)) {
      return apply_resolved_head(*param, named, ctx);
    }
  }

  // `self` names the implementing type inside impls and traits.
  if (name == "self") {
    if (function_.self_type_ == k_unknown_type && !ctx.quiet) {
      error_with_help(named.span, "there is no `self` type here",
                      "not inside an `impl`, an `extend` or a trait",
                      "Write the type's name.");
      return k_error_type;
    }
    return function_.self_type_;
  }

  // Builtins and prelude containers.
  if (named.type_args.empty() && is_builtin_scalar_name(name)) {
    if (name == "float128") {
      report_unbuilt(core::unbuilt::float128, named.span);
      return k_error_type;
    }
    return session_.types_.builtin(name);
  }
  if (name == "array") {
    // `array[T, n]` through named-type syntax — the element type in the
    // first slot, the length value in the second.
    const auto *element_node = named.type_args.empty()
                                   ? nullptr
                                   : ast::as<const ast::type_expr>(
                                         named.type_args.front().value.get());
    const auto element = element_node != nullptr
                             ? resolve_type(*element_node, ctx)
                             : k_unknown_type;
    const auto length =
        named.type_args.size() < 2 || named.type_args[1].value == nullptr
            ? k_unknown_type
            : resolve_length_arg(*named.type_args[1].value, ctx);
    return array_with_length(element, length);
  }
  // A module's own type declaration (or an explicit import) shadows a
  // prelude generic of the same name, exactly as a local value shadows a
  // prelude value: `type box = {...}` makes `box` in type position mean
  // the user's struct, not the builtin `box[T]`.
  const auto shadowed_by_user_type = user_type_shadows_builtin(name, ctx);
  if (!shadowed_by_user_type) {
    if (const auto arity = builtin_generic_arity(name)) {
      // Kind-directed: where a higher-kinded slot is being filled, a bare
      // prelude generic names the *constructor* itself (`monad[option]`,
      // `impl monad for option`), not an instantiation.
      if (named.type_args.empty() && ctx.expected_ctor_arity.has_value()) {
        return check_ctor_against_expected(
            session_.types_.ctor_ref(name, "", nullptr, arity->first), name,
            arity->first, named.span, ctx);
      }
      if (missing_type_arguments(named, arity->first, ctx)) {
        return k_error_type;
      }
      auto args = resolve_type_args(named.type_args, ctx, nullptr,
                                    /*takes_types=*/true);
      if (!ctx.quiet && !named.type_args.empty() &&
          (named.type_args.size() < arity->first ||
           named.type_args.size() > arity->second)) {
        error(named.span,
              std::format("type `{}` expects {} type argument{}, found {}",
                          name, arity->first, arity->first == 1 ? "" : "s",
                          named.type_args.size()),
              "wrong number of type arguments");
        return k_error_type;
      }
      return session_.types_.builtin_generic(name, std::move(args));
    }
  }
  if (name == "fn") {
    return k_unknown_type;
  }

  // Current module declarations (across all of the module's files).
  const auto *members = ctx.module != nullptr
                            ? ctx.module
                            : index_.find_module(file_.module_name_);
  if (members != nullptr) {
    if (const auto it = members->types.find(name); it != members->types.end()) {
      return instantiate_user_type(*it->second.decl, members->module_name,
                                   named, ctx);
    }
    if (members->traits.contains(name) || members->concepts.contains(name)) {
      return unresolved_trait_name(named, ctx);
    }
  }

  // Imported names.
  if (const auto *binding = find_import(name)) {
    if (const auto *source = import_source_module(*binding)) {
      const auto member = imported_member_name(*binding);
      if (const auto it = source->types.find(member);
          it != source->types.end()) {
        return instantiate_user_type(*it->second.decl, source->module_name,
                                     named, ctx);
      }
      if (source->traits.contains(member) ||
          source->concepts.contains(member)) {
        return unresolved_trait_name(named, ctx);
      }
    }
    return k_unknown_type; // external or non-type import; trust it
  }

  // Names re-exported by a session-owned wildcard import (`use a.b.*`).
  for (const auto *source : wildcard_import_sources()) {
    if (const auto it = source->types.find(std::string(name));
        it != source->types.end()) {
      return instantiate_user_type(*it->second.decl, source->module_name, named,
                                   ctx);
    }
    if (source->traits.contains(std::string(name)) ||
        source->concepts.contains(std::string(name))) {
      return unresolved_trait_name(named, ctx);
    }
  }

  // Prelude traits and concepts used in bound positions (`T: show`,
  // `T: numeric`).
  if (find_prelude_trait(name).has_value() ||
      find_prelude_concept(name).has_value() || name == "send" ||
      name == "share" || name == "pool" || name == "copy") {
    return unresolved_trait_name(named, ctx);
  }

  // A `type` the prelude re-exports — `ordering`, which used to be a
  // builtin scalar name and so needed no lookup at all. Tried after the
  // module's own types and its imports, so a local declaration still wins.
  if (const auto found = find_prelude_type(name)) {
    return instantiate_user_type(*found->first, found->second, named, ctx);
  }

  if (ctx.quiet || file_.file_has_external_wildcard_) {
    return k_unknown_type;
  }
  if (name == "unique") {
    report_unbuilt(core::unbuilt::trait_object, file_.file_id_, named.span);
    mark_error();
    return k_error_type;
  }

  emit_undefined_type(named, name);
  return k_error_type;
}

/// Whether the current module declares (or explicitly imports) a type
/// named `name`, which then takes precedence over a prelude builtin
/// generic of the same spelling.
auto checker::user_type_shadows_builtin(std::string_view name,
                                        const resolve_ctx &ctx) -> bool {
  const auto *members = ctx.module != nullptr
                            ? ctx.module
                            : index_.find_module(file_.module_name_);
  if (members != nullptr && members->types.contains(std::string(name))) {
    return true;
  }
  return find_import(name) != nullptr;
}

/// Resolves a bare `mut` prefix in type position (`mut slice[T]`) to the
/// `_mut` builtin-generic counterpart of the view type it prefixes. `mut` is
/// only meaningful immediately before `slice[T]` — every other inner type (`mut int32`, `mut list[T]`, a
/// user struct) has no defined meaning, so it is a diagnostic here rather
/// than a silent pass-through.
auto checker::resolve_mut_type(const ast::mut_type &mt, const resolve_ctx &ctx)
    -> type_id {
  const auto *named = mt.inner != nullptr
                          ? ast::as<const ast::named_type>(mt.inner.get())
                          : nullptr;
  if (named != nullptr && named->path.size() == 1 &&
      named->path.front() == "slice") {
    const auto mut_name = named->path.front() + "_mut";
    const auto arity = builtin_generic_arity(mut_name);
    auto args = resolve_type_args(named->type_args, ctx, nullptr,
                                  /*takes_types=*/true);
    if (!ctx.quiet && arity.has_value() && !named->type_args.empty() &&
        (named->type_args.size() < arity->first ||
         named->type_args.size() > arity->second)) {
      error(named->span,
            std::format("type `{}` expects {} type argument{}, found {}",
                        mut_name, arity->first, arity->first == 1 ? "" : "s",
                        named->type_args.size()),
            "wrong number of type arguments");
      return k_error_type;
    }
    return session_.types_.builtin_generic(mut_name, std::move(args));
  }
  if (ctx.quiet) {
    return k_error_type;
  }
  error_with_help(
      mt.span, "`mut` is not valid here in type position", "unexpected `mut`",
      "`mut` may only appear immediately before `slice[T]`, as in "
      "`mut slice[T]`.");
  return k_error_type;
}

/// The type a value *acts* as once every compile-time-only wrapper is
/// peeled away: the target behind a reference, and the base behind a
/// refinement. What an operator sees, in other words. The one thing that
/// must never see through a refinement is a narrowing coercion, which is
/// the obligation itself.
auto checker::base_shape(type_id id) -> type_id {
  return session_.types_.strip_refinement(
      strip_refs(session_.types_.strip_refinement(id)));
}

/// Follows ref types to the value type they lend. The answer is settled: a
/// variable that has a solution is never mistaken for an open one.
auto checker::strip_refs(type_id id) -> type_id {
  id = settle(id);
  const auto *entry = &session_.types_.entry(id);
  while (entry->kind == type_kind::ref_kind) {
    id = entry->result;
    entry = &session_.types_.entry(id);
  }
  return id;
}

/// Builds the `comptime::value::type_value` bindings for `decl`'s own
/// type parameters, so a `static if`/`static assert` in `decl`'s body, or
/// a nested comptime-only call reached from it, can reflect on them via
/// `T.name()`/`T.kind()`. Shared by `check_function` (binding a generic
/// function's own type parameters before checking its body) and
/// `try_fold_comptime_only_call` (rebinding a caller's type parameters
/// into a nested call's evaluator locals) — both used to build this by
/// hand with a stray `strip_refs(it->second)` that silently discarded a
/// bound view (`is_view[T]()` could never observe `T.name() == "ref"`
/// through either path). Binds the argument type as-is instead: a bare
/// generic parameter inferred from a `&U` argument at the call site
/// (`is_view`'s own doc comment in std.traits.category) needs
/// `entry.name == "ref"` to survive, not collapse to `U`'s name.
/// `entry.decl` is already null for a `ref_kind` (and every other
/// non-declared) entry regardless, matching `type_value`'s nullable
/// `decl` field, so nothing downstream needs the strip.
auto checker::type_param_comptime_values(
    const std::vector<ast::type_param> &type_params, const type_scope &slots)
    -> std::vector<std::pair<std::string, comptime::value>> {
  auto values = std::vector<std::pair<std::string, comptime::value>>{};
  for (const auto &param : type_params) {
    if (param.is_value_param || param.name.empty()) {
      continue;
    }
    const auto it = slots.find(param.name);
    if (it == slots.end()) {
      continue;
    }
    const auto &entry = session_.types_.entry(it->second);
    values.emplace_back(param.name, comptime::value::make_type_value(
                                        entry.name, entry.decl, it->second));
  }
  return values;
}

// ==========================================================================
//  Typed runtime proofs — `try_from`
//  (`spec/dependent-types-design.md` §7)
//
//  The escape hatch that lets the reasoning fragment stay small without
//  making the language incomplete. Everything the solver cannot prove, a
//  `try_from` can *check*:
//
//      if let @some(i) = index[n].try_from(raw):
//          v[i]        # `i` is an `index[n]` — the unwrap *is* the proof
//
//  No flow analysis is needed to see that: `i` simply has the refined type,
//  because that is what the intrinsic returns.
// ==========================================================================

/// Recognizes `<refinement>.try_from(value)` — either `positive.try_from(x)`
/// or, for a parameterized refinement, `index[n].try_from(x)` — and returns
/// the refinement type it names.
auto checker::try_from_target(const ast::call_expr &call)
    -> std::optional<type_id> {
  if (call.callee == nullptr ||
      call.callee->kind != ast::node_kind::field_expr) {
    return std::nullopt;
  }
  const auto &field = ast::cast<const ast::field_expr>(*call.callee);
  if (field.field_name != "try_from" || field.object == nullptr) {
    return std::nullopt;
  }

  // `positive` — a bare name. `index[n]` — parsed as an *index* expression,
  // since at parse time there is no telling a generic instantiation from a
  // subscript.
  const auto *name_node = field.object.get();
  const ast::index_expr *instantiation = nullptr;
  if (name_node->kind == ast::node_kind::index_expr) {
    instantiation = &ast::cast<const ast::index_expr>(*name_node);
    name_node = instantiation->object.get();
  }
  if (name_node == nullptr || name_node->kind != ast::node_kind::ident_expr) {
    return std::nullopt;
  }
  const auto &name = ast::cast<const ast::ident_expr>(*name_node).name;

  const auto found = find_type_decl_by_name(name);
  if (!found.has_value() || found->first == nullptr ||
      found->first->definition == nullptr ||
      found->first->definition->kind != ast::node_kind::refinement_type) {
    return std::nullopt;
  }

  // Rebuild the instantiation's arguments the same way a type annotation
  // would, so `index[n]` here and `index[n]` in a signature are one type.
  auto args = std::vector<type_id>{};
  if (instantiation != nullptr && instantiation->index != nullptr) {
    const auto &params = found->first->type_params;
    if (!params.empty()) {
      args.push_back(resolve_value_arg(*instantiation->index, params.front(),
                                       current_resolve_ctx(),
                                       instantiation->index->span));
    }
  }
  return make_user_type(*found->first, found->second, std::move(args));
}

/// Types and desugars a `try_from` call.
///
/// Types it as `option[refined]`, and rewrites it into ordinary Cinder that
/// any backend already knows how to lower — no new HIR node, no new opcode,
/// no intrinsic:
///
///     block:
///         let <tmp> = <value>
///         if <predicate with self := tmp>:
///             @some(<tmp>)
///         else:
///             @none
///
/// The binding is what makes this honest: `<value>` is evaluated exactly
/// once, even though it is *mentioned* twice, so a `try_from` of an
/// effectful expression behaves the way the reader expects. The rewrite is
/// recorded in `spliced_fragments`, which `hir::lower_expr` already consults
/// to redirect a node to the syntax it was rewritten to.
auto checker::infer_refinement_try_from(const ast::call_expr &call)
    -> std::optional<type_id> {
  const auto refined = try_from_target(call);
  if (!refined.has_value()) {
    return std::nullopt;
  }
  const auto &entry = session_.types_.entry(*refined);
  const auto base = entry.result;
  const auto result_type =
      session_.types_.builtin_generic("option", {*refined});

  if (call.args.size() != 1 || call.args.front().value == nullptr) {
    error_with_help(
        call.span,
        std::format("`{}.try_from` takes exactly one argument",
                    session_.types_.display(*refined)),
        "wrong number of arguments",
        std::format("Pass the `{}` you want to check, and match on the "
                    "`option[{}]` it returns.",
                    session_.types_.display(base),
                    session_.types_.display(*refined)));
    return result_type;
  }

  const auto &value = *call.args.front().value;
  const auto found = infer_expr(value, base);
  type_mismatch(value.span, base, found, "for this value to be checked");

  if (entry.predicate == nullptr) {
    // The predicate failed to parse or check; its own declaration already
    // said so. Type the call anyway so nothing cascades.
    return result_type;
  }

  // `index[n].try_from(raw)` in a template has no check to build — `n` is
  // a symbol — so each instance builds its own, against its constant.
  if (function_.current_template_ != nullptr &&
      mentions_template_param(*refined)) {
    defer_to_instances(
        call,
        [this, &call, &value,
         refined = *refined](instance_subst &subst) -> void {
          const auto concrete = substitute_type(refined, subst);
          const auto concrete_entry = session_.types_.entry(concrete);
          if (concrete_entry.predicate == nullptr) {
            return;
          }
          const auto &clone = *clone_of(subst, &call);
          if (const auto *fragment = build_try_from_fragment(
                  clone, *clone_of(subst, &value), concrete_entry,
                  concrete_entry.result, concrete)) {
            session_.spliced_fragments_[&clone] = fragment;
          }
        });
    if (const auto *fragment =
            build_try_from_fragment(call, value, entry, base, *refined)) {
      session_.spliced_fragments_[&call] = fragment;
    }
    return record_expr_type(call, result_type);
  }
  auto fragment = build_try_from_fragment(call, value, entry, base, *refined);
  if (fragment != nullptr) {
    session_.spliced_fragments_[&call] = fragment;
  }
  return record_expr_type(call, result_type);
}

/// Builds (and type-checks) the rewritten body described by
/// `infer_refinement_try_from`, returning the synthesized `block_expr` — or
/// `nullptr` if the predicate or the value uses syntax the cloner doesn't
/// cover, in which case the call still types correctly and only its lowering
/// is refused, with a diagnostic.
auto checker::build_try_from_fragment(const ast::call_expr &call,
                                      const ast::expr &value,
                                      const type_entry &entry, type_id base,
                                      type_id refined) -> const ast::node * {
  auto predicate = ast::clone_expr(*entry.predicate);
  if (!predicate.has_value()) {
    error_with_help(
        call.span,
        std::format("`{}.try_from` cannot be compiled here: {}",
                    session_.types_.display(refined),
                    predicate.error().message),
        "this proof cannot be lowered",
        "A refinement's predicate has to be an ordinary expression the "
        "compiler can re-emit as the runtime check this proof compiles "
        "into. Simplify the predicate, or check the value with a hand-"
        "written `if` instead.");
    return nullptr;
  }

  auto parameters = refinement_constants(session_.types_, entry);
  auto renames = std::unordered_map<std::string, std::string>{};
  if (!parameters.has_value() && mentions_template_param(refined)) {
    // `index[n].try_from(raw)` inside a function generic over `n`: the
    // template's check compares against its own value parameter `n` (a
    // `value_param` in its core), and each instance builds its own check
    // against its constant (`name_generic_call`).
    auto constants = std::unordered_map<std::string, int64_t>{};
    auto template_params =
        refinement_template_params(session_.types_, entry, constants);
    if (!template_params.has_value()) {
      return nullptr;
    }
    parameters = std::move(constants);
    renames = std::move(*template_params);
  }
  if (!parameters.has_value()) {
    error_with_help(
        call.span,
        std::format("`{}.try_from` needs its parameters to be known here",
                    session_.types_.display(refined)),
        "this refinement is still generic",
        std::format(
            "The check this compiles into compares the value against the "
            "refinement's parameters, so they have to be real values at "
            "this point — `{}.try_from(...)` with a literal, not one "
            "written in terms of a value parameter the caller supplies.",
            session_.types_.display(
                session_.types_.strip_refinement(refined))));
    return nullptr;
  }

  // A name no source file can collide with, since `#` is not an identifier
  // character — this binding is the compiler's, not the user's, and must
  // never shadow something they wrote.
  const auto temp_name = std::format("#proof{}", session_.proof_temporaries_++);
  specialize_predicate(*predicate, temp_name, *parameters, renames);

  // The value is *not* cloned. A placeholder stands in for it, redirected
  // through `spliced_fragments` to the expression the user actually wrote —
  // which the checker has already typed, node for node. Cloning would mean
  // re-inferring the copy (re-reporting any diagnostic inside it) and would
  // limit `try_from` to whatever `ast::clone_expr` happens to cover. This
  // way the argument may be any expression at all, and it is evaluated
  // exactly once, where the user wrote it.
  auto syntax = build_proof_syntax(std::move(*predicate), temp_name, call.span,
                                   value.span);
  session_.spliced_fragments_[syntax.placeholder] = &value;
  record_expr_type(*syntax.placeholder, base);
  const auto *bound_pattern = syntax.bound_pattern;
  const auto *predicate_expr = syntax.predicate;
  const auto *some_expr = syntax.some_expr;
  const auto *none_expr = syntax.none_expr;
  const auto *conditional_expr = syntax.conditional;
  auto block = std::move(syntax.block);

  // Type the fragment the way the checker types anything else, so every
  // synthesized node lands in `node_types` and lowering can read it back.
  // The binding is introduced twice, deliberately: as the *base* type while
  // the predicate is checked (the predicate asks a question about a plain
  // `int32`), then as the *refined* type inside the `@some`, where the
  // branch we are in is itself the proof that the predicate holds. That
  // second binding is the entire mechanism — it is why unwrapping the
  // option hands back a value that simply *has* the refined type, with no
  // further obligation and no flow analysis.
  push_scope();
  bind_value(temp_name, base, binding_origin::let_binding, call.span);
  record_expr_type(*bound_pattern, base);
  require_bool(*predicate_expr, "a refinement predicate");
  bind_value(temp_name, refined, binding_origin::let_binding, call.span);
  const auto result_type = session_.types_.builtin_generic("option", {refined});
  infer_expr(*some_expr, result_type);
  infer_expr(*none_expr, result_type);
  record_expr_type(*conditional_expr, result_type);
  record_expr_type(*block, result_type);
  pop_scope();

  const auto *fragment = block.get();
  session_.proof_fragments_.push_back(std::move(block));
  return fragment;
}

/// Types an indexing expression `object[key]`. Distinguishes generic
/// instantiation (`size_of[usize]`) from real indexing via
/// `ident_names_callable_decl`, then, for `array`/`list`/`slice`/`str`,
/// requires an integer key (except for a range key, which produces a
/// slice/substring rather than a single element).
/// Resolves `v[i]` on a user struct/sum/opaque receiver against its
/// `std.traits.index` impl, recording the dispatch so `hir::lower_index`
/// emits a call to `at` instead of the direct element addressing every
/// builtin container uses.
///
/// This is what makes indexing an ordinary trait rather than a compiler
/// privilege reserved for `list`/`slice`/`str`/`array`.
/// The builtin receivers do not
/// come through here at all — they keep their direct addressing, so this
/// adds a capability without changing any existing lowering.
/// The element type an index impl yields for *this* receiver.
///
/// `session_.impl_assoc_types_` is keyed by the impl's target type as written,
/// so a generic `impl[T] index[usize] for holder[T]` files its `output = T`
/// under `holder[T]` — with `T` still abstract — and a lookup against the
/// concrete `holder[int32]` misses it entirely. Falling back to the
/// pattern's own binding and substituting the receiver's arguments into it
/// is what makes a generic collection indexable at all; without this the
/// checker types `h[0]` as unknown and lowering fails with "no concrete
/// checked type is available for this node" on correct code.
auto checker::resolve_index_output(type_id target, std::string_view trait_name,
                                   const method_entry &method) -> type_id {
  const auto direct = resolve_operator_return_type(target, trait_name, method);
  // `mentions_unknown`, not `is_unknown`: a generic impl whose `at`
  // returns `slice[T]` resolves here to `slice[_]` when `T` has no
  // binding yet — resolved-looking at the top and empty inside. Reading
  // that as final is what typed `xs[a..b]` as `slice[_]` and then failed
  // to lower for want of an element type.
  if (!mentions_unknown(direct) && !mentions_type_param(direct)) {
    return direct;
  }
  // Resolve the declaration's own return type with the impl block's type
  // parameters in scope (so a literally-written `-> T` resolves to the
  // parameter rather than to `unknown`), then apply the bindings the
  // receiver pins — the same two-step the call pipeline (`callee_signature`)
  // uses for this method's *parameter* types.
  if (method.block_type_params != nullptr) {
    auto bindings = param_subst{};
    match_params(method.impl_target_pattern, target, bindings);
    const auto declared = signature_return_type(*method.decl, method.owner,
                                                method.block_type_params);
    const auto substituted = substitute_solved(declared, bindings);
    // A leaf is an answer here, not a gap: `[1, 2][0]` is `?a`, the same
    // variable as the list's elements, so a later `let y: int64 = ...`
    // pins both. `is_unknown` counts a variable as unknown, and reading it
    // that way typed the element as `unknown` and cut it off from its list.
    if (!session_.types_.is_unknown(substituted) ||
        session_.types_.entry(substituted).kind == type_kind::type_var_kind) {
      return substituted;
    }
  }
  return direct;
}

/// The declared type of an index method's *key* parameter
/// (`index_at`/`at_mut`'s `i`, `set_at`'s `i`), resolved for this concrete
/// receiver — the same two-step the value parameter needs in
/// `require_index_set_trait`, and for the same reason: a generic `impl[T]
/// index[usize] for holder[T]` files its parameter types against the
/// still-abstract `holder[T]`.
auto checker::resolve_index_key_type(type_id target,
                                     std::string_view trait_name,
                                     const method_entry &method) -> type_id {
  const auto params = resolve_impl_param_types(target, trait_name, method);
  if (params.size() < 2) {
    return k_unknown_type;
  }
  const auto declared = params[1].type;
  if (!mentions_type_param(declared)) {
    return declared;
  }
  auto bindings = param_subst{};
  match_params(method.impl_target_pattern, target, bindings);
  const auto pattern_params =
      resolve_impl_param_types(method.impl_target_pattern, trait_name, method);
  return pattern_params.size() >= 2
             ? substitute_solved(pattern_params[1].type, bindings)
             : declared;
}

/// Checks the key in `v[k]` against the index impl's declared key type.
///
/// Method lookup finds `index_at`/`at_mut`/`set_at` by *name*, so without this
/// every key type reaches the one impl a type happens to have and is
/// typed as if it fit. That is how `xs[0..n]` on a type implementing only
/// `index[usize]` came back as a single element instead of a sub-view,
/// silently, with the resulting mismatch surfacing a frame later at
/// whatever the value was passed to. Reported here, at the index itself,
/// where the reader can see which impl was consulted and what it takes.
/// The type already inferred for `index`'s key expression, for the second
/// look `&mut v[k]` takes at an index expression whose key `infer_index`
/// has already typed — re-inferring it there would double-report any
/// diagnostic inside the key itself.
auto checker::recorded_key_type(const ast::index_expr &index) -> type_id {
  if (index.index == nullptr) {
    return k_unknown_type;
  }
  const auto it = session_.node_types_.find(index.index.get());
  return it == session_.node_types_.end() ? k_unknown_type
                                          : strip_refs(it->second);
}

/// What keeps two index impls' monomorphized methods apart. A receiver
/// with both `index[usize]` and `index[range[usize]]` contributes two
/// `index_at`s, and `instantiate_impl_method_for` names an instance after the
/// receiver alone — so without this both mangle to
/// `list::index_at$list_int32_`, one definition wins, and every caller of the
/// other gets a function whose signature is not the one it is calling.
/// Empty for a key the impl leaves generic, where there is nothing to
/// tell apart.
auto checker::index_instance_discriminator(type_id target,
                                           std::string_view trait_name,
                                           const method_entry &method)
    -> std::string {
  const auto key = resolve_index_key_type(target, trait_name, method);
  if (session_.types_.is_unknown(key) || mentions_type_param(key)) {
    return {};
  }
  return std::format("${}", mangle_type_for_instance(key));
}

/// A `find_method` filter selecting the index method whose declared key
/// parameter accepts `key` — the impl `v[k]` actually means when a type
/// carries more than one (`index[usize]` *and* `index[range[usize]]`).
auto checker::index_key_filter(type_id target, std::string_view trait_name,
                               type_id key) -> method_filter {
  return [this, target, trait_name, key](const method_entry &method) -> bool {
    if (method.decl->params.size() < 2) {
      return false;
    }
    const auto declared =
        strip_refs(resolve_index_key_type(target, trait_name, method));
    // An unresolved or still-abstract key type is no evidence either way;
    // let the one candidate through rather than rejecting every impl and
    // reporting a type as unindexable when it plainly is not.
    return session_.types_.is_unknown(declared) ||
           mentions_type_param(declared) ||
           session_.types_.compatible(declared, strip_refs(key));
  };
}

/// Returns whether the key fits; a mismatch is reported here and makes the
/// whole index expression an error, so nothing downstream sees a type
/// invented from the wrong impl.
auto checker::check_index_key(const ast::index_expr &index, type_id target,
                              std::string_view trait_name,
                              const method_entry &method, type_id key) -> bool {
  const auto expected =
      strip_refs(resolve_index_key_type(target, trait_name, method));
  const auto found = strip_refs(key);
  if (session_.types_.is_unknown(expected) ||
      session_.types_.is_unknown(found) || expected == k_error_type ||
      found == k_error_type || mentions_type_param(expected) ||
      session_.types_.compatible(expected, found)) {
    return true;
  }
  const auto key_span = index.index != nullptr ? index.index->span : index.span;
  const auto key_is_range = is_range_type(found);
  error_with_help(
      key_span,
      std::format("cannot index `{}` with `{}`",
                  session_.types_.display(target),
                  session_.types_.display(found)),
      std::format("expected an index of type `{}`",
                  session_.types_.display(expected)),
      key_is_range
          ? std::format(
                "`{}` implements `{}[{}]`, which indexes one element at a "
                "time. Indexing by a range is a separate impl with its own "
                "`output` — a sub-view rather than an element:\n\n    impl "
                "{}[range[{}]] for {}:\n        type output = ...\n",
                session_.types_.display(target), trait_name,
                session_.types_.display(expected), trait_name,
                session_.types_.display(expected),
                session_.types_.display(target))
          : std::format(
                "`{}` implements `{}[{}]`, so `[...]` takes a `{}`. Indexing "
                "it by another type means adding an `{}[{}]` impl of its "
                "own.",
                session_.types_.display(target), trait_name,
                session_.types_.display(expected),
                session_.types_.display(expected), trait_name,
                session_.types_.display(found)));
  return false;
}

/// Records which `index_at`/`at_ref`/`at_mut`/`set_at` an index expression
/// calls: the instance for `target`, or — on a receiver written in a
/// template's parameters — the template's method now and each instance's
/// own once it is made.
auto checker::dispatch_index(
    index_slot slot,
    const ast::index_expr &index, const method_entry &method, type_id target,
    std::string_view trait) -> void {
  const auto entry =
      session_.types_.entry(target); // copy: instantiating can intern
  const auto *callee = instantiate_impl_method_for(
      index, method, entry, target,
      index_instance_discriminator(target, trait, method));
  session_.places_[&index].*slot =
      resolved_callee{.decl = callee != nullptr ? callee : method.decl,
                      .owner_module = method.owner->module_name,
                      .impl_target_type = callee != nullptr ? "" : entry.name,
                      .receiver = index.object.get()};
  if (callee == nullptr) {
    // In a template, the template's own method, at the receiver's
    // arguments.
    (session_.places_[&index].*slot)->template_args =
        dispatch_template_args(method, target, generic_solution{});
  }
  if (callee == nullptr && mentions_template_param(target)) {
    defer_to_instances(
        index,
        [this, slot, &index, &method, target,
         trait = std::string(trait)](instance_subst &subst) -> void {
          dispatch_index(slot, *clone_of(subst, &index), method,
                         substitute_type(target, subst), trait);
        });
  }
}

/// `dispatch_index`, once the receiver can name an instance.
///
/// The impl is chosen from the head alone, but its instance is named after
/// the whole receiver: `list[?a]::at` is a function nothing ever compiles.
/// So a receiver whose elements are still open (`[1, 2][0]` before
/// `let y: int64 = ...` has said what they are) records the template now
/// and names the instance once the leaves settle — the same deferral an
/// ordinary method call on an open receiver gets. Shared by all four
/// index traits, so reading, borrowing and writing an element all leave
/// the element type to whatever later statement says it.
auto checker::dispatch_index_when_settled(
    index_slot slot,
    const ast::index_expr &index, const method_entry &method, type_id target,
    std::string_view trait) -> void {
  if (index.object != nullptr) {
    record_operand_lending(*index.object, target);
  }
  // A key that is still a number of any type (`let i = 0`, `for i in 0..n`)
  // is the number the impl takes.
  if (const auto key = recorded_key_type(index); leaf_ctxt_.is_open_number(key)) {
    const auto taken =
        strip_refs(resolve_index_key_type(target, trait, method));
    if (session_.types_.is_integer(taken)) {
      solve_leaves(taken, key);
    }
  }
  if (!mentions_type_var(target)) {
    dispatch_index(slot, index, method, target, trait);
    return;
  }
  session_.places_[&index].*slot =
      resolved_callee{.decl = method.decl,
                      .owner_module = method.owner->module_name,
                      .impl_target_type = session_.types_.entry(target).name,
                      .receiver = index.object.get()};
  defer_method_call(method.decl->name, target, std::vector<type_id>{},
                    [this, slot, &index, &method,
                     trait = std::string(trait)](type_id receiver) -> void {
                      dispatch_index(slot, index, method, receiver,
                                     trait);
                    });
}

auto checker::require_index_trait(const ast::index_expr &index, type_id object,
                                  const type_entry &entry, type_id key)
    -> type_id {
  const auto target = strip_refs(object);
  if (!type_has_trait(entry, "index")) {
    error_with_help(
        index.span,
        std::format("`{}` cannot be indexed with `[...]`",
                    session_.types_.display(target)),
        std::format("this is a `{}`, which has no `index` impl",
                    session_.types_.display(target)),
        std::format(
            "Indexing is a trait, not a builtin. Add an impl that says "
            "what `{}[...]` means:\n\n    impl index[usize] for {}:\n"
            "        type output = ...\n"
            "        def index_at(self, i: usize) -> ...:\n            ...",
            session_.types_.display(target), entry.name));
    return k_error_type;
  }
  // The impl that takes *this* key, falling back to any `index_at` at all so a
  // key no impl accepts is reported against a real signature rather than
  // read as "not indexable".
  const auto *method = find_method(entry, "index_at", target,
                                   index_key_filter(target, "index", key));
  const auto *any =
      method != nullptr ? method : find_method(entry, "index_at", target);
  if (any == nullptr || any->decl->params.empty() ||
      param_name_of(any->decl->params.front()) != "self") {
    // `index` is implemented but `index_at` is not resolvable for this receiver
    // — already diagnosed by impl checking, so stay quiet rather than
    // reporting the same missing method twice in different words.
    return k_unknown_type;
  }
  if (method == nullptr) {
    check_index_key(index, target, "index", *any, key);
    return k_error_type;
  }
  dispatch_index_when_settled(&place_record::index_at, index, *method, target,
                              "index");
  // A read of an element that is not `copy` cannot take it out of the
  // container (ch. 14, Moving out of places): it reads the element in
  // place, through `at_ref`'s address, so a borrow or field read of it
  // does not see a bitwise copy. Lowering picks it when the element type
  // is not `copy`.
  if (type_has_trait(entry, "index_ref")) {
    if (const auto *by_ref =
            find_method(entry, "at_ref", target,
                        index_key_filter(target, "index_ref", key));
        by_ref != nullptr && !by_ref->decl->params.empty() &&
        param_name_of(by_ref->decl->params.front()) == "self") {
      dispatch_index_when_settled(&place_record::at_ref, index,
                                  *by_ref, target, "index_ref");
    }
  }
  // A write to a part of `v[i]` (`v[i].f = x`, `v[i][j] = x`, `v[i] += x`,
  // a `mut self` method on `v[i]`) reaches the element through `at_mut`,
  // not through `index_at` or `at_ref`. Which of these a place needs is known
  // only from its context, so the mutable borrow is recorded beside the
  // read, the way `at_ref` is, and lowering picks it where the place is
  // written.
  record_index_mut_dispatch(index, target, entry, key);
  // Resolved against *this* impl's bindings: a type with both
  // `index[usize]` and `index[range[usize]]` has two `output`s, and the
  // bare trait name names whichever was checked last.
  return resolve_index_output(
      target,
      parameterized_trait_key("index",
                              resolve_index_key_type(target, "index", *method)),
      *method);
}

/// The impl method that hands out `&mut v[key]`: `index_mut`'s `at_mut`, or
/// `index_view_mut`'s `view_mut` where no `index_mut` impl takes the key.
/// None for a type with neither.
auto checker::mutable_index_method(type_id target, const type_entry &entry,
                                   type_id key)
    -> std::optional<mutable_index> {
  for (const auto &[trait, name] : {std::pair{"index_mut", "at_mut"},
                                    std::pair{"index_view_mut", "view_mut"}}) {
    if (!type_has_trait(entry, trait)) {
      continue;
    }
    const auto *method =
        find_method(entry, name, target, index_key_filter(target, trait, key));
    if (method != nullptr && !method->decl->params.empty() &&
        param_name_of(method->decl->params.front()) == "self") {
      return mutable_index{.trait = trait, .method = method};
    }
  }
  return std::nullopt;
}

/// Records the method `&mut v[i]` calls when the receiver's type has one
/// for this key. Quiet: without one it records nothing, and a write that
/// needs it is then refused by the code that knows it is a write.
auto checker::record_index_mut_dispatch(const ast::index_expr &index,
                                        type_id target,
                                        const type_entry &entry, type_id key)
    -> void {
  if (const auto found = mutable_index_method(target, entry, key)) {
    dispatch_index_when_settled(&place_record::at_mut, index, *found->method,
                                target, found->trait);
  }
}

/// The read-borrow half: `&v[i]` on a user receiver, against `index_ref`.
/// Called from `infer_unary`'s `addr_of` case rather than from
/// `infer_index` itself, since only the enclosing `&` decides whether a
/// read (`index_at`) or a read-borrow (`at_ref`) is meant — the two share
/// syntax up to that point (mirrors `require_index_mut_trait`'s relationship to
/// `addr_of_mut`).
///
/// Returns `k_unknown_type` when the receiver has no `index_ref` impl at
/// all, so the caller can fall back to its own diagnostic (mirroring the
/// missing-method hush in `require_index_trait`).
auto checker::require_index_ref_trait(const ast::index_expr &index,
                                      type_id object, const type_entry &entry,
                                      type_id key) -> type_id {
  const auto target = strip_refs(object);
  if (!type_has_trait(entry, "index_ref")) {
    return k_unknown_type;
  }
  const auto *method = find_method(entry, "at_ref", target,
                                   index_key_filter(target, "index_ref", key));
  const auto *any =
      method != nullptr ? method : find_method(entry, "at_ref", target);
  if (any == nullptr || any->decl->params.empty() ||
      param_name_of(any->decl->params.front()) != "self") {
    return k_unknown_type;
  }
  if (method == nullptr) {
    check_index_key(index, target, "index_ref", *any, key);
    return k_error_type;
  }
  dispatch_index_when_settled(&place_record::at_ref, index, *method,
                              target, "index_ref");
  return resolve_index_output(
      target,
      parameterized_trait_key(
          "index_ref", resolve_index_key_type(target, "index_ref", *method)),
      *method);
}

/// The mutable-borrow half: `&mut v[i]` on a user receiver, against
/// `index_mut` or `index_view_mut`. Called from `infer_unary`'s
/// `addr_of_mut` case rather than from `infer_index` itself, since only the
/// enclosing `&mut` decides whether a read (`index_at`) or a mutable borrow
/// is meant; the two share syntax up to that point. Gives the type of the
/// whole `&mut v[i]`: `index_mut`'s `&mut output`, or a `&mut` of the view.
/// `k_unknown_type` when the receiver has neither trait, so the caller can
/// report that.
auto checker::require_index_mut_trait(const ast::index_expr &index,
                                      type_id object, const type_entry &entry,
                                      type_id key) -> type_id {
  const auto target = strip_refs(object);
  const auto found = mutable_index_method(target, entry, key);
  if (!found.has_value()) {
    for (const auto &[trait, name] :
         {std::pair{"index_mut", "at_mut"},
          std::pair{"index_view_mut", "view_mut"}}) {
      const auto *any = type_has_trait(entry, trait)
                            ? find_method(entry, name, target)
                            : nullptr;
      if (any != nullptr && !check_index_key(index, target, trait, *any, key)) {
        return k_error_type;
      }
    }
    return k_unknown_type;
  }
  dispatch_index_when_settled(&place_record::at_mut, index, *found->method,
                              target, found->trait);
  return mutable_index_type(
      target, found->trait,
      resolve_index_key_type(target, found->trait, *found->method));
}

/// The type of `&mut v[key]` through `trait`, for a `v` of type `target`.
auto checker::mutable_index_type(type_id target, std::string_view trait,
                                 type_id key) -> type_id {
  const auto *decl = standard_trait(trait);
  if (decl == nullptr) {
    return k_unknown_type;
  }
  if (trait == "index_mut") {
    return project(target, *decl, {key}, "output_mut");
  }
  const auto view = project(target, *decl, {key}, "view");
  return session_.types_.is_unknown(view) && !is_rigid_param(view)
             ? view
             : session_.types_.ref_to(view, true);
}

/// `&mut xs[i]` on a type parameter: a call through its `index_mut` or
/// `index_view_mut` bound.
auto checker::infer_bound_index_mut(const ast::index_expr &index,
                                    type_id object, type_id key,
                                    source_span span) -> type_id {
  const auto facts = facts_of(object);
  for (const auto &[trait, name] : {std::pair{"index_mut", "at_mut"},
                                    std::pair{"index_view_mut", "view_mut"}}) {
    const auto *fact = index_fact(facts, trait, key);
    if (fact == nullptr) {
      continue;
    }
    if (auto record =
            bound_method_call(object, *fact, name, index.object.get())) {
      session_.places_[&index].at_mut = *std::move(record);
    }
    record_operand_lending(*index.object, object);
    defer_to_instances(
        index, [this, &index, object, key](instance_subst &subst) -> void {
          const auto target = strip_refs(substitute_type(object, subst));
          const auto entry = session_.types_.entry(target); // copy
          record_index_mut_dispatch(*clone_of(subst, &index), target, entry,
                                    substitute_type(key, subst));
        });
    return mutable_index_type(object, trait, key);
  }
  const auto other = std::ranges::find_if(facts, [&](const type_fact &held) {
    return held.trait == standard_trait("index_mut") ||
           held.trait == standard_trait("index_view_mut");
  });
  if (other != facts.end()) {
    return report_bound_index_key(index, object, key, *other);
  }
  const auto shown = session_.types_.display(object);
  error_with_help(span, std::format("cannot change `{}[...]` in place", shown),
                  "no bound allows borrowing an element mutably",
                  std::format("Bound `{}` by the trait `index_mut[{}]`.", shown,
                              session_.types_.display(key)));
  return k_error_type;
}

/// The write half: `v[i] = x` on a user receiver, against `index_set`.
///
/// Reported separately from `index` so a type that supports reads but not
/// writes gets told *that*, rather than "not indexable" — which would be
/// false, and would send the user looking at their working `v[i]` reads.
/// `signature_params` for a method looked up from outside its own impl,
/// with that impl's associated-type bindings reinstated — the parameter
/// counterpart of `resolve_operator_return_type`, and needed for the same
/// reason: `set_at`'s `value: self.output` resolves to `unknown` without
/// them.
auto checker::resolve_impl_param_types(type_id target,
                                       std::string_view trait_name,
                                       const method_entry &method)
    -> std::vector<fn_param_info> {
  const auto target_it = session_.impl_assoc_types_.find(target);
  const auto trait_it = target_it == session_.impl_assoc_types_.end()
                            ? decltype(target_it->second.end()){}
                            : target_it->second.find(std::string(trait_name));
  if (target_it == session_.impl_assoc_types_.end() ||
      trait_it == target_it->second.end()) {
    return signature_params(*method.decl, method.owner, false);
  }
  const auto saved_assoc = function_.self_assoc_types_;
  function_.self_assoc_types_ = trait_it->second;
  auto result = signature_params(*method.decl, method.owner, false);
  function_.self_assoc_types_ = saved_assoc;
  return result;
}

auto checker::require_index_set_trait(const ast::index_expr &index,
                                      type_id object, const type_entry &entry,
                                      type_id key) -> type_id {
  const auto target = strip_refs(object);
  if (!type_has_trait(entry, "index_set")) {
    const auto reads = type_has_trait(entry, "index");
    error_with_help(
        index.span,
        std::format("cannot assign to `{}[...]`",
                    session_.types_.display(target)),
        reads ? std::format("`{}` can be read at an index but not written",
                            session_.types_.display(target))
              : std::format("this is a `{}`, which has no `index_set` impl",
                            session_.types_.display(target)),
        std::format(
            "Writing through `[...]` is a separate capability from "
            "reading it. Add:\n\n    impl index_set[usize] for {}:\n"
            "        type output = ...\n"
            "        def set_at(mut self, i: usize, value: ...) -> unit:\n"
            "            ...",
            entry.name));
    return k_error_type;
  }
  const auto *method = find_method(entry, "set_at", target,
                                   index_key_filter(target, "index_set", key));
  const auto *any =
      method != nullptr ? method : find_method(entry, "set_at", target);
  if (any == nullptr || any->decl->params.empty() ||
      param_name_of(any->decl->params.front()) != "self") {
    return k_unknown_type;
  }
  if (method == nullptr) {
    check_index_key(index, target, "index_set", *any, key);
    return k_error_type;
  }
  dispatch_index_when_settled(&place_record::set_at, index, *method,
                              target, "index_set");
  // The assigned value's expected type is `set_at`'s `value` parameter,
  // which is `self.output` in the trait and only resolves under the
  // impl's associated-type bindings.
  const auto trait_key = parameterized_trait_key(
      "index_set", resolve_index_key_type(target, "index_set", *method));
  auto params = resolve_impl_param_types(target, trait_key, *method);
  if (params.size() < 2) {
    return k_unknown_type;
  }
  // Same generic-impl substitution the read half needs — `value:
  // self.output` is `T` until the receiver's arguments are applied.
  auto bindings = param_subst{};
  match_params(method->impl_target_pattern, target, bindings);
  // A receiver whose elements are still open (`list[?a]`) has no impl
  // bindings of its own to resolve `self.output` under, so it reads as
  // `_`; the pattern's `T`, substituted, is the element leaf itself — the
  // thing the assigned value is about to say.
  const auto declared = params.back().type;
  if (!mentions_type_param(declared) && !session_.types_.is_unknown(declared)) {
    return declared;
  }
  auto pattern_params =
      resolve_impl_param_types(method->impl_target_pattern, trait_key, *method);
  if (pattern_params.size() >= 2 &&
      session_.types_.is_unknown(pattern_params.back().type) &&
      method->block_type_params != nullptr) {
    // `value: T` written directly, which only resolves with the impl
    // block's own parameters in scope — the same two-step
    // `resolve_index_output` takes for `at`'s result.
    pattern_params = signature_params(*method->decl, method->owner, false,
                                      method->block_type_params);
  }
  return pattern_params.size() >= 2
             ? substitute_solved(pattern_params.back().type, bindings)
             : declared;
}

/// The type to infer an index key *against*. `usize` for an ordinary
/// index, `range[usize]` when the key is written as a range — indices are
/// `usize` either way, and saying so on both bounds is what keeps `v[0..n]`
/// from typing as `range[int32]` off its bare left literal.
auto checker::expected_index_key(const ast::index_expr &index) -> type_id {
  const auto usize = session_.types_.builtin("usize");
  if (index.index == nullptr ||
      index.index->kind != ast::node_kind::binary_expr) {
    return usize;
  }
  const auto &binary = ast::cast<const ast::binary_expr>(*index.index);
  return binary.op == ast::binary_op::range ||
                 binary.op == ast::binary_op::range_inclusive
             ? resolve_range_type(usize)
             : usize;
}

/// Whether `field`, already checked, reads a field its receiver's struct
/// declares, rather than naming a method.
auto checker::reads_struct_field(const ast::field_expr &field) -> bool {
  const auto found = session_.node_types_.find(field.object.get());
  if (found == session_.node_types_.end()) {
    return false;
  }
  const auto &receiver =
      session_.types_.entry(strip_refs(settle(found->second)));
  return receiver.kind == type_kind::struct_kind &&
         struct_field_type(receiver, field.field_name).has_value();
}

/// The bound among `facts` that is the standard `trait` at this key.
auto checker::index_fact(const std::vector<type_fact> &facts,
                         std::string_view trait, type_id key)
    -> const type_fact * {
  const auto found = std::ranges::find_if(facts, [&](const type_fact &fact) {
    return fact.trait == standard_trait(trait) && fact.args.size() == 1 &&
           settle(fact.args.front()) == key;
  });
  return found != facts.end() ? &*found : nullptr;
}

/// Reports a key that `bound`, the indexing bound on `object`, does not take.
auto checker::report_bound_index_key(const ast::index_expr &index,
                                     type_id object, type_id key,
                                     const type_fact &bound) -> type_id {
  if (session_.types_.is_unknown(key)) {
    return k_unknown_type;
  }
  const auto shown = session_.types_.display(object);
  error_with_help(
      index.index != nullptr ? index.index->span : index.span,
      std::format("cannot index `{}` with `{}`", shown,
                  session_.types_.display(key)),
      std::format("`{}` is bounded by `{}`", shown, display_fact(bound)),
      std::format("Use an index of the type the bound names, or add the "
                  "bound `{}[{}]` to `{}`.",
                  bound.trait->name, session_.types_.display(key), shown));
  return k_error_type;
}

/// `xs[i] = v` on a type parameter bounded by `index_set`: a call of
/// `set_at` through the bound. Gives the type `v` must have.
auto checker::infer_bound_index_set(const ast::index_expr &index,
                                    type_id object, type_id key) -> type_id {
  const auto facts = facts_of(object);
  const auto *fact = index_fact(facts, "index_set", key);
  if (fact == nullptr) {
    const auto other = std::ranges::find_if(facts, [&](const type_fact &held) {
      return held.trait == standard_trait("index_set");
    });
    if (other != facts.end()) {
      return report_bound_index_key(index, object, key, *other);
    }
    const auto shown = session_.types_.display(object);
    error_with_help(index.span,
                    std::format("cannot assign to `{}[...]`", shown),
                    "no bound allows writing an element",
                    std::format("Bound `{}` by the trait `index_set[{}]`.",
                                shown, session_.types_.display(key)));
    return k_error_type;
  }
  if (auto record =
          bound_method_call(object, *fact, "set_at", index.object.get())) {
    session_.places_[&index].set_at = *std::move(record);
  }
  record_operand_lending(*index.object, object);
  defer_to_instances(
      index, [this, &index, object, key](instance_subst &subst) -> void {
        const auto target = strip_refs(substitute_type(object, subst));
        const auto entry = session_.types_.entry(target); // copy
        (void)require_index_set_trait(*clone_of(subst, &index), target, entry,
                                      substitute_type(key, subst));
      });
  return project(object, *fact->trait, fact->args, "output");
}

/// `xs[i]` on a type parameter bounded by `index`: the bound's `output`,
/// read by a call of `index_at` or `at_ref` through the bound. None when no
/// bound is an indexing trait.
auto checker::infer_bound_index(const ast::index_expr &index, type_id object,
                                type_id key,
                                const std::vector<type_fact> &facts)
    -> std::optional<type_id> {
  const auto *by_value = index_fact(facts, "index", key);
  if (by_value == nullptr) {
    const auto other = std::ranges::find_if(facts, [&](const type_fact &fact) {
      return fact.trait == standard_trait("index");
    });
    if (other == facts.end()) {
      return std::nullopt;
    }
    return report_bound_index_key(index, object, key, *other);
  }
  const auto output =
      project(object, *by_value->trait, by_value->args, "output");
  const auto *by_ref = index_fact(facts, "index_ref", key);
  if (!value_is_copy(output) && by_ref == nullptr) {
    // `index_at` hands back a value, which for `list` is a second copy of the
    // bits of an element the list still owns.
    const auto shown = session_.types_.display(object);
    error_with_help(
        index.span,
        std::format("cannot read `{}[...]` out of `{}`", shown, shown),
        std::format("`{}` may not be `copy`", session_.types_.display(output)),
        std::format("Say that the element is copied, with `where "
                    "{}.output: copy`, or bound `{}` by `index_ref[{}]` to "
                    "borrow the element.",
                    shown, shown, session_.types_.display(key)));
    return k_error_type;
  }
  if (auto record = bound_method_call(object, *by_value, "index_at",
                                      index.object.get())) {
    session_.places_[&index].index_at = *std::move(record);
  }
  if (by_ref != nullptr) {
    if (auto record =
            bound_method_call(object, *by_ref, "at_ref", index.object.get())) {
      session_.places_[&index].at_ref = *std::move(record);
    }
  }
  if (const auto *by_mut = index_fact(facts, "index_mut", key)) {
    if (auto record =
            bound_method_call(object, *by_mut, "at_mut", index.object.get())) {
      session_.places_[&index].at_mut = *std::move(record);
    }
  }
  record_operand_lending(*index.object, object);
  defer_to_instances(
      index, [this, &index, object, key](instance_subst &subst) -> void {
        const auto target = strip_refs(substitute_type(object, subst));
        const auto entry = session_.types_.entry(target); // copy
        (void)require_index_trait(*clone_of(subst, &index), target, entry,
                                  substitute_type(key, subst));
      });
  return output;
}

auto checker::infer_index(const ast::index_expr &index) -> type_id {
  if (index.object == nullptr) {
    return k_unknown_type;
  }

  // `size_of[usize]` / `index[n]` — generic instantiation, not indexing.
  if (index.object->kind == ast::node_kind::ident_expr &&
      ident_names_callable_decl(
          ast::cast<const ast::ident_expr>(*index.object))) {
    // A bare identifier naming an in-scope generic parameter (e.g. `T` in
    // `size_of[T]()` inside a concept/generic bound) or a real declared
    // type (e.g. `point` in a compile-time generic call like
    // `derive_show[point]()`) is a type argument, not a value reference —
    // skip ordinary name resolution so it doesn't spuriously report
    // "undefined name".
    const auto is_type_argument =
        index.index != nullptr &&
        index.index->kind == ast::node_kind::ident_expr &&
        (lookup_type_param(ast::cast<const ast::ident_expr>(*index.index).name)
             .has_value() ||
         find_type_decl_by_name(
             ast::cast<const ast::ident_expr>(*index.index).name)
             .has_value());
    if (index.index != nullptr && !is_type_argument) {
      infer_expr(*index.index, k_unknown_type);
    }
    return k_unknown_type;
  }

  // Settled, like every other dispatch site reads its receiver. `var xs =
  // []` records `xs` as `list[?a]` and a later `xs.push(7)` solves `?a`
  // into the leaf store — not into the recorded `type_id`, which stays
  // `list[?a]`. Without this the `index` impl is chosen against a
  // variable, the program type-checks, and lowering is handed a node with
  // no concrete type (`codegen_stress/093`).
  const auto object_have = infer_expr(*index.object, k_unknown_type);
  // A builtin sequence's element or range is read through the object's
  // references.
  record_through(*index.object, object_have);
  const auto object = demand_shape(base_shape(object_have));
  const auto &entry = session_.types_.entry(object);
  const auto key =
      index.index != nullptr
          ? strip_refs(infer_expr(*index.index, expected_index_key(index)))
          : k_unknown_type;
  // An index written as a literal is a number whatever its width, which is
  // all the check below asks of it.
  const auto key_open = has_open_shape(key) && !leaf_ctxt_.is_open_number(key);
  if (has_open_shape(object) || key_open) {
    return infer_when_known(index, "this element", key_open ? key : object,
                            known_enough::shape,
                            {index.object.get(), index.index.get()});
  }
  if (key == k_error_type) {
    return k_error_type;
  }
  check_index_in_bounds(index, object, key);
  const auto key_is_range = is_range_type(key);

  const auto key_span = index.index != nullptr ? index.index->span : index.span;
  // A built-in sequence takes its bounds from the range written in the
  // brackets.
  const auto *written = ast::as<const ast::binary_expr>(index.index.get());
  const auto holds_range = key_is_range && written == nullptr;
  const auto require_integer_key = [&] -> void {
    if (!key_is_range && !session_.types_.is_unknown(key) &&
        !session_.types_.is_integer(key) && !leaf_ctxt_.is_open_number(key)) {
      error(key_span,
            std::format("index must be an integer type, found `{}`",
                        session_.types_.display(key)),
            "expected an integer index");
      return;
    }
    // Every built-in sequence counts its elements in `usize`, as `std.list`'s
    // `index[usize]` does.
    const auto usize = session_.types_.builtin("usize");
    const auto used = base_shape(
        key_is_range ? range_element_type(key).value_or(k_unknown_type) : key);
    if (leaf_ctxt_.is_open_number(used)) {
      solve_leaves(usize, used);
      return;
    }
    if (session_.types_.is_unknown(used) || used == usize) {
      return;
    }
    error_with_help(key_span,
                    std::format("cannot index `{}` with `{}`",
                                session_.types_.display(object),
                                session_.types_.display(key)),
                    std::format("expected {} of type `usize`",
                                key_is_range ? "bounds" : "an index"),
                    key_is_range
                        ? std::string("Convert each bound, like `(i as "
                                      "usize)..(j as usize)`.")
                        : std::string("Convert the index, like `xs[i as "
                                      "usize]`."));
  };

  switch (entry.kind) {
  // `p[i]` on a raw `*T`/`*mut T`: the pointer *is* the data block, so
  // this is a bare load at `p + i * size_of[T]()` with no length to check
  // against -- exactly the unchecked access the `machine` layer exists to
  // permit (spec/specification/03-advanced/38-machine-layer.md). It is
  // also the read/write half of pointer arithmetic: `p[0]` is `*p`, and
  // `&p[i]` is `p + i`.
  case type_kind::ptr_kind:
    require_machine_context(index.span, "indexing a raw pointer");
    require_integer_key();
    if (key_is_range) {
      error(index.span, "a raw pointer cannot be range-indexed",
            "no length is known for a raw pointer");
      return k_error_type;
    }
    return entry.result;
  case type_kind::array_kind:
    require_integer_key();
    if (holds_range) {
      report_unbuilt(core::unbuilt::range_value_index, key_span);
    }
    return key_is_range
               ? session_.types_.builtin_generic("slice", {entry.result})
               : entry.result;
  case type_kind::builtin_generic_kind: {
    if (entry.name == "uninit") {
      // `buf[i]` on a `uninit[T, N]`: bounds-checked against `N` (a
      // compile-time constant, so the check costs nothing at run time),
      // but saying nothing about whether slot `i` holds a valid `T` --
      // that is the guarantee the type deliberately does not make.
      require_integer_key();
      if (key_is_range) {
        error(index.span, "a `uninit[T, N]` buffer cannot be range-indexed",
              "no slot is known to hold a valid value");
        return k_error_type;
      }
      return entry.args.empty() ? k_unknown_type : entry.args[0];
    }
    if (entry.name == "slice" || entry.name == "slice_mut") {
      require_integer_key();
      const auto element = entry.args.empty() ? k_unknown_type : entry.args[0];
      // A range-sliced `slice_mut` stays a `slice_mut` (a sub-view of a
      // mutable slice is still mutable) — `slice` range-slices to a plain
      // (immutable) `slice`, same as before.
      if (key_is_range) {
        if (holds_range) {
          report_unbuilt(core::unbuilt::range_value_index, key_span);
        }
        return session_.types_.builtin_generic(
            entry.name == "slice_mut" ? "slice_mut" : "slice", {element});
      }
      return element;
    }
    return k_unknown_type;
  }
  case type_kind::builtin_kind: {
    if (entry.name == "str") {
      require_integer_key();
      if (holds_range) {
        report_unbuilt(core::unbuilt::range_value_index, key_span);
      }
      // A range slice of a `str` is a `str`; a single scalar index yields
      // the `byte` at that position in the UTF-8 backing bytes (mirroring
      // `slice[byte]`, which the `builtin_generic_kind` arm below already
      // element-indexes to `byte`).
      return key_is_range ? object : session_.types_.builtin("byte");
    }
    if (session_.types_.is_numeric(object) ||
        session_.types_.is_boolean(object)) {
      error(index.span,
            std::format("cannot index a value of type `{}`",
                        session_.types_.display(object)),
            "not an indexable value");
      return k_error_type;
    }
    return k_unknown_type;
  }
  // A user type is indexable exactly when it says so, by implementing
  // `std.traits.index` — see `require_index_trait`.
  case type_kind::struct_kind:
  case type_kind::sum_kind:
  case type_kind::opaque_kind:
    return require_index_trait(index, object, entry, key);
  case type_kind::fn_kind:
    // `v.take[8]()`: the parser reads a number in brackets as an index, so a
    // method's value argument arrives here with the method as the object.
    if (const auto *field = ast::as<const ast::field_expr>(index.object.get());
        field != nullptr && field->object != nullptr &&
        !tuple_index_of(field->field_name).has_value() &&
        !reads_struct_field(*field)) {
      error_with_help(
          index.span,
          std::format("the method `{}` cannot be given a number in brackets yet",
                      field->field_name),
          "a compile-time value argument",
          "The compiler reads only types in a method call's brackets. Take "
          "the number as an ordinary parameter, or make this a free function, "
          "whose brackets can hold one.");
      return k_error_type;
    }
    error_with_help(index.span,
                    std::format("cannot index a value of type `{}`",
                                session_.types_.display(object)),
                    "a function has no elements",
                    "To call it, write its arguments in parentheses. A function "
                    "value's type is already settled, so it takes no type "
                    "arguments in brackets.");
    return k_error_type;
  case type_kind::tuple_kind:
    error_with_help(index.span,
                    std::format("cannot index a value of type `{}`",
                                session_.types_.display(demand(object))),
                    "a tuple's elements can have different types",
                    "Select an element by its position, like `.0`.");
    return k_error_type;
  case type_kind::type_param_kind: {
    const auto facts = facts_of(object);
    if (!is_rigid_param(object)) {
      return k_unknown_type;
    }
    if (const auto element = infer_bound_index(index, object, key, facts)) {
      return *element;
    }
    const auto shown = session_.types_.display(object);
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("cannot index a value of type `{}`", shown),
                   file_.file_id_);
    diag.with_label(index.span, "no bound allows an index");
    diag.with_note(facts_note(shown, facts));
    diag.with_help(std::format("Take the collection itself, such as a "
                               "`&list[{}]`, or bound `{}` by the trait "
                               "`index`.",
                               shown, shown));
    emit_diag(diag);
    mark_error();
    return k_error_type;
  }
  default:
    return k_unknown_type;
  }
}

/// `trait[args]` as a reader would write it.
auto checker::display_fact(const type_fact &fact) -> std::string {
  auto out = fact.trait->name;
  if (!fact.args.empty()) {
    out += '[';
    for (size_t i = 0; i < fact.args.size(); ++i) {
      if (i != 0) {
        out += ", ";
      }
      out += session_.types_.display(fact.args[i]);
    }
    out += ']';
  }
  return out;
}

} // namespace cinder::semantic::detail
