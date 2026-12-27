#include "src/semantic/program_index.h"

#include <algorithm>
#include <string>
#include <unordered_set>
#include <utility>

#include "src/parser/ast_traversal.h"
#include "src/semantic/module_index.h"

namespace cinder::semantic {
namespace {

/// Classifies one module-scope item into `members`' matching table (types,
/// traits, concepts, functions, static bindings, impls, extends), also
/// indexing a sum type's variants by name so a bare `@variant` can be found
/// later without knowing which sum type it belongs to.
auto record_module_item(const ast::node &item, file_id_type file_id,
                        module_members &members) -> void {
  switch (item.kind) {
  case ast::node_kind::type_decl: {
    const auto &decl = ast::cast<const ast::type_decl>(item);
    if (decl.name.empty()) {
      return;
    }
    members.types.emplace(decl.name,
                          type_decl_ref{.decl = &decl, .file_id = file_id});
    if (decl.definition != nullptr &&
        decl.definition->kind == ast::node_kind::sum_type_def) {
      const auto &sum = ast::cast<const ast::sum_type_def>(*decl.definition);
      for (const auto &variant : sum.body.variants) {
        if (!variant.name.empty()) {
          members.variants.emplace(
              variant.name,
              variant_ref{.sum_decl = &decl, .variant = &variant});
        }
      }
    }
    return;
  }
  case ast::node_kind::trait_decl: {
    const auto &decl = ast::cast<const ast::trait_decl>(item);
    if (!decl.name.empty()) {
      members.traits.emplace(decl.name,
                             trait_decl_ref{.decl = &decl, .file_id = file_id});
    }
    return;
  }
  case ast::node_kind::concept_decl: {
    const auto &decl = ast::cast<const ast::concept_decl>(item);
    if (!decl.name.empty()) {
      members.concepts.emplace(
          decl.name, concept_decl_ref{.decl = &decl, .file_id = file_id});
    }
    return;
  }
  case ast::node_kind::signature_decl: {
    const auto &decl = ast::cast<const ast::signature_decl>(item);
    if (!decl.name.empty()) {
      members.signatures.emplace(
          decl.name, signature_decl_ref{.decl = &decl, .file_id = file_id});
    }
    return;
  }
  case ast::node_kind::func_decl: {
    const auto &decl = ast::cast<const ast::func_decl>(item);
    if (!decl.name.empty()) {
      const auto ref = func_decl_ref{.decl = &decl, .file_id = file_id};
      const auto [listed, added] = members.functions.emplace(decl.name, ref);
      if (!added && listed->second.file_id != file_id &&
          decl.visibility == ast::visibility::file) {
        members.file_functions.push_back(ref);
      }
    }
    return;
  }
  case ast::node_kind::static_decl: {
    const auto &decl = ast::cast<const ast::static_decl>(item);
    if (decl.decl_kind == ast::static_decl_kind::binding &&
        !decl.name.empty()) {
      members.statics.emplace(
          decl.name, static_decl_ref{.decl = &decl, .file_id = file_id});
    }
    return;
  }
  case ast::node_kind::impl_decl: {
    const auto &decl = ast::cast<const ast::impl_decl>(item);
    members.impls.push_back(impl_ref{
        .decl = &decl, .module_name = members.module_name, .file_id = file_id});
    return;
  }
  case ast::node_kind::extend_decl: {
    const auto &decl = ast::cast<const ast::extend_decl>(item);
    members.extends.push_back(extend_ref{
        .decl = &decl, .module_name = members.module_name, .file_id = file_id});
    return;
  }
  default:
    return;
  }
}

/// Recursively indexes `items` into `index`: `use` declarations become
/// import bindings, inline submodules recurse under their qualified name,
/// and everything else is classified via `record_module_item`.
auto index_items(const std::vector<ast::ptr<ast::node>> &items,
                 std::string_view module_name, file_id_type file_id,
                 program_index &index) -> void {
  auto &members = index.modules[std::string(module_name)];
  members.module_name = std::string(module_name);

  for (const auto &item : items) {
    if (item == nullptr || item->has_error) {
      continue;
    }
    if (item->kind == ast::node_kind::use_decl) {
      const auto &use = ast::cast<const ast::use_decl>(*item);
      auto bindings = bindings_of_use(use, module_name);
      if (use.visibility == ast::visibility::pub) {
        members.reexports.append_range(bindings);
      }
      index.imports[file_id].append_range(std::move(bindings));
      continue;
    }
    if (item->kind == ast::node_kind::sub_module_decl) {
      const auto &decl = ast::cast<const ast::sub_module_decl>(*item);
      if (decl.is_functor()) {
        // A parameterized module is a functor: recorded on its parent so
        // instantiation can find it, but *not* indexed as a module of its own
        // (its body is elaborated per instantiation, not once as written).
        if (!decl.name.empty()) {
          members.functors.emplace(
              decl.name, functor_decl_ref{.decl = &decl, .file_id = file_id});
        }
        continue;
      }
      members.submodules.emplace(
          decl.name,
          submodule_ref{.visibility = decl.visibility, .file_id = file_id});
      if (!decl.items.empty()) {
        index_items(decl.items, append_module_name(module_name, decl.name),
                    file_id, index);
      }
      continue;
    }
    record_module_item(*item, file_id, members);
  }
}

/// One search for the declaration behind a path. It never looks for the same
/// name of the same module twice, so re-exports that lead to each other end.
class reexport_search {
public:
  explicit reexport_search(const program_index &index) : index_(index) {}

  auto resolve(std::vector<std::string> path) -> std::vector<std::string> {
    while (auto next = follow_first(path)) {
      path = std::move(*next);
    }
    return path;
  }

private:
  /// `path` with its first re-exported segment replaced by what that names,
  /// or none when no segment is one.
  auto follow_first(const std::vector<std::string> &path)
      -> std::optional<std::vector<std::string>> {
    auto prefix = std::string{};
    for (size_t i = 0; i < path.size(); ++i) {
      const auto *module = i == 0 ? nullptr : index_.find_module(prefix);
      if (module != nullptr && !module->submodules.contains(path[i])) {
        if (module->declares(path[i])) {
          return std::nullopt; // the rest is not a module path
        }
        if (auto target = reexported(*module, path[i])) {
          target->insert(target->end(),
                         path.begin() + static_cast<std::ptrdiff_t>(i) + 1,
                         path.end());
          return target;
        }
      }
      prefix = append_module_name(prefix, path[i]);
    }
    return std::nullopt;
  }

  /// What `module` re-exports as `name`: by name first, then by wildcard.
  auto reexported(const module_members &module, const std::string &name)
      -> std::optional<std::vector<std::string>> {
    if (!searched_.insert(append_module_name(module.module_name, name))
             .second) {
      return std::nullopt;
    }
    for (const auto &binding : module.reexports) {
      if (!binding.is_wildcard && binding.local_name == name) {
        return import_target(binding);
      }
    }
    for (const auto &binding : module.reexports) {
      if (!binding.is_wildcard) {
        continue;
      }
      auto path = resolve(binding.path);
      const auto *source = index_.find_module(join_strings(path, "."));
      if (source == nullptr) {
        continue;
      }
      if (source->declares(name) || source->submodules.contains(name)) {
        path.push_back(name);
        return path;
      }
      if (auto target = reexported(*source, name)) {
        return target;
      }
    }
    return std::nullopt;
  }

  const program_index &index_;
  std::unordered_set<std::string> searched_;
};

/// Whether a name `module` declares, or a root it sees without an import,
/// hides `binding`, a name that a wildcard brings in.
auto hides_wildcard_name(const module_members *module,
                         const import_binding &binding) -> bool {
  return module != nullptr && binding.from_wildcard &&
         (module->submodules.contains(binding.local_name) ||
          module->declares(binding.local_name) || binding.local_name == "std" ||
          binding.local_name == module_root_name(module->module_name));
}

} // namespace

auto import_target(const import_binding &binding) -> std::vector<std::string> {
  auto target = binding.path;
  if (!binding.leaf_name.empty()) {
    target.push_back(binding.leaf_name);
  }
  return target;
}

auto module_members::find_function(const std::string &name,
                                   file_id_type file) const
    -> const func_decl_ref * {
  const auto listed = functions.find(name);
  if (listed == functions.end()) {
    return nullptr;
  }
  if (listed->second.file_id != file) {
    const auto own =
        std::ranges::find_if(file_functions, [&](const auto &ref) -> bool {
          return ref.file_id == file && ref.decl->name == name;
        });
    if (own != file_functions.end()) {
      return &*own;
    }
  }
  return &listed->second;
}

auto module_members::function_of(const ast::func_decl &decl) const
    -> const func_decl_ref * {
  if (const auto listed = functions.find(decl.name);
      listed != functions.end() && listed->second.decl == &decl) {
    return &listed->second;
  }
  const auto own = std::ranges::find(file_functions, &decl, &func_decl_ref::decl);
  return own != file_functions.end() ? &*own : nullptr;
}

auto module_members::all_functions() const -> std::vector<func_decl_ref> {
  auto all = file_functions;
  for (const auto &[name, ref] : functions) {
    all.push_back(ref);
  }
  return all;
}

auto module_members::declares(const std::string &name) const -> bool {
  return types.contains(name) || traits.contains(name) ||
         concepts.contains(name) || signatures.contains(name) ||
         functors.contains(name) || functions.contains(name) ||
         statics.contains(name);
}

auto module_members::shows(const std::string &name, std::string_view module,
                           file_id_type file) const -> bool {
  const auto in = [&](const auto &table) -> bool {
    const auto found = table.find(name);
    return found != table.end() &&
           is_visible_from(found->second.decl->visibility, module_name,
                           found->second.file_id, module, file);
  };
  return in(types) || in(traits) || in(concepts) || in(signatures) ||
         in(statics);
}

/// Exact-match lookup in the `modules` map.
auto program_index::find_module(std::string_view module_name) const
    -> const module_members * {
  const auto it = modules.find(std::string(module_name));
  return it != modules.end() ? &it->second : nullptr;
}

auto program_index::resolve_path(std::vector<std::string> path) const
    -> std::vector<std::string> {
  return reexport_search(*this).resolve(std::move(path));
}

auto program_index::settle_import(import_binding binding,
                                  file_id_type file) const
    -> std::vector<import_binding> {
  auto target = resolve_path(import_target(binding));
  if (binding.is_wildcard || target.size() < 2 ||
      find_module(join_strings(target, ".")) != nullptr) {
    binding.path = std::move(target);
    binding.leaf_name.clear();
  } else {
    binding.leaf_name = std::move(target.back());
    target.pop_back();
    binding.path = std::move(target);
  }
  auto settled = std::vector<import_binding>{std::move(binding)};
  auto expanded = std::unordered_set<std::string>{};
  // Grows while it is walked: a wildcard may re-export another one.
  for (size_t i = 0; i < settled.size(); ++i) {
    if (!settled[i].is_wildcard) {
      continue;
    }
    const auto from = settled[i];
    const auto *source = find_module(join_strings(from.path, "."));
    if (source == nullptr || !expanded.insert(source->module_name).second) {
      continue;
    }
    for (const auto &[name, submodule] : source->submodules) {
      if (is_visible_from(submodule.visibility, source->module_name,
                          submodule.file_id, from.scope, file)) {
        auto named = from;
        named.local_name = name;
        named.path.push_back(name);
        named.is_wildcard = false;
        named.from_wildcard = true;
        settled.push_back(std::move(named));
      }
    }
    for (const auto &reexport : source->reexports) {
      if (!reexport.is_wildcard &&
          (source->declares(reexport.local_name) ||
           source->submodules.contains(reexport.local_name))) {
        continue;
      }
      auto named = reexport;
      named.span = from.span;
      named.scope = from.scope;
      named.from_wildcard = !reexport.is_wildcard;
      if (reexport.is_wildcard) {
        named.path = resolve_path(named.path);
        settled.push_back(std::move(named));
      } else {
        settled.append_range(settle_import(std::move(named), file));
      }
    }
  }
  std::erase_if(settled, [&](const import_binding &found) -> bool {
    return hides_wildcard_name(find_module(found.scope), found);
  });
  return settled;
}

auto program_index::imports_seen_from(file_id_type file,
                                      std::string_view module) const
    -> std::vector<const import_binding *> {
  auto seen = std::vector<const import_binding *>{};
  const auto found = imports.find(file);
  if (found == imports.end()) {
    return seen;
  }
  seen.reserve(found->second.size());
  const auto *members = find_module(module);
  for (const auto &binding : found->second) {
    if (is_same_or_descendant_module(module, binding.scope) &&
        !hides_wildcard_name(members, binding)) {
      seen.push_back(&binding);
    }
  }
  // The longer the path of a module around the code, the nearer it is.
  const auto rank =
      [&](const import_binding *binding) -> std::pair<bool, size_t> {
    return {binding->is_wildcard || binding->from_wildcard,
            module.size() - binding->scope.size()};
  };
  std::ranges::stable_sort(seen, {}, rank);
  return seen;
}

auto bindings_of_use(const ast::use_decl &decl, std::string_view scope)
    -> std::vector<import_binding> {
  auto bindings = std::vector<import_binding>{};
  if (!decl.instantiation_args.empty() || decl.path.empty()) {
    return bindings;
  }
  const auto bind = [&](const std::optional<std::string> &alias,
                        const std::optional<std::string> &selected,
                        bool is_wildcard, source_span span) -> void {
    auto written = decl.path;
    if (selected.has_value()) {
      written.push_back(*selected);
    }
    auto path = absolute_module_path(written, scope);
    if (!path.has_value()) {
      return;
    }
    auto local_name =
        is_wildcard ? std::string{} : alias.value_or(path->back());
    bindings.push_back(import_binding{.local_name = std::move(local_name),
                                      .path = std::move(*path),
                                      .leaf_name = {},
                                      .is_wildcard = is_wildcard,
                                      .span = span,
                                      .scope = std::string(scope)});
  };
  if (!decl.selector.has_value()) {
    bind(decl.alias, std::nullopt, false, decl.span);
  } else if (decl.selector->kind == ast::use_selector_kind::wildcard) {
    bind(std::nullopt, std::nullopt, true, decl.selector->span);
  } else {
    for (const auto &item : decl.selector->items) {
      bind(item.alias, item.name, false, item.span);
    }
  }
  return bindings;
}

auto instance_alias(const ast::use_decl &decl, const std::string &functor_name)
    -> std::string {
  if (decl.selector.has_value() &&
      decl.selector->kind == ast::use_selector_kind::single &&
      !decl.selector->items.empty() &&
      decl.selector->items.front().alias.has_value()) {
    return *decl.selector->items.front().alias;
  }
  return functor_name;
}

/// Skips files without a valid module declaration, then indexes the rest
/// via `index_items`.
auto build_program_index(const std::vector<parsed_module> &inputs)
    -> program_index {
  auto index = program_index{};

  for (const auto &input : inputs) {
    if (input.ast_file == nullptr || input.ast_file->module_decl == nullptr ||
        input.ast_file->module_decl->has_error ||
        input.ast_file->module_decl->path.empty()) {
      continue;
    }
    const auto module_name =
        join_strings(input.ast_file->module_decl->path, ".");
    index_items(input.ast_file->items, module_name, input.file_id, index);
  }

  // What a path names depends on every module, so the imports are settled
  // once all of them are indexed.
  for (auto &[file_id, bindings] : index.imports) {
    auto settled = std::vector<import_binding>{};
    for (auto &binding : bindings) {
      settled.append_range(index.settle_import(std::move(binding), file_id));
    }
    bindings = std::move(settled);
  }
  return index;
}

} // namespace cinder::semantic
