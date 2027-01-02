#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

// ==========================================================================
//  Const-generic monomorphization
//  (`spec/dependent-types-design.md` §3.1, `spec/dependent-types-
//   implementation-plan.md` phase 1)
//
//  A value parameter is a compile-time argument with no runtime existence:
//  `def get[n: usize](v: array[int32, n], i: index[n])` is passed a `v` and
//  an `i`, never an `n`. Everything in the body that *mentions* `n` — the
//  array's length, the refinement's bound, the check an `index[n].try_from`
//  compiles into — therefore has nothing to compile against while `n` is
//  still a symbol.
//
//  So the template is never lowered. Instead, each call site whose arguments
//  pin `n` down to a constant (`match_value_params`, already run to check
//  the arguments) gets an *instance*: the declaration cloned, re-checked
//  with `n` bound to that constant, and named `get$3`. Instances are shared
//  per constant tuple, so a call in a loop compiles one of them.
// ==========================================================================

/// Whether `decl` is generic over compile-time *values* only — the case
/// that monomorphizes here — generic over compile-time *values*
/// (`[n: usize]`), over *types* (`[T]`), or over both at once
/// (`[n: usize, T]`). All three are one case: a template with no compiled
/// form of its own, whose every parameter one call pins down to a constant
/// or a concrete type, yielding an instance that is what actually gets
/// lowered.
auto checker::is_generic_template(const ast::func_decl &decl) -> bool {
  return !decl.type_params.empty() &&
         std::ranges::all_of(decl.type_params, [](const auto &param) -> bool {
           return !param.name.empty();
         });
}

/// Whether `decl` is a module-level free function of `owner` — the shape
/// instances are lowered as by their bare name (`hir::lower_module`). A
/// *method* is instantiated too, but through the receiver-call path, which
/// prefixes its impl target into the instance name (`vec::at$3`).
auto checker::is_free_function(const ast::func_decl &decl,
                               const module_members *owner) const -> bool {
  return owner != nullptr && owner->function_of(decl) != nullptr;
}

/// One parameter's answer, appended to `solution` in declaration order.
auto checker::bind_generic_constant(generic_solution &solution,
                                    const ast::type_param &param,
                                    type_id underlying, int64_t constant)
    -> void {
  solution.const_slots.emplace(
      param.name,
      session_.types_.const_value(underlying, static_cast<uint64_t>(constant)));
  solution.values.emplace(param.name, constant);
  // A negative constant spells its minus as `m` (`shift$m1`), keeping the
  // name to characters every backend's symbol table accepts.
  solution.suffix += constant < 0 ? std::format("$m{}", -constant)
                                  : std::format("${}", constant);
}

/// A solution's answers keyed by the parameters of `params` they answer —
/// the substitution form of the scope `generic_solution` carries by name.
auto checker::solution_subst(const std::vector<ast::type_param> &params,
                             const generic_solution &solution) -> param_subst {
  auto subst = param_subst{};
  for (const auto &param : params) {
    if (param.name.empty()) {
      continue;
    }
    const auto &slots =
        param.is_value_param ? solution.const_slots : solution.type_slots;
    if (const auto found = slots.find(param.name); found != slots.end()) {
      subst.emplace(param_id(param), found->second);
    } else if (const auto other = solution.type_slots.find(param.name);
               other != solution.type_slots.end()) {
      subst.emplace(param_id(param), other->second);
    }
  }
  return subst;
}

auto checker::bind_generic_type(generic_solution &solution,
                                const ast::type_param &param, type_id solved)
    -> void {
  solution.type_slots.emplace(param.name, solved);
  solution.suffix += std::format("${}", mangle_type_for_instance(solved));
}

/// How to describe, in a diagnostic, what a copy of `decl` is made *per* —
/// read off the template's own parameters so a mixed template says both.
auto checker::instance_cardinality(const ast::func_decl &decl)
    -> std::string_view {
  const auto has_value =
      std::ranges::any_of(decl.type_params, [](const auto &param) -> bool {
        return param.is_value_param;
      });
  const auto has_type =
      std::ranges::any_of(decl.type_params, [](const auto &param) -> bool {
        return !param.is_value_param;
      });
  if (has_value && has_type) {
    return "one per combination of constant and concrete type";
  }
  return has_value ? "one per constant" : "one per concrete type";
}

auto checker::instantiation_depth() const -> size_t {
  return static_cast<size_t>(std::ranges::count(
      session_.instantiation_sites_, false, &instantiation_frame::lambda_use));
}

auto checker::clone_for_instance(const ast::func_decl &decl,
                                 const module_members *owner,
                                 std::optional<file_id_type> decl_file,
                                 const std::string &name,
                                 const std::vector<type_id> *param_types)
    -> std::expected<instance_clone, ast::clone_error> {
  auto pairs = std::make_shared<ast::clone_map>();
  auto cloned = ast::clone_func_decl(decl, pairs.get());
  if (!cloned.has_value()) {
    return std::unexpected(std::move(cloned.error()));
  }
  copy_projection_sites(*pairs);
  if (decl.return_type != nullptr) {
    ast::walk(*decl.return_type, [&](const ast::node &part) -> bool {
      if (const auto *written = ast::as<const ast::existential_type>(&part)) {
        cache_.existential_originals_.emplace(
            static_cast<const ast::existential_type *>(pairs->at(written)),
            written);
      }
      return true;
    });
  }
  const auto *instance = cloned->get();
  (*cloned)->name = function_name(
      *instance, owner != nullptr ? std::string_view(owner->module_name) : "",
      name);
  session_.synthesized_decls_.push_back(std::move(*cloned));
  // A compile-time call into the instance runs where its template was
  // declared (`function_owner`), not where it was instantiated.
  if (owner != nullptr) {
    cache_.function_owners_.emplace(
        instance, std::pair{owner, decl_file.value_or(file_.file_id_)});
  }
  // An instance of a function with unannotated parameters is checked
  // against the types its call chose, not against leaves: seeding
  // `param_types_for`'s cache is all that takes.
  if (param_types != nullptr) {
    cache_.inferred_param_types_[instance] = *param_types;
    cache_.never_probe_.insert(instance);
  }
  return instance_clone{.decl = instance, .pairs = std::move(pairs)};
}

/// What an instance of `decl` is made for, one text per parameter in the
/// order they are written: those of its block, its own, then each parameter
/// with no type, whose type the call gives.
auto checker::instance_answers(
    const ast::func_decl &decl, const generic_solution &solution,
    const type_scope *fixed_type_params,
    const std::vector<ast::type_param> *block_type_params,
    const std::vector<type_id> *param_types) -> std::vector<std::string> {
  auto answers = std::vector<std::string>{};
  const auto shown = [&](type_id type) -> std::string {
    constexpr auto k_longest = std::size_t{100};
    const auto text = session_.types_.display(type);
    return text.size() <= k_longest
               ? text
               : std::format("{}...", text.substr(0, k_longest));
  };
  const auto add = [&](const ast::type_param &param,
                       std::initializer_list<const type_scope *> scopes) -> void {
    for (const auto *scope : scopes) {
      if (scope == nullptr) {
        continue;
      }
      if (const auto found = scope->find(param.name); found != scope->end()) {
        answers.push_back(
            std::format("`{}` = `{}`", param.name, shown(found->second)));
        return;
      }
    }
  };
  if (block_type_params != nullptr) {
    for (const auto &param : *block_type_params) {
      add(param, {fixed_type_params, &solution.const_slots,
                  &solution.type_slots});
    }
  }
  for (const auto &param : decl.type_params) {
    add(param, {&solution.const_slots, &solution.type_slots});
  }
  if (param_types != nullptr) {
    for (const auto &[param, type] : std::views::zip(decl.params, *param_types)) {
      const auto *named = ast::as<const ast::binding_pattern>(param.pattern.get());
      // `self` has no type to write, and its block says it.
      if (param.type_annotation == nullptr && named != nullptr &&
          named->name != "self") {
        answers.push_back(std::format("`{}: {}`", named->name, shown(type)));
      }
    }
  }
  return answers;
}

/// Clones and names a generic instance, and queues its body to be checked.
///
/// The elaboration split cuts this function in half. The
/// clone is still made here and the pointer still returned here, so every
/// caller keeps getting a real declaration to record in its dispatch map
/// exactly as before. What moved is the *checking* of the cloned body,
/// which now happens in `flush_pending_instances` after the walk.
///
/// That split is the enabling move for everything after it. Checking an
/// instance body in the middle of the expression that asked for it is what
/// forces every type to be final the instant it is first observed, which is
/// the structural reason the checker grew 28 `unify_rigid` sites and four
/// solvers. Nothing is deferred *type*-wise yet — the instance's signature
/// is the template's, substituted, and no caller reads anything else off
/// the returned pointer — so this step is behavior-preserving, and the
/// phase 0 snapshot is what says so.
auto checker::find_or_check_generic_instance(
    const ast::node &call, const ast::func_decl &decl,
    const module_members *owner, std::optional<file_id_type> decl_file,
    const generic_solution &solution, const std::string &name,
    const type_scope *fixed_type_params, type_id self_type,
    const std::vector<ast::type_param> *block_type_params,
    const std::vector<type_id> *param_types) -> const ast::func_decl * {
  // A template names no instance of anything written in its own
  // parameters: `list::push$list_T_` is a function no backend can compile.
  // Each of the template's instances asks again with its own answers
  // (`defer_to_instances`).
  if (function_.current_template_ != nullptr &&
      (solution_mentions_template_param(solution) ||
       (fixed_type_params != nullptr &&
        std::ranges::any_of(*fixed_type_params,
                            [&](const auto &slot) -> auto {
                              return mentions_template_param(slot.second);
                            })) ||
       mentions_template_param(self_type))) {
    return nullptr;
  }
  const auto key = instance_key(decl, name, solution, fixed_type_params,
                                self_type, param_types);
  if (const auto found = session_.hk_instance_cache_.find(key);
      found != session_.hk_instance_cache_.end()) {
    return found->second;
  }

  // A copy asks for the next one, so an endless chain shows as a deep one. The
  // name is limited too: a type that doubles in each copy (`(x, x)`) is out
  // of hand long before the chain is.
  static constexpr size_t k_max_instantiation_depth = 32;
  static constexpr size_t k_max_instance_name = 32768;
  if (instantiation_depth() >= k_max_instantiation_depth ||
      name.size() > k_max_instance_name) {
    error_with_help(
        call.span, std::format("`{}` instantiates itself endlessly", decl.name),
        "generic instantiation is too deep",
        std::format("The compiler makes a copy of `{0}` for each set of types "
                    "and constants it is called with. Here each copy asks for "
                    "another one, as when `f[n]` calls `f[n + 1]`, or when a "
                    "function given `x` calls itself with `(x, 1)`. Call it "
                    "with the same types and constants again, or end the "
                    "chain with a `static if`.",
                    decl.name));
    return nullptr;
  }

  auto cloned = clone_for_instance(decl, owner, decl_file, name, param_types);
  if (!cloned.has_value()) {
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("cannot compile `{}` for this call: its body "
                               "uses a construct generic instantiation "
                               "doesn't support yet",
                               decl.name),
                   file_.file_id_);
    diag.with_label(call.span,
                    std::format("this call needs a compiled copy of `{}`, {}",
                                decl.name, instance_cardinality(decl)));
    diag.children.push_back(
        diagnostic(diagnostic_level::note, cloned.error().message,
                   decl_file.value_or(file_.file_id_))
            .with_label(cloned.error().span, "unsupported here"));
    emit_diag(diag);
    mark_error();
    return nullptr;
  }
  const auto *instance = cloned->decl;
  session_.hk_instance_cache_.emplace(key, instance);

  // Recorded against the *caller's* file — the whole point of the note is
  // to name a line the user actually wrote, and by flush time `file_.file_id_`
  // is somewhere else entirely.
  auto frame = instantiation_frame{.call_span = call.span,
                                   .call_file = file_.file_id_,
                                   .name = decl.name,
                                   .answers = instance_answers(
                                       decl, solution, fixed_type_params,
                                       block_type_params, param_types)};
  if (const auto solved = session_.expected_solved_params_.find(&call);
      solved != session_.expected_solved_params_.end()) {
    frame.context_solutions = solved->second;
  }
  // This instance is the program's, whatever asked for it first, so it
  // reports for itself.
  auto sites = session_.instantiation_sites_;
  std::erase_if(sites, [](const instantiation_frame &site) -> bool {
    return site.symbolic != nullptr;
  });
  sites.push_back(std::move(frame));

  session_.instance_sites_.emplace(instance, sites);

  auto queued = pending_instance{
      .instance = instance,
      .tmpl = &decl,
      .owner = owner,
      .decl_file = decl_file,
      .solution = solution,
      .fixed_type_params =
          fixed_type_params != nullptr && !fixed_type_params->empty()
              ? std::optional(*fixed_type_params)
              : std::nullopt,
      .self_type = self_type,
      .block_type_params = block_type_params,
      .sites = std::move(sites),
      .enclosing_type_params = function_.type_params_,
      .clone_pairs = std::move(cloned->pairs),
      .open_params = param_types != nullptr};

  // A compile-time-only function is the one thing that cannot wait. Its
  // body is not code to compile later; it is the answer to a call being
  // checked right now, and the fold that consumes it happens in this very
  // expression. Deferring it leaves the call unfolded, and it reaches the
  // backends as a call to a function no module compiles — which is how
  // `is_signed_integer$int32` turned up missing the first time this split
  // was tried.
  if (session_.comptime_only_functions_.contains(&decl)) {
    check_instance(queued);
    return instance;
  }

  instances_.request(std::move(queued));
  return instance;
}

/// Checks every queued instance body, including the ones those bodies ask
/// for.
///
/// A worklist rather than a loop over a snapshot of the queue: checking an
/// instance can request further instances (a generic calling a generic),
/// and those must be checked too. Draining until empty is what makes this
/// equivalent to the recursion it replaced.
///
/// Each item restores the checker context captured at its request — module,
/// file, parameter slots, `self`, the enclosing type-parameter scopes, and
/// the instantiation chain its diagnostics are reported under. Restoring
/// the chain is not cosmetic: "instantiated from here, as `biggest$point`"
/// is often the only line in the message that points at code the user
/// wrote.
/// Wires every empty `[]` whose element type is now known, and reports the
/// ones still open.
///
/// Deferred rather than done at the literal, because wiring it there would
/// name `list[?]::from_array` — an instance of a type no value has. Run
/// before `flush_pending_instances`, since wiring requests instances of its
/// own.
///
/// A leaf that is still open is reported *here*, against the literal's own
/// line. That placement is the point: before phase 8 the alternative was a
/// `list[?]` reaching the standard library and being reported from inside
/// `src/std/list.cn`, which is a diagnostic about the compiler's
/// internals for a mistake in the user's own line.
auto checker::flush_leaf_literals() -> void {
  // Everything else first, then the defaults, one at a time. A literal
  // that gets its type from a real constraint must never have been
  // answered by `int32` before that constraint arrived.
  //
  // The failure case is deliberately ignored: `defaulting` is the only
  // kind wired, and its candidate is refused only when the leaf already
  // holds an incompatible solution — in which case the mismatch was
  // reported where the value met the declared type, and this would be a
  // second diagnostic for one mistake.
  (void)leaf_queue_.flush();
  flush_leaf_values();

  auto pending = std::vector<pending_leaf_literal>{};
  pending.swap(pending_leaf_literals_);
  const auto saved_file = file_.file_id_;
  const auto *saved_module = file_.module_;
  const auto *saved_current_template = function_.current_template_;
  for (const auto &leaf : pending) {
    if (!leaf.skip) {
      settle_leaf_literal(leaf);
    }
  }
  file_.file_id_ = saved_file;
  file_.module_ = saved_module;
  function_.current_template_ = saved_current_template;
}

/// Wires one deferred sequence literal to the list its element type now
/// says it is, or reports that nothing ever said. Runs in the literal's own
/// context; the caller restores its own.
auto checker::settle_leaf_literal(const pending_leaf_literal &leaf) -> void {
  const auto element = leaf_ctxt_.zonk(leaf.element);
  const auto held = held_scope{*this, leaf.held};
  file_.file_id_ = leaf.file;
  file_.module_ = leaf.module;
  function_.current_template_ = leaf.current_template;
  if (leaf.literal != nullptr && mentions_type_var(element) &&
      report_lambda_params_open_in(element)) {
    return;
  }
  if (element == leaf.element) {
    reported_elements_.insert(leaf_ctxt_.find(element));
    error_with_help(
        leaf.span, "cannot tell what an empty `[]` is a list of",
        "nothing here ever says what this list holds",
        "An empty `[]` takes its element type from what is later done "
        "with it — a `push`, a return, an argument whose type is "
        "already known. Nothing here pinned it down. Annotate the "
        "binding — `var xs: list[int32] = []` — or start the list with "
        "the elements it should hold.");
    return;
  }
  if (leaf.report_only) {
    return;
  }
  wire_default_list(*leaf.literal, element, leaf.count);
}

/// Records a method call whose receiver is still open, and the obligation
/// that will run it.
///
/// The payload is an index into `pending_method_calls_`; the watches are
/// the receiver's own metavariables, so the call is retried exactly when
/// one of them is solved. Registering it does not check the arguments
/// again — those have already been checked, and are what may solve the
/// receiver in the first place. Only the elaboration waits.
///
/// `binds` is what running `finish` may solve (see `obligation::binds`):
/// empty for a call whose type is already known and only waits to name
/// an instance, `nullopt` when it re-checks code that may solve anything.
auto checker::defer_method_call(std::string_view name, type_id receiver_type,
                                std::optional<std::vector<type_id>> binds,
                                std::function<void(type_id)> finish) -> void {
  wire_leaf_queue();
  auto goal =
      std::format("`{}` on `{}`", name, session_.types_.display(receiver_type));
  const auto payload = pending_method_calls_.size();
  pending_method_calls_.push_back(
      pending_method_call{.finish = std::move(finish),
                          .receiver_type = receiver_type,
                          .goal = goal,
                          .file = file_.file_id_,
                          .module = file_.module_,
                          .current_template = function_.current_template_,
                          .scoped_facts = scoped_facts_,
                          .sites = session_.instantiation_sites_,
                          .probe = held_.probing,
                          .held = held_.id});
  auto watches = std::vector<type_id>{};
  auto seen = std::unordered_set<type_id>{};
  collect_type_vars(receiver_type, watches, seen);
  leaf_queue_.add(infer::obligation{.kind = infer::obligation_kind::method_call,
                                    .watches = std::move(watches),
                                    .binds = std::move(binds),
                                    .goal = std::move(goal),
                                    .why = infer::k_no_cause,
                                    .payload = payload});
}

auto checker::capture_body_context() const -> body_context {
  return body_context{
      .scopes = function_.scopes_,
      .capture_barriers = function_.capture_barriers_,
      .type_params = function_.type_params_,
      .type_param_slots = session_.type_param_slots_,
      .const_param_slots = session_.const_param_slots_,
      .self_type = function_.self_type_,
      .self_assoc_types = function_.self_assoc_types_,
      .default_of = function_.default_of_,
      .facts = function_.facts_,
      .scoped_facts = scoped_facts_,
      .scoped_domains = scoped_domains_,
      .type_name_aliases = function_.type_name_aliases_,
      .enclosing_block_type_params = session_.enclosing_block_type_params_,
      .in_machine_function = function_.in_machine_function_,
      .return_type = function_.return_type_,
      .return_annotated = function_.return_annotated_,
      .exits = function_.try_exits_,
      .in_async = function_.in_async_,
      .async_context = function_.async_context_,
      .task_block_depth = function_.task_block_depth_,
  };
}

/// Trades the body context in place for `context`; calling it again with
/// the same `context` trades back.
auto checker::swap_body_context(body_context &context) -> void {
  std::swap(function_.scopes_, context.scopes);
  std::swap(function_.capture_barriers_, context.capture_barriers);
  std::swap(function_.type_params_, context.type_params);
  std::swap(session_.type_param_slots_, context.type_param_slots);
  std::swap(session_.const_param_slots_, context.const_param_slots);
  std::swap(function_.self_type_, context.self_type);
  std::swap(function_.self_assoc_types_, context.self_assoc_types);
  std::swap(function_.default_of_, context.default_of);
  std::swap(function_.facts_, context.facts);
  std::swap(scoped_facts_, context.scoped_facts);
  std::swap(scoped_domains_, context.scoped_domains);
  std::swap(function_.type_name_aliases_, context.type_name_aliases);
  std::swap(session_.enclosing_block_type_params_,
            context.enclosing_block_type_params);
  std::swap(function_.in_machine_function_, context.in_machine_function);
  std::swap(function_.return_type_, context.return_type);
  std::swap(function_.return_annotated_, context.return_annotated);
  std::swap(function_.try_exits_, context.exits);
  std::swap(function_.in_async_, context.in_async);
  std::swap(function_.async_context_, context.async_context);
  std::swap(function_.task_block_depth_, context.task_block_depth);
}

/// The lambda `let name = <lambda>` binds, when that binding is a generic
/// lambda: no annotation on the `let`, and some parameter without one.
auto checker::generic_lambda_of(const ast::let_stmt &stmt)
    -> const ast::lambda_expr * {
  if (stmt.type_annotation != nullptr || stmt.initializer == nullptr ||
      stmt.pattern == nullptr ||
      stmt.pattern->kind != ast::node_kind::binding_pattern ||
      !stmt.else_body.empty() ||
      ast::cast<const ast::binding_pattern>(*stmt.pattern).is_mut) {
    return nullptr;
  }
  if (const auto function = lambda_function_named(*stmt.initializer)) {
    return &make_function_lambda(*stmt.initializer,
                                 function->decl->params.size());
  }
  const auto *lambda = ast::as<const ast::lambda_expr>(stmt.initializer.get());
  return lambda != nullptr && has_unannotated_param(*lambda) ? lambda : nullptr;
}

auto checker::needs_lambda(const ast::func_decl &decl) -> bool {
  return !decl.type_params.empty() || has_unannotated_params(decl) ||
         decl.modifiers.is_intrinsic;
}

auto checker::lambda_function_named(const ast::expr &expr)
    -> std::optional<callable_lookup> {
  const auto usable =
      [this](const ast::func_decl *decl,
             const module_members *owner) -> std::optional<callable_lookup> {
    if (decl == nullptr || !needs_lambda(*decl) ||
        session_.comptime_only_functions_.contains(decl)) {
      return std::nullopt;
    }
    return callable_lookup{.decl = decl, .owner = owner, .file_id = {}};
  };
  if (const auto *ident = ast::as<const ast::ident_expr>(&expr)) {
    if (is_variant_ident(*ident) || is_local_name(ident->name)) {
      return std::nullopt;
    }
    if (const auto value = find_module_scope_value(ident->name)) {
      return usable(value->function, value->owner);
    }
    if (find_import(ident->name) != nullptr) {
      return std::nullopt;
    }
    const auto found = find_callable_decl(ident->name);
    return found.has_value() ? usable(found->decl, found->owner) : std::nullopt;
  }
  if (const auto path = module_member_path(expr)) {
    const auto found = find_by_path(&module_members::functions, *path);
    return found.has_value() ? usable(found->ref.decl, found->owner)
                             : std::nullopt;
  }
  return std::nullopt;
}

auto checker::module_member_path(const ast::expr &expr)
    -> std::optional<std::vector<std::string>> {
  if (const auto *path = ast::as<const ast::module_path_expr>(&expr)) {
    return path->segments.empty() ||
                   dotted_root_is_value(path->segments.front())
               ? std::nullopt
               : std::optional{path->segments};
  }
  // Before a bracket the parser writes the last part as a field.
  const auto *field = ast::as<const ast::field_expr>(&expr);
  if (field == nullptr || field->object == nullptr) {
    return std::nullopt;
  }
  auto path = qualified_call_root(*field->object);
  if (path.has_value()) {
    path->push_back(field->field_name);
  }
  return path;
}

auto checker::is_local_name(std::string_view name) -> bool {
  return find_value_in_scopes(name).binding != nullptr ||
         capture_barrier_blocking(name) != nullptr;
}

auto checker::infer_bracketed_function(const ast::expr &expr, type_id expected)
    -> std::optional<type_id> {
  auto brackets = explicit_generic_args{};
  const auto *base = explicit_generic_callee(expr, brackets);
  if (base == nullptr) {
    return std::nullopt;
  }
  const auto function = lambda_function_named(*base);
  if (!function.has_value()) {
    const auto *ident = ast::as<const ast::ident_expr>(base);
    if (ident == nullptr || !is_compiler_function_name(ident->name) ||
        is_local_name(ident->name) ||
        find_module_scope_value(ident->name).has_value()) {
      return std::nullopt;
    }
    return infer_function_lambda(expr, ident->name, k_unknown_type, expected);
  }
  // Brackets that answer every parameter the signature names say what the
  // function is by themselves.
  const auto generic =
      generic_call_context{.decl = function->decl, .explicit_args = &brackets};
  auto subst = instance_subst{};
  subst.params = explicit_type_bindings(generic);
  subst.values = explicit_value_bindings(&generic);
  const auto own =
      substitute_type(fn_value_type(*function->decl, function->owner), subst);
  const auto params = session_.types_.entry(own).args; // copy: may intern
  const auto settled =
      brackets.size() == function->decl->type_params.size() &&
      std::ranges::none_of(params, [&](type_id param) -> bool {
        return param == k_unknown_type ||
               std::ranges::any_of(function->decl->type_params,
                                   [&](const auto &open) -> bool {
                                     return mentions(param, param_id(open)) &&
                                            !is_rigid_param(param_id(open));
                                   });
      });
  return infer_function_lambda(
      expr, function->decl->name, own,
      settled ? session_.types_.fn_of(params, k_unknown_type) : expected);
}

auto checker::called_name(const ast::expr &site) -> ast::ptr<ast::expr> {
  const auto name = [&](const std::string &spelling) -> ast::ptr<ast::expr> {
    auto made = ast::make<ast::ident_expr>();
    made->span = site.span;
    made->name = spelling;
    return made;
  };
  auto brackets = explicit_generic_args{};
  const auto *base = explicit_generic_callee(site, brackets);
  const auto path = module_member_path(base != nullptr ? *base : site);
  if (!path.has_value()) {
    // A name, or one with arguments in brackets, copies without fail.
    return std::move(*ast::clone_expr(site));
  }
  auto field = ast::make<ast::field_expr>();
  field->span = site.span;
  field->field_name = path->back();
  if (path->size() == 2) {
    field->object = name(path->front());
  } else {
    auto owner = ast::make<ast::module_path_expr>();
    owner->span = site.span;
    owner->segments.assign(path->begin(), path->end() - 1);
    field->object = std::move(owner);
  }
  if (brackets.empty()) {
    return field;
  }
  auto applied = ast::make<ast::index_expr>();
  applied->span = site.span;
  applied->object = std::move(field);
  for (const auto &arg : brackets) {
    applied->args.push_back(
        ast::call_arg{.span = arg.span,
                      .name = std::nullopt,
                      .value = std::move(*ast::clone_expr(*arg.value))});
  }
  return applied;
}

auto checker::make_function_lambda(const ast::expr &site, size_t arity)
    -> const ast::lambda_expr & {
  if (const auto found = function_lambdas_.find(&site);
      found != function_lambdas_.end()) {
    return *found->second;
  }
  auto lambda = ast::make<ast::lambda_expr>();
  lambda->span = site.span;
  auto call = ast::make<ast::call_expr>();
  call->span = site.span;
  call->callee = called_name(site);
  for (size_t i = 0; i < arity; ++i) {
    // A name no program can write, so the function's own is never hidden.
    const auto name = std::format("<argument {}>", i + 1);
    auto pattern = ast::make<ast::binding_pattern>();
    pattern->span = site.span;
    pattern->name = name;
    auto param = ast::lambda_param{};
    param.span = site.span;
    param.pattern = std::move(pattern);
    lambda->params.push_back(std::move(param));
    auto read = ast::make<ast::ident_expr>();
    // A name's span longer than the name is a variant's (`is_variant_ident`).
    read->span = site.span;
    read->span.end = std::min(
        read->span.end,
        read->span.start + static_cast<decltype(read->span.end)>(name.size()));
    read->name = name;
    auto arg = ast::call_arg{};
    arg.span = site.span;
    arg.value = std::move(read);
    call->args.push_back(std::move(arg));
  }
  lambda->body_expr = std::move(call);
  const auto &made = *lambda;
  synthesized_lambdas_.push_back(std::move(lambda));
  function_lambdas_.insert_or_assign(&site, &made);
  return made;
}

auto checker::infer_function_value(const ast::expr &site,
                                   const ast::func_decl &decl,
                                   const module_members *owner,
                                   type_id expected) -> type_id {
  // A function named as a value can be called by whoever gets it, so naming
  // it takes what calling it does.
  if (owner != nullptr && !file_.sees_private_functions_) {
    if (const auto found = owner->functions.find(decl.name);
        found != owner->functions.end() && found->second.decl == &decl &&
        !check_function_visible(decl, owner->module_name, found->second.file_id,
                                site.span)) {
      return k_error_type;
    }
  }
  if (!needs_lambda(decl) ||
      session_.comptime_only_functions_.contains(&decl)) {
    record_fn_value_reference(
        site, decl, owner != nullptr ? owner->module_name : file_.module_name_);
    return fn_value_type(decl, owner);
  }
  if (decl.type_params.empty() && !has_unannotated_params(decl) &&
      session_.types_.entry(strip_refs(settle(expected))).kind !=
          type_kind::fn_kind) {
    // An intrinsic with one type says what it is itself.
    expected = fn_value_type(decl, owner);
  }
  return infer_function_lambda(site, decl.name, fn_value_type(decl, owner),
                               expected);
}

auto checker::infer_function_lambda(const ast::expr &site,
                                    std::string_view name, type_id own,
                                    type_id expected) -> type_id {
  const auto wanted = strip_refs(settle(expected));
  if (const auto &entry = session_.types_.entry(wanted);
      entry.kind == type_kind::fn_kind) {
    const auto arity = entry.args.size();
    // A default value is a call's, so a function type counts every parameter.
    if (own != k_unknown_type &&
        session_.types_.entry(own).args.size() != arity) {
      error(site.span,
            std::format("type mismatch: expected `{}`, found `{}`",
                        session_.types_.display(wanted),
                        session_.types_.display(own)),
            std::format("`{}` takes {} argument(s), not {}", name,
                        session_.types_.entry(own).args.size(), arity));
      return k_error_type;
    }
    return infer_expr(make_function_lambda(site, arity), wanted);
  }
  error_with_help(
      site.span,
      std::format("cannot tell which type of `{}` is meant here", name),
      "used as a value, not called",
      std::format("`{}` is compiled for the types of each call, so as a value "
                  "it needs one function type, and nothing here says which. "
                  "Use it where a function type is expected, bind it with "
                  "`let` and call it by that name, or write a lambda with "
                  "annotated parameters, such as `(x: int32) => {}(x)`.",
                  name, name));
  return k_error_type;
}

auto checker::has_unannotated_param(const ast::lambda_expr &lambda) -> bool {
  return std::ranges::any_of(lambda.params,
                             [](const ast::lambda_param &param) -> bool {
                               return param.type_annotation == nullptr;
                             });
}

/// A mutable binding initialized with a lambda whose parameter has no
/// annotation and nothing to infer one from. A generic lambda is a family
/// of closures, one per use, and assigning to such a binding would have
/// to replace all of them at once, so only `let` may bind one.
auto checker::report_mutable_generic_lambda(const ast::expr *initializer,
                                            bool annotated,
                                            std::string_view name) -> bool {
  if (annotated || initializer == nullptr ||
      initializer->kind != ast::node_kind::lambda_expr ||
      !has_unannotated_param(ast::cast<const ast::lambda_expr>(*initializer))) {
    return false;
  }
  error_with_help(
      initializer->span,
      std::format("`{}` is mutable, so its lambda needs annotated "
                  "parameters",
                  name),
      "a parameter here has no type",
      std::format(
          "A lambda parameter with no annotation is generic, and each use "
          "of a generic lambda compiles its own copy. A mutable binding "
          "holds one value, so it needs one type. Annotate the parameters "
          "(for example `(x: int32) => ...`), give `{}` a function type "
          "(`: fn(int32) -> int32`), or bind it with `let`.",
          name));
  return true;
}

/// Binds `let name = <lambda>` as a generic lambda. Its body is not checked
/// here: like an implicit-generic function, it is checked once per use, for
/// that use's types.
auto checker::bind_generic_lambda(const ast::let_stmt &stmt,
                                  const ast::lambda_expr &lambda) -> void {
  const auto &binding = ast::cast<const ast::binding_pattern>(*stmt.pattern);
  generic_lambda_sites_.insert_or_assign(
      &lambda, generic_lambda_site{.context = capture_body_context(),
                                   .name = binding.name,
                                   .pattern = stmt.pattern.get()});
  generic_lambda_instances_.try_emplace(&lambda);
  bind_value(binding.name, k_unknown_type,
             binding.is_mut ? binding_origin::mut_binding
                            : binding_origin::let_binding,
             binding.span);
  if (!function_.scopes_.empty()) {
    if (const auto found = function_.scopes_.back().find(binding.name);
        found != function_.scopes_.back().end()) {
      found->second.generic_lambda = &lambda;
    }
  }
}

/// Makes the copy of the generic lambda `tmpl` that the use `ident` checks,
/// or reports that it cannot be copied.
auto checker::copy_generic_lambda(const ast::lambda_expr &tmpl,
                                  const generic_lambda_use &ident)
    -> const ast::lambda_expr * {
  auto cloned = ast::clone_expr(tmpl);
  if (!cloned.has_value()) {
    error_with_help(
        cloned.error().span,
        std::format("`{}` cannot be copied for this use: {}", ident.name,
                    cloned.error().message),
        "this part of the lambda",
        "A lambda with an unannotated parameter is copied for each use. "
        "Annotate its parameters so it has a single type instead.");
    return nullptr;
  }
  const auto &copy = ast::cast<const ast::lambda_expr>(**cloned);
  synthesized_lambdas_.push_back(std::move(*cloned));
  return &copy;
}

/// Checks `copy`, made from the generic lambda `tmpl` for the use `ident`,
/// where `tmpl` was bound, and returns its `fn` type.
auto checker::check_generic_lambda_copy(const ast::lambda_expr &tmpl,
                                        const ast::lambda_expr &copy,
                                        const generic_lambda_use &ident,
                                        type_id expected) -> type_id {
  auto &site = generic_lambda_sites_.at(&tmpl);
  session_.instantiation_sites_.push_back(
      instantiation_frame{.call_span = ident.span,
                          .call_file = file_.file_id_,
                          .name = std::string(ident.name),
                          .answers = {},
                          .context_solutions = {},
                          .lambda_use = true});
  swap_body_context(site.context);
  const auto type = infer_expr(copy, expected);
  swap_body_context(site.context);
  session_.instantiation_sites_.pop_back();

  // A capture list the copy used belongs to a lambda the use stands in
  // too; tell its unused-capture check what the copy read.
  for (const auto &used : site.context.capture_barriers) {
    for (auto &live : function_.capture_barriers_) {
      if (live.lambda == used.lambda) {
        live.used.insert(used.used.begin(), used.used.end());
      }
    }
  }

  auto &instances = generic_lambda_instances_[&tmpl];
  if (instances.empty() && site.pattern != nullptr) {
    // The binding's own record, for the ownership checker: what kind of
    // value `f` holds. Every copy is a closure, so the first one says.
    record_expr_type(*site.pattern, type);
  }
  instances.push_back(&copy);
  generic_lambda_refs_[ident.node] = &copy;
  generic_lambda_uses_.insert_or_assign(
      &copy, generic_lambda_origin{
                 .name = std::string(ident.name), .span = ident.span});
  return type;
}

/// A call of the generic lambda `tmpl` by its name. Its parameters are read
/// first, then the arguments, then the body, so the body knows what each
/// argument said.
auto checker::call_generic_lambda(const ast::call_expr &call,
                                  const ast::ident_expr &ident,
                                  const ast::lambda_expr &tmpl) -> type_id {
  const auto use = generic_lambda_use{
      .node = &ident, .name = ident.name, .span = ident.span};
  const auto *copy = copy_generic_lambda(tmpl, use);
  if (copy == nullptr) {
    infer_call_args_loosely(call);
    return k_error_type;
  }
  // An annotation is read where the lambda was written.
  auto &site = generic_lambda_sites_.at(&tmpl);
  session_.instantiation_sites_.push_back(
      instantiation_frame{.call_span = ident.span,
                          .call_file = file_.file_id_,
                          .name = ident.name,
                          .answers = {},
                          .context_solutions = {},
                          .lambda_use = true});
  swap_body_context(site.context);
  auto params = lambda_param_types(*copy, k_unknown_type);
  swap_body_context(site.context);
  session_.instantiation_sites_.pop_back();
  called_lambda_params_.insert_or_assign(copy, params);
  return check_call(
      call, call_callee{.form = callee_form::fn_value,
                        .callee_node = &ident,
                        .display_name = ident.name,
                        .fn_type = session_.types_.fn_of(std::move(params),
                                                         k_unknown_type),
                        .check_body = [&, copy] -> type_id {
                          return record_expr_type(
                              ident, check_generic_lambda_copy(
                                         tmpl, *copy, use, k_unknown_type));
                        }});
}

/// A lambda called where it is written (`((x) => x + 1)(0)`). It has one
/// use, so it needs no copy, and is checked in the order
/// `call_generic_lambda` checks one.
auto checker::call_written_lambda(const ast::call_expr &call,
                                  const ast::lambda_expr &lambda) -> type_id {
  auto params = lambda_param_types(lambda, k_unknown_type);
  called_lambda_params_.insert_or_assign(&lambda, params);
  return check_call(
      call, call_callee{.form = callee_form::fn_value,
                        .callee_node = call.callee.get(),
                        .display_name = "this function value",
                        .fn_type = session_.types_.fn_of(std::move(params),
                                                         k_unknown_type),
                        .check_body = [&] -> type_id {
                          return infer_expr(*call.callee, k_unknown_type);
                        }});
}

/// A call of a value whose type is still an open leaf, such as `g(40)` in
/// the body of `g => g(40)`: the call says it is a function of these
/// arguments. `nullopt` when `callee` is not open, is a number whose type is
/// not settled yet, or is an unannotated parameter of a function being
/// probed, whose calls each instance checks.
auto checker::call_open_value(const ast::call_expr &call, type_id callee)
    -> std::optional<type_id> {
  const auto open = strip_refs(leaf_ctxt_.zonk(callee));
  if (session_.types_.entry(open).kind != type_kind::type_var_kind ||
      std::ranges::any_of(call.args, [](const ast::call_arg &arg) -> bool {
        return arg.name.has_value() || arg.value == nullptr;
      })) {
    return std::nullopt;
  }
  if (is_probed_param(open) || is_number_literal_leaf(open)) {
    return std::nullopt;
  }
  auto args = std::vector<type_id>{};
  for (const auto &arg : call.args) {
    args.push_back(infer_expr(*arg.value, k_unknown_type));
  }
  const auto result = leaf_ctxt_.fresh_type(
      "the result of this call",
      source_location{.file_id = file_.file_id_, .span = call.span});
  const auto fn_type = session_.types_.fn_of(std::move(args), result);
  (void)leaf_engine_.unify(open, fn_type, infer::k_no_cause);
  open_call_results_.emplace_back(
      result, source_location{.file_id = file_.file_id_,
                              .span = call.callee->span});
  record_through(*call.callee, callee);
  return result;
}

/// Whether `type` is the still open type of a number literal.
auto checker::is_number_literal_leaf(type_id type) -> bool {
  return leaf_ctxt_.is_open_number(strip_refs(leaf_ctxt_.zonk(type)));
}

auto checker::report_open_call_result(type_id open) -> bool {
  const auto shape = strip_refs(leaf_ctxt_.zonk(open));
  if (session_.types_.entry(shape).kind != type_kind::type_var_kind) {
    return false;
  }
  const auto found =
      std::ranges::find_if(open_call_results_, [&](const auto &item) -> bool {
        return leaf_ctxt_.find(strip_refs(leaf_ctxt_.zonk(item.first))) ==
               leaf_ctxt_.find(shape);
      });
  if (found == open_call_results_.end()) {
    return false;
  }
  const auto saved_file =
      std::exchange(file_.file_id_, found->second.file_id);
  error_with_help(
      found->second.span, "cannot tell what this call returns",
      "nothing before this says what function is called here",
      "The code that follows needs the type of the result. Write the "
      "function's type where it is a parameter, as in "
      "`(g: fn(int32) -> str) => ...`.");
  file_.file_id_ = saved_file;
  return true;
}

/// A use of a generic lambda's name anywhere but as a call's callee. Only
/// a use that expects a function type says what the copy's parameters are.
auto checker::generic_lambda_value(const generic_lambda_use &ident,
                                   const value_binding &binding,
                                   type_id expected) -> type_id {
  const auto &lambda = *binding.generic_lambda;
  const auto &entry = session_.types_.entry(strip_refs(settle(expected)));
  if (entry.kind == type_kind::fn_kind &&
      entry.args.size() == lambda.params.size()) {
    const auto *copy = copy_generic_lambda(lambda, ident);
    return copy != nullptr
               ? check_generic_lambda_copy(
                     lambda, *copy, ident,
                     session_.types_.fn_of(entry.args, k_unknown_type))
               : k_error_type;
  }
  if (const auto function = std::ranges::find_if(
          function_lambdas_,
          [&](const auto &item) -> bool { return item.second == &lambda; });
      function != function_lambdas_.end()) {
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("cannot tell which type of `{}` is meant here", ident.name),
        file_.file_id_);
    diag.with_label(ident.span, "used as a value, not called");
    diag.with_secondary_label(function->first->span, "a generic function");
    diag.with_help(std::format(
        "`{}` names a function that is compiled for the types of each call. "
        "Used as a value it needs one type, and nothing here says which. Use "
        "it where a function type is expected, or write a lambda with "
        "annotated parameters.",
        ident.name));
    emit_diag(diag);
    mark_error();
    return k_error_type;
  }
  auto unannotated = std::string{};
  for (const auto &param : lambda.params) {
    if (param.type_annotation == nullptr && param.pattern != nullptr &&
        param.pattern->kind == ast::node_kind::binding_pattern) {
      unannotated = ast::cast<const ast::binding_pattern>(*param.pattern).name;
      break;
    }
  }
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("cannot tell which type of `{}` is meant here", ident.name),
      file_.file_id_);
  diag.with_label(ident.span, "used as a value, not called");
  diag.with_secondary_label(binding.span, "declared here");
  diag.with_help(std::format(
      "{} has no annotation, so `{}` is generic: each call compiles it for "
      "that call's argument types. Used as a value it needs one type, and "
      "nothing here says which. Annotate the parameter (for example "
      "`({}: int32) => ...`), or use `{}` where a function type is "
      "expected.",
      unannotated.empty() ? std::string("a parameter")
                          : std::format("`{}`", unannotated),
      ident.name, unannotated.empty() ? std::string("x") : unannotated,
      ident.name));
  emit_diag(diag);
  mark_error();
  return k_error_type;
}

/// The lambda a call's callee is, when it is one with an unannotated
/// parameter, written in place.
auto checker::written_lambda(const ast::expr &callee)
    -> const ast::lambda_expr * {
  const auto *inner = &callee;
  while (inner != nullptr && inner->kind == ast::node_kind::group_expr) {
    inner = ast::cast<const ast::group_expr>(*inner).inner.get();
  }
  const auto *lambda = ast::as<const ast::lambda_expr>(inner);
  return lambda != nullptr && has_unannotated_param(*lambda) ? lambda
                                                             : nullptr;
}

/// Whether `argument` is typed by the parameter it is passed to rather than
/// by what it contains: a lambda, or the name of a generic one. With
/// `unannotated_only`, a lambda counts only if some parameter has no type.
auto checker::takes_type_from_use(const ast::expr &argument,
                                  bool unannotated_only) -> bool {
  const auto *inner = &argument;
  while (inner != nullptr && inner->kind == ast::node_kind::group_expr) {
    inner = ast::cast<const ast::group_expr>(*inner).inner.get();
  }
  if (inner == nullptr) {
    return false;
  }
  if (const auto *lambda = ast::as<const ast::lambda_expr>(inner)) {
    return !unannotated_only || has_unannotated_param(*lambda);
  }
  if (lambda_function_named(*inner).has_value()) {
    return true;
  }
  const auto *ident = ast::as<const ast::ident_expr>(inner);
  if (ident == nullptr) {
    return false;
  }
  const auto *binding = lookup_value(ident->name);
  return binding != nullptr && binding->generic_lambda != nullptr;
}

/// Copies the lambda of each generic function used as a value in the code
/// `pairs` maps, and adds the copies to `pairs`. Answers whether there were
/// any.
auto checker::clone_function_lambdas(ast::clone_map &pairs) -> bool {
  auto added =
      std::vector<std::pair<const ast::expr *, const ast::lambda_expr *>>{};
  for (const auto &[site, lambda] : function_lambdas_) {
    const auto found = pairs.find(site);
    if (found == pairs.end()) {
      continue;
    }
    const auto *target = static_cast<const ast::expr *>(found->second);
    if (function_lambdas_.contains(target)) {
      continue;
    }
    auto cloned = ast::clone_expr(*lambda, &pairs);
    if (!cloned.has_value()) {
      continue;
    }
    added.emplace_back(target, ast::as<const ast::lambda_expr>(cloned->get()));
    synthesized_lambdas_.push_back(std::move(*cloned));
  }
  function_lambdas_.insert(added.begin(), added.end());
  return !added.empty();
}

/// Gives an explicit generic instance its own copies of every generic
/// lambda its template's body made copies of, before the template's
/// records are copied onto the instance: the records of those copies are
/// the template's too, and are found through the same clone map.
auto checker::clone_generic_lambdas_for(pending_instance &item) -> void {
  if (item.clone_pairs == nullptr ||
      (generic_lambda_instances_.empty() && function_lambdas_.empty())) {
    return;
  }
  auto merged = std::make_shared<ast::clone_map>(*item.clone_pairs);
  auto added_any = clone_function_lambdas(*merged);
  // A copy can bind a generic lambda of its own, which this pass then
  // finds in the map it just grew.
  for (auto grew = true; grew;) {
    grew = false;
    auto added =
        std::vector<std::pair<const ast::lambda_expr *,
                              std::vector<const ast::lambda_expr *>>>{};
    for (const auto &[tmpl, instances] : generic_lambda_instances_) {
      const auto found = merged->find(tmpl);
      if (found == merged->end()) {
        continue;
      }
      const auto *target = static_cast<const ast::lambda_expr *>(found->second);
      if (generic_lambda_instances_.contains(target)) {
        continue;
      }
      auto copies = std::vector<const ast::lambda_expr *>{};
      for (const auto *instance : instances) {
        auto cloned = ast::clone_expr(*instance, merged.get());
        if (!cloned.has_value()) {
          continue; // the instance was itself cloned from this node
        }
        const auto *made = ast::as<const ast::lambda_expr>(cloned->get());
        if (const auto use = generic_lambda_uses_.find(instance);
            use != generic_lambda_uses_.end()) {
          generic_lambda_uses_.insert_or_assign(made, use->second);
        }
        copies.push_back(made);
        synthesized_lambdas_.push_back(std::move(*cloned));
      }
      added.emplace_back(target, std::move(copies));
    }
    // A copy can use a generic function as a value.
    if (!added.empty() && clone_function_lambdas(*merged)) {
      grew = true;
    }
    for (auto &[target, copies] : added) {
      generic_lambda_instances_.emplace(target, std::move(copies));
      grew = true;
      added_any = true;
    }
  }
  if (!added_any) {
    return;
  }
  auto refs = std::vector<std::pair<const void *, const ast::lambda_expr *>>{};
  for (const auto &[use, instance] : generic_lambda_refs_) {
    const auto use_copy = merged->find(use);
    const auto instance_copy = merged->find(instance);
    if (use_copy != merged->end() && instance_copy != merged->end()) {
      refs.emplace_back(use_copy->second, static_cast<const ast::lambda_expr *>(
                                              instance_copy->second));
    }
  }
  generic_lambda_refs_.insert(refs.begin(), refs.end());
  item.clone_pairs = std::move(merged);
}

/// A method call whose receiver is not yet anything a method can be found
/// on — `a.cmp(&b)` for `let a = 5`, before a later `let c: int64 = a`
/// has said which integer `a` is. Defaulting the receiver here would pick
/// `int32` and then report the annotation as the mistake.
///
/// The arguments are checked now, in the scopes they were written in; the
/// call answers with a leaf, and once the receiver settles the call is
/// checked again in full with the receiver and arguments replaying what
/// they were found to be (`replayed_exprs_`). A receiver that never
/// settles is owed its default by the queue's last resort, exactly as
/// `demand` would have spent it, only later.
///
/// The re-run stands in the body the call was written in
/// (`body_context`), so a generic body's type parameters are in scope for
/// it and a temporary receiver (`(a + 0).twice()`) waits like a named one.
/// A lambda argument is not checked now: it is typed by the parameter it
/// meets, which only the settled receiver's method can say, so the re-run
/// checks it for the first time. The one refusal: a lambda argument inside
/// a lambda with an explicit capture list, whose "captured but never used"
/// check runs when that lambda ends and would miss the uses the re-run
/// makes later.
auto checker::defer_open_receiver_call(const ast::call_expr &call,
                                       const ast::field_expr &field,
                                       const ast::expr &receiver_node,
                                       const trait_prefix *prefix)
    -> std::optional<type_id> {
  const auto is_lambda = [this](const ast::call_arg &arg) -> bool {
    return arg.value != nullptr && takes_type_from_use(*arg.value);
  };
  if (std::ranges::any_of(call.args, is_lambda) &&
      std::ranges::any_of(function_.capture_barriers_,
                          [](const capture_barrier &barrier) -> bool {
                            return barrier.allowed.has_value();
                          })) {
    return std::nullopt;
  }
  for (const auto &arg : written_args(call)) {
    if (arg.value != nullptr && !is_lambda(arg)) {
      infer_expr(*arg.value, k_unknown_type);
    }
  }
  auto parts = std::vector<const ast::expr *>{&receiver_node};
  for (const auto &arg : written_args(call)) {
    if (arg.value != nullptr && !is_lambda(arg)) {
      parts.push_back(arg.value.get());
    }
  }
  const auto receiver =
      strip_refs(settle(session_.node_types_.at(&receiver_node)));
  const auto result = leaf_ctxt_.fresh_type(
      std::format("the result of this call to `{}`", field.field_name),
      source_location{.file_id = file_.file_id_, .span = call.span});
  tie_number_receiver(call, field.field_name, prefix, receiver, result);
  // The re-run solves the result leaf and whatever the parameters say
  // about the arguments; a lambda argument is checked afresh and may solve
  // anything it captures.
  auto binds = std::optional<std::vector<type_id>>{};
  if (!std::ranges::any_of(call.args, is_lambda)) {
    binds.emplace(1, result);
    for (const auto *part : parts) {
      binds->push_back(session_.node_types_.at(part));
    }
  }
  check_when_known(field.field_name, receiver, known_enough::whole, parts,
                   std::move(binds), [this, &call, &field, result]() -> void {
                     settle_result(call, result,
                                   infer_method_call(call, field));
                   });
  // In a probed body, a method on a parameter implies the one trait in
  // scope that declares it, if there is exactly one, it takes no type
  // arguments, and no inherent method has the name (a type may answer the
  // call with its own `extend` method, as a user iterator answers `next`).
  // Otherwise it implies nothing (`accounted` stays unset), and the body is
  // checked per instance. A call that names the trait implies that one.
  if (held_.probing != nullptr &&
      session_.types_.entry(leaf_ctxt_.zonk(receiver)).kind ==
          type_kind::type_var_kind &&
      (prefix != nullptr || !has_inherent_method_named(field.field_name))) {
    const auto traits =
        prefix != nullptr
            ? std::vector<const ast::trait_decl *>{&prefix->written_trait()}
            : traits_declaring_method(field.field_name);
    if (traits.size() == 1 && traits.front()->type_params.empty()) {
      note_probe_use(receiver, traits.front(),
                     std::format("the method `{}`", field.field_name),
                     call.span);
      pending_method_calls_.back().accounted = true;
      if (const auto stated =
              stated_trait_result(*traits.front(), field.field_name, receiver);
          stated != k_unknown_type) {
        settle_result(call, result, stated);
      }
    }
  }
  return result;
}

/// What `method_name` of `trait` returns for a receiver of type `receiver`,
/// when the trait alone says: a written result type that no associated type,
/// `some` or parameter of the method's own can change. Otherwise unknown.
auto checker::stated_trait_result(const ast::trait_decl &trait,
                                  std::string_view method_name,
                                  type_id receiver) -> type_id {
  const ast::func_decl *method = nullptr;
  for (const auto &item : trait.items) {
    if (item == nullptr) {
      continue;
    }
    const auto *found = ast::as<const ast::func_decl>(item.get());
    if (found == nullptr) {
      return k_unknown_type;
    }
    if (found->name == method_name) {
      method = found;
    }
  }
  if (method == nullptr || method->return_type == nullptr ||
      method->modifiers.is_async || method->modifiers.is_generator) {
    return k_unknown_type;
  }
  if (!trait_method_signatures_.contains(method)) {
    const auto [home, file] = trait_home(trait);
    record_trait_method_signature_early(trait, *method, home, file);
  }
  const auto found = trait_method_signatures_.find(method);
  if (found == trait_method_signatures_.end() ||
      found->second.generic_params.size() != 1) {
    return k_unknown_type;
  }
  const auto result =
      session_.types_.entry(found->second.signature).result;
  if (mentions_existential(result)) {
    return k_unknown_type;
  }
  return substitute_solved(
      result, {{found->second.generic_params.front(), receiver}});
}

auto checker::tie_number_receiver(const ast::call_expr &call,
                                  std::string_view name,
                                  const trait_prefix *prefix, type_id receiver,
                                  type_id result) -> void {
  if (!leaf_ctxt_.is_open_number(receiver)) {
    return;
  }
  const auto args = written_args(call);
  // Whether the result, and each argument, is of the receiver's own type in
  // every number's version of the method.
  auto tied_result = true;
  auto tied_args = std::vector<bool>(args.size(), true);
  auto declared = false;
  const auto numbers = category_members(
      leaf_ctxt_.is_open_float(receiver) ? "float" : "numeric");
  for (const auto number : numbers.value_or(std::vector<type_id>{})) {
    const auto *method = prefix != nullptr
                             ? prefixed_method(number, *prefix, name)
                             : resolve_method(number, name).method;
    if (method == nullptr || method->decl->params.empty() ||
        param_name_of(method->decl->params.front()) != "self") {
      continue;
    }
    if (prefix == nullptr &&
        method_lookup()
                .trait_methods(session_.types_.entry(number), number, name)
                .size() > 1) {
      return; // Which of several is meant is for the arguments to say.
    }
    declared = true;
    const auto own = method->impl_target_pattern;
    const auto params = signature_params(*method->decl, method->owner,
                                         /*skip_self=*/true,
                                         method->block_type_params);
    tied_result = tied_result && method->decl->return_type != nullptr &&
                  signature_return_type(*method->decl, method->owner,
                                        method->block_type_params) == own;
    for (size_t i = 0; i < args.size(); ++i) {
      const auto param = args[i].name.has_value()
                             ? std::ranges::find(params, *args[i].name,
                                                 &fn_param_info::name)
                             : params.begin() + static_cast<std::ptrdiff_t>(
                                                    std::min(i, params.size()));
      tied_args[i] = tied_args[i] && param != params.end() &&
                     strip_refs(param->type) == own;
    }
  }
  if (!declared) {
    return;
  }
  for (size_t i = 0; i < args.size(); ++i) {
    const auto found = session_.node_types_.find(args[i].value.get());
    if (tied_args[i] && found != session_.node_types_.end()) {
      solve_leaves(receiver, strip_refs(settle(found->second)));
    }
  }
  if (tied_result) {
    solve_leaves(receiver, result);
  }
}

/// Registers the resolvers. Lazy because they close over `this`.
auto checker::wire_leaf_queue() -> void {
  if (leaf_queue_wired_) {
    return;
  }
  leaf_queue_wired_ = true;
  leaf_queue_.set_resolver(
      infer::obligation_kind::method_call,
      [this](const infer::obligation &goal) -> infer::obligation_report {
        return resolve_deferred_method_call(
            pending_method_calls_[goal.payload]);
      });
  leaf_queue_.set_resolver(
      infer::obligation_kind::call_result,
      [this](const infer::obligation &goal) -> infer::obligation_report {
        return resolve_call_result(asked_calls_[goal.payload]);
      });
  leaf_queue_.set_resolver(
      infer::obligation_kind::agreement,
      [this](const infer::obligation &goal) -> infer::obligation_report {
        const auto number =
            std::ranges::find_if(goal.watches, [&](type_id type) -> bool {
              const auto known = settle(type);
              return session_.types_.is_numeric(known) ||
                     leaf_ctxt_.is_open_number(known);
            });
        if (number == goal.watches.end()) {
          return {.outcome = std::ranges::any_of(goal.watches,
                                                 [&](type_id type) -> bool {
                                                   return has_open_shape(type);
                                                 })
                                 ? infer::obligation_outcome::waiting
                                 : infer::obligation_outcome::discharged,
                  .detail = "a type for either operand"};
        }
        for (const auto type : goal.watches) {
          solve_leaves(*number, type);
        }
        return {.outcome = infer::obligation_outcome::discharged};
      });
}

/// Runs one deferred call, under the context it was deferred from.
auto checker::resolve_deferred_method_call(pending_method_call &deferred)
    -> infer::obligation_report {
  const auto settled = settle(deferred.receiver_type);
  const auto waits =
      deferred.needs_head_only
          ? session_.types_.entry(base_shape(settled)).kind ==
                type_kind::type_var_kind
          : mentions_type_var(settled);
  if (waits) {
    return infer::obligation_report{
        .outcome = infer::obligation_outcome::waiting,
        .detail = std::format("the receiver of {} is still `{}`", deferred.goal,
                              session_.types_.display(settled))};
  }

  const auto saved_file = file_.file_id_;
  const auto *saved_module = file_.module_;
  file_.file_id_ = deferred.file;
  file_.module_ = deferred.module;
  const auto *saved_current_template =
      std::exchange(function_.current_template_, deferred.current_template);
  auto saved_facts =
      std::exchange(scoped_facts_, std::move(deferred.scoped_facts));
  auto saved_sites =
      std::exchange(session_.instantiation_sites_, std::move(deferred.sites));
  const auto held = held_scope{*this, deferred.held};

  // Moved out first: running the call can defer another, which grows
  // `pending_method_calls_` and would free this closure while it runs.
  // Discharged below, so the obligation never comes back for it.
  const auto finish = std::move(deferred.finish);
  finish(settled);

  scoped_facts_ = std::move(saved_facts);
  session_.instantiation_sites_ = std::move(saved_sites);
  function_.current_template_ = saved_current_template;
  file_.file_id_ = saved_file;
  file_.module_ = saved_module;
  return infer::obligation_report{
      .outcome = infer::obligation_outcome::discharged, .detail = {}};
}

auto checker::mint_open_result(const ast::func_decl &decl, source_span span)
    -> void {
  if (decl.return_type != nullptr) {
    return;
  }
  pending_open_param_calls_.back().result_leaf = leaf_ctxt_.fresh_type(
      std::format("the result of this call to `{}`", decl.name),
      source_location{.file_id = file_.file_id_, .span = span});
  open_param_results_.insert_or_assign(
      pending_open_param_calls_.back().call,
      pending_open_param_calls_.back().result_leaf);
  note_unsaid_call(*pending_open_param_calls_.back().call);
}

/// The type a call answers with: its result leaf if it has one.
auto checker::open_call_result(const ast::call_expr &call,
                               type_id declared) const -> type_id {
  // Not read off the queue: reading `declared` can check the callee's body,
  // which queues calls of its own or empties the queue.
  const auto found = open_param_results_.find(&call);
  return found != open_param_results_.end() ? found->second : declared;
}

/// Classifies every probed function whose body has been checked.
///
/// This is generalization over the probes as one group. A probe's calls
/// are solved before its own verdict is read, since they are what may
/// pin its parameters or state its result, so its callees go first: `def
/// g(y): add_one(y)` reads `add_one`'s signature, and only then is `g`'s
/// result known to be the type of `y`. Functions calling each other in a
/// cycle are one group, and call each other at their own leaves.
auto checker::classify_param_decls() -> void {
  if (unclassified_param_decls_.empty()) {
    return;
  }
  auto batch = std::move(unclassified_param_decls_);
  unclassified_param_decls_.clear();
  const auto unclassified = [&](const ast::func_decl *decl) -> bool {
    return !open_param_decls_.contains(decl) &&
           std::ranges::any_of(batch, [&](const auto &probe) -> bool {
             return probe.decl == decl;
           });
  };
  const auto waits_on_callee = [&](const ast::func_decl *decl) -> bool {
    return std::ranges::any_of(
        pending_open_param_calls_,
        [&](const pending_open_param_call &call) -> bool {
          return call.probe == decl && call.decl != decl &&
                 unclassified(call.decl);
        });
  };
  // The unclassified functions `decl` reaches through its calls.
  const auto reached = [&](const ast::func_decl *decl) {
    auto out = std::vector<const ast::func_decl *>{};
    auto pending = std::vector<const ast::func_decl *>{decl};
    while (!pending.empty()) {
      const auto *at = pending.back();
      pending.pop_back();
      for (const auto &call : pending_open_param_calls_) {
        if (call.probe == at && unclassified(call.decl) &&
            !std::ranges::contains(out, call.decl)) {
          out.push_back(call.decl);
          pending.push_back(call.decl);
        }
      }
    }
    return out;
  };
  auto done = std::vector<bool>(batch.size(), false);
  const auto classify_ready = [&] -> bool {
    auto progress = false;
    for (size_t i = 0; i < batch.size(); ++i) {
      if (!done[i] && !waits_on_callee(batch[i].decl)) {
        classify_probe(batch[i], unclassified);
        done[i] = true;
        progress = true;
      }
    }
    return progress;
  };
  // Functions that call each other: a group that waits on nothing outside
  // itself, whose members all reach each other.
  const auto classify_group = [&] -> bool {
    for (size_t i = 0; i < batch.size(); ++i) {
      if (done[i]) {
        continue;
      }
      const auto group = reached(batch[i].decl);
      if (!std::ranges::all_of(group, [&](const auto *member) -> bool {
            return std::ranges::contains(reached(member), batch[i].decl);
          })) {
        continue;
      }
      for (size_t j = 0; j < batch.size(); ++j) {
        if (!done[j] && std::ranges::contains(group, batch[j].decl)) {
          batch[j].in_cycle = true;
          classify_probe(batch[j], unclassified);
          done[j] = true;
        }
      }
      return true;
    }
    return false;
  };
  while (classify_ready() || classify_group()) {
  }
}

/// Solves the calls `probe`'s body made, then records whether its body
/// left a parameter open and, if so, its signature.
auto checker::classify_probe(
    const unclassified_param_decl &probe,
    const std::function<bool(const ast::func_decl *)> &unclassified) -> void {
  for (auto &call : pending_open_param_calls_) {
    if (call.probe != probe.decl || call.typed) {
      continue;
    }
    if (open_param_decls_.contains(call.decl)) {
      type_open_param_call(call);
    } else if (unclassified(call.decl)) {
      // Within its own group, a function is called at its own leaves.
      type_group_call(call);
    }
  }
  const auto &param_types = param_types_for(*probe.decl, file_.module_);
  // One that writes parameters in brackets needs an instance either way.
  const auto open = has_open_param(*probe.decl, param_types) ||
                    is_generic_template(*probe.decl);
  open_param_decls_[probe.decl] = open;
  if (!open) {
    return;
  }
  // Read now, before anything is defaulted: the probe's leaves are the
  // implicit type parameters, and nothing may answer them afterwards.
  auto signature = implicit_signature{};
  for (const auto type : param_types) {
    signature.params.push_back(type == k_unknown_type ? k_unknown_type
                                                      : leaf_ctxt_.zonk(type));
  }
  if (const auto found = open_returns_.find(probe.decl);
      found != open_returns_.end()) {
    signature.result = leaf_ctxt_.zonk(found->second);
  } else if (const auto known = inferred_returns_.find(probe.decl);
             known != inferred_returns_.end()) {
    // The result does not depend on the parameters.
    signature.result = known->second;
  }
  // A type parameter for each leaf, named after the parameter it is the
  // type of where there is one.
  const auto leaf_name = [&](type_id leaf) -> std::string {
    for (std::size_t i = 0; i < signature.params.size(); ++i) {
      const auto *binding =
          i < probe.decl->params.size()
              ? ast::as<const ast::binding_pattern>(
                    probe.decl->params[i].pattern.get())
              : nullptr;
      if (signature.params[i] == leaf && binding != nullptr) {
        return implicit_param_name(binding->name);
      }
    }
    return implicit_param_name(
        std::format("_{}", signature.open_params.size()));
  };
  auto pending = signature.params;
  pending.push_back(signature.result);
  std::ranges::reverse(pending);
  auto seen = std::unordered_set<type_id>{};
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (id == k_unknown_type || !seen.insert(id).second) {
      continue;
    }
    const auto &entry = session_.types_.entry(id);
    if (entry.kind == type_kind::type_var_kind) {
      auto &decl = implicit_type_param_decls_.emplace_back();
      decl.name = leaf_name(id);
      decl.span = probe.decl->span;
      signature.open_params.emplace_back(
          id, session_.types_.type_param(decl.name, 0, &decl));
      continue;
    }
    if (entry.result != k_unknown_type) {
      pending.push_back(entry.result);
    }
    for (const auto arg : entry.args | std::views::reverse) {
      pending.push_back(arg);
    }
  }
  infer_implicit_bounds(probe, signature);
  const auto bounded = !signature.per_instance;
  if (!bounded && defaulted_results_.contains(probe.decl)) {
    signature.result = k_unknown_type;
  }
  implicit_signatures_[probe.decl] = std::move(signature);
  name_probe_template_args(*probe.decl);
  if (bounded) {
    // The template check interpolates the parameter through its `show`
    // bound; the probe's segments read a leaf that is now the parameter.
    std::erase_if(pending_interp_segments_,
                  [&](const pending_interp_segment &segment) -> bool {
                    return segment.probe == probe.decl;
                  });
  }
  drop_deferred_of(probe.held);
}

auto checker::drop_deferred_of(uint32_t held) -> void {
  for (auto &literal : pending_leaf_literals_) {
    literal.skip = literal.skip || literal.held == held;
  }
  for (auto &call : pending_method_calls_) {
    if (call.held == held) {
      call.finish = [](type_id) -> void {};
    }
  }
}

/// A call between functions of one group: its arguments and result are
/// the callee's own leaves, as a recursive call's are.
auto checker::type_group_call(pending_open_param_call &call) -> void {
  const auto &callee_types = param_types_for(*call.decl, call.owner);
  for (size_t i = 0; i < call.decl->params.size() &&
                     i < call.call_params.size() && i < callee_types.size();
       ++i) {
    if (call.decl->params[i].type_annotation == nullptr &&
        callee_types[i] != k_unknown_type) {
      (void)leaf_engine_.unify(callee_types[i], call.call_params[i],
                               infer::k_no_cause);
    }
  }
  if (const auto found = open_returns_.find(call.decl);
      found != open_returns_.end() && call.result_leaf != k_unknown_type) {
    (void)leaf_engine_.unify(substitute_solved(found->second,
                                               open_call_bindings(call)),
                             call.result_leaf,
                             infer::k_no_cause);
  }
  call.typed = true;
}

/// Whether any unannotated parameter of `decl` is still an open leaf.
auto checker::has_open_param(const ast::func_decl &decl,
                             const std::vector<type_id> &types) -> bool {
  for (size_t i = 0; i < decl.params.size() && i < types.size(); ++i) {
    if (decl.params[i].type_annotation == nullptr &&
        types[i] != k_unknown_type && mentions_type_var(settle(types[i]))) {
      return true;
    }
  }
  return false;
}

/// Resolves each pending call whose callee's body has been classified.
///
/// Runs before any literal is defaulted, so the call's types are stated
/// before anything guesses at them (`type_open_param_call`); a call to an
/// implicit generic then names its instance once its arguments settle.
/// A call made in a probed body waits for that body's verdict: if the
/// function is an implicit generic, the call is dropped, since each
/// instance's body makes its own. What the call gives is stated at once.
auto checker::resolve_open_param_calls() -> void {
  auto remaining = std::vector<pending_open_param_call>{};
  auto pending = std::vector<pending_open_param_call>{};
  pending.swap(pending_open_param_calls_);
  for (auto &item : pending) {
    const auto held = held_scope{*this, item.held};
    if (item.probe != nullptr) {
      const auto enclosing = open_param_decls_.find(item.probe);
      if (enclosing == open_param_decls_.end()) {
        // Its types do not wait: the body can take the result apart.
        if (!item.typed && open_param_decls_.contains(item.decl)) {
          type_open_param_call(item);
        }
        remaining.push_back(std::move(item));
        continue;
      }
      if (enclosing->second) {
        continue;
      }
    }
    const auto classified = open_param_decls_.find(item.decl);
    if (classified == open_param_decls_.end()) {
      remaining.push_back(std::move(item));
      continue;
    }
    // What is wrong with a call in a symbolic instance is not reported.
    auto saved_sites = std::optional<std::vector<instantiation_frame>>{};
    if (symbolic_instances_.contains(item.caller)) {
      saved_sites = std::exchange(session_.instantiation_sites_, item.sites);
    }
    if (!item.typed) {
      type_open_param_call(item);
    }
    if (item.refused) {
      // Reported; there is no instance to make.
    } else if (classified->second) {
      name_open_param_instance(std::move(item));
    } else if (item.block_generic) {
      // An ordinary method after all: its instance is the block's alone.
      name_block_method_instance(item);
    }
    if (saved_sites.has_value()) {
      session_.instantiation_sites_ = std::move(*saved_sites);
    }
  }
  // Anything queued while instantiating (there is nothing today, since the
  // record is only made from a call walk) is kept alongside what waited.
  for (auto &item : pending_open_param_calls_) {
    remaining.push_back(std::move(item));
  }
  pending_open_param_calls_ = std::move(remaining);
}

/// States a call's types from its classified callee's signature.
///
/// A call to a *concrete* callee has its arguments unified with the types
/// the body pinned: `f(3)` where `f`'s body says `int64` makes the `3` an
/// `int64`. A call to an implicit generic is solved against the callee's
/// signature like any generic call. The signature is the probe's: each
/// unannotated parameter's leaf, and the return type the body inferred in
/// terms of them (`x + 1` returns the type of `x`). Its leaves are the
/// function's implicit type parameters, so each call takes a fresh copy of
/// them, exactly as a call to `def add_one[T](x: T) -> T` takes a fresh
/// `T`. That ties the call's result to its arguments before any literal
/// is defaulted: `let r = add_one(5)` then `let c: int64 = r` makes the
/// `5` an `int64`.
///
/// A return type the body could only state in terms of something other
/// than its parameters (a method on one, still waiting) is not part of the
/// signature; that call's result is the instance's, read once the
/// instance's body is checked (`finish_open_results`).
auto checker::type_open_param_call(pending_open_param_call &item) -> void {
  item.typed = true;
  const auto &decl = *item.decl;
  const auto saved_file = std::exchange(file_.file_id_, item.file);
  const auto *saved_module = std::exchange(file_.module_, item.module);
  // The signature is stated in the parameters the function writes and those
  // of its block; this call's arguments and receiver say what they are.
  const auto block = open_call_bindings(item);
  // An argument for a parameter whose type the body says outright.
  const auto meet_pinned = [&](size_t i, type_id pinned) -> void {
    if (leaf_engine_.unify(pinned, item.call_params[i], infer::k_no_cause)
            .has_value()) {
      return;
    }
    item.refused = true;
    error_with_help(
        item.call->span,
        std::format("argument for `{}` has type `{}`, but `{}`'s body needs "
                    "`{}`",
                    param_name_of(decl.params[i]),
                    session_.types_.display(settle(item.call_params[i])),
                    decl.name, session_.types_.display(pinned)),
        "wrong type for this parameter",
        std::format("`{}` has no annotation, so its type comes from how "
                    "`{}`'s own body uses it — never from a call. Here the "
                    "body requires `{}`.",
                    param_name_of(decl.params[i]), decl.name,
                    session_.types_.display(pinned)));
  };
  if (!open_param_decls_.at(item.decl)) {
    const auto &callee_types = param_types_for(decl, item.owner);
    for (size_t i = 0; i < decl.params.size() && i < item.call_params.size() &&
                       i < callee_types.size();
         ++i) {
      if (decl.params[i].type_annotation != nullptr ||
          callee_types[i] == k_unknown_type) {
        continue;
      }
      meet_pinned(i, substitute_solved(settle(callee_types[i]), block));
    }
    if (item.result_leaf != k_unknown_type) {
      const auto found = inferred_returns_.find(item.decl);
      if (found != inferred_returns_.end() && found->second != k_unknown_type) {
        type_mismatch(item.call->span, item.result_leaf,
                      substitute_solved(found->second, block),
                      "as the result of this call");
      }
    }
    record_open_param_template_args(item, block, param_subst{});
    file_.file_id_ = saved_file;
    file_.module_ = saved_module;
    return;
  }
  const auto &signature = implicit_signatures_.at(item.decl);
  const auto where =
      source_location{.file_id = item.file, .span = item.call->span};
  // Read off the snapshot, never re-settled: the probe's leaves are the
  // parameters, whatever a later default made of them. Its leaves are
  // fresh at each call; the block's parameters are the receiver's.
  auto fresh = param_subst{};
  const auto instantiate = [&](type_id type) -> type_id {
    auto vars = std::vector<type_id>{};
    auto seen = std::unordered_set<type_id>{};
    collect_type_vars(type, vars, seen);
    for (const auto var : vars) {
      if (!fresh.contains(var)) {
        // The parameter of `def half(x): x * 0.5` is a float, which makes
        // the `3` of `half(3)` one.
        const auto *leaf = leaf_ctxt_.meta(leaf_ctxt_.find(var));
        const auto origin =
            std::format("a type in this call to `{}`", decl.name);
        fresh.emplace(var, leaf != nullptr &&
                                   leaf->sort == infer::meta_sort::float_sort
                               ? leaf_ctxt_.fresh_float(origin, where)
                               : leaf_ctxt_.fresh_type(origin, where));
      }
    }
    return substitute_solved(substitute_solved(type, fresh), block);
  };
  for (size_t i = 0; i < decl.params.size() && i < item.call_params.size() &&
                     i < signature.params.size();
       ++i) {
    if (decl.params[i].type_annotation != nullptr ||
        signature.params[i] == k_unknown_type) {
      continue;
    }
    if (!mentions_type_var(signature.params[i])) {
      meet_pinned(i, substitute_solved(signature.params[i], block));
      continue;
    }
    // A failure is the instance's to report, against a concrete type.
    (void)leaf_engine_.unify(instantiate(signature.params[i]),
                             item.call_params[i], infer::k_no_cause);
  }
  auto result_vars = std::vector<type_id>{};
  auto result_seen = std::unordered_set<type_id>{};
  collect_type_vars(signature.result, result_vars, result_seen);
  if (item.result_leaf != k_unknown_type &&
      signature.result != k_unknown_type &&
      std::ranges::all_of(result_vars, [&](type_id var) -> bool {
        return fresh.contains(var);
      })) {
    settle_result(*item.call, item.result_leaf, instantiate(signature.result));
    item.result_stated = true;
  }
  // In a probed body, the callee's bounds on its parameters are bounds on
  // the arguments (chapter 4: they are part of its signature). One checked
  // per instance says nothing a bound can, so neither does its caller.
  if (item.probe != nullptr && item.decl != item.probe) {
    if (signature.per_instance) {
      for (size_t i = 0; i < decl.params.size() && i < item.call_params.size();
           ++i) {
        if (decl.params[i].type_annotation == nullptr) {
          probe_demands_.emplace_back(item.probe, item.call_params[i]);
        }
      }
    } else {
      for (const auto &bound : signature.bounds) {
        for (const auto &[leaf, param] : signature.open_params) {
          const auto copy = fresh.find(leaf);
          if (param != bound.subject || copy == fresh.end()) {
            continue;
          }
          probe_uses_.push_back(probe_use{
              .probe = item.probe,
              .subject = copy->second,
              .trait = bound.trait,
              .concept_decl = bound.concept_decl,
              .use = std::format("its call to `{}`", decl.name),
              .span = item.call->span,
              .file = item.file});
        }
      }
    }
  }
  record_open_param_template_args(item, block, fresh);
  file_.file_id_ = saved_file;
  file_.module_ = saved_module;
}

/// The template arguments the probe of `decl` recorded at its own leaves,
/// restated in its implicit parameters now that it has them: a leaf a
/// later default settles would otherwise be read as that default.
auto checker::name_probe_template_args(const ast::func_decl &decl) -> void {
  const auto &signature = implicit_signatures_.at(&decl);
  auto params = param_subst{};
  for (const auto &[leaf, param] : signature.open_params) {
    params.emplace(leaf_ctxt_.zonk(leaf), param);
  }
  auto remaining = std::vector<std::pair<const ast::call_expr *,
                                         const ast::func_decl *>>{};
  for (const auto &[call, probe] : probe_template_calls_) {
    if (probe != &decl) {
      remaining.emplace_back(call, probe);
      continue;
    }
    const auto found = session_.resolved_callees_.find(call);
    if (found == session_.resolved_callees_.end()) {
      continue;
    }
    for (auto &arg : found->second.template_args) {
      arg = substitute_solved(leaf_ctxt_.zonk(arg), params);
    }
  }
  probe_template_calls_ = std::move(remaining);
}

/// A call to an implicit generic that a generic body makes names the
/// template at the arguments the call gave it: the block's parameters from
/// the receiver, then one for each leaf of the callee's signature, as this
/// call's copy of it, settled now. One may still be a leaf, the caller's
/// own implicit parameter, which the emitter maps to that parameter. A
/// caller that is not generic names an instance, which replaces this
/// record.
auto checker::record_open_param_template_args(
    const pending_open_param_call &item, const param_subst &block,
    const param_subst &fresh) -> void {
  const auto found = session_.resolved_callees_.find(item.call);
  if (!item.bound.has_value() &&
      (found == session_.resolved_callees_.end() ||
       found->second.decl != item.decl ||
       !found->second.template_args.empty())) {
    return;
  }
  auto args = std::vector<type_id>{};
  if (item.method.has_value() && item.method->block_type_params != nullptr) {
    for (const auto &param : *item.method->block_type_params) {
      if (param.name.empty()) {
        continue;
      }
      const auto answer = block.find(param_id(param));
      if (answer != block.end()) {
        args.push_back(answer->second);
      } else if (settle(item.self_type) == item.method->impl_target_pattern) {
        // From another method of the same block, at the block's own.
        args.push_back(param_id(param));
      } else {
        return;
      }
    }
  }
  for (const auto &param : item.decl->type_params) {
    const auto answer = block.find(param_id(param));
    if (answer == block.end()) {
      return;
    }
    args.push_back(answer->second);
  }
  if (const auto signature = implicit_signatures_.find(item.decl);
      signature != implicit_signatures_.end()) {
    for (const auto &[leaf, param] : signature->second.open_params) {
      const auto answer = fresh.find(leaf);
      if (answer == fresh.end()) {
        return;
      }
      args.push_back(answer->second);
    }
  }
  for (auto &arg : args) {
    arg = settle(arg);
  }
  if (item.bound.has_value()) {
    if (auto record = bound_call_record(*item.bound, std::move(args))) {
      session_.resolved_callees_[item.call] = std::move(*record);
      if (item.probe != nullptr) {
        probe_template_calls_.emplace_back(item.call, item.probe);
      }
    }
    return;
  }
  found->second.template_args = std::move(args);
  if (item.probe != nullptr) {
    probe_template_calls_.emplace_back(item.call, item.probe);
  }
}

/// Names the instance a call to an implicit generic asks for, once the
/// call's arguments settle.
auto checker::name_open_param_instance(pending_open_param_call item) -> void {
  const auto &decl = *item.decl;
  auto open = std::vector<type_id>{};
  for (size_t i = 0; i < decl.params.size() && i < item.call_params.size();
       ++i) {
    if (decl.params[i].type_annotation == nullptr &&
        mentions_type_var(settle(item.call_params[i]))) {
      open.push_back(item.call_params[i]);
    }
  }
  if (item.block_generic && mentions_type_var(settle(item.self_type))) {
    open.push_back(item.self_type);
  }
  for (const auto &[name, type] : item.own.type_slots) {
    if (mentions_type_var(settle(type))) {
      open.push_back(type);
    }
  }
  // In the calling file and module, and in no template's body: the
  // queue may run the naming from anywhere.
  const auto saved_file = std::exchange(file_.file_id_, item.file);
  const auto *saved_module = std::exchange(file_.module_, item.module);
  const auto *saved_template =
      std::exchange(function_.current_template_, nullptr);
  if (item.result_leaf != k_unknown_type && !item.result_stated &&
      (!open.empty() || mentions_type_var(settle(item.result_leaf)))) {
    ask_for_result(item, open);
  }
  if (open.empty()) {
    instantiate_open_param_call(item, param_types_for(decl, item.owner));
  } else {
    defer_method_call(decl.name, session_.types_.tuple_of(std::move(open)),
                      std::vector<type_id>{},
                      [this, item = std::move(item)](type_id) -> void {
                        instantiate_open_param_call(
                            item, param_types_for(*item.decl, item.owner));
                      });
  }
  function_.current_template_ = saved_template;
  file_.file_id_ = saved_file;
  file_.module_ = saved_module;
}

/// The generic block's parameters, solved from the type the block is
/// instantiated at: `T := int32` for `b.tag(3)` on a `box[int32]`. For a call
/// through a bound, the bound's `self` and the trait's parameters. Empty for
/// anything else.
auto checker::open_call_block_bindings(const pending_open_param_call &item)
    -> param_subst {
  auto bindings = param_subst{};
  if (item.bound.has_value()) {
    bindings = bound_bindings(*item.bound);
  } else if (item.block_generic) {
    const auto self = settle(item.self_type);
    match_params(item.method->impl_target_pattern, self, bindings);
    solve_impl_value_params(*item.method, self, bindings);
  }
  return bindings;
}

/// Those, and the answers to the parameters the callee writes in brackets.
auto checker::open_call_bindings(const pending_open_param_call &item)
    -> param_subst {
  auto bindings = open_call_block_bindings(item);
  for (const auto &[id, type] :
       solution_subst(item.decl->type_params, item.own)) {
    bindings.insert_or_assign(id, type);
  }
  return bindings;
}

auto checker::own_answers_mention_template_param(
    const pending_open_param_call &item) -> bool {
  const auto mentions = [&](const auto &slot) -> bool {
    return mentions_template_param(settle(slot.second));
  };
  return std::ranges::any_of(item.own.type_slots, mentions) ||
         std::ranges::any_of(item.own.const_slots, mentions);
}

/// Names the block's instance for a call to a method of a generic block
/// whose body pinned every unannotated parameter, once the receiver
/// settles. A block instantiated at the calling template's parameters is
/// named by each instance of that template instead.
auto checker::name_block_method_instance(const pending_open_param_call &item)
    -> void {
  const auto saved_file = std::exchange(file_.file_id_, item.file);
  const auto *saved_module = std::exchange(file_.module_, item.module);
  const auto *saved_template =
      std::exchange(function_.current_template_, nullptr);
  const auto self = settle(item.self_type);
  if (mentions_type_var(self)) {
    defer_method_call(item.decl->name, self, std::vector<type_id>{},
                      [this, &call = *item.call, &method = *item.decl,
                       receiver = item.receiver](type_id settled) -> void {
                        name_impl_method_instance(call, method, receiver,
                                                  settled);
                      });
  } else {
    name_impl_method_instance(*item.call, *item.decl, item.receiver, self);
  }
  function_.current_template_ = saved_template;
  file_.file_id_ = saved_file;
  file_.module_ = saved_module;
}

/// Names the instance of a generic block's method for a settled receiver
/// and points the call at it.
auto checker::name_impl_method_instance(const ast::call_expr &call,
                                        const ast::func_decl &method,
                                        const ast::expr *receiver,
                                        type_id settled) -> void {
  if (mentions_template_param(settled)) {
    return;
  }
  // The settled receiver's own entry and method, not the open one's:
  // `list[?a]` and `list[int32]` are different entries with different
  // method tables.
  const auto *found = method_at(settled, method);
  if (found == nullptr) {
    return;
  }
  const auto *field = ast::called_member(call);
  const auto callee = call_callee{
      .form = callee_form::member,
      .decl = found->decl,
      .owner = found->owner,
      .decl_file = found->file_id,
      .method = found,
      .receiver = receiver != nullptr ? receiver_use::self_param
                                      : receiver_use::none,
      .receiver_expr = receiver,
      .self_type = settled,
      .target_name = std::string(session_.types_.entry(settled).name),
      .callee_node = field,
      .display_name = found->decl->name};
  auto block = param_subst{};
  if (found->block_type_params != nullptr) {
    match_params(found->impl_target_pattern, settled, block);
    solve_impl_value_params(*found, settled, block);
  }
  (void)name_member_instance(call, callee, settled, block, generic_solution{},
                             /*check_bounds=*/true);
}

/// Queues a call to a function with an unannotated parameter.
///
/// A call written in the calling template's parameters (`twice(v)` with
/// `v: T`) is typed in the template like any other — its result is stated
/// in terms of `T` — but names no instance there. Each instance of the
/// caller queues it again with its own argument types, which names the
/// callee's instance for them.
///
/// Whether it is so written is asked at the replay, once the template's
/// leaves have settled: in `twice(twice(v))` the outer call's argument is
/// the inner call's result, which is only `T` once the inner call is typed.
auto checker::queue_open_param_call(pending_open_param_call item) -> void {
  item.scoped_facts = scoped_facts_;
  item.scoped_domains = scoped_domains_;
  item.caller = function_.current_template_;
  item.sites = session_.instantiation_sites_;
  item.held = held_.id;
  // A call through a bound is replayed by `defer_call`, which finds the
  // method of each instance's receiver.
  if (function_.current_template_ != nullptr && !item.bound.has_value()) {
    defer_to_instances(*item.call, [this, item](instance_subst &subst) -> void {
      const auto written_in_template_params =
          mentions_template_param(settle(item.self_type)) ||
          own_answers_mention_template_param(item) ||
          std::ranges::any_of(item.call_params, [&](type_id type) -> bool {
            return mentions_template_param(settle(type));
          });
      if (!written_in_template_params) {
        // The template named this call's instance itself.
        return;
      }
      auto replay = item;
      replay.call = clone_of(subst, item.call);
      replay.receiver = clone_of(subst, item.receiver);
      for (auto &type : replay.call_params) {
        if (type != k_unknown_type) {
          type = substitute_type(type, subst);
        }
      }
      if (replay.self_type != k_unknown_type) {
        replay.self_type = substitute_type(replay.self_type, subst);
      }
      for (auto *slots : {&replay.own.type_slots, &replay.own.const_slots}) {
        for (auto &[name, type] : *slots) {
          type = substitute_type(type, subst);
        }
      }
      // The template already stated the call's types, and this instance's
      // body has to give the same.
      const auto stated = settle(item.result_leaf);
      replay.result_leaf = stated == k_unknown_type || mentions_type_var(stated)
                               ? k_unknown_type
                               : substitute_type(stated, subst);
      replay.caller = nullptr;
      replay.sites = session_.instantiation_sites_;
      replay.probe = nullptr;
      replay.held = held_.id;
      replay.typed = true;
      pending_open_param_calls_.push_back(std::move(replay));
    });
  }
  pending_open_param_calls_.push_back(std::move(item));
}

/// Compiles `item.decl` for this call's argument types and points the call
/// at the instance.
auto checker::instantiate_open_param_call(
    const pending_open_param_call &item,
    const std::vector<type_id> &callee_types) -> void {
  const auto &decl = *item.decl;
  // The call is checked against the bounds the body implies, at the call,
  // before an instance is made — with what each argument is now, which may
  // be the caller's own type parameter.
  {
    auto given = std::vector<type_id>(decl.params.size(), k_unknown_type);
    for (size_t i = 0; i < decl.params.size() && i < item.call_params.size();
         ++i) {
      if (decl.params[i].type_annotation == nullptr) {
        given[i] = settle(item.call_params[i]);
      }
    }
    if (!check_implicit_call_bounds(item, given) || item.bound.has_value()) {
      return;
    }
  }
  auto seeds = std::vector<type_id>(decl.params.size(), k_unknown_type);
  auto suffix = std::string{};
  const auto symbolic = wants_symbolic_instance(item);
  for (size_t i = 0; i < decl.params.size(); ++i) {
    if (decl.params[i].type_annotation != nullptr || i >= callee_types.size() ||
        callee_types[i] == k_unknown_type) {
      continue;
    }
    // The callee's own leaf says nothing here — that is what made the
    // function generic — so the parameter's type is this call's argument.
    const auto type = settle(item.call_params[i]);
    if (mentions_type_var(type) ||
        (!symbolic && mentions_template_param(type))) {
      // Still open: the argument is itself an unsolved leaf, which is
      // either a parameter of an enclosing implicit generic (its own
      // instances re-check this call with a concrete type) or a literal
      // that already reported its own problem — or it is written in the
      // calling template's parameters, which names no instance.
      return;
    }
    seeds[i] = type;
    suffix += "$" + mangle_type_for_instance(type);
  }
  // A method's instance is named for its block's target (`point::tag$int64`,
  // the way `hir` names an impl member) and checked with the block's fixed
  // bindings and `self` in place; a free function's is its bare name.
  // A method of a generic block is named for its receiver as well
  // (`box::tag$box_int32_$int32`) and checked with the block's parameters
  // solved from it: one instance for both halves of the call.
  const auto block = open_call_block_bindings(item);
  const auto self_type = settle(item.self_type);
  const auto own = map_solution(
      decl, item.own, [&](type_id type) -> type_id { return settle(type); },
      /*allow_params=*/symbolic);
  if (!own.has_value()) {
    return;
  }
  auto solution = *own;
  auto scoped = type_scope{};
  if (item.method.has_value()) {
    scoped = item.method->fixed_type_params;
  }
  if (item.block_generic && mentions_type_var(self_type)) {
    return;
  }
  if (item.block_generic && !symbolic) {
    if (mentions_template_param(self_type)) {
      return;
    }
    scoped.merge(bindings_by_name(block));
    carry_impl_value_slots(*item.method, block, solution);
    solution.suffix = std::format("${}{}", mangle_type_for_instance(self_type),
                                  solution.suffix);
  }
  if ((item.block_generic || is_generic_template(decl)) && !symbolic) {
    const auto saved_file = file_.file_id_;
    file_.file_id_ = item.file;
    const auto bounds_hold =
        check_call_bounds(*item.call, decl, item.owner, item.decl_file,
                          solution, &scoped,
                          item.method.has_value() ? &*item.method : nullptr);
    file_.file_id_ = saved_file;
    if (!bounds_hold) {
      return;
    }
  }
  const auto *instance =
      symbolic ? symbolic_instance_for(item, seeds, self_type, block, *own)
      : item.method.has_value()
          ? find_or_check_generic_instance(
                *item.call, decl, item.owner, item.decl_file, solution,
                method_instance_name(
                    item.block_generic
                        ? std::string(session_.types_.entry(self_type).name)
                        : item.target_type_name,
                    decl.name, solution.suffix + suffix),
                &scoped, self_type, item.method->block_type_params, &seeds)
          : find_or_check_generic_instance(
                *item.call, decl, item.owner, item.decl_file, solution,
                decl.name + solution.suffix + suffix,
                /*fixed_type_params=*/nullptr, k_unknown_type,
                /*block_type_params=*/nullptr, &seeds);
  if (instance == nullptr) {
    return;
  }
  const auto *block_params =
      item.method.has_value() ? item.method->block_type_params : nullptr;
  const auto declared = signature_params(decl, item.owner,
                                         /*skip_self=*/false, block_params);
  const auto said = open_call_bindings(item);
  auto fn_params = std::vector<type_id>{};
  for (size_t i = 0; i < decl.params.size(); ++i) {
    fn_params.push_back(seeds[i] != k_unknown_type
                            ? seeds[i]
                            : substitute_solved(declared[i].type, said));
  }
  if (decl.return_type != nullptr) {
    if (item.call->callee != nullptr) {
      record_expr_type(
          *item.call->callee,
          session_.types_.fn_of(
              std::move(fn_params),
              substitute_solved(
                  signature_return_type(decl, item.owner, block_params),
                  said)));
    }
  } else {
    // The instance's body may not have been checked yet — it is queued —
    // so its result is read once the queue has drained.
    pending_open_results_.push_back(
        pending_open_result{.call = item.call,
                            .instance = instance,
                            .leaf = item.result_leaf,
                            .fn_params = std::move(fn_params),
                            .file = item.file,
                            .scoped_facts = item.scoped_facts,
                            .scoped_domains = item.scoped_domains,
                            .caller = item.caller,
                            .sites = item.sites,
                            .held = item.held});
  }
  auto record = resolved_callee{.decl = instance,
                                .owner_module = item.owner->module_name,
                                .impl_target_type = "",
                                .receiver = item.receiver};
  if (symbolic) {
    symbolic_calls_.insert_or_assign(item.call, std::move(record));
  } else {
    session_.resolved_callees_[item.call] = std::move(record);
  }
}

/// Hands each instantiated call the return type its instance's body
/// inferred, which is what the call's result leaf was waiting for.
auto checker::finish_open_results(bool last) -> void {
  auto pending = std::vector<pending_open_result>{};
  pending.swap(pending_open_results_);
  const auto saved_file = file_.file_id_;
  for (auto &item : pending) {
    const auto found = inferred_returns_.find(item.instance);
    const auto symbolic = symbolic_instances_.find(item.instance);
    if (symbolic != symbolic_instances_.end() &&
        (symbolic->second.failed || (last && !symbolic->second.checked))) {
      continue;
    }
    // An instance made by substitution has no result until its template
    // is checked, which may be in a file still to come.
    if (found == inferred_returns_.end() && !last) {
      pending_open_results_.push_back(std::move(item));
      continue;
    }
    const auto result =
        found != inferred_returns_.end() ? found->second : k_unknown_type;
    file_.file_id_ = item.file;
    if (item.leaf != k_unknown_type && result != k_unknown_type) {
      const auto *saved_template =
          std::exchange(function_.current_template_, item.caller);
      auto saved_facts = std::exchange(scoped_facts_, item.scoped_facts);
      auto saved_domains = std::exchange(scoped_domains_, item.scoped_domains);
      auto saved_sites =
          std::exchange(session_.instantiation_sites_, item.sites);
      // Directly, since the caller's type parameters are not in scope here.
      (void)leaf_engine_.unify(item.leaf, result, infer::k_no_cause);
      const auto held = held_scope{*this, item.held};
      type_mismatch(item.call->span, item.leaf, result,
                    "as the result of this call");
      session_.instantiation_sites_ = std::move(saved_sites);
      scoped_domains_ = std::move(saved_domains);
      scoped_facts_ = std::move(saved_facts);
      function_.current_template_ = saved_template;
    }
    if (item.call->callee != nullptr) {
      record_expr_type(
          *item.call->callee,
          session_.types_.fn_of(std::move(item.fn_params), result));
    }
  }
  file_.file_id_ = saved_file;
}

auto checker::waits_on_parameter(const ast::func_decl &decl, type_id number)
    -> bool {
  if (held_.probing != &decl || !leaf_ctxt_.is_open_number(number)) {
    return false;
  }
  return std::ranges::any_of(
      leaf_queue_.stalled(), [&](infer::obligation_id id) -> bool {
        const auto &goal = leaf_queue_.at(id);
        if (goal.kind != infer::obligation_kind::method_call ||
            pending_method_calls_[goal.payload].probe != &decl) {
          return false;
        }
        const auto touches = [&](type_id type) -> bool {
          auto vars = std::vector<type_id>{};
          auto seen = std::unordered_set<type_id>{};
          collect_type_vars(leaf_ctxt_.zonk(type), vars, seen);
          return std::ranges::contains(vars, number);
        };
        return !goal.binds.has_value() ||
               std::ranges::any_of(*goal.binds, touches);
      });
}

auto checker::ask_for_result(const pending_open_param_call &item,
                             std::vector<type_id> open) -> void {
  wire_leaf_queue();
  const auto payload = asked_calls_.size();
  asked_calls_.push_back(item);
  leaf_queue_.add(infer::obligation{
      .kind = infer::obligation_kind::call_result,
      .watches = std::move(open),
      .binds = std::vector<type_id>{item.result_leaf},
      .goal = std::format("the result of this call to `{}`", item.decl->name),
      .why = infer::k_no_cause,
      .payload = payload});
}

auto checker::note_unsaid_call(const ast::call_expr &call) -> void {
  if (function_.current_template_ != nullptr) {
    unsaid_calls_[function_.current_template_].push_back(&call);
  }
}

auto checker::has_unsaid_call(const ast::func_decl &tmpl) -> bool {
  const auto calls = unsaid_calls_.find(&tmpl);
  return calls != unsaid_calls_.end() &&
         std::ranges::any_of(calls->second, [&](const auto *call) -> bool {
           const auto found = session_.node_types_.find(call);
           if (found == session_.node_types_.end()) {
             return false;
           }
           const auto type = settle(found->second);
           return type == k_unknown_type || mentions_type_var(type);
         });
}

auto checker::awaits_member_result(const ast::func_decl &decl) -> bool {
  return decl.return_type == nullptr && has_unsaid_call(decl);
}

auto checker::await_instance_result(const ast::call_expr &call,
                                    const ast::func_decl &decl,
                                    const ast::func_decl &instance,
                                    type_id leaf,
                                    std::vector<type_id> fn_params) -> void {
  pending_open_results_.push_back(
      pending_open_result{.call = &call,
                          .instance = &instance,
                          .leaf = leaf,
                          .fn_params = std::move(fn_params),
                          .file = file_.file_id_});
  ask_for_result(
      pending_open_param_call{
          .call = &call, .decl = &decl, .result_leaf = leaf},
      {});
}

auto checker::resolve_call_result(const pending_open_param_call &item)
    -> infer::obligation_report {
  const auto done = infer::obligation_report{
      .outcome = infer::obligation_outcome::discharged};
  // A body checked twice makes the same call with another result leaf.
  const auto is_call = [&](const pending_open_result &pending) -> bool {
    return pending.call == item.call && pending.leaf == item.result_leaf;
  };
  if (const auto found = std::ranges::find_if(pending_open_results_, is_call);
      found != pending_open_results_.end()) {
    if (!mentions_type_var(settle(item.result_leaf))) {
      return done; // Known, and checked when the instance is made in turn.
    }
    // A template in the middle of its own check has no instance to ask.
    if (!bodies_in_progress_.contains(item.decl) ||
        implicit_signatures_.contains(item.decl)) {
      make_instance_now(*found->instance);
      finish_open_results();
    }
    if (std::ranges::none_of(pending_open_results_, is_call)) {
      return done;
    }
  } else if (state_open_result(item)) {
    return done;
  }
  return infer::obligation_report{
      .outcome = infer::obligation_outcome::waiting,
      .detail = std::format("the instance of `{}`", item.decl->name)};
}

auto checker::finish_open_results_of(const ast::node &root) -> void {
  auto calls = std::unordered_set<const ast::node *>{};
  ast::walk(root, [&](const ast::node &node) -> bool {
    if (node.kind == ast::node_kind::call_expr) {
      calls.insert(&node);
    }
    return node.kind != ast::node_kind::quote_expr;
  });
  auto wanted = std::vector<const ast::func_decl *>{};
  for (const auto &item : pending_open_results_) {
    if (calls.contains(item.call) && !inferred_returns_.contains(item.instance)) {
      wanted.push_back(item.instance);
    }
  }
  for (const auto *instance : wanted) {
    make_instance_now(*instance);
  }
  finish_open_results();
}

/// Drains both deferred queues until neither has anything left.
///
/// They feed each other, so neither can be drained once. Wiring a leaf
/// literal requests instances of its own, and checking an instance walks a
/// *cloned* body — whose `[]` is a different AST node from the template's
/// and mints a leaf of its own. Flushing leaves and then instances leaves
/// every instance's leaf queued behind the walk that is already over,
/// which surfaces as "this array literal's element count is not statically
/// known": the conversion was recorded for the template's node and never
/// for the clone's.
auto checker::flush_deferred() -> void {
  classify_param_decls();
  resolve_open_param_calls();
  // Before any instance is made: a template that fails makes none.
  run_implicit_rechecks();
  resolve_open_param_calls();
  // Leaf literals first, because a leaf minted in one function can be
  // pinned by a constraint in another in the same file, so they have to be
  // settled before anything reads a type off them.
  // Unconditionally, and before the loop: most leaves belong to no
  // deferred literal at all — an integer literal in an ordinary statement
  // is one — so gating the queue on there being a pending literal leaves
  // every one of them open, to be discovered by lowering as "no concrete
  // checked type is available for this node".
  (void)leaf_queue_.flush();
  flush_leaf_values();
  while (!pending_leaf_literals_.empty() || instances_.has_walks()) {
    flush_leaf_literals();
    flush_pending_instances();
  }
  finish_open_results();
  finish_pending_interp_segments();
  finish_template_call_args();
  // Deferred method calls last: every leaf that is ever going to be solved
  // has been by now, so a call still waiting here is one nothing answers.
  // A failure is not reported from here — the receiver's own literal has
  // already said "cannot tell what an empty `[]` is a list of", which is
  // the same mistake in the words the user can act on.
  if (leaf_queue_wired_) {
    (void)leaf_queue_.flush();
    // Running a call can request instances and wire literals of its own.
    while (!pending_leaf_literals_.empty() || instances_.has_walks()) {
      flush_leaf_literals();
      flush_pending_instances();
    }
    finish_open_results();
    finish_pending_interp_segments();
    finish_template_call_args();
  }
  // Last, once every leaf any template left is settled: the instances
  // made by substitution. Their elaborations request instances of their
  // own — walked or substituted — so this drains to a fixpoint.
  while (instances_.has_substitutions() || instances_.has_walks() ||
         !pending_leaf_literals_.empty()) {
    flush_substitutions();
    // A substituted instance's call to an implicit generic is queued by
    // its replay.
    resolve_open_param_calls();
    flush_leaf_literals();
    flush_pending_instances();
    finish_open_results();
    finish_pending_interp_segments();
  }
  report_open_lambda_params();
  finish_param_probes();
}

/// Checks every number literal whose type was still open at the literal
/// itself against the type it got: that an integer is in range, and that a
/// type parameter can only be types that hold the literal.
///
/// This is the half of literal checking that had to move with the type. A
/// range is a fact about a *type*, so `let x = 300` is a mistake only once
/// something says `int8`, and before the fixpoint has settled nothing has
/// said anything. Checking eagerly against the default is how a literal
/// about to be given a wider type got refused for not fitting one nobody
/// asked for.
auto checker::flush_leaf_values() -> void {
  auto pending = std::vector<pending_leaf_literal_value>{};
  pending.swap(pending_leaf_values_);
  const auto saved_file = file_.file_id_;
  const auto *saved_template = function_.current_template_;
  for (const auto &value : pending) {
    // In a function with unannotated parameters this pass only finds out what
    // the body needs. A literal nothing gave a type may have the type of a
    // parameter, which each instance knows.
    if (value.probed &&
        defaulted_leaves_.contains(leaf_ctxt_.find(value.leaf))) {
      continue;
    }
    const auto held = held_scope{*this, value.held};
    file_.file_id_ = value.file;
    function_.current_template_ = value.current_template;
    const auto type = strip_refs(leaf_ctxt_.zonk(value.leaf));
    if (session_.types_.entry(type).kind == type_kind::type_param_kind) {
      if (value.domains.has_value()) {
        const auto saved = std::exchange(scoped_domains_, *value.domains);
        (void)check_literal_as_param(*value.literal, type, value.negated);
        scoped_domains_ = saved;
      }
      continue;
    }
    if (value.literal->lit_kind == token_kind::int_lit) {
      check_integer_fit(*value.literal, type, value.negated);
    }
  }
  function_.current_template_ = saved_template;
  file_.file_id_ = saved_file;
}

/// Whether `item` is checked by walking its clone rather than substituted
/// from its template. Three kinds are: a function with unannotated
/// parameters (phase 8b), whose template is a probe rather than a check —
/// each instance is where its body is actually checked; a template that
/// calls such a function and cannot say what the call returns; and a
/// compile-time-only function, whose instance is the answer to a call
/// being checked right now and is evaluated, never compiled.
auto checker::walks_instance(const pending_instance &item) -> bool {
  if (item.clone_pairs == nullptr || item.open_params ||
      session_.comptime_only_functions_.contains(item.tmpl) ||
      has_unsaid_call(*item.tmpl)) {
    return true;
  }
  const auto open = open_param_decls_.find(item.tmpl);
  return open != open_param_decls_.end() && open->second;
}

template <typename Known>
auto checker::find_copied_bound_calls(const ast::clone_map &copies,
                                      Known &&known) -> void {
  for (const auto &[written, copy] : copies) {
    const auto call = bound_calls_.find(written);
    if (call == bound_calls_.end()) {
      continue;
    }
    auto bound = call->second;
    for (auto &arg : bound.trait_args) {
      arg = known(arg);
    }
    copied_bound_calls_.insert_or_assign(
        static_cast<const ast::call_expr *>(copy), std::move(bound));
  }
}

/// The checker's half of `instance_queue`.
class checker::instance_maker final : public instance_hooks {
public:
  explicit instance_maker(checker &owner) : checker_(&owner) {}

  auto walks(const pending_instance &item) -> bool override {
    return checker_->walks_instance(item);
  }

  auto answers_are_concrete(const pending_instance &item) -> bool override {
    return checker_->instance_answers_are_concrete(item);
  }

  auto check_clone(const pending_instance &item) -> void override {
    if (item.clone_pairs != nullptr) {
      auto subst = checker_->instance_subst_for(item);
      checker_->find_copied_bound_calls(
          *item.clone_pairs, [&](type_id type) -> type_id {
            return checker_->substitute_type(type, subst);
          });
    }
    checker_->with_instance_context(item, [&] -> void {
      checker_->check_function(*item.instance, /*at_module_scope=*/false);
    });
    if (item.symbolic) {
      checker_->symbolic_instances_.at(item.instance).checked = true;
    }
  }

  auto check_template(const pending_instance &item) -> void override {
    checker_->with_instance_context(item, [&] -> void {
      checker_->check_function(*item.tmpl, /*at_module_scope=*/false);
    });
  }

  auto substitute(pending_instance &item) -> void override {
    checker_->with_instance_context(
        item, [&] -> void { checker_->substitute_instance(item); });
  }

  auto record(const pending_instance &item) -> void override {
    if (!item.symbolic) {
      checker_->record_instance(item);
    }
  }

  auto walked(const pending_instance &item) -> void override {
    // The clone is a distinct `func_decl` from the template it came from,
    // so membership has to be propagated explicitly — see
    // `session_.comptime_only_functions_`'s doc comment; without this,
    // `hir::lower` would try to lower every instantiation of a compile-time-
    // only `static def` (e.g. `is_integer[int32]`) as if it were ordinary
    // runtime code, exactly the failure this set exists to prevent.
    auto &only = checker_->session_.comptime_only_functions_;
    if (only.contains(item.tmpl)) {
      only.insert(item.instance);
    }
  }

private:
  checker *checker_;
};

/// Makes the queued instance `instance` now, for compile-time code that is
/// about to run it, checking its template first if file order has not.
auto checker::make_instance_now(const ast::func_decl &instance) -> void {
  const auto *tmpl = instances_.queued_template(instance);
  if (tmpl == nullptr) {
    return;
  }
  // Not twice: a second check of a function with unannotated parameters would
  // read the parameters its first one gave names as types without bounds.
  if (!instances_.is_checked(*tmpl)) {
    check_item_for_comptime(*tmpl);
  }
  // An instance made by substitution copies its template's records, so the
  // template's own literals must be settled first.
  default_leaves_of(*tmpl);
  auto maker = instance_maker{*this};
  (void)instances_.make_queued_now(instance, maker);
}

/// Makes every queued instance whose template is checked, by substitution;
/// one whose template is not waits for it.
auto checker::flush_substitutions() -> void {
  auto maker = instance_maker{*this};
  instances_.flush_substitutions(maker);
}

/// Registers a made instance for lowering, and the template it came from.
auto checker::record_instance(const pending_instance &item) -> void {
  session_.const_generic_instances_.push_back(const_generic_instance{
      .decl = item.instance, .owner_module = item.owner->module_name});
  instance_templates_[item.instance] = item.tmpl;
  // In the order the template lists its parameters, which is the order of
  // its core function's `generic_params`.
  auto args = std::vector<type_id>{};
  const auto add = [&](const std::vector<ast::type_param> &params) -> bool {
    for (const auto &param : params) {
      if (param.name.empty()) {
        continue;
      }
      const auto answer = instance_answer(item, param.name);
      if (!answer.has_value()) {
        return false;
      }
      args.push_back(settle(*answer));
    }
    return true;
  };
  if ((item.block_type_params == nullptr || add(*item.block_type_params)) &&
      add(item.tmpl->type_params) && add_implicit_answers(item, args)) {
    instance_generic_args_[item.instance] = std::move(args);
  }
}

/// An implicit generic's instance answers each leaf of the template's
/// signature (`implicit_signature::open_params`) with the part of its own
/// checked signature at the leaf's position. True when every leaf is
/// answered, or the template has none.
auto checker::add_implicit_answers(const pending_instance &item,
                                   std::vector<type_id> &args) -> bool {
  const auto found = implicit_signatures_.find(item.tmpl);
  if (found == implicit_signatures_.end()) {
    return true;
  }
  const auto &signature = found->second;
  auto answers = std::unordered_map<type_id, type_id>{};
  const auto match = [&](this const auto &self, type_id pattern,
                         type_id answer) -> void {
    if (pattern == k_unknown_type || answer == k_unknown_type) {
      return;
    }
    const auto &want = session_.types_.entry(pattern);
    if (want.kind == type_kind::type_var_kind) {
      answers.try_emplace(pattern, settle(answer));
      return;
    }
    const auto &have = session_.types_.entry(answer);
    if (want.kind != have.kind || want.args.size() != have.args.size()) {
      return;
    }
    for (std::size_t i = 0; i < want.args.size(); ++i) {
      self(want.args[i], have.args[i]);
    }
    self(want.result, have.result);
  };
  for (std::size_t i = 0; i < signature.params.size() &&
                          i < item.instance->params.size();
       ++i) {
    const auto type =
        session_.node_types_.find(item.instance->params[i].pattern.get());
    if (type != session_.node_types_.end()) {
      match(signature.params[i], settle(type->second));
    }
  }
  if (const auto result = inferred_returns_.find(item.instance);
      result != inferred_returns_.end()) {
    match(signature.result, settle(result->second));
  }
  for (const auto &[leaf, param] : signature.open_params) {
    const auto answer = answers.find(leaf);
    if (answer == answers.end()) {
      return false;
    }
    args.push_back(answer->second);
  }
  return true;
}

auto checker::instance_answers_are_concrete(const pending_instance &item)
    -> bool {
  const auto concrete = [&](type_id answer) -> bool {
    return !mentions_abstract_type(settle(answer)) &&
           !mentions_template_param(settle(answer));
  };
  const auto all = [&](const auto &slots) -> auto {
    return std::ranges::all_of(
        slots, [&](const auto &slot) -> auto { return concrete(slot.second); });
  };
  return all(item.solution.type_slots) && all(item.solution.const_slots) &&
         (!item.fixed_type_params.has_value() || all(*item.fixed_type_params));
}

/// At the end of the session: instances whose template was never checked
/// in its own right.
auto checker::flush_unchecked_templates() -> void {
  auto maker = instance_maker{*this};
  instances_.flush_unchecked(maker);
}

auto checker::flush_pending_instances() -> void {
  flush_revealed();
  auto maker = instance_maker{*this};
  instances_.flush_walks(maker);
}

/// Makes one instance now, under the context captured at its request.
auto checker::check_instance(pending_instance &item) -> void {
  auto maker = instance_maker{*this};
  instances_.make_now(item, maker);
}

/// Runs `body` under the checker context captured at `item`'s request:
/// its module and file, its parameters' answers, `self`, the enclosing
/// type-parameter scopes, and the instantiation chain its diagnostics are
/// reported under. Never inside a template, whatever the caller was in.
template <typename Body>
auto checker::with_instance_context(pending_instance item, Body body) -> void {
  const auto saved_module = file_.module_;
  const auto saved_module_name = file_.module_name_;
  const auto saved_file_id = file_.file_id_;
  auto saved_const_slots = std::move(session_.const_param_slots_);
  auto saved_values = std::move(session_.const_param_values_);
  auto saved_type_slots = std::move(session_.type_param_slots_);
  const auto saved_contract = function_.in_contract_;
  const auto saved_postcondition = function_.in_postcondition_;
  const auto saved_self_type = function_.self_type_;
  const auto saved_block_type_params = session_.enclosing_block_type_params_;
  auto saved_type_params = std::move(function_.type_params_);
  auto saved_sites = std::move(session_.instantiation_sites_);
  const auto saved_template =
      std::exchange(function_.current_template_, nullptr);
  auto saved_facts = std::exchange(scoped_facts_, {});
  auto saved_domains = std::exchange(scoped_domains_, {});
  // Its own check, whatever check the code that asked for it is part of, and
  // code that can be reached, whatever branch that code stands in.
  const auto held = held_scope{*this, 0};
  const auto saved_speculative =
      std::exchange(function_.in_speculative_static_branch_, 0);
  const auto saved_unreachable =
      std::exchange(function_.in_known_unreachable_code_, false);
  if (item.symbolic) {
    const auto &known = symbolic_contexts_.at(item.instance);
    scoped_facts_ = known.facts;
    scoped_domains_ = known.domains;
  }

  session_.enclosing_block_type_params_ = item.block_type_params;
  file_.module_ = item.owner;
  // The name goes with the module: visibility reads it, and an instance
  // checked after another module's body must not see that module's privates.
  if (item.owner != nullptr) {
    file_.module_name_ = item.owner->module_name;
  }
  if (!session_.types_.is_unknown(item.self_type)) {
    function_.self_type_ = item.self_type;
  }
  if (item.decl_file.has_value()) {
    file_.file_id_ = *item.decl_file;
  }
  // Both kinds of binding go in together: `push_type_params` consults the
  // two maps side by side, so a mixed template's `n` interns as its
  // constant and its `T` as its concrete type in the same scope.
  session_.const_param_slots_ = item.solution.const_slots;
  session_.const_param_values_ = item.solution.values;
  session_.type_param_slots_ = item.solution.type_slots;
  function_.in_contract_ = false;
  function_.in_postcondition_ = false;
  function_.type_params_ = std::move(item.enclosing_type_params);
  if (item.fixed_type_params.has_value()) {
    function_.type_params_.push_back(*item.fixed_type_params);
  }
  const auto *saved_default = std::exchange(function_.default_of_, nullptr);
  auto saved_assoc = function_.self_assoc_types_;
  if (const auto origin = trait_defaults_.find(item.tmpl);
      origin != trait_defaults_.end()) {
    // A copy of a trait's default reads the trait's parameters and `self`'s
    // associated types as this instance's impl gives them.
    function_.default_of_ = origin->second.impl;
    auto self = method_selves_.at(item.tmpl); // copy: projecting can add methods
    auto answers = param_subst{};
    if (item.block_type_params != nullptr) {
      for (const auto &param : *item.block_type_params) {
        if (const auto answer = instance_answer(item, param.name)) {
          answers.emplace(param_id(param), *answer);
        }
      }
    }
    for (auto &arg : self.trait_args) {
      arg = substitute_solved(arg, answers);
    }
    function_.type_params_.push_back(default_trait_params(self));
    function_.self_assoc_types_ =
        assoc_types_for(function_.self_type_, *self.trait, self.trait_args);
  }
  session_.instantiation_sites_ = std::move(item.sites);

  body();

  function_.in_known_unreachable_code_ = saved_unreachable;
  function_.in_speculative_static_branch_ = saved_speculative;
  function_.default_of_ = saved_default;
  function_.self_assoc_types_ = std::move(saved_assoc);
  function_.current_template_ = saved_template;
  scoped_domains_ = std::move(saved_domains);
  scoped_facts_ = std::move(saved_facts);
  session_.instantiation_sites_ = std::move(saved_sites);
  function_.type_params_ = std::move(saved_type_params);
  function_.self_type_ = saved_self_type;
  session_.enclosing_block_type_params_ = saved_block_type_params;
  function_.in_postcondition_ = saved_postcondition;
  function_.in_contract_ = saved_contract;
  session_.type_param_slots_ = std::move(saved_type_slots);
  session_.const_param_values_ = std::move(saved_values);
  session_.const_param_slots_ = std::move(saved_const_slots);
  file_.file_id_ = saved_file_id;
  file_.module_name_ = saved_module_name;
  file_.module_ = saved_module;
}

auto checker::restate_trait_defaults(const ast::call_expr &call,
                                     const call_callee &bound, type_id self,
                                     std::vector<type_id> trait_args,
                                     const ast::func_decl &impl_method,
                                     const generic_solution &own) -> void {
  if (bound.trait == nullptr || !session_.call_argument_mappings_.contains(&call)) {
    return;
  }
  const auto &trait = *bound.trait;
  const auto &method = *bound.decl;
  // The answers to the parameters of the trait and of the method, under the
  // names the trait gives them.
  auto answers = generic_solution{};
  auto by_id = param_subst{};
  const auto answer = [&](const ast::type_param &param, type_id type) -> void {
    by_id.emplace(param_id(param), type);
    const auto entry = session_.types_.entry(type); // copy: binding can intern
    if (entry.kind == type_kind::const_value_kind) {
      bind_generic_constant(answers, param, entry.result, entry.value.constant);
    } else {
      bind_generic_type(answers, param, type);
    }
  };
  if (trait_args.size() == trait.type_params.size()) {
    for (size_t i = 0; i < trait_args.size(); ++i) {
      answer(trait.type_params[i], trait_args[i]);
    }
  } else if (!trait.type_params.empty() &&
             trait.type_params.front().higher_kinded_arity > 0) {
    answer(trait.type_params.front(), self);
  }
  for (size_t i = 0;
       i < method.type_params.size() && i < impl_method.type_params.size();
       ++i) {
    const auto &name = impl_method.type_params[i].name;
    for (const auto *slots : {&own.type_slots, &own.const_slots}) {
      if (const auto found = slots->find(name); found != slots->end()) {
        answer(method.type_params[i], found->second);
      }
    }
  }

  const auto count =
      session_.call_argument_mappings_.at(&call).args_by_param.size();
  for (size_t i = 0; i < count; ++i) {
    const auto &mapping = session_.call_argument_mappings_.at(&call);
    const auto *value = mapping.defaults_by_param[i];
    if (mapping.args_by_param[i] != nullptr || value == nullptr) {
      continue;
    }
    const auto param =
        std::ranges::find_if(method.params, [&](const auto &item) -> bool {
          return item.default_value.get() == value;
        });
    if (param == method.params.end() || param->type_annotation == nullptr ||
        !trait_default_is_open(*param, method, trait)) {
      continue;
    }
    if (std::ranges::contains(restating_, value)) {
      error_with_help(value->span, "this default value needs itself",
                      std::format("a call here leaves out `{}` again",
                                  param_name_of(*param)),
                      "Pass the argument in that call.");
      return;
    }
    auto copies = ast::clone_map{};
    auto restated = ast::clone_expr(*value, &copies);
    if (!restated.has_value()) {
      error_with_help(
          call.span,
          std::format("cannot use the default of `{}` in a call through a "
                      "bound",
                      param_name_of(*param)),
          restated.error().message, "Pass the argument.");
      return;
    }
    const auto *written = restated->get();
    session_.restated_defaults_.push_back(std::move(*restated));
    find_copied_bound_calls(copies, [&](type_id type) -> type_id {
      return substitute_solved(type, by_id);
    });
    restating_.push_back(value);
    at_module_level(*bound.owner, bound.decl_file, [&] -> void {
      with_instance_context(
          pending_instance{.tmpl = &method,
                           .owner = bound.owner,
                           .decl_file = bound.decl_file,
                           .solution = answers,
                           .fixed_type_params = std::nullopt,
                           .self_type = self,
                           .block_type_params = &trait.type_params,
                           .sites = session_.instantiation_sites_,
                           .enclosing_type_params = {},
                           .clone_pairs = nullptr},
          [&] -> void {
            push_type_params(trait.type_params);
            push_type_params(method.type_params);
            bind_value_params(trait.type_params);
            bind_value_params(method.type_params);
            function_.self_assoc_types_ =
                assoc_types_for(self, trait, trait_args);
            const auto wanted =
                resolve_type(*param->type_annotation, declared_resolve_ctx());
            const auto found = infer_expr(*written, wanted);
            type_mismatch(value->span, wanted, found, "for this default value",
                          nullptr, written);
            pop_type_params();
            pop_type_params();
          });
    });
    restating_.pop_back();
    session_.call_argument_mappings_.at(&call).defaults_by_param[i] = written;
  }
}

} // namespace cinder::semantic::detail
