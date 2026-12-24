#include <algorithm>
#include <cctype>
#include <charconv>

#include "checker.h"
#include "src/util/integer_literal.h"

namespace cinder::semantic::detail {

// ==========================================================================
//  Scope management
// ==========================================================================

/// Opens a new innermost lexical scope for value bindings.
auto checker::push_scope() -> void { function_.scopes_.emplace_back(); }

/// Closes the innermost lexical scope.
auto checker::pop_scope() -> void { function_.scopes_.pop_back(); }

/// Introduces or shadows `name` in the innermost scope. A no-op for an
/// empty name (e.g. `_`) or when no scope is open.
auto checker::bind_value(std::string_view name, type_id type,
                         binding_origin origin, source_span span) -> void {
  if (name.empty() || function_.scopes_.empty()) {
    return;
  }
  function_.scopes_.back().insert_or_assign(
      std::string(name),
      value_binding{.type = type, .origin = origin, .span = span});
}

/// Looks up `name` from the innermost scope outward, returning the first
/// (most-shadowing) match, or `nullptr` if unbound — or if reaching that
/// match would cross a lambda whose explicit capture list does not name
/// it, which makes the name genuinely unreachable from here.
auto checker::lookup_value(std::string_view name) -> const value_binding * {
  const auto found = find_value_in_scopes(name);
  if (found.blocked_by != nullptr) {
    return nullptr;
  }
  if (found.binding != nullptr) {
    note_capture_use(name, found.depth);
    const auto &binding = *found.binding;
    const auto hidden = hides_carried(binding.type);
    // What a closure takes with it, for when the closure crosses to another
    // task: the capture itself, or what a captured `fn` or `task` carries.
    for (auto &barrier : function_.capture_barriers_) {
      if (barrier.scope_floor <= found.depth) {
        continue;
      }
      if (!hidden) {
        auto by_ref = false;
        if (barrier.allowed.has_value()) {
          if (const auto it = barrier.allowed->find(std::string(name));
              it != barrier.allowed->end()) {
            by_ref = it->second == ast::capture_mode::by_ref;
          }
        }
        barrier.carried.push_back(
            carried_value{.type = binding.type,
                          .need_share = by_ref,
                          .span = std::nullopt,
                          .label = std::format("it captures `{}`", name)});
      } else if (binding.carried != nullptr) {
        barrier.carried.insert(barrier.carried.end(), binding.carried->begin(),
                               binding.carried->end());
      } else {
        barrier.opaque = true;
      }
    }
    for (auto &boundary : function_.task_boundaries_) {
      if (boundary.scope_floor > found.depth) {
        boundary.captured.push_back(
            function_state::task_capture_use{.name = std::string(name),
                                             .type = binding.type,
                                             .carried = binding.carried});
      }
    }
  }
  return found.binding;
}

/// Records that `name`, bound at scope index `depth`, was actually read
/// from inside every lambda whose boundary the reference crossed. What is
/// left unmarked when the body finishes is a capture the body never used,
/// which is worth telling the programmer about.
auto checker::note_capture_use(std::string_view name, size_t depth) -> void {
  for (auto &barrier : function_.capture_barriers_) {
    if (barrier.scope_floor > depth && barrier.allowed.has_value()) {
      barrier.used.emplace(name);
    }
  }
}

auto checker::reject_parameter_in_default(std::string_view name,
                                          source_span span) -> bool {
  const auto &checking = function_.default_value_;
  if (!checking.has_value() ||
      find_value_in_scopes(name).depth != checking->depth ||
      std::ranges::none_of(
          checking->decl->params, [&](const auto &param) -> bool {
            return param.pattern != nullptr &&
                   std::ranges::contains(
                       collect_pattern_bindings(*param.pattern), name,
                       &pattern_binding::name);
          })) {
    return false;
  }
  error_with_help(
      span, std::format("a default value cannot name the parameter `{}`", name),
      "not available where the default is evaluated",
      "A default value is evaluated by each call that leaves the argument "
      "out, before any parameter has a value. Use a value that stands on "
      "its own, or make this parameter required.");
  return true;
}

auto checker::find_value_in_scopes(std::string_view name) -> scope_lookup {
  const auto key = std::string(name);
  for (size_t depth = function_.scopes_.size(); depth > 0; --depth) {
    const auto &scope = function_.scopes_[depth - 1];
    const auto it = scope.find(key);
    if (it == scope.end()) {
      continue;
    }
    // A binding from outside an inline `static for` read by its yield makes
    // that yield run-time code.
    for (const auto &[decl, floor] : cache_.static_for_yields_) {
      if (depth - 1 < floor) {
        cache_.static_for_reads_[decl].runtime = true;
      }
    }
    // The match sits at scope index `depth - 1`; every barrier opened
    // above that index is a lambda boundary this reference crosses.
    // Report the innermost one that refuses the name, so the diagnostic
    // points at the capture list the programmer most likely meant to edit.
    for (const auto &barrier : function_.capture_barriers_) {
      if (barrier.scope_floor <= depth - 1 || !barrier.allowed.has_value()) {
        continue;
      }
      if (!barrier.allowed->contains(key)) {
        return scope_lookup{
            .binding = &it->second, .blocked_by = &barrier, .depth = depth - 1};
      }
    }
    return scope_lookup{
        .binding = &it->second, .blocked_by = nullptr, .depth = depth - 1};
  }
  return scope_lookup{};
}

/// The capture list that puts `name` out of reach, or `nullptr`. Used to
/// replace the generic "undefined name" diagnostic with one that explains
/// the real cause.
auto checker::capture_barrier_blocking(std::string_view name)
    -> const capture_barrier * {
  return find_value_in_scopes(name).blocked_by;
}

/// Reports a reference to an outer name a capture list left out. Separate
/// from `emit_undefined_name` because the cause and the fix are different:
/// the name is perfectly well defined, it is just not reachable from
/// inside this lambda.
auto checker::emit_capture_not_listed(source_span span, std::string_view name,
                                      const capture_barrier &barrier) -> void {
  if (!function_.reported_undefined_.insert(std::format("capture:{}", name))
           .second) {
    return;
  }
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("`{}` is not in this lambda's capture list", name),
                 file_.file_id_);
  diag.with_label(span, std::format("`{}` is not reachable here", name));
  if (barrier.lambda != nullptr) {
    diag.with_secondary_label(
        barrier.lambda->captures_span,
        barrier.allowed->empty()
            ? "this lambda captures nothing, so no outer name is in scope"
            : std::format(
                  "this capture list is the complete set of outer names "
                  "this lambda can reach: {}",
                  format_capture_names(*barrier.allowed)));
  }
  diag.with_help(std::format(
      "Add `{}` to the capture list, or drop the list entirely to capture "
      "every outer name the body uses. Module-level functions and `static` "
      "bindings are always in scope and never need listing.",
      name));
  emit_diag(diag);
  mark_error();
}

auto checker::format_capture_names(
    const std::unordered_map<std::string, ast::capture_mode> &allowed)
    -> std::string {
  auto names = std::vector<std::string>{};
  names.reserve(allowed.size());
  for (const auto &[key, mode] : allowed) {
    names.push_back(std::format("`{}`", key));
    (void)mode;
  }
  std::ranges::sort(names);
  auto out = std::string{};
  for (const auto &entry : names) {
    if (!out.empty()) {
      out += ", ";
    }
    out += entry;
  }
  return out;
}

/// Opens a new generic-parameter scope, interning each named parameter as
/// a `type_param` type — except a value parameter the const-generic
/// instance currently being checked has a constant for, which interns as
/// that constant instead (`session_.const_param_slots_`). That one substitution
/// is the whole of monomorphization on the checker's side: with `n` bound to
/// `3` rather than to itself, every type the body mentions resolves the way
/// it would have if the programmer had written `3` there, and the code that
/// needs a real number (`index[n]`'s bound, `try_from`'s check) finds one.
auto checker::push_type_params(const std::vector<ast::type_param> &params)
    -> void {
  auto scope = type_scope{};
  for (const auto &param : params) {
    if (param.name.empty()) {
      continue;
    }
    if (const auto bound = session_.const_param_slots_.find(param.name);
        param.is_value_param && bound != session_.const_param_slots_.end()) {
      scope.emplace(param.name, bound->second);
      continue;
    }
    // The type-parameter analog of `session_.const_param_slots_`: while
    // checking a monomorphized copy of a generic method
    // (`find_or_check_generic_instance`), each of its *type* parameters is bound to the
    // concrete type the call solved for it instead of an abstract `type_param`.
    if (const auto bound = session_.type_param_slots_.find(param.name);
        !param.is_value_param && bound != session_.type_param_slots_.end()) {
      scope.emplace(param.name, bound->second);
      continue;
    }
    scope.emplace(param.name,
                  session_.types_.type_param(
                      param.name, param.higher_kinded_arity, &param));
  }
  function_.type_params_.push_back(std::move(scope));
}

/// Closes the innermost generic-parameter scope.
auto checker::pop_type_params() -> void { function_.type_params_.pop_back(); }

/// Binds each compile-time *value* parameter (`n: usize`) as an ordinary
/// value in the current scope. A value parameter has two lives: it is a
/// type argument to `resolve_type` (so `vec[T, n]` means something) and a
/// plain value to `infer_expr` (so `self < n` and `for i in 0..n` mean
/// something). This is the second one.
auto checker::bind_value_params(const std::vector<ast::type_param> &params)
    -> void {
  for (const auto &param : params) {
    if (!param.is_value_param || param.name.empty()) {
      continue;
    }
    const auto type =
        param.bound_or_type != nullptr
            ? resolve_type(*param.bound_or_type, current_resolve_ctx())
            : k_unknown_type;
    bind_value(param.name, type, binding_origin::parameter, param.span);
  }
}

/// Whether any generic parameter currently in scope is still *abstract* —
/// an unsubstituted `type_param_kind` rather than a concrete type some
/// instantiation bound it to.
///
/// This is the checker's test for "the body being checked is a template,
/// not an instance": a generic `def`, `impl` or `extend` body is checked
/// once, against its bounds, and its instances are made from its records
/// by substitution (`substitute_instance`). It says only whose records a
/// body's are; no elaboration decision is gated on it — a site that needs
/// its inputs concrete asks them (`mentions_template_param`) and defers to
/// the instances if not.
auto checker::in_abstract_type_param_scope() -> bool {
  for (const auto &scope : function_.type_params_) {
    for (const auto &[name, id] : scope) {
      if (session_.types_.entry(id).kind == type_kind::type_param_kind) {
        return true;
      }
    }
  }
  return false;
}

/// Looks up an in-scope generic parameter by name, searching from the
/// innermost scope outward.
auto checker::lookup_type_param(std::string_view name)
    -> std::optional<type_id> {
  for (auto &type_param : std::views::reverse(function_.type_params_)) {
    if (const auto it = type_param.find(std::string(name));
        it != type_param.end()) {
      return it->second;
    }
  }
  return std::nullopt;
}

// ==========================================================================
//  Module member lookup (across every file of the current module, plus
//  imports and the prelude).
// ==========================================================================

/// Finds the session module that owns the longest matching prefix of
/// `path`, used to resolve a multi-segment named-type path like
/// `pkg.mod.Thing` to the module `pkg.mod` and member `Thing`.
auto checker::find_session_module_of_path(
    const std::vector<std::string> &path) const -> const module_members * {
  // Longest module prefix registered in the session wins.
  const module_members *found = nullptr;
  for (size_t i = path.size(); i >= 1; --i) {
    const auto prefix = join_module_path_prefix(path, i);
    if (const auto *members = index_.find_module(prefix)) {
      found = members;
      break;
    }
    if (i == 1) {
      break;
    }
  }
  return found;
}

/// `find_session_module_of_path` for a path read as *absolute*, which is
/// only a reading at all when the path's root is visible here without an
/// import (`root_visible_without_import` — the same rule `resolution.cpp`
/// validates paths with, so the checker never resolves a path the
/// validator would reject). A path read through an import alias is
/// rewritten to its absolute form first and does not come through here.
auto checker::find_visible_module_of_path(
    const std::vector<std::string> &path) const -> const module_members * {
  if (path.empty() ||
      !root_visible_without_import(visibility_module(), path.front())) {
    return nullptr;
  }
  return find_session_module_of_path(path);
}

/// The module a *relative* qualified path names: `inner.holder` written
/// inside `module main` means `main.inner`'s `holder`, which is how a
/// submodule declared in the same file is meant to be reachable from its
/// parent (`resolution.cpp`'s `resolve_named_type_path` has always
/// accepted this spelling; only the checker did not, so the reference
/// typed as unknown and the failure surfaced from lowering).
///
/// Unlike `find_session_module_of_path` this requires the *whole* prefix
/// to name a module, rather than taking the longest one that matches:
/// falling back to a shorter prefix here would make `bogus.holder`
/// silently resolve to the current module's own `holder`.
///
/// Always tried *after* imports and the absolute reading — after
/// `use pkg.inner`, `inner.holder` is the imported module's, not a
/// submodule of this one (see `test_qualified_type_path_through_import`).
/// A leading `super` chain steps up to the parent module first, so a
/// submodule can name a sibling (`super.a.holder` from inside `main.b`) —
/// the same reading `resolution.cpp`'s `resolve_named_type_path` gives it.
auto checker::find_submodule_of_current_module(
    const std::vector<std::string> &path) const -> const module_members * {
  if (file_.module_ == nullptr || path.empty()) {
    return nullptr;
  }
  auto base = file_.module_->module_name;
  auto first = size_t{0};
  while (first < path.size() && path[first] == "super") {
    base = parent_module_name(base);
    if (base.empty()) {
      return nullptr; // `super` from a root module has no parent
    }
    ++first;
  }
  // Without a `super` prefix the path needs at least one segment naming a
  // module plus the member itself; with one, the parent module alone can
  // be the owner (`super.helper`).
  if (path.size() - first < (first == 0 ? 2 : 1)) {
    return nullptr;
  }
  auto qualified = base;
  for (size_t i = first; i + 1 < path.size(); ++i) {
    qualified += '.';
    qualified += path[i];
  }
  return index_.find_module(qualified);
}

/// The module that owns the member `path` names, where "owns" is decided
/// by `owns` — trying the three readings `find_type_decl_by_path` tries, in
/// the same order: a leading import alias, the absolute path, then relative
/// to the module being checked. Returns null when no reading names an
/// owning module, so the caller can fall through to the existing
/// "validated elsewhere" behavior rather than reporting anything here.
template <typename OwnsFn>
auto checker::find_member_owner_of_path(const std::vector<std::string> &path,
                                        const OwnsFn &owns) const
    -> const module_members * {
  if (path.size() < 2) {
    return nullptr;
  }
  if (const auto *binding = find_import(path.front());
      binding != nullptr && binding->leaf_name.empty()) {
    const module_members *aliased =
        index_.find_module(join_strings(binding->path, "."));
    if (aliased == nullptr) {
      aliased = import_source_module(*binding);
    }
    if (aliased != nullptr) {
      auto absolute = split_module_name(aliased->module_name);
      absolute.insert(absolute.end(), path.begin() + 1, path.end());
      if (const auto *owner = find_session_module_of_path(absolute);
          owns(owner)) {
        return owner;
      }
    }
  }
  if (const auto *owner = find_visible_module_of_path(path); owns(owner)) {
    return owner;
  }
  if (const auto *owner = find_submodule_of_current_module(path); owns(owner)) {
    return owner;
  }
  return nullptr;
}

/// The module whose `static` bindings include the one `path` names.
auto checker::find_static_owner_of_path(
    const std::vector<std::string> &path) const -> const module_members * {
  return find_member_owner_of_path(
      path, [&path](const module_members *members) -> bool {
        return members != nullptr && members->statics.contains(path.back());
      });
}

/// The module whose functions include the one `path` names — the call-free
/// counterpart of the callee resolution a qualified *call* goes through, so
/// `a.b.f` written as a plain value finds the same declaration.
auto checker::find_fn_owner_of_path(const std::vector<std::string> &path) const
    -> const module_members * {
  return find_member_owner_of_path(
      path, [&path](const module_members *members) -> bool {
        return members != nullptr && members->functions.contains(path.back());
      });
}

/// Whether `path`'s first segment names (or prefixes) a module declared
/// somewhere in this session — used to tell a session-owned reference
/// apart from a genuinely external one this checker can't see into.
auto checker::session_owns_path_root(const std::vector<std::string> &path) const
    -> bool {
  if (path.empty()) {
    return false;
  }
  const auto &root = path.front();
  return std::ranges::any_of(
      index_.modules, [&root](const auto &entry) -> bool {
        const auto &name = entry.first;
        return name == root || name.starts_with(root + ".");
      });
}

/// Returns the `use` bindings recorded for the file currently being
/// checked, or `nullptr` if it has none.
auto checker::imports_for_current_file() const
    -> const std::vector<import_binding> * {
  const auto it = index_.imports.find(file_.file_id_);
  return it != index_.imports.end() ? &it->second : nullptr;
}

auto checker::imports_in_scope() const -> std::vector<const import_binding *> {
  auto found = std::vector<const import_binding *>{};
  for (const auto *use = file_.file_id_.uses(); use != nullptr;
       use = use->outer) {
    found.push_back(&use->binding);
  }
  const auto add = [&](const std::vector<import_binding> &imports) -> void {
    for (const auto &binding : imports) {
      found.push_back(&binding);
    }
  };
  if (file_.module_ != nullptr) {
    add(file_.module_->functor_imports);
  }
  if (const auto *imports = imports_for_current_file()) {
    add(*imports);
  }
  return found;
}

auto checker::check_local_use(const ast::use_decl &use) -> void {
  auto &made = session_.local_uses_;
  auto known = made.find(&use);
  if (known == made.end()) {
    known = made.emplace(&use, resolve_local_use(use)).first;
  }
  if (!known->second.has_value()) {
    // Reported. The names it would have bound are not reported again.
    bind_as_reported(use);
    return;
  }
  for (const auto &binding : *known->second) {
    if (!check_local_use_name(binding)) {
      continue;
    }
    file_.file_id_.set_uses(&local_use_nodes_.emplace_back(
        local_use{.binding = binding, .outer = file_.file_id_.uses()}));
  }
}

auto checker::resolve_local_use(const ast::use_decl &use)
    -> std::optional<std::vector<import_binding>> {
  if (use.has_error || use.path.empty()) {
    return std::nullopt;
  }
  if (use.visibility != ast::visibility::def) {
    error_with_help(use.span,
                    "a `use` inside a function cannot have a visibility",
                    "only this block sees the imported names",
                    "Remove the visibility word. To re-export a name from "
                    "the module, write the `pub use` at the top of the file.");
    return std::nullopt;
  }
  if (!use.instantiation_args.empty()) {
    error_with_help(
        use.span,
        std::format("the parameterized module `{}` cannot be given its "
                    "arguments inside a function",
                    join_strings(use.path, ".")),
        "this makes a module",
        "Move the `use` to the top of the file. Code in the function can then "
        "use the module by its name.");
    return std::nullopt;
  }
  const auto import = absolute_use(use, visibility_module());
  if (import == nullptr) {
    error_with_help(
        use.span,
        std::format("`super` has no parent module in `{}`",
                    visibility_module()),
        "`super` names the module around this one",
        "Write the path from its root module, like `use std.mem.size_of`.");
    return std::nullopt;
  }
  if (!session_owns_path_root(import->path)) {
    const auto child =
        append_module_name(visibility_module(), import->path.front());
    error_with_help(
        use.span,
        std::format("there is no module named `{}`", import->path.front()),
        "the path starts here",
        index_.find_module(child) != nullptr
            ? std::format("The path of a `use` starts at a root module. To "
                          "import from the submodule, write `use {}...`.",
                          child)
            : "The path of a `use` starts at a root module, like `std` or the "
              "first part of this file's own module name.");
    return std::nullopt;
  }
  if (session_.session_index_ != nullptr &&
      session_.semantic_index_ != nullptr) {
    const auto errors_before = diag_.error_count();
    validate_session_import(
        use_decl_record{
            .decl = import.get(),
            .importer_module_name = visibility_module(),
            .location = {.file_id = file_.file_id_, .span = use.span},
            .file_id = file_.file_id_},
        *session_.session_index_, *session_.semantic_index_, diag_,
        file_has_errors_);
    if (diag_.error_count() != errors_before) {
      return std::nullopt;
    }
  }
  auto bindings = bindings_of_use(*import);
  for (auto &binding : bindings) {
    index_.settle_module_import(binding);
  }
  return bindings;
}

auto checker::check_local_use_name(const import_binding &binding) -> bool {
  if (binding.is_wildcard) {
    return true;
  }
  const auto &name = binding.local_name;
  const auto full_path = [](const import_binding &from) -> std::string {
    return append_module_name(join_strings(from.path, "."), from.leaf_name);
  };
  const auto target = binding.leaf_name.empty()
                          ? join_strings(binding.path, ".")
                          : full_path(binding);
  auto meaning = std::string{};
  auto declared = std::optional<source_location>{};
  if (const auto *value = find_value_in_scopes(name).binding) {
    meaning = "a variable of this function";
    declared = source_location{.file_id = file_.file_id_, .span = value->span};
  } else if (lookup_type_param(name).has_value()) {
    meaning = "a type parameter of this function";
  } else if (const auto *symbol =
                 session_.semantic_index_ != nullptr
                     ? find_module_scope_symbol(*session_.semantic_index_,
                                                visibility_module(), name)
                     : nullptr) {
    // The module's own declaration may be what the `use` imports.
    if (append_module_name(visibility_module(), name) == target) {
      return true;
    }
    meaning = std::format("a {} of the module `{}`", symbol->kind_name,
                          visibility_module());
    declared = symbol->location;
  } else if (const auto *other = find_import(name)) {
    const auto imported = other->leaf_name.empty()
                              ? join_strings(other->path, ".")
                              : full_path(*other);
    if (imported == target) {
      return true;
    }
    meaning = std::format("the import of `{}`", imported);
    declared = source_location{.file_id = file_.file_id_, .span = other->span};
  } else {
    return true;
  }
  auto diag = diagnostic(
      diagnostic_level::error,
      std::format("this `use` brings in `{}`, which already has a meaning here",
                  name),
      file_.file_id_);
  diag.with_label(binding.span, std::format("`{}` is {}", name, meaning));
  if (declared.has_value()) {
    diag.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("`{}` is introduced here", name),
                   declared->file_id)
            .with_label(declared->span, meaning));
  }
  diag.with_help(std::format("Import it under another name: `use {} as "
                             "other_{}`.",
                             target, name));
  emit_diag(diag);
  mark_error();
  return false;
}

/// The import that brings in something originally named `name` under a
/// different local name (`use util as u`, `use a.{b as c}`), for the
/// undefined-name diagnostic to point at.
auto checker::find_renamed_import(std::string_view name) const
    -> const import_binding * {
  for (const auto *binding : imports_in_scope()) {
    if (binding->is_wildcard || binding->local_name == name) {
      continue;
    }
    const auto &original = binding->leaf_name.empty() && !binding->path.empty()
                               ? binding->path.back()
                               : binding->leaf_name;
    if (original == name) {
      return binding;
    }
  }
  return nullptr;
}

/// Finds the non-wildcard import binding that introduces `name` where the
/// checker stands, the nearest one first.
auto checker::find_import(std::string_view name) const
    -> const import_binding * {
  const auto introduces = [&](const import_binding &binding) -> bool {
    return !binding.is_wildcard && binding.local_name == name;
  };
  for (const auto *use = file_.file_id_.uses(); use != nullptr;
       use = use->outer) {
    if (introduces(use->binding)) {
      return &use->binding;
    }
  }
  const auto named = [&](const std::vector<import_binding> &imports)
      -> const import_binding * {
    const auto found = std::ranges::find_if(imports, introduces);
    return found != imports.end() ? &*found : nullptr;
  };
  if (file_.module_ != nullptr) {
    if (const auto *binding = named(file_.module_->functor_imports)) {
      return binding;
    }
  }
  const auto *imports = imports_for_current_file();
  return imports != nullptr ? named(*imports) : nullptr;
}

/// The session-owned modules whose members a wildcard import
/// (`use a.b.*`) in scope makes available for unqualified
/// lookup. Recomputed per call because `file_.file_id_` swaps temporarily while
/// checking a callee declared in another file. External-rooted wildcards
/// never resolve here — they only suppress undefined-name errors
/// (`file_.file_has_external_wildcard_`).
auto checker::wildcard_import_sources() const
    -> std::vector<const module_members *> {
  auto sources = std::vector<const module_members *>{};
  for (const auto *binding : imports_in_scope()) {
    if (!binding->is_wildcard) {
      continue;
    }
    if (const auto *source =
            index_.find_module(join_strings(binding->path, "."))) {
      sources.push_back(source);
    }
  }
  return sources;
}

/// The module that an import binding pulls its member from, when the
/// import stays within this compilation session.
auto checker::import_source_module(const import_binding &binding) const
    -> const module_members * {
  if (!session_owns_path_root(binding.path)) {
    return nullptr;
  }
  if (!binding.leaf_name.empty()) {
    return index_.find_module(join_strings(binding.path, "."));
  }
  // `use a.b.c` — `c` may itself be a module or a member of `a.b`.
  if (index_.find_module(join_strings(binding.path, ".")) != nullptr) {
    return nullptr; // imports a module; members are accessed via paths
  }
  if (binding.path.size() < 2) {
    return nullptr;
  }
  auto parent = binding.path;
  parent.pop_back();
  return index_.find_module(join_strings(parent, "."));
}

/// Returns the local member name an import binds — the selector's item
/// name if present, otherwise the trailing path segment.
auto checker::imported_member_name(const import_binding &binding) const
    -> std::string {
  return binding.leaf_name.empty() ? binding.path.back() : binding.leaf_name;
}

// ==========================================================================
//  Identifier resolution (value namespace)
// ==========================================================================

/// Whether `name` is a builtin, prelude container/trait, or a
/// type/trait/concept the current module declares — used to avoid
/// reporting an "undefined name" error for a name that is really a type
/// used where the checker didn't expect one.
auto checker::is_type_like_name(std::string_view name) -> bool {
  if (is_builtin_scalar_name(name) || builtin_generic_arity(name) ||
      name == "array" || find_prelude_trait(name).has_value()) {
    return true;
  }
  if (file_.module_ != nullptr &&
      (file_.module_->types.contains(std::string(name)) ||
       file_.module_->traits.contains(std::string(name)) ||
       file_.module_->concepts.contains(std::string(name)))) {
    return true;
  }
  return false;
}

/// Builds the candidate name list for "did you mean" suggestions on an
/// undefined value name: every in-scope binding, plus the current
/// module's functions, statics, and sum-type variants, plus common
/// prelude functions.
auto checker::value_name_candidates() -> std::vector<std::string> {
  auto candidates = std::vector<std::string>{};
  for (const auto &scope : function_.scopes_) {
    for (const auto &[name, binding] : scope) {
      candidates.push_back(name);
    }
  }
  if (file_.module_ != nullptr) {
    for (const auto &[name, decl] : file_.module_->functions) {
      candidates.push_back(name);
    }
    for (const auto &[name, decl] : file_.module_->statics) {
      candidates.push_back(name);
    }
    for (const auto &[name, decl] : file_.module_->variants) {
      candidates.push_back(name);
    }
  }
  for (const auto prelude :
       {"println", "print", "panic", "assert", "size_of", "align_of",
        "needs_drop", "ptr_cast", "args", "env", "min", "max",
        "slice_from_raw_parts", "slice_mut_from_raw_parts",
        "str_from_raw_parts"}) {
    candidates.emplace_back(prelude);
  }
  return candidates;
}

/// Emits "undefined name" once per distinct name per file, with a
/// suggestion or a define/import hint.
auto checker::emit_undefined_name(source_span span, std::string_view name)
    -> void {
  if (const auto reported = functor_.reported_aliases_.find(file_.file_id_);
      reported != functor_.reported_aliases_.end() &&
      reported->second.contains(std::string(name))) {
    return;
  }
  if (!function_.reported_undefined_.insert(std::format("value:{}", name))
           .second) {
    return;
  }
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("undefined name `{}`", name), file_.file_id_);
  diag.with_label(span, "not found in this scope");
  if (const auto *renamed = find_renamed_import(name)) {
    diag.with_help(std::format(
        "This file imports `{}` under the name `{}`, and a renamed import "
        "is only reachable by its new name. Write `{}` here.",
        name, renamed->local_name, renamed->local_name));
  } else if (const auto suggestion =
                 best_suggestion(name, value_name_candidates())) {
    diag.with_help(std::format("did you mean `{}`?", *suggestion));
  } else {
    diag.with_help(std::format(
        "Define `{}` before using it, or import it with `use`.", name));
  }
  emit_diag(diag);
  mark_error();
}

/// Names the checker treats as always resolvable without deeper lookup:
/// prelude functions, execution-context names, and concurrency primitives
/// whose full typing is out of scope for now.
///
/// `break` and `continue` used to be listed here, back when they were not
/// tokenized as keywords and so arrived as ordinary identifiers. That made
/// them type-check as unknown and then fail in lowering with an internal
/// "no concrete checked type" message. They are real statements now.
auto checker::is_prelude_value_name(std::string_view name) -> bool {
  return name == "println" || name == "print" || name == "panic" ||
         name == "assert" || name == "size_of" || name == "align_of" ||
         name == "needs_drop" || name == "ptr_cast" || name == "args" ||
         name == "env" || name == "min" || name == "max" || name == "cancel" ||
         name == "pool" || name == "io" || name == "cpu" || name == "channel" ||
         name == "watch" || name == "expr" || name == "slice_from_raw_parts" ||
         name == "slice_mut_from_raw_parts" || name == "str_from_raw_parts";
}

auto checker::find_module_scope_value(std::string_view name) const
    -> std::optional<module_value_ref> {
  const auto in =
      [&](const module_members &members,
          const std::string &member) -> std::optional<module_value_ref> {
    if (const auto it = members.functions.find(member);
        it != members.functions.end()) {
      return module_value_ref{.function = it->second.decl,
                              .static_binding = nullptr,
                              .owner = &members};
    }
    if (const auto it = members.statics.find(member);
        it != members.statics.end()) {
      return module_value_ref{.function = nullptr,
                              .static_binding = it->second.decl,
                              .owner = &members};
    }
    return std::nullopt;
  };
  const auto key = std::string(name);
  if (file_.module_ != nullptr) {
    if (auto found = in(*file_.module_, key)) {
      return found;
    }
  }
  if (const auto *binding = find_import(name)) {
    if (const auto *source = import_source_module(*binding)) {
      return in(*source, imported_member_name(*binding));
    }
    return std::nullopt;
  }
  for (const auto *source : wildcard_import_sources()) {
    if (auto found = in(*source, key)) {
      return found;
    }
  }
  return std::nullopt;
}

/// Resolves a value-position identifier through, in order: a variant
/// constructor (if `@`-prefixed); a local binding or `self`; the current
/// module's functions/statics; an imported name; a prelude/type-like name;
/// a bare (un-`@`-prefixed) variant spelling; or reports undefined-name,
/// unless suppressed by an external wildcard import.
auto checker::resolve_ident(const ast::ident_expr &ident, type_id expected)
    -> type_id {
  const auto &name = ident.name;
  if (name.empty() || ident.has_error) {
    return k_unknown_type;
  }

  if (is_variant_ident(ident)) {
    if (const auto variant =
            resolve_variant_value(name, nullptr, ident.span, expected)) {
      return *variant;
    }
    emit_undefined_variant(ident.span, name, expected);
    return k_error_type;
  }

  // `return` inside a contract condition (the parser only ever produces an
  // identifier spelled `return` there) names the value the function
  // returns. It exists in a `post`, where the function has produced one,
  // and nowhere else.
  if (name == "return" && function_.in_contract_) {
    if (!function_.in_postcondition_) {
      error_with_help(
          ident.span,
          "`return` names the value the function returns, so it may only "
          "appear in a `post` condition",
          "there is no returned value here",
          "A `pre` condition runs on entry, before the function has produced "
          "anything, and a type `invariant` describes a value that has no "
          "call in progress at all. Move this to a `post` condition if it "
          "describes the result.");
      return k_error_type;
    }
    if (session_.types_.is_unit(function_.return_type_)) {
      error_with_help(
          ident.span,
          "`return` names the value the function returns, and this function "
          "returns `unit`",
          "no meaningful value to constrain",
          "A `unit`-returning function has only one possible result, so a "
          "`post` condition about it can never say anything. Constrain a "
          "parameter instead, or give the function a return type.");
      return k_error_type;
    }
    return function_.return_type_;
  }

  if (const auto *binding = lookup_value(name)) {
    if (reject_parameter_in_default(ident.name, ident.span)) {
      return k_error_type;
    }
    if (binding->generic_lambda != nullptr) {
      return generic_lambda_value(
          {.node = &ident, .name = ident.name, .span = ident.span}, *binding,
          expected);
    }
    if (binding->origin == binding_origin::parameter) {
      record_const_param_reference(ident, binding->type);
    }
    return binding->type;
  }
  // Checked before every module-level fallback below: a local an enclosing
  // capture list left out must be reported as *that*, not silently
  // re-resolved to a same-named module item or fluffed into `unknown` by
  // one of the resilience paths further down.
  if (const auto *barrier = capture_barrier_blocking(name)) {
    emit_capture_not_listed(ident.span, name, *barrier);
    return k_error_type;
  }
  if (name == "self" && function_.self_type_ != k_unknown_type) {
    return function_.self_type_;
  }

  if (const auto value = find_module_scope_value(name)) {
    if (value->function != nullptr) {
      record_fn_value_reference(ident, *value->function,
                                value->owner->module_name);
      return fn_value_type(*value->function, value->owner);
    }
    const auto type = static_binding_type(*value->static_binding, value->owner);
    record_static_read(ident, *value->static_binding, {}, type, value->owner);
    return type;
  }
  if (find_import(name) != nullptr) {
    return k_unknown_type;
  }

  if (is_prelude_value_name(name) || is_type_like_name(name)) {
    return k_unknown_type;
  }

  // Bare variant spelling without `@`: typed as the variant so the error
  // doesn't cascade, but rejected — variants are always spelled `@name`.
  if (const auto variant =
          resolve_variant_value(name, nullptr, ident.span, expected)) {
    emit_bare_variant(ident.span, name, /*is_call=*/false);
    return *variant;
  }

  if (file_.file_has_external_wildcard_) {
    return k_unknown_type;
  }

  emit_undefined_name(ident.span, name);
  return k_error_type;
}

/// Rejects a variant spelled without its `@` (`some(5)`, `none`). The
/// checker can tell what was meant, so it says so and shows the fix.
auto checker::emit_bare_variant(source_span span, std::string_view name,
                                bool is_call) -> void {
  error_with_help(
      span, std::format("variant `{}` must be written `@{}`", name, name),
      "missing `@`",
      std::format("sum-type variants are always spelled with a leading "
                  "`@`, which keeps them apart from functions and values "
                  "of the same name. Write `@{}{}` here.",
                  name, is_call ? "(...)" : ""));
}

/// Emits "unknown variant" once per distinct name per file, noting the
/// expected sum type's actual variants when one is known.
auto checker::emit_undefined_variant(source_span span, std::string_view name,
                                     type_id expected) -> void {
  if (!function_.reported_undefined_.insert(std::format("variant:{}", name))
           .second) {
    return;
  }
  auto diag =
      diagnostic(diagnostic_level::error,
                 std::format("unknown variant `@{}`", name), file_.file_id_);
  diag.with_label(span, "no sum type in scope declares this variant");
  const auto expected_entry = session_.types_.entry(strip_refs(expected));
  if (const auto *variants = sum_variants_of(expected_entry)) {
    auto names = std::string{};
    for (const auto &variant : *variants) {
      if (!names.empty()) {
        names += ", ";
      }
      names += std::format("`@{}`", variant.name);
    }
    diag.with_note(std::format("`{}` declares the variants {}",
                               expected_entry.name, names));
  }
  emit_diag(diag);
  mark_error();
}

/// Resolves and caches a `static` binding's type, guarding against an
/// initializer cycle (`static a = b` / `static b = a`) by returning
/// `unknown` if the declaration is already being resolved.
///
/// An unannotated binding's type is its initializer's, so a reference
/// reached before the declaration itself is checked (an earlier function,
/// another module) checks the declaration on demand
/// (`check_static_binding_early`) rather than seeing `unknown`.
auto checker::static_binding_type(const ast::static_decl &decl,
                                  const module_members *owner) -> type_id {
  if (const auto it = cache_.static_types_.find(&decl);
      it != cache_.static_types_.end()) {
    return it->second;
  }
  if (decl.type_annotation == nullptr && decl.initializer != nullptr &&
      !decl.initializer->has_error &&
      !cache_.statics_in_progress_.contains(&decl)) {
    check_static_binding_early(decl, owner);
    if (const auto it = cache_.static_types_.find(&decl);
        it != cache_.static_types_.end()) {
      return it->second;
    }
  }
  if (!cache_.statics_in_progress_.insert(&decl).second) {
    return k_unknown_type; // initializer cycle
  }
  auto type = k_unknown_type;
  if (decl.type_annotation != nullptr) {
    type = resolve_type(*decl.type_annotation,
                        resolve_ctx{.module = owner,
                                    .param_bindings = nullptr,
                                    .use_type_param_stack = false,
                                    .quiet = true});
  }
  cache_.statics_in_progress_.erase(&decl);
  cache_.static_types_.emplace(&decl, type);
  return type;
}

/// Checks an unannotated `static let` ahead of its place in file order, as
/// its declaration would be: in its own module and file, with none of the
/// body being checked right now in scope. `check_static_decl` then skips
/// it when file order reaches it.
auto checker::check_static_binding_early(const ast::static_decl &decl,
                                         const module_members *owner) -> void {
  const auto &declaring = owner != nullptr ? *owner : *file_.module_;
  const auto listed = declaring.statics.find(decl.name);
  const auto file =
      listed != declaring.statics.end() && listed->second.decl == &decl
          ? listed->second.file_id
          : file_.file_id_;
  auto module_level = body_context{};
  swap_body_context(module_level);
  // `in_module_context` returns its body's result, so the body needs one.
  [[maybe_unused]] const auto checked =
      in_module_context(declaring, file, [&] -> bool {
        push_scope();
        check_static_decl(decl);
        pop_scope();
        return true;
      });
  swap_body_context(module_level);
  cache_.early_checked_static_bindings_.insert(&decl);
}

/// Ensures `decl`'s compile-time value is evaluated and bound in
/// `comptime_eval_`, then returns it — or `nullptr` if there's no
/// initializer, it already failed to check, or evaluation itself
/// failed. Skips re-evaluating (and potentially re-diagnosing) an
/// initializer a forward reference already resolved, exactly like
/// `check_static_decl`'s own `binding` case (which is in fact one of
/// this helper's two callers, refactored to share it) — `resolve_ident`
/// is the other, since a name's *first* reference in file-checking
/// order might be an ordinary expression far from the `static let`'s
/// own declaration, and every reference needs the same confluent,
/// order-independent evaluation the rest of this compile-time subsystem
/// already guarantees.
///
/// `owner` is the module declaring `decl` when that may not be the module
/// being checked. The initializer is evaluated in *its* module's context —
/// module, file, and imports — so a dotted name inside it
/// (`classify_dotted_root`) reads the way it would at the declaration, not
/// at whichever reference happened to reach it first.
auto checker::ensure_static_binding_evaluated(const ast::static_decl &decl,
                                              const module_members *owner)
    -> const comptime::value * {
  if (decl.initializer == nullptr || decl.initializer->has_error ||
      decl.name.empty()) {
    return nullptr;
  }
  // Memoized per *declaration*, never by bare name: a parent module and
  // an inline submodule may each declare `static limit`. Compile-time
  // code reaches this through the checker's own name lookup
  // (`read_bare_name_for_comptime`, `read_dotted_path_for_comptime`).
  if (const auto it = cache_.static_binding_values_.find(&decl);
      it != cache_.static_binding_values_.end()) {
    if (cache_.failed_static_bindings_.contains(&decl)) {
      mark_error();
    }
    return it->second.has_value() ? &*it->second : nullptr;
  }
  // The initializer runs on the VM, which lowers it from what checking it
  // recorded, so a reference reached before file order checks the
  // declaration checks it now. Checking it evaluates it too.
  if (bodies_phase_ && !session_.node_types_.contains(decl.initializer.get()) &&
      !cache_.statics_in_progress_.contains(&decl) &&
      !cache_.early_checked_static_bindings_.contains(&decl) &&
      !cache_.static_bindings_evaluating_.contains(&decl)) {
    check_static_binding_early(decl, owner);
    if (const auto it = cache_.static_binding_values_.find(&decl);
        it != cache_.static_binding_values_.end()) {
      // A failed initializer was reported in its own file; the file reading
      // it must not be lowered either.
      if (cache_.failed_static_bindings_.contains(&decl)) {
        mark_error();
      }
      return it->second.has_value() ? &*it->second : nullptr;
    }
  }
  // A dotted path reaches this through the checker rather than the
  // evaluator's own by-name cycle guard (`resolve_pending_static`), so a
  // self-referential `static a = a.x` needs a guard here too.
  if (!cache_.static_bindings_evaluating_.insert(&decl).second) {
    return nullptr;
  }
  const auto errors_before = diag_.error_count();
  const auto type = session_.node_types_.find(decl.initializer.get());
  if (auto seen = std::unordered_set<type_id>{};
      type != session_.node_types_.end() &&
      holds_function(settle(type->second), seen)) {
    const auto listed = owner != nullptr ? owner->statics.find(decl.name)
                                         : decltype(owner->statics.end()){};
    const auto elsewhere = owner != nullptr && owner != file_.module_ &&
                           listed != owner->statics.end();
    report_unbuilt(core::unbuilt::static_function_value,
                   elsewhere ? listed->second.file_id : file_.file_id_,
                   decl.initializer->span);
    cache_.static_bindings_evaluating_.erase(&decl);
    cache_.static_binding_values_.emplace(&decl, std::nullopt);
    cache_.failed_static_bindings_.insert(&decl);
    mark_error();
    return nullptr;
  }
  const auto evaluated = [&] -> comptime::value {
    if (owner == nullptr || owner == file_.module_) {
      return comptime_eval_.evaluate(*decl.initializer);
    }
    const auto listed = owner->statics.find(decl.name);
    return in_module_context(
        *owner,
        listed != owner->statics.end() ? listed->second.file_id
                                       : file_.file_id_,
        [&] -> comptime::value {
          return comptime_eval_.evaluate(*decl.initializer);
        });
  }();
  cache_.static_bindings_evaluating_.erase(&decl);
  if (evaluated.is_error()) {
    cache_.static_binding_values_.emplace(&decl, std::nullopt);
    // The initializer's own error already explains the failure. The file
    // being checked (the declaring one, or the one whose reference reached
    // the binding first) must not be lowered either: lowering would find
    // a reference with no value and report a misleading compiler gap.
    if (diag_.error_count() > errors_before) {
      cache_.failed_static_bindings_.insert(&decl);
      mark_error();
    }
    return nullptr;
  }
  return &*cache_.static_binding_values_.emplace(&decl, evaluated)
               .first->second;
}

auto checker::holds_function(type_id type, std::unordered_set<type_id> &seen)
    -> bool {
  if (!seen.insert(type).second) {
    return false;
  }
  const auto entry = session_.types_.entry(type); // copy: resolving may intern
  const auto any = [&](const std::vector<type_id> &parts) -> bool {
    return std::ranges::any_of(parts, [&](type_id part) -> bool {
      return holds_function(part, seen);
    });
  };
  switch (entry.kind) {
  case type_kind::fn_kind:
    return true;
  case type_kind::array_kind:
    return holds_function(entry.result, seen);
  case type_kind::struct_kind:
    if (const auto *fields = struct_fields_of(entry)) {
      return std::ranges::any_of(*fields, [&](const auto &field) -> bool {
        const auto of = struct_field_type(entry, field.name);
        return of.has_value() && holds_function(*of, seen);
      });
    }
    return false;
  case type_kind::sum_kind:
    if (const auto *variants = sum_variants_of(entry)) {
      return std::ranges::any_of(*variants, [&](const auto &variant) -> bool {
        return any(variant_payload_types(entry, variant));
      });
    }
    return false;
  case type_kind::tuple_kind:
  case type_kind::builtin_generic_kind:
    return any(entry.args);
  default:
    return false;
  }
}

/// Records that `reference` names `decl` — a module-level function used as
/// a plain value rather than called. The emitter reads this back
/// (`core::emit_source::resolved_fn_values`) to build the reference's
/// `hir_local_ref` with the *declaring* module as its `owner_module`, which
/// is what both backends key their function tables on and what
/// `hir::find_reachable_modules` walks to decide a module must be compiled
/// at all. Without it a cross-module reference resolves against the
/// referencing module and finds nothing.
auto checker::fn_value_type(const ast::func_decl &decl,
                            const module_members *owner) -> type_id {
  if (owner == nullptr) {
    return fn_type_of(decl, owner);
  }
  const auto it = owner->functions.find(decl.name);
  if (it == owner->functions.end() || it->second.decl != &decl) {
    return fn_type_of(decl, owner);
  }
  const auto saved_file = file_.file_id_;
  file_.file_id_ = it->second.file_id;
  const auto type = fn_type_of(decl, owner);
  file_.file_id_ = saved_file;
  return type;
}

auto checker::record_fn_value_reference(const ast::expr &reference,
                                        const ast::func_decl &decl,
                                        std::string_view owner_module) -> void {
  if (session_.comptime_only_functions_.contains(&decl) &&
      !function_.in_comptime_only_function_ && comptime_expr_depth_ == 0) {
    error_with_help(
        reference.span,
        std::format("`{}` is a `static def`, which the finished program does "
                    "not have as a value",
                    decl.name),
        "used as a value here",
        "A `static def` runs while the program is compiled. Call it here, or "
        "write it as a `def` to pass it to other code.");
  }
  session_.resolved_fn_values_[&reference] =
      resolved_callee{.decl = &decl,
                      .owner_module = std::string(owner_module),
                      .impl_target_type = "",
                      .receiver = nullptr};
}

auto checker::record_static_read(const ast::expr &reference,
                                 const ast::static_decl &decl,
                                 std::span<const std::string> path,
                                 type_id type, const module_members *owner)
    -> void {
  session_.static_refs_[&reference] = decl.name;
  const auto *value = ensure_static_binding_evaluated(decl, owner);
  if (value == nullptr) {
    return;
  }
  const auto &owner_module =
      owner != nullptr ? owner->module_name : file_.module_name_;
  if (!path.empty()) {
    const auto *part = static_part(*value, path);
    if (part == nullptr) {
      session_.unreadable_static_refs_[&reference] = decl.name;
      return;
    }
    // A part that is not a scalar, a `str` or a struct of those is read in
    // place when the read only borrows it: the global holds it, so the read
    // is a projection of the global rather than the part built again.
    if (!reify_value(*part, type, reference.span, reify_mode::inline_only)
             .has_value() &&
        std::ranges::all_of(path, [&](const std::string &step) {
          return !step.empty() &&
                 (std::isdigit(static_cast<unsigned char>(step.front())) == 0);
        })) {
      if (const auto name = reify_static_global(
              decl, *value, static_binding_type(decl, owner), owner_module)) {
        session_.static_global_refs_[&reference] = *name;
        session_.static_part_paths_[&reference] =
            std::vector<std::string>(path.begin(), path.end());
      }
    }
    if (auto reified = reify_value(*part, type, reference.span)) {
      session_.static_values_.insert_or_assign(&reference, std::move(*reified));
      return;
    }
    session_.unreadable_static_refs_[&reference] = decl.name;
    return;
  }
  if (auto reified =
          reify_value(*value, type, reference.span, reify_mode::inline_only)) {
    session_.static_values_.insert_or_assign(&reference, std::move(*reified));
    // A struct or tuple static read as a value is built where it is read; a
    // read that only borrows it (`&p`) reads the global in place, so the
    // borrow can outlive the statement.
    // Only a struct or tuple of builtin scalars is stored this way: a
    // `string` part is built by a call, which a global's value cannot hold.
    const auto plain = [this](const auto &self,
                              const reified_value &part) -> bool {
      if (part.kind == reified_value::shape::scalar) {
        return session_.types_
                   .entry(session_.types_.strip_refinement(settle(part.type)))
                   .kind == type_kind::builtin_kind;
      }
      return (part.kind == reified_value::shape::structure ||
              part.kind == reified_value::shape::tuple) &&
             std::ranges::all_of(part.parts, [&](const reified_value &inner) {
               return self(self, inner);
             });
    };
    const auto &stored = session_.static_values_.at(&reference);
    if ((stored.kind == reified_value::shape::structure ||
         stored.kind == reified_value::shape::tuple) &&
        plain(plain, stored)) {
      if (const auto name =
              reify_static_global(decl, *value, type, owner_module)) {
        session_.static_global_refs_[&reference] = *name;
        session_.static_part_paths_[&reference] = {};
      }
    }
    return;
  }
  if (const auto name = reify_static_global(decl, *value, type, owner_module)) {
    session_.static_global_refs_[&reference] = *name;
    return;
  }
  // Quoted syntax has no run-time form; compile-time code asks for it.
  if (value->fragment != nullptr) {
    session_.static_fragment_refs_[&reference] = &decl;
    return;
  }
  session_.unreadable_static_refs_[&reference] = decl.name;
}

/// The part of `value` that `path` names, one field name (or, for a tuple,
/// a position written in digits) per step; `nullptr` when there is none.
auto checker::static_part(const comptime::value &value,
                          std::span<const std::string> path)
    -> const comptime::value * {
  const auto *part = &value;
  for (const auto &step : path) {
    if (part->kind == comptime::value_kind::struct_instance) {
      const auto found = part->fields.find(step);
      if (found == part->fields.end()) {
        return nullptr;
      }
      part = &found->second;
      continue;
    }
    auto position = std::size_t{0};
    const auto *end = step.data() + step.size();
    if (part->kind != comptime::value_kind::list || step.empty() ||
        std::from_chars(step.data(), end, position).ptr != end ||
        position >= part->elements.size()) {
      return nullptr;
    }
    part = &part->elements[position];
  }
  return part;
}

/// A `static let` whose value is not a scalar, a `str` or a struct of those
/// is stored as a global built once from its compile-time value. Memoized
/// per declaration in `session_.static_global_defs_` (mirroring
/// `cache_.static_binding_values_`) so a declaration referenced many times is
/// reified once; returns the assigned global name on success, `nullopt`
/// when some part of `value` has no run-time representation at its type
/// (see `reifiable`).
auto checker::reify_static_global(const ast::static_decl &decl,
                                  const comptime::value &value, type_id type,
                                  std::string_view owner_module)
    -> std::optional<std::string> {
  if (const auto it = session_.static_global_defs_.find(&decl);
      it != session_.static_global_defs_.end()) {
    return it->second.name;
  }
  auto reified = reify_value(value, type, decl.span);
  if (!reified.has_value()) {
    return std::nullopt;
  }
  auto name = std::format("static${}${}", decl.name,
                          session_.static_global_defs_.size());
  session_.static_global_defs_.emplace(
      &decl, static_global_def{
                 .name = name, .type = type, .value = std::move(*reified)});
  session_.static_global_owners_.emplace(name, std::string(owner_module));
  return name;
}

/// `value` as a `reified_value` of `type`: a number, boolean or string; an
/// array, tuple, struct or variant of such values; or a collection with a
/// `from_array` constructor holding them. `nullopt` when some part has no
/// run-time representation at its type. Each collection gets a synthesized
/// array literal whose `session_.array_literal_conversions_` entry names the
/// `from_array` instance for that collection's length — nothing in the
/// source spells those calls, so this is where they are requested.
auto checker::reify_value(const comptime::value &value, type_id type,
                          source_span span, reify_mode mode)
    -> std::optional<reified_value> {
  using shape = reified_value::shape;
  if (type == k_unknown_type || type == k_error_type) {
    return std::nullopt;
  }
  // A refinement is its base at run time.
  const auto entry = session_.types_.entry(session_.types_.strip_refinement(
      settle(type))); // copy: types are interned below
  auto result = reified_value{.type = type};
  const auto reify_parts = [&](std::span<const comptime::value> items,
                               std::span<const type_id> item_types) -> bool {
    if (items.size() != item_types.size()) {
      return false;
    }
    for (size_t i = 0; i < items.size(); ++i) {
      auto part = reify_value(items[i], item_types[i], span, mode);
      if (!part.has_value()) {
        return false;
      }
      result.parts.push_back(std::move(*part));
    }
    return true;
  };
  switch (value.kind) {
  case comptime::value_kind::integer:
  case comptime::value_kind::floating:
  case comptime::value_kind::boolean:
  case comptime::value_kind::string: {
    // A number whose literal leaf is still open keeps the leaf, which is
    // solved or defaulted before checking ends (see `checker::finish`).
    const auto open_number = entry.kind == type_kind::type_var_kind &&
                             value.kind != comptime::value_kind::string;
    // A `string` is its text: each run-time read builds a new one from the
    // literal, which the reader owns.
    const auto owned_text = value.kind == comptime::value_kind::string &&
                            session_.types_.is_owned_string(type);
    if (!open_number && !owned_text &&
        (entry.kind != type_kind::builtin_kind ||
         (value.kind == comptime::value_kind::string) !=
             (entry.name == "str"))) {
      return std::nullopt;
    }
    result.leaf = value;
    return result;
  }
  case comptime::value_kind::struct_instance: {
    const auto *decl_fields = struct_fields_of(entry);
    if (decl_fields == nullptr || decl_fields->size() != value.fields.size()) {
      return std::nullopt;
    }
    result.kind = shape::structure;
    for (const auto &field : *decl_fields) {
      const auto found = value.fields.find(field.name);
      const auto field_type = struct_field_type(entry, field.name);
      if (found == value.fields.end() || !field_type.has_value()) {
        return std::nullopt;
      }
      auto part = reify_value(found->second, *field_type, span, mode);
      if (!part.has_value()) {
        return std::nullopt;
      }
      result.names.push_back(field.name);
      result.parts.push_back(std::move(*part));
    }
    return result;
  }
  case comptime::value_kind::variant_instance: {
    if (mode == reify_mode::inline_only) {
      return std::nullopt;
    }
    // `option` and `result` have no declaration to read variants from; their
    // payloads are the generic arguments.
    if (entry.kind == type_kind::builtin_generic_kind &&
        ((entry.name == "option" && entry.args.size() == 1) ||
         (entry.name == "result" && entry.args.size() == 2))) {
      const auto &tag = value.variant_tag;
      const auto is_option = entry.name == "option";
      auto payload = std::vector<type_id>{};
      if (tag == (is_option ? "some" : "ok")) {
        payload.push_back(entry.args[0]);
      } else if (!is_option && tag == "err") {
        payload.push_back(entry.args[1]);
      } else if (!is_option || tag != "none") {
        return std::nullopt;
      }
      result.kind = shape::variant;
      result.names.push_back(tag);
      if (!reify_parts(value.elements, payload)) {
        return std::nullopt;
      }
      return result;
    }
    const auto *variant = find_variant(entry, value.variant_tag);
    if (variant == nullptr) {
      return std::nullopt;
    }
    result.kind = shape::variant;
    result.names.push_back(value.variant_tag);
    const auto payload = variant_payload_types(entry, *variant);
    if (!reify_parts(value.elements, payload)) {
      return std::nullopt;
    }
    return result;
  }
  case comptime::value_kind::list:
    break;
  default:
    return std::nullopt;
  }
  if (mode == reify_mode::inline_only) {
    return std::nullopt;
  }
  if (entry.kind == type_kind::tuple_kind) {
    result.kind = shape::tuple;
    if (!reify_parts(value.elements, entry.args)) {
      return std::nullopt;
    }
    return result;
  }
  if (entry.kind == type_kind::array_kind) {
    result.kind = shape::array;
    const auto element_types =
        std::vector<type_id>(value.elements.size(), entry.result);
    if (!reify_parts(value.elements, element_types)) {
      return std::nullopt;
    }
    return result;
  }
  auto literal = ast::make<ast::array_expr>();
  literal->span = span;
  auto target = type;
  const auto element = resolve_array_literal_conversion(*literal, target);
  if (!element.has_value() || mentions_type_var(target)) {
    session_.array_literal_conversions_.erase(literal.get());
    return std::nullopt;
  }
  const auto length = static_cast<uint64_t>(value.elements.size());
  session_.array_literal_conversions_[literal.get()].array_type =
      array_with_length(*element, session_.types_.const_value(
                                      session_.types_.usize_type(), length));
  instantiate_from_array_for(*literal, target, length);
  result.kind = shape::collection;
  result.conversion = literal.get();
  session_.static_conversion_literals_.push_back(std::move(literal));
  const auto element_types =
      std::vector<type_id>(value.elements.size(), *element);
  if (!reify_parts(value.elements, element_types)) {
    return std::nullopt;
  }
  return result;
}

/// Records a *value* use of a value parameter (`return n`, `for i in 0..n`)
/// inside a const-generic instance as the constant that instance was made
/// for, as a static value (`session_.static_values_`), which lowering builds
/// instead of loading a local: a value parameter is passed at compile time,
/// so nothing at run time holds `n`. In the template (where `n` is
/// still symbolic) `session_.const_param_values_` is empty and this does
/// nothing, which is correct: the template is never lowered.
auto checker::record_const_param_reference(const ast::ident_expr &ident,
                                           type_id type) -> void {
  const auto it = session_.const_param_values_.find(ident.name);
  if (it == session_.const_param_values_.end()) {
    // A template's own value parameter: each instance has its constant.
    if (function_.current_template_ != nullptr) {
      const auto abstract =
          template_abstract_params_.find(function_.current_template_);
      if (abstract != template_abstract_params_.end() &&
          abstract->second.contains(ident.name)) {
        defer_to_instances(
            ident, [this, &ident, type](instance_subst &subst) -> void {
              record_const_param_reference(*clone_of(subst, &ident),
                                           substitute_type(type, subst));
            });
      }
    }
    return;
  }
  const auto value = session_.types_.is_boolean(type)
                         ? comptime::value::make_bool(it->second != 0)
                         : comptime::value::make_int(it->second);
  if (auto reified = reify_value(value, type, ident.span)) {
    session_.static_values_.insert_or_assign(&ident, std::move(*reified));
  }
}

/// Runs a call to a comptime-only `static def` instance
/// (`session_.comptime_only_functions_`) reached from run-time code, which
/// never lowers such an instance, through `decl` (the template) and the
/// call's type arguments. This is the one rule for folding a call whose
/// arguments are known: its result, of any type with a run-time form, is
/// written into the program as a static value in place of the call.
auto checker::try_fold_comptime_only_call(const ast::call_expr &call,
                                          const ast::func_decl &decl,
                                          type_id result_type,
                                          const type_scope &type_slots)
    -> std::optional<reified_value> {
  // The call runs the instance its type arguments name.
  auto type_args = type_param_comptime_values(decl.type_params, type_slots);
  // A UFCS call's receiver is the first argument (`check_call` records it
  // before folding).
  const auto found = session_.resolved_callees_.find(&call);
  const auto *receiver = found != session_.resolved_callees_.end()
                             ? found->second.receiver
                             : nullptr;
  const auto result = comptime_eval_.try_eval_ordinary_call(
      decl, call, std::move(type_args), receiver);
  if (!result.has_value()) {
    return std::nullopt;
  }
  return reify_value(*result, result_type, call.span);
}

auto checker::fold_static_call(const ast::call_expr &call,
                               const ast::func_decl &decl, type_id result_type,
                               const type_scope &type_slots) -> bool {
  // Compile-time code runs the call itself when it runs (see
  // `check_function`), and a template's own copy of the call is folded by
  // each of its instances.
  if (function_.in_comptime_only_function_ || comptime_expr_depth_ > 0 ||
      !session_.comptime_only_functions_.contains(&decl) ||
      function_.current_template_ != nullptr) {
    return false;
  }
  if (!call_error_floors_.empty() &&
      errors_emitted_ > call_error_floors_.back()) {
    return false;
  }
  if (auto folded =
          try_fold_comptime_only_call(call, decl, result_type, type_slots)) {
    session_.folded_comptime_calls_.insert_or_assign(&call, std::move(*folded));
    return true;
  }
  // In a block `static for`, an argument may read a loop binding, which has
  // a value only in each iteration: the call is folded there.
  if (function_.static_for_block_depth_ > 0) {
    cache_.static_for_calls_.insert_or_assign(
        &call, cache_state::static_for_call{.decl = &decl,
                                      .result_type = result_type,
                                      .type_slots = type_slots});
    return false;
  }
  report_unfoldable_static_call(call, decl);
  return false;
}

auto checker::report_unfoldable_static_call(const ast::call_expr &call,
                                            const ast::func_decl &decl)
    -> void {
  error_with_help(
      call.span,
      std::format("this call to the `static def` `{}` cannot run at compile "
                  "time",
                  decl.name),
      "evaluated while compiling",
      std::format("A `static def` runs only while the program is compiled, so "
                  "every argument of a call to it must be known then (a "
                  "literal, a `static`, or a `static for` binder), and its "
                  "result must be a value the program can hold, not a "
                  "closure, quoted syntax, or a type. To call `{}` at run "
                  "time, drop `static` from its declaration.",
                  decl.name));
}

} // namespace cinder::semantic::detail
