#include <cstdio>
#include <cstdlib>

#include "checker.h"
#include "src/parser/ast_traversal.h"

namespace cinder::semantic::detail {

// ==========================================================================
//  Symbolic instances
//
//  A function with an unannotated parameter whose use implies no bound
//  (chapter 4) is checked once per concrete argument type. A generic function
//  that calls it has no concrete type to give: `first_of(xs)` with
//  `xs: &list[T]`. The callee is then checked once more, with the argument
//  types the template states, under what the template knows of its
//  parameters. That copy says what the call returns, and the ownership check
//  reads its summary, so the template is checked like any other.
//
//  The copy is never lowered. A mistake in it is not reported, since the
//  callee has no bounds that say what it needs: the instance for the types of
//  a real call reports it. A template that calls a copy with a mistake in it
//  is checked per instance too.
// ==========================================================================

auto checker::checking_symbolic() -> symbolic_instance * {
  if (symbolic_instances_.empty()) {
    return nullptr;
  }
  if (const auto found = symbolic_instances_.find(function_.current_template_);
      found != symbolic_instances_.end()) {
    return &found->second;
  }
  for (const auto &site :
       session_.instantiation_sites_ | std::views::reverse) {
    if (site.symbolic != nullptr) {
      return &symbolic_instances_.at(site.symbolic);
    }
  }
  return nullptr;
}

auto checker::fail_symbolic(symbolic_instance &instance, std::string_view why)
    -> void {
  static const auto trace =
      std::getenv("CINDER_IMPLICIT_BOUNDS_TRACE") != nullptr;
  if (trace && !instance.failed) {
    std::fprintf(stderr, "symbolic instance %s: %s\n",
                 instance.decl->name.c_str(), std::string(why).c_str());
  }
  instance.failed = true;
}

auto checker::wants_symbolic_instance(const pending_open_param_call &item)
    -> bool {
  const auto signature = implicit_signatures_.find(item.decl);
  if (item.caller == nullptr || item.bound.has_value() ||
      signature == implicit_signatures_.end() ||
      !signature->second.per_instance) {
    return false;
  }
  return mentions_template_param(settle(item.self_type)) ||
         own_answers_mention_template_param(item) ||
         std::ranges::any_of(item.call_params, [&](type_id type) -> bool {
           return mentions_template_param(settle(type));
         });
}

auto checker::symbolic_instance_for(const pending_open_param_call &item,
                                    const std::vector<type_id> &param_types,
                                    type_id self_type,
                                    const param_subst &block,
                                    const generic_solution &own,
                                    const type_scope &stand_ins)
    -> const ast::func_decl * {
  // A chain of copies that each ask for another ends in no copy. The types
  // are limited too: one that doubles in each copy (`(x, x)`) is out of hand
  // long before the chain is.
  static constexpr auto k_most_per_template = std::ptrdiff_t{64};
  static constexpr auto k_longest_types = std::size_t{2048};
  const auto &decl = *item.decl;
  const auto known = symbolic_instances_.find(item.caller);
  const auto in_copy = known != symbolic_instances_.end();
  const auto *root = in_copy ? known->second.root : item.caller;
  const auto *origin = in_copy ? known->second.origin : nullptr;
  const auto for_result =
      !stand_ins.empty() || (in_copy && known->second.for_result);
  // The caller's parameters are in scope as types and not as names: a `T`
  // written in the callee is not the caller's.
  auto params = stand_ins;
  if (in_copy) {
    const auto &outer = symbolic_contexts_.at(item.caller).params;
    params.insert(outer.begin(), outer.end());
  } else if (const auto own = template_abstract_params_.find(root);
             own != template_abstract_params_.end()) {
    for (const auto &[param_name, id] : own->second) {
      params.emplace(std::format("{} of the caller", param_name), id);
    }
  }
  // A value parameter of the callee's block that is one of the caller's would
  // need an answer of its own.
  if (params.empty() ||
      std::ranges::any_of(block, [&](const auto &answer) -> bool {
        const auto &entry = session_.types_.entry(settle(answer.second));
        return entry.kind == type_kind::symbolic_value_kind ||
               (entry.kind == type_kind::type_param_kind &&
                entry.is_value_param);
      })) {
    return nullptr;
  }

  auto written = mangle_type_for_instance(self_type).size();
  for (const auto type : param_types) {
    written += mangle_type_for_instance(type).size();
  }
  if (written > k_longest_types) {
    return nullptr;
  }

  auto key = std::format("{}|{}|{}|{}", static_cast<const void *>(root),
                         static_cast<const void *>(&decl), self_type,
                         for_result);
  key += own.suffix;
  for (const auto type : param_types) {
    key += std::format("|{}", type);
  }
  for (const auto &[subject, facts] : item.scoped_facts) {
    key += std::format("|facts {} {}", subject, facts.copies);
    for (const auto &fact : facts.traits) {
      key += std::format(" {}", static_cast<const void *>(fact.trait));
      for (const auto arg : fact.args) {
        key += std::format(",{}", arg);
      }
    }
    for (const auto member : facts.domain.value_or(type_domain{})) {
      key += std::format(" ={}", member);
    }
  }
  for (const auto &[subject, domain] : item.scoped_domains) {
    key += std::format("|domain {}", subject);
    for (const auto member : domain) {
      key += std::format(" {}", member);
    }
  }
  if (const auto found = symbolic_instance_cache_.find(key);
      found != symbolic_instance_cache_.end()) {
    return found->second;
  }
  const auto made = std::ranges::count_if(
      symbolic_instances_, [&](const auto &one) -> bool {
        return for_result ? origin != nullptr && one.second.origin == origin
                          : one.second.root == root && !one.second.for_result;
      });
  if (made >= k_most_per_template) {
    return nullptr;
  }

  // Named for the template too: the same types can stand for something else
  // where other facts are known.
  const auto name = std::format("{}$in${}${}", decl.name,
                                root != nullptr ? root->name : "",
                                symbolic_instances_.size());
  auto cloned = clone_for_instance(decl, item.owner, item.decl_file, name,
                                   &param_types);
  if (!cloned.has_value()) {
    return nullptr;
  }
  const auto *instance = cloned->decl;
  symbolic_instance_cache_.emplace(std::move(key), instance);

  auto record = symbolic_instance{
      .decl = instance,
      .owner_module = item.owner->module_name,
      .root = root,
      .for_result = for_result,
      .origin = origin != nullptr ? origin : instance};
  for (const auto &[subject, facts] : item.scoped_facts) {
    if (facts.copies) {
      record.copy_params.push_back(subject);
    }
    if (facts.domain.has_value()) {
      record.domains.push_back({.param = subject, .members = *facts.domain});
    }
  }
  for (const auto &[subject, domain] : item.scoped_domains) {
    record.domains.push_back({.param = subject, .members = domain});
  }
  symbolic_instances_.emplace(instance, std::move(record));
  symbolic_contexts_.emplace(instance,
                             symbolic_context{.facts = item.scoped_facts,
                                              .domains = item.scoped_domains,
                                              .params = params});

  auto sites = item.sites;
  sites.push_back(instantiation_frame{.call_span = item.call->span,
                                      .call_file = item.file,
                                      .instance_name = name,
                                      .symbolic = instance});
  auto fixed = std::optional<type_scope>{};
  if (item.method.has_value()) {
    fixed = item.method->fixed_type_params;
    fixed->merge(bindings_by_name(block));
  }
  auto solution = own;
  if (item.block_generic) {
    carry_impl_value_slots(*item.method, block, solution);
  }
  instances_.request(pending_instance{
      .instance = instance,
      .tmpl = &decl,
      .owner = item.owner,
      .decl_file = item.decl_file,
      .solution = std::move(solution),
      .fixed_type_params = std::move(fixed),
      .self_type = self_type,
      .block_type_params =
          item.method.has_value() ? item.method->block_type_params : nullptr,
      .sites = std::move(sites),
      .enclosing_type_params = {std::move(params)},
      .clone_pairs = std::move(cloned->pairs),
      .open_params = true,
      .symbolic = true});
  return instance;
}

auto checker::stand_in_for(type_id leaf, std::size_t index)
    -> std::optional<type_id> {
  const auto *meta = leaf_ctxt_.meta(leaf_ctxt_.find(leaf));
  auto category = std::string_view{};
  switch (meta != nullptr ? meta->sort : infer::meta_sort::value_sort) {
  case infer::meta_sort::type_sort:
    break;
  case infer::meta_sort::number_sort:
    category = "numeric";
    break;
  case infer::meta_sort::float_sort:
    category = "float";
    break;
  case infer::meta_sort::ctor_sort:
  case infer::meta_sort::value_sort:
    return std::nullopt;
  }
  const auto *concept_decl =
      category.empty() ? nullptr : standard_concept(category);
  if (!category.empty() && concept_decl == nullptr) {
    return std::nullopt;
  }
  const auto key = std::format("{}|{}", index, category);
  if (const auto found = stand_in_params_.find(key);
      found != stand_in_params_.end()) {
    return found->second;
  }
  auto &decl = implicit_type_param_decls_.emplace_back();
  decl.name = std::format("open type {}", key);
  const auto param = session_.types_.type_param(decl.name, 0, &decl);
  stand_in_params_.emplace(key, param);
  if (concept_decl != nullptr) {
    add_concept_facts(param, *concept_decl, {}, fact_reach::everywhere);
  }
  return param;
}

auto checker::state_open_result(const pending_open_param_call &item) -> bool {
  const auto &decl = *item.decl;
  const auto signature = implicit_signatures_.find(&decl);
  if (item.bound.has_value() || signature == implicit_signatures_.end() ||
      !signature->second.per_instance) {
    return false;
  }
  auto to_stand_in = param_subst{};
  auto to_leaf = param_subst{};
  auto scope = type_scope{};
  auto possible = true;
  const auto close = [&](type_id type) -> type_id {
    if (type == k_unknown_type) {
      return type;
    }
    type = settle(type);
    // A body can do nothing with a value nothing is known of.
    if (is_open_value(strip_refs(type))) {
      possible = false;
      return type;
    }
    auto vars = std::vector<type_id>{};
    auto seen = std::unordered_set<type_id>{};
    collect_type_vars(type, vars, seen);
    for (const auto var : vars) {
      if (to_stand_in.contains(var)) {
        continue;
      }
      const auto param = stand_in_for(var, to_stand_in.size());
      if (!param.has_value()) {
        possible = false;
        return type;
      }
      to_stand_in.emplace(var, *param);
      to_leaf.emplace(*param, var);
      scope.emplace(session_.types_.entry(*param).name, *param);
    }
    return substitute_solved(type, to_stand_in);
  };
  auto closed = item;
  closed.self_type = close(item.self_type);
  auto types = std::vector<type_id>(decl.params.size(), k_unknown_type);
  for (std::size_t i = 0; i < types.size() && i < item.call_params.size();
       ++i) {
    if (decl.params[i].type_annotation == nullptr) {
      types[i] = closed.call_params[i] = close(item.call_params[i]);
    }
  }
  for (auto &[name, type] : closed.own.type_slots) {
    type = close(type);
  }
  const auto own =
      possible ? map_solution(
                     decl, closed.own,
                     [&](type_id type) -> type_id { return settle(type); },
                     /*allow_params=*/true)
               : std::nullopt;
  if (!own.has_value() || scope.empty()) {
    return false;
  }
  const auto *instance = symbolic_instance_for(
      closed, types, closed.self_type, open_call_block_bindings(closed), *own,
      scope);
  if (instance == nullptr) {
    return false;
  }
  make_instance_now(*instance);
  const auto result = inferred_returns_.find(instance);
  if (!symbolic_instances_.at(instance).usable() ||
      result == inferred_returns_.end() || is_absent(result->second) ||
      mentions_type_var(settle(result->second))) {
    return false;
  }
  return leaf_engine_
      .unify(item.result_leaf,
             substitute_solved(settle(result->second), to_leaf),
             infer::k_no_cause)
      .has_value();
}

auto checker::settle_symbolic_calls() -> void {
  const auto usable = [&](const ast::call_expr &call) -> bool {
    const auto found = symbolic_calls_.find(&call);
    return found != symbolic_calls_.end() &&
           symbolic_instances_.at(found->second.decl).usable();
  };
  // The calls in `body` that only a symbolic instance can answer.
  const auto all_usable = [&](const ast::func_decl &body) -> bool {
    auto missing = false;
    ast::walk(body, [&](const ast::node &node) -> bool {
      const auto *call = ast::as<const ast::call_expr>(&node);
      const auto callee = call != nullptr
                              ? session_.resolved_callees_.find(call)
                              : session_.resolved_callees_.end();
      if (callee != session_.resolved_callees_.end()) {
        const auto signature = implicit_signatures_.find(callee->second.decl);
        missing = missing || (signature != implicit_signatures_.end() &&
                              signature->second.per_instance && !usable(*call));
      }
      return !missing;
    });
    return !missing;
  };
  for (auto changed = true; changed;) {
    changed = false;
    for (auto &[decl, one] : symbolic_instances_) {
      if (one.usable() && !all_usable(*decl)) {
        fail_symbolic(one, "a call in it has no symbolic instance");
        changed = true;
      }
    }
  }
  for (const auto &[call, record] : symbolic_calls_) {
    if (symbolic_instances_.at(record.decl).usable()) {
      session_.resolved_callees_.insert_or_assign(call, record);
    }
  }
}

} // namespace cinder::semantic::detail
