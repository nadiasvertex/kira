#include "checker.h"

// ==========================================================================
//  Loops that mean the same in every module
//
//  A `for` finds `iter`, `iter_mut`, `into_iter` and `next` by name, and only
//  those that the code around it may call. Where a type can be looped over in
//  two ways and one of them is not there for every module, the same loop would
//  give other values here than there. The declaration that causes it is an
//  error (ch. 48), so that a loop never has to choose.
//
//  A declaration with no other way beside it is fine: a loop where it is not
//  visible is an error at the loop.
// ==========================================================================

namespace cinder::semantic::detail {

namespace {

constexpr auto k_loop_names = std::array<std::string_view, 4>{
    "iter", "iter_mut", "into_iter", "next"};

} // namespace

auto checker::loop_way_of(type_id type, loop_over over, bool everywhere)
    -> std::optional<loop_way> {
  const auto to_way = [](const iterator_loop_dispatch &route) -> loop_way {
    return route.adapter_decl != nullptr
               ? loop_way{.first = route.adapter_decl,
                          .next = route.decl,
                          .module_name = route.adapter_owner_module}
               : loop_way{.first = route.decl,
                          .module_name = route.owner_module};
  };
  const auto is_mut = over == loop_over::lent_mut || over == loop_over::ref_mut;
  if (over == loop_over::lent || over == loop_over::lent_mut) {
    if (const auto borrowed =
            try_resolve_iter_borrow(type, is_mut, nullptr, everywhere)) {
      return to_way(*borrowed);
    }
  }
  const auto into =
      try_resolve_into_iterator(type, nullptr, k_unknown_type, everywhere);
  if (into.has_value()) {
    if (over == loop_over::value) {
      return to_way(*into);
    }
    if (const auto lent = lent_loop(type, nullptr, everywhere)) {
      return to_way(*lent);
    }
    switch (declared_receiver(*into->adapter_decl)) {
    case receiver_mode::exclusive:
      return is_mut ? std::optional(to_way(*into)) : std::nullopt;
    case receiver_mode::consuming: {
      // `pick[T]` is `copy` for some `T`.
      auto visiting = std::unordered_set<type_id>{};
      return copies_when(
                 type, [](type_id) -> bool { return true; }, visiting)
                 ? std::optional(to_way(*into))
                 : std::nullopt;
    }
    default:
      return to_way(*into);
    }
  }
  if (const auto own =
          try_resolve_iterator(type, nullptr, k_unknown_type, everywhere)) {
    return over == loop_over::value || is_mut ? std::optional(to_way(*own))
                                              : std::nullopt;
  }
  const auto &entry = session_.types_.entry(type);
  const auto counted =
      entry.kind == type_kind::array_kind || session_.types_.is_str(type) ||
      session_.types_.is_view(type) || range_element_type(type).has_value() ||
      (entry.kind == type_kind::builtin_generic_kind &&
       (entry.name == "option" || entry.name == "generator"));
  return counted ? std::optional(loop_way{}) : std::nullopt;
}

auto checker::loop_targets(type_id target) -> std::vector<type_id> {
  build_method_table();
  auto targets = std::vector<type_id>{target};
  const auto &entry = session_.types_.entry(target);
  const auto add = [&](const std::deque<method_entry> &methods) -> void {
    for (const auto &method : methods) {
      if (std::ranges::contains(k_loop_names, method.decl->name) &&
          method.impl_target_pattern != k_unknown_type &&
          !std::ranges::contains(targets, method.impl_target_pattern) &&
          method_lookup().target_pattern_matches(target,
                                                 method.impl_target_pattern)) {
        targets.push_back(method.impl_target_pattern);
      }
    }
  };
  const auto &tables = cache_.method_tables_;
  if (entry.decl != nullptr) {
    if (const auto found = tables.declared.find(entry.decl);
        found != tables.declared.end()) {
      add(found->second);
    }
    return targets;
  }
  for (const auto *table : {&tables.extend_by_builtin, &tables.impl_by_builtin}) {
    if (const auto found = table->find(entry.name); found != table->end()) {
      add(found->second);
    }
  }
  return targets;
}

auto checker::check_loop_name(const ast::func_decl &decl, type_id target)
    -> void {
  if (!std::ranges::contains(k_loop_names, decl.name) ||
      session_.types_.is_unknown(target) || target == k_error_type) {
    return;
  }
  struct difference {
    type_id type;
    loop_over over;
    loop_way here;
    loop_way elsewhere;
  };
  auto found = std::optional<difference>{};
  for (const auto type : loop_targets(target)) {
    for (const auto over : {loop_over::value, loop_over::lent,
                            loop_over::lent_mut, loop_over::ref,
                            loop_over::ref_mut}) {
      const auto here = loop_way_of(type, over, /*everywhere=*/false);
      if (found.has_value() || !here.has_value() || here->first != &decl) {
        continue;
      }
      const auto elsewhere = loop_way_of(type, over, /*everywhere=*/true);
      if (elsewhere.has_value() && elsewhere->first != &decl) {
        found = difference{.type = type,
                           .over = over,
                           .here = *here,
                           .elsewhere = *elsewhere};
      }
    }
  }
  if (!found.has_value()) {
    return;
  }

  const auto type = session_.types_.display(found->type);
  const auto looped = [&] -> std::string {
    switch (found->over) {
    case loop_over::value:
      return std::format("`{}`", type);
    case loop_over::lent:
    case loop_over::ref:
      return std::format("`&{}`", type);
    default:
      return std::format("`&mut {}`", type);
    }
  }();
  const auto is_method = declared_receiver(decl) != receiver_mode::none;
  const auto is_pub = decl.visibility == ast::visibility::pub;
  const auto &entry = session_.types_.entry(target);
  const auto beside_type = entry.decl != nullptr &&
                           entry.module_name == file_.module_->module_name;
  // The iterator that a `pub` method gives can have a private `next`.
  const auto by_next = is_method && is_pub && beside_type &&
                       found->here.next != nullptr;
  const auto some_modules =
      is_pub ? std::string("only this module and those that `use` it")
      : decl.visibility == ast::visibility::file
          ? std::string("only this file")
          : std::format("only module `{}`", file_.module_->module_name);

  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("`{}` would make a loop over {} mean different things in "
                  "different modules",
                  decl.name, looped),
      file_.file_id_);
  diag.with_label(
      decl.span,
      by_next ? std::format("the iterator it gives has a `next` that only "
                            "some modules can call")
              : std::format("{} can call this", some_modules));
  const auto rest =
      found->elsewhere.first == nullptr
          ? std::string("goes through the elements directly")
      : declared_receiver(*found->elsewhere.first) ==
                  receiver_mode::consuming &&
              found->over != loop_over::value
          ? std::format("copies the `{}` and calls `{}` on the copy", type,
                        found->elsewhere.first->name)
      : found->elsewhere.first->name == decl.name
          ? std::format("calls the `{}` of module `{}`", decl.name,
                        found->elsewhere.module_name)
          : std::format("calls `{}`", found->elsewhere.first->name);
  diag.with_note(std::format(
      "a loop calls `{}` by its name. Where a loop cannot call this one, it {}, "
      "so the same loop could give other values there",
      decl.name, rest));
  const auto other_name =
      std::string("give it another name, which a loop does not look for");
  if (by_next) {
    diag.with_help(std::format("Mark that `next` `pub`, or {}.", other_name));
  } else if (is_method && beside_type) {
    diag.with_help(std::format(
        "Mark `{}` `pub`, so that every loop calls it, or {}.", decl.name,
        other_name));
  } else if (entry.decl != nullptr && entry.kind != type_kind::type_param_kind &&
             !in_standard_library(entry.module_name)) {
    diag.with_help(std::format(
        "Make it a `pub` method `{}` in an `extend` block in module `{}`, "
        "which declares the type, so that every loop calls it. Or {}.",
        decl.name, entry.module_name, other_name));
  } else {
    diag.with_help(std::format("G{}.", other_name.substr(1)));
  }
  emit_diag(diag);
  mark_error();
}

auto checker::check_loop_function(const ast::func_decl &decl) -> void {
  if ((decl.name != "iter" && decl.name != "iter_mut") ||
      decl.params.empty() || file_.module_ == nullptr ||
      in_standard_library(file_.module_->module_name)) {
    return;
  }
  const auto params =
      signature_params(decl, file_.module_, /*skip_self=*/false);
  if (params.empty()) {
    return;
  }
  const auto &param = session_.types_.entry(params.front().type);
  if (param.kind == type_kind::ref_kind &&
      param.is_mut == (decl.name == "iter_mut")) {
    auto operand = strip_refs(param.result);
    // `iter[C](c: &C)` takes every collection, a list among them.
    if (is_blanket_target(operand)) {
      operand = resolve_list_type(operand);
    }
    check_loop_name(decl, operand);
  }
}

} // namespace cinder::semantic::detail
