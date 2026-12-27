#include "checker.h"

// ==========================================================================
//  Calls that name the trait — `shape.describe(s)`
//
//  The receiver is the first argument, and the call is otherwise the one
//  `s.describe()` makes: `infer_receiver_call` checks both, and a prefix
//  only narrows which methods are looked at.
// ==========================================================================

namespace cinder::semantic::detail {

namespace {

/// Whether `trait` is over type constructors (`trait monad[M[_]]`).
[[nodiscard]] auto is_over_constructors(const ast::trait_decl &trait) -> bool {
  return !trait.type_params.empty() &&
         trait.type_params.front().higher_kinded_arity > 0;
}

} // namespace

auto checker::written_args(const ast::call_expr &call) const
    -> std::span<const ast::call_arg> {
  const auto args = std::span<const ast::call_arg>{call.args};
  return receiver_first_calls_.contains(&call) && !args.empty()
             ? args.subspan(1)
             : args;
}

auto checker::receiver_of(const ast::call_expr &call,
                          const ast::field_expr &field) const
    -> const ast::expr * {
  return receiver_first_calls_.contains(&call) && !call.args.empty()
             ? call.args.front().value.get()
             : field.object.get();
}

auto checker::prefix_admits(const trait_prefix &prefix, type_id type,
                            const ast::trait_decl *trait,
                            const std::vector<type_id> &args) -> bool {
  if (trait != prefix.trait) {
    return false;
  }
  const auto same = [&](const std::vector<type_id> &wanted) -> bool {
    return std::ranges::equal(wanted, args,
                              [this](type_id one, type_id other) -> bool {
                                return settle(one) == settle(other);
                              });
  };
  if (prefix.named != nullptr) {
    return std::ranges::any_of(required_args(prefix, type), same);
  }
  return prefix.args.empty() || same(prefix.args);
}

auto checker::required_args(const trait_prefix &prefix, type_id type)
    -> std::vector<std::vector<type_id>> {
  type = strip_refs(settle(type));
  auto written = prefix;
  written.trait = prefix.named;
  written.args = prefix.named_args;
  written.named = nullptr;
  auto required = std::vector<type_fact>{};
  if (session_.types_.entry(type).kind == type_kind::type_param_kind) {
    for (const auto &fact : facts_of(type)) {
      if (prefix_admits(written, type, fact.trait, fact.args)) {
        add_fact_closure(*fact.trait, fact.args, required);
      }
    }
  }
  for (const auto &match : impls_for(type, written.trait, written.args)) {
    add_fact_closure(*written.trait, match.args, required);
  }
  if (builtin_has_trait(type, *written.trait)) {
    add_fact_closure(*written.trait, {}, required);
  }
  auto args = std::vector<std::vector<type_id>>{};
  for (auto &fact : required) {
    if (fact.trait == prefix.trait) {
      args.push_back(std::move(fact.args));
    }
  }
  return args;
}

auto checker::prefix_impls(const trait_prefix &prefix, type_id type)
    -> std::vector<impl_match> {
  if (prefix.named == nullptr) {
    return impls_for(type, prefix.trait, prefix.args);
  }
  auto matches = std::vector<impl_match>{};
  for (const auto &args : required_args(prefix, type)) {
    for (auto &match : impls_for(type, prefix.trait, args)) {
      if (!std::ranges::contains(matches, match.impl, &impl_match::impl)) {
        matches.push_back(std::move(match));
      }
    }
  }
  return matches;
}

auto checker::prefixed_method(type_id type, const trait_prefix &prefix,
                              std::string_view name) -> const method_entry * {
  type = strip_refs(settle(type));
  if (prefix.named == nullptr) {
    if (const auto *method =
            trait_method(type, prefix.trait, prefix.args, name)) {
      return method;
    }
  }
  for (const auto &match : prefix_impls(prefix, type)) {
    if (const auto *method = impl_method(type, *match.impl, name)) {
      return method;
    }
  }
  // `str` has its `eq` and `cmp` from an `extend` block, with no impl.
  if (builtin_has_trait(type, *prefix.trait) &&
      (prefix.named == nullptr || !required_args(prefix, type).empty())) {
    return resolve_method(type, name, is_library_extension).method;
  }
  return nullptr;
}

auto checker::has_prefixed_method(type_id type, const trait_prefix &prefix)
    -> bool {
  type = strip_refs(settle(type));
  const auto kind = session_.types_.entry(type).kind;
  if (kind == type_kind::type_param_kind ||
      kind == type_kind::existential_kind) {
    return true; // Bounds decide what these offer.
  }
  if (mentions_type_var(type)) {
    // An impl for `box[int32]` may or may not be the one of a `box[?]`.
    return std::ranges::any_of(prefix_impls(prefix, type),
                               &impl_match::certain);
  }
  return prefixed_method(type, prefix, prefix.method->name) != nullptr;
}

// ==========================================================================
//  Reading the trait's name
// ==========================================================================

auto checker::infer_trait_call(const ast::call_expr &call,
                               const ast::field_expr &field)
    -> std::optional<type_id> {
  // `conv[int64]`, `pairs[str, int32]`: brackets on the trait.
  auto brackets = explicit_generic_args{};
  const auto *named = field.object.get();
  const auto *applied = ast::as<const ast::call_expr>(named);
  if (named->kind == ast::node_kind::index_expr ||
      (applied != nullptr && applied->bracketed)) {
    named = explicit_generic_callee(*named, brackets);
  }
  auto path = std::vector<std::string>{};
  if (named == nullptr) {
    return std::nullopt;
  }
  if (const auto *ident = ast::as<const ast::ident_expr>(named)) {
    path = {ident->name};
  } else if (const auto *dotted = ast::as<const ast::module_path_expr>(named)) {
    path = dotted->segments;
  }
  // A local name or a type parameter is nearer than any declaration.
  if (path.empty() || find_value_in_scopes(path.front()).binding != nullptr ||
      path.front() == "self" ||
      (path.size() == 1 ? lookup_type_param(path.front()).has_value()
                        : dotted_root_is_value(path.front()))) {
    return std::nullopt;
  }
  const auto found = find_trait_decl(path);
  if (!found.has_value()) {
    return std::nullopt;
  }
  check_path_visible(path, field.object->span);
  const auto &trait = *found->ref.decl;
  const ast::func_decl *method = nullptr;
  for (const auto &item : trait.items) {
    const auto *member = ast::as<const ast::func_decl>(item.get());
    if (member != nullptr && member->name == field.field_name) {
      method = member;
    }
  }
  const auto spelled = join_strings(path, ".");
  // A method the trait does not declare is one of a trait it requires.
  auto inherited = std::optional<trait_prefix>{};
  if (method == nullptr) {
    auto own = std::vector<type_id>{};
    for (const auto &param : trait.type_params) {
      own.push_back(param_id(param));
    }
    auto required = find_required_method(field, trait, own, spelled);
    if (!required.has_value()) {
      infer_call_args_loosely(call);
      return required.error();
    }
    if (!required->has_value()) {
      return std::nullopt; // Reported once nothing else has the name either.
    }
    inherited = *std::move(*required);
    method = inherited->method;
  }

  if (path.size() == 1 &&
      !find_by_name(&module_members::traits, path.front()).has_value()) {
    // A trait of the prelude, which gives way to what the file declares or
    // imports.
    if (find_module_scope_value(path.front()).has_value() ||
        find_type_decl_by_name(path.front()).has_value() ||
        find_path_function(path, field.field_name).has_value()) {
      return std::nullopt;
    }
  } else if (report_trait_name_clash(field, path)) {
    infer_call_args_loosely(call);
    return k_error_type;
  }

  auto prefix = trait_prefix{.trait = &trait,
                             .method = method,
                             .args = {},
                             .spelled = spelled};
  if (!brackets.empty()) {
    auto args = trait_prefix_args(trait, brackets, spelled, field.object->span);
    if (!args.has_value()) {
      infer_call_args_loosely(call);
      return k_error_type;
    }
    prefix.args = *std::move(args);
  }
  if (inherited.has_value()) {
    prefix.named = &trait;
    prefix.trait = inherited->trait;
    prefix.named_args = std::exchange(prefix.args, {});
  }

  if (is_standard_drop(prefix.trait)) {
    return refuse_drop_call(call);
  }
  if (method->params.empty() ||
      param_name_of(method->params.front()) != "self") {
    return infer_trait_static_call(call, field, prefix);
  }
  if (call.args.empty() || call.args.front().name.has_value() ||
      call.args.front().value == nullptr) {
    error_with_help(
        call.args.empty() ? call.span : call.args.front().span,
        std::format("`{}.{}` needs a value to call `{}` on", spelled,
                    field.field_name, field.field_name),
        call.args.empty() ? "no value is given"
                          : "the first argument is the value, without a name",
        std::format("The first argument takes the place of `self`: "
                    "`{0}.{1}(x)` calls the `{1}` that `x` has from `{0}`.",
                    spelled, field.field_name));
    infer_call_args_loosely(call);
    return k_error_type;
  }
  receiver_first_calls_.insert(&call);
  return infer_receiver_call(call, field, *call.args.front().value, &prefix);
}

auto checker::find_required_method(const ast::field_expr &field,
                                   const ast::trait_decl &trait,
                                   const std::vector<type_id> &args,
                                   std::string_view spelled)
    -> std::expected<std::optional<trait_prefix>, type_id> {
  auto closure = std::vector<type_fact>{};
  add_fact_closure(trait, args, closure);
  auto found = std::vector<trait_prefix>{};
  for (const auto &fact : closure) {
    // One trait required twice, at two arguments or by two ways, is one.
    if (std::ranges::contains(found, fact.trait, &trait_prefix::trait)) {
      continue;
    }
    for (const auto &item : fact.trait->items) {
      const auto *method = ast::as<const ast::func_decl>(item.get());
      if (method != nullptr && method->name == field.field_name) {
        found.push_back(trait_prefix{.trait = fact.trait, .method = method});
      }
    }
  }
  if (found.empty()) {
    return std::optional<trait_prefix>{};
  }
  if (found.size() == 1) {
    return std::optional{std::move(found.front())};
  }
  auto listed = std::vector<std::string>{};
  auto calls = std::vector<std::string>{};
  auto diag = diagnostic(diagnostic_level::error,
                         std::format("`{}.{}` could mean more than one method",
                                     spelled, field.field_name),
                         file_.file_id_);
  diag.with_label(field.span,
                  std::format("`{}` requires more than one trait with a `{}`",
                              spelled, field.field_name));
  for (const auto &one : found) {
    const auto name = trait_spelling(*one.trait);
    listed.push_back(std::format("`{}`", name));
    if (!is_standard_drop(one.trait)) { // which no call may name
      calls.push_back(std::format("`{}.{}(...)`", name, field.field_name));
    }
    diag.children.push_back(
        diagnostic(
            diagnostic_level::note,
            std::format("`{}` declares `{}` here", name, field.field_name),
            trait_home(*one.trait).second)
            .with_label(one.method->span, "one of the methods"));
  }
  diag.with_help(std::format(
      "`{}` has no `{}` of its own, and {} each have one. Name the trait that "
      "is meant: {}.",
      spelled, field.field_name, join_strings(listed, " and "),
      join_strings(calls, " or ")));
  emit_diag(diag);
  mark_error();
  return std::unexpected{k_error_type};
}

auto checker::report_trait_name_clash(const ast::field_expr &field,
                                      const std::vector<std::string> &path)
    -> bool {
  const auto single = path.size() == 1;
  const auto &name = path.back();
  auto other = std::string{};
  auto at = std::optional<std::pair<file_id_type, source_span>>{};
  if (const auto function = find_path_function(path, field.field_name)) {
    other = std::format("the module `{}`, which has a function `{}`",
                        function->owner->module_name, field.field_name);
    at.emplace(function->file_id, function->decl->span);
  } else if (single) {
    if (const auto value = find_module_scope_value(name)) {
      other = value->function != nullptr ? "a function" : "a `static`";
    } else if (find_type_decl_by_name(name).has_value() ||
               is_builtin_scalar_name(name) ||
               builtin_generic_arity(name).has_value()) {
      other = "a type";
    }
  } else if (find_by_path(&module_members::functions, path).has_value()) {
    other = "a function";
  } else if (find_by_path(&module_members::statics, path).has_value()) {
    other = "a `static`";
  } else if (find_type_decl_by_path(path).has_value()) {
    other = "a type";
  }
  if (other.empty()) {
    return false;
  }
  const auto spelled = join_strings(path, ".");
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("`{}` means more than one thing here", spelled),
      file_.file_id_);
  diag.with_label(field.object->span,
                  std::format("a trait that has `{}`, and also {}",
                              field.field_name, other));
  if (at.has_value()) {
    diag.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("`{}` is also declared here", field.field_name),
                   at->first)
            .with_label(at->second, "this function"));
  }
  diag.with_help(std::format(
      "`{0}.{1}(...)` could call the `{1}` of the trait, or something of the "
      "other `{0}`. Rename one of the two, or import one under another name "
      "with `use ... as ...`.",
      spelled, field.field_name));
  emit_diag(diag);
  mark_error();
  return true;
}

auto checker::trait_prefix_args(const ast::trait_decl &trait,
                                const explicit_generic_args &written,
                                std::string_view spelled, source_span span)
    -> std::optional<std::vector<type_id>> {
  const auto &params = trait.type_params;
  if (is_over_constructors(trait)) {
    error_with_help(
        span,
        std::format("`{}` takes no arguments in a call", spelled),
        "an impl of this trait is for a type constructor",
        std::format("`{}` is a parameter that stands for what the trait is "
                    "implemented for. Drop the brackets, or call the method "
                    "on the constructor, like `option.pure(x)`.",
                    params.front().name));
    return std::nullopt;
  }
  if (written.size() != params.size()) {
    error_with_help(
        span,
        params.empty()
            ? std::format("trait `{}` takes no arguments", spelled)
            : std::format("trait `{}` takes {} argument{}, found {}", spelled,
                          params.size(), params.size() == 1 ? "" : "s",
                          written.size()),
        "wrong number of trait arguments",
        params.empty()
            ? std::string("Drop the brackets.")
            : std::string("Give every argument, or drop the brackets to let "
                          "the call's arguments and result say them."));
    return std::nullopt;
  }
  auto args = std::vector<type_id>{};
  for (size_t i = 0; i < written.size(); ++i) {
    const auto &arg = written[i];
    if (params[i].is_value_param) {
      const auto floor = errors_emitted_;
      const auto value = resolve_value_arg(*arg.value, params[i],
                                           current_resolve_ctx(), arg.span);
      if (value == k_error_type || errors_emitted_ != floor) {
        return std::nullopt;
      }
      args.push_back(value);
      continue;
    }
    auto reported = false;
    const auto type = explicit_type_argument(arg, &reported);
    if (!type.has_value()) {
      if (!reported) {
        error_with_help(
            arg.span,
            std::format("cannot read this as the `{}` of `{}`", params[i].name,
                        spelled),
            "not a type",
            std::format("`{}` stands for a type, like `{}[int32]`.",
                        params[i].name, spelled));
      }
      return std::nullopt;
    }
    args.push_back(*type);
  }
  return args;
}

// ==========================================================================
//  Methods without `self`
// ==========================================================================

auto checker::trait_subject(const ast::trait_decl &trait) -> type_id {
  return is_over_constructors(trait) ? param_id(trait.type_params.front())
                                     : session_.types_.type_param("self");
}

auto checker::bound_trait_args(const ast::trait_decl &trait, type_id subject,
                               std::vector<type_id> args)
    -> std::vector<type_id> {
  if (is_over_constructors(trait)) {
    args.assign(1, subject);
  }
  return args;
}

auto checker::trait_terms_of(const ast::trait_decl &trait,
                             const ast::func_decl &method,
                             const std::vector<type_id> &args)
    -> trait_method_terms {
  const auto [owner, file] = trait_home(trait);
  const auto subject = trait_subject(trait);
  const auto callee = call_callee{.form = callee_form::bound_member,
                                  .decl = &method,
                                  .owner = owner,
                                  .decl_file = file,
                                  .trait = &trait,
                                  .trait_args =
                                      bound_trait_args(trait, subject, args),
                                  .self_type = subject};
  auto sig = bound_callee_signature(callee);
  auto terms = trait_method_terms{};
  terms.subject = subject;
  if (method.return_type != nullptr) {
    terms.result = substitute_solved(
        in_bound_scope(callee, /*trait_file=*/true,
                       [&] -> type_id {
                         return signature_return_type(method, owner,
                                                      &trait.type_params);
                       }),
        sig.seed);
  }
  terms.params = std::move(sig.params);
  return terms;
}

auto checker::tells_param(type_id pattern, type_id param) -> bool {
  if (pattern == param) {
    return true;
  }
  const auto entry = session_.types_.entry(pattern); // copy: may intern below
  if (entry.trait != nullptr) {
    return false;
  }
  const auto tells = [&](type_id part) -> bool {
    return tells_param(part, param);
  };
  if (std::ranges::any_of(entry.args, tells)) {
    return true;
  }
  switch (entry.kind) {
  case type_kind::fn_kind:
  case type_kind::ref_kind:
  case type_kind::ptr_kind:
  case type_kind::array_kind:
  case type_kind::param_app_kind:
    return entry.result != k_unknown_type && tells(entry.result);
  default:
    return false;
  }
}

auto checker::signature_names_self(const ast::trait_decl &trait,
                                   std::string_view name) -> bool {
  for (const auto &item : trait.items) {
    const auto *method = ast::as<const ast::func_decl>(item.get());
    if (method == nullptr || method->name != name) {
      continue;
    }
    const auto terms = trait_terms_of(trait, *method, {});
    return tells_param(terms.result, terms.subject) ||
           std::ranges::any_of(
               terms.params, [&](const fn_param_info &param) -> bool {
                 return tells_param(param.type, terms.subject);
               });
  }
  return false;
}

auto checker::impl_target_at_args(const trait_prefix &prefix,
                                  const param_subst &bindings)
    -> std::optional<type_id> {
  const auto &params = prefix.trait->type_params;
  auto args = prefix.args;
  if (args.empty()) {
    for (const auto &param : params) {
      const auto known = bindings.find(param_id(param));
      args.push_back(known != bindings.end() ? settle(known->second)
                                             : k_unknown_type);
    }
  }
  if (std::ranges::all_of(args, [this](type_id arg) -> bool {
        return session_.types_.is_unknown(arg);
      })) {
    return std::nullopt;
  }
  index_impls();
  const auto known = impls_by_trait_.find(prefix.trait);
  if (known == impls_by_trait_.end()) {
    return std::nullopt;
  }
  auto target = std::optional<type_id>{};
  // A copy: reading a header can add the impls of another module.
  const auto records = known->second;
  for (auto *record : records) {
    if (record->ref.decl == nullptr || !read_impl_header(*record) ||
        record->args.size() != args.size()) {
      continue;
    }
    auto fits = true;
    for (size_t i = 0; i < args.size(); ++i) {
      fits = fits && impl_pattern_meets(*record, record->args[i], args[i]);
    }
    if (!fits) {
      continue;
    }
    if (target.has_value() || mentions_type_param(record->target)) {
      return std::nullopt;
    }
    target = record->target;
  }
  return target;
}

auto checker::infer_trait_static_call(const ast::call_expr &call,
                                      const ast::field_expr &field,
                                      const trait_prefix &prefix) -> type_id {
  const auto &trait = *prefix.trait;
  const auto terms = trait_terms_of(trait, *prefix.method, prefix.args);
  const auto over_constructors =
      terms.subject != session_.types_.type_param("self");
  auto bindings = param_subst{};
  const auto solve = [&](type_id pattern, type_id concrete) -> void {
    pattern = strip_refs(pattern);
    concrete = strip_refs(settle(concrete));
    match_params(pattern, concrete, bindings);
    // In the trait's own default body, `self` stands for itself.
    if (tells_param(pattern, terms.subject) &&
        tells_param(concrete, terms.subject)) {
      bindings.try_emplace(terms.subject, terms.subject);
    }
  };
  const auto subject = [&] -> std::optional<type_id> {
    const auto found = bindings.find(terms.subject);
    if (found == bindings.end()) {
      return std::nullopt;
    }
    const auto type = strip_refs(settle(found->second));
    return session_.types_.is_unknown(type) || type == k_error_type
               ? std::nullopt
               : std::optional{type};
  };

  // The arguments first, each checked once, here. A number literal alone
  // leaves the type wanted of the result to say which number it is.
  auto literal = std::optional<type_id>{};
  const auto says_something = [&](type_id type) -> bool {
    return tells_param(type, terms.subject) ||
           std::ranges::any_of(trait.type_params,
                               [&](const ast::type_param &param) -> bool {
                                 return tells_param(type, param_id(param));
                               });
  };
  for (size_t i = 0; i < call.args.size() && !subject().has_value(); ++i) {
    const auto &arg = call.args[i];
    const fn_param_info *param = nullptr;
    if (arg.name.has_value()) {
      const auto at =
          std::ranges::find(terms.params, *arg.name, &fn_param_info::name);
      param = at != terms.params.end() ? &*at : nullptr;
    } else if (i < terms.params.size()) {
      param = &terms.params[i];
    }
    if (param == nullptr || arg.value == nullptr ||
        takes_type_from_use(*arg.value) || !says_something(param->type)) {
      continue;
    }
    const auto have = infer_expr(*arg.value, k_unknown_type);
    if (have == k_error_type) {
      infer_call_args_loosely(call);
      return k_error_type;
    }
    replayed_exprs_.insert_or_assign(arg.value.get(), have);
    solve(param->type, have);
    if (const auto found = bindings.find(terms.subject);
        found != bindings.end() &&
        leaf_ctxt_.is_open_number(strip_refs(settle(found->second)))) {
      literal = strip_refs(settle(found->second));
      bindings.erase(found);
    }
  }
  if (const auto expected = session_.call_expected_types_.find(&call);
      expected != session_.call_expected_types_.end() &&
      !subject().has_value()) {
    solve(terms.result, expected->second);
  }
  auto type = subject();
  if (!type.has_value() && literal.has_value()) {
    type = default_number(*literal);
  }
  if (!type.has_value()) {
    type = impl_target_at_args(prefix, bindings);
  }
  if (!type.has_value()) {
    const auto by_result = tells_param(terms.result, terms.subject);
    const auto *dots = call.args.empty() ? "" : "...";
    error_with_help(
        call.span,
        std::format("cannot tell which `{}` this call to `{}` means",
                    prefix.spelled, field.field_name),
        "nothing here says which type's it is",
        std::format(
            "`{0}` takes no `self`, so {1} which impl of `{2}` the call "
            "means. {3}",
            field.field_name,
            by_result ? "its arguments or the type wanted of its result say"
                      : "only its arguments could say",
            prefix.spelled,
            by_result
                ? std::format("Give the result a type, like `let x: some_type "
                              "= {0}.{1}({2})`, or call it on the type: "
                              "`some_type.{1}({2})`.",
                              prefix.spelled, field.field_name, dots)
                : std::format("Call it on the type: `some_type.{}({})`.",
                              field.field_name, dots)));
    infer_call_args_loosely(call);
    return k_error_type;
  }

  if (is_rigid_param(*type) &&
      !only_blanket_provides(*type, field.field_name, /*takes_self=*/false,
                             &prefix)) {
    const auto callee =
        find_bound_callee(call, field, *type, /*receiver_node=*/nullptr,
                          &prefix);
    return callee.has_value() ? check_call(call, *callee) : k_error_type;
  }
  if (over_constructors && !terms.params.empty() && !call.args.empty() &&
      !call.args.front().name.has_value() &&
      call.args.front().value != nullptr &&
      session_.types_.entry(strip_refs(terms.params.front().type)).kind ==
          type_kind::param_app_kind) {
    // `monad.bind(m, f)` is `m.bind(f)`, whose receiver fills `ma: M[A]`.
    receiver_first_calls_.insert(&call);
    return infer_receiver_call(call, field, *call.args.front().value, &prefix);
  }
  const auto *method = prefixed_method(*type, prefix, field.field_name);
  if (method == nullptr) {
    report_missing_prefix_impl(call.span, *type, prefix);
    infer_call_args_loosely(call);
    return k_error_type;
  }
  // A constructor leaves its arguments to the call.
  const auto found = static_member_callee(
      call, field, *method, *type, over_constructors ? k_unknown_type : *type,
      over_constructors ? std::string(session_.types_.entry(*type).name)
                        : session_.types_.display(*type),
      &prefix);
  const auto *callee = std::get_if<call_callee>(&found);
  return callee != nullptr ? check_call(call, *callee) : k_error_type;
}

// ==========================================================================
//  Diagnostics
// ==========================================================================

auto checker::trait_spelling(const ast::trait_decl &trait) -> std::string {
  const auto names_it = [&](const std::string &local) -> bool {
    const auto found = find_trait_decl({local});
    return found.has_value() && found->ref.decl == &trait;
  };
  if (names_it(trait.name)) {
    return trait.name;
  }
  for (const auto *binding : imports_in_scope()) {
    if (!binding->is_wildcard && names_it(binding->local_name)) {
      return binding->local_name;
    }
  }
  return append_module_name(trait_home(trait).first->module_name, trait.name);
}

auto checker::prefixed_spelling(const ast::trait_decl &trait,
                                const std::vector<type_id> &args,
                                std::string_view name,
                                const ast::expr *receiver,
                                std::span<const ast::call_arg> rest)
    -> std::string {
  auto out = trait_spelling(trait) +
             display_fact(type_fact{.trait = &trait, .args = args})
                 .substr(trait.name.size());
  out += std::format(".{}(", name);
  if (receiver != nullptr) {
    out += describe(*receiver, predicate_subst{});
  }
  if (!rest.empty()) {
    out += receiver != nullptr ? ", ..." : "...";
  }
  return out + ")";
}

auto checker::report_missing_prefix_impl(source_span span, type_id type,
                                         const trait_prefix &prefix) -> void {
  const auto shown = session_.types_.display(type);
  const auto &trait = prefix.written_trait();
  const auto &args = prefix.written_args();
  const auto wanted =
      prefix.spelled + display_fact(type_fact{.trait = &trait, .args = args})
                           .substr(trait.name.size());
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("`{}` does not implement `{}`", shown, wanted),
      file_.file_id_);
  diag.with_label(span, std::format("this has type `{}`", shown));
  auto has = std::vector<std::string>{};
  if (!args.empty()) {
    for (const auto &match : impls_for(type, &trait)) {
      has.push_back(std::format(
          "`{}`",
          display_fact(type_fact{.trait = &trait, .args = match.args})));
    }
  }
  if (!has.empty()) {
    std::ranges::sort(has);
    diag.with_note(
        std::format("`{}` implements {}", shown, join_strings(has, ", ")));
  } else if (const auto *other = same_name_impl_trait(type, trait)) {
    diag.with_note(std::format(
        "`{}` implements another trait of this name, `{}`", shown,
        append_module_name(trait_home(*other).first->module_name,
                           other->name)));
  }
  const auto short_of =
      blanket_shortfall(type, [&](const ast::trait_decl &one) -> bool {
        return &one == &trait;
      });
  diag.with_help(short_of.has_value()
                     ? *short_of
                     : std::format("Pass a value of a type that implements "
                                   "`{0}`, or add an `impl {0} for {1}`.",
                                   wanted, shown));
  emit_diag(diag);
  mark_error();
}

auto checker::report_missing_prefix_bound(const ast::field_expr &field,
                                          const std::string &receiver_name,
                                          const trait_prefix &prefix) -> void {
  const auto &trait = prefix.written_trait();
  const auto wanted =
      prefix.spelled +
      display_fact(type_fact{.trait = &trait, .args = prefix.written_args()})
          .substr(trait.name.size());
  error_with_help(
      field.span,
      std::format("`{}` is not known to implement `{}`", receiver_name,
                  wanted),
      "not one of its bounds",
      std::format("`{0}` is a type parameter here, so it has only what its "
                  "bounds promise. Add the bound: `{0}: {1}`.",
                  receiver_name, wanted));
}

auto checker::report_not_a_trait_method(const ast::trait_decl &trait,
                                        std::string_view spelled,
                                        std::string_view member,
                                        source_span span) -> void {
  auto names = std::vector<std::string>{};
  for (const auto &item : trait.items) {
    if (const auto *method = ast::as<const ast::func_decl>(item.get())) {
      names.push_back(method->name);
    }
  }
  if (std::ranges::contains(names, member)) {
    error_with_help(
        span,
        std::format("`{}.{}` is a trait's method, which is not a value", spelled,
                    member),
        "can be called, but not stored or passed on",
        std::format("Which impl runs is decided by the arguments of a call. "
                    "Pass a lambda that makes the call, such as "
                    "`x => {}.{}(x)`.",
                    spelled, member));
    return;
  }
  const auto suggestion = best_suggestion(member, names);
  error_with_help(
      span, std::format("trait `{}` has no method `{}`", spelled, member),
      "not declared in this trait or in one it requires",
      suggestion.has_value()
          ? std::format("did you mean `{}`?", *suggestion)
          : std::format("Only a method that `{0}` or a trait it requires "
                        "declares can be called as "
                        "`{0}.name(x)`. Call `{1}` on the value or the type "
                        "instead.",
                        spelled, member));
}

} // namespace cinder::semantic::detail
