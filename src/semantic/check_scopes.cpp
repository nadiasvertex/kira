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

auto checker::self_names_type() -> bool {
  const auto found = find_value_in_scopes("self");
  return function_.self_type_ != k_unknown_type && found.binding == nullptr &&
         found.blocked_by == nullptr;
}

auto checker::report_self_is_no_value(source_span span) -> void {
  error_with_help(
      span, "`self` is a value only in a method that has a `self` parameter",
      "this function is called with no value of the type",
      "Make `self` the first parameter, or take the value as a parameter with "
      "a name of its own. Without a `self` parameter, `self` names the type: "
      "`self.make()` calls a function of the type that has no `self` either.");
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

auto checker::readings_of_path(const std::vector<std::string> &path) const
    -> std::vector<path_reading> {
  auto readings = std::vector<path_reading>{};
  if (path.empty()) {
    return readings;
  }
  const auto read_as = [&](std::vector<std::string> absolute) -> void {
    absolute = index_.resolve_path(std::move(absolute));
    if (absolute.size() < 2) {
      return;
    }
    auto member = std::move(absolute.back());
    absolute.pop_back();
    if (const auto *owner = index_.find_module(join_strings(absolute, "."))) {
      readings.push_back({.owner = owner, .member = std::move(member)});
    }
  };
  if (path.front() == "super") {
    if (auto absolute = absolute_module_path(path, scope_path())) {
      read_as(*std::move(absolute));
    }
    return readings;
  }
  if (path.size() < 2) {
    return readings;
  }
  if (const auto *binding = find_import(path.front())) {
    auto through_import = import_target(*binding);
    through_import.insert(through_import.end(), path.begin() + 1, path.end());
    read_as(std::move(through_import));
  }
  if (root_visible_without_import(visibility_module(), path.front())) {
    read_as(path);
  }
  if (file_.module_ != nullptr) {
    auto relative = split_module_name(file_.module_->module_name);
    relative.insert(relative.end(), path.begin(), path.end());
    read_as(std::move(relative));
  }
  return readings;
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

auto checker::imports_in_scope() const
    -> const std::vector<const import_binding *> & {
  const auto [entry, added] = cache_.imports_in_scope_.try_emplace(
      std::tuple{file_.file_id_.uses(), file_.module_,
                 static_cast<file_id_type>(file_.file_id_)});
  auto &found = entry->second;
  if (!added) {
    return found;
  }
  for (const auto *use = file_.file_id_.uses(); use != nullptr;
       use = use->outer) {
    found.push_back(&use->binding);
  }
  if (file_.module_ != nullptr) {
    for (const auto &binding : file_.module_->functor_imports) {
      found.push_back(&binding);
    }
  }
  found.append_range(index_.imports_seen_from(file_.file_id_, scope_path()));
  std::ranges::stable_partition(found, [](const auto *binding) -> bool {
    return !binding->is_wildcard && !binding->from_wildcard;
  });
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
  const auto errors_before = diag_.error_count();
  validate_use(
      use_decl_record{.decl = &use,
                      .importer_module_name = scope_path(),
                      .location = {.file_id = file_.file_id_, .span = use.span},
                      .file_id = file_.file_id_},
      graph(), diag_, file_has_errors_);
  if (diag_.error_count() != errors_before) {
    return std::nullopt;
  }
  auto bindings = std::vector<import_binding>{};
  for (auto &binding : bindings_of_use(use, scope_path())) {
    bindings.append_range(
        index_.settle_import(std::move(binding), file_.file_id_));
  }
  return bindings;
}

auto checker::check_local_use_name(const import_binding &binding) -> bool {
  if (binding.is_wildcard || binding.from_wildcard) {
    return true;
  }
  const auto &name = binding.local_name;
  const auto target = join_strings(import_target(binding), ".");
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
                                                visibility_module(), name,
                                                file_.file_id_)
                     : nullptr) {
    // The module's own declaration may be what the `use` imports.
    if (append_module_name(visibility_module(), name) == target) {
      return true;
    }
    meaning = std::format("a {} of the module `{}`", symbol->kind_name,
                          visibility_module());
    declared = symbol->location;
  } else if (const auto *other = find_named_import(name)) {
    const auto imported = join_strings(import_target(*other), ".");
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

auto checker::note_submodule_import(diagnostic &diag,
                                    std::string_view name) const -> void {
  const auto written = index_.imports.find(file_.file_id_);
  if (written == index_.imports.end()) {
    return;
  }
  const auto found = std::ranges::find_if(
      written->second, [&](const import_binding &binding) -> bool {
        return !binding.is_wildcard && !binding.from_wildcard &&
               binding.local_name == name &&
               !is_same_or_descendant_module(scope_path(), binding.scope);
      });
  if (found != written->second.end()) {
    diag.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("`{}` is imported here, for the module `{}` "
                               "only",
                               name, found->scope),
                   file_.file_id_)
            .with_label(found->span, "not visible outside that module"));
  }
}

auto checker::note_private_in_wildcard(diagnostic &diag,
                                       std::string_view name) const -> void {
  const auto key = std::string(name);
  for (const auto *binding : imports_in_scope()) {
    const auto *source =
        binding->is_wildcard
            ? index_.find_module(join_strings(binding->path, "."))
            : nullptr;
    if (source != nullptr && source->declares(key) &&
        !source->shows(key, scope_path(), file_.file_id_)) {
      diag.children.push_back(
          diagnostic(diagnostic_level::note,
                     std::format("`{0}` declares `{1}` without `pub`, so `use "
                                 "{0}.*` does not bring it in",
                                 source->module_name, name),
                     file_.file_id_)
              .with_label(binding->span, "brings in what is `pub`"));
      return;
    }
  }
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
    if (const auto original = import_target(*binding);
        !original.empty() && original.back() == name) {
      return binding;
    }
  }
  return nullptr;
}

auto checker::find_import(std::string_view name) const
    -> const import_binding * {
  const auto &imports = imports_in_scope();
  const auto found =
      std::ranges::find_if(imports, [&](const auto *binding) -> bool {
        return !binding->is_wildcard && binding->local_name == name;
      });
  return found != imports.end() ? *found : nullptr;
}

auto checker::find_named_import(std::string_view name) const
    -> const import_binding * {
  const auto *binding = find_import(name);
  return binding != nullptr && !binding->from_wildcard ? binding : nullptr;
}

auto checker::import_source_module(const import_binding &binding) const
    -> const module_members * {
  return binding.leaf_name.empty()
             ? nullptr
             : index_.find_module(join_strings(binding.path, "."));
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
  note_submodule_import(diag, name);
  note_private_in_wildcard(diag, name);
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

/// A function the compiler builds each call of, which has no declaration.
auto checker::is_compiler_function_name(std::string_view name) -> bool {
  return name == "assert" || name == "size_of" || name == "align_of" ||
         name == "needs_drop" || name == "ptr_cast" || name == "args" ||
         name == "env" || name == "min" || name == "max" ||
         name == "slice_from_raw_parts" || name == "slice_mut_from_raw_parts" ||
         name == "str_from_raw_parts";
}

auto checker::find_module_scope_value(std::string_view name) const
    -> std::optional<module_value_ref> {
  const auto in =
      [&](const module_members &members,
          const std::string &member) -> std::optional<module_value_ref> {
    if (const auto *function = members.find_function(member, file_.file_id_)) {
      return module_value_ref{.function = function->decl,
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
  // An import of something else by this name is what the name means.
  if (const auto *binding = find_named_import(name);
      binding != nullptr &&
      (file_.module_ == nullptr || !in(*file_.module_, std::string(name)))) {
    const auto *source = import_source_module(*binding);
    return source != nullptr ? in(*source, binding->leaf_name) : std::nullopt;
  }
  return look_up_name(name, file_.module_, in);
}

/// Resolves a value-position identifier through, in order: a variant
/// constructor (if `@`-prefixed); a local binding or `self`; the current
/// module's functions/statics; an imported name; a prelude/type-like name;
/// a bare (un-`@`-prefixed) variant spelling; or reports undefined-name.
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
    report_self_is_no_value(ident.span);
    return k_error_type;
  }

  if (const auto value = find_module_scope_value(name)) {
    if (value->function != nullptr) {
      return infer_function_value(ident, *value->function, value->owner,
                                  expected);
    }
    const auto type = static_binding_type(*value->static_binding, value->owner);
    record_static_read(ident, *value->static_binding, {}, type, value->owner);
    return type;
  }
  if (find_import(name) != nullptr) {
    return k_unknown_type;
  }

  if (const auto found = find_callable_decl(name)) {
    return infer_function_value(ident, *found->decl, found->owner, expected);
  }
  if (is_compiler_function_name(name)) {
    return infer_function_lambda(ident, name, k_unknown_type, expected);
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

/// Resolves and caches a `static` binding's type.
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
  if (is_being_evaluated(decl)) {
    // The type is what is being worked out: with it known, the lookup above
    // answers.
    report_cycle(decl, decl.span, static_file(decl, owner));
    return k_error_type;
  }
  if (decl.type_annotation == nullptr && decl.initializer != nullptr &&
      !decl.initializer->has_error) {
    check_static_binding_early(decl, owner);
    if (const auto it = cache_.static_types_.find(&decl);
        it != cache_.static_types_.end()) {
      return it->second;
    }
  }
  auto type = k_unknown_type;
  if (decl.type_annotation != nullptr) {
    const auto guard =
        evaluation_guard(*this, decl, static_file(decl, owner));
    type = resolve_type(*decl.type_annotation,
                        resolve_ctx{.module = owner,
                                    .param_bindings = nullptr,
                                    .use_type_param_stack = false,
                                    .quiet = true});
  }
  return cache_.static_types_.emplace(&decl, type).first->second;
}

auto checker::static_file(const ast::static_decl &decl,
                          const module_members *owner) const -> file_id_type {
  const auto *declaring = owner != nullptr ? owner : file_.module_;
  if (declaring == nullptr) {
    return file_.file_id_;
  }
  const auto listed = declaring->statics.find(decl.name);
  return listed != declaring->statics.end() && listed->second.decl == &decl
             ? listed->second.file_id
             : file_.file_id_;
}

/// Checks an unannotated `static let` ahead of its place in file order, as
/// its declaration would be: in its own module and file, with none of the
/// body being checked right now in scope. `check_static_decl` then skips
/// it when file order reaches it.
auto checker::check_static_binding_early(const ast::static_decl &decl,
                                         const module_members *owner) -> void {
  at_module_level(owner != nullptr ? *owner : *file_.module_,
                  static_file(decl, owner),
                  [&] -> void { check_static_decl(decl); });
  cache_.early_checked_static_bindings_.insert(&decl);
}

auto checker::is_being_evaluated(const ast::node &subject) const -> bool {
  return std::ranges::contains(cache_.evaluating_, &subject,
                               &cache_state::evaluation::subject);
}

auto checker::report_cycle(const ast::node &subject, source_span read,
                           file_id_type read_file) -> void {
  const auto &all = cache_.evaluating_;
  const auto first = std::ranges::find(all, &subject,
                                       &cache_state::evaluation::subject);
  const auto cycle = std::vector<cache_state::evaluation>(first, all.end());
  if (cycle.empty()) {
    return;
  }
  const auto name = [](const cache_state::evaluation &step) -> std::string {
    const auto *decl = ast::as<const ast::static_decl>(step.subject);
    return decl != nullptr ? std::format("`{}`", decl->name)
                           : std::string("the value in this type");
  };
  const auto place = [](const cache_state::evaluation &step) -> source_span {
    const auto *decl = ast::as<const ast::static_decl>(step.subject);
    return decl != nullptr && decl->initializer != nullptr
               ? decl->initializer->span
               : step.subject->span;
  };
  const auto needs = [&](std::size_t at) -> std::string {
    if (cycle.size() == 1 && cycle.front().subject->kind !=
                                 ast::node_kind::static_decl) {
      return "itself";
    }
    return name(cycle[(at + 1) % cycle.size()]);
  };
  auto diag = diagnostic(
      diagnostic_level::error,
      ast::as<const ast::static_decl>(&subject) != nullptr
          ? std::format("the value of {} depends on itself", name(cycle[0]))
          : std::string("the value in this type depends on itself"),
      cycle.front().file);
  diag.with_label(place(cycle.front()), std::format("this needs {}", needs(0)));
  for (std::size_t at = 1; at < cycle.size(); ++at) {
    diag.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("{} needs {}", name(cycle[at]), needs(at)),
                   cycle[at].file)
            .with_label(place(cycle[at]),
                        std::format("this needs {}", needs(at))));
  }
  // A function the last one calls reads it.
  const auto within = place(cycle.back());
  if (read_file != cycle.back().file || read.start < within.start ||
      read.end > within.end) {
    if (ast::as<const ast::static_decl>(&subject) == nullptr ||
        read != subject.span) {
      diag.children.push_back(
          diagnostic(diagnostic_level::note,
                     std::format("{} is asked for here", name(cycle[0])),
                     read_file)
              .with_label(read, "while it is being worked out"));
    }
  }
  diag.with_help("Every value has to be known before the ones that use it. "
                 "Write one of them without the others.");
  emit_diag(diag);
  for (const auto &step : cycle) {
    if (static_cast<size_t>(step.file) < file_has_errors_.size()) {
      file_has_errors_[step.file] = true;
    }
    if (const auto *decl = ast::as<const ast::static_decl>(step.subject)) {
      cache_.static_binding_values_.insert_or_assign(decl, std::nullopt);
      cache_.failed_static_bindings_.insert(decl);
      cache_.static_types_.emplace(decl, k_error_type);
    } else {
      cache_.type_constants_.insert_or_assign(step.subject, std::nullopt);
    }
  }
  mark_error();
}

/// Ensures `decl`'s compile-time value is evaluated, then returns it — or
/// `nullptr` if there's no initializer, it already failed to check, or
/// evaluation itself failed. Skips re-evaluating (and potentially
/// re-diagnosing) an initializer a forward reference already resolved: a
/// name's *first* reference in file-checking order might be an ordinary
/// expression far from the `static let`'s own declaration, and every
/// reference needs the same confluent, order-independent evaluation the
/// rest of this compile-time subsystem already guarantees.
///
/// `owner` is the module declaring `decl` when that may not be the module
/// being checked.
auto checker::ensure_static_binding_evaluated(const ast::static_decl &decl,
                                              const module_members *owner)
    -> const comptime::value * {
  if (decl.initializer == nullptr || decl.initializer->has_error ||
      decl.name.empty()) {
    return nullptr;
  }
  // The initializer runs on the VM, which lowers it from what checking it
  // recorded, so a reference reached before file order checks the
  // declaration checks it now. Checking it evaluates it too.
  if (!cache_.static_binding_values_.contains(&decl)) {
    if (is_being_evaluated(decl)) {
      return nullptr;
    }
    if (bodies_phase_ &&
        !session_.node_types_.contains(decl.initializer.get()) &&
        !cache_.early_checked_static_bindings_.contains(&decl)) {
      check_static_binding_early(decl, owner);
    }
  }
  return evaluate_static_binding(decl, owner);
}

/// Memoized per *declaration*, never by bare name: a parent module and an
/// inline submodule may each declare `static limit`.
///
/// The initializer is evaluated in the context of the module declaring it —
/// module, file, and imports — so a dotted name inside it
/// (`classify_dotted_root`) reads the way it would at the declaration, not
/// at whichever reference happened to reach it first.
auto checker::evaluate_static_binding(const ast::static_decl &decl,
                                      const module_members *owner)
    -> const comptime::value * {
  if (const auto it = cache_.static_binding_values_.find(&decl);
      it != cache_.static_binding_values_.end()) {
    // A failed initializer was reported in its own file; the file reading
    // it must not be lowered either.
    if (cache_.failed_static_bindings_.contains(&decl)) {
      mark_error();
    }
    return it->second.has_value() ? &*it->second : nullptr;
  }
  const auto errors_before = diag_.error_count();
  const auto evaluated = [&] -> comptime::value {
    if (owner == nullptr || owner == file_.module_) {
      return comptime_eval_.evaluate(*decl.initializer);
    }
    return in_module_context(
        *owner, static_file(decl, owner), [&] -> comptime::value {
          return comptime_eval_.evaluate(*decl.initializer);
        });
  }();
  if (evaluated.is_error()) {
    cache_.static_binding_values_.insert_or_assign(&decl, std::nullopt);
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
  if (!check_static_functions(decl, evaluated, owner)) {
    cache_.static_binding_values_.insert_or_assign(&decl, std::nullopt);
    cache_.failed_static_bindings_.insert(&decl);
    mark_error();
    return nullptr;
  }
  return &*cache_.static_binding_values_.insert_or_assign(&decl, evaluated)
               .first->second;
}

auto checker::finish_static_reads(const ast::static_decl &decl) -> void {
  const auto found = cache_.early_reads_.find(&decl);
  if (found == cache_.early_reads_.end()) {
    return;
  }
  const auto reads = std::move(found->second);
  cache_.early_reads_.erase(found);
  for (const auto &read : reads) {
    [[maybe_unused]] const auto done =
        in_module_context(*read.module, read.file, [&] -> bool {
          record_static_read(*read.reference, decl, read.path,
                             settle(read.type), read.owner);
          return true;
        });
  }
}

auto checker::report_early_read(const ast::node &code) -> bool {
  if (cache_.early_reads_.empty()) {
    return false;
  }
  for (const auto &[decl, reads] : cache_.early_reads_) {
    if (!is_being_evaluated(*decl)) {
      continue;
    }
    for (const auto &read : reads) {
      auto inside = false;
      ast::walk(code, [&](const ast::node &node) -> bool {
        inside = inside || &node == read.reference;
        return !inside;
      });
      if (inside) {
        report_cycle(*decl, read.reference->span, read.file);
        return true;
      }
    }
  }
  return false;
}

auto checker::each_function(const comptime::value &value,
                            const std::function<void(const ast::node &)> &visit)
    -> void {
  if (value.kind == comptime::value_kind::function) {
    visit(*value.function);
    return;
  }
  for (const auto &part : value.elements) {
    each_function(part, visit);
  }
  for (const auto &[name, part] : value.fields) {
    each_function(part, visit);
  }
}

/// The functions a `static let` holds are in the finished program too, so
/// none may need the compiler to run. Reports one that does and answers
/// `false`.
auto checker::check_static_functions(const ast::static_decl &decl,
                                     const comptime::value &value,
                                     const module_members *owner) -> bool {
  const ast::node *compile_time = nullptr;
  auto name = std::string{};
  each_function(value, [&](const ast::node &function) -> void {
    if (const auto *named = ast::as<const ast::func_decl>(&function)) {
      if (session_.comptime_only_functions_.contains(named)) {
        compile_time = decl.initializer.get();
        name = named->name;
      }
      return;
    }
    ast::walk(function, [&](const ast::node &node) -> bool {
      const auto callee =
          session_.resolved_callees_.find(ast::as<const ast::call_expr>(&node));
      if (callee != session_.resolved_callees_.end() &&
          session_.comptime_only_functions_.contains(callee->second.decl)) {
        compile_time = &node;
        name = callee->second.decl->name;
      }
      return compile_time == nullptr;
    });
  });
  const auto file = static_file(decl, owner);
  if (compile_time != nullptr) {
    const auto saved_file = std::exchange(file_.file_id_, file);
    error_with_help(
        compile_time->span,
        std::format("a function in a `static let` cannot need the `static "
                    "def` `{}`",
                    name),
        "runs only while the program is compiled",
        std::format("The finished program can call a function a `static let` "
                    "holds, and it does not have `{}`. Write `{}` as a `def`, "
                    "or keep the result of calling it in a `static let` and "
                    "use that.",
                    name, name));
    file_.file_id_ = saved_file;
    return false;
  }
  return true;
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
  const auto *listed = owner->function_of(decl);
  if (listed == nullptr) {
    return fn_type_of(decl, owner);
  }
  const auto saved_file = file_.file_id_;
  file_.file_id_ = listed->file_id;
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
    if (!cache_.static_binding_values_.contains(&decl) &&
        is_being_evaluated(decl)) {
      if (comptime_expr_depth_ > 0) {
        report_cycle(decl, reference.span, file_.file_id_);
      } else {
        cache_.early_reads_[&decl].push_back(cache_state::early_read{
            .reference = &reference,
            .path = {path.begin(), path.end()},
            .type = type,
            .owner = owner,
            .module = file_.module_,
            .file = file_.file_id_});
      }
    }
    return;
  }
  const auto &owner_module =
      owner != nullptr ? owner->module_name : file_.module_name_;
  const auto *part = static_part(*value, path);
  if (part == nullptr) {
    session_.unreadable_static_refs_[&reference] = decl.name;
    return;
  }
  auto home = std::exchange(
      cache_.static_home_,
      cache_state::static_home{.name = decl.name, .module = owner_module});
  // A whole static that only its global holds is read from there, also by a
  // read that takes a value.
  auto reified = reify_value(*part, type, reference.span,
                             path.empty() ? reify_mode::inline_only
                                          : reify_mode::any);
  const auto plain = reified.has_value() &&
                     reified->kind == reified_value::shape::scalar &&
                     !session_.types_.is_owned_string(settle(type));
  auto global = std::optional<std::string>{};
  if (!plain || cache_.borrowed_operand_ == &reference) {
    global = reify_static_global(
        decl, *value, path.empty() ? type : static_binding_type(decl, owner),
        owner_module);
  }
  cache_.static_home_ = std::move(home);
  if (global.has_value()) {
    session_.static_global_refs_[&reference] = *global;
    if (reified.has_value()) {
      session_.static_part_paths_[&reference] = {path.begin(), path.end()};
    }
  }
  if (reified.has_value()) {
    session_.static_values_.insert_or_assign(&reference, std::move(*reified));
    return;
  }
  if (global.has_value()) {
    return;
  }
  // Quoted syntax has no run-time form; compile-time code asks for it.
  if (path.empty() && value->fragment != nullptr) {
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

/// Stores a `static let` as a global built once from its compile-time value.
/// Memoized per declaration in `session_.static_global_defs_` (mirroring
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

auto checker::static_referent(const comptime::value &value, type_id type,
                              source_span span)
    -> std::optional<reified_value> {
  if (!cache_.static_home_.has_value()) {
    return std::nullopt;
  }
  const auto home = *cache_.static_home_;
  const auto key = std::pair{&value, type};
  auto found = cache_.static_referent_names_.find(key);
  if (found == cache_.static_referent_names_.end()) {
    auto decl = ast::make<ast::static_decl>();
    decl->name = home.name;
    decl->span = span;
    const auto name = reify_static_global(*decl, value, type, home.module);
    if (!name.has_value()) {
      return std::nullopt;
    }
    session_.static_global_defs_.at(decl.get()).referent =
        session_.static_referents_.size();
    session_.static_referents_.push_back(std::move(decl));
    found = cache_.static_referent_names_.emplace(key, *name).first;
  }
  auto result = reified_value{.kind = reified_value::shape::reference};
  result.names = {found->second, home.module};
  return result;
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
  // The evaluator reads a reference as the value it points at.
  if (entry.kind == type_kind::ref_kind) {
    if (entry.is_mut) {
      return std::nullopt;
    }
    auto pointer = static_referent(value, entry.result, span);
    if (pointer.has_value()) {
      pointer->type = type;
    }
    return pointer;
  }
  switch (value.kind) {
  case comptime::value_kind::unit:
    if (!session_.types_.is_unit(settle(type))) {
      return std::nullopt;
    }
    result.leaf = value;
    return result;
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
  case comptime::value_kind::function:
    if (entry.kind != type_kind::fn_kind) {
      return std::nullopt;
    }
    result.leaf = value;
    return result;
  default:
    return std::nullopt;
  }
  auto holds_function = false;
  if (entry.kind == type_kind::tuple_kind) {
    each_function(value, [&](const ast::node &) { holds_function = true; });
  }
  if (mode == reify_mode::inline_only && !holds_function) {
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

auto checker::infer_static_expr(const ast::static_expr &expr,
                                type_id expected) -> type_id {
  // Compile-time code runs the operand with the code around it.
  if (function_.in_comptime_only_function_ || comptime_expr_depth_ > 0) {
    return infer_expr(*expr.operand, expected);
  }
  const auto errors_before = errors_reported_;
  // What the operand reads of a loop around it is not read by code that runs.
  auto loops = std::exchange(cache_.static_for_yields_, {});
  const auto type = as_comptime_expr(
      [&] -> type_id { return infer_expr(*expr.operand, expected); });
  cache_.static_for_yields_ = std::move(loops);
  if (errors_reported_ != errors_before) {
    return type;
  }
  if (const auto read = run_time_name_in(*expr.operand)) {
    error_with_help(read->second,
                    std::format("a `static` expression cannot use `{}`, whose "
                                "value is known only when the program runs",
                                read->first),
                    "not known while compiling",
                    "Its value is worked out once, while the program is "
                    "compiled. It can use numbers, `static let`s, and "
                    "functions given such values. Without `static`, this is "
                    "worked out each time it runs.");
    return type;
  }
  // Running it settles a number's type, so what the place wants is said
  // first. A mismatch is reported by that place.
  if (!session_.types_.is_unknown(expected)) {
    static_cast<void>(accept(type, expected, nullptr));
  }
  // In a `static for` it is run once per iteration.
  if (!cache_.static_for_yields_.empty()) {
    cache_.static_for_exprs_.insert_or_assign(&expr, type);
    return type;
  }
  // Where a parameter decides it, each instance has a value of its own.
  if (function_.current_template_ != nullptr &&
      (mentions_template_param(type) || names_generic_param(*expr.operand))) {
    defer_to_instances(
        expr, [this, &expr, type](instance_subst &subst) -> void {
          const auto &copy = *clone_of(subst, &expr);
          if (auto value =
                  static_expr_value(copy, substitute_type(type, subst))) {
            session_.static_values_.insert_or_assign(&copy, std::move(*value));
          }
        });
    return type;
  }
  if (auto value = static_expr_value(expr, type)) {
    session_.static_values_.insert_or_assign(&expr, std::move(*value));
  }
  return settle(type);
}

auto checker::run_time_name_in(const ast::expr &expr, int depth)
    -> std::optional<std::pair<std::string, source_span>> {
  auto own = std::unordered_set<std::string>{};
  ast::walk(expr, [&](const ast::node &node) -> bool {
    if (const auto *bound = ast::as<const ast::binding_pattern>(&node)) {
      own.insert(bound->name);
    }
    return true;
  });
  auto found = std::optional<std::pair<std::string, source_span>>{};
  ast::walk(expr, [&](const ast::node &node) -> bool {
    auto name = std::string{};
    if (const auto *ident = ast::as<const ast::ident_expr>(&node)) {
      name = ident->name;
    } else if (const auto *path = ast::as<const ast::module_path_expr>(&node);
               path != nullptr && !path->segments.empty()) {
      name = path->segments.front();
    }
    if (found.has_value() || node.kind == ast::node_kind::quote_expr) {
      return false;
    }
    if (name.empty() || own.contains(name) ||
        lookup_type_param(name).has_value()) {
      return true;
    }
    const auto *binding = find_value_in_scopes(name).binding;
    if (binding == nullptr ||
        session_.static_loop_bindings_.contains(
            std::pair{binding->span.start, binding->span.end})) {
      return true;
    }
    if (binding->initializer == nullptr || depth > 64 ||
        run_time_name_in(*binding->initializer, depth + 1).has_value()) {
      found = std::pair{name, node.span};
    }
    return !found.has_value();
  });
  return found;
}

auto checker::names_generic_param(const ast::expr &expr, int depth) -> bool {
  auto found = false;
  const auto reads = [&](const std::string &name) -> void {
    if (name == "self" || lookup_type_param(name).has_value()) {
      found = true;
      return;
    }
    const auto *binding = find_value_in_scopes(name).binding;
    found = found || (binding != nullptr &&
                      (binding->initializer == nullptr || depth > 64 ||
                       names_generic_param(*binding->initializer, depth + 1)));
  };
  ast::walk(expr, [&](const ast::node &node) -> bool {
    if (const auto *ident = ast::as<const ast::ident_expr>(&node)) {
      reads(ident->name);
    } else if (const auto *path = ast::as<const ast::module_path_expr>(&node);
               path != nullptr && !path->segments.empty()) {
      reads(path->segments.front());
    } else if (const auto *type = ast::as<const ast::named_type>(&node);
               type != nullptr && !type->path.empty()) {
      reads(type->path.front());
    }
    return !found;
  });
  return found;
}

auto checker::static_expr_value(const ast::static_expr &expr, type_id type)
    -> std::optional<reified_value> {
  const auto errors_before = diag_.error_count();
  comptime_eval_.set_file(file_.file_id_);
  const auto value = comptime_eval_.evaluate(*expr.operand);
  if (value.is_error()) {
    mark_error();
    return std::nullopt;
  }
  auto reified = reify_value(value, settle(type), expr.span);
  if (!reified.has_value() && diag_.error_count() == errors_before) {
    error_with_help(expr.span,
                    "the finished program cannot hold the value of this "
                    "`static` expression",
                    std::format("this is `{}`",
                                session_.types_.display(settle(type))),
                    "Its value can be made of numbers, booleans, strings, "
                    "functions, arrays, lists, tuples, structs and variants. "
                    "Quoted syntax and types exist only while the program is "
                    "compiled.");
  }
  return reified;
}

auto checker::fold_static_exprs(const static_for_unrolling &unrolling,
                                const ast::node &written,
                                static_for_iteration &iteration) -> bool {
  auto ok = true;
  ast::walk(written, [&](const ast::node &node) -> bool {
    // One in a loop inside is run by that loop's iterations.
    if (const auto *inner = ast::as<const ast::static_decl>(&node);
        !ok || node.kind == ast::node_kind::func_decl ||
        node.kind == ast::node_kind::quote_expr ||
        (inner != nullptr &&
         (inner->decl_kind == ast::static_decl_kind::for_block ||
          inner->decl_kind == ast::static_decl_kind::for_inline))) {
      return false;
    }
    const auto *expr = ast::as<const ast::static_expr>(&node);
    const auto found = expr != nullptr ? cache_.static_for_exprs_.find(expr)
                                       : cache_.static_for_exprs_.end();
    if (found == cache_.static_for_exprs_.end()) {
      return true;
    }
    const auto *copy = ast::as<const ast::static_expr>(unrolling.clone(expr));
    auto value = copy != nullptr
                     ? static_expr_value(*copy,
                                         unrolling.substitute(found->second))
                     : std::nullopt;
    if (value.has_value()) {
      iteration.folded.insert_or_assign(copy, std::move(*value));
    }
    ok = value.has_value();
    return false;
  });
  return ok;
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
