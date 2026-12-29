// Bounds of implicit generics (chapter 4, "Bounds of implicit generics").
//
// A function with an unannotated parameter is probed: its body is checked
// with a leaf for the parameter. The probe notes what each use of a leaf
// implies (`note_probe_use`) and which uses imply nothing a bound can say
// (`note_probe_unbounded`). Once the function is classified as an implicit
// generic, the uses of its parameters' leaves become its bounds. A body
// with no use of the second kind is checked again, once, as a template over
// those bounds; one with such a use is checked per instance. A call is
// checked against the bounds either way.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

namespace {

/// The categories whose members are all numbers.
[[nodiscard]] auto is_number_category(std::string_view name) -> bool {
  return name == "numeric" || name == "integer" || name == "float" ||
         name == "signed_integer" || name == "unsigned_integer";
}

/// Whether a `category` bound answers the bound `name` on its own: every
/// number adds and compares as a builtin, a signed integer or a float also
/// negates, and every member of `numeric_convertible` (the numbers and
/// `bool`) compares for equality. A number category also answers
/// `numeric_convertible`, which holds more. Both are names of standard
/// declarations; the caller checks that.
[[nodiscard]] auto answered_by_category(std::string_view category,
                                        std::string_view name) -> bool {
  if (name == "neg") {
    return category == "signed_integer" || category == "float";
  }
  if (is_number_category(category)) {
    return name == "add" || name == "sub" || name == "mul" || name == "div" ||
           name == "rem" || name == "eq" || name == "ord" ||
           name == "numeric_convertible" ||
           (name == "numeric" && category != "numeric");
  }
  if (category == "numeric_convertible") {
    return name == "eq";
  }
  return false;
}

/// Whether `CINDER_IMPLICIT_BOUNDS_TRACE` asks for a trace, on stderr, of
/// how each implicit generic is classified and why a re-check failed.
[[nodiscard]] auto tracing() -> bool {
  static const auto trace =
      std::getenv("CINDER_IMPLICIT_BOUNDS_TRACE") != nullptr;
  return trace;
}

} // namespace

auto checker::note_probe_use(type_id subject, const ast::trait_decl *trait,
                             std::string use, source_span span) -> void {
  if (probing_decl_ == nullptr ||
      !mentions_type_var(leaf_ctxt_.zonk(subject))) {
    return;
  }
  if (trait == nullptr) {
    note_probe_unbounded(subject);
    return;
  }
  probe_uses_.push_back(probe_use{.probe = probing_decl_,
                                  .subject = subject,
                                  .trait = trait,
                                  .concept_decl = nullptr,
                                  .use = std::move(use),
                                  .span = span,
                                  .file = file_.file_id_});
}

auto checker::note_probe_use(type_id subject,
                             const ast::concept_decl *concept_decl,
                             std::string use, source_span span) -> void {
  if (probing_decl_ == nullptr ||
      !mentions_type_var(leaf_ctxt_.zonk(subject))) {
    return;
  }
  if (concept_decl == nullptr) {
    note_probe_unbounded(subject);
    return;
  }
  probe_uses_.push_back(probe_use{.probe = probing_decl_,
                                  .subject = subject,
                                  .trait = nullptr,
                                  .concept_decl = concept_decl,
                                  .use = std::move(use),
                                  .span = span,
                                  .file = file_.file_id_});
}

auto checker::note_probe_unbounded(type_id type) -> void {
  if (probing_decl_ != nullptr && mentions_type_var(leaf_ctxt_.zonk(type))) {
    probe_demands_.emplace_back(probing_decl_, type);
  }
}

auto checker::note_probe_callee_bounds(const ast::func_decl &callee,
                                       const generic_solution &solution,
                                       source_span span) -> void {
  const auto bounded =
      std::ranges::any_of(callee.type_params,
                          [](const ast::type_param &param) -> bool {
                            return param.bound_or_type != nullptr;
                          }) ||
      !callee.where_constraints.empty();
  if (!bounded) {
    return;
  }
  const auto open_slots = [&] {
    for (const auto &[name, type] : solution.type_slots) {
      note_probe_unbounded(type);
    }
  };
  const auto declared = declared_bounds_.find(&callee.type_params);
  if (declared == declared_bounds_.end()) {
    // Not checked yet, so its bounds are not known as terms.
    open_slots();
    return;
  }
  for (const auto &bound : declared->second.bounds) {
    const auto &entry = session_.types_.entry(bound.subject);
    const auto slot = entry.kind == type_kind::type_param_kind
                          ? solution.type_slots.find(entry.name)
                          : solution.type_slots.end();
    if (slot == solution.type_slots.end()) {
      // A bound on something other than a parameter (`where list[T]:
      // show`) is not one this rule restates.
      open_slots();
      return;
    }
    const auto settled = leaf_ctxt_.zonk(slot->second);
    if (!mentions_type_var(settled)) {
      continue;
    }
    const auto is_leaf = session_.types_.entry(settled).kind ==
                         type_kind::type_var_kind;
    if (!is_leaf || !bound.args.empty() ||
        bound.kind == core::bound::form::copy ||
        bound.kind == core::bound::form::concept_) {
      note_probe_unbounded(settled);
      continue;
    }
    auto use = std::format("its call to `{}`", callee.name);
    if (bound.trait != nullptr) {
      note_probe_use(settled, bound.trait, std::move(use), span);
    } else {
      note_probe_use(settled, bound.concept_decl, std::move(use), span);
    }
  }
}

auto checker::traits_declaring_method(std::string_view name)
    -> std::vector<const ast::trait_decl *> {
  auto out = std::vector<const ast::trait_decl *>{};
  for (const auto &[module_name, members] : index_.modules) {
    for (const auto &[trait_name, ref] : members.traits) {
      if (ref.decl == nullptr ||
          std::ranges::contains(out, ref.decl)) {
        continue;
      }
      const auto declares = std::ranges::any_of(
          ref.decl->items, [&](const ast::ptr<ast::node> &item) -> bool {
            const auto *method = ast::as<const ast::func_decl>(item.get());
            return method != nullptr && method->name == name;
          });
      if (!declares) {
        continue;
      }
      // In scope: the name the trait is declared under finds it here.
      const auto found = find_trait_decl({ref.decl->name});
      if (found.has_value() && found->ref.decl == ref.decl) {
        out.push_back(ref.decl);
      }
    }
  }
  return out;
}

auto checker::has_inherent_method_named(std::string_view name) const -> bool {
  // The compiler's own inherent methods (`list.len`) have no declaration.
  if (std::ranges::any_of(k_builtin_methods,
                          [&](const builtin_method_signature &method) -> bool {
                            return method.name == name;
                          })) {
    return true;
  }
  for (const auto &[module_name, members] : index_.modules) {
    // A block beside its type needs no `use`, so a module that declares
    // types counts too.
    if (members.extends.empty() ||
        (members.types.empty() && !extension_distance(members).has_value())) {
      continue;
    }
    for (const auto &ext : members.extends) {
      if (ext.decl == nullptr) {
        continue;
      }
      const auto declares = std::ranges::any_of(
          ext.decl->items, [&](const ast::ptr<ast::node> &item) -> bool {
            const auto *method = ast::as<const ast::func_decl>(item.get());
            return method != nullptr && method->name == name;
          });
      if (declares) {
        return true;
      }
    }
  }
  return false;
}

auto checker::infer_implicit_bounds(const unclassified_param_decl &probe,
                                    implicit_signature &signature) -> void {
  const auto &decl = *probe.decl;
  auto params = param_subst{};
  for (const auto &[leaf, param] : signature.open_params) {
    params.emplace(leaf_ctxt_.zonk(leaf), param);
  }
  const auto mentions_open = [&](type_id type) -> bool {
    auto vars = std::vector<type_id>{};
    auto seen = std::unordered_set<type_id>{};
    collect_type_vars(leaf_ctxt_.zonk(type), vars, seen);
    return std::ranges::any_of(
        vars, [&](type_id var) -> bool { return params.contains(var); });
  };
  const auto context = implicit_recheck_contexts_.find(&decl);
  auto per_instance = context == implicit_recheck_contexts_.end();
  auto why = std::string(per_instance ? "not at module scope" : "");
  if (probe.in_cycle) {
    per_instance = true;
    why = "one of several functions that call each other";
  }
  // A result that no parameter's type says (`x.next_part()`, whose trait
  // leaves it to an associated type) is each instance's to find.
  {
    auto stated = std::vector<type_id>{};
    auto seen = std::unordered_set<type_id>{};
    for (const auto type : signature.params) {
      collect_type_vars(type, stated, seen);
    }
    auto wanted = std::vector<type_id>{};
    auto met = std::unordered_set<type_id>{};
    collect_type_vars(signature.result, wanted, met);
    if (!std::ranges::all_of(wanted, [&](type_id var) -> bool {
          return seen.contains(var) || std::ranges::contains(stated, var);
        })) {
      per_instance = true;
      why = "a result that the bounds do not say";
    }
  }
  for (const auto &[owner, type] : probe_demands_) {
    if (owner == &decl && mentions_open(type)) {
      per_instance = true;
      why = std::format("a use of `{}` no bound describes",
                        session_.types_.display(leaf_ctxt_.zonk(type)));
    }
  }
  for (auto i = probe.call_begin;
       i < probe.call_end && i < pending_method_calls_.size(); ++i) {
    const auto &deferred = pending_method_calls_[i];
    if (deferred.probe != &decl || deferred.accounted) {
      continue;
    }
    const auto receiver = base_shape(leaf_ctxt_.zonk(deferred.receiver_type));
    const auto &entry = session_.types_.entry(receiver);
    const auto open_head =
        params.contains(receiver) ||
        (entry.kind == type_kind::tuple_kind &&
         std::ranges::any_of(entry.args, [&](type_id arg) -> bool {
           return params.contains(leaf_ctxt_.zonk(arg));
         }));
    if (open_head) {
      per_instance = true;
      why = std::format("{} implies no bound", deferred.goal);
    }
  }

  // Each use of a parameter's leaf, once per parameter and name.
  struct found_use {
    type_id param = k_unknown_type;
    const probe_use *use = nullptr;
  };
  auto found = std::vector<found_use>{};
  for (const auto &use : probe_uses_) {
    if (use.probe != &decl) {
      continue;
    }
    const auto param = params.find(leaf_ctxt_.zonk(use.subject));
    if (param == params.end()) {
      // A use of a part of a parameter (`list[T]`'s element) is not a
      // bound on the parameter.
      if (mentions_open(use.subject)) {
        per_instance = true;
        why = std::format("{} on a part of a parameter", use.use);
      }
      continue;
    }
    const auto already =
        std::ranges::any_of(found, [&](const found_use &known) -> bool {
          return known.param == param->second &&
                 known.use->trait == use.trait &&
                 known.use->concept_decl == use.concept_decl;
        });
    if (!already) {
      found.push_back(found_use{.param = param->second, .use = &use});
    }
  }
  // A category answers the operators on its own (`x + 1` is `numeric`, and
  // every number adds), so they are not bounds of their own beside it.
  // Neither is a wider category beside a narrower one. Only the standard
  // declarations answer each other: a module's own `add` is a bound of its
  // own whatever category stands beside it.
  const auto standard_name = [&](const probe_use &use) -> std::string_view {
    if (use.trait != nullptr) {
      return standard_trait(use.trait->name) == use.trait
                 ? std::string_view(use.trait->name)
                 : std::string_view{};
    }
    return standard_concept(use.concept_decl->name) == use.concept_decl
               ? std::string_view(use.concept_decl->name)
               : std::string_view{};
  };
  {
    // Decided before anything is erased, since each test reads the rest.
    auto kept = std::vector<found_use>{};
    for (const auto &entry : found) {
      const auto name = standard_name(*entry.use);
      const auto answered =
          !name.empty() &&
          std::ranges::any_of(found, [&](const found_use &other) -> bool {
            return other.param == entry.param &&
                   other.use->concept_decl != nullptr &&
                   answered_by_category(standard_name(*other.use), name);
          });
      if (!answered) {
        kept.push_back(entry);
      }
    }
    found = std::move(kept);
  }

  // Each use carries the declaration it implies, so a bound is that trait or
  // concept itself, not a name resolved again where the function is
  // declared (where a module's own `show` would take `show`'s place).
  signature.bounds.clear();
  signature.bound_uses.clear();
  for (const auto &[param, use] : found) {
    auto term = core_bound_of(param, use->trait, use->concept_decl, {});
    if (!term.has_value()) {
      per_instance = true;
      why = std::format("{} implies no bound", use->use);
      continue;
    }
    signature.bounds.push_back(std::move(*term));
    signature.bound_uses.push_back(implicit_signature::bound_use{
        .use = use->use, .span = use->span, .file = use->file});
  }
  signature.per_instance = per_instance;

  if (tracing()) {
    std::fprintf(stderr, "implicit generic %s: %s\n", decl.name.c_str(),
                 per_instance ? std::format("per instance ({})", why).c_str()
                              : "bounded");
    for (const auto &bound : signature.bounds) {
      std::fprintf(stderr, "  %s: %s\n",
                   session_.types_.display(bound.subject).c_str(),
                   bound.spelled.c_str());
    }
  }
  if (per_instance) {
    return;
  }
  // The leaves are the parameters now: nothing may default them (`x + 1`
  // ties `x` to a literal whose default is `int32`), and what the probe
  // recorded through them reads as the parameters.
  for (const auto &[leaf, param] : params) {
    (void)leaf_engine_.unify(leaf, param, infer::k_no_cause);
  }
  pending_implicit_rechecks_.push_back(&decl);
}

auto checker::run_implicit_rechecks() -> void {
  while (!pending_implicit_rechecks_.empty()) {
    auto pending = std::exchange(pending_implicit_rechecks_, {});
    for (const auto *decl : pending) {
      auto &recheck = implicit_recheck_contexts_.at(decl);
      auto &signature = implicit_signatures_.at(decl);

      const auto *saved_module = file_.module_;
      const auto saved_module_name = file_.module_name_;
      const auto saved_file = file_.file_id_;
      auto *saved_capture = std::exchange(probe_capture_, nullptr);
      const auto *saved_probing = std::exchange(probing_decl_, nullptr);
      const auto *saved_template = std::exchange(function_.current_template_,
                                                 recheck.current_template);
      auto context = recheck.context;
      swap_body_context(context);
      auto saved_facts = std::exchange(scoped_facts_, recheck.scoped_facts);
      auto saved_domains =
          std::exchange(scoped_domains_, recheck.scoped_domains);
      file_.module_ = recheck.module;
      file_.module_name_ = recheck.module_name;
      file_.file_id_ = recheck.file;

      // The implicit parameters, in scope and rigid, with their bounds as
      // facts: the body is checked as `def f[typeof(x)](x: typeof(x))
      // where typeof(x): add` would be.
      auto scope = type_scope{};
      for (const auto &[leaf, param] : signature.open_params) {
        scope.insert_or_assign(session_.types_.entry(param).name, param);
      }
      function_.type_params_.push_back(std::move(scope));
      for (const auto &bound : signature.bounds) {
        add_core_bound_facts(bound);
      }
      auto &types = cache_.inferred_param_types_[decl];
      const auto saved_types = types;
      for (auto &type : types) {
        if (type != k_unknown_type) {
          type = settle(type);
        }
      }
      const auto saved_return = inferred_returns_.find(decl) !=
                                        inferred_returns_.end()
                                    ? std::optional{inferred_returns_[decl]}
                                    : std::nullopt;
      const auto saved_open_return =
          open_returns_.find(decl) != open_returns_.end()
              ? std::optional{open_returns_[decl]}
              : std::nullopt;

      auto diags = std::vector<diagnostic>{};
      probe_capture_ = &diags;
      const auto literal_begin = pending_leaf_literals_.size();
      const auto call_begin = pending_method_calls_.size();
      const auto param_begin = open_lambda_params_.size();
      const auto value_begin = pending_leaf_values_.size();
      check_function_impl(*decl, recheck.at_module_scope);
      probe_capture_ = nullptr;

      cache_.inferred_param_types_[decl] = saved_types;
      if (saved_return.has_value()) {
        inferred_returns_[decl] = *saved_return;
      } else {
        inferred_returns_.erase(decl);
      }
      if (saved_open_return.has_value()) {
        open_returns_[decl] = *saved_open_return;
      } else {
        open_returns_.erase(decl);
      }
      function_.type_params_.pop_back();
      swap_body_context(context);
      scoped_facts_ = std::move(saved_facts);
      scoped_domains_ = std::move(saved_domains);
      function_.current_template_ = saved_template;
      probing_decl_ = saved_probing;

      const auto failed =
          std::ranges::any_of(diags, [](const diagnostic &diag) -> bool {
            return diag.level == diagnostic_level::error;
          });
      if (failed && !recheck.probe_held_errors) {
        // The probe found nothing wrong, so what the template check found
        // is a use the bounds did not capture: the body is checked per
        // instance, as before bounds were inferred.
        if (tracing()) {
          std::fprintf(stderr, "implicit generic %s: recheck failed: %s\n",
                       decl->name.c_str(), diags.front().message.c_str());
        }
        signature.per_instance = true;
        for (auto i = literal_begin; i < pending_leaf_literals_.size(); ++i) {
          pending_leaf_literals_[i].skip = true;
        }
        for (auto i = param_begin; i < open_lambda_params_.size(); ++i) {
          open_lambda_params_[i].done = true;
        }
        for (auto i = call_begin; i < pending_method_calls_.size(); ++i) {
          pending_method_calls_[i].finish = [](type_id) -> void {};
        }
        // Checking the body can have emptied the queue.
        pending_leaf_values_.resize(
            std::min(value_begin, pending_leaf_values_.size()));
      } else {
        if (failed && tracing()) {
          std::fprintf(stderr,
                       "implicit generic %s: recheck failed after a probe "
                       "error: %s\n",
                       decl->name.c_str(), diags.front().message.c_str());
        }
        for (const auto &diag : diags) {
          file_.file_id_ = diag.file_id;
          emit_diag(diag);
          if (diag.level == diagnostic_level::error) {
            mark_error();
          }
        }
        if (failed) {
          // Its instances would report the same mistakes again.
          instances_.template_checked(*decl, /*failed=*/true);
        }
      }
      probe_capture_ = saved_capture;
      file_.module_ = saved_module;
      file_.module_name_ = saved_module_name;
      file_.file_id_ = saved_file;
    }
  }
}

auto checker::check_implicit_call_bounds(const pending_open_param_call &item,
                                         const std::vector<type_id> &types)
    -> bool {
  const auto found = implicit_signatures_.find(item.decl);
  if (found == implicit_signatures_.end() || found->second.bounds.empty()) {
    return true;
  }
  const auto &signature = found->second;
  const auto &decl = *item.decl;
  // What this call gives each implicit parameter: the type of the argument
  // whose declared parameter it is the type of.
  auto given = param_subst{};
  for (size_t i = 0; i < decl.params.size() && i < types.size() &&
                     i < signature.params.size();
       ++i) {
    if (types[i] == k_unknown_type || signature.params[i] == k_unknown_type) {
      continue;
    }
    for (const auto &[leaf, param] : signature.open_params) {
      if (leaf == signature.params[i]) {
        given.emplace(param, types[i]);
      }
    }
  }
  // Each bound is the declaration its use implied, so it is checked as that
  // trait or concept, not by a name read again at the call.
  const auto holds_for = [&](type_id type, const core::bound &bound) -> bool {
    return satisfies(type,
                     satisfaction_term{
                         .is_copy = bound.kind == core::bound::form::copy,
                         .trait = bound.trait,
                         .trait_args = bound.args,
                         .concept_decl = bound.concept_decl});
  };
  const auto *saved_module = file_.module_;
  const auto saved_file = file_.file_id_;
  file_.module_ = item.owner;
  file_.file_id_ = item.decl_file;
  auto failed = std::optional<std::size_t>{};
  auto subject = k_unknown_type;
  for (std::size_t k = 0; k < signature.bounds.size() && !failed.has_value();
       ++k) {
    const auto &bound = signature.bounds[k];
    const auto answer = given.find(bound.subject);
    if (answer == given.end()) {
      continue;
    }
    const auto type = answer->second;
    auto holds = true;
    if (session_.types_.entry(strip_refs(type)).kind ==
        type_kind::type_param_kind) {
      // The caller's own parameter has what its own bounds say, and what a
      // `static if` around the call adds (the caller is a template whose
      // check is over, so its parameters are read off the facts it declared
      // and the ones the call kept, rather than the scope).
      const auto param = strip_refs(type);
      auto facts = std::vector<type_fact>{};
      auto domain = std::optional<type_domain>{};
      if (const auto declared = declared_facts_.find(param);
          declared != declared_facts_.end()) {
        facts = declared->second.traits;
        domain = declared->second.domain;
      }
      const auto narrow = [&](const type_domain &narrowed) -> void {
        domain = domain.has_value() ? intersect_domains(*domain, narrowed)
                                    : narrowed;
      };
      for (const auto &[scoped_param, scoped] : item.scoped_facts) {
        if (scoped_param == param) {
          facts.insert(facts.end(), scoped.traits.begin(),
                       scoped.traits.end());
          if (scoped.domain.has_value()) {
            narrow(*scoped.domain);
          }
        }
      }
      for (const auto &[scoped_param, narrowed] : item.scoped_domains) {
        if (scoped_param == param) {
          narrow(narrowed);
        }
      }
      if (bound.kind == core::bound::form::trait) {
        holds = std::ranges::any_of(facts, [&](const type_fact &fact) -> bool {
          return fact.trait == bound.trait;
        });
        if (!holds) {
          holds = domain.has_value() && !domain->empty() &&
                  std::ranges::all_of(*domain, [&](type_id member) {
                    return holds_for(member, bound);
                  });
        }
      } else if (bound.kind == core::bound::form::category) {
        holds = domain.has_value() && !domain->empty() &&
                std::ranges::all_of(*domain, [&](type_id member) {
                  return std::ranges::contains(bound.members, member);
                });
      } else {
        // No inferred bound has another form; one that did would need its
        // own rule here, not a pass.
        holds = false;
      }
    } else if (!mentions_type_var(type)) {
      holds = holds_for(type, bound);
    }
    if (!holds) {
      failed = k;
      subject = type;
    }
  }
  file_.module_ = saved_module;
  file_.file_id_ = saved_file;
  if (!failed.has_value()) {
    return true;
  }
  const auto &bound = signature.bounds[*failed];
  const auto &use = signature.bound_uses[*failed];
  const auto shown = session_.types_.display(subject);
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("`{}` does not satisfy `{}`, which `{}` needs for {}",
                  shown, bound.spelled, decl.name, use.use),
      item.file);
  diag.with_label(item.call->span,
                  std::format("`{}` is passed here", shown));
  diag.children.push_back(
      diagnostic(diagnostic_level::note,
                 std::format("`{}`'s parameter has no annotation, so its "
                             "bounds come from how the body uses it",
                             decl.name),
                 use.file)
          .with_label(use.span,
                      std::format("this needs `{}`", bound.spelled)));
  // Only a type the program declares can be given the trait; for a builtin
  // one (`bool` passed where `+` is used) the fix is a different value.
  const auto kind = session_.types_.entry(strip_refs(subject)).kind;
  const auto declared_here =
      kind == type_kind::struct_kind || kind == type_kind::sum_kind;
  if (bound.trait != nullptr &&
      standard_trait(bound.trait->name) == bound.trait) {
    if (const auto *other = same_name_impl_trait(subject, *bound.trait)) {
      diag.with_note(same_name_trait_note(*other, use.use));
    }
  }
  const auto assoc_help =
      bound.trait != nullptr
          ? assoc_override_help(subject, *bound.trait, bound.args)
          : std::nullopt;
  diag.with_help(
      assoc_help.has_value() ? *assoc_help
      : bound.kind == core::bound::form::category
          ? std::format("Pass a value whose type is one of the `{}` types.",
                        bound.spelled)
      : declared_here
          ? std::format("Pass a type that implements `{}`, or implement it "
                        "for `{}` — `impl {} for {}:`.",
                        bound.spelled, shown, bound.spelled, shown)
      : kind == type_kind::type_param_kind
          ? std::format("Add the bound to `{}` — `where {}: {}`.",
                        session_.types_.display(strip_refs(subject)),
                        session_.types_.display(strip_refs(subject)),
                        bound.spelled)
          : std::format("Pass a value whose type implements `{}`.",
                        bound.spelled));
  const auto saved = file_.file_id_;
  file_.file_id_ = item.file;
  emit_diag(diag);
  mark_error();
  file_.file_id_ = saved;
  return false;
}

} // namespace cinder::semantic::detail
