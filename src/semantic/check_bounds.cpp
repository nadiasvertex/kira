#include "checker.h"
#include "src/parser/ast_traversal.h"
#include "src/util/integer_literal.h"

namespace cinder::semantic::detail {

/// The `+`-joined terms of a bound; a bare `Trait[Args]` is the one-term
/// case of the same thing.
auto checker::bound_terms(const ast::type_expr &bound)
    -> std::vector<const ast::type_expr *> {
  auto terms = std::vector<const ast::type_expr *>{};
  if (bound.kind == ast::node_kind::bound_type) {
    for (const auto &term :
         ast::cast<const ast::bound_type>(bound).value.terms) {
      if (term.type != nullptr) {
        terms.push_back(term.type.get());
      }
    }
  } else {
    terms.push_back(&bound);
  }
  return terms;
}

/// The module and file that declare `trait`, so its `requires` clause and
/// its method signatures resolve in their own scope rather than the
/// caller's, and a diagnostic can point at it.
auto checker::trait_home(const ast::trait_decl &trait)
    -> std::pair<const module_members *, file_id_type> {
  for (const auto &[module_name, members] : index_.modules) {
    if (const auto it = members.traits.find(trait.name);
        it != members.traits.end() && it->second.decl == &trait) {
      return {&members, it->second.file_id};
    }
  }
  return {file_.module_, file_.file_id_};
}

auto checker::find_concept_decl(const std::vector<std::string> &path)
    -> std::optional<concept_decl_ref> {
  const auto found = find_declaration(&module_members::concepts, path);
  return found.has_value() ? std::optional{found->ref} : std::nullopt;
}

/// Adds `trait[args]` to `out`, and everything it `requires`, once each. A
/// trait's requirements are facts about the same subject: `T: ord` lets a
/// body call `eq`'s methods too.
auto checker::add_fact_closure(const ast::trait_decl &trait,
                               std::vector<type_id> args,
                               std::vector<type_fact> &out) -> void {
  const auto already =
      std::ranges::any_of(out, [&](const type_fact &known) -> bool {
        return known.trait == &trait && known.args == args;
      });
  if (already) {
    return;
  }
  out.push_back(type_fact{.trait = &trait, .args = args});
  if (!trait.requires_bound.has_value()) {
    return;
  }
  auto bindings = type_scope{};
  for (size_t i = 0; i < trait.type_params.size() && i < args.size(); ++i) {
    bindings.emplace(trait.type_params[i].name, args[i]);
  }
  const auto [home, file] = trait_home(trait);
  const auto ctx = resolve_ctx{.module = home,
                               .param_bindings = &bindings,
                               .use_type_param_stack = false,
                               .quiet = true};
  for (const auto &term : trait.requires_bound->terms) {
    if (term.type == nullptr || term.type->kind != ast::node_kind::named_type) {
      continue;
    }
    const auto &named = ast::cast<const ast::named_type>(*term.type);
    if (named.path.empty()) {
      continue;
    }
    const auto required =
        in_scope_of(home, file, [&] { return find_trait_decl(named.path); });
    if (required.has_value()) {
      add_fact_closure(*required->ref.decl,
                       resolve_trait_args(*required->ref.decl, named, ctx),
                       out);
    }
  }
}

/// The declaration of `trait`'s associated type `name`; null when it has
/// none.
auto checker::assoc_decl_of(const ast::trait_decl &trait, std::string_view name)
    -> const ast::associated_type_decl * {
  for (const auto &item : trait.items) {
    if (const auto *assoc =
            ast::as<const ast::associated_type_decl_node>(item.get());
        assoc != nullptr && assoc->value.name == name) {
      return &assoc->value;
    }
  }
  return nullptr;
}

/// Records what a trait says of its own associated type as facts about
/// `projection`, once. They hold wherever the projection is named, since the
/// bound that lets it be named is what promises them. Recorded as each
/// projection is made, because a trait whose `item` meets the trait itself
/// has no last one.
auto checker::note_assoc_bound(type_id projection) -> void {
  if (!assoc_bounds_noted_.insert(projection).second) {
    return;
  }
  const auto entry = session_.types_.entry(projection); // copy: interns below
  const auto *assoc = assoc_decl_of(*entry.trait, entry.assoc);
  if (assoc == nullptr || assoc->bound == nullptr) {
    return;
  }
  in_trait_bounds(*entry.trait, entry.result, entry.args,
                  [&](const resolve_ctx &ctx) -> bool {
                    add_bound_facts(projection, *assoc->bound, ctx);
                    return true;
                  });
}

/// Reports each associated type of an impl of `trait[args]` for `target`
/// that does not meet the bound the trait puts on it.
auto checker::check_assoc_bounds(const ast::impl_decl &impl,
                                 const ast::trait_decl &trait, type_id target,
                                 const std::vector<type_id> &args) -> void {
  for (const auto &item : trait.items) {
    const auto *decl =
        ast::as<const ast::associated_type_decl_node>(item.get());
    if (decl == nullptr || decl->value.bound == nullptr) {
      continue;
    }
    const auto &name = decl->value.name;
    const auto set = function_.self_assoc_types_.find(name);
    if (set == function_.self_assoc_types_.end()) {
      continue; // reported as missing
    }
    const auto missing =
        in_trait_bounds(trait, target, args, [&](const resolve_ctx &ctx) {
          return bound_holds(set->second, *decl->value.bound, ctx);
        });
    if (missing.empty()) {
      continue;
    }
    auto span = impl_report_span(impl);
    for (const auto &member : impl.items) {
      if (const auto *def =
              ast::as<const ast::associated_type_def_node>(member.get());
          def != nullptr && def->value.name == name) {
        span = def->value.span;
      }
    }
    const auto shown = session_.types_.display(set->second);
    error_with_help(
        span,
        std::format("`{}` cannot be the `{}` of an impl of `{}`", shown, name,
                    trait.name),
        std::format("`{}` is not `{}`", shown, missing.front()),
        std::format("`{}` says that every `{}` is `{}`, so generic code may "
                    "use it as one. Implement `{}` for `{}`, or choose "
                    "another type.",
                    trait.name, name, missing.front(), missing.front(), shown));
  }
}

/// Records what `bound`, written in `ctx` and the current module, says
/// about `subject`. A concept contributes the trait bounds in its body, read
/// with its own parameter standing for `subject`.
auto checker::add_bound_facts(type_id subject, const ast::type_expr &bound,
                              const resolve_ctx &ctx, fact_reach reach)
    -> void {
  for (const auto *term : bound_terms(bound)) {
    if (term->kind != ast::node_kind::named_type) {
      continue;
    }
    const auto &named = ast::cast<const ast::named_type>(*term);
    if (named.path.empty()) {
      continue;
    }
    if (names_copy(named)) {
      add_copy_fact(subject, reach);
      continue;
    }
    if (const auto trait = find_trait_decl(named.path)) {
      // A reference has a trait only when what it refers to does
      // (`satisfies_trait`), so the bound is on that as well.
      const auto args = resolve_trait_args(*trait->ref.decl, named, ctx);
      add_facts(strip_refs(subject), *trait->ref.decl, args, reach);
      if (strip_refs(subject) != subject) {
        add_facts(subject, *trait->ref.decl, args, reach);
      }
      continue;
    }
    const auto concept_ref = find_concept_decl(named.path);
    if (!concept_ref.has_value() || concept_ref->decl == nullptr) {
      continue;
    }
    add_concept_facts(subject, *concept_ref->decl,
                      resolve_type_args(named.type_args, ctx), reach);
  }
}

auto checker::add_facts(type_id subject, const ast::trait_decl &trait,
                        std::vector<type_id> args, fact_reach reach) -> void {
  auto facts = std::vector<type_fact>{};
  add_fact_closure(trait, std::move(args), facts);
  auto &known = facts_to_add(subject, reach).traits;
  for (auto &fact : facts) {
    if (!std::ranges::contains(known, fact)) {
      known.push_back(std::move(fact));
    }
  }
}

auto checker::facts_to_add(type_id subject, fact_reach reach) -> type_facts & {
  switch (reach) {
  case fact_reach::declaration:
    return scoped_facts_.emplace_back(subject, type_facts{}).second;
  case fact_reach::promise:
    return promised_facts_[subject];
  case fact_reach::everywhere:
    break;
  }
  return declared_facts_[subject];
}

auto checker::promised_facts(type_id type) -> const type_facts & {
  static const auto k_none = type_facts{};
  const auto &entry = session_.types_.entry(type);
  if (entry.kind != type_kind::existential_kind) {
    return k_none;
  }
  if (const auto found = promised_facts_.find(type);
      found != promised_facts_.end()) {
    return found->second;
  }
  promised_facts_.emplace(type, type_facts{});
  const auto terms = entry.existential_bound; // copy: may intern below
  for (const auto &term : terms) {
    if (term.concept_decl != nullptr) {
      add_concept_facts(type, *term.concept_decl, term.trait_args,
                        fact_reach::promise);
    }
  }
  return promised_facts_.at(type);
}

auto checker::add_copy_fact(type_id subject, fact_reach reach) -> void {
  // A type that can never copy is reported by `report_copy_bounds`.
  const auto promised = reach == fact_reach::promise;
  const auto parts = parts_to_copy(subject, promised);
  if (!parts.possible) {
    return;
  }
  for (const auto part : parts.needed) {
    // `where result[T, U]: copy` may name another declaration's `T` beside
    // this one's `U`, so what it says of a part holds here alone.
    facts_to_add(part, promised || part == subject ? reach
                                                   : fact_reach::declaration)
        .copies = true;
  }
}

auto checker::add_concept_facts(type_id subject,
                                const ast::concept_decl &concept_decl,
                                const std::vector<type_id> &args,
                                fact_reach reach) -> void {
  if (const auto members = concept_category(concept_decl);
      members.has_value() && only_bounds_say(subject)) {
    auto &domain = facts_to_add(subject, reach).domain;
    domain = domain.has_value() ? intersect_domains(*domain, *members)
                                : *members;
  }
  in_concept(
      concept_decl, subject, args,
      [&](const ast::concept_constraint &constraint,
          const ast::type_expr &bound,
          const resolve_ctx &ctx) -> std::optional<type_id> {
        const auto constrained = resolve_type(*constraint.subject, ctx);
        if (constrained == subject ||
            session_.types_.entry(strip_refs(constrained)).kind ==
                type_kind::type_param_kind ||
            copies_with_parts(constrained)) {
          add_bound_facts(constrained, bound, ctx, reach);
        }
        return std::nullopt;
      });
}

auto checker::add_core_bound_facts(const core::bound &bound) -> void {
  switch (bound.kind) {
  case core::bound::form::copy:
    add_copy_fact(bound.subject, fact_reach::everywhere);
    return;
  case core::bound::form::trait:
    if (bound.trait != nullptr) {
      add_facts(bound.subject, *bound.trait, bound.args,
                fact_reach::everywhere);
    }
    return;
  case core::bound::form::concept_:
  case core::bound::form::category:
    if (bound.concept_decl != nullptr) {
      add_concept_facts(bound.subject, *bound.concept_decl, bound.args);
    }
    return;
  }
}

/// Whether every term of `bound` names a trait or a concept — what makes
/// `[T: ord]` a bounded type parameter rather than a value parameter.
auto checker::names_trait_or_concept(const ast::type_expr &bound) -> bool {
  const auto terms = bound_terms(bound);
  return !terms.empty() &&
         std::ranges::all_of(terms, [&](const ast::type_expr *term) -> bool {
           if (term->kind != ast::node_kind::named_type) {
             return false;
           }
           const auto &named = ast::cast<const ast::named_type>(*term);
           return !named.path.empty() &&
                  (names_copy(named) ||
                   find_trait_decl(named.path).has_value() ||
                   find_concept_decl(named.path).has_value());
         });
}

/// Records the facts a declaration states: the inline bounds of its
/// parameters, and its `where` clause, whatever type a bound there is on.
/// Called once the parameters are on the stack, with a `declaration_facts`
/// in place. An instance records nothing: its template's body was checked
/// against the bounds, and the call that made it checked that they hold.
auto checker::record_declared_facts(
    const std::vector<ast::type_param> &params,
    const std::vector<ast::where_constraint> *where_constraints) -> void {
  auto ctx = current_resolve_ctx();
  ctx.quiet = true;
  const auto rigid = [&](type_id id) -> bool {
    return session_.types_.entry(id).kind == type_kind::type_param_kind;
  };
  const auto in_template = in_abstract_type_param_scope();
  const auto mentions_own = [&](type_id id) -> bool {
    return std::ranges::any_of(params, [&](const ast::type_param &param) {
      const auto own = lookup_type_param(param.name);
      return own.has_value() && rigid(*own) && mentions(id, *own);
    });
  };
  // The same bounds as satisfaction terms, for the core (`declared_bounds_`).
  auto bounds = std::vector<core::bound>{};
  const auto outer_facts = scoped_facts_.size();
  const auto add_terms = [&](type_id subject, const ast::type_expr &bound) {
    auto terms = core_bound_terms(subject, bound, ctx);
    bounds.insert(bounds.end(), std::make_move_iterator(terms.begin()),
                  std::make_move_iterator(terms.end()));
  };
  for (const auto &param : params) {
    // `[T: ord]` parses as a value parameter, since `[n: usize]` has the
    // same shape; which one it is depends on what the name after the colon
    // resolves to (see the same rule for signature bounds in
    // `instantiate_functor`).
    if (param.bound_or_type == nullptr ||
        (param.is_value_param &&
         !names_trait_or_concept(*param.bound_or_type))) {
      continue;
    }
    if (const auto id = lookup_type_param(param.name); id && rigid(*id)) {
      add_bound_facts(*id, *param.bound_or_type, ctx);
      add_terms(*id, *param.bound_or_type);
    }
  }
  // `T.item: add` is about a type the bounds on `T` say, wherever in the
  // clause they are written, so the subjects that are parameters go first.
  for (const auto of_projections : {false, true}) {
    if (where_constraints == nullptr) {
      break;
    }
    for (const auto &constraint : *where_constraints) {
      if (constraint.subject == nullptr ||
          constraint.bound_or_type == nullptr) {
        continue;
      }
      const auto *named =
          ast::as<const ast::named_type>(constraint.subject.get());
      if ((named != nullptr && named->path.size() > 1) != of_projections) {
        continue;
      }
      const auto written = resolve_type(*constraint.subject, ctx);
      // A method's bound on its block's parameter holds in that method alone.
      const auto reach = mentions_own(strip_refs(written))
                             ? fact_reach::everywhere
                             : fact_reach::declaration;
      if (rigid(written)) {
        add_bound_facts(written, *constraint.bound_or_type, ctx, reach);
        add_terms(written, *constraint.bound_or_type);
        continue;
      }
      const auto subject = strip_refs(written);
      // A bound on `self` says something in a trait's own body, which is a
      // template of every impl.
      if ((!in_template && !mentions_template_param(written)) ||
          needs_explicit_deref(written) ||
          subject == k_error_type ||
          (session_.types_.is_unknown(subject) &&
           session_.types_.entry(subject).kind != type_kind::param_app_kind)) {
        continue;
      }
      add_bound_facts(written, *constraint.bound_or_type, ctx, reach);
      add_terms(written, *constraint.bound_or_type);
    }
  }
  // An instance's parameters are concrete and record nothing, so they never
  // replace what the template recorded.
  if (!bounds.empty()) {
    const auto own = scoped_type_facts(
        scoped_facts_.begin() + static_cast<std::ptrdiff_t>(outer_facts),
        scoped_facts_.end());
    auto domains = std::vector<core::generic_domain>{};
    for (const auto &[subject, facts] : own) {
      if (facts.domain.has_value()) {
        domains.push_back(core::generic_domain{.param = subject,
                                               .members = *facts.domain});
      }
    }
    declared_bounds_.insert_or_assign(
        &params, core::declared_bounds{.bounds = std::move(bounds),
                                       .copy_params = copied_params(own),
                                       .domains = std::move(domains)});
  }
}

auto checker::core_bound_term(type_id subject, const ast::named_type &named,
                              const resolve_ctx &ctx)
    -> std::optional<core::bound> {
  if (named.path.empty()) {
    return std::nullopt;
  }
  if (names_copy(named)) {
    return core::bound{.kind = core::bound::form::copy,
                       .subject = subject,
                       .trait = nullptr,
                       .concept_decl = nullptr,
                       .args = {},
                       .members = {},
                       .spelled = "copy"};
  }
  if (const auto trait = find_trait_decl(named.path)) {
    return core_bound_of(strip_refs(subject), trait->ref.decl, nullptr,
                         resolve_trait_args(*trait->ref.decl, named, ctx));
  }
  const auto concept_ref = find_concept_decl(named.path);
  if (!concept_ref.has_value() || concept_ref->decl == nullptr) {
    return std::nullopt;
  }
  // A copy concept or a category takes no arguments of its own.
  const auto &concept_decl = *concept_ref->decl;
  const auto takes_args = !is_copy_concept(concept_decl) &&
                          !concept_category(concept_decl).has_value();
  return core_bound_of(subject, nullptr, &concept_decl,
                       takes_args ? resolve_type_args(named.type_args, ctx)
                                  : std::vector<type_id>{});
}

auto checker::core_bound_of(type_id subject, const ast::trait_decl *trait,
                            const ast::concept_decl *concept_decl,
                            std::vector<type_id> args)
    -> std::optional<core::bound> {
  const auto spell = [&](std::string_view name) -> std::string {
    auto out = std::string(name);
    for (size_t i = 0; i < args.size(); ++i) {
      out += (i == 0 ? "[" : ", ") + session_.types_.display(args[i]);
    }
    return args.empty() ? out : out + "]";
  };
  if (trait != nullptr) {
    auto spelled = spell(trait->name);
    return core::bound{.kind = core::bound::form::trait,
                       .subject = subject,
                       .trait = trait,
                       .concept_decl = nullptr,
                       .args = bound_trait_args(*trait, subject,
                                                std::move(args)),
                       .members = {},
                       .spelled = std::move(spelled)};
  }
  if (concept_decl == nullptr) {
    return std::nullopt;
  }
  if (is_copy_concept(*concept_decl)) {
    return core::bound{.kind = core::bound::form::copy,
                       .subject = subject,
                       .trait = nullptr,
                       .concept_decl = nullptr,
                       .args = {},
                       .members = {},
                       .spelled = "copy"};
  }
  if (auto members = concept_category(*concept_decl)) {
    std::ranges::sort(*members);
    return core::bound{.kind = core::bound::form::category,
                       .subject = subject,
                       .trait = nullptr,
                       .concept_decl = concept_decl,
                       .args = {},
                       .members = std::move(*members),
                       .spelled = concept_decl->name};
  }
  auto spelled = spell(concept_decl->name);
  return core::bound{.kind = core::bound::form::concept_,
                     .subject = subject,
                     .trait = nullptr,
                     .concept_decl = concept_decl,
                     .args = std::move(args),
                     .members = {},
                     .spelled = std::move(spelled)};
}

auto checker::core_bound_terms(type_id subject, const ast::type_expr &bound,
                               const resolve_ctx &ctx)
    -> std::vector<core::bound> {
  auto out = std::vector<core::bound>{};
  for (const auto *term : bound_terms(bound)) {
    if (term->kind != ast::node_kind::named_type) {
      continue;
    }
    if (auto made = core_bound_term(
            subject, ast::cast<const ast::named_type>(*term), ctx)) {
      // As in `add_bound_facts`, a bound on a reference is on the reference
      // and on what it refers to.
      if (made->trait != nullptr && made->subject != subject) {
        auto of_reference = *made;
        of_reference.subject = subject;
        out.push_back(std::move(of_reference));
      }
      out.push_back(std::move(*made));
    }
  }
  return out;
}

auto checker::build_bound_table() -> core::bound_table {
  build_method_table();
  auto table = core::bound_table{};
  // Null without the standard library, where no trait of a module stands in
  // for these.
  const auto std_trait = [&](std::string_view name) -> const ast::trait_decl * {
    return index_.find_module("std.traits") != nullptr ? standard_trait(name)
                                                       : nullptr;
  };
  table.send = std_trait("send");
  table.share = std_trait("share");
  table.index = std_trait("index");
  table.index_ref = std_trait("index_ref");
  table.index_set = std_trait("index_set");
  table.deref = std_trait("deref");
  table.deref_mut = std_trait("deref_mut");
  const auto params_of = [&](const std::vector<ast::type_param> &list,
                             type_scope &scope) -> std::vector<type_id> {
    auto ids = std::vector<type_id>{};
    for (const auto &param : list) {
      if (!param.name.empty()) {
        const auto id = session_.types_.type_param(
            param.name, param.higher_kinded_arity, &param);
        ids.push_back(id);
        scope.emplace(param.name, id);
      }
    }
    return ids;
  };
  for (const auto &[module_name, members] : index_.modules) {
    // A trait's `requires` clause, over its own parameters.
    for (const auto &[name, trait] : members.traits) {
      if (trait.decl == nullptr) {
        continue;
      }
      auto scope = type_scope{};
      auto entry =
          core::trait_entry{.params = params_of(trait.decl->type_params, scope),
                            .required = {},
                            .assoc_defaults = {},
                            .assoc_bounds = {},
                            .self = session_.types_.type_param("self")};
      const auto ctx = resolve_ctx{.module = &members,
                                   .param_bindings = &scope,
                                   .use_type_param_stack = false,
                                   .quiet = true};
      in_scope_of(&members, trait.file_id, [&] -> void {
        for (const auto &item : trait.decl->items) {
          if (const auto *assoc =
                  ast::as<const ast::associated_type_decl_node>(item.get());
              assoc != nullptr && assoc->value.default_type == nullptr &&
              assoc->value.bound != nullptr) {
            const auto subject = project(entry.self, *trait.decl, entry.params,
                                         assoc->value.name);
            auto terms = in_trait_bounds(
                *trait.decl, entry.self, entry.params,
                [&](const resolve_ctx &in) {
                  return core_bound_terms(subject, *assoc->value.bound, in);
                });
            entry.assoc_bounds.insert(entry.assoc_bounds.end(),
                                      std::make_move_iterator(terms.begin()),
                                      std::make_move_iterator(terms.end()));
          } else if (assoc != nullptr && assoc->value.default_type != nullptr) {
            entry.assoc_defaults.emplace(
                assoc->value.name,
                bound_assoc_type(
                    type_fact{.trait = trait.decl, .args = entry.params},
                    entry.self, assoc->value.name));
          }
        }
        if (!trait.decl->requires_bound.has_value()) {
          return;
        }
        for (const auto &term : trait.decl->requires_bound->terms) {
          if (term.type == nullptr ||
              term.type->kind != ast::node_kind::named_type) {
            continue;
          }
          if (auto made = core_bound_term(
                  k_unknown_type, ast::cast<const ast::named_type>(*term.type),
                  ctx)) {
            entry.required.push_back(std::move(*made));
          }
        }
      });
      table.traits.insert_or_assign(trait.decl, std::move(entry));
    }
    // A concept that is not a category or `copy`: its type constraints.
    for (const auto &[name, concept_ref] : members.concepts) {
      if (concept_ref.decl == nullptr || is_copy_concept(*concept_ref.decl) ||
          concept_category(*concept_ref.decl).has_value()) {
        continue;
      }
      auto scope = type_scope{};
      auto entry = core::concept_entry{};
      for (const auto &param : concept_ref.decl->params) {
        const auto id = session_.types_.type_param(
            param.name, param.higher_kinded_arity, nullptr);
        entry.params.push_back(id);
        scope.emplace(param.name, id);
      }
      const auto ctx = resolve_ctx{.module = &members,
                                   .param_bindings = &scope,
                                   .use_type_param_stack = false,
                                   .quiet = true};
      in_scope_of(&members, concept_ref.file_id, [&] -> void {
        for (const auto &constraint : concept_ref.decl->constraints) {
          const auto *bound =
              ast::as<const ast::type_expr>(constraint.bound_or_expr.get());
          if (constraint.subject == nullptr || bound == nullptr) {
            ++entry.value_constraints;
            continue;
          }
          auto terms = core_bound_terms(resolve_type(*constraint.subject, ctx),
                                        *bound, ctx);
          entry.constraints.insert(entry.constraints.end(),
                                   std::make_move_iterator(terms.begin()),
                                   std::make_move_iterator(terms.end()));
        }
      });
      table.concepts.insert_or_assign(concept_ref.decl, std::move(entry));
    }
    // Each trait impl: its target and trait arguments as patterns over its
    // parameters, and what it needs of them.
    for (const auto &impl : members.impls) {
      if (impl.decl == nullptr || impl.decl->has_error ||
          impl.decl->trait_type == nullptr ||
          impl.decl->trait_type->kind != ast::node_kind::named_type) {
        continue;
      }
      auto *record = add_impl_record(members, impl);
      if (record == nullptr || !read_impl_header(*record) ||
          session_.types_.is_unknown(record->target)) {
        continue;
      }
      const auto *trait = record->trait;
      const auto target = record->target;
      auto scope = type_scope{};
      auto entry =
          core::impl_entry{.params = params_of(impl.decl->type_params, scope),
                           .target = target,
                           .trait_args = record->args,
                           .bounds = {},
                           .assoc = {}};
      const auto ctx = resolve_ctx{.module = &members,
                                   .param_bindings = &scope,
                                   .use_type_param_stack = false,
                                   .quiet = true};
      in_scope_of(&members, impl.file_id, [&] -> void {
        const auto add = [&](type_id subject, const ast::type_expr &bound) {
          auto terms = core_bound_terms(subject, bound, ctx);
          entry.bounds.insert(entry.bounds.end(),
                              std::make_move_iterator(terms.begin()),
                              std::make_move_iterator(terms.end()));
        };
        for (size_t i = 0, k = 0; i < impl.decl->type_params.size(); ++i) {
          const auto &param = impl.decl->type_params[i];
          if (param.name.empty()) {
            continue;
          }
          const auto id = entry.params[k++];
          if (param.bound_or_type != nullptr &&
              (!param.is_value_param ||
               names_trait_or_concept(*param.bound_or_type))) {
            add(id, *param.bound_or_type);
          }
        }
        for (const auto &constraint : impl.decl->where_constraints) {
          if (constraint.subject != nullptr &&
              constraint.bound_or_type != nullptr) {
            add(resolve_type(*constraint.subject, ctx),
                *constraint.bound_or_type);
          }
        }
        const auto saved_self = std::exchange(function_.self_type_, target);
        for (const auto &item : impl.decl->items) {
          if (const auto *def =
                  ast::as<const ast::associated_type_def_node>(item.get());
              def != nullptr && def->value.type != nullptr) {
            entry.assoc.emplace(def->value.name,
                                resolve_type(*def->value.type, ctx));
          }
        }
        function_.self_type_ = saved_self;
      });
      table.impls[trait].push_back(std::move(entry));
    }
    // A `deriving` clause gives every instance of its type the trait.
    for (const auto &[name, type] : members.types) {
      if (type.decl == nullptr) {
        continue;
      }
      for (const auto &derived : type.decl->deriving) {
        const auto *trait = derived_trait(derived, members, type.file_id);
        if (trait == nullptr) {
          continue;
        }
        table.impls[trait].push_back(
            core::impl_entry{.params = {},
                             .target = k_unknown_type,
                             .trait_args = {},
                             .bounds = {},
                             .assoc = {},
                             .any_instance_of = type.decl});
      }
    }
  }
  // An iterator is its own collection.
  if (own_collections_on()) {
    if (const auto iterator = table.traits.find(standard_trait("iterator"));
        iterator != table.traits.end()) {
      iterator->second.required.push_back(
          core::bound{.kind = core::bound::form::trait,
                      .subject = k_unknown_type,
                      .trait = standard_trait("into_iterator"),
                      .args = iterator->second.params,
                      .members = {},
                      .spelled = "into_iterator"});
    }
  }
  // `str` has `eq`, `ord`, `show` and `debug` through `std.string`'s own
  // methods rather than an impl (`builtin_has_trait`).
  for (const auto *name : {"eq", "ord", "show", "debug"}) {
    if (const auto *trait = std_trait(name)) {
      table.impls[trait].push_back(
          core::impl_entry{.params = {},
                           .target = session_.types_.builtin("str"),
                           .trait_args = {},
                           .bounds = {},
                           .assoc = {},
                           .any_instance_of = nullptr});
    }
  }
  return table;
}

/// The builtin types a category names — the membership `std.traits`'s
/// `is_integer`/`is_float`/... predicates test, minus `float128`. Neither
/// backend represents it yet, so it has none of the core-trait impls every
/// other member has (`traits.scalar.cn`), and a category bound promises
/// those traits.
auto checker::category_members(std::string_view category)
    -> std::optional<type_domain> {
  static constexpr auto k_signed = std::array<std::string_view, 6>{
      "int8", "int16", "int32", "int64", "int128", "isize"};
  static constexpr auto k_unsigned = std::array<std::string_view, 7>{
      "uint8", "uint16", "uint32", "uint64", "uint128", "usize", "byte"};
  static constexpr auto k_float =
      std::array<std::string_view, 2>{"float32", "float64"};
  auto out = type_domain{};
  const auto add = [&](const auto &names) -> auto {
    for (const auto name : names) {
      out.push_back(session_.types_.builtin(name));
    }
  };
  // `numeric_convertible` is what a numeric conversion accepts: the
  // numbers and `bool` (`check_conversion_call`).
  const auto numbers =
      category == "numeric" || category == "numeric_convertible";
  if (category == "signed_integer" || category == "integer" || numbers) {
    add(k_signed);
  }
  if (category == "unsigned_integer" || category == "integer" || numbers) {
    add(k_unsigned);
  }
  if (category == "float" || numbers) {
    add(k_float);
  }
  if (category == "bool" || category == "numeric_convertible") {
    out.push_back(session_.types_.builtin("bool"));
  }
  if (category == "char") {
    out.push_back(session_.types_.builtin("char"));
  }
  if (category == "str") {
    out.push_back(session_.types_.builtin("str"));
  }
  if (out.empty()) {
    return std::nullopt;
  }
  std::ranges::sort(out);
  return out;
}

/// The category a concept stands for, when it is one of the builtin
/// category concepts `std.traits` declares.
auto checker::concept_category(const ast::concept_decl &concept_decl)
    -> std::optional<type_domain> {
  const auto *traits_module = index_.find_module("std.traits");
  if (traits_module == nullptr) {
    return std::nullopt;
  }
  const auto it = traits_module->concepts.find(concept_decl.name);
  if (it == traits_module->concepts.end() || it->second.decl != &concept_decl) {
    return std::nullopt;
  }
  return category_members(concept_decl.name);
}

/// The type of a method's `self` written without a type, which is borrowed
/// (ch. 14): a `&T`, or a `&mut T` when written `mut self`, so that a borrow
/// of it is the address of the caller's place. A scalar that is only read is
/// passed by value, which reads the same. An impl for every type borrows it,
/// whatever it turns out to be: the body is one for all.
auto checker::lent_self_type(receiver_mode mode) -> type_id {
  const auto of_blanket = is_blanket_target(function_.self_type_) &&
                          function_.self_type_ !=
                              session_.types_.type_param("self");
  if (!of_blanket &&
      (session_.types_.is_unknown(function_.self_type_) ||
      function_.self_type_ == k_error_type ||
      (mode != receiver_mode::exclusive &&
       !session_.types_.is_compound_value(function_.self_type_)))) {
    return function_.self_type_;
  }
  return session_.types_.ref_to(function_.self_type_,
                                mode == receiver_mode::exclusive);
}

/// Reports a `self` whose written type is not the type the method is on, or
/// one reference to it. `type` is the annotation, resolved.
auto checker::check_self_annotation(const ast::func_decl &decl, type_id type)
    -> bool {
  const auto on = function_.self_type_;
  if (type == k_error_type || on == k_error_type ||
      session_.types_.is_unknown(on)) {
    return true;
  }
  const auto mode = declared_receiver(decl);
  const auto fits =
      mode == receiver_mode::consuming
          ? type == on
          : type == session_.types_.ref_to(on, mode == receiver_mode::exclusive);
  if (fits) {
    return true;
  }
  const auto shown = session_.types_.display(on);
  if (mode == receiver_mode::consuming &&
      (type == session_.types_.ref_to(on, false) ||
       type == session_.types_.ref_to(on, true))) {
    // The mode is read from the text, so a name may not hide the `&`.
    const auto written = session_.types_.display(type);
    error_with_help(
        decl.params.front().type_annotation->span,
        std::format("the type of `self` hides that `{}` borrows it", decl.name),
        std::format("this is a name for `{}`", written),
        std::format("Write `self: {}`, so that the method's first line shows "
                    "whether it takes ownership.",
                    written));
    return false;
  }
  error_with_help(
      decl.params.front().type_annotation->span,
      std::format("`self` of `{}` has type `{}`, but the method is on `{}`",
                  decl.name, session_.types_.display(type), shown),
      std::format("not `{}`", shown),
      std::format("Write `self` to read the value, `mut self` to change it, or "
                  "`self: {}` to take ownership of it.",
                  shown));
  return false;
}

/// Whether `concept_decl` is `std.traits.copy`, which the checker answers
/// itself (`type_table::is_copy`) rather than from its body.
auto checker::is_copy_concept(const ast::concept_decl &concept_decl) -> bool {
  const auto *traits_module = index_.find_module("std.traits");
  if (traits_module == nullptr || concept_decl.name != "copy") {
    return false;
  }
  const auto it = traits_module->concepts.find("copy");
  return it != traits_module->concepts.end() &&
         it->second.decl == &concept_decl;
}

/// Whether `named`, in a bound, is the built-in `copy` concept: the prelude
/// one, or the bare name when no stdlib is loaded, unless a trait or
/// another concept of that name is in scope.
auto checker::names_copy(const ast::named_type &named) -> bool {
  if (named.path.empty() || find_trait_decl(named.path).has_value()) {
    return false;
  }
  const auto found = find_concept_decl(named.path);
  return found.has_value() ? is_copy_concept(*found->decl)
                           : named.path.back() == "copy";
}

auto checker::requires_copy(const ast::trait_decl &trait) -> bool {
  if (const auto known = requires_copy_.find(&trait);
      known != requires_copy_.end()) {
    return known->second;
  }
  auto closure = std::vector<type_fact>{};
  add_fact_closure(trait, {}, closure);
  const auto required = std::ranges::any_of(closure, [this](const type_fact
                                                                &fact) -> bool {
    if (!fact.trait->requires_bound.has_value()) {
      return false;
    }
    const auto [home, file] = trait_home(*fact.trait);
    return in_scope_of(home, file, [&] -> bool {
      return std::ranges::any_of(
          fact.trait->requires_bound->terms, [&](const auto &term) -> bool {
            const auto *named =
                ast::as<const ast::named_type>(term.type.get());
            return named != nullptr && names_copy(*named);
          });
    });
  });
  requires_copy_.emplace(&trait, required);
  return required;
}

/// Whether `subject` satisfies `copy`. Not through `strip_refs`: `&T` is
/// `copy` whatever `T` is.
auto checker::type_is_copy(type_id subject) -> bool {
  if ((session_.types_.is_unknown(subject) && !is_rigid_param(subject)) ||
      subject == k_error_type) {
    return true;
  }
  return value_is_copy(subject);
}

/// A user sum, `option` or `result`.
auto checker::is_sum_like(type_id id) const -> bool {
  const auto &entry =
      session_.types_.entry(session_.types_.strip_refinement(id));
  return entry.kind == type_kind::sum_kind ||
         (entry.kind == type_kind::builtin_generic_kind &&
          (entry.name == "option" || entry.name == "result"));
}

auto checker::copies_with_parts(type_id id) const -> bool {
  return is_sum_like(id) ||
         is_range_entry(
             session_.types_.entry(session_.types_.strip_refinement(id)));
}

/// Whether a value of `id` copies (ch. 14, Copy and move), including a sum
/// whose every payload copies and that has no `drop`, and a range whose
/// element copies. `visiting` breaks a recursive sum's cycle by assuming it
/// copies, which holds exactly when every other payload does.
auto checker::value_is_copy(type_id id) -> bool {
  auto visiting = std::unordered_set<type_id>{};
  return copies_when(
      id, [this](type_id part) -> bool { return bound_copies(part); },
      visiting);
}

auto checker::bound_copies(type_id id) -> bool {
  const auto copy_scalars = [this](const type_facts &facts) -> bool {
    // A category's members are builtin scalars, so a parameter bounded by
    // one copies (ch. 14, Copy and move).
    return facts.copies ||
           std::ranges::any_of(facts.traits,
                               [this](const type_fact &fact) -> bool {
                                 return requires_copy(*fact.trait);
                               }) ||
           (facts.domain.has_value() &&
            std::ranges::all_of(*facts.domain, [this](type_id member) -> bool {
              return session_.types_.is_copy(member);
            }));
  };
  if (const auto declared = declared_facts_.find(id);
      declared != declared_facts_.end() && copy_scalars(declared->second)) {
    return true;
  }
  // `some show + copy` promises it, and so does `some A` when `A` requires
  // `copy`.
  const auto promised = session_.types_.entry(id).existential_bound;
  if (std::ranges::any_of(promised, [this](const bound_trait_ref &term) {
        return term.is_copy ||
               (term.trait != nullptr && requires_copy(*term.trait));
      }) ||
      copy_scalars(promised_facts(id))) {
    return true;
  }
  return std::ranges::any_of(
             scoped_facts_,
             [&](const auto &scoped) -> bool {
               return scoped.first == id && copy_scalars(scoped.second);
             }) ||
         std::ranges::any_of(scoped_domains_, [&](const auto &scoped) -> bool {
           return scoped.first == id &&
                  copy_scalars(type_facts{.domain = scoped.second});
         });
}

auto checker::parts_to_copy(type_id id, bool promised) -> copy_parts {
  auto out = copy_parts{};
  auto visiting = std::unordered_set<type_id>{};
  out.possible = copies_when(
      id,
      [&](type_id part) -> bool {
        const auto kind = session_.types_.entry(part).kind;
        if (kind == type_kind::type_param_kind ||
            kind == type_kind::param_app_kind ||
            (promised && kind == type_kind::existential_kind)) {
          if (!std::ranges::contains(out.needed, part)) {
            out.needed.push_back(part);
          }
          return true;
        }
        if (kind == type_kind::existential_kind) {
          return bound_copies(part);
        }
        out.open = true;
        return false;
      },
      visiting);
  return out;
}

auto checker::copied_params(const scoped_type_facts &facts)
    -> std::vector<type_id> {
  const auto outer = std::exchange(scoped_facts_, facts);
  const auto outer_domains = std::exchange(scoped_domains_, {});
  auto out = std::vector<type_id>{};
  for (const auto &[subject, said] : facts) {
    if (!std::ranges::contains(out, subject) && bound_copies(subject)) {
      out.push_back(subject);
    }
  }
  scoped_facts_ = outer;
  scoped_domains_ = outer_domains;
  return out;
}

auto checker::everywhere_copied() -> std::unordered_set<type_id> {
  // What a `static if` or one declaration adds holds there alone.
  auto outer = std::exchange(scoped_facts_, {});
  auto outer_domains = std::exchange(scoped_domains_, {});
  auto out = std::unordered_set<type_id>{};
  for (const auto &[subject, facts] : declared_facts_) {
    if (bound_copies(subject)) {
      out.insert(subject);
    }
  }
  scoped_facts_ = std::move(outer);
  scoped_domains_ = std::move(outer_domains);
  return out;
}

auto checker::copies_by_parts()
    -> std::unordered_map<type_id, std::vector<type_id>> {
  auto out = std::unordered_map<type_id, std::vector<type_id>>{};
  const auto count = session_.types_.count();
  for (std::size_t raw = 0; raw < count; ++raw) {
    const auto id = static_cast<type_id>(raw);
    if (!copies_with_parts(id)) {
      continue;
    }
    if (auto parts = parts_to_copy(id); parts.possible) {
      out.emplace(id, std::move(parts.needed));
    }
  }
  return out;
}

auto checker::never_copied(type_id subject, const ast::type_expr &bound,
                           const resolve_ctx &ctx) -> std::optional<type_id> {
  for (const auto *term : bound_terms(bound)) {
    const auto *named = ast::as<const ast::named_type>(term);
    if (named == nullptr || named->path.empty()) {
      continue;
    }
    if (names_copy(*named)) {
      if (const auto parts = parts_to_copy(subject);
          !parts.possible && !parts.open) {
        return subject;
      }
      continue;
    }
    if (find_trait_decl(named->path).has_value()) {
      continue;
    }
    const auto concept_ref = find_concept_decl(named->path);
    if (!concept_ref.has_value() || concept_ref->decl == nullptr ||
        concept_ref->decl->params.empty()) {
      continue;
    }
    // A concept can ask for `copy` in its body.
    const auto found = in_concept(
        *concept_ref->decl, subject, resolve_type_args(named->type_args, ctx),
        [&](const ast::concept_constraint &constraint,
            const ast::type_expr &inner,
            const resolve_ctx &in) -> std::optional<type_id> {
          return never_copied(resolve_type(*constraint.subject, in), inner, in);
        });
    if (found.has_value()) {
      return found;
    }
  }
  return std::nullopt;
}

auto checker::report_copy_bounds(
    const std::vector<ast::where_constraint> &where_constraints) -> void {
  // An instance's parameters are types, which each call was checked for.
  if (!session_.type_param_slots_.empty() ||
      !session_.const_param_slots_.empty()) {
    return;
  }
  auto ctx = current_resolve_ctx();
  ctx.quiet = true;
  for (const auto &constraint : where_constraints) {
    if (constraint.subject == nullptr || constraint.bound_or_type == nullptr) {
      continue;
    }
    const auto subject = resolve_type(*constraint.subject, ctx);
    const auto never = never_copied(subject, *constraint.bound_or_type, ctx);
    if (!never.has_value()) {
      continue;
    }
    const auto shown = session_.types_.display(*never);
    error_with_help(
        constraint.bound_or_type->span,
        std::format("`{}` can never be `copy`", shown),
        "no type meets this bound",
        std::format(
            "Only the builtin scalars, `str`, `&T`, raw pointers and the "
            "read-only views are `copy`, with the sums and ranges made of "
            "them. A value of any other type moves, whatever it holds. Lend "
            "the `{}` instead (`&{}`), or take this bound away.",
            shown, shown));
  }
}

auto checker::copies_when(type_id id,
                          const std::function<bool(type_id)> &bound_says,
                          std::unordered_set<type_id> &visiting) -> bool {
  if (session_.types_.is_copy(id)) {
    return true;
  }
  if (const auto kind = session_.types_.entry(id).kind;
      session_.types_.is_unknown(id) || kind == type_kind::type_param_kind ||
      kind == type_kind::existential_kind) {
    return bound_says(id);
  }
  const auto stripped = session_.types_.strip_refinement(id);
  if (!copies_with_parts(stripped)) {
    return false;
  }
  if (!visiting.insert(stripped).second) {
    return true;
  }
  const auto entry = session_.types_.entry(stripped); // copy: may intern
  if (entry.kind == type_kind::builtin_generic_kind || is_range_entry(entry)) {
    return std::ranges::all_of(entry.args, [&](type_id arg) -> bool {
      return copies_when(arg, bound_says, visiting);
    });
  }
  if (has_impl(stripped, standard_trait("drop"))) {
    return false;
  }
  const auto *variants = sum_variants_of(entry);
  if (variants == nullptr) {
    return false;
  }
  for (const auto &variant : *variants) {
    for (const auto payload : variant_payload_types(entry, variant)) {
      if (!copies_when(payload, bound_says, visiting)) {
        return false;
      }
    }
  }
  return true;
}

auto checker::concurrency_offender(type_id id, bool need_share,
                                   std::unordered_set<type_id> &visiting)
    -> std::optional<concurrency_offense> {
  const auto stripped = session_.types_.strip_refinement(id);
  const auto &entry = session_.types_.entry(stripped);
  const auto any_offender = [&](const std::vector<type_id> &parts)
      -> std::optional<concurrency_offense> {
    for (const auto part : parts) {
      if (const auto found = concurrency_offender(part, need_share, visiting)) {
        return found;
      }
    }
    return std::nullopt;
  };
  switch (entry.kind) {
  case type_kind::ptr_kind:
    return concurrency_offense{.type = stripped, .need_share = need_share};
  case type_kind::existential_kind:
  case type_kind::type_param_kind: {
    // A generic body is checked once for every instance, so a type
    // parameter crosses only when its bound says each of its types may. A
    // `some show` crosses when it promises to.
    for (const auto &fact : facts_of(stripped)) {
      if (const auto shares = concurrency_trait(*fact.trait);
          shares.has_value() && (*shares || !need_share)) {
        return std::nullopt;
      }
    }
    return concurrency_offense{.type = stripped, .need_share = need_share};
  }
  case type_kind::fn_kind:
    // What a function value carries is not in its type. Where the value
    // itself crosses, `carried_by` follows it to its origin; inside another
    // value it cannot.
    return concurrency_offense{.type = stripped, .need_share = need_share};
  case type_kind::ref_kind:
    // Several tasks reading through `&T` need `T` to be `share`; a `&mut T`
    // moves with its referent.
    return concurrency_offender(entry.result, need_share || !entry.is_mut,
                                visiting);
  case type_kind::array_kind:
    return concurrency_offender(entry.result, need_share, visiting);
  case type_kind::tuple_kind:
    return any_offender(entry.args);
  case type_kind::builtin_generic_kind:
    // A task carries its arguments, which its type does not show either.
    if (entry.name == "task") {
      return concurrency_offense{.type = stripped, .need_share = need_share};
    }
    return any_offender(entry.args);
  case type_kind::struct_kind:
  case type_kind::sum_kind:
    break;
  default:
    return std::nullopt;
  }
  if (!visiting.insert(stripped).second) {
    return std::nullopt;
  }
  // Every handle to a `shared[T]` reads the same `T`. The std.sync types
  // that hand their `T` to one task at a time (a mutex, a channel's ends, a
  // watch's handles) need only that `T` can move between tasks, however many
  // tasks share the handle. An `rwlock[T]` follows the general rule: reached
  // through `&`, its `T` must be `share`.
  auto arg_need_share = need_share || entry.name == "shared";
  if (entry.module_name == "std.sync" &&
      (entry.name == "mutex" || entry.name == "sender" ||
       entry.name == "receiver" || entry.name == "watch_writer" ||
       entry.name == "watch_reader" || entry.name == "atomic")) {
    arg_need_share = false;
  }
  for (const auto arg : entry.args) {
    if (const auto found =
            concurrency_offender(arg, arg_need_share, visiting)) {
      return found;
    }
  }
  if (in_standard_library(entry.module_name) ||
      has_impl(stripped, standard_trait(need_share ? "share" : "send"))) {
    return std::nullopt;
  }
  if (const auto *fields = struct_fields_of(entry); fields != nullptr) {
    for (const auto &field : *fields) {
      if (const auto type = struct_field_type(entry, field.name)) {
        if (auto found = concurrency_offender(*type, need_share, visiting)) {
          if (!found->holder.has_value()) {
            found->holder = stripped;
          }
          return found;
        }
      }
    }
  }
  if (const auto *variants = sum_variants_of(entry); variants != nullptr) {
    for (const auto &variant : *variants) {
      if (auto found = any_offender(variant_payload_types(entry, variant))) {
        if (!found->holder.has_value()) {
          found->holder = stripped;
        }
        return found;
      }
    }
  }
  return std::nullopt;
}

auto checker::concurrency_trait(const ast::trait_decl &trait)
    -> std::optional<bool> {
  const auto *traits = index_.find_module("std.traits");
  if (traits == nullptr) {
    return std::nullopt;
  }
  for (const auto *name : {"send", "share"}) {
    if (const auto it = traits->traits.find(name);
        it != traits->traits.end() && it->second.decl == &trait) {
      return std::string_view(name) == "share";
    }
  }
  return std::nullopt;
}

auto checker::require_sendable(type_id type, source_span span,
                               std::string_view what, bool need_share) -> void {
  auto visiting = std::unordered_set<type_id>{};
  const auto offender = concurrency_offender(type, need_share, visiting);
  if (!offender.has_value()) {
    return;
  }
  const auto &offending = session_.types_.entry(offender->type);
  const auto headline = std::format("`{}` cannot be {} another task",
                                    session_.types_.display(type),
                                    need_share ? "shared with" : "sent to");
  if (const auto help = promise_help(
          offender->type, offender->need_share ? "share" : "send")) {
    error_with_help(span, headline, std::string(what), *help);
    return;
  }
  if (offending.kind == type_kind::type_param_kind) {
    const auto param = session_.types_.display(offender->type);
    error_with_help(
        span, headline, std::string(what),
        std::format("`{}` is a type parameter, and this body is checked once "
                    "for every type it may be. Nothing says each of those "
                    "types may {} another task. Add the bound `{}: {}`, and "
                    "each caller's type is checked against it.",
                    param,
                    offender->need_share ? "be read from more than one"
                                         : "move to",
                    param, offender->need_share ? "share" : "send"));
    return;
  }
  if (offending.kind != type_kind::ptr_kind) {
    error_with_help(
        span, headline, std::string(what),
        std::format("It contains `{}`, and a {} type does not say what it "
                    "carries, so the compiler cannot check it inside another "
                    "value. Pass the {} to the task by itself.",
                    session_.types_.display(offender->type),
                    offending.kind == type_kind::fn_kind ? "function" : "task",
                    offending.kind == type_kind::fn_kind ? "function value"
                                                         : "task"));
    return;
  }
  const auto holder = offender->holder.has_value()
                          ? session_.types_.display(*offender->holder)
                          : std::string("the type");
  const auto holder_named =
      offender->holder.has_value() ? std::format("`{}`", holder) : holder;
  if (offender->need_share && offender->holder.has_value() &&
      has_impl(*offender->holder, standard_trait("send"))) {
    error_with_help(
        span, headline, std::string(what),
        std::format("Several tasks may read {} at once here, through `&` or "
                    "an `rwlock`. It says it may move to another task "
                    "(`impl send`), but not that several may read it at once: "
                    "it holds `{}`, a raw pointer. If reading it from several "
                    "tasks is safe, write `impl share for {}`; otherwise guard "
                    "it with a `mutex`.",
                    holder_named, session_.types_.display(offender->type),
                    holder));
    return;
  }
  error_with_help(
      span, headline, std::string(what),
      std::format("It contains `{}`, a raw pointer, and nothing says another "
                  "task may use the memory it points to. If {} owns "
                  "that memory and no other task can reach it, write "
                  "`impl send for {}` to say so{}.",
                  session_.types_.display(offender->type), holder_named, holder,
                  offender->need_share
                      ? ", and `impl share for` it if several tasks may read "
                        "it at once"
                      : ""));
}

auto checker::intersect_domains(const type_domain &a, const type_domain &b)
    -> type_domain {
  auto out = type_domain{};
  std::ranges::set_intersection(a, b, std::back_inserter(out));
  return out;
}

auto checker::subtract_domains(const type_domain &a, const type_domain &b)
    -> type_domain {
  auto out = type_domain{};
  std::ranges::set_difference(a, b, std::back_inserter(out));
  return out;
}

auto checker::unite_domains(const type_domain &a, const type_domain &b)
    -> type_domain {
  auto out = type_domain{};
  std::ranges::set_union(a, b, std::back_inserter(out));
  return out;
}

/// What `param` can still be here, or `nullopt` if nothing restricts it.
auto checker::domain_of(type_id param) -> std::optional<type_domain> {
  auto domain = std::optional<type_domain>{};
  if (const auto it = declared_facts_.find(param);
      it != declared_facts_.end()) {
    domain = it->second.domain;
  } else {
    domain = promised_facts(param).domain;
  }
  for (const auto &[subject, facts] : scoped_facts_) {
    if (subject == param && facts.domain.has_value()) {
      domain = domain.has_value() ? intersect_domains(*domain, *facts.domain)
                                  : facts.domain;
    }
  }
  for (const auto &[subject, narrowed] : scoped_domains_) {
    if (subject == param) {
      domain =
          domain.has_value() ? intersect_domains(*domain, narrowed) : narrowed;
    }
  }
  return domain;
}

auto checker::as_known_here(type_id id) -> type_id {
  if (scoped_domains_.empty()) {
    return id;
  }
  auto known = param_subst{};
  for (const auto &[param, narrowed] : scoped_domains_) {
    if (const auto domain = domain_of(param);
        domain.has_value() && domain->size() == 1) {
      known.insert_or_assign(param, domain->front());
    }
  }
  if (known.empty()) {
    return id;
  }
  // `T.item` stays what it is when only `T` is known: the bound gave it its
  // meaning, and the core names it that way.
  const auto keep_others = [&](this const auto &self, type_id at) -> void {
    const auto entry = session_.types_.entry(at); // copy: callers may intern
    if (entry.trait != nullptr) {
      known.emplace(at, at);
      return;
    }
    for (const auto arg : entry.args) {
      self(arg);
    }
    if (entry.result != k_unknown_type && entry.result != at) {
      self(entry.result);
    }
  };
  keep_others(id);
  return substitute_solved(id, known);
}

auto checker::type_past_arm(const ast::node &expr, type_id found) const
    -> type_id {
  const auto own = types_past_arm_.find(&expr);
  return own != types_past_arm_.end() ? own->second : found;
}

auto checker::arm_result(const std::vector<ast::ptr<ast::node>> &body,
                         type_id tail, type_id expected) -> type_id {
  if (!session_.types_.is_unknown(expected)) {
    return tail != expected && as_known_here(tail) == as_known_here(expected)
               ? expected
               : tail;
  }
  return body.empty() || body.back() == nullptr
             ? tail
             : type_past_arm(*body.back(), tail);
}

/// Whether `id` is a type parameter of the code being checked, as opposed
/// to a callee's parameter showing through its signature — only the former
/// has facts and a domain here. A `some show` is like one: a type of its own,
/// known by its bound.
auto checker::is_rigid_param(type_id id) -> bool {
  if (session_.types_.entry(id).kind == type_kind::existential_kind) {
    return true;
  }
  if (session_.types_.entry(id).kind != type_kind::type_param_kind) {
    return false;
  }
  if (session_.types_.entry(id).trait != nullptr) {
    // An associated type: of a parameter, or of a type a bound here is on.
    const auto subject = session_.types_.entry(id).result;
    return is_rigid_param(subject) ||
           (!only_bounds_say(subject) &&
            decided_by_bound(subject, session_.types_.entry(id).trait));
  }
  return std::ranges::any_of(function_.type_params_,
                             [&](const auto &scope) -> bool {
                               return std::ranges::any_of(
                                   scope, [&](const auto &entry) -> bool {
                                     return entry.second == id;
                                   });
                             }) ||
         id == function_.self_type_;
}

/// A literal written where a `T` is expected (phase 9, rule 4). Legal when
/// every type `T` can be here could hold it; reported otherwise, with the
/// bound that would make it legal.
auto checker::check_literal_as_param(const ast::literal_expr &lit,
                                     type_id param, bool negated) -> type_id {
  const auto is_int = lit.lit_kind == token_kind::int_lit;
  const auto domain = domain_of(param);
  const auto name = session_.types_.display(param);
  const auto spelled = std::format("{}{}", negated ? "-" : "", lit.value);
  if (!domain.has_value()) {
    error_with_help(
        lit.span,
        std::format("the literal `{}` cannot be a `{}`", spelled, name),
        std::format("`{}` could be any type here", name),
        promise_help(param, is_int ? "numeric" : "float")
            .value_or(std::format(
                "A number is only a `{}` if `{}` is known to be a "
                "number. Bound it by a category — `where {}: {}` — "
                "or convert explicitly.",
                name, name, name, is_int ? "numeric" : "float")));
    return k_error_type;
  }
  const auto hidden =
      session_.types_.entry(param).kind == type_kind::existential_kind;
  for (const auto member : *domain) {
    const auto &entry = session_.types_.entry(member);
    const auto accepts = is_int ? session_.types_.is_numeric(member)
                                : session_.types_.is_float(member);
    auto fits = accepts;
    if (accepts && is_int && session_.types_.is_integer(member)) {
      auto max_value = integer_max_value(entry.name);
      if (max_value.has_value()) {
        const auto is_signed = is_signed_integer_name(entry.name);
        if (negated && is_signed) {
          *max_value += 1;
        }
        const auto value = util::parse_integer_literal_wide(lit.value);
        fits = (is_signed || !negated) && value.has_value() &&
               *value <= *max_value;
      }
    }
    if (!fits) {
      error_with_help(
          lit.span,
          std::format("the literal `{}` cannot be a `{}` when `{}` is `{}`",
                      spelled, name, name, entry.name),
          std::format("`{}` can be `{}` here", name, entry.name),
          hidden
              ? std::format("The function that returns this says only that it "
                            "is `{}`, and a literal has to fit every type "
                            "that can be. Declare the function to return a "
                            "narrower category.",
                            name)
              : std::format("A literal written as a `{}` has to fit every type "
                            "`{}` can be at this point. Narrow `{}` first (a "
                            "`static if` on it), or tighten its bound.",
                            name, name, name));
      return k_error_type;
    }
  }
  return param;
}

/// Types `operand as target`.
auto checker::infer_cast(const ast::cast_expr &cast) -> type_id {
  const auto target =
      cast.target_type != nullptr
          ? resolve_type(*cast.target_type, current_resolve_ctx())
          : k_unknown_type;
  if (cast.operand == nullptr) {
    return target;
  }
  // A literal operand adopts the cast's own target as its expected
  // type (e.g. `300000000000 as int64` should size the literal
  // against `int64`, not silently default it to `int32` first and
  // reject it before the cast ever runs). Non-literal operands keep
  // `k_unknown_type`: the cast is an explicit conversion, not a
  // narrowing obligation on an already-typed expression.
  const auto *literal = ast::as<const ast::literal_expr>(cast.operand.get());
  const auto operand = base_shape(
      infer_expr(*cast.operand, literal != nullptr ? target : k_unknown_type));
  if (has_open_shape(operand) && !leaf_ctxt_.is_open_number(operand)) {
    check_when_known("`as`", operand, known_enough::shape, {cast.operand.get()},
                     std::vector<type_id>{},
                     [this, &cast]() -> void { (void)infer_cast(cast); });
    return target;
  }
  if (!check_cast(cast, operand, target)) {
    return k_error_type;
  }
  return target;
}

/// Whether `as` converts `operand` to `target`, reporting a pair it does not
/// convert. It converts between numbers, `bool` and `char`, between a raw
/// pointer and `usize`, and from one raw pointer type to another.
auto checker::check_cast(const ast::cast_expr &cast, type_id operand,
                         type_id target) -> bool {
  auto &types = session_.types_;
  const auto to = base_shape(target);
  const auto open_number = leaf_ctxt_.is_open_number(operand);
  if ((types.is_unknown(operand) && !open_number) || types.is_unknown(to)) {
    return true;
  }
  if (is_rigid_param(operand) || is_rigid_param(to)) {
    check_cast_with_param(cast, operand, to);
    return true;
  }
  const auto is_scalar = [&types](type_id type) -> bool {
    return types.is_numeric(type) || types.is_boolean(type) ||
           types.entry(type).name == "char";
  };
  const auto is_pointer = [&types](type_id type) -> bool {
    return types.entry(type).kind == type_kind::ptr_kind;
  };
  const auto is_address = [&](type_id type) -> bool {
    return is_pointer(type) || type == types.builtin("usize");
  };
  if (open_number && !leaf_ctxt_.is_open_float(operand) && is_pointer(to)) {
    solve_leaves(types.builtin("usize"), operand);
    return true;
  }
  if (((open_number || is_scalar(operand)) && is_scalar(to)) ||
      (is_address(operand) && is_address(to))) {
    return true;
  }
  const auto from_shown = types.display(demand(operand));
  const auto to_shown = types.display(target);
  auto help = std::string{
      "`as` converts between numbers, `bool` and `char`. For another type, "
      "write a function that makes one from the other."};
  if (operand == to) {
    help =
        std::format("The value is already a `{}`. Remove the `as`.", to_shown);
  } else if ((types.is_str(to) || types.is_owned_string(to)) &&
             is_scalar(operand)) {
    help = "To write a value as text, put it in a string, like `\"{x}\"`.";
  }
  error_with_help(
      cast.span,
      std::format("`as` cannot convert `{}` to `{}`", from_shown, to_shown),
      std::format("this is a `{}`", from_shown), help);
  return false;
}

/// `x as U` or `x as T` where a side is a type parameter (phase 9, rule 4):
/// legal when every type the parameter can be here is a number, and the
/// other side is a number too.
auto checker::check_cast_with_param(const ast::cast_expr &cast, type_id operand,
                                    type_id target) -> void {
  const auto numeric_side = [&](type_id side) -> bool {
    if (is_rigid_param(side)) {
      return domain_all(side, [&](type_id m) -> bool {
        return session_.types_.is_numeric(m);
      });
    }
    return session_.types_.is_unknown(side) || session_.types_.is_numeric(side);
  };
  for (const auto side : {operand, target}) {
    if (!is_rigid_param(side) || numeric_side(side)) {
      continue;
    }
    const auto name = session_.types_.display(side);
    error_with_help(
        cast.span, std::format("`as` needs `{}` to be a number", name),
        std::format("`{}` is not known to be numeric", name),
        std::format("`as` converts between numeric types. Bound `{}` by a "
                    "category — `where {}: numeric` — so every type it can "
                    "be is one.",
                    name, name));
    return;
  }
  if (!numeric_side(operand) || !numeric_side(target)) {
    error(cast.span,
          std::format("`as` cannot convert `{}` to `{}`",
                      session_.types_.display(operand),
                      session_.types_.display(target)),
          "not a numeric conversion");
  }
}

/// The type parameter `expr` reflects on by name — `T.name()`, or a local
/// bound to it — if any.
auto checker::reflected_name_of(const ast::expr &expr)
    -> std::optional<type_id> {
  if (expr.kind == ast::node_kind::ident_expr) {
    const auto &ident = ast::cast<const ast::ident_expr>(expr);
    if (const auto it = function_.type_name_aliases_.find(ident.name);
        it != function_.type_name_aliases_.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  if (expr.kind != ast::node_kind::call_expr) {
    return std::nullopt;
  }
  const auto &call = ast::cast<const ast::call_expr>(expr);
  if (!call.args.empty() || call.callee == nullptr ||
      call.callee->kind != ast::node_kind::field_expr) {
    return std::nullopt;
  }
  const auto &field = ast::cast<const ast::field_expr>(*call.callee);
  if (field.field_name != "name" || field.object == nullptr) {
    return std::nullopt;
  }
  return condition_subject(*field.object);
}

auto checker::condition_subject(const ast::expr &arg)
    -> std::optional<type_id> {
  if (arg.kind == ast::node_kind::ident_expr) {
    const auto param =
        lookup_type_param(ast::cast<const ast::ident_expr>(arg).name);
    return param.has_value() && is_rigid_param(*param) ? param : std::nullopt;
  }
  const auto *named = ast::as<const ast::named_type>(type_written_as(arg));
  if (named == nullptr || named->path.size() < 2 || !named->type_args.empty()) {
    return std::nullopt;
  }
  auto ctx = current_resolve_ctx();
  ctx.quiet = true;
  const auto subject = resolve_projection(*named, ctx);
  return subject.has_value() && is_rigid_param(*subject) ? subject
                                                         : std::nullopt;
}

/// The builtin type a string literal names, for `n == "int8"`.
auto checker::builtin_named_by(const ast::expr &expr)
    -> std::optional<type_id> {
  const auto *lit = ast::as<const ast::literal_expr>(&expr);
  if (lit == nullptr || lit->lit_kind != token_kind::string_lit) {
    return std::nullopt;
  }
  auto text = std::string_view(lit->value);
  if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
    text = text.substr(1, text.size() - 2);
  }
  if (!is_builtin_scalar_name(text)) {
    return std::nullopt;
  }
  return session_.types_.builtin(text);
}

auto checker::builtin_scalar_argument(const ast::expr &arg)
    -> std::optional<type_id> {
  if (arg.kind != ast::node_kind::ident_expr) {
    return std::nullopt;
  }
  const auto &name = ast::cast<const ast::ident_expr>(arg).name;
  if (!is_builtin_scalar_name(name) || lookup_type_param(name).has_value() ||
      find_type_decl_by_name(name).has_value()) {
    return std::nullopt;
  }
  return session_.types_.builtin(name);
}

auto checker::predicate_narrowing(const ast::call_expr &call)
    -> std::optional<narrowing> {
  if (!call.args.empty() || call.callee == nullptr) {
    return std::nullopt;
  }
  auto args = explicit_generic_args{};
  const auto *base = explicit_generic_callee(*call.callee, args);
  if (base == nullptr) {
    return std::nullopt;
  }
  // Another function of the same name says nothing about a type.
  const auto callee = find_function_callee(*base);
  if (!callee.has_value() || callee->owner == nullptr ||
      callee->owner->module_name != "std.traits") {
    return std::nullopt;
  }
  const auto &predicate = callee->decl->name;
  if (predicate == "is_same" && args.size() == 2) {
    for (const auto &[one, other] :
         {std::pair{args[0].value, args[1].value},
          std::pair{args[1].value, args[0].value}}) {
      const auto subject = condition_subject(*one);
      const auto type = builtin_scalar_argument(*other);
      if (subject.has_value() && type.has_value()) {
        return with_else(*subject, type_domain{*type});
      }
    }
    return std::nullopt;
  }
  if (!predicate.starts_with("is_") || args.size() != 1) {
    return std::nullopt;
  }
  const auto members = category_members(predicate.substr(3));
  const auto subject = condition_subject(*args[0].value);
  if (!members.has_value() || !subject.has_value()) {
    return std::nullopt;
  }
  return with_else(*subject, *members);
}

/// Completes a narrowing with its `else` domain, when one can be stated.
auto checker::with_else(type_id param, const type_domain &then_domain)
    -> narrowing {
  auto out = narrowing{
      .param = param, .then_domain = then_domain, .else_domain = std::nullopt};
  if (const auto current = domain_of(param)) {
    out.then_domain = intersect_domains(*current, then_domain);
    out.else_domain = subtract_domains(*current, then_domain);
  }
  return out;
}

/// What `condition` establishes about a single type parameter, or
/// `nullopt` when it is not a condition this compiler reads facts from.
/// The forms read are the ones `std.limits` and `std.traits` are written
/// in: `T.name() == "lit"` (directly or through a `let` alias), `or`,
/// `not`, and the category predicates `is_integer[T]()` and friends.
/// `implements[T, C]()` with `T` a parameter of the code being checked:
/// that parameter and what `C` names. Reports nothing; the call's own check
/// does.
auto checker::implements_subject_of(const ast::expr &condition)
    -> std::optional<std::pair<type_id, satisfaction_term>> {
  if (condition.kind == ast::node_kind::group_expr) {
    const auto &group = ast::cast<const ast::group_expr>(condition);
    return group.inner != nullptr ? implements_subject_of(*group.inner)
                                  : std::nullopt;
  }
  if (condition.kind != ast::node_kind::call_expr) {
    return std::nullopt;
  }
  const auto &call = ast::cast<const ast::call_expr>(condition);
  auto explicit_args = explicit_generic_args{};
  const auto *base = call.callee != nullptr
                         ? explicit_generic_callee(*call.callee, explicit_args)
                         : nullptr;
  if (base == nullptr || base->kind != ast::node_kind::ident_expr ||
      ast::cast<const ast::ident_expr>(*base).name != "implements" ||
      explicit_args.size() != 2 || !call.args.empty() ||
      explicit_args[1].value->kind != ast::node_kind::ident_expr) {
    return std::nullopt;
  }
  const auto param = condition_subject(*explicit_args[0].value);
  if (!param.has_value()) {
    return std::nullopt;
  }
  // Read for narrowing only, so not kept: the call's own check resolves
  // the name again and reports what is wrong with it.
  auto named = ast::named_type{};
  named.span = explicit_args[1].value->span;
  named.path = {ast::cast<const ast::ident_expr>(*explicit_args[1].value).name};
  auto ctx = current_resolve_ctx();
  ctx.quiet = true;
  auto term = resolve_satisfaction_term(named, ctx);
  if (!term.has_value()) {
    return std::nullopt;
  }
  return std::pair{*param, std::move(*term)};
}

auto checker::narrowing_of(const ast::expr &condition)
    -> std::optional<narrowing> {
  if (condition.kind == ast::node_kind::group_expr) {
    const auto &group = ast::cast<const ast::group_expr>(condition);
    return group.inner != nullptr ? narrowing_of(*group.inner) : std::nullopt;
  }
  if (condition.kind == ast::node_kind::unary_expr) {
    const auto &unary = ast::cast<const ast::unary_expr>(condition);
    if (unary.op != ast::unary_op::logical_not || unary.operand == nullptr) {
      return std::nullopt;
    }
    auto inner = narrowing_of(*unary.operand);
    if (inner.has_value()) {
      std::swap(inner->then_domain, inner->else_domain);
    }
    return inner;
  }
  if (condition.kind == ast::node_kind::binary_expr) {
    const auto &binary = ast::cast<const ast::binary_expr>(condition);
    if (binary.lhs == nullptr || binary.rhs == nullptr) {
      return std::nullopt;
    }
    if (binary.op == ast::binary_op::logical_or ||
        binary.op == ast::binary_op::logical_and) {
      const auto lhs = narrowing_of(*binary.lhs);
      const auto rhs = narrowing_of(*binary.rhs);
      // `is_integer[T]() and bits[T]() <= 64`: the branch runs only when
      // both hold, so it has at least what the side that narrows says. Its
      // `else` gets nothing — the other side failing says nothing about
      // `T`.
      if (binary.op == ast::binary_op::logical_and && (lhs || rhs) &&
          !(lhs && rhs && lhs->param == rhs->param)) {
        const auto &known = lhs ? *lhs : *rhs;
        if ((lhs && rhs) || !known.then_domain.has_value()) {
          return std::nullopt;
        }
        return narrowing{.param = known.param,
                         .then_domain = known.then_domain,
                         .else_domain = std::nullopt};
      }
      if (!lhs || !rhs || lhs->param != rhs->param) {
        return std::nullopt;
      }
      // One of two holds, or both do. Without a domain for a side, `or` says
      // nothing, and `and` says what the other side does.
      const auto either = [](const std::optional<type_domain> &a,
                             const std::optional<type_domain> &b) {
        return a && b ? std::optional{unite_domains(*a, *b)} : std::nullopt;
      };
      const auto both = [](const std::optional<type_domain> &a,
                           const std::optional<type_domain> &b) {
        return a && b ? std::optional{intersect_domains(*a, *b)} : a ? a : b;
      };
      const auto is_or = binary.op == ast::binary_op::logical_or;
      auto out = narrowing{
          .param = lhs->param,
          .then_domain = is_or ? either(lhs->then_domain, rhs->then_domain)
                               : both(lhs->then_domain, rhs->then_domain),
          .else_domain = is_or ? both(lhs->else_domain, rhs->else_domain)
                               : either(lhs->else_domain, rhs->else_domain)};
      if (!out.then_domain.has_value() && !out.else_domain.has_value()) {
        return std::nullopt;
      }
      return out;
    }
    if (binary.op == ast::binary_op::eq_eq ||
        binary.op == ast::binary_op::bang_eq) {
      auto param = reflected_name_of(*binary.lhs);
      auto named = builtin_named_by(*binary.rhs);
      if (!param || !named) {
        param = reflected_name_of(*binary.rhs);
        named = builtin_named_by(*binary.lhs);
      }
      if (!param || !named) {
        return std::nullopt;
      }
      auto out = with_else(*param, type_domain{*named});
      if (binary.op == ast::binary_op::bang_eq) {
        std::swap(out.then_domain, out.else_domain);
      }
      return out;
    }
    return std::nullopt;
  }
  if (condition.kind == ast::node_kind::call_expr) {
    // `implements[T, numeric]()` says what `is_numeric[T]()` says.
    if (const auto implied = implements_subject_of(condition);
        implied.has_value() && implied->second.concept_decl != nullptr) {
      if (const auto members =
              category_members(implied->second.concept_decl->name)) {
        return with_else(implied->first, *members);
      }
      return std::nullopt;
    }
    return predicate_narrowing(ast::cast<const ast::call_expr>(condition));
  }
  return std::nullopt;
}

auto checker::domain_facts(const type_domain &domain)
    -> std::vector<type_fact> {
  if (domain.empty()) {
    return {};
  }
  if (const auto it = domain_facts_cache_.find(domain);
      it != domain_facts_cache_.end()) {
    return it->second;
  }
  auto facts = std::vector<type_fact>{};
  if (const auto *traits_module = index_.find_module("std.traits")) {
    for (const auto &[name, trait] : traits_module->traits) {
      if (trait.decl == nullptr || !trait.decl->type_params.empty()) {
        continue;
      }
      const auto all = std::ranges::all_of(domain, [&](type_id member) -> bool {
        return satisfies_trait(member, *trait.decl, {});
      });
      if (all) {
        facts.push_back(type_fact{.trait = trait.decl, .args = {}});
      }
    }
  }
  std::ranges::sort(facts, {}, [](const type_fact &fact) -> std::string {
    return fact.trait->name;
  });
  domain_facts_cache_.emplace(domain, facts);
  return facts;
}

/// What the bounds in scope say about `type`. This is asked before any impl:
/// a bound comes first in the code it covers.
auto checker::facts_of(type_id type) -> std::vector<type_fact> {
  auto facts = std::vector<type_fact>{};
  if (const auto it = declared_facts_.find(type);
      it != declared_facts_.end()) {
    facts = it->second.traits;
  }
  const auto add = [&](const std::vector<type_fact> &more) -> void {
    for (const auto &fact : more) {
      if (!std::ranges::contains(facts, fact)) {
        facts.push_back(fact);
      }
    }
  };
  // `some show` promises `show`, what `show` requires, and no more.
  const auto promised = session_.types_.entry(type).existential_bound;
  for (const auto &required : promised) {
    if (required.trait != nullptr) {
      add_fact_closure(*required.trait, required.trait_args, facts);
    }
  }
  add(promised_facts(type).traits);
  for (const auto &[subject, scoped] : scoped_facts_) {
    if (subject == type) {
      add(scoped.traits);
    }
  }
  if (const auto domain = domain_of(type)) {
    add(domain_facts(*domain));
  }
  // An iterator is its own collection. What `iter` is stays open: a type with
  // an impl of its own may have another.
  if (const auto iterator = std::ranges::find_if(
          facts, [&](const type_fact &fact) -> bool {
            return fact.trait->name == "iterator" &&
                   fact.trait == standard_trait("iterator");
          });
      iterator != facts.end() && own_collections_on()) {
    const auto *trait = iterator->trait;
    for (size_t i = 0, stated = facts.size(); i < stated; ++i) {
      if (facts[i].trait != trait) {
        continue;
      }
      auto implied =
          type_fact{.trait = standard_trait("into_iterator"),
                    .args = facts[i].args};
      if (!std::ranges::contains(facts, implied)) {
        implied.by_rule = true;
        facts.push_back(std::move(implied));
      }
    }
  }
  return facts;
}

auto checker::prefer_stated(std::vector<type_fact> &facts) -> void {
  if (!std::ranges::all_of(facts, &type_fact::by_rule)) {
    std::erase_if(facts,
                  [](const type_fact &fact) { return fact.by_rule; });
  }
}

auto checker::fact_on(type_id type, const ast::trait_decl *trait)
    -> std::optional<type_fact> {
  if (trait == nullptr) {
    return std::nullopt;
  }
  auto facts = facts_of(strip_refs(settle(type)));
  const auto found = std::ranges::find(facts, trait, &type_fact::trait);
  return found != facts.end() ? std::optional{std::move(*found)} : std::nullopt;
}

auto checker::only_bounds_say(type_id type) const -> bool {
  const auto kind = session_.types_.entry(type).kind;
  return kind == type_kind::type_param_kind ||
         kind == type_kind::existential_kind;
}

auto checker::decided_by_bound(type_id type, const ast::trait_decl *trait)
    -> bool {
  if (only_bounds_say(type)) {
    return true;
  }
  // The builtin scalars have their operators and formats without an impl.
  if (session_.types_.entry(type).kind == type_kind::builtin_kind) {
    return false;
  }
  const auto fact = fact_on(type, trait);
  return fact.has_value() &&
         (mentions_template_param(type) ||
          std::ranges::any_of(fact->args, [&](type_id arg) -> bool {
            return mentions_template_param(arg);
          }));
}

auto checker::loop_decided_by_bound(type_id type) -> bool {
  return decided_by_bound(type, standard_trait("iterator")) ||
         decided_by_bound(type, standard_trait("into_iterator"));
}

auto checker::index_decided_by_bound(type_id object, std::string_view trait,
                                     type_id key) -> bool {
  if (only_bounds_say(object)) {
    return true;
  }
  const auto facts = facts_of(object);
  return decided_by_bound(object, standard_trait(trait)) &&
         index_fact(facts, trait, key) != nullptr;
}

auto checker::bound_provides(type_id type, std::string_view name,
                             const trait_prefix *prefix) -> bool {
  const auto subject = strip_refs(settle(type));
  return std::ranges::any_of(
      facts_of(subject), [&](const type_fact &fact) -> bool {
        return (prefix == nullptr ||
                prefix_admits(*prefix, subject, fact.trait, fact.args)) &&
               trait_declares_method(*fact.trait, name);
      });
}

/// Recursively resolves a type-position AST node to an interned `type_id`,
/// dispatching on its concrete kind. `named_type` is the only case with
/// real resolution work (see `resolve_named_type`); the rest just resolve
/// their component types structurally.
auto checker::resolve_type(const ast::type_expr &type, const resolve_ctx &ctx)
    -> type_id {
  if (type.has_error) {
    return k_unknown_type;
  }

  switch (type.kind) {
  case ast::node_kind::named_type:
    return resolve_named_type(ast::cast<const ast::named_type>(type), ctx);
  case ast::node_kind::tuple_type: {
    const auto &tuple = ast::cast<const ast::tuple_type>(type);
    auto elements = std::vector<type_id>{};
    elements.reserve(tuple.elements.size());
    for (const auto &element : tuple.elements) {
      elements.push_back(element != nullptr ? resolve_type(*element, ctx)
                                            : k_unknown_type);
    }
    return session_.types_.tuple_of(std::move(elements));
  }
  case ast::node_kind::slice_type: {
    const auto &slice = ast::cast<const ast::slice_type>(type);
    const auto element = slice.element != nullptr
                             ? resolve_type(*slice.element, ctx)
                             : k_unknown_type;
    return session_.types_.builtin_generic("slice", {element});
  }
  case ast::node_kind::array_type: {
    const auto &array = ast::cast<const ast::array_type>(type);
    const auto element = array.element != nullptr
                             ? resolve_type(*array.element, ctx)
                             : k_unknown_type;
    const auto length = array.size != nullptr
                            ? resolve_length_arg(*array.size, ctx)
                            : k_unknown_type;
    return array_with_length(element, length);
  }
  case ast::node_kind::ref_type: {
    const auto &ref = ast::cast<const ast::ref_type>(type);
    const auto inner =
        ref.inner != nullptr ? resolve_type(*ref.inner, ctx) : k_unknown_type;
    return session_.types_.ref_to(inner, ref.is_mut);
  }
  case ast::node_kind::ptr_type: {
    const auto &ptr = ast::cast<const ast::ptr_type>(type);
    const auto inner =
        ptr.inner != nullptr ? resolve_type(*ptr.inner, ctx) : k_unknown_type;
    return session_.types_.ptr_to(inner, ptr.is_mut);
  }
  case ast::node_kind::mut_type:
    return resolve_mut_type(ast::cast<const ast::mut_type>(type), ctx);
  case ast::node_kind::fn_type: {
    const auto &fn = ast::cast<const ast::fn_type>(type);
    auto params = std::vector<type_id>{};
    params.reserve(fn.param_types.size());
    for (const auto &param : fn.param_types) {
      params.push_back(param != nullptr ? resolve_type(*param, ctx)
                                        : k_unknown_type);
    }
    const auto result = fn.return_type != nullptr
                            ? resolve_type(*fn.return_type, ctx)
                            : session_.types_.builtin("unit");
    return session_.types_.fn_of(std::move(params), result);
  }
  case ast::node_kind::refinement_type: {
    // An *inline* refinement (`x: int32 where self > 0`) — one written with
    // no declaration to name it. A refinement written as a `type`
    // declaration never reaches here; it is minted, nominally, by
    // `make_refinement_type`.
    const auto &refinement = ast::cast<const ast::refinement_type>(type);
    const auto base = refinement.base != nullptr
                          ? resolve_type(*refinement.base, ctx)
                          : k_unknown_type;
    const auto *predicate =
        ast::as<const ast::expr>(refinement.predicate.get());
    if (predicate == nullptr || predicate->has_error) {
      return base;
    }
    return session_.types_.refinement_of(
        nullptr, std::format("{} where ...", session_.types_.spelling(base)),
        file_.module_name_, base, {}, predicate);
  }
  case ast::node_kind::quote_type: {
    const auto &quote = ast::cast<const ast::quote_type>(type);
    switch (quote.quote_kind) {
    case ast::quote_fragment_kind::expr:
      return session_.types_.builtin("expr");
    case ast::quote_fragment_kind::stmt:
      return session_.types_.builtin("stmt");
    case ast::quote_fragment_kind::def_expr:
      return session_.types_.builtin("def_expr");
    case ast::quote_fragment_kind::type_expr:
      return session_.types_.builtin("type_expr");
    case ast::quote_fragment_kind::none:
      return k_unknown_type;
    }
  }
  case ast::node_kind::splice_type: {
    const auto &splice = ast::cast<const ast::splice_type>(type);
    return resolve_splice_type(splice, ctx);
  }
  case ast::node_kind::existential_type:
    return resolve_existential_type(
        ast::cast<const ast::existential_type>(type), ctx);
  default:
    return k_unknown_type;
  }
}

/// Resolves `some Bound` in a function's return type (`ctx.returned_by`) to
/// the `existential_kind` type for the answers `ctx` gives the function's
/// parameters. The function's own check and every call read the same node, so
/// they agree on the type. Anywhere else it is an error, reported unless
/// `ctx.quiet`.
///
/// A `generator def`'s `some iterator[T]` is `generator[T]` for its body and
/// its callers alike (`ctx.returns_generator()`).
auto checker::resolve_existential_type(const ast::existential_type &ety,
                                       const resolve_ctx &ctx) -> type_id {
  if (!ctx.existential_allowed) {
    if (!ctx.quiet) {
      error_with_help(
          ety.span,
          "`some Trait[Args]` is only supported as a function's return "
          "type",
          "existential type not allowed here",
          "`some Trait` names an opaque type chosen by whatever function "
          "returns it; write a concrete type (or a generic type "
          "parameter) here instead.");
    }
    return k_unknown_type;
  }
  if (ctx.returns_generator()) {
    if (ety.value.terms.size() != 1 || ety.value.terms[0].type == nullptr ||
        ety.value.terms[0].type->kind != ast::node_kind::named_type) {
      return k_unknown_type;
    }
    const auto &named =
        ast::cast<const ast::named_type>(*ety.value.terms[0].type);
    if (named.path.size() != 1 || named.path.front() != "iterator" ||
        named.type_args.size() != 1) {
      return k_unknown_type;
    }
    auto args = resolve_type_args(named.type_args, ctx);
    const auto item = args.empty() ? k_unknown_type : args.front();
    return session_.types_.builtin_generic("generator", {item});
  }
  auto bound = std::vector<bound_trait_ref>{};
  for (const auto &term : ety.value.terms) {
    if (term.type == nullptr || term.type->kind != ast::node_kind::named_type) {
      continue;
    }
    const auto &named = ast::cast<const ast::named_type>(*term.type);
    if (named.path.empty()) {
      continue;
    }
    if (names_copy(named)) {
      bound.push_back(bound_trait_ref{
          .trait_name = "copy", .trait_args = {}, .is_copy = true});
      continue;
    }
    const auto trait = find_trait_decl(named.path);
    if (const auto category = trait.has_value()
                                  ? std::nullopt
                                  : find_concept_decl(named.path);
        category.has_value() && category->decl != nullptr) {
      bound.push_back(bound_trait_ref{
          .trait_name = category->decl->name,
          .trait_args = resolve_type_args(named.type_args, ctx),
          .concept_decl = category->decl});
      continue;
    }
    const auto &trait_name =
        trait.has_value() ? trait->ref.decl->name : named.path.back();
    if (!ctx.quiet && !trait.has_value()) {
      error_with_help(
          term.span,
          std::format("`{}` is not a known trait or concept", trait_name),
          "unknown name in existential bound",
          "Name a `trait` or a `concept` in scope after `some`, as in "
          "`some show + integer`.");
    }
    auto args = trait.has_value()
                    ? resolve_trait_args(*trait->ref.decl, named, ctx)
                    : resolve_type_args(named.type_args, ctx);
    bound.push_back(
        bound_trait_ref{.trait_name = trait_name,
                        .trait = trait.has_value() ? trait->ref.decl : nullptr,
                        .trait_args = std::move(args)});
  }
  const auto original = cache_.existential_originals_.find(&ety);
  const auto &written = original != cache_.existential_originals_.end()
                            ? *original->second
                            : ety;
  cache_.existential_sources_.try_emplace(
      &written, cache_state::existential_source{
                    .decl = ctx.returned_by,
                    .block = ctx.returned_block,
                    .owner = ctx.module});
  // One type for each set of answers to the function's parameters.
  auto args = std::vector<type_id>{};
  const auto add = [&](const std::vector<ast::type_param> &params) -> void {
    for (const auto &param : params) {
      if (param.name.empty()) {
        continue;
      }
      auto answer = std::optional<type_id>{};
      if (ctx.param_bindings != nullptr) {
        if (const auto it = ctx.param_bindings->find(param.name);
            it != ctx.param_bindings->end()) {
          answer = it->second;
        }
      }
      if (!answer.has_value() && ctx.use_type_param_stack) {
        answer = lookup_type_param(param.name);
      }
      args.push_back(answer.value_or(param_id(param)));
    }
  };
  if (ctx.returned_block != nullptr) {
    add(*ctx.returned_block);
  }
  if (ctx.returned_by != nullptr) {
    add(ctx.returned_by->type_params);
  }
  return session_.types_.existential(&written, std::move(bound),
                                     std::move(args));
}

auto checker::hidden_type(type_id existential) -> type_id {
  const auto entry = session_.types_.entry(existential); // copy: may intern
  if (!session_.types_.is_unknown(entry.result)) {
    return settle(entry.result);
  }
  const auto found = cache_.existential_sources_.find(entry.written);
  if (found == cache_.existential_sources_.end()) {
    return k_unknown_type;
  }
  if (found->second.hidden == k_unknown_type && found->second.decl != nullptr) {
    (void)check_body_early(*found->second.decl, found->second.owner);
  }
  const auto source = cache_.existential_sources_.at(entry.written);
  if (source.hidden == k_unknown_type) {
    return k_unknown_type;
  }
  auto params = std::vector<type_id>{};
  for (const auto *list : {source.block, &source.decl->type_params}) {
    if (list == nullptr) {
      continue;
    }
    for (const auto &param : *list) {
      if (!param.name.empty()) {
        params.push_back(param_id(param));
      }
    }
  }
  auto answers = param_subst{};
  for (size_t i = 0; i < params.size() && i < entry.args.size(); ++i) {
    answers.emplace(params[i], entry.args[i]);
  }
  return substitute_solved(settle(source.hidden), answers);
}

auto checker::mentions_existential(type_id id) -> bool {
  if (cache_.existential_sources_.empty()) {
    return false;
  }
  const auto &entry = session_.types_.entry(id);
  return entry.kind == type_kind::existential_kind ||
         (entry.result != k_unknown_type &&
          mentions_existential(entry.result)) ||
         std::ranges::any_of(entry.args, [this](type_id arg) -> bool {
           return mentions_existential(arg);
         });
}

auto checker::writes_existential(type_id id,
                                 const ast::existential_type *written)
    -> bool {
  const auto &entry = session_.types_.entry(id);
  if (entry.kind == type_kind::existential_kind) {
    return entry.written == written;
  }
  return (entry.result != k_unknown_type &&
          writes_existential(entry.result, written)) ||
         std::ranges::any_of(entry.args, [&](type_id arg) -> bool {
           return writes_existential(arg, written);
         });
}

auto checker::reveal(type_id id) -> type_id {
  if (!mentions_existential(id)) {
    return id;
  }
  auto subst = instance_subst{};
  const auto collect = [&](auto &self, type_id at) -> void {
    const auto entry = session_.types_.entry(at); // copy: may intern
    if (entry.kind == type_kind::existential_kind) {
      if (subst.params.contains(at)) {
        return;
      }
      subst.params.emplace(at, at);
      // A chain this long is of a type that contains itself at ever larger
      // arguments, which `record_hidden_type` reports.
      constexpr auto longest = std::size_t{64};
      if (std::ranges::contains(revealing_, at) ||
          revealing_.size() >= longest) {
        return;
      }
      const auto hidden = hidden_type(at);
      if (!session_.types_.is_unknown(hidden)) {
        revealing_.push_back(at);
        subst.params.insert_or_assign(at, reveal(hidden));
        revealing_.pop_back();
      }
      return;
    }
    if (entry.result != k_unknown_type) {
      self(self, entry.result);
    }
    for (const auto arg : entry.args) {
      self(self, arg);
    }
  };
  collect(collect, settle(id));
  return substitute_type(id, subst);
}

auto checker::with_revealed(type_id type, std::function<void(type_id)> use)
    -> void {
  const auto revealed = reveal(type);
  if (!mentions_existential(revealed)) {
    use(revealed);
    return;
  }
  pending_reveals_.push_back(
      pending_reveal{.type = type,
                     .use = std::move(use),
                     .file = file_.file_id_,
                     .module = file_.module_,
                     .current_template = function_.current_template_});
}

auto checker::promise_help(type_id subject, std::string_view wanted)
    -> std::optional<std::string> {
  const auto &entry = session_.types_.entry(strip_refs(settle(subject)));
  if (entry.kind != type_kind::existential_kind) {
    return std::nullopt;
  }
  return std::format("The function that returns this says only that it is "
                     "`{0}`, so that is all its callers can rely on. If they "
                     "need `{1}`, declare the function to return `{0} + {1}`.",
                     entry.name, wanted);
}

auto checker::flush_revealed() -> void {
  const auto file = file_.file_id_;
  const auto *module = file_.module_;
  const auto *current_template = function_.current_template_;
  for (const auto &item : std::exchange(pending_reveals_, {})) {
    // One still hidden is of a function whose error is reported.
    const auto revealed = reveal(item.type);
    if (!mentions_existential(revealed)) {
      file_.file_id_ = item.file;
      file_.module_ = item.module;
      function_.current_template_ = item.current_template;
      item.use(revealed);
    }
  }
  file_.file_id_ = file;
  file_.module_ = module;
  function_.current_template_ = current_template;
}

/// A quoted `` `(int32)` `` or `` `(std.foo.bar)` `` classifies as an
/// `expr` fragment at parse time (`parser::classify_and_parse_quote_
/// fragment` has no annotation context to know it's meant as a type — see
/// its doc comment) — the disambiguation is genuinely deferred to this
/// layer. Here, in type position, a bare name or dotted path is
/// unambiguous: it can only sensibly mean a named type, so reinterpret it
/// as one rather than rejecting the splice. Anything structurally richer
/// (a call, a binary expression, ...) isn't reinterpreted — return
/// `nullptr` and let the caller report the mismatch.
auto checker::reinterpret_as_named_type(const ast::node &fragment)
    -> const ast::type_expr * {
  auto path = std::vector<std::string>{};
  if (const auto *ident = ast::as<const ast::ident_expr>(&fragment)) {
    path.push_back(ident->name);
  } else if (const auto *module_path =
                 ast::as<const ast::module_path_expr>(&fragment)) {
    path = module_path->segments;
  } else {
    return nullptr;
  }
  auto named = ast::make<ast::named_type>();
  named->span = fragment.span;
  named->path = std::move(path);
  const auto *raw = named.get();
  session_.synthesized_types_.push_back(std::move(named));
  return raw;
}

/// Type-position splice: `~(expr)`. Evaluates the operand at compile time
/// (mirroring `infer_expr`'s `splice_expr` case) and, if it resolves to a
/// `type_expr_fragment` quote value, resolves the wrapped `ast::type_expr`
/// in `splice.operand`'s place. No hygiene yet (M5): the wrapped type is
/// resolved against `ctx`, the splice site's own resolve context, not the
/// quote site's.
auto checker::resolve_splice_type(const ast::splice_type &splice,
                                  const resolve_ctx &ctx) -> type_id {
  if (splice.operand == nullptr) {
    return k_unknown_type;
  }
  const auto operand_type = infer_expr(*splice.operand, k_unknown_type);
  require_quote_value(operand_type, splice.operand->span,
                      "a type-position splice");
  const auto fragment_value = comptime_eval_.evaluate(*splice.operand);
  if (fragment_value.is_error()) {
    return k_error_type;
  }
  if (fragment_value.kind == comptime::value_kind::type_expr_fragment &&
      fragment_value.fragment != nullptr) {
    const auto *fragment_type =
        ast::as<const ast::type_expr>(fragment_value.fragment);
    if (fragment_type != nullptr) {
      return resolve_type(*fragment_type, ctx);
    }
  }
  if (fragment_value.kind == comptime::value_kind::expr_fragment &&
      fragment_value.fragment != nullptr) {
    if (const auto *reinterpreted =
            reinterpret_as_named_type(*fragment_value.fragment)) {
      return resolve_type(*reinterpreted, ctx);
    }
  }
  error_with_help(
      splice.operand->span,
      std::format("a type-position splice must resolve to a quoted "
                  "type, found {}",
                  quote_fragment_kind_name(fragment_value.kind)),
      "this splice is used in type position",
      "Only a value quoted as `` `(...)` `` with `type_expr` content "
      "can be spliced into a type position.");
  return k_error_type;
}

// ------------------------------------------------------------------------
//  Bounds at the call site (phase 9, rule 3)
// ------------------------------------------------------------------------

/// Whether `str` has a trait from `std.traits` without an `impl` of it:
/// `std.string` gives it `eq` and `cmp` as `extend` methods with their own
/// signatures, and it formats without one. Every other builtin scalar has
/// real impls (`traits.scalar.cn`), found the ordinary way.
auto checker::builtin_has_trait(type_id member, const ast::trait_decl &trait)
    -> bool {
  const auto *traits_module = index_.find_module("std.traits");
  if (traits_module == nullptr) {
    return false;
  }
  const auto it = traits_module->traits.find(trait.name);
  if (it == traits_module->traits.end() || it->second.decl != &trait) {
    return false;
  }
  const auto &entry = session_.types_.entry(member);
  if (entry.kind != type_kind::builtin_kind || entry.name != "str") {
    return false;
  }
  return trait.name == "eq" || trait.name == "ord" || trait.name == "show" ||
         trait.name == "debug";
}

auto checker::unmet_impl_bound(const impl_match &match)
    -> std::optional<std::pair<type_id, std::string>> {
  const auto &impl = *match.impl;
  if (impl.ref.decl == nullptr || (impl.ref.decl->type_params.empty() &&
                                   impl.ref.decl->where_constraints.empty())) {
    return std::nullopt;
  }
  const auto subject = substitute_solved(impl.target, match.bindings);
  // The question comes up in its own answer. For an impl that names its type
  // the bounds hold when nothing else fails, as for a type that holds itself.
  // For every type at once that would let `impl[T: a] b for T` and
  // `impl[T: b] a for T` give each other to all types, so there it is a no.
  static constexpr size_t k_max_depth = 32;
  if (bounds_in_check_.size() >= k_max_depth ||
      !bounds_in_check_.emplace(subject, &impl).second) {
    return is_blanket_target(impl.target)
               ? std::optional{std::pair{subject, impl.trait->name}}
               : std::nullopt;
  }
  const auto scope = bindings_by_name(match.bindings);
  const auto ctx = resolve_ctx{.module = impl.module,
                               .param_bindings = &scope,
                               .use_type_param_stack = false,
                               .quiet = true};
  auto unmet = std::optional<std::pair<type_id, std::string>>{};
  const auto check = [&](type_id on, const ast::type_expr &bound) -> void {
    auto missing = bound_holds(on, bound, ctx);
    if (!unmet.has_value() && !missing.empty()) {
      unmet.emplace(on, std::move(missing.front()));
    }
  };
  in_scope_of(impl.module, impl.ref.file_id, [&] -> void {
    for (const auto &param : impl.ref.decl->type_params) {
      const auto solved = scope.find(param.name);
      if (!param.name.empty() && !param.is_value_param &&
          param.bound_or_type != nullptr && solved != scope.end()) {
        check(solved->second, *param.bound_or_type);
      }
    }
    for (const auto &constraint : impl.ref.decl->where_constraints) {
      if (constraint.subject == nullptr ||
          constraint.bound_or_type == nullptr) {
        continue;
      }
      const auto on = resolve_type(*constraint.subject, ctx);
      if (!session_.types_.is_unknown(on)) {
        check(on, *constraint.bound_or_type);
      }
    }
  });
  bounds_in_check_.erase({subject, &impl});
  return unmet;
}

auto checker::structural_missing_element(type_id subject,
                                         std::string_view trait_name)
    -> std::optional<std::string> {
  const auto stripped = strip_refs(subject);
  const auto entry = session_.types_.entry(stripped);
  if (!is_structural_comparand(entry)) {
    return std::nullopt;
  }
  const auto match = find_impl(stripped, standard_trait(trait_name));
  const auto unmet =
      match.has_value() ? unmet_impl_bound(*match) : std::nullopt;
  if (!unmet.has_value()) {
    return std::nullopt;
  }
  return structural_unmet_help(entry, unmet->first, unmet->second);
}

auto checker::makes_self(const ast::trait_decl &trait) -> bool {
  for (const auto &item : trait.items) {
    if (const auto *assoc =
            ast::as<const ast::associated_type_decl_node>(item.get())) {
      // `type output = self`
      if (assoc->value.default_type != nullptr) {
        return true;
      }
    } else if (const auto *method =
                   ast::as<const ast::func_decl>(item.get())) {
      const auto terms = trait_terms_of(trait, *method, {});
      if (tells_param(terms.result, terms.subject)) {
        return true;
      }
    }
  }
  return false;
}

/// Whether `subject` implements `trait[args]` where a call needs it to:
/// through a bound in scope, or through an `impl` (or being a builtin number).
auto checker::satisfies_trait(type_id subject, const ast::trait_decl &trait,
                              const std::vector<type_id> &args) -> bool {
  // `send` and `share` are derived from a type's parts (ch. 18), so a type
  // satisfies them without an `impl`, and a reference by what it reaches.
  if (const auto shares = concurrency_trait(trait); shares.has_value()) {
    if (session_.types_.is_unknown(subject) && !is_rigid_param(subject)) {
      return true;
    }
    auto visiting = std::unordered_set<type_id>{};
    return !concurrency_offender(subject, *shares, visiting).has_value();
  }
  // A reference is looked through below, so a `&list[T]` has its list's
  // traits. A `&int32` does not have `int32`'s: it is an address, and a
  // generic body comparing or adding two of them would compute with the
  // addresses — the trap `needs_explicit_deref` refuses in direct code.
  if (needs_explicit_deref(subject)) {
    return false;
  }
  const auto stripped = strip_refs(subject);
  if (session_.types_.is_unknown(stripped) && !is_rigid_param(stripped)) {
    return true;
  }
  if (stripped == k_error_type) {
    return true;
  }
  const auto args_agree = [&](const std::vector<type_id> &have) -> bool {
    if (args.size() != have.size()) {
      return args.empty();
    }
    for (size_t i = 0; i < args.size(); ++i) {
      if (args[i] != have[i] && !session_.types_.is_unknown(args[i]) &&
          !session_.types_.is_unknown(have[i])) {
        return false;
      }
    }
    return true;
  };
  const auto stated = [&](const type_fact &fact) -> bool {
    return fact.trait == &trait && args_agree(fact.args);
  };
  // `where &C: into_iterator[E]` is about the borrow itself.
  if (stripped != subject && std::ranges::any_of(facts_of(subject), stated)) {
    return true;
  }
  if (borrow_gap_of(subject, trait, args) != borrow_gap::none) {
    return false;
  }
  if (std::ranges::any_of(facts_of(stripped), stated)) {
    return true;
  }
  if (is_rigid_param(stripped)) {
    // An impl for every type serves this one too; its own bounds are among
    // what `impls_for` checks.
    return has_impl(stripped, &trait, args);
  }
  // A refined type has the traits of its base, as its operators do, unless
  // the trait can hand out a new `self`: the base's impl would make one that
  // nothing has checked against the predicate.
  if (session_.types_.entry(stripped).kind == type_kind::refinement_kind &&
      impls_for(stripped, &trait, args).empty() && !makes_self(trait)) {
    return satisfies_trait(session_.types_.strip_refinement(stripped), trait,
                           args);
  }
  // A bound fixes each associated type that has a default to that default
  // (`bound_assoc_type`), so a type whose impl sets it otherwise does not
  // meet the bound: `T: neg` makes `-x` a `T`, and `str + str` is a
  // `string`.
  if (bound_assoc_override(stripped, trait, args).has_value()) {
    return false;
  }
  if (builtin_has_trait(stripped, trait)) {
    return true;
  }
  // An impl serves the type only when its own bounds hold there: `(int32,
  // str)` is `eq` and `(int32, fn() -> int32)` is not, and with
  // `impl[T: show] show for wrap[T]` neither is a `wrap[fn() -> int32]`.
  return std::ranges::any_of(impls_for(stripped, &trait, args),
                             [&](const impl_match &match) -> bool {
                               return !unmet_impl_bound(match).has_value();
                             });
}

auto checker::receivers_of(const ast::trait_decl &trait) -> trait_receivers {
  if (const auto known = trait_receivers_.find(&trait);
      known != trait_receivers_.end()) {
    return known->second;
  }
  auto closure = std::vector<type_fact>{};
  add_fact_closure(trait, {}, closure);
  auto receivers = trait_receivers{};
  for (const auto &fact : closure) {
    for (const auto &item : fact.trait->items) {
      if (const auto *method = ast::as<const ast::func_decl>(item.get())) {
        const auto mode = declared_receiver(*method);
        receivers.takes = receivers.takes || mode == receiver_mode::consuming;
        receivers.changes =
            receivers.changes || mode == receiver_mode::exclusive;
      }
    }
  }
  trait_receivers_.emplace(&trait, receivers);
  return receivers;
}

auto checker::borrow_gap_of(type_id subject, const ast::trait_decl &trait,
                            const std::vector<type_id> &args) -> borrow_gap {
  if (session_.types_.entry(subject).kind != type_kind::ref_kind) {
    return borrow_gap::none;
  }
  if (&trait == standard_trait("into_iterator")) {
    return lent_loop_gap(subject,
                         args.size() == 1 ? args.front() : k_unknown_type);
  }
  const auto receivers = receivers_of(trait);
  if (receivers.takes && !type_is_copy(strip_refs(subject))) {
    return borrow_gap::takes;
  }
  return receivers.changes && lends_shared(subject) ? borrow_gap::changes
                                                    : borrow_gap::none;
}

auto checker::lent_loop_gap(type_id subject, type_id wanted) -> borrow_gap {
  const auto *trait = standard_trait("into_iterator");
  const auto referent = session_.types_.strip_refinement(strip_refs(subject));
  // Taking a value from an iterator changes it, also one that is `copy`. A loop
  // over a `&mut` of one takes the values it gives.
  if (is_own_iterator(referent, wanted)) {
    return lends_shared(subject) ? borrow_gap::changes : borrow_gap::none;
  }
  // The type a parameter stands for may be an iterator, which a `&` cannot
  // run, or have an `into_iter` that takes it and nothing that lends it.
  if (only_bounds_say(referent)) {
    return !type_is_copy(referent)  ? borrow_gap::takes
           : lends_shared(subject) ? borrow_gap::changes
                                   : borrow_gap::none;
  }
  // A loop over a borrowed built-in collection copies its elements out.
  if (session_.types_.entry(referent).decl == nullptr) {
    return std::ranges::any_of(impls_for(referent, trait),
                               [this](const impl_match &match) -> bool {
                                 return !match.args.empty() &&
                                        !type_is_copy(match.args.front());
                               })
               ? borrow_gap::takes
               : borrow_gap::none;
  }
  // Any other is looped over as `resolve_loop_route` does it.
  const auto into = try_resolve_into_iterator(referent, nullptr, wanted,
                                              /*from_bound=*/true);
  if (!into.has_value()) {
    return fact_on(referent, trait).has_value() ? borrow_gap::takes
                                                : borrow_gap::none;
  }
  if (const auto lent = lent_loop(referent, nullptr, /*from_bound=*/true)) {
    const auto element = settle(lent->element_type);
    return type_is_copy(element) && (element == settle(wanted) ||
                                     session_.types_.is_unknown(element) ||
                                     session_.types_.is_unknown(wanted))
               ? borrow_gap::none
               : borrow_gap::takes;
  }
  switch (declared_receiver(*into->adapter_decl)) {
  case receiver_mode::consuming:
    return type_is_copy(referent) ? borrow_gap::none : borrow_gap::takes;
  case receiver_mode::exclusive:
    return lends_shared(subject) ? borrow_gap::changes : borrow_gap::none;
  default:
    return borrow_gap::none;
  }
}

auto checker::borrow_gap_help(type_id subject, const ast::type_expr &bound,
                              const resolve_ctx &ctx)
    -> std::optional<std::string> {
  for (const auto *term : bound_terms(bound)) {
    const auto *named = ast::as<const ast::named_type>(term);
    const auto wanted = named != nullptr
                            ? resolve_satisfaction_term(*named, ctx)
                            : std::nullopt;
    if (wanted.has_value() && wanted->trait != nullptr) {
      if (auto help =
              borrow_gap_help(subject, *wanted->trait, wanted->trait_args)) {
        return help;
      }
    }
  }
  return std::nullopt;
}

auto checker::borrow_gap_help(type_id subject, const ast::trait_decl &trait,
                              const std::vector<type_id> &args)
    -> std::optional<std::string> {
  const auto referent = strip_refs(subject);
  const auto gap = borrow_gap_of(subject, trait, args);
  if (gap == borrow_gap::none || !satisfies_trait(referent, trait, args)) {
    return std::nullopt;
  }
  const auto shown = session_.types_.display(subject);
  const auto spelled = display_fact(type_fact{.trait = &trait, .args = args});
  if (gap == borrow_gap::changes) {
    return std::format("`{}` only lends the value for reading, and `{}` can "
                       "change it. Lend it as a `&mut`, or pass the value "
                       "instead of a borrow of it.",
                       shown, spelled);
  }
  auto help = std::format("`{}` only lends the value, and `{}` can take it "
                          "for itself. Pass the value instead of a borrow of "
                          "it, or a copy made for the call.",
                          shown, spelled);
  if (&trait != standard_trait("into_iterator")) {
    return help;
  }
  if (session_.types_.entry(referent).kind == type_kind::type_param_kind) {
    // What is only known as an iterator has no loop over a borrow of it.
    if (const auto fact = fact_on(referent, &trait);
        fact.has_value() && !fact->by_rule) {
      help += std::format(" If only collections that can be looped over "
                          "through a borrow are meant, add `where {}: {}`.",
                          shown, spelled);
    }
  } else if (session_.types_.entry(referent).decl != nullptr &&
             !lent_loop(referent, nullptr, /*from_bound=*/true).has_value()) {
    help += std::format(" {}", iter_method_help(referent));
  }
  return help;
}

auto checker::iter_method_help(type_id collection) -> std::string {
  const auto *method = resolve_method(collection, "iter").method;
  if (method != nullptr &&
      declared_receiver(*method->decl) == receiver_mode::shared &&
      !serves_bounds(*method, collection)) {
    return std::format(
        "`{0}` has a method `iter`, which a loop over a borrow calls, but {1}, "
        "so generic code cannot rely on it.",
        session_.types_.display(collection),
        method->decl->visibility != ast::visibility::pub
            ? std::string("it is not `pub`")
            : std::format("`{}` declares it and not the module of the type",
                          method->owner->module_name));
  }
  return std::format("If a borrowed `{0}` can be looped over too, give `{0}` a "
                     "method `iter(self)` that returns an iterator: a loop over "
                     "a borrow calls it.",
                     session_.types_.display(collection));
}

auto checker::uncopied_element(type_id subject, std::string_view missing)
    -> std::optional<type_id> {
  if (!missing.starts_with("into_iterator")) {
    return std::nullopt;
  }
  for (const auto &match :
       impls_for(subject, standard_trait("into_iterator"))) {
    if (const auto unmet = unmet_impl_bound(match);
        unmet.has_value() && unmet->second == "copy") {
      return unmet->first;
    }
  }
  return std::nullopt;
}

/// The associated types the impl of `trait[args]` for `subject` sets, in
/// `subject`'s own terms; none when `find_impl` finds no such impl. Read off
/// the impl's declaration rather than what checking an impl records, so the
/// answer does not depend on whether that impl was checked yet.
auto checker::impl_assoc_types(type_id subject, const ast::trait_decl &trait,
                               const std::vector<type_id> &args)
    -> std::optional<std::vector<std::pair<std::string, type_id>>> {
  const auto match = find_impl(subject, &trait, args);
  if (!match.has_value()) {
    return std::nullopt;
  }
  auto found = std::vector<std::pair<std::string, type_id>>{};
  const auto &impl = *match->impl;
  if (impl.ref.decl == nullptr) {
    return found;
  }
  auto params = type_scope{};
  for (const auto &param : impl.ref.decl->type_params) {
    if (!param.name.empty()) {
      params.emplace(param.name, param_id(param));
    }
  }
  const auto ctx = resolve_ctx{.module = impl.module,
                               .param_bindings = &params,
                               .use_type_param_stack = false,
                               .quiet = true};
  const auto scope = declaring_scope(*this, impl.module, impl.ref.file_id);
  const auto saved_self = std::exchange(function_.self_type_, subject);
  for (const auto &item : impl.ref.decl->items) {
    const auto *def = ast::as<const ast::associated_type_def_node>(item.get());
    if (def != nullptr && !def->has_error && def->value.type != nullptr) {
      found.emplace_back(def->value.name,
                         substitute_solved(resolve_type(*def->value.type, ctx),
                                           match->bindings));
    }
  }
  function_.self_type_ = saved_self;
  return found;
}

/// What `subject`'s associated type `assoc` of `trait[args]` is
/// (`type_table::project`): the bound's default or a projection for a type
/// parameter, what the impl sets for any other type, and a new leaf for a
/// type that is not known yet, solved once it is.
auto checker::project(type_id subject, const ast::trait_decl &trait,
                      const std::vector<type_id> &args, std::string_view assoc)
    -> type_id {
  const auto lent = settle(subject);
  const auto stripped = strip_refs(lent);
  const auto kind = session_.types_.entry(stripped).kind;
  // A loop over a borrow does not use the iterator of a loop over the value, so
  // `(&C).iter` is not `C.iter`. Any other trait of a borrow is its value's.
  if (lent != stripped && mentions_template_param(stripped) &&
      &trait == standard_trait("into_iterator")) {
    const auto projected = session_.types_.projection(lent, trait, args, assoc);
    note_assoc_bound(projected);
    return projected;
  }
  const auto by_default = [&] -> type_id {
    return bound_assoc_type(type_fact{.trait = &trait, .args = args}, stripped,
                            assoc);
  };
  if (kind == type_kind::type_var_kind) {
    auto key = std::format("{}/{}/{}", stripped,
                           static_cast<const void *>(&trait), assoc);
    for (const auto arg : args) {
      key += std::format(",{}", arg);
    }
    if (const auto found = open_projections_.find(key);
        found != open_projections_.end()) {
      return found->second;
    }
    const auto leaf = leaf_ctxt_.fresh_type(
        std::format("the `{}` of `{}`", assoc, trait.name),
        source_location{.file_id = file_.file_id_,
                        .span = source_span::dummy()});
    open_projections_.emplace(std::move(key), leaf);
    defer_method_call(assoc, stripped, std::vector<type_id>{leaf},
                      [this, &trait, args, assoc = std::string(assoc),
                       leaf](type_id settled) -> void {
                        solve_leaves(project(settled, trait, args, assoc),
                                     leaf);
                      });
    return leaf;
  }
  if (session_.types_.is_unknown(stripped) || stripped == k_error_type) {
    return stripped;
  }
  if (decided_by_bound(stripped, &trait)) {
    if (const auto fixed = by_default(); fixed != k_unknown_type) {
      return fixed;
    }
  }
  const auto of_bound = [&] -> type_id {
    const auto projected =
        session_.types_.projection(stripped, trait, args, assoc);
    note_assoc_bound(projected);
    return projected;
  };
  if (only_bounds_say(stripped)) {
    return of_bound();
  }
  if (const auto set = impl_assoc_types(stripped, trait, args)) {
    for (const auto &[name, type] : *set) {
      if (name == assoc) {
        return type;
      }
    }
  }
  // No impl is known, but a bound says there is one.
  return decided_by_bound(stripped, &trait) ? of_bound() : by_default();
}

/// The first associated type of `trait` with a default that the impl for
/// `subject` binds to another type.
auto checker::bound_assoc_override(type_id subject,
                                   const ast::trait_decl &trait,
                                   const std::vector<type_id> &args)
    -> std::optional<assoc_override> {
  const auto stripped = strip_refs(subject);
  // A number's operators are builtin and give the number itself.
  if (is_rigid_param(stripped) || mentions_abstract_type(stripped) ||
      session_.types_.is_numeric(stripped) ||
      session_.types_.is_boolean(stripped)) {
    return std::nullopt;
  }
  const auto has_default = std::ranges::any_of(
      trait.items, [](const ast::ptr<ast::node> &item) -> bool {
        return item != nullptr &&
               item->kind == ast::node_kind::associated_type_decl_node &&
               ast::cast<const ast::associated_type_decl_node>(*item)
                       .value.default_type != nullptr;
      });
  if (!has_default) {
    return std::nullopt;
  }
  const auto set = impl_assoc_types(stripped, trait, args);
  if (!set.has_value()) {
    return std::nullopt;
  }
  for (const auto &[name, actual] : *set) {
    const auto fixed = bound_assoc_type(
        type_fact{.trait = &trait, .args = args}, stripped, name);
    if (!session_.types_.is_unknown(fixed) && !mentions_abstract_type(actual) &&
        !mentions_abstract_type(fixed) && actual != fixed) {
      return assoc_override{.name = name, .actual = actual, .fixed = fixed};
    }
  }
  return std::nullopt;
}

/// The help for a type that implements `trait` but does not meet a bound
/// on it because its impl sets an associated type the bound fixes.
auto checker::assoc_override_help(type_id subject,
                                  const ast::trait_decl &trait,
                                  const std::vector<type_id> &args)
    -> std::optional<std::string> {
  const auto found = bound_assoc_override(subject, trait, args);
  if (!found.has_value()) {
    return std::nullopt;
  }
  const auto shown = session_.types_.display(strip_refs(subject));
  return std::format(
      "`{}` implements `{}`, but its `{}` is `{}`. A bound on `{}` fixes "
      "`{}` to `{}`, so code written against the bound expects a `{}`. Call "
      "the operation on `{}` directly, or write the function for `{}` with "
      "an annotated parameter.",
      shown, trait.name, found->name, session_.types_.display(found->actual),
      trait.name, found->name, session_.types_.display(found->fixed),
      session_.types_.display(found->fixed), shown, shown);
}

/// `assoc_override_help` for the first term of `bound` it applies to.
auto checker::bound_assoc_override_help(type_id subject,
                                        const ast::type_expr &bound,
                                        const resolve_ctx &ctx)
    -> std::optional<std::string> {
  for (const auto *term : bound_terms(bound)) {
    if (term->kind != ast::node_kind::named_type) {
      continue;
    }
    const auto resolved =
        resolve_satisfaction_term(ast::cast<const ast::named_type>(*term), ctx);
    if (resolved.has_value() && resolved->trait != nullptr) {
      if (auto help =
              assoc_override_help(subject, *resolved->trait,
                                  resolved->trait_args)) {
        return help;
      }
    }
  }
  return std::nullopt;
}

/// Whether `subject` satisfies the concept `concept_decl`: a category by
/// membership, any other concept by each of its trait constraints.
auto checker::satisfies_concept(type_id subject,
                                const ast::concept_decl &concept_decl) -> bool {
  if (is_copy_concept(concept_decl)) {
    return type_is_copy(subject);
  }
  const auto stripped = strip_refs(subject);
  if ((session_.types_.is_unknown(stripped) && !is_rigid_param(stripped)) ||
      stripped == k_error_type) {
    return true;
  }
  if (const auto members = concept_category(concept_decl)) {
    // A category names builtin scalars, never a reference to one: `&int32`
    // is not `numeric`. A parameter bounded by a category is assumed to copy
    // and to carry no borrow (ch. 14), so admitting a reference would let a
    // `&mut` be duplicated or a borrow escape unseen.
    if (stripped != subject) {
      return false;
    }
    if (is_rigid_param(stripped)) {
      const auto domain = domain_of(stripped);
      return domain.has_value() && std::ranges::includes(*members, *domain);
    }
    return std::ranges::binary_search(*members, stripped);
  }
  return !in_concept(concept_decl, subject, {},
                     [&](const ast::concept_constraint &constraint,
                         const ast::type_expr &bound,
                         const resolve_ctx &ctx) -> std::optional<type_id> {
                       const auto constrained =
                           resolve_type(*constraint.subject, ctx);
                       return bound_holds(constrained, bound, ctx).empty()
                                  ? std::nullopt
                                  : std::optional{constrained};
                     })
              .has_value();
}

/// Resolves one bound term to what it names: the built-in `copy`, a trait
/// (with its arguments resolved in `ctx`), or a concept. `nullopt` when it
/// names none of these.
auto checker::resolve_satisfaction_term(const ast::named_type &named,
                                        const resolve_ctx &ctx)
    -> std::optional<satisfaction_term> {
  if (named.path.empty()) {
    return std::nullopt;
  }
  if (names_copy(named)) {
    return satisfaction_term{.is_copy = true, .trait_args = {}};
  }
  if (const auto trait = find_trait_decl(named.path)) {
    return satisfaction_term{.trait = trait->ref.decl,
                             .trait_args = resolve_trait_args(
                                 *trait->ref.decl, named, ctx)};
  }
  if (const auto concept_ref = find_concept_decl(named.path);
      concept_ref.has_value() && concept_ref->decl != nullptr) {
    return satisfaction_term{.trait_args = {},
                             .concept_decl = concept_ref->decl};
  }
  return std::nullopt;
}

/// The one satisfaction query. A bound at a call, a bound an impl's own
/// parameters carry, and `implements[T, C]()` all ask it, so a trait and a
/// concept are answered the same way everywhere.
auto checker::satisfies(type_id subject, const satisfaction_term &term)
    -> bool {
  if (term.is_copy) {
    return type_is_copy(subject);
  }
  if (term.trait != nullptr) {
    return satisfies_trait(subject, *term.trait, term.trait_args);
  }
  if (term.concept_decl != nullptr) {
    return satisfies_concept(subject, *term.concept_decl);
  }
  return true;
}

/// A satisfaction term spelled for a diagnostic.
auto checker::describe_satisfaction_term(const satisfaction_term &term)
    -> std::string {
  if (term.trait != nullptr) {
    return display_fact(
        type_fact{.trait = term.trait, .args = term.trait_args});
  }
  if (term.concept_decl != nullptr) {
    return term.concept_decl->name;
  }
  return "copy";
}

/// The terms of `bound` (written in `ctx` and the current module) that
/// `subject` does not satisfy, spelled for a diagnostic. Empty when every
/// term holds, or names nothing this compiler can check.
auto checker::bound_holds(type_id subject, const ast::type_expr &bound,
                          const resolve_ctx &ctx) -> std::vector<std::string> {
  auto missing = std::vector<std::string>{};
  for (const auto *term : bound_terms(bound)) {
    if (term->kind != ast::node_kind::named_type) {
      continue;
    }
    const auto resolved =
        resolve_satisfaction_term(ast::cast<const ast::named_type>(*term), ctx);
    if (resolved.has_value() && !satisfies(subject, *resolved)) {
      missing.push_back(describe_satisfaction_term(*resolved));
    }
  }
  return missing;
}

/// Checks every bound `decl` declares against the types a call solved its
/// parameters to (phase 9, rule 3), and reports the first that does not
/// hold — at the call, which is the line that chose the type. False when
/// one failed: no instance of a function whose bounds do not hold is made.
///
/// `fixed` carries the parameters a method inherits from its generic block
/// (`K` in `extend[K] pair[K]`), solved from the receiver or the target: a
/// method's own `where K: ord` is about them, and so is a bound the block
/// writes on them (`block`'s parameters, as in `extend[K: ord] pair[K]`, and
/// an impl block's `where` clause). All are checked here like any other
/// bound. `block_only` checks the block's
/// bounds alone, for a call whose own solution is still open. `bound` is the
/// callee of a call through a bound, which has no block.
auto checker::where_subject_spelling(
    const ast::type_expr &subject, const ast::func_decl &decl,
    const std::vector<ast::type_param> *block_params,
    const module_members *home, const ast::trait_decl *trait) -> std::string {
  if (const auto *named = ast::as<const ast::named_type>(&subject);
      named != nullptr && named->type_args.empty()) {
    return join_strings(named->path, ".");
  }
  const auto params = generic_param_bindings(decl, block_params);
  // `&self` is spelled as written, whatever type the call is on.
  const auto self = session_.types_.type_param("self");
  auto trait_params = std::vector<type_id>{};
  if (trait != nullptr) {
    std::ranges::transform(
        trait->type_params, std::back_inserter(trait_params),
        [this](const ast::type_param &param) { return param_id(param); });
  }
  const auto saved_self = std::exchange(function_.self_type_, self);
  auto saved_assoc = std::exchange(
      function_.self_assoc_types_,
      trait != nullptr ? assoc_types_for(self, *trait, trait_params)
                       : decltype(function_.self_assoc_types_){});
  auto spelled = session_.types_.display(
      resolve_type(subject, resolve_ctx{.module = home,
                                        .param_bindings = &params,
                                        .use_type_param_stack = false,
                                        .quiet = true}));
  function_.self_type_ = saved_self;
  function_.self_assoc_types_ = std::move(saved_assoc);
  return spelled;
}

auto checker::self_of_call(const ast::func_decl &decl, const type_scope *fixed,
                           const method_entry *block, const call_callee *bound)
    -> method_self {
  if (bound != nullptr) {
    return method_self{.type = bound->self_type,
                       .trait = bound->trait,
                       .trait_args = bound->trait_args,
                       .is_default = true};
  }
  const auto found = method_selves_.find(&decl);
  if (found == method_selves_.end()) {
    return {};
  }
  auto self = found->second;
  if (block == nullptr || block->block_type_params == nullptr ||
      fixed == nullptr) {
    return self;
  }
  auto answers = param_subst{};
  for (const auto &param : *block->block_type_params) {
    if (const auto it = fixed->find(param.name); it != fixed->end()) {
      answers.emplace(param_id(param), it->second);
    }
  }
  self.type = substitute_solved(self.type, answers);
  for (auto &arg : self.trait_args) {
    arg = substitute_solved(arg, answers);
  }
  return self;
}

auto checker::default_serves_self(const ast::func_decl &decl) -> bool {
  const auto self = method_selves_.at(&decl); // copy: resolving can add methods
  if (mentions_template_param(self.type)) {
    return true;
  }
  const auto params = default_trait_params(self);
  const auto ctx = resolve_ctx{.module = file_.module_,
                               .param_bindings = &params,
                               .use_type_param_stack = false,
                               .quiet = true};
  const auto saved_self = function_.self_type_;
  const auto saved_assoc = function_.self_assoc_types_;
  read_self_of(decl);
  const auto holds = std::ranges::all_of(
      decl.where_constraints,
      [&](const ast::where_constraint &constraint) -> bool {
        if (constraint.subject == nullptr ||
            constraint.bound_or_type == nullptr) {
          return true;
        }
        const auto subject = resolve_type(*constraint.subject, ctx);
        // A bound on the method's own parameters is for each call to meet.
        return session_.types_.is_unknown(strip_refs(subject)) ||
               mentions_template_param(subject) ||
               bound_holds(subject, *constraint.bound_or_type, ctx).empty();
      });
  function_.self_type_ = saved_self;
  function_.self_assoc_types_ = saved_assoc;
  return holds;
}

auto checker::check_call_bounds(const ast::call_expr &call,
                                const ast::func_decl &decl,
                                const module_members *owner,
                                file_id_type decl_file,
                                const generic_solution &solution,
                                const type_scope *fixed,
                                const method_entry *block,
                                bool block_only, const call_callee *bound)
    -> bool {
  auto bindings = solution.const_slots;
  bindings.insert(solution.type_slots.begin(), solution.type_slots.end());
  if (fixed != nullptr) {
    bindings.insert(fixed->begin(), fixed->end());
  }
  const auto self = self_of_call(decl, fixed, block, bound);
  bindings.merge(default_trait_params(self));
  const auto ctx = resolve_ctx{.module = owner,
                               .param_bindings = &bindings,
                               .use_type_param_stack = false,
                               .quiet = true};
  struct failure {
    std::string param;
    type_id subject = k_unknown_type;
    std::vector<std::string> missing;
    source_span bound_span;
    bool on_block = false;
    std::optional<std::string> assoc_help;
    std::optional<std::string> borrow_help;
  };
  auto failed = std::optional<failure>{};
  // The block's bounds and `where` clause are written where the block was
  // written, which for a trait's default body is the impl, not the trait.
  const auto *block_module =
      block != nullptr && block->block_module != nullptr ? block->block_module
                                                         : owner;
  const auto block_file = block != nullptr && block->block_module != nullptr
                              ? block->block_file
                              : decl_file;
  const auto block_ctx = resolve_ctx{.module = block_module,
                                     .param_bindings = &bindings,
                                     .use_type_param_stack = false,
                                     .quiet = true};
  const auto check_param = [&](const std::string &param_name, type_id subject,
                               const ast::type_expr &bound,
                               const resolve_ctx &in, bool on_block) -> void {
    if (failed.has_value()) {
      return;
    }
    auto missing = bound_holds(subject, bound, in);
    if (!missing.empty()) {
      failed = failure{.param = param_name,
                       .subject = subject,
                       .missing = std::move(missing),
                       .bound_span = bound.span,
                       .on_block = on_block,
                       .assoc_help =
                           bound_assoc_override_help(subject, bound, in),
                       .borrow_help = borrow_gap_help(subject, bound, in)};
    }
  };
  const auto check = [&](const ast::type_expr &written,
                         const module_members *home, type_id subject,
                         const ast::type_expr &bound, const resolve_ctx &in,
                         bool on_block) -> void {
    const auto had = failed.has_value();
    check_param({}, subject, bound, in, on_block);
    if (!had && failed.has_value()) {
      failed->param = where_subject_spelling(
          written, decl, block != nullptr ? block->block_type_params : nullptr,
          home, self.trait);
    }
  };
  // The block's bounds first: they are what the receiver's type has to meet
  // before the method is there to call at all.
  if (block != nullptr && fixed != nullptr) {
    in_scope_of(block_module, block_file, [&] -> void {
      if (block->block_type_params != nullptr) {
        for (const auto &param : *block->block_type_params) {
          if (param.bound_or_type == nullptr ||
              (param.is_value_param &&
               !names_trait_or_concept(*param.bound_or_type))) {
            continue;
          }
          const auto solved_to = fixed->find(param.name);
          if (solved_to != fixed->end() &&
              !session_.types_.is_unknown(solved_to->second)) {
            check_param(param.name, solved_to->second, *param.bound_or_type,
                        block_ctx, /*on_block=*/true);
          }
        }
      }
      if (block->block_where != nullptr) {
        for (const auto &constraint : *block->block_where) {
          if (constraint.subject == nullptr ||
              constraint.bound_or_type == nullptr) {
            continue;
          }
          const auto subject = resolve_type(*constraint.subject, block_ctx);
          if (session_.types_.is_unknown(subject)) {
            continue;
          }
          check(*constraint.subject, block_module, subject,
                *constraint.bound_or_type, block_ctx, /*on_block=*/true);
        }
      }
    });
  }
  in_scope_of(owner, decl_file, [&] -> void {
    if (block_only) {
      return;
    }
    // `self` is the callee's here, and never the caller's.
    const auto saved_self = std::exchange(function_.self_type_, self.type);
    auto saved_assoc = std::exchange(
        function_.self_assoc_types_,
        self.trait != nullptr
            ? assoc_types_for(self.type, *self.trait, self.trait_args)
            : decltype(function_.self_assoc_types_){});
    for (const auto &param : decl.type_params) {
      if (param.bound_or_type == nullptr ||
          (param.is_value_param &&
           !names_trait_or_concept(*param.bound_or_type))) {
        continue;
      }
      const auto solved_to = solution.type_slots.find(param.name);
      if (solved_to != solution.type_slots.end()) {
        check_param(param.name, solved_to->second, *param.bound_or_type, ctx,
                    /*on_block=*/false);
      }
    }
    for (const auto &constraint : decl.where_constraints) {
      if (constraint.subject == nullptr ||
          constraint.bound_or_type == nullptr) {
        continue;
      }
      const auto subject = resolve_type(*constraint.subject, ctx);
      check(*constraint.subject, owner, subject, *constraint.bound_or_type,
            ctx, /*on_block=*/false);
    }
    function_.self_type_ = saved_self;
    function_.self_assoc_types_ = std::move(saved_assoc);
  });
  const auto item = solution.type_slots.find("T");
  if (!failed.has_value() && item != solution.type_slots.end() &&
      (call.form == ast::call_form::in_range ||
       call.form == ast::call_form::in_closed_range) &&
      !is_range_end(item->second)) {
    report_membership_unmet(call, item->second, item->second);
    return false;
  }
  if (!failed.has_value()) {
    return true;
  }
  if (call.form != ast::call_form::call) {
    report_membership_unmet(call, failed->subject,
                            item != solution.type_slots.end() ? item->second
                                                              : k_unknown_type);
    return false;
  }
  const auto subject_name = session_.types_.display(failed->subject);
  auto listed = std::string{};
  auto joined = std::string{};
  for (const auto &name : failed->missing) {
    listed += std::format("{}`{}`", listed.empty() ? "" : " and ", name);
    joined += (joined.empty() ? "" : " + ") + name;
  }
  // The caller's own parameter often shares the callee's spelling (`T` for
  // `T`), so it is named as *this function's* `T` to keep the two apart.
  const auto rigid_subject = is_rigid_param(strip_refs(failed->subject)) &&
                             !promise_help(failed->subject, "").has_value();
  auto diag = diagnostic(
      diagnostic_level::error,
      rigid_subject
          ? std::format("`{}` needs `{}: {}`, and nothing says this "
                        "function's `{}` is one",
                        decl.name, failed->param, joined, subject_name)
          : std::format("`{}` needs `{}: {}`, and `{}` does not satisfy it",
                        decl.name, failed->param, joined, subject_name),
      file_.file_id_);
  diag.with_label(call.span,
                  rigid_subject
                      ? std::format("`{}`'s `{}` is this function's `{}` here",
                                    decl.name, failed->param, subject_name)
                  : subject_name == failed->param
                      ? std::format("this call needs `{}`", joined)
                      : std::format("`{}` is `{}` in this call", failed->param,
                                    subject_name));
  // When the reader never wrote `int32` as a type argument, say where it
  // came from: the annotation the call's result was checked against.
  if (const auto solved = session_.expected_solved_params_.find(&call);
      solved != session_.expected_solved_params_.end()) {
    const auto prefix = std::format("`{}` was solved to", failed->param);
    for (const auto &note : solved->second) {
      if (note.starts_with(prefix)) {
        diag.with_note(note);
      }
    }
  }
  diag.children.push_back(
      diagnostic(diagnostic_level::note,
                 failed->on_block
                     ? std::format("`{}` comes from a block that puts this "
                                   "bound on its `{}`",
                                   decl.name, failed->param)
                     : std::format("`{}`'s bound on `{}` is declared here",
                                   decl.name, failed->param),
                 decl_file)
          .with_label(failed->bound_span, "the bound"));
  if (failed->assoc_help.has_value()) {
    diag.with_help(*failed->assoc_help);
  } else if (failed->borrow_help.has_value()) {
    diag.with_help(*failed->borrow_help);
  } else if (const auto help =
                 failed->missing.front() == "copy"
                     ? std::nullopt
                     : promise_help(failed->subject, failed->missing.front())) {
    diag.with_help(*help);
  } else if (rigid_subject) {
    diag.with_help(std::format(
        "`{}` is a type parameter here, so {} only has the bounds written "
        "on it. Add the same bound — `where {}: {}` — and pass the "
        "requirement on to this function's own callers.",
        session_.types_.display(strip_refs(failed->subject)),
        strip_refs(failed->subject) == failed->subject
            ? std::string("it")
            : std::format("`{}`", subject_name),
        subject_name, failed->missing.front()));
  } else if (std::ranges::contains(failed->missing, std::string("copy"))) {
    diag.with_help(std::format(
        "Only the builtin scalars, `str`, `&T`, raw pointers, and the "
        "read-only views `slice[T]` and `cell[T]` are `copy`, with the "
        "sums and ranges made of them, and no `impl` "
        "can make `{}` one. Lend it instead (`&x` makes `{}` a `&{}`), or "
        "take the `copy` bound off `{}` so its values move.",
        subject_name, failed->param, subject_name, failed->param));
  } else if (needs_explicit_deref(failed->subject)) {
    // A lambda argument is the usual source: `x => x` handed a `&int32`
    // returns it unchanged.
    const auto has_lambda =
        std::ranges::any_of(call.args, [](const ast::call_arg &arg) -> bool {
          return arg.value != nullptr &&
                 arg.value->kind == ast::node_kind::lambda_expr;
        });
    diag.with_help(std::format(
        "`{}` is the address of a number, not the number, so it has none "
        "of the number's traits. Pass the number itself by dereferencing "
        "the reference with `*`{}.",
        subject_name,
        has_lambda ? " — in a lambda that returns its parameter, write "
                     "`x => *x` rather than `x => x`"
                   : ""));
  } else if (const auto structural = structural_missing_element(
                 failed->subject, failed->missing.front())) {
    // `(int64, fn() -> int64)` for `T: eq`: the tuple's `eq` comes from
    // `std.traits`, and what keeps it from applying is an element.
    diag.with_help(*structural);
  } else if (const auto kept = uncopied_element(failed->subject,
                                                failed->missing.front())) {
    const auto element = session_.types_.display(*kept);
    diag.with_help(std::format(
        "A loop over a `{0}` copies each element out, and a `{1}` is not "
        "`copy`. Pass the collection that owns the elements, or write a "
        "function that takes a `{0}`: a loop there names each element in "
        "place.",
        subject_name, element));
  } else if (const auto short_of = blanket_shortfall(
                 failed->subject,
                 [&](const ast::trait_decl &trait) -> bool {
                   return std::ranges::contains(failed->missing, trait.name);
                 })) {
    diag.with_help(*short_of);
  } else {
    // An impl is never for a reference: a borrow has what its type has.
    const auto implementer = strip_refs(failed->subject);
    const auto shown = session_.types_.display(implementer);
    auto help = std::format("Pass a type that implements {}, or implement it "
                            "for `{}` — `impl {} for {}:`.",
                            listed, shown, failed->missing.front(), shown);
    if (implementer != failed->subject &&
        failed->missing.front().starts_with("into_iterator[")) {
      help += std::format(" {}", iter_method_help(implementer));
    }
    diag.with_help(help);
  }
  emit_diag(diag);
  mark_error();
  return false;
}

auto checker::name_generic_call(const ast::call_expr &call,
                                const call_callee &callee,
                                const generic_solution &solved_call)
    -> std::optional<type_id> {
  const auto &decl = *callee.decl;
  const auto *owner = callee.owner;
  const auto decl_file = callee.decl_file;
  const auto *ufcs_receiver = callee.receiver_expr;
  const auto *solution = &solved_call;
  // A solution written in this body's own type parameters is not a type an
  // instance can be compiled at — the body is itself generic (a method of
  // `extend[T] list[T]` calling `alloc[T]`), and its instances make this
  // call again with `T` concrete. It is checked like a template's call. A
  // solution whose bounds failed is reported already and compiles nothing.
  if (solution_mentions_template_param(*solution) || !solution->bounds_hold) {
    auto [param_types, result] =
        solved_signature(decl, owner, decl_file, *solution);
    if (call.callee != nullptr) {
      record_expr_type(*call.callee,
                       session_.types_.fn_of(param_types, result));
    }
    if (solution->bounds_hold) {
      defer_call(call, callee, *solution);
      // The finder recorded the template; inside a template its arguments
      // are the solution, in this body's own parameters.
      if (const auto found = session_.resolved_callees_.find(&call);
          function_.current_template_ != nullptr &&
          found != session_.resolved_callees_.end() &&
          found->second.decl == &decl) {
        record_template_call_args(call, callee, param_subst{}, *solution);
      }
      // Compile-time code runs this template body, not its instances, and
      // reads these parameters through what its own call bound them to.
      if (session_.comptime_only_functions_.contains(&decl)) {
        session_.comptime_call_type_slots_[&call] = solution->type_slots;
      }
    }
    if (result == k_unknown_type) {
      note_unsaid_call(call);
      return std::nullopt;
    }
    return record_expr_type(call, result);
  }
  if (solution_is_open(*solution)) {
    auto [param_types, result] =
        solved_signature(decl, owner, decl_file, *solution);
    if (result == k_unknown_type) {
      result = leaf_ctxt_.fresh_type(
          std::format("the result of this call to `{}`", decl.name),
          source_location{.file_id = file_.file_id_, .span = call.span});
      note_unsaid_call(call);
    }
    if (call.callee != nullptr) {
      record_expr_type(*call.callee,
                       session_.types_.fn_of(param_types, result));
    }
    // In the body of an implicit generic, a leaf that stays open is one of
    // its implicit parameters, so the template's call is at the leaves
    // (the emitter reads each through what it settled to). A leaf that
    // settles names an instance, which replaces this record.
    if (const auto found = session_.resolved_callees_.find(&call);
        held_.probing != nullptr && found != session_.resolved_callees_.end() &&
        found->second.decl == &decl && found->second.template_args.empty()) {
      if (auto args = template_call_args(callee, param_subst{}, *solution,
                                         /*allow_leaves=*/true)) {
        found->second.template_args = std::move(*args);
        probe_template_calls_.emplace_back(&call, held_.probing);
      }
    }
    if (held_.probing != nullptr) {
      note_probe_callee_bounds(decl, *solution, call.span);
    }
    const auto deferred_before = pending_method_calls_.size();
    // The bounds held vacuously against a leaf; they are checked again
    // against what it settles to.
    when_solution_settles(
        decl, *solution,
        [this, &call, callee, &decl, owner, decl_file, ufcs_receiver,
         result](const generic_solution &settled) -> void {
          if (name_call_in_template(call, callee, settled, result)) {
            return;
          }
          auto concrete = settled;
          concrete.bounds_hold =
              check_call_bounds(call, decl, owner, decl_file, concrete);
          if (!concrete.bounds_hold) {
            return;
          }
          if (const auto answer = instantiate_solved_call(
                  call, decl, owner, decl_file, concrete, ufcs_receiver)) {
            (void)leaf_engine_.unify(result, *answer, infer::k_no_cause);
          }
        });
    // Naming the instance says nothing about what the leaves are; the
    // bounds it waits to check are noted above.
    if (held_.probing != nullptr &&
        pending_method_calls_.size() > deferred_before) {
      pending_method_calls_.back().accounted = true;
    }
    return record_expr_type(call, result);
  }
  return instantiate_solved_call(call, decl, owner, decl_file, *solution,
                                 ufcs_receiver);
}

/// Whether any type `solution` solved to is still an open leaf.
auto checker::solution_is_open(const generic_solution &solution) -> bool {
  return std::ranges::any_of(
      solution.type_slots,
      [&](const auto &slot) -> bool { return mentions_type_var(slot.second); });
}

/// Runs `name_instance` with `solution` once every type it solved to is
/// concrete: now, if it already is.
///
/// Solving a call never defaults its arguments' leaves. The call's type is
/// known in terms of them; only the instance it names needs them settled,
/// so naming is the decision that waits, retried by the leaf queue as the
/// leaves are solved. A leaf nothing pins gets the queue's last resort, as
/// `demand` would have given it, but only after every later statement has
/// had its say: `let r = pick(5)` then `let c: int64 = r` names
/// `pick$int64`.
auto checker::when_solution_settles(
    const ast::func_decl &decl, const generic_solution &solution,
    std::function<void(const generic_solution &)> name_instance) -> void {
  if (!solution_is_open(solution)) {
    name_instance(solution);
    return;
  }
  auto open = std::vector<type_id>{};
  for (const auto &[name, type] : solution.type_slots) {
    if (mentions_type_var(type)) {
      open.push_back(type);
    }
  }
  defer_method_call(
      decl.name, session_.types_.tuple_of(std::move(open)),
      std::vector<type_id>{},
      [this, &decl, solution,
       name_instance = std::move(name_instance)](type_id) -> void {
        const auto in_template = function_.current_template_ != nullptr &&
                                 held_.probing == nullptr;
        if (const auto settled =
                map_solution(decl, solution, [&](type_id type) -> type_id {
                  return leaf_ctxt_.zonk(type);
                }, in_template)) {
          name_instance(*settled);
        }
      });
}

auto checker::name_call_in_template(const ast::call_expr &call,
                                    const call_callee &callee,
                                    const generic_solution &solution,
                                    type_id result) -> bool {
  if (function_.current_template_ == nullptr ||
      !solution_mentions_template_param(solution)) {
    return false;
  }
  auto [param_types, returned] = solved_signature(
      *callee.decl, callee.owner, callee.decl_file, solution);
  if (returned != k_unknown_type) {
    (void)leaf_engine_.unify(result, returned, infer::k_no_cause);
  }
  defer_call(call, callee, solution);
  if (const auto found = session_.resolved_callees_.find(&call);
      found != session_.resolved_callees_.end() &&
      found->second.decl == callee.decl) {
    record_template_call_args(call, callee, param_subst{}, solution);
  }
  return true;
}

/// `solution` with every answer substituted, re-bound in declaration order
/// so its suffix names the instance; `nullopt` if an answer is still not
/// concrete.
auto checker::substitute_solution(const ast::func_decl &decl,
                                  const generic_solution &solution,
                                  instance_subst &subst)
    -> std::optional<generic_solution> {
  return map_solution(decl, solution, [&](type_id type) -> type_id {
    return substitute_type(type, subst);
  });
}

/// `solution` with its open leaves replaced by what they settled to;
/// `nullopt` if one is still not concrete.
auto checker::settled_solution(const ast::func_decl &decl,
                               const generic_solution &solution)
    -> std::optional<generic_solution> {
  return map_solution(decl, solution, [&](type_id type) -> type_id {
    return leaf_ctxt_.zonk(type);
  });
}

/// `solution` with `map` applied to every answer, re-bound in declaration
/// order so its suffix names the instance; `nullopt` if an answer is still
/// not concrete.
auto checker::map_solution(const ast::func_decl &decl,
                           const generic_solution &solution,
                           const std::function<type_id(type_id)> &map,
                           bool allow_params)
    -> std::optional<generic_solution> {
  auto out = generic_solution{};
  for (const auto &param : decl.type_params) {
    if (param.name.empty()) {
      continue;
    }
    if (const auto found = solution.const_slots.find(param.name);
        found != solution.const_slots.end()) {
      const auto value = map(found->second);
      const auto entry = session_.types_.entry(value);
      if (entry.kind != type_kind::const_value_kind) {
        return std::nullopt;
      }
      bind_generic_constant(out, param, entry.result, entry.value.constant);
      continue;
    }
    if (const auto found = solution.type_slots.find(param.name);
        found != solution.type_slots.end()) {
      const auto type = map(found->second);
      if (allow_params ? mentions_type_var(type)
                       : mentions_type_param(type) ||
                             mentions_abstract_type(type)) {
        return std::nullopt;
      }
      bind_generic_type(out, param, type);
      continue;
    }
    return std::nullopt;
  }
  return out;
}

/// The instance a solved, concrete call names, and the call's type read
/// through it.
auto checker::instantiate_solved_call(const ast::call_expr &call,
                                      const ast::func_decl &decl,
                                      const module_members *owner,
                                      file_id_type decl_file,
                                      const generic_solution &solved_call,
                                      const ast::expr *ufcs_receiver)
    -> std::optional<type_id> {
  const auto *solution = &solved_call;
  const auto *instance = find_or_check_generic_instance(
      call, decl, owner, decl_file, *solution, decl.name + solution->suffix,
      /*fixed_type_params=*/nullptr);
  if (instance == nullptr) {
    return std::nullopt;
  }
  if (session_.comptime_only_functions_.contains(&decl)) {
    session_.comptime_call_type_slots_[&call] = solution->type_slots;
  }

  // The instance's signature, resolved under the same substitution its body
  // was checked with — this is what makes the *caller* see concrete types
  // (`array[int32, 3]`, not `array[int32, n]`) for the callee it names and
  // the value the call produces.
  auto bindings = solution->const_slots;
  bindings.insert(solution->type_slots.begin(), solution->type_slots.end());
  const auto ctx = resolve_ctx{.module = owner,
                               .param_bindings = &bindings,
                               .use_type_param_stack = false,
                               .quiet = true,
                               .existential_allowed = true,
                               .returned_by = &decl};
  // Under the *declaring* file, not the caller's: these type expressions
  // were written in `decl`'s file and name what that file has in scope. A
  // return type naming a struct the callee's module imported
  // (`def wrap[T](v: T) -> holder[T]` over a `use other.holder`) resolves
  // to nothing when read through the caller's imports, and the call then
  // reaches lowering with no concrete type at all — the callee's own
  // signature is not the caller's to interpret.
  const auto saved_signature_file = file_.file_id_;
  file_.file_id_ = decl_file;
  const auto declared = [&](const ast::type_expr &type) -> type_id {
    return in_declaring_context(
        decl, [&] -> type_id { return resolve_type(type, ctx); });
  };
  auto param_types = std::vector<type_id>{};
  for (const auto &param : decl.params) {
    param_types.push_back(param.type_annotation != nullptr
                              ? declared(*param.type_annotation)
                              : k_unknown_type);
  }
  // An omitted return type is inferred from `instance`'s own body
  // (`check_function_impl`'s `function_.inferring_return_`), but that body is
  // usually still sitting in `pending_instances_` at this point — this
  // call is what requested the instance, not what checks it. Read
  // `inferred_returns_` for the rare case it was already checked (a
  // repeat call to the same instantiation, after the queue drained
  // between the two calls); otherwise mint a leaf and let
  // `finish_open_results` pin it once `flush_pending_instances` has run,
  // the same way `instantiate_open_param_call` resolves an implicit
  // generic's open-parameter call result.
  auto result_pending = false;
  type_id result = k_unknown_type;
  if (decl.return_type != nullptr) {
    result = declared(*decl.return_type);
    // An `async def` gives its caller a task (`signature_return_type`).
    if (decl.modifiers.is_async) {
      result = task_of_declared_result(result);
    }
  } else if (const auto found = inferred_returns_.find(instance);
             found != inferred_returns_.end()) {
    result = found->second;
  } else if (const auto known =
                 result_under(decl, owner, /*block_params=*/nullptr,
                              solution_subst(decl.type_params, *solution));
             known != k_unknown_type && !mentions_type_var(known)) {
    result = known;
  } else {
    result = leaf_ctxt_.fresh_type(
        std::format("the result of this call to `{}`", decl.name),
        source_location{.file_id = file_.file_id_, .span = call.span});
    result_pending = true;
  }
  file_.file_id_ = saved_signature_file;
  if (call.callee != nullptr) {
    record_expr_type(*call.callee, session_.types_.fn_of(param_types, result));
  }
  if (result_pending) {
    await_instance_result(call, decl, *instance, result,
                          std::move(param_types));
  }
  // A comptime-only instance (todo item 8) has no compiled function for an
  // ordinary call site to reach — `hir::lower_module` deliberately never
  // lowers one (`session_.comptime_only_functions_`'s doc comment) — so, unless
  // this call is itself reached from inside another comptime-only
  // function's own body (already handled directly by the evaluator when
  // *that* function runs), fold the whole call to a literal now instead of
  // recording it as an ordinary callee.
  if (session_.comptime_only_functions_.contains(instance) &&
      fold_static_call(call, decl, result, solution->type_slots)) {
    return record_expr_type(call, result);
  }
  // Deliberately last: a module-qualified call (`app.lib.at(v, i)`) already
  // recorded the *template* as its callee on the way in
  // (`infer_qualified_call`), and lowering must emit a call to the instance,
  // which is the only one of the two that exists as a function.
  session_.resolved_callees_[&call] =
      resolved_callee{.decl = instance,
                      .owner_module = owner->module_name,
                      .impl_target_type = "",
                      .receiver = ufcs_receiver};
  return record_expr_type(call, result);
}

/// Explains a call whose value parameter no argument determines — the one
/// way monomorphization fails that is the *caller's* to fix.
auto checker::report_unsolved_value_param(const ast::call_expr &call,
                                          const ast::func_decl &decl,
                                          const ast::type_param &param)
    -> void {
  error_with_help(
      call.span,
      std::format("cannot tell what `{}` is in this call to `{}`", param.name,
                  decl.name),
      std::format("`{}` is a compile-time value, and this call doesn't fix "
                  "it",
                  param.name),
      std::format(
          "`{}` is compiled once per constant `{}`, so `{}` has to be a "
          "definite number here. Either give it outright in brackets "
          "(`{}[8](...)`), or pass an argument whose type mentions it with "
          "a known length (an `array[T, {}]`, for instance).",
          decl.name, param.name, param.name, decl.name, param.name));
}

/// The same explanation for a type parameter the arguments leave open.
auto checker::report_unsolved_type_param(const ast::call_expr &call,
                                         const ast::func_decl &decl,
                                         const ast::type_param &param) -> void {
  if (call.form != ast::call_form::call) {
    // An operand with no type at all, not even an open one, was reported.
    const auto reported =
        std::ranges::any_of(call.args, [&](const ast::call_arg &arg) -> bool {
          const auto &lent = ast::cast<const ast::unary_expr>(*arg.value);
          const auto type = session_.node_types_.find(lent.operand.get());
          return type == session_.node_types_.end() ||
                 type->second == k_unknown_type || type->second == k_error_type;
        });
    if (!reported || !diag_.has_errors()) {
      error_with_help(
          call.span, "cannot tell what types `in` works on here",
          "nothing says what one of these values is",
          "Give the value a type, like `let xs: list[int32] = []`.");
    }
    mark_error();
    return;
  }
  error_with_help(
      call.span,
      std::format("cannot tell what `{}` is in this call to `{}`", param.name,
                  decl.name),
      std::format("`{}` is a type parameter this call leaves unsolved",
                  param.name),
      std::format("`{}` is compiled once per concrete type, so every type "
                  "parameter has to be pinned down. Either give it outright "
                  "in brackets (`{}[int32](...)`), or annotate the value "
                  "that should determine `{}` — an annotated `let`, a "
                  "declared return type, or any other context with a known "
                  "type is used to solve a parameter the arguments leave "
                  "open.",
                  decl.name, decl.name, param.name));
}

/// A value parameter that isn't a number has no constant to name an
/// instance after and none to compile the body against.
auto checker::report_non_numeric_value_param(const ast::call_expr &call,
                                             const ast::func_decl &decl,
                                             const ast::type_param &param)
    -> void {
  const auto underlying =
      param.bound_or_type != nullptr
          ? resolve_type(*param.bound_or_type,
                         resolve_ctx{.module = file_.module_,
                                     .param_bindings = nullptr,
                                     .use_type_param_stack = false,
                                     .quiet = true})
          : session_.types_.usize_type();
  error_with_help(
      call.span,
      std::format("`{}` cannot be compiled: it is generic over the "
                  "compile-time value `{}`, which is a `{}` rather than "
                  "a number",
                  decl.name, param.name, session_.types_.display(underlying)),
      "no compiled copy can be made for this call",
      std::format("A function generic over a value is compiled once per "
                  "*constant* it is called with, and only integer values "
                  "have constants to compile for so far. Write the "
                  "state out (`{}[<state>]`) in the signature instead of "
                  "abstracting over `{}`.",
                  session_.types_.display(underlying), param.name));
}

/// A method call on a value whose type is a type parameter
/// (ch. 19, Bounded Generics, rule 2).
///
/// The method must belong to a trait among the parameter's facts.
/// `check_call` checks the call against that trait's signature, with `self`
/// standing for the receiver and the trait's parameters for the fact's
/// arguments, and each instance names the impl's method. What the parameter
/// will be in some instance is not consulted: the body has to be right for
/// every type the signature admits, and saying so here is the only place the
/// message can point at the line that is wrong.
///
/// `static_call` is `T.zero()`: a static member reached through the
/// parameter itself, which the bound supplies the same way — only a method
/// without `self` qualifies, and every argument is written. A call on a value
/// reaches such a method too, when no bound has one of the name with `self`.
auto checker::find_bound_callee(const ast::call_expr &call,
                                const ast::field_expr &field, type_id receiver,
                                const ast::expr *receiver_node,
                                const trait_prefix *prefix)
    -> std::optional<call_callee> {
  const auto static_call = receiver_node == nullptr;
  struct provider {
    type_fact fact;
    const ast::trait_decl *trait = nullptr;
    const ast::func_decl *method = nullptr;
    bool takes_self = false;
  };
  const auto facts = facts_of(receiver);
  auto providers = std::vector<provider>{};
  for (const auto &fact : facts) {
    const auto *trait = fact.trait;
    if (prefix != nullptr && !prefix_admits(*prefix, receiver, trait, fact.args)) {
      continue;
    }
    for (const auto &item : trait->items) {
      if (item == nullptr || item->kind != ast::node_kind::func_decl) {
        continue;
      }
      const auto &member = ast::cast<const ast::func_decl>(*item);
      const auto takes_self = !member.params.empty() &&
                              param_name_of(member.params.front()) == "self";
      if (member.name == field.field_name && !(takes_self && static_call)) {
        providers.push_back(provider{.fact = fact,
                                     .trait = trait,
                                     .method = &member,
                                     .takes_self = takes_self});
      }
    }
  }
  if (std::ranges::any_of(providers, &provider::takes_self)) {
    std::erase_if(providers,
                  [](const provider &one) { return !one.takes_self; });
  }
  if (!std::ranges::all_of(providers, [](const provider &one) -> bool {
        return one.fact.by_rule;
      })) {
    std::erase_if(providers, [](const provider &one) -> bool {
      return one.fact.by_rule;
    });
  }

  // A call of the standard `drop` is refused, so it is no way out of an
  // ambiguity: the suggestion below names another trait.
  std::ranges::stable_partition(providers, [&](const provider &one) -> bool {
    return !is_standard_drop(one.trait);
  });

  const auto receiver_name = session_.types_.display(receiver);
  if (providers.empty()) {
    if (prefix != nullptr) {
      report_missing_prefix_bound(field, receiver, receiver_name,
                                  *prefix);
    } else {
      report_unbound_method(field, receiver, receiver_name, facts,
                            static_call);
    }
    infer_call_args_loosely(call);
    return std::nullopt;
  }
  if (providers.size() > 1) {
    auto listed = std::string{};
    for (const auto &candidate : providers) {
      if (!listed.empty()) {
        listed += " and ";
      }
      listed += std::format("`{}`", display_fact(candidate.fact));
    }
    error_with_help(
        field.span,
        std::format("`{}` is ambiguous on `{}`", field.field_name,
                    receiver_name),
        "more than one bound provides this method",
        std::format("Both {} declare a method `{}`, and `{}` is bound by "
                    "each, so this call could mean either. {}",
                    listed, field.field_name, receiver_name,
                    static_call
                        ? std::string("Rename one of the methods, or drop the "
                                      "bound this call does not need.")
                        : std::format(
                              "Name the trait to say which one: `{}`.",
                              prefixed_spelling(
                                  *providers.front().trait,
                                  providers.front().fact.args,
                                  field.field_name, receiver_node,
                                  written_args(call)))));
    infer_call_args_loosely(call);
    return std::nullopt;
  }

  const auto &chosen = providers.front();
  const auto [owner, owner_file] = trait_home(*chosen.trait);
  // The brackets are read here, in the caller's scope: the later stages
  // read the trait's signature with `self` as the bound's parameter, and a
  // `self` written in the brackets is the caller's own type.
  auto explicit_args = member_explicit_args(call);
  for (size_t i = 0;
       i < explicit_args.size() && i < chosen.method->type_params.size();
       ++i) {
    const auto &param = chosen.method->type_params[i];
    if (param.is_value_param) {
      continue;
    }
    if (const auto *type = type_written_as(*explicit_args[i].value)) {
      explicit_args[i].resolved =
          resolve_type_for_param(*type, current_resolve_ctx(), &param);
    }
  }
  return call_callee{
      .form = callee_form::bound_member,
      .decl = chosen.method,
      .owner = owner,
      .decl_file = owner_file,
      .trait = chosen.trait,
      .trait_args =
          bound_trait_args(*chosen.trait, receiver, chosen.fact.args),
      .receiver = chosen.takes_self ? receiver_use::self_param
                                    : receiver_use::none,
      .receiver_expr = chosen.takes_self ? receiver_node : nullptr,
      .self_type = receiver,
      .target_name = receiver_name,
      .explicit_args = std::move(explicit_args),
      .callee_node = &field,
      .display_name =
          static_call ? std::format("{}.{}", receiver_name, field.field_name)
                      : field.field_name};
}

/// Pins each value parameter the arguments' recorded types determine.
auto checker::solve_values_from_argument_types(
    const ast::call_expr &call, const std::vector<fn_param_info> &params,
    value_bindings &solved) -> void {
  const auto mapping = session_.call_argument_mappings_.find(&call);
  if (mapping == session_.call_argument_mappings_.end()) {
    return;
  }
  const auto &args_by_param = mapping->second.args_by_param;
  for (size_t i = 0; i < params.size() && i < args_by_param.size(); ++i) {
    if (args_by_param[i] == nullptr) {
      continue;
    }
    const auto found = session_.node_types_.find(args_by_param[i]);
    if (found != session_.node_types_.end()) {
      match_value_params(params[i].type, settle(found->second), solved);
    }
  }
}

/// "no method `m` on `T`", with what *is* known about `T` and — when some
/// trait in reach declares `m` — the bound that would make the call legal.
auto checker::report_unbound_method(const ast::field_expr &field,
                                    type_id receiver,
                                    const std::string &receiver_name,
                                    const std::vector<type_fact> &facts,
                                    bool static_call) -> void {
  auto diag = diagnostic(diagnostic_level::error,
                         std::format("no {} `{}` on `{}`",
                                     static_call ? "static member" : "method",
                                     field.field_name, receiver_name),
                         file_.file_id_);
  diag.with_label(field.span, "not provided by any bound");
  if (facts.empty()) {
    diag.with_note(std::format(
        "`{}` is a type parameter with no bounds, so nothing is known about "
        "it: a body can only call methods its bounds promise",
        receiver_name));
  } else {
    auto listed = std::string{};
    for (const auto &fact : facts) {
      if (!listed.empty()) {
        listed += ", ";
      }
      listed += std::format("`{}`", display_fact(fact));
    }
    diag.with_note(std::format("`{}` is only known to implement {}",
                               receiver_name, listed));
  }
  // Spelled with the trait's own parameter names, so a generic trait is
  // suggested in a form that can be written — `iterator[T]`, not the
  // `iterator` that would then fail for missing its argument — and with a
  // word on what those names stand for, since they are the trait's, not
  // this body's.
  struct offer {
    std::string spelled;
    std::string params;
  };
  auto offering = std::vector<offer>{};
  auto names_drop = false;
  for (const auto &[module_name, members] : index_.modules) {
    for (const auto &[trait_name, trait] : members.traits) {
      if (trait.decl == nullptr ||
          !trait_declares_method(*trait.decl, field.field_name)) {
        continue;
      }
      if (is_standard_drop(trait.decl)) {
        names_drop = true; // The bound would not make the call legal.
        continue;
      }
      auto candidate = offer{.spelled = trait_name, .params = {}};
      if (!trait.decl->type_params.empty()) {
        candidate.spelled += '[';
        for (size_t i = 0; i < trait.decl->type_params.size(); ++i) {
          const auto sep = i == 0 ? "" : ", ";
          candidate.spelled += sep + trait.decl->type_params[i].name;
          candidate.params +=
              std::format("{}`{}`", sep, trait.decl->type_params[i].name);
        }
        candidate.spelled += ']';
      }
      if (std::ranges::none_of(offering, [&](const offer &known) -> bool {
            return known.spelled == candidate.spelled;
          })) {
        offering.push_back(std::move(candidate));
      }
    }
  }
  std::ranges::sort(offering, {}, &offer::spelled);
  if (const auto short_of = blanket_shortfall(receiver, field.field_name)) {
    diag.with_help(*short_of);
  } else if (const auto help =
                 offering.empty()
                     ? std::nullopt
                     : promise_help(receiver, offering.front().spelled)) {
    diag.with_help(*help);
  } else if (offering.size() == 1) {
    const auto &only = offering.front();
    const auto replace =
        only.params.empty()
            ? std::string{}
            : std::format(", with {} replaced by the type this code means",
                          only.params);
    diag.with_help(std::format(
        "`{}` is a method of the trait `{}`. Add the bound — `where {}: "
        "{}`{} — and every caller must then pass a type that implements it.",
        field.field_name, only.spelled, receiver_name, only.spelled, replace));
  } else if (!offering.empty()) {
    auto listed = std::string{};
    for (const auto &candidate : offering) {
      if (!listed.empty()) {
        listed += ", ";
      }
      listed += std::format("`{}`", candidate.spelled);
    }
    diag.with_help(std::format(
        "`{}` is declared by the traits {}. Bound `{}` by the one this code "
        "means, as in `where {}: {}`.",
        field.field_name, listed, receiver_name, receiver_name,
        offering.front().spelled));
  } else if (names_drop) {
    diag.with_help(std::string(k_end_value_early_help));
  } else if (promise_help(receiver, "").has_value()) {
    diag.with_help(
        std::format("No trait declares a method `{}`.", field.field_name));
  } else {
    diag.with_help(std::format(
        "No trait declares a method `{}`. Declare one that does, bound "
        "`{}` by it, and implement it for the types you pass.",
        field.field_name, receiver_name));
  }
  emit_diag(diag);
  mark_error();
}

/// What is known about `subject`, as a note: its bounds, or that it has
/// none.
auto checker::facts_note(const std::string &subject_name,
                         const std::vector<type_fact> &facts) -> std::string {
  if (facts.empty()) {
    return std::format("`{}` is a type parameter with no bounds, so nothing "
                       "is known about it: a body can only use what its "
                       "bounds promise",
                       subject_name);
  }
  auto listed = std::string{};
  for (const auto &fact : facts) {
    if (fact.by_rule) {
      continue;
    }
    if (!listed.empty()) {
      listed += ", ";
    }
    listed += std::format("`{}`", display_fact(fact));
  }
  return std::format("`{}` is only known to implement {}", subject_name,
                     listed);
}

auto checker::same_name_trait_note(const ast::trait_decl &trait,
                                   std::string_view use) -> std::string {
  const auto *home = trait_home(trait).first;
  return std::format(
      "this `{}` is `{}.{}`, a different trait with the same name: {} uses "
      "the standard `{}` from `std.traits`. Rename the module's trait to "
      "implement the standard one.",
      trait.name, home != nullptr ? home->module_name : "", trait.name, use,
      trait.name);
}

/// An operator on a value of type `T` needs the operator's trait among
/// `T`'s facts (ch. 19, Bounded Generics, rule 2). Returns the
/// fact that allows it, or reports at the operator and returns `nullopt`.
auto checker::require_bound_operator(source_span span, type_id subject,
                                     std::string_view trait_name,
                                     std::string_view op_name)
    -> std::optional<type_fact> {
  const auto facts = facts_of(subject);
  // The operator's trait is the standard one, not a module's own trait of
  // the same name.
  const auto *trait = standard_trait(trait_name);
  for (const auto &fact : facts) {
    if (trait != nullptr && fact.trait == trait) {
      return fact;
    }
  }
  const auto subject_name = session_.types_.display(subject);
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("`{}` on `{}` needs `{}` to implement `{}`",
                             op_name, subject_name, subject_name, trait_name),
                 file_.file_id_);
  diag.with_label(span, "not provided by any bound");
  diag.with_note(facts_note(subject_name, facts));
  for (const auto &fact : facts) {
    if (fact.trait->name == trait_name) {
      diag.with_note(
          same_name_trait_note(*fact.trait, std::format("`{}`", op_name)));
      break;
    }
  }
  const auto builtin_has_it = trait_name != "eq";
  diag.with_help(promise_help(subject, trait_name).value_or(std::format(
      "An operator on a type parameter is a call to its trait's method, so "
      "the trait has to be among the parameter's bounds. Add `where {}: "
      "{}`, and every caller must then pass a type that implements it{}.",
      subject_name, trait_name,
      // An unsigned integer has no unary `-`, so `numeric` does not
      // provide `neg`; the signed categories do.
      !builtin_has_it ? std::string{}
      : trait_name == "neg"
          ? std::format(" — or, if `{}` is only ever a signed integer or a "
                        "float, `where {}: signed_integer` or `where {}: "
                        "float`",
                        subject_name, subject_name, subject_name)
          : std::format(" — or, if `{}` is only ever a builtin number, "
                        "`where {}: numeric`",
                        subject_name, subject_name))));
  emit_diag(diag);
  mark_error();
  return std::nullopt;
}

namespace {

/// Whether `type` mentions an associated type of `self` (`self.output`).
auto names_self_type(const ast::node &type) -> bool {
  const auto *named = ast::as<const ast::named_type>(&type);
  auto found = named != nullptr && named->path.size() > 1 &&
               named->path.front() == "self";
  ast::for_each_child(type, [&](const auto &child) -> void {
    found = found || names_self_type(child);
  });
  return found;
}

} // namespace

/// What a bound's associated type `name` stands for on `subject`.
///
/// A bound fixes an associated type that has a default to that default:
/// `T: add` means `T + T` is a `T`, because `add` declares `type output =
/// self`. That is the reading almost every generic body wants, and the
/// alternative — an opaque `T.output` that nothing can be done with — makes
/// the common case unwritable. The call site holds up its end by checking
/// the same default against the type it passes. `k_unknown_type` when the
/// trait gives no default, which the caller reports.
auto checker::bound_assoc_type(const type_fact &fact, type_id subject,
                               std::string_view name) -> type_id {
  for (const auto &item : fact.trait->items) {
    if (item == nullptr ||
        item->kind != ast::node_kind::associated_type_decl_node) {
      continue;
    }
    const auto &assoc =
        ast::cast<const ast::associated_type_decl_node>(*item).value;
    if (assoc.name != name || assoc.default_type == nullptr) {
      continue;
    }
    auto bindings = type_scope{};
    for (size_t i = 0;
         i < fact.trait->type_params.size() && i < fact.args.size(); ++i) {
      bindings.emplace(fact.trait->type_params[i].name, fact.args[i]);
    }
    const auto [home, file] = trait_home(*fact.trait);
    const auto ctx = resolve_ctx{.module = home,
                                 .param_bindings = &bindings,
                                 .use_type_param_stack = false,
                                 .quiet = true};
    const auto entered = std::tuple{fact.trait, subject, std::string(name)};
    if (std::ranges::contains(defaults_in_progress_, entered)) {
      return k_unknown_type;
    }
    defaults_in_progress_.push_back(entered);
    // `type output_mut = &mut self.output`, over the trait's other
    // associated types and those of what it requires.
    auto others = names_self_type(*assoc.default_type)
                      ? assoc_types_for(subject, *fact.trait, fact.args, name)
                      : type_scope{};
    std::swap(function_.self_assoc_types_, others);
    const auto saved_self = std::exchange(function_.self_type_, subject);
    const auto resolved = resolve_type(*assoc.default_type, ctx);
    function_.self_type_ = saved_self;
    std::swap(function_.self_assoc_types_, others);
    defaults_in_progress_.pop_back();
    return resolved;
  }
  return k_unknown_type;
}

/// `a + b` (and the other arithmetic operators) where a bound decides what
/// an operand's type can do. The operator is its trait's method, `def add(self,
/// other: &self) -> self.output`, so the type needs the trait, the two
/// operands must be the same type, and the result is the bound's `output`.
auto checker::check_bound_arithmetic(const ast::binary_expr &binary,
                                     type_id lhs, type_id rhs) -> type_id {
  const auto op_name = ast::binary_op_name(binary.op);
  const auto trait_name = ast::overload_trait_of(binary.op);
  const auto rigid_lhs = decided_by_bound(lhs, standard_trait(trait_name));
  const auto subject = rigid_lhs ? lhs : rhs;
  const auto other = rigid_lhs ? rhs : lhs;
  const auto subject_name = session_.types_.display(subject);
  // Every type a numeric domain allows has the builtin operator, and its
  // result is the operand type — no trait needed.
  if (domain_all(subject, [&](type_id m) -> bool {
        return session_.types_.is_numeric(m);
      })) {
    if (!session_.types_.is_unknown(other) && other != subject) {
      error(binary.span,
            std::format("`{}` on `{}` needs another `{}`, found `{}`", op_name,
                        subject_name, subject_name,
                        session_.types_.display(other)),
            "operands have different types");
      return k_error_type;
    }
    return subject;
  }
  const auto fact =
      require_bound_operator(binary.span, subject, trait_name, op_name);
  if (!fact.has_value()) {
    return k_error_type;
  }
  if (!session_.types_.is_unknown(other) && other != subject) {
    error_with_help(
        binary.span,
        std::format("`{}` on `{}` needs another `{}`, found `{}`", op_name,
                    subject_name, subject_name, session_.types_.display(other)),
        "operands have different types",
        std::format("`{}` is `{}`'s method `{}(self, other: &self)`, so both "
                    "operands have to be the same type.",
                    op_name, trait_name, trait_name));
    return k_error_type;
  }
  const auto output = bound_assoc_type(*fact, subject, "output");
  if (output == k_unknown_type) {
    error_with_help(
        binary.span,
        std::format("the bound `{}: {}` does not say what `{}` produces",
                    subject_name, display_fact(*fact), op_name),
        "result type unknown",
        std::format("`{}` declares `type output` without a default, so "
                    "nothing fixes the result of `{}` on `{}`. Give the "
                    "trait a default (`type output = self`).",
                    trait_name, op_name, subject_name));
    return k_error_type;
  }
  if (rigid_lhs) {
    record_bound_operator(binary, subject, *fact, trait_name);
  }
  if (mentions_existential(subject)) {
    with_revealed(subject, [this, &binary](type_id operand) -> void {
      name_operator(binary, operand, operator_kind::arithmetic);
    });
  }
  return output;
}

/// Inside a template, an operator on a type that a trait bound
/// allows (`a + b` with `T: add`, `a == b` with `T: eq`, `a < b` with `T:
/// ord`) is a call to the trait's method through the bound, as `x.add(y)`
/// would be (`name_bound_call`): the template records it, so it builds and
/// is ownership-checked once. Each instance names its own operator, the
/// builtin one or an impl's method, and drops this record
/// (`copy_template_records`).
auto checker::record_bound_operator(const ast::binary_expr &binary,
                                    type_id subject, const type_fact &fact,
                                    std::string_view method_name) -> void {
  if (binary.lhs == nullptr) {
    return;
  }
  auto record = bound_method_call(subject, fact, method_name, binary.lhs.get());
  if (!record.has_value()) {
    return;
  }
  const auto *method = record->decl;
  session_.operator_dispatches_[&binary] = *std::move(record);
  record_binary_lendings(binary, subject);
  if (method_name == "cmp") {
    session_.ord_dispatch_result_types_[&binary] =
        session_.types_.entry(trait_method_signatures_.at(method).signature)
            .result;
  }
}

/// The record of a call of the method `method_name` of `fact`'s trait on a
/// value of the type `subject`, through the bound (a
/// `trait_method` callee in the template's core); none outside a template,
/// or when the trait has no such method with a declared signature.
auto checker::bound_method_call(type_id subject, const type_fact &fact,
                                std::string_view method_name,
                                const ast::expr *receiver)
    -> std::optional<resolved_callee> {
  // What a `some show` hides is known, so its uses name the method itself
  // (`with_revealed`).
  if (function_.current_template_ == nullptr || fact.trait == nullptr ||
      mentions_existential(subject)) {
    return std::nullopt;
  }
  const ast::func_decl *method = nullptr;
  for (const auto &item : fact.trait->items) {
    if (item != nullptr && item->kind == ast::node_kind::func_decl &&
        ast::cast<const ast::func_decl>(*item).name == method_name) {
      method = &ast::cast<const ast::func_decl>(*item);
      break;
    }
  }
  if (method == nullptr) {
    return std::nullopt;
  }
  const auto [home, file] = trait_home(*fact.trait);
  if (!trait_method_signatures_.contains(method)) {
    record_trait_method_signature_early(*fact.trait, *method, home, file);
  }
  if (!trait_method_signatures_.contains(method)) {
    return std::nullopt;
  }
  auto trait_args = std::vector<type_id>{};
  for (const auto arg : fact.args) {
    const auto settled = settle(arg);
    if (!is_settled_type(settled)) {
      return std::nullopt;
    }
    trait_args.push_back(settled);
  }
  return resolved_callee{
      .decl = method,
      .owner_module = home != nullptr ? home->module_name : "",
      .receiver = receiver,
      .trait = fact.trait,
      .template_args = {},
      .bound = bound_call{.trait = fact.trait,
                          .self_type = subject,
                          .trait_args = std::move(trait_args)}};
}

} // namespace cinder::semantic::detail
