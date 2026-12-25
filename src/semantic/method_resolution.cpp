#include "src/semantic/method_resolution.h"

#include <algorithm>

namespace cinder::semantic::detail {

auto method_resolver::mentions_param(type_id id) const -> bool {
  const auto entry = types_->entry(id);
  if (entry.kind == type_kind::type_param_kind ||
      entry.kind == type_kind::param_app_kind) {
    return true;
  }
  return std::ranges::any_of(
      entry.args, [&](type_id arg) -> bool { return mentions_param(arg); });
}

auto method_resolver::target_pattern_matches(type_id pattern,
                                             type_id concrete) const -> bool {
  if (pattern == concrete || types_->is_unknown(pattern)) {
    return true;
  }
  const auto pattern_entry = types_->entry(pattern);
  if (pattern_entry.kind == type_kind::type_param_kind ||
      pattern_entry.kind == type_kind::param_app_kind ||
      pattern_entry.kind == type_kind::ctor_ref_kind ||
      pattern_entry.kind == type_kind::symbolic_value_kind) {
    // A value-kind impl parameter embedded in the target (`buf[n]`'s `n`)
    // interns the same way `type_param_kind` does for a type parameter —
    // as a placeholder the receiver is free to instantiate however it
    // likes. This is only a candidate filter; whether the receiver's
    // actual value is one `match_value_params` can pin down
    // is decided afterward, by the call pipeline (`solve_call_callee`).
    return true;
  }
  const auto concrete_entry = types_->entry(concrete);
  if (pattern_entry.decl != concrete_entry.decl) {
    return false;
  }
  if (pattern_entry.decl == nullptr &&
      pattern_entry.name != concrete_entry.name) {
    return false;
  }
  if (pattern_entry.args.size() != concrete_entry.args.size()) {
    return false;
  }
  if (pattern_entry.kind == type_kind::ptr_kind) {
    return pattern_entry.is_mut == concrete_entry.is_mut &&
           target_pattern_matches(pattern_entry.result, concrete_entry.result);
  }
  for (size_t i = 0; i < pattern_entry.args.size(); ++i) {
    if (!target_pattern_matches(pattern_entry.args[i],
                                concrete_entry.args[i])) {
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
    if (const auto *found = resolve_declared(entry, instance, name, accepts)) {
      return {method_origin::declared, found};
    }
    return {};
  }
  // The impl or `extend` method is looked up even when the compiler defines
  // the name itself, because a caller that wants a declaration to read
  // (a static call's signature, a receiver's `deref`) is not asking which
  // one a method call would dispatch to.
  const auto *impl = resolve_builtin_impl(entry, instance, name, accepts);
  const auto *extend =
      impl == nullptr ? resolve_builtin_extend(entry, instance, name) : nullptr;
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
  if (methods == nullptr) {
    return found;
  }
  for (const auto &method : *methods) {
    if (method.impl != nullptr && method.decl->name == name &&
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
        names.push_back(method.decl->name);
      }
    }
  }
  if (const auto it = tables_->extend_by_builtin.find(entry.name);
      entry.decl == nullptr && it != tables_->extend_by_builtin.end()) {
    for (const auto &method : it->second) {
      names.push_back(method.decl->name);
    }
  }
  return names;
}

auto method_resolver::resolve_declared(const type_entry &entry,
                                       type_id instance, std::string_view name,
                                       const method_filter &accepts) const
    -> const method_entry * {
  const auto it = tables_->declared.find(entry.decl);
  if (it == tables_->declared.end()) {
    return nullptr;
  }
  // Inherent/impl-provided methods take priority over trait defaults,
  // which take priority over `extend`-block methods (the least specific).
  // Within the first group, an impl whose target names this exact
  // instantiation beats one that merely covers it generically.
  const method_entry *generic_match = nullptr;
  const method_entry *trait_fallback = nullptr;
  const method_entry *extension_fallback = nullptr;
  for (const auto &method : it->second) {
    if (method.decl->name != name) {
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
    if (method.is_extension) {
      // A block for this very instantiation (`extend cell[int32]`) comes
      // before one for every instantiation.
      if (extension_fallback == nullptr ||
          (mentions_param(extension_fallback->impl_target_pattern) &&
           !mentions_param(method.impl_target_pattern))) {
        extension_fallback = &method;
      }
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
  return trait_fallback != nullptr ? trait_fallback : extension_fallback;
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
  for (const auto &method : it->second) {
    if (method.decl->name != name || (accepts && !accepts(method))) {
      continue;
    }
    if (!types_->is_unknown(instance) &&
        !target_pattern_matches(method.impl_target_pattern, instance)) {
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

auto method_resolver::resolve_builtin_extend(const type_entry &entry,
                                             type_id instance,
                                             std::string_view name) const
    -> const method_entry * {
  const auto it = tables_->extend_by_builtin.find(entry.name);
  if (it == tables_->extend_by_builtin.end()) {
    return nullptr;
  }
  const method_entry *generic_match = nullptr;
  for (const auto &method : it->second) {
    if (method.decl->name != name ||
        (!types_->is_unknown(instance) &&
         !target_pattern_matches(method.impl_target_pattern, instance))) {
      continue;
    }
    if (!mentions_param(method.impl_target_pattern)) {
      return &method;
    }
    if (generic_match == nullptr) {
      generic_match = &method;
    }
  }
  return generic_match;
}

} // namespace cinder::semantic::detail
