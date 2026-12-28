#include "checker.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <ranges>
#include <utility>

namespace cinder::semantic::detail {

// ==========================================================================
//  Types that never end
//
//  A type may name itself in its own members, as a tree does, and most do so
//  through a `list`. Two forms have no end. A type that stores a value of
//  itself (`type a = { b: a }`) has no finite size. A generic type that names
//  itself with an argument that grows (`type g[T] = { v: list[g[g[T]]] }`)
//  needs another type for each one it makes, whether or not it stores one.
//
//  Both are found from the declarations, before any body is checked, and the
//  member at fault then reads as an error type (`endless_members_`), so
//  nothing later follows it. What only shows once a type is given its
//  arguments (`S.item`, `F[A]`) is found in the types a program uses, by
//  `report_infinite_values` and by the limit on how deep a member's type nests.
// ==========================================================================

/// One member of a struct or sum declaration, as written, and its type in one
/// instance.
struct checker::written_member {
  const ast::type_expr *written = nullptr;
  std::string name; ///< `v`, or `@some` for a payload.
  type_id type = k_unknown_type;
};

/// A mention of a parameter of one type in an argument given to another.
struct checker::argument_flow {
  type_id from = k_unknown_type; ///< The parameter mentioned.
  type_id to = k_unknown_type;   ///< The parameter the argument is for.
  /// Whether the argument is more than the parameter alone, so that following
  /// the flow makes a new type each time around.
  bool grows = false;
  type_id application = k_unknown_type; ///< The type the argument is given to.
  const ast::type_expr *written = nullptr;
  std::size_t declaration = 0; ///< Its place among the declarations.
};

auto checker::members_as_written(type_id id) -> std::vector<written_member> {
  const auto entry = session_.types_.entry(id); // copy: resolving may intern
  auto out = std::vector<written_member>{};
  if (const auto *fields = struct_fields_of(entry)) {
    for (const auto &field : *fields) {
      out.push_back(
          {.written = field.type.get(),
           .name = field.name,
           .type =
               struct_field_type(entry, field.name).value_or(k_unknown_type)});
    }
  }
  if (const auto *variants = sum_variants_of(entry)) {
    for (const auto &variant : *variants) {
      const auto payload = variant_payload_types(entry, variant);
      for (std::size_t i = 0; i < payload.size(); ++i) {
        out.push_back({.written = variant.payload_types[i].get(),
                       .name = "@" + variant.name,
                       .type = payload[i]});
      }
    }
  }
  return out;
}

auto checker::resolve_members_from(std::size_t first) -> void {
  for (auto raw = first; raw < session_.types_.count(); ++raw) {
    static_cast<void>(members_as_written(static_cast<type_id>(raw)));
  }
}

auto checker::stored_in(type_id id) -> std::vector<type_id> {
  const auto entry = session_.types_.entry(id); // copy: resolving may intern
  switch (entry.kind) {
  case type_kind::tuple_kind:
    return entry.args;
  case type_kind::array_kind:
  case type_kind::refinement_kind:
    return {entry.result};
  case type_kind::builtin_generic_kind:
    if (entry.name == "option" || entry.name == "result") {
      return entry.args;
    }
    return entry.name == "uninit" && !entry.args.empty()
               ? std::vector<type_id>{entry.args.front()}
               : std::vector<type_id>{};
  case type_kind::struct_kind:
  case type_kind::sum_kind: {
    auto out = std::vector<type_id>{};
    for (const auto &member : members_as_written(id)) {
      out.push_back(member.type);
    }
    return out;
  }
  default:
    return {}; // A scalar, or an address of something kept elsewhere.
  }
}

auto checker::declared_types() -> std::vector<declared_type> {
  auto out = std::vector<declared_type>{};
  for (const auto &[name, module] : index_.modules) {
    for (const auto &[type_name, ref] : module.types) {
      if (ref.decl != nullptr && !ref.decl->has_error &&
          ref.decl->definition != nullptr &&
          (ref.decl->definition->kind == ast::node_kind::struct_type_def ||
           ref.decl->definition->kind == ast::node_kind::sum_type_def)) {
        out.push_back({.decl = ref.decl, .module = name, .file = ref.file_id});
      }
    }
  }
  // The index is unordered; reports follow the source.
  std::ranges::sort(out, {}, [](const declared_type &type) {
    return std::tuple{type.file, type.decl->span.start, type.module};
  });
  for (auto &type : out) {
    auto args = std::vector<type_id>{};
    for (const auto &param : type.decl->type_params) {
      args.push_back(as_value_slot(param_id(param)));
    }
    type.type = make_user_type(*type.decl, type.module, std::move(args));
  }
  return out;
}

auto checker::collect_flows(type_id id, const argument_flow &member,
                            std::vector<argument_flow> &out) -> void {
  const auto entry = session_.types_.entry(id); // copy: callers may intern
  const auto mentions = [&](this const auto &self, type_id at,
                            std::vector<type_id> &found) -> void {
    const auto inner = session_.types_.entry(at); // copy: `param_id` interns
    if (inner.trait != nullptr) {
      // `T.item` is what an impl says, which need not be larger than `T`. A
      // chain of them can end, so only the types in use can tell.
      return;
    }
    if (inner.kind == type_kind::type_param_kind) {
      found.push_back(at);
      return;
    }
    if (inner.kind == type_kind::symbolic_value_kind) {
      for (const auto &term : inner.value.terms) {
        if (const auto param = poly_var_identity(term.var)) {
          found.push_back(*param);
        }
      }
      return;
    }
    for (const auto arg : inner.args) {
      self(arg, found);
    }
    if (inner.result != k_unknown_type && inner.result != at) {
      self(inner.result, found);
    }
  };
  if (entry.decl != nullptr) {
    const auto &params = entry.decl->type_params;
    for (std::size_t i = 0; i < params.size() && i < entry.args.size(); ++i) {
      auto found = std::vector<type_id>{};
      mentions(entry.args[i], found);
      for (const auto from : found) {
        auto flow = member;
        flow.from = from;
        flow.to = param_id(params[i]);
        flow.grows =
            entry.args[i] != from && entry.args[i] != as_value_slot(from);
        flow.application = id;
        out.push_back(flow);
      }
    }
  }
  for (const auto arg : entry.args) {
    collect_flows(arg, member, out);
  }
  if (entry.result != k_unknown_type && entry.result != id) {
    collect_flows(entry.result, member, out);
  }
}

/// An alias is another name for the type it is given, so one that names itself
/// stands for nothing.
auto checker::report_endless_aliases() -> void {
  for (const auto &[name, module] : index_.modules) {
    for (const auto &[type_name, ref] : module.types) {
      if (ref.decl != nullptr && !ref.decl->has_error &&
          ref.decl->definition != nullptr &&
          ref.decl->definition->kind != ast::node_kind::struct_type_def &&
          ref.decl->definition->kind != ast::node_kind::sum_type_def) {
        auto args = std::vector<type_id>{};
        for (const auto &param : ref.decl->type_params) {
          args.push_back(as_value_slot(param_id(param)));
        }
        static_cast<void>(make_user_type(*ref.decl, name, std::move(args)));
      }
    }
  }
  auto found = std::vector<std::pair<file_id_type, const ast::type_decl *>>{};
  for (const auto &[name, module] : index_.modules) {
    for (const auto &[type_name, ref] : module.types) {
      if (cache_.endless_aliases_.contains(ref.decl)) {
        found.emplace_back(ref.file_id, ref.decl);
      }
    }
  }
  std::ranges::sort(found, {}, [](const auto &alias) {
    return std::pair{alias.first, alias.second->span.start};
  });
  const auto [last, end] = std::ranges::unique(found);
  found.erase(last, end);
  for (const auto &[file, decl] : found) {
    auto diag = diagnostic(
        diagnostic_level::error,
        std::format("`{}` is another name for a type that contains `{}`",
                    decl->name, decl->name),
        file);
    diag.with_label(decl->definition->span, "this leads back to the name");
    diag.with_help(std::format(
        "A declaration like this one gives a name to a type that is written "
        "out in full, and this one can never be. Declare a type of its own, "
        "which may name itself inside a `list`: `type {0} = {{ parts: "
        "list[{0}] }}`.",
        decl->name));
    emit_diag(diag);
    mark_file_error(file);
  }
}

auto checker::check_type_declarations_end() -> void {
  report_endless_aliases();
  const auto types = declared_types();
  report_growing_types(types);
  report_self_containing_types(types);
}

/// A flow that grows and lies on a cycle makes a larger argument each time
/// around, so the types needed never end. Without one, each argument is made
/// of the ones that were there, and the types are finitely many.
auto checker::report_growing_types(const std::vector<declared_type> &types)
    -> void {
  auto flows = std::vector<argument_flow>{};
  for (std::size_t at = 0; at < types.size(); ++at) {
    if (types[at].decl->type_params.empty()) {
      continue;
    }
    for (const auto &member : members_as_written(types[at].type)) {
      collect_flows(member.type,
                    argument_flow{.written = member.written, .declaration = at},
                    flows);
    }
  }
  const auto leads_to = [&](type_id from, type_id to) -> bool {
    auto seen = std::unordered_set<type_id>{from};
    auto queue = std::deque<type_id>{from};
    while (!queue.empty()) {
      const auto here = queue.front();
      queue.pop_front();
      if (here == to) {
        return true;
      }
      for (const auto &flow : flows) {
        if (flow.from == here && seen.insert(flow.to).second) {
          queue.push_back(flow.to);
        }
      }
    }
    return false;
  };
  auto reported = std::vector<type_id>{};
  for (const auto &flow : flows) {
    if (!flow.grows || !leads_to(flow.to, flow.from) ||
        !endless_members_.insert(flow.written).second) {
      continue;
    }
    // One report for a group of types that lead to each other.
    if (std::ranges::any_of(reported, [&](type_id other) -> bool {
          return leads_to(other, flow.from) && leads_to(flow.from, other);
        })) {
      continue;
    }
    reported.push_back(flow.from);
    const auto &type = types[flow.declaration];
    const auto own = session_.types_.display(type.type);
    report_endless_type(
        type.file, flow.written->span, type.decl->name,
        std::format("this needs `{}`",
                    session_.types_.display(flow.application)),
        std::format("`{0}` is one type for each argument it is given. This "
                    "member leads back to `{1}` with a new argument, which "
                    "needs another one in turn. Use `{1}` with its own "
                    "parameters here, as in `{0}`.",
                    own, type.decl->name));
  }
}

auto checker::report_endless_type(file_id_type file, source_span span,
                                  std::string_view name, std::string label,
                                  std::string help) -> void {
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("`{}` needs endlessly many types", name), file);
  diag.with_label(span, std::move(label));
  diag.with_help(std::move(help));
  emit_diag(diag);
  mark_file_error(file);
}

auto checker::mark_file_error(file_id_type file) -> void {
  if (static_cast<std::size_t>(file) < file_has_errors_.size()) {
    file_has_errors_[file] = true;
  }
}

/// A declaration stores itself when following the types its members store
/// comes back to it, at any arguments: from there it comes back again.
auto checker::report_self_containing_types(
    const std::vector<declared_type> &types) -> void {
  for (const auto &type : types) {
    auto labels = std::vector<std::pair<source_span, std::string>>{};
    for (const auto &member : members_as_written(type.type)) {
      // The user types between the member and the declaration, or nothing when
      // the member does not lead back.
      auto seen = std::unordered_set<type_id>{};
      const auto path_back =
          [&](this const auto &self,
              type_id at) -> std::optional<std::vector<std::string>> {
        if (!seen.insert(at).second) {
          return std::nullopt;
        }
        const auto entry = session_.types_.entry(at); // copy: see above
        if (entry.decl == type.decl) {
          return std::vector<std::string>{};
        }
        for (const auto inner : stored_in(at)) {
          if (auto path = self(inner)) {
            if (entry.kind == type_kind::struct_kind ||
                entry.kind == type_kind::sum_kind) {
              path->insert(path->begin(), session_.types_.display(at));
            }
            return path;
          }
        }
        return std::nullopt;
      };
      const auto path = path_back(member.type);
      if (!path.has_value() || member.written == nullptr) {
        continue;
      }
      endless_members_.insert(member.written);
      auto through = std::string{};
      for (const auto &step : *path) {
        through += std::format("{}`{}`", through.empty() ? "" : ", ", step);
      }
      labels.emplace_back(
          member.written->span,
          through.empty()
              ? std::format("this stores another `{}`", type.decl->name)
              : std::format("this stores another `{}`, inside {}",
                            type.decl->name, through));
    }
    if (labels.empty()) {
      continue;
    }
    auto diag =
        diagnostic(diagnostic_level::error,
                   std::format("`{}` contains itself, so it has no finite size",
                               type.decl->name),
                   type.file);
    diag.with_label(labels.front().first, labels.front().second);
    for (const auto &[span, label] : labels | std::views::drop(1)) {
      diag.with_secondary_label(span, label);
    }
    diag.with_help(std::format(
        "A struct or variant holds its members in place, so this one would "
        "hold another `{0}`, which holds another, without end. Keep the inner "
        "one elsewhere, for example in a `list[{1}]` or a `shared[{1}]`.",
        type.decl->name, session_.types_.display(type.type)));
    emit_diag(diag);
    mark_file_error(type.file);
  }
}

auto checker::report_infinite_values() -> void {
  auto done = std::unordered_set<type_id>{};
  auto path = std::vector<type_id>{};
  const auto count = session_.types_.count();
  const auto visit = [&](this const auto &self, type_id id) -> bool {
    if (session_.types_.is_unknown(id) || done.contains(id)) {
      return true;
    }
    if (const auto start = std::ranges::find(path, id); start != path.end()) {
      const auto at =
          std::ranges::find_if(start, path.end(), [&](type_id step) -> bool {
            return session_.types_.entry(step).decl != nullptr;
          });
      if (at == path.end()) {
        return true;
      }
      const auto entry = session_.types_.entry(*at); // copy: may intern
      const auto shown = session_.types_.display(*at);
      const auto file = file_of_type(entry).value_or(file_.file_id_);
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("`{}` contains itself, so it has no finite size", shown),
          file);
      diag.with_label(entry.decl->span,
                      std::format("with these arguments, a `{}` stores "
                                  "another one",
                                  entry.name));
      diag.with_help("Give it other arguments, or keep the inner value "
                     "elsewhere, for example in a `list` or a `shared`.");
      emit_diag(diag);
      mark_file_error(file);
      return false;
    }
    path.push_back(id);
    for (const auto inner : stored_in(id)) {
      if (!self(inner)) {
        return false;
      }
    }
    path.pop_back();
    done.insert(id);
    return true;
  };
  for (std::size_t raw = 0; raw < count; ++raw) {
    const auto id = static_cast<type_id>(raw);
    if (!mentions_type_var(id) && !mentions_template_param(id) && !visit(id)) {
      return;
    }
  }
}

auto checker::report_endless_drops(std::size_t first) -> void {
  // The largest type holds the others, so it is the one that grows.
  auto largest = std::optional<type_id>{};
  for (std::size_t raw = first; raw < session_.types_.count(); ++raw) {
    const auto id = static_cast<type_id>(raw);
    const auto &entry = session_.types_.entry(id);
    if (!entry.args.empty() && file_of_type(entry).has_value() &&
        (!largest.has_value() || nesting_of(id) > nesting_of(*largest))) {
      largest = id;
    }
  }
  // Only a type with arguments can keep growing, and it has a declaration.
  if (!largest.has_value()) {
    return;
  }
  const auto &entry = session_.types_.entry(*largest);
  report_endless_type(
      file_of_type(entry).value_or(file_.file_id_), entry.decl->span,
      entry.name,
      "dropping one of these leads to a value of another type, without end",
      std::format("The `drop` of `{0}`, or a function it calls, makes a value "
                  "whose type holds a larger `{0}`, and dropping that one does "
                  "the same. Make a value of a type that does not grow.",
                  entry.name));
}

auto checker::file_of_type(const type_entry &instance)
    -> std::optional<file_id_type> {
  const auto *module = index_.find_module(instance.module_name);
  if (module == nullptr || instance.decl == nullptr) {
    return std::nullopt;
  }
  const auto found = module->types.find(instance.decl->name);
  return found != module->types.end() && found->second.decl == instance.decl
             ? std::optional{found->second.file_id}
             : std::nullopt;
}

auto checker::nesting_of(type_id id) -> std::size_t {
  if (const auto found = type_nesting_.find(id); found != type_nesting_.end()) {
    return found->second;
  }
  const auto &entry = session_.types_.entry(id);
  auto deepest = std::size_t{0};
  for (const auto arg : entry.args) {
    deepest = std::max(deepest, nesting_of(arg));
  }
  if (entry.result != k_unknown_type && entry.result != id) {
    deepest = std::max(deepest, nesting_of(entry.result));
  }
  // A variable's or an existential's own answer is filled in later.
  if (entry.kind != type_kind::type_var_kind &&
      entry.kind != type_kind::existential_kind) {
    type_nesting_.emplace(id, deepest + 1);
  }
  return deepest + 1;
}

auto checker::member_type(const type_entry &instance,
                          const ast::type_expr &written, const resolve_ctx &ctx)
    -> type_id {
  if (endless_members_.contains(&written)) {
    return k_error_type;
  }
  // Resolving interns the next type, which is asked for its members in turn,
  // so a type past the limit must not resolve any.
  if (std::ranges::any_of(instance.args, [&](type_id arg) -> bool {
        return nesting_of(arg) > deepest_member_;
      })) {
    return k_error_type;
  }
  const auto id = instance.decl == nullptr
                      ? k_unknown_type
                      : session_.types_.user_type(
                            *instance.decl, instance.module_name, instance.args);
  if (const auto &found = member_types_[&written]; found.contains(id)) {
    return found.at(id);
  }
  const auto known = member_chains_.find(id);
  auto chain = known != member_chains_.end()
                   ? known->second
                   : member_chain{.length = 0, .start = settle(id)};
  ++chain.length;
  if (std::ranges::any_of(instance.args, [&](type_id arg) -> bool {
        return mentions_template_param(arg);
      })) {
    if (chain.length > k_longest_open_chain) {
      return k_error_type;
    }
  } else if (nesting_reported_ && chain.length > longest_member_chain_) {
    return k_error_type;
  }
  const auto first_new = session_.types_.count();
  const auto missing_before = cache_.missing_constants_;
  const auto type = settle(resolve_type(written, ctx));
  for (auto made = first_new; made < session_.types_.count(); ++made) {
    member_chains_.emplace(static_cast<type_id>(made), chain);
  }
  // Only a member that needs a new type makes the chain longer.
  if (chain.length > longest_member_chain_ &&
      session_.types_.count() != first_new) {
    return report_endless_member(
        instance, written, chain.start,
        std::format("this leads to more than {} types", longest_member_chain_));
  }
  if (nesting_of(type) <= deepest_member_) {
    if (id != k_unknown_type && type != k_unknown_type &&
        type != k_error_type && !mentions_type_var(type) &&
        cache_.missing_constants_ == missing_before &&
        std::ranges::none_of(instance.args, [&](type_id arg) -> bool {
          return mentions_type_var(settle(arg));
        })) {
      member_types_[&written].emplace(id, type);
    }
    return type;
  }
  return report_endless_member(
      instance, written, chain.start,
      std::format("the types this needs nest more than {} deep",
                  deepest_member_));
}

/// The member itself is fine at other arguments (`data` of a `list`), so only
/// this type is an error. One report is enough: what led here is one mistake.
/// The types made so far stay in the table, and every later walk over it
/// would follow the whole chain again, so from here on it is cut short.
auto checker::report_endless_member(const type_entry &instance,
                                    const ast::type_expr &written,
                                    type_id start, std::string label)
    -> type_id {
  if (std::exchange(nesting_reported_, true)) {
    return k_error_type;
  }
  deepest_member_ = 8;
  longest_member_chain_ = 8;
  report_endless_type(
      file_of_type(instance).value_or(file_.file_id_), written.span,
      instance.name, std::move(label),
      std::format("One of the types is `{}`. Its arguments make this member's "
                  "type lead to another one each time. Use arguments whose "
                  "types come to an end.",
                  session_.types_.display(start)));
  return k_error_type;
}

} // namespace cinder::semantic::detail
