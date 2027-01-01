#include "src/semantic/method_resolution.h"

#include <algorithm>
#include <utility>

namespace cinder::semantic::detail {

namespace {

/// Whether `type_entry::result` is a part of a type of this kind; elsewhere
/// it is unused, or not a type a pattern matches.
auto has_component(type_kind kind) -> bool {
  return kind == type_kind::fn_kind || kind == type_kind::ref_kind ||
         kind == type_kind::ptr_kind || kind == type_kind::array_kind;
}

} // namespace

auto method_resolver::mentions_param(type_id id) const -> bool {
  const auto entry = types_->entry(id);
  if (entry.kind == type_kind::type_param_kind ||
      entry.kind == type_kind::param_app_kind) {
    return true;
  }
  return (has_component(entry.kind) && mentions_param(entry.result)) ||
         std::ranges::any_of(entry.args, [&](type_id arg) -> bool {
           return mentions_param(arg);
         });
}

auto method_resolver::mentions_open(type_id id) const -> bool {
  const auto &entry = types_->entry(id);
  return entry.kind == type_kind::type_var_kind || types_->is_unknown(id) ||
         (has_component(entry.kind) && mentions_open(entry.result)) ||
         std::ranges::any_of(
             entry.args, [&](type_id arg) -> bool { return mentions_open(arg); });
}

auto method_resolver::target_pattern_matches(type_id pattern,
                                             type_id concrete) const -> bool {
  auto matched = matched_params{};
  return pattern_matches(pattern, concrete, matched);
}

auto method_resolver::pattern_matches(type_id pattern, type_id concrete,
                                      matched_params &matched) const -> bool {
  if ((types_->is_unknown(pattern) &&
       types_->entry(pattern).kind != type_kind::param_app_kind) ||
      (pattern == concrete && !mentions_param(pattern))) {
    return true;
  }
  const auto &pattern_entry = types_->entry(pattern);
  const auto &concrete_entry = types_->entry(concrete);
  switch (pattern_entry.kind) {
  case type_kind::ctor_ref_kind:
    return true;
  case type_kind::type_param_kind: {
    if (pattern_entry.trait != nullptr) {
      return true; // `I.item` says nothing about `I`.
    }
    // A parameter met again stands for the same type: `own[A, A]` is no
    // `own[int32, str]`. Two types still open can become the same one.
    const auto [known, added] = matched.types.try_emplace(pattern, concrete);
    return added || known->second == concrete || mentions_open(concrete) ||
           mentions_open(known->second);
  }
  case type_kind::param_app_kind: {
    // `F[A]` is any type made with arguments; which constructor is the
    // checker's to solve.
    const auto applied =
        concrete_entry.kind == type_kind::param_app_kind ||
        concrete_entry.kind == type_kind::builtin_generic_kind ||
        concrete_entry.kind == type_kind::struct_kind ||
        concrete_entry.kind == type_kind::sum_kind;
    if (!applied || concrete_entry.args.size() != pattern_entry.args.size()) {
      return false;
    }
    break;
  }
  case type_kind::symbolic_value_kind: {
    // `buf[n]`, `buf[n + 1]`: the receiver's number has to be one of them.
    // With more parameters than one, the call decides (`solve_call_callee`).
    if (concrete_entry.kind != type_kind::const_value_kind ||
        pattern_entry.value.terms.size() != 1) {
      return true;
    }
    const auto &term = pattern_entry.value.terms.front();
    const auto rest =
        concrete_entry.value.constant - pattern_entry.value.constant;
    if (term.coeff == 0 || rest % term.coeff != 0) {
      return false;
    }
    const auto solved = rest / term.coeff;
    if (solved < 0 &&
        types_->entry(pattern_entry.result).name.starts_with("u")) {
      return false;
    }
    const auto [known, added] = matched.values.try_emplace(term.var, solved);
    return added || known->second == solved;
  }
  default:
    if (pattern_entry.decl != concrete_entry.decl ||
        (pattern_entry.decl == nullptr &&
         pattern_entry.name != concrete_entry.name) ||
        pattern_entry.args.size() != concrete_entry.args.size()) {
      return false;
    }
    break;
  }
  if (pattern_entry.kind == type_kind::ptr_kind &&
      pattern_entry.is_mut != concrete_entry.is_mut) {
    return false;
  }
  if (has_component(pattern_entry.kind) &&
      !pattern_matches(pattern_entry.result, concrete_entry.result, matched)) {
    return false;
  }
  for (size_t i = 0; i < pattern_entry.args.size(); ++i) {
    if (!pattern_matches(pattern_entry.args[i], concrete_entry.args[i],
                         matched)) {
      return false;
    }
  }
  return true;
}

auto method_resolver::resolve(type_id receiver, std::string_view name,
                              const method_filter &accepts) const
    -> method_resolution {
  return resolve(types_->entry(receiver), receiver, name, accepts);
}

auto method_resolver::resolve(const type_entry &entry, type_id instance,
                              std::string_view name,
                              const method_filter &accepts) const
    -> method_resolution {
  if (entry.decl != nullptr) {
    const auto *found = resolve_declared(entry, instance, name, accepts);
    if (found == nullptr || (found->gives_way && accepts == nullptr)) {
      const auto *blanket = resolve_blanket(instance, name, accepts);
      found = blanket != nullptr ? blanket : found;
    }
    return found != nullptr ? method_resolution{method_origin::declared, found}
                            : method_resolution{};
  }
  // The impl or `extend` method is looked up even when the compiler defines
  // the name itself, because a caller that wants a declaration to read
  // (a static call's signature, a receiver's `deref`) is not asking which
  // one a method call would dispatch to.
  const auto *impl = resolve_builtin_impl(entry, instance, name, accepts);
  // One that gives way is put aside until everything else was looked at. When
  // `accepts` names the impl wanted, there is nothing else.
  const auto *last = impl != nullptr && impl->gives_way && accepts == nullptr
                         ? std::exchange(impl, nullptr)
                         : nullptr;
  const auto *extend =
      impl == nullptr ? resolve_extension(entry, instance, name, accepts)
                      : nullptr;
  // `accepts` picks an impl, and an `extend` block's method is of none.
  if (impl == nullptr && (extend == nullptr || accepts != nullptr) &&
      entry.kind != type_kind::unknown_kind &&
      entry.kind != type_kind::error_kind &&
      entry.kind != type_kind::type_var_kind) {
    impl = resolve_blanket(instance, name, accepts);
  }
  if (impl == nullptr && extend == nullptr) {
    impl = last;
  }
  const auto *declared = impl != nullptr ? impl : extend;
  if (has_inherent_ != nullptr && has_inherent_(entry, name)) {
    return {method_origin::builtin_inherent, declared};
  }
  if (impl != nullptr) {
    return {method_origin::builtin_impl, impl};
  }
  if (extend != nullptr) {
    return {method_origin::builtin_extend, extend};
  }
  return {};
}

auto method_resolver::is_named(const method_entry &method,
                               std::string_view name) -> bool {
  return method.decl->name == name &&
         (method.impl == nullptr || !method.impl->withdrawn);
}

auto method_resolver::trait_methods(const type_entry &entry, type_id instance,
                                    std::string_view name) const
    -> std::vector<const method_entry *> {
  const std::deque<method_entry> *methods = nullptr;
  if (entry.decl != nullptr) {
    const auto it = tables_->declared.find(entry.decl);
    methods = it == tables_->declared.end() ? nullptr : &it->second;
  } else {
    const auto it = tables_->impl_by_builtin.find(entry.name);
    methods = it == tables_->impl_by_builtin.end() ? nullptr : &it->second;
  }
  auto found = std::vector<const method_entry *>{};
  for (const auto &method : tables_->blanket) {
    if (method.decl->name == name &&
        blanket_applies(method, instance)) {
      found.push_back(&method);
    }
  }
  if (methods == nullptr) {
    return found;
  }
  for (const auto &method : *methods) {
    if (method.impl != nullptr && is_named(method, name) &&
        (types_->is_unknown(instance) ||
         target_pattern_matches(method.impl_target_pattern, instance))) {
      found.push_back(&method);
    }
  }
  return found;
}

auto method_resolver::declared_names(const type_entry &entry) const
    -> std::vector<std::string> {
  auto names = std::vector<std::string>{};
  if (entry.decl != nullptr) {
    if (const auto it = tables_->declared.find(entry.decl);
        it != tables_->declared.end()) {
      for (const auto &method : it->second) {
        if (!method.is_extension) {
          names.push_back(method.decl->name);
        }
      }
    }
  }
  for (const auto *method : extensions(entry, k_unknown_type, {})) {
    if (distance(*method).has_value()) {
      names.push_back(method->decl->name);
    }
  }
  return names;
}

auto method_resolver::blanket_applies(const method_entry &method,
                                      type_id instance) const -> bool {
  // A type nothing says yet has no method, so that its call waits; one with
  // only its declaration known has every blanket method.
  if (types_->is_unknown(instance)) {
    return types_->entry(instance).kind == type_kind::unknown_kind;
  }
  return instance != k_error_type &&
         target_pattern_matches(method.impl_target_pattern, instance) &&
         (serves_ == nullptr || serves_(method, instance));
}

auto method_resolver::resolve_blanket(type_id instance, std::string_view name,
                                      const method_filter &accepts) const
    -> const method_entry * {
  const method_entry *trait_fallback = nullptr;
  for (const auto &method : tables_->blanket) {
    if (method.decl->name != name || (accepts && !accepts(method)) ||
        !blanket_applies(method, instance)) {
      continue;
    }
    if (method.from_trait == nullptr) {
      return &method;
    }
    if (trait_fallback == nullptr) {
      trait_fallback = &method;
    }
  }
  return trait_fallback;
}

auto method_resolver::resolve_declared(const type_entry &entry,
                                       type_id instance, std::string_view name,
                                       const method_filter &accepts) const
    -> const method_entry * {
  const auto it = tables_->declared.find(entry.decl);
  if (it == tables_->declared.end()) {
    return nullptr;
  }
  // Impl-provided methods take priority over trait defaults,
  // which take priority over `extend`-block methods (the least specific).
  // Within the first group, an impl whose target names this exact
  // instantiation beats one that merely covers it generically.
  const method_entry *generic_match = nullptr;
  const method_entry *trait_fallback = nullptr;
  const method_entry *last = nullptr;
  for (const auto &method : it->second) {
    if (method.is_extension || !is_named(method, name)) {
      continue;
    }
    if (accepts && !accepts(method)) {
      continue;
    }
    const auto applies =
        types_->is_unknown(instance) ||
        target_pattern_matches(method.impl_target_pattern, instance);
    if (!applies) {
      continue;
    }
    if (method.gives_way) {
      last = last == nullptr ? &method : last;
      continue;
    }
    if (method.from_trait == nullptr) {
      if (!mentions_param(method.impl_target_pattern)) {
        return &method;
      }
      if (generic_match == nullptr) {
        generic_match = &method;
      }
      continue;
    }
    if (trait_fallback == nullptr) {
      trait_fallback = &method;
    }
  }
  if (generic_match != nullptr) {
    return generic_match;
  }
  if (trait_fallback != nullptr) {
    return trait_fallback;
  }
  const auto *extend = resolve_extension(entry, instance, name, accepts);
  return extend != nullptr ? extend : last;
}

/// An impl-written method wins over a copied trait default, the same
/// priority rule as `resolve_declared`.
///
/// Every tuple shares the table name `tuple`, so `impl[A, B] eq for (A, B)`
/// and `impl[A, B, C] eq for (A, B, C)` sit side by side, and a receiver
/// takes only an impl whose target has its shape. An impl on a bare
/// constructor (`impl monad for option`) has no shape to compare and
/// covers every application.
auto method_resolver::resolve_builtin_impl(const type_entry &entry,
                                           type_id instance,
                                           std::string_view name,
                                           const method_filter &accepts) const
    -> const method_entry * {
  const auto it = tables_->impl_by_builtin.find(entry.name);
  if (it == tables_->impl_by_builtin.end()) {
    return nullptr;
  }
  const method_entry *trait_fallback = nullptr;
  const method_entry *last = nullptr;
  for (const auto &method : it->second) {
    if (!is_named(method, name) || (accepts && !accepts(method))) {
      continue;
    }
    if (!types_->is_unknown(instance) &&
        !target_pattern_matches(method.impl_target_pattern, instance)) {
      continue;
    }
    if (method.gives_way) {
      last = last == nullptr ? &method : last;
      continue;
    }
    if (method.from_trait == nullptr) {
      return &method;
    }
    if (trait_fallback == nullptr) {
      trait_fallback = &method;
    }
  }
  return trait_fallback != nullptr ? trait_fallback : last;
}

auto method_resolver::constructor_method(std::string_view constructor,
                                         std::string_view name) const
    -> const method_entry * {
  const auto it = tables_->impl_by_builtin.find(std::string(constructor));
  if (it == tables_->impl_by_builtin.end()) {
    return nullptr;
  }
  const method_entry *trait_fallback = nullptr;
  for (const auto &method : it->second) {
    if (method.decl->name != name) {
      continue;
    }
    if (method.from_trait == nullptr) {
      return &method;
    }
    if (trait_fallback == nullptr) {
      trait_fallback = &method;
    }
  }
  return trait_fallback;
}

auto method_resolver::extensions(const type_entry &entry, type_id instance,
                                 std::string_view name) const
    -> std::vector<const method_entry *> {
  const std::deque<method_entry> *methods = nullptr;
  if (entry.decl != nullptr) {
    const auto it = tables_->declared.find(entry.decl);
    methods = it != tables_->declared.end() ? &it->second : nullptr;
  } else {
    const auto it = tables_->extend_by_builtin.find(entry.name);
    methods = it != tables_->extend_by_builtin.end() ? &it->second : nullptr;
  }
  auto found = std::vector<const method_entry *>{};
  if (methods == nullptr) {
    return found;
  }
  for (const auto &method : *methods) {
    if (method.is_extension && (name.empty() || method.decl->name == name) &&
        (types_->is_unknown(instance) ||
         target_pattern_matches(method.impl_target_pattern, instance))) {
      found.push_back(&method);
    }
  }
  return found;
}

auto method_resolver::distance(const method_entry &method) const
    -> std::optional<int> {
  return distance_ != nullptr ? distance_(method) : std::optional{0};
}

auto method_resolver::rank_of(const method_entry &method,
                              const method_filter &accepts) const
    -> std::optional<extension_rank> {
  if (accepts) {
    return accepts(method) ? std::optional{extension_rank{
                                 0, mentions_param(method.impl_target_pattern)}}
                           : std::nullopt;
  }
  const auto away = distance(method);
  return away.has_value() ? std::optional{extension_rank{
                                *away,
                                mentions_param(method.impl_target_pattern)}}
                          : std::nullopt;
}

auto method_resolver::resolve_extension(const type_entry &entry,
                                        type_id instance, std::string_view name,
                                        const method_filter &accepts) const
    -> const method_entry * {
  const method_entry *best = nullptr;
  auto best_rank = std::optional<extension_rank>{};
  for (const auto *method : extensions(entry, instance, name)) {
    const auto rank = rank_of(*method, accepts);
    if (rank.has_value() && (best == nullptr || *rank < *best_rank)) {
      best = method;
      best_rank = rank;
    }
  }
  return best;
}

auto method_resolver::rival_extension(type_id receiver,
                                      const method_entry &chosen) const
    -> const method_entry * {
  const auto rank = rank_of(chosen, {});
  if (!chosen.is_extension || !rank.has_value()) {
    return nullptr;
  }
  for (const auto *method :
       extensions(types_->entry(receiver), receiver, chosen.decl->name)) {
    if (method->owner != chosen.owner && rank_of(*method, {}) == rank) {
      return method;
    }
  }
  return nullptr;
}

auto method_resolver::hidden_extension(const type_entry &entry,
                                       type_id instance,
                                       std::string_view name) const
    -> const method_entry * {
  const method_entry *found = nullptr;
  for (const auto *method : extensions(entry, instance, name)) {
    if (!distance(*method).has_value() &&
        method->decl->visibility == ast::visibility::pub &&
        (found == nullptr ||
         method->owner->module_name < found->owner->module_name)) {
      found = method;
    }
  }
  return found;
}

} // namespace cinder::semantic::detail
