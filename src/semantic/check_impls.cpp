#include "checker.h"

// ==========================================================================
//  Impl selection — which impl serves a type, a trait and its arguments
//
//  `find_impl` is the one place that answers this. A trait is a declaration
//  here and never a name, an impl is an `impl_record`, and the same match
//  serves an operator, a bound, an interpolation, a loop, `?`, `xs[i]` and a
//  method call.
// ==========================================================================

namespace cinder::semantic::detail {

auto checker::add_impl_record(const module_members &members,
                              const impl_ref &impl) -> impl_record * {
  if (const auto known = impl_of_decl_.find(impl.decl);
      known != impl_of_decl_.end()) {
    return known->second;
  }
  const auto *trait = trait_of_impl(impl);
  if (trait == nullptr || impl.decl->has_error) {
    return nullptr;
  }
  auto &record = impl_records_.emplace_back();
  record.trait = trait;
  record.ref = impl;
  record.module = &members;
  impls_by_trait_[trait].push_back(&record);
  impl_of_decl_.emplace(impl.decl, &record);
  return &record;
}

auto checker::index_impls() -> void {
  if (impls_indexed_) {
    return;
  }
  // An instance of a parameterized module adds impls until the method table
  // is built, so an answer before then reads what is there and looks again.
  impls_indexed_ = cache_.methods_built_;
  for (const auto &[module_name, members] : index_.modules) {
    for (const auto &impl : members.impls) {
      static_cast<void>(add_impl_record(members, impl));
    }
    for (const auto &[name, type] : members.types) {
      if (type.decl == nullptr || type.decl->deriving.empty() ||
          !derives_indexed_.insert(type.decl).second) {
        continue;
      }
      for (const auto &derived : type.decl->deriving) {
        const auto *trait = derived_trait(derived, members, type.file_id);
        if (trait == nullptr) {
          continue;
        }
        auto &record = impl_records_.emplace_back();
        record.trait = trait;
        record.module = &members;
        record.ref.module_name = members.module_name;
        record.ref.file_id = type.file_id;
        record.derived_from = type.decl;
        record.header = impl_record::stage::read;
        impls_by_trait_[trait].push_back(&record);
      }
    }
  }
}

auto checker::derived_trait(std::string_view name, const module_members &home,
                            file_id_type file) -> const ast::trait_decl * {
  // `deriving show` means the standard `show`, in a module that declares its
  // own trait of that name too.
  if (index_.find_module("std.traits") != nullptr) {
    return standard_trait(name);
  }
  return resolve_trait_decl_from({std::string(name)}, &home, file);
}

auto checker::derived_record(const ast::type_decl &type, std::string_view trait)
    -> impl_record * {
  index_impls();
  for (auto &record : impl_records_) {
    if (record.derived_from == &type && record.trait->name == trait) {
      return &record;
    }
  }
  return nullptr;
}

auto checker::read_impl_header(impl_record &record) -> bool {
  if (record.header == impl_record::stage::read) {
    return !record.late;
  }
  if (record.header == impl_record::stage::reading) {
    // The header needs this same impl to be read; the lookup inside it does
    // without.
    return false;
  }
  record.header = impl_record::stage::reading;
  record.late = !resolve_impl_header(record);
  record.header = impl_record::stage::read;
  return !record.late;
}

auto checker::resolve_impl_header(impl_record &record) -> bool {
  const auto missing_before = cache_.missing_constants_;
  record.target = strip_refs(resolve_impl_target(record.ref));
  if (const auto *named =
          ast::as<const ast::named_type>(record.ref.decl->trait_type.get())) {
    auto params = type_scope{};
    for (const auto &param : record.ref.decl->type_params) {
      if (!param.name.empty()) {
        params.emplace(param.name, param_id(param));
      }
    }
    const auto ctx = resolve_ctx{.module = record.module,
                                 .param_bindings = &params,
                                 .use_type_param_stack = false,
                                 .quiet = true};
    const auto scope =
        declaring_scope(*this, record.module, record.ref.file_id);
    const auto saved_self = std::exchange(function_.self_type_, record.target);
    record.args = record.trait != nullptr
                      ? resolve_trait_args(*record.trait, *named, ctx)
                      : resolve_type_args(named->type_args, ctx);
    function_.self_type_ = saved_self;
  }
  return cache_.missing_constants_ == missing_before;
}

auto checker::impl_owns_param(const impl_record &impl, type_id param) -> bool {
  return impl.ref.decl != nullptr &&
         std::ranges::any_of(impl.ref.decl->type_params,
                             [&](const ast::type_param &own) -> bool {
                               return !own.name.empty() &&
                                      param_id(own) == param;
                             });
}

auto checker::impl_pattern_meets(const impl_record &impl, type_id pattern,
                                 type_id concrete) -> bool {
  if (pattern == concrete) {
    return true;
  }
  const auto have = session_.types_.entry(concrete); // copy: may intern below
  const auto want = session_.types_.entry(pattern);
  if (have.kind == type_kind::type_var_kind) {
    // The leaf of a number literal is some number; any other can be anything.
    return !leaf_ctxt_.is_open_number(concrete) ||
           open_number_takes(concrete, pattern) ||
           want.kind == type_kind::type_param_kind;
  }
  if (want.kind == type_kind::param_app_kind) { // `F[A]`
    return method_lookup().target_pattern_matches(pattern, concrete);
  }
  if (concrete == k_error_type || session_.types_.is_unknown(concrete) ||
      session_.types_.is_unknown(pattern)) {
    return true;
  }
  if (want.kind == type_kind::type_param_kind) {
    // A projection (`I.item`) is answered by an impl of its subject's.
    return want.trait != nullptr || impl_owns_param(impl, pattern);
  }
  if (want.kind == type_kind::symbolic_value_kind) {
    return impl.ref.decl != nullptr &&
           std::ranges::any_of(want.value.terms, [&](const auto &term) -> bool {
             return std::ranges::any_of(
                 impl.ref.decl->type_params,
                 [&](const ast::type_param &own) -> bool {
                   return !own.name.empty() &&
                          value_var(param_id(own)) == term.var;
                 });
           });
  }
  if (want.kind == type_kind::ctor_ref_kind) {
    // An impl on a bare constructor (`impl monad for option`) serves the
    // constructor and every type made with it.
    return want.decl == have.decl &&
           (want.decl != nullptr || want.name == have.name);
  }
  if (want.kind != have.kind || want.decl != have.decl ||
      (want.decl == nullptr && want.name != have.name) ||
      want.is_mut != have.is_mut || want.args.size() != have.args.size() ||
      want.kind == type_kind::const_value_kind) {
    return false;
  }
  for (size_t i = 0; i < want.args.size(); ++i) {
    if (!impl_pattern_meets(impl, want.args[i], have.args[i])) {
      return false;
    }
  }
  switch (want.kind) {
  case type_kind::array_kind:
  case type_kind::fn_kind:
  case type_kind::ref_kind:
  case type_kind::ptr_kind:
    return impl_pattern_meets(impl, want.result, have.result);
  default:
    return true;
  }
}

auto checker::solve_impl_params(const impl_record &impl, type_id pattern,
                                type_id concrete, param_subst &bindings)
    -> void {
  match_params(pattern, concrete, bindings);
  const auto &params = impl.ref.decl->type_params;
  if (std::ranges::none_of(params, &ast::type_param::is_value_param)) {
    return;
  }
  auto solved = value_bindings{};
  match_value_params(pattern, concrete, solved);
  for (const auto &param : params) {
    if (param.name.empty() || !param.is_value_param ||
        bindings.contains(param_id(param))) {
      continue;
    }
    const auto found = solved.find(value_var(param_id(param)));
    if (found == solved.end()) {
      continue;
    }
    if (const auto underlying = value_param_underlying(param, impl.module)) {
      bindings.emplace(param_id(param), session_.types_.symbolic_value(
                                            *underlying, found->second));
    }
  }
}

auto checker::match_impl(impl_record &impl, type_id type,
                         const std::vector<type_id> &args)
    -> std::optional<impl_match> {
  if (impl.derived_from != nullptr && impl.ref.decl == nullptr) {
    if (session_.types_.entry(type).decl != impl.derived_from) {
      return std::nullopt;
    }
    return impl_match{
        .impl = &impl, .bindings = {}, .args = {}, .certain = true};
  }
  if (!read_impl_header(impl) ||
      (session_.types_.is_unknown(impl.target) &&
       !is_blanket_target(impl.target)) ||
      !impl_pattern_meets(impl, impl.target, type) ||
      (!args.empty() && args.size() != impl.args.size())) {
    return std::nullopt;
  }
  auto match = impl_match{
      .impl = &impl, .bindings = {}, .args = impl.args, .certain = true};
  const auto solve = [&](type_id pattern, type_id concrete) -> bool {
    auto read = substitute_solved(pattern, match.bindings);
    if (read != concrete) {
      solve_impl_params(impl, read, concrete, match.bindings);
      read = substitute_solved(pattern, match.bindings);
    }
    if (read == concrete ||
        session_.types_.entry(pattern).kind == type_kind::ctor_ref_kind) {
      return true;
    }
    match.certain = false;
    return impl_pattern_meets(impl, read, concrete);
  };
  if (!solve(impl.target, type)) {
    return std::nullopt;
  }
  for (size_t i = 0; i < args.size(); ++i) {
    // An argument nothing says yet (`T: iterator`) agrees with any.
    if (session_.types_.is_unknown(args[i]) &&
        session_.types_.entry(args[i]).kind != type_kind::type_var_kind) {
      continue;
    }
    if (!solve(impl.args[i], args[i])) {
      return std::nullopt;
    }
  }
  for (auto &arg : match.args) {
    arg = substitute_solved(arg, match.bindings);
  }
  return match;
}

auto checker::impls_for(type_id type, const ast::trait_decl *trait,
                        const std::vector<type_id> &args)
    -> std::vector<impl_match> {
  auto matches = std::vector<impl_match>{};
  if (trait == nullptr) {
    return matches;
  }
  index_impls();
  const auto known = impls_by_trait_.find(trait);
  if (known == impls_by_trait_.end()) {
    return matches;
  }
  const auto subject = strip_refs(settle(type));
  const auto kind = session_.types_.entry(subject).kind;
  // A type nothing says yet has no impl. A caller's own parameter has only
  // those for every type; its bounds answer for the rest (`facts_of`).
  const auto is_param = kind == type_kind::type_param_kind ||
                        kind == type_kind::param_app_kind;
  if ((session_.types_.is_unknown(subject) && !is_param) ||
      subject == k_error_type) {
    return matches;
  }
  auto wanted = args;
  for (auto &arg : wanted) {
    arg = settle(arg);
  }
  // A copy: reading a header can add the impls of another module.
  const auto records = known->second;
  need_late_impls(subject, trait);
  for (auto *record : records) {
    if (is_param && (record->ref.decl == nullptr || !read_impl_header(*record) ||
                     !is_blanket_target(record->target))) {
      continue;
    }
    auto match = match_impl(*record, subject, wanted);
    // An impl for every type is not one of a type its bounds leave out.
    // Every other impl names the type, so there the unmet bound is reported.
    if (match.has_value() && !(is_blanket_target(record->target) &&
                               unmet_impl_bound(*match).has_value())) {
      matches.push_back(*std::move(match));
    }
  }
  return matches;
}

auto checker::find_impl(type_id type, const ast::trait_decl *trait,
                        const std::vector<type_id> &args)
    -> std::optional<impl_match> {
  auto matches = impls_for(type, trait, args);
  if (std::ranges::any_of(matches, &impl_match::certain)) {
    std::erase_if(matches,
                  [](const impl_match &match) { return !match.certain; });
  }
  // An impl that was written comes before what an iterator has by rule, which
  // may be at another element type.
  if (std::ranges::any_of(matches, [](const impl_match &match) -> bool {
        return !match.impl->by_rule;
      })) {
    std::erase_if(matches, [](const impl_match &match) -> bool {
      return match.impl->by_rule;
    });
  }
  if (matches.empty()) {
    return std::nullopt;
  }
  const auto precedes = [](const impl_match &first,
                           const impl_match &second) -> bool {
    const auto rank = [](const impl_match &match) {
      const auto &ref = match.impl->ref;
      return std::tuple{match.impl->derived_from != nullptr,
                        ref.decl != nullptr && !ref.decl->type_params.empty(),
                        ref.file_id,
                        ref.decl != nullptr ? ref.decl->span.start : 0};
    };
    return rank(first) < rank(second);
  };
  const auto best = std::ranges::min_element(matches, precedes);
  // Two impls at different arguments are two answers. Two at the same ones
  // overlap, which coherence reports; the order only keeps the rest of the
  // messages the same from run to run.
  if (std::ranges::any_of(matches, [&](const impl_match &match) -> bool {
        return match.args != best->args;
      })) {
    return std::nullopt;
  }
  return *best;
}

auto checker::has_impl(type_id type, const ast::trait_decl *trait,
                       const std::vector<type_id> &args) -> bool {
  return !impls_for(type, trait, args).empty();
}

auto checker::impl_method(type_id type, const impl_record &impl,
                          std::string_view name) -> const method_entry * {
  // A written impl was matched already, also on a type that is still partly
  // open. A `deriving` clause has a method for each instance of the type.
  const auto instance = impl.ref.decl != nullptr ? k_unknown_type : type;
  const auto entry = session_.types_.entry(type); // copy: may derive below
  const auto accepts = [&](const method_entry &candidate) -> bool {
    return candidate.impl == &impl;
  };
  build_method_table();
  auto found = method_lookup().resolve(entry, instance, name, accepts);
  if (!found.found() && instance != k_unknown_type) {
    found = resolve_method(entry, type, name, accepts);
  }
  return found.method != nullptr && found.method->impl == &impl ? found.method
                                                                : nullptr;
}

auto checker::trait_method(type_id type, const ast::trait_decl *trait,
                           const std::vector<type_id> &args,
                           std::string_view name) -> const method_entry * {
  const auto subject = strip_refs(settle(type));
  const auto match = find_impl(subject, trait, args);
  return match.has_value() ? impl_method(subject, *match->impl, name) : nullptr;
}

auto checker::blanket_shortfall(
    type_id type, const std::function<bool(const ast::trait_decl &)> &wanted)
    -> std::optional<std::string> {
  index_impls();
  const auto subject = strip_refs(settle(type));
  for (auto &record : impl_records_) {
    if (record.ref.decl == nullptr || !wanted(*record.trait) ||
        !read_impl_header(record) || !is_blanket_target(record.target)) {
      continue;
    }
    const auto match = match_impl(record, subject, {});
    const auto unmet =
        match.has_value() ? unmet_impl_bound(*match) : std::nullopt;
    if (!unmet.has_value()) {
      continue;
    }
    const auto on = session_.types_.display(unmet->first);
    const auto trait = display_fact(
        type_fact{.trait = record.trait, .args = record.args});
    return is_rigid_param(unmet->first)
               ? std::format("`{0}` is implemented for every type that has "
                             "`{1}`, and nothing says `{2}` has. Add the "
                             "bound `{2}: {1}`.",
                             trait, unmet->second, on)
               : std::format("`{0}` is implemented for every type that has "
                             "`{1}`, and `{2}` does not. Implement `{1}` for "
                             "`{2}`.",
                             trait, unmet->second, on);
  }
  return std::nullopt;
}

auto checker::blanket_shortfall(type_id type, std::string_view method)
    -> std::optional<std::string> {
  return blanket_shortfall(type, [&](const ast::trait_decl &trait) -> bool {
    return trait_declares_method(trait, method);
  });
}

auto checker::blanket_methods(type_id param, std::string_view name,
                              bool takes_self, const trait_prefix *prefix)
    -> std::vector<const method_entry *> {
  build_method_table();
  const auto facts = facts_of(param);
  auto methods = method_lookup().trait_methods(session_.types_.entry(param),
                                               param, name);
  std::erase_if(methods, [&](const method_entry *method) -> bool {
    const auto has_self =
        !method->decl->params.empty() &&
        param_name_of(method->decl->params.front()) == "self";
    return has_self != takes_self ||
           (prefix != nullptr &&
            !std::ranges::contains(prefix_impls(*prefix, param), method->impl,
                                   &impl_match::impl)) ||
           std::ranges::contains(facts, method->impl->trait, &type_fact::trait);
  });
  return methods;
}

auto checker::only_blanket_provides(type_id param, std::string_view name,
                                    bool takes_self,
                                    const trait_prefix *prefix) -> bool {
  const auto by_bound =
      std::ranges::any_of(facts_of(param), [&](const type_fact &fact) -> bool {
        return !fact.by_rule &&
               (prefix == nullptr ||
                prefix_admits(*prefix, param, fact.trait, fact.args)) &&
               std::ranges::contains(traits_with_method(name, takes_self),
                                     fact.trait);
      });
  return !by_bound &&
         !blanket_methods(param, name, takes_self, prefix).empty();
}

auto checker::is_library_extension(const method_entry &method) -> bool {
  return method.is_extension && in_standard_library(method.owner->module_name);
}

auto checker::operator_method(type_id type, const ast::trait_decl *trait,
                              std::string_view name) -> const method_entry * {
  if (const auto *method = trait_method(type, trait, {}, name)) {
    return method;
  }
  // `std.string` gives `str` its `eq` and `cmp` in an `extend` block.
  if (session_.types_.entry(type).kind != type_kind::builtin_kind) {
    return nullptr;
  }
  return resolve_method(type, name, is_library_extension).method;
}

auto checker::method_at(type_id type, const ast::func_decl &decl)
    -> const method_entry * {
  const auto *same =
      resolve_method(type, decl.name, [&](const method_entry &method) -> bool {
        return method.decl == &decl;
      }).method;
  if (same != nullptr && same->decl == &decl) {
    return same;
  }
  // An impl for each instantiation: the settled type has another of the
  // same trait's.
  if (const auto self = method_selves_.find(&decl);
      self != method_selves_.end() && self->second.trait != nullptr) {
    const auto *trait = self->second.trait;
    const auto *sibling =
        resolve_method(type, decl.name,
                       [&](const method_entry &method) -> bool {
                         return method.trait_decl == trait;
                       })
            .method;
    if (sibling != nullptr && sibling->trait_decl == trait) {
      return sibling;
    }
  }
  return resolve_method(type, decl.name).method;
}

auto checker::impl_discriminator(const method_entry &method, type_id target)
    -> std::string {
  if (method.impl == nullptr) {
    return {};
  }
  const auto matches = impls_for(target, method.impl->trait);
  if (matches.size() < 2) {
    return {};
  }
  auto out = std::string{};
  for (const auto &match : matches) {
    if (match.impl == method.impl) {
      for (const auto arg : match.args) {
        out += std::format("${}", mangle_type_for_instance(arg));
      }
    }
  }
  return out;
}

// ==========================================================================
//  A call by name that several impls of one trait answer
// ==========================================================================

auto checker::traits_with_method(std::string_view name, bool takes_self)
    -> std::vector<const ast::trait_decl *> {
  auto &table = cache_.traits_by_method_;
  if (cache_.traits_by_method_modules_ != index_.modules.size()) {
    cache_.traits_by_method_modules_ = index_.modules.size();
    table.clear();
    for (const auto &[module_name, members] : index_.modules) {
      for (const auto &[trait_name, ref] : members.traits) {
        for (const auto &item : ref.decl->items) {
          if (const auto *method =
                  ast::as<const ast::func_decl>(item.get())) {
            table[method->name].emplace_back(
                ref.decl, !method->params.empty() &&
                              param_name_of(method->params.front()) == "self");
          }
        }
      }
    }
  }
  auto traits = std::vector<const ast::trait_decl *>{};
  if (const auto listed = table.find(std::string(name));
      listed != table.end()) {
    for (const auto &[trait, with_self] : listed->second) {
      if (with_self == takes_self) {
        traits.push_back(trait);
      }
    }
  }
  std::ranges::sort(traits, {}, [this](const ast::trait_decl *trait) {
    return std::pair{trait->name, trait_home(*trait).first->module_name};
  });
  return traits;
}

auto checker::facts_in_default(const impl_record &of, type_id target)
    -> std::vector<type_fact> {
  const auto self = strip_refs(function_.self_type_);
  auto of_self = std::vector<type_fact>{};
  add_fact_closure(*of.trait, of.args, of_self);
  auto known = std::vector<type_fact>{};
  if (target == self) {
    known = of_self;
  }
  const auto add_bound = [&](const type_fact &fact,
                             const ast::type_expr &bound) -> void {
    const auto terms = in_trait_bounds(
        *fact.trait, self, fact.args, [&](const resolve_ctx &ctx) {
          return core_bound_terms(target, bound, ctx);
        });
    for (const auto &term : terms) {
      if (term.trait != nullptr) {
        add_fact_closure(*term.trait, term.args, known);
      }
    }
  };
  for (const auto &fact : of_self) {
    const auto &params = fact.trait->type_params;
    for (size_t i = 0; i < params.size() && i < fact.args.size(); ++i) {
      if (params[i].bound_or_type != nullptr &&
          strip_refs(fact.args[i]) == target) {
        add_bound(fact, *params[i].bound_or_type);
      }
    }
    const auto items = impl_assoc_types(self, *fact.trait, fact.args);
    for (const auto &[name, type] :
         items.value_or(std::vector<std::pair<std::string, type_id>>{})) {
      const auto *item = assoc_decl_of(*fact.trait, name);
      if (item != nullptr && item->bound != nullptr &&
          strip_refs(type) == target) {
        add_bound(fact, *item->bound);
      }
    }
  }
  return known;
}

auto checker::choose_trait_method(const ast::call_expr &call,
                                  const ast::field_expr &field, type_id target,
                                  const method_entry &found, type_id instance,
                                  bool static_call)
    -> std::optional<const method_entry *> {
  if (report_rival_extension(found, target, field.span)) {
    return std::nullopt;
  }
  note_program_override(found, target, field.span);
  if (found.impl == nullptr) {
    return &found; // an `extend` block's
  }
  auto traits = traits_with_method(field.field_name, !static_call);
  if (traits.size() < 2) {
    return &found;
  }
  // The bare name of a generic type (`box.make()`) says no instance to ask
  // for, so there the methods of all its instances are looked at.
  const auto named = method_lookup().trait_methods(
      session_.types_.entry(target), instance, field.field_name);
  std::erase_if(traits, [&](const ast::trait_decl *trait) -> bool {
    return std::ranges::none_of(named,
                                [&](const method_entry *method) -> bool {
                                  return method->impl->trait == trait;
                                }) &&
           (session_.types_.is_unknown(instance) ||
            !has_impl(strip_refs(target), trait));
  });
  // The library's impls for a built-in type come after any other.
  if (!found.gives_way) {
    std::erase_if(traits, [&](const ast::trait_decl *trait) -> bool {
      return trait != found.impl->trait &&
             std::ranges::any_of(named, [&](const method_entry *method) {
               return method->impl->trait == trait;
             }) &&
             std::ranges::all_of(named, [&](const method_entry *method) {
               return method->impl->trait != trait || method->gives_way;
             });
    });
  }
  // What names the type comes before what is for every type.
  if (!is_blanket_target(found.impl->target)) {
    std::erase_if(traits, [&](const ast::trait_decl *trait) -> bool {
      const auto serving = impls_for(strip_refs(target), trait);
      return trait != found.impl->trait && !serving.empty() &&
             std::ranges::all_of(serving, [&](const impl_match &match) {
               return is_blanket_target(match.impl->target);
             });
    });
  }
  if (traits.size() < 2) {
    return &found;
  }

  if (const auto *own = function_.default_of_;
      own != nullptr && own->trait != nullptr) {
    // The default was written knowing only what its trait says, so another
    // trait of the type does not make its call ambiguous.
    auto known = facts_in_default(*own, strip_refs(target));
    std::erase_if(known, [&](const type_fact &fact) -> bool {
      return !std::ranges::contains(traits, fact.trait);
    });
    const auto itself =
        std::ranges::find(known, own->trait, &type_fact::trait);
    const auto *chosen = itself != known.end() ? &*itself
                         : known.size() == 1   ? &known.front()
                                               : nullptr;
    if (chosen != nullptr) {
      if (chosen->trait == found.impl->trait) {
        return &found;
      }
      if (const auto *method = trait_method(target, chosen->trait,
                                            chosen->args, field.field_name)) {
        return method;
      }
    }
  }

  for (const auto *method : named) {
    note_program_override(*method, target, field.span);
  }
  const auto shown = session_.types_.display(target);
  const auto spelled = [&](const ast::trait_decl *trait) -> std::string {
    const auto shared = std::ranges::count(traits, trait->name,
                                           &ast::trait_decl::name) > 1;
    return shared ? append_module_name(trait_home(*trait).first->module_name,
                                       trait->name)
                  : trait->name;
  };
  auto listed = std::string{};
  for (size_t i = 0; i < traits.size(); ++i) {
    listed += i == 0 ? "" : i + 1 == traits.size() ? " and " : ", ";
    listed += std::format("`{}`", spelled(traits[i]));
  }
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("`{}` is ambiguous on `{}`", field.field_name, shown),
      file_.file_id_);
  diag.with_label(field.span, "more than one trait provides this method");
  for (const auto *trait : traits) {
    for (const auto &item : trait->items) {
      const auto *method = ast::as<const ast::func_decl>(item.get());
      if (method != nullptr && method->name == field.field_name) {
        diag.children.push_back(
            diagnostic(diagnostic_level::note,
                       std::format("`{}` declares `{}` here", spelled(trait),
                                   field.field_name),
                       trait_home(*trait).second)
                .with_label(method->span, "one of the methods"));
      }
    }
  }
  // Never the standard `drop`, whose method no call may name.
  const auto callable =
      std::ranges::find_if(traits, [&](const ast::trait_decl *trait) -> bool {
        return !is_standard_drop(trait);
      });
  const auto &first = callable != traits.end() ? **callable : *traits.front();
  const auto has_both = std::format("`{}` implements {}, and each has a `{}`.",
                                    shown, listed, field.field_name);
  if (!static_call || signature_names_self(first, field.field_name)) {
    diag.with_help(std::format(
        "{} Name the trait to say which one: `{}`{}.", has_both,
        prefixed_spelling(first, {}, field.field_name,
                          static_call ? nullptr : field.object.get(),
                          call.args),
        static_call ? std::format(", where an argument or the type wanted of "
                                  "the result is a `{}`",
                                  shown)
                    : std::string{}));
  } else {
    diag.with_help(std::format(
        "{0} To say which one, call it in a function that knows the type only "
        "by that trait: in `def use_{1}[T: {2}]()`, `T.{3}()` is the `{3}` of "
        "`{2}`. Or rename one of the methods.",
        has_both, first.name, spelled(&first), field.field_name));
  }
  emit_diag(diag);
  mark_error();
  return std::nullopt;
}

auto checker::choose_impl_method(const ast::call_expr &call,
                                 const ast::field_expr &field, type_id target,
                                 const method_entry &named, type_id instance,
                                 bool static_call, const trait_prefix *prefix)
    -> std::optional<const method_entry *> {
  const auto of_trait =
      prefix != nullptr
          ? std::optional{&named}
          : choose_trait_method(call, field, target, named, instance,
                                static_call);
  if (!of_trait.has_value()) {
    return std::nullopt;
  }
  const auto &found = **of_trait;
  if (found.impl == nullptr || found.impl->trait->type_params.empty()) {
    return &found;
  }
  const auto takes_self = [this](const method_entry &method) -> bool {
    return !method.decl->params.empty() &&
           param_name_of(method.decl->params.front()) == "self";
  };
  const auto *receiver = static_call ? nullptr : receiver_of(call, field);
  auto candidates = std::vector<const method_entry *>{};
  for (const auto *method : method_lookup().trait_methods(
           session_.types_.entry(target), instance, field.field_name)) {
    if (method->impl->trait == found.impl->trait &&
        takes_self(*method) != static_call &&
        (prefix == nullptr ||
         (prefix->args.empty() && prefix->named == nullptr) ||
         std::ranges::contains(prefix_impls(*prefix, target), method->impl,
                               &impl_match::impl))) {
      candidates.push_back(method);
    }
  }
  if (!found.gives_way && prefix == nullptr) {
    std::erase_if(candidates, [](const method_entry *method) -> bool {
      return method->gives_way;
    });
  }
  if (candidates.size() < 2) {
    return &found;
  }

  if (function_.default_of_ != nullptr &&
      strip_refs(target) == strip_refs(function_.self_type_)) {
    const auto own = std::ranges::find(candidates, function_.default_of_,
                                       &method_entry::impl);
    if (own != candidates.end()) {
      return *own;
    }
  }

  // What each candidate takes and gives, at this receiver.
  struct reading {
    const method_entry *method = nullptr;
    std::vector<fn_param_info> params;
    type_id result = k_unknown_type;
  };
  auto readings = std::vector<reading>{};
  for (const auto *method : candidates) {
    auto block = param_subst{};
    if (method->block_type_params != nullptr) {
      match_params(method->impl_target_pattern, instance, block);
      solve_impl_value_params(*method, instance, block);
    }
    auto one =
        reading{.method = method,
                .params = signature_params(*method->decl, method->owner,
                                           /*skip_self=*/!static_call,
                                           method->block_type_params),
                .result = signature_return_type(*method->decl, method->owner,
                                                method->block_type_params)};
    for (auto &param : one.params) {
      param.type = substitute_solved(param.type, block);
    }
    one.result = substitute_solved(one.result, block);
    readings.push_back(std::move(one));
  }
  // What a parameter of the impl or the method stands for is open here, so
  // it takes anything of its shape.
  const auto fits = [&](const reading &one, type_id wanted, type_id have) {
    const auto open = session_.types_.entry(strip_refs(wanted));
    if (open.kind == type_kind::type_param_kind &&
        (impl_owns_param(*one.method->impl, strip_refs(wanted)) ||
         std::ranges::any_of(one.method->decl->type_params,
                             [&](const ast::type_param &own) -> bool {
                               return param_id(own) == strip_refs(wanted);
                             }))) {
      return true;
    }
    if (leaf_ctxt_.is_open_number(strip_refs(have))) {
      return open_number_takes(strip_refs(have), strip_refs(wanted));
    }
    return session_.types_.compatible(wanted, have) ||
           (mentions_type_param(wanted) &&
            impl_pattern_meets(*one.method->impl, strip_refs(wanted),
                               strip_refs(have)));
  };

  // The arguments first: only the ones the candidates disagree about, and
  // each is checked once, here.
  auto said = std::vector<type_id>{};
  const auto written = written_args(call);
  for (size_t i = 0; i < written.size() && readings.size() > 1; ++i) {
    const auto &arg = written[i];
    if (arg.value == nullptr || takes_type_from_use(*arg.value)) {
      continue;
    }
    const auto param_of = [&](const reading &one) -> const fn_param_info * {
      if (arg.name.has_value()) {
        const auto named =
            std::ranges::find(one.params, *arg.name, &fn_param_info::name);
        return named == one.params.end() ? nullptr : &*named;
      }
      return i < one.params.size() ? &one.params[i] : nullptr;
    };
    const auto *first = param_of(readings.front());
    if (std::ranges::all_of(readings, [&](const reading &one) -> bool {
          const auto *param = param_of(one);
          return (param == nullptr) == (first == nullptr) &&
                 (param == nullptr || param->type == first->type);
        })) {
      continue;
    }
    const auto have = infer_expr(*arg.value, k_unknown_type);
    if (have == k_error_type) {
      return std::nullopt;
    }
    replayed_exprs_.insert_or_assign(arg.value.get(), have);
    said.push_back(have);
    std::erase_if(readings, [&](const reading &one) -> bool {
      const auto *param = param_of(one);
      return param == nullptr || !fits(one, param->type, have);
    });
    // An impl that takes the argument's own type comes before one that needs
    // it converted: a `string` also passes as a `str`.
    if (readings.size() > 1 && !leaf_ctxt_.is_open_number(have)) {
      const auto exact = [&](const reading &one) -> bool {
        return strip_refs(param_of(one)->type) == strip_refs(have);
      };
      if (std::ranges::any_of(readings, exact)) {
        std::erase_if(readings,
                      [&](const reading &one) { return !exact(one); });
      }
    }
    // A number literal has its default type where nothing says otherwise, and
    // here the candidates say several things.
    if (readings.size() > 1 && leaf_ctxt_.is_open_number(have)) {
      const auto standard = default_number(have);
      const auto exact = [&](const reading &one) -> bool {
        return strip_refs(param_of(one)->type) == standard;
      };
      if (std::ranges::any_of(readings, exact)) {
        std::erase_if(readings,
                      [&](const reading &one) { return !exact(one); });
      }
    }
  }

  auto wanted = k_unknown_type;
  if (const auto expected = session_.call_expected_types_.find(&call);
      expected != session_.call_expected_types_.end()) {
    wanted = settle(expected->second);
  }
  if (readings.size() > 1 && !session_.types_.is_unknown(wanted) &&
      wanted != k_error_type) {
    std::erase_if(readings, [&](const reading &one) -> bool {
      return !fits(one, one.result, wanted);
    });
  }
  if (readings.size() == 1) {
    return readings.front().method;
  }

  // None takes the arguments, or more than one does.
  const auto shown = session_.types_.display(target);
  auto listed = std::vector<std::string>{};
  for (const auto *method : candidates) {
    auto spelled = found.impl->trait->name;
    if (const auto args = method->impl->args; !args.empty()) {
      spelled =
          display_fact(type_fact{.trait = method->impl->trait, .args = args});
    }
    listed.push_back(std::format("`{}`", spelled));
  }
  std::ranges::sort(listed);
  auto impls = std::string{};
  for (size_t i = 0; i < listed.size(); ++i) {
    impls += i == 0 ? "" : i + 1 == listed.size() ? " and " : ", ";
    impls += listed[i];
  }
  if (readings.empty()) {
    auto has = std::string{};
    for (const auto type : said) {
      has += std::format("{}`{}`", has.empty() ? "" : ", ",
                         session_.types_.display(type));
    }
    error_with_help(
        call.span,
        std::format("no `{}` of `{}` fits this call", field.field_name, shown),
        has.empty() ? std::string("none gives the type wanted here")
                    : std::format("called with {}", has),
        std::format("`{}` implements {}. Pass what one of them takes, use the "
                    "result as the type it gives, or add an `impl {}[...] for "
                    "{}`.",
                    shown, impls, found.impl->trait->name, shown));
  } else {
    error_with_help(
        call.span,
        std::format("`{}` is ambiguous on `{}`", field.field_name, shown),
        "more than one impl provides this method",
        std::format("`{}` implements {}, and neither the arguments nor the "
                    "type wanted here says which one this call means. Give "
                    "the result a type, like `let x: ... = ...`, or give an "
                    "argument one.{}",
                    shown, impls,
                    receiver == nullptr
                        ? std::string{}
                        : std::format(
                              " Or name the trait with its arguments, like "
                              "`{}`.",
                              prefixed_spelling(
                                  *found.impl->trait,
                                  candidates.front()->impl->args,
                                  field.field_name, receiver, written))));
  }
  return std::nullopt;
}

} // namespace cinder::semantic::detail
