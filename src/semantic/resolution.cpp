#include "resolution.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <map>
#include <ranges>
#include <utility>

#include "src/parser/ast_traversal.h"
#include "src/semantic/receiver.h"

namespace cinder::semantic {
/// Whether a path rooted at `root` may be read as absolute from
/// `current_module_name` without any import: the module's own root (which
/// is how every ancestor, and everything they declare, is reached) or `std`.
/// Every other root module needs a `use` — the "Visible Modules" section of
/// `spec/specification/01-core/12-modules-and-imports.md`. Keeping the
/// visible set this small is what makes a name clash decidable from the
/// referring file alone: a module no file mentions can't collide with it.
auto root_visible_without_import(std::string_view current_module_name,
                                 std::string_view root) -> bool {
  return root == module_root_name(current_module_name) || root == "std";
}

namespace {

/// Marks `file_id` as failing, tolerating an out-of-range id.
auto mark_file_has_error(std::vector<bool> &file_has_errors,
                         file_id_type file_id) -> void {
  if (static_cast<size_t>(file_id) >= file_has_errors.size()) {
    return;
  }
  file_has_errors[file_id] = true;
}

} // namespace

/// Whether some declaration of `name` in `owner` may be named by code in
/// `module_name` and `file_id`. A type and a function may share a name, and
/// one that is visible is enough. True when `owner` has no such name.
auto names_visible_member(const semantic_resolution_index &index,
                          std::string_view owner, std::string_view name,
                          std::string_view module_name, file_id_type file_id)
    -> bool {
  const auto *scope = find_module_scope(index, owner);
  if (scope == nullptr) {
    return true;
  }
  auto declared = false;
  for (const auto id : scope->symbols) {
    const auto *symbol = find_semantic_symbol(index.session, id);
    if (symbol == nullptr || symbol->name != name) {
      continue;
    }
    // A function is checked where it is used, by the rule that also knows an
    // `intrinsic def` (`checker::check_function_visible`).
    if (symbol->kind == semantic_symbol_kind::function_symbol ||
        is_visible_from(symbol->visibility, owner, symbol->location.file_id,
                        module_name, file_id)) {
      return true;
    }
    declared = true;
  }
  return !declared;
}

/// Reports `symbol`, which `owner` declares without `pub`, named from a
/// module that does not see it.
auto emit_private_name(const semantic_symbol &symbol, std::string_view owner,
                       source_location location, diagnostic_bag &diag,
                       std::vector<bool> &file_has_errors) -> void {
  const auto in_file = symbol.visibility == ast::visibility::file;
  auto hidden = diagnostic(
      diagnostic_level::error,
      std::format("the {} `{}` is private to {}", symbol.kind_name, symbol.name,
                  in_file ? std::string("the file that declares it")
                          : std::format("module `{}`", owner)),
      location.file_id);
  hidden.with_label(location.span,
                    std::format("this {} is not `pub`", symbol.kind_name));
  hidden.children.push_back(
      diagnostic(diagnostic_level::note,
                 std::format("`{}` is declared here", symbol.name),
                 symbol.location.file_id)
          .with_label(symbol.location.span,
                      in_file ? "`file`: only this file can name it"
                              : "no `pub`: only its own module, and the "
                                "modules inside that one, can name it"));
  hidden.with_help(std::format(
      "To let other modules name it, write `pub` in front of the "
      "declaration of `{}`. Otherwise use something of `{}` that is `pub`.",
      symbol.name, owner));
  diag.emit(hidden);
  mark_file_has_error(file_has_errors, location.file_id);
}

namespace {

/// Whether some declaration of `name` in `owner` is `pub`.
auto declares_pub_member(const semantic_resolution_index &index,
                         std::string_view owner, std::string_view name)
    -> bool {
  const auto *scope = find_module_scope(index, owner);
  return scope != nullptr &&
         std::ranges::any_of(scope->symbols, [&](const symbol_id id) -> bool {
           const auto *symbol = find_semantic_symbol(index.session, id);
           return symbol != nullptr && symbol->name == name &&
                  symbol->visibility == ast::visibility::pub;
         });
}

/// Reports a `pub use` of a declaration that is not `pub`.
auto emit_private_reexport(const semantic_symbol &symbol,
                           std::string_view owner, source_location location,
                           diagnostic_bag &diag,
                           std::vector<bool> &file_has_errors) -> void {
  auto refused = diagnostic(
      diagnostic_level::error,
      std::format("`pub use` cannot offer the {} `{}`, which is not `pub`",
                  symbol.kind_name, symbol.name),
      location.file_id);
  refused.with_label(location.span,
                     "this offers the name to every module that imports it");
  refused.children.push_back(
      diagnostic(diagnostic_level::note,
                 std::format("`{}` is declared here", symbol.name),
                 symbol.location.file_id)
          .with_label(symbol.location.span, "no `pub`"));
  refused.with_help(std::format(
      "Write `pub` in front of the declaration of `{}` in `{}`, or write "
      "`use` without `pub` to use the name here only.",
      symbol.name, owner));
  diag.emit(refused);
  mark_file_has_error(file_has_errors, location.file_id);
}

/// Emits the "import does not resolve in this session" diagnostic, noting
/// the nearest declared module when one exists.
auto emit_unresolved_import(const module_session_index &index,
                            const use_decl_record &import_record,
                            std::string_view imported_module_name,
                            source_span import_span, diagnostic_bag &diag,
                            std::vector<bool> &file_has_errors) -> void {
  auto unresolved = diagnostic(
      diagnostic_level::error,
      std::format("import `{}` does not resolve in this compilation session",
                  imported_module_name),
      import_record.file_id);
  unresolved.with_label(import_span, "unresolved in-session import");

  if (const auto anchor =
          find_nearest_module_anchor(index, imported_module_name)) {
    unresolved.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("session-owned module `{}` is declared here",
                               anchor->module_name),
                   anchor->location.file_id)
            .with_label(anchor->location.span, "nearest declared module"));
  }

  unresolved.with_help(
      std::format("Check the spelling of `{}`, or add the file that declares "
                  "it to the program.",
                  imported_module_name));
  diag.emit(unresolved);
  mark_file_has_error(file_has_errors, import_record.file_id);
}

/// Emits the "module is not visible from module" diagnostic when an import
/// target exists but its visibility excludes the importer.
auto emit_inaccessible_import(const submodule_declaration_record &declaration,
                              const use_decl_record &import_record,
                              std::string_view imported_module_name,
                              source_span import_span, diagnostic_bag &diag,
                              std::vector<bool> &file_has_errors) -> void {
  auto inaccessible = diagnostic(
      diagnostic_level::error,
      std::format("module `{}` is not visible from module `{}`",
                  imported_module_name, import_record.importer_module_name),
      import_record.file_id);
  inaccessible.with_label(import_span, "imported here");
  inaccessible.children.push_back(
      diagnostic(
          diagnostic_level::note,
          std::format("module `{}` is declared here with `{}` visibility",
                      imported_module_name,
                      visibility_name(declaration.visibility)),
          declaration.location.file_id)
          .with_label(declaration.location.span,
                      "restricted module declaration"));
  inaccessible.with_help(
      visibility_help(declaration.visibility, declaration.parent_module_name));
  diag.emit(inaccessible);
  mark_file_has_error(file_has_errors, import_record.file_id);
}

/// Validates one imported module path: it must exist in the session, must
/// not be blocked by an upstream error, and (if it is declared as a
/// submodule) must be visible to the importer. Returns whether the target
/// is usable.
auto validate_import_target(const module_session_index &index,
                            const use_decl_record &import_record,
                            std::string_view imported_module_name,
                            source_span import_span, diagnostic_bag &diag,
                            std::vector<bool> &file_has_errors) -> bool {
  if (!session_contains_module(index, imported_module_name)) {
    emit_unresolved_import(index, import_record, imported_module_name,
                           import_span, diag, file_has_errors);
    return false;
  }

  if (module_resolution_blocked_by_errors(index, imported_module_name,
                                          file_has_errors)) {
    return false;
  }

  const auto *declaration = find_submodule_declaration_by_name(
      index.submodule_declarations, imported_module_name);
  if (declaration == nullptr) {
    return true;
  }

  if (has_file_error(file_has_errors, declaration->parent_file_id)) {
    return false;
  }

  if (!is_import_visible(*declaration, import_record.importer_module_name,
                         import_record.file_id)) {
    emit_inaccessible_import(*declaration, import_record, imported_module_name,
                             import_span, diag, file_has_errors);
    return false;
  }

  return true;
}

/// Emits the "module has no member" diagnostic for a `use` whose leaf names
/// neither a submodule nor a declaration of the resolved parent module,
/// suggesting the closest declared name when one is similar.
auto emit_missing_import_member(const module_session_index &index,
                                const semantic_resolution_index &semantic_index,
                                const use_decl_record &import_record,
                                std::string_view parent_module_name,
                                std::string_view member_name,
                                source_span import_span, diagnostic_bag &diag,
                                std::vector<bool> &file_has_errors) -> void {
  auto missing = diagnostic(diagnostic_level::error,
                            std::format("module `{}` has no member named `{}`",
                                        parent_module_name, member_name),
                            import_record.file_id);
  missing.with_label(import_span,
                     std::format("not declared in `{}`", parent_module_name));

  if (const auto anchor =
          find_nearest_module_anchor(index, parent_module_name)) {
    missing.children.push_back(
        diagnostic(
            diagnostic_level::note,
            std::format("module `{}` is declared here", anchor->module_name),
            anchor->location.file_id)
            .with_label(anchor->location.span, "imported module"));
  }

  auto candidates = std::vector<std::string>{};
  if (const auto *scope =
          find_module_scope(semantic_index, parent_module_name)) {
    for (const auto symbol : scope->symbols) {
      if (const auto *record =
              find_semantic_symbol(semantic_index.session, symbol)) {
        candidates.push_back(record->name);
      }
    }
  }
  if (const auto suggestion = best_suggestion(member_name, candidates)) {
    missing.with_help(std::format(
        "Did you mean `{}`? Only names declared in `{}` can be imported "
        "from it.",
        *suggestion, parent_module_name));
  } else {
    missing.with_help(std::format(
        "Declare `{}` in module `{}` before importing it, or import a name "
        "that module already declares.",
        member_name, parent_module_name));
  }
  diag.emit(missing);
  mark_file_has_error(file_has_errors, import_record.file_id);
}

/// One name a declaration list declares.
struct declared_name {
  std::string name;
  std::string kind_name; ///< "function", "type parameter", ...
  source_location location;
  symbol_namespace name_space = symbol_namespace::module_type_namespace;
  /// A `file def`: no other file sees the name.
  bool file_function = false;
};

/// Whether `item` is a `file def`.
auto is_file_function(const ast::node &item) -> bool {
  const auto *function = ast::as<const ast::func_decl>(&item);
  return function != nullptr && function->visibility == ast::visibility::file;
}

/// The one report of a repeated name: at `current`, with a note at the
/// declaration that had the name first.
auto emit_repeated_name(const declared_name &current,
                        const declared_name &previous, std::string message,
                        std::string help, diagnostic_bag &diag,
                        std::vector<bool> &file_has_errors) -> void {
  auto repeated = diagnostic(diagnostic_level::error, std::move(message),
                             current.location.file_id);
  repeated.with_label(
      current.location.span,
      std::format("duplicate {} declaration", current.kind_name));
  repeated.children.push_back(
      diagnostic(diagnostic_level::note,
                 std::format("`{}` was first declared here as {} {}",
                             previous.name,
                             previous.kind_name.starts_with('a') ? "an" : "a",
                             previous.kind_name),
                 previous.location.file_id)
          .with_label(
              previous.location.span,
              std::format("previous {} declaration", previous.kind_name)));
  repeated.with_help(std::move(help));
  diag.emit(repeated);
  mark_file_has_error(file_has_errors, current.location.file_id);
}

/// Reports each name of a list, all of one kind, that an earlier entry has.
/// `where` is what holds the list: "this `impl` block".
auto report_repeated_names(const std::vector<declared_name> &names,
                           std::string_view where, std::string_view help,
                           diagnostic_bag &diag,
                           std::vector<bool> &file_has_errors) -> void {
  for (auto it = names.begin(); it != names.end(); ++it) {
    const auto previous =
        std::ranges::find_if(names.begin(), it, [&](const auto &seen) -> bool {
          return seen.name == it->name && seen.kind_name == it->kind_name;
        });
    if (previous != it) {
      emit_repeated_name(*it, *previous,
                         std::format("{} has two {}s named `{}`", where,
                                     it->kind_name, it->name),
                         std::string(help), diag, file_has_errors);
    }
  }
}

/// The type parameters `node` declares.
auto type_params_of(const ast::node &node, file_id_type file_id)
    -> std::vector<declared_name> {
  auto names = std::vector<declared_name>{};
  const auto add = [&](const auto &params) -> void {
    for (const auto &param : params) {
      names.push_back({.name = param.name,
                       .kind_name = "type parameter",
                       .location = {.file_id = file_id, .span = param.span}});
    }
  };
  switch (node.kind) {
  case ast::node_kind::func_decl:
    add(ast::cast<const ast::func_decl>(node).type_params);
    break;
  case ast::node_kind::type_decl:
    add(ast::cast<const ast::type_decl>(node).type_params);
    break;
  case ast::node_kind::trait_decl:
    add(ast::cast<const ast::trait_decl>(node).type_params);
    break;
  case ast::node_kind::impl_decl:
    add(ast::cast<const ast::impl_decl>(node).type_params);
    break;
  case ast::node_kind::extend_decl:
    add(ast::cast<const ast::extend_decl>(node).type_params);
    break;
  case ast::node_kind::concept_decl:
    add(ast::cast<const ast::concept_decl>(node).params);
    break;
  case ast::node_kind::sub_module_decl:
    add(ast::cast<const ast::sub_module_decl>(node).type_params);
    break;
  default:
    break;
  }
  return names;
}

/// The members of an `impl`, `extend`, `trait` or `signature` block and what
/// to call the block, or null for any other item.
auto members_of_block(const ast::node &item)
    -> std::pair<const std::vector<ast::ptr<ast::node>> *, std::string_view> {
  switch (item.kind) {
  case ast::node_kind::impl_decl:
    return {&ast::cast<const ast::impl_decl>(item).items, "this `impl` block"};
  case ast::node_kind::extend_decl:
    return {&ast::cast<const ast::extend_decl>(item).items,
            "this `extend` block"};
  case ast::node_kind::trait_decl:
    return {&ast::cast<const ast::trait_decl>(item).items, "this trait"};
  case ast::node_kind::signature_decl:
    return {&ast::cast<const ast::signature_decl>(item).items,
            "this signature"};
  default:
    return {nullptr, {}};
  }
}

/// The name a member of a block or a module declares, if it declares one.
auto declared_name_of(const ast::node &item, file_id_type file_id)
    -> std::optional<declared_name> {
  const auto associated = [&](const auto &type) -> declared_name {
    return {.name = type.name,
            .kind_name = "associated type",
            .location = {.file_id = file_id, .span = item.span}};
  };
  if (const auto *decl = ast::as<ast::associated_type_decl_node>(&item)) {
    return associated(decl->value);
  }
  if (const auto *def = ast::as<ast::associated_type_def_node>(&item)) {
    return associated(def->value);
  }
  if (const auto symbol = module_scope_symbol(item, file_id)) {
    return declared_name{.name = symbol->name,
                         .kind_name = symbol->kind_name,
                         .location = symbol->location,
                         .name_space = symbol->name_space,
                         .file_function = is_file_function(item)};
  }
  return std::nullopt;
}

/// The declarations of each module, over every file of the session: the files
/// of one module share its names. Values and types are apart, since the place
/// a name is written in tells a value from a type.
using module_names =
    std::map<std::pair<std::string, symbol_namespace>,
             std::unordered_map<std::string, std::vector<declared_name>>>;

/// Whether no use could mean either of two declarations of one name: each is
/// a `file def`, in a file of its own.
auto are_seen_apart(const declared_name &one, const declared_name &other)
    -> bool {
  return one.file_function && other.file_function &&
         one.location.file_id != other.location.file_id;
}

/// Reports a receiver written `mut self: &t`. The type says that the method
/// only reads the value, so the `mut` would promise a change it cannot make.
auto report_mut_on_shared_self(const ast::node &item, file_id_type file_id,
                               diagnostic_bag &diag,
                               std::vector<bool> &file_has_errors) -> void {
  const auto *method = ast::as<const ast::func_decl>(&item);
  if (method == nullptr ||
      declared_receiver(*method) != receiver_mode::shared) {
    return;
  }
  const auto &self = method->params.front();
  if (self.type_annotation == nullptr ||
      !ast::cast<const ast::binding_pattern>(*self.pattern).is_mut) {
    return;
  }
  const auto borrow = self.type_annotation->span;
  auto refused = diagnostic(
      diagnostic_level::error,
      std::format("`self` of `{}` is `mut`, but its type only lets the method "
                  "read it",
                  method->name),
      file_id);
  refused.with_label(borrow, "`&` borrows the value for reading");
  refused.with_help("To change the value, borrow it with `&mut`: "
                    "`self: &mut ...`, or `mut self` for short. To only read "
                    "it, remove the `mut`.");
  refused.with_fix("borrow with `&mut`",
                   source_span{.start = borrow.start, .end = borrow.start + 1},
                   "&mut ");
  diag.emit(refused);
  mark_file_has_error(file_has_errors, file_id);
}

/// Reports the names repeated in a module, in its blocks, and in the type
/// parameter lists of its declarations. Descends into inline submodules and
/// parameterized modules under their own qualified name.
auto validate_repeated_names(const std::vector<ast::ptr<ast::node>> &items,
                             const std::string &module_name,
                             file_id_type file_id, module_names &names,
                             diagnostic_bag &diag,
                             std::vector<bool> &file_has_errors) -> void {
  const auto check_type_params = [&](const ast::node &node) -> void {
    auto listed = type_params_of(node, file_id);
    std::erase_if(listed, [](const declared_name &param) -> bool {
      return param.name.empty() || param.name == "_";
    });
    report_repeated_names(listed, "this list",
                          "The name could mean either of them. Rename or "
                          "remove one.",
                          diag, file_has_errors);
  };
  const auto submodule =
      semantic_symbol_kind_name(semantic_symbol_kind::submodule_symbol);
  for (const auto &item : items) {
    if (item == nullptr || item->has_error) {
      continue;
    }
    check_type_params(*item);

    if (const auto current = declared_name_of(*item, file_id);
        current.has_value() && !current->name.empty()) {
      auto &seen = names[{module_name, current->name_space}][current->name];
      const auto clash = std::ranges::find_if(
          seen, [&](const declared_name &other) -> bool {
            return !are_seen_apart(*current, other);
          });
      const auto first = clash == seen.end();
      const auto previous = first ? *current : *clash;
      seen.push_back(*current);
      // `module c` may stand in more than one file of its parent, and a value
      // named like a submodule is reported with what makes the pair ambiguous
      // (`validate_module_name_conflicts`).
      const auto submodules =
          std::ranges::count(std::array{current->kind_name, previous.kind_name},
                             std::string(submodule));
      const auto elsewhere =
          submodules == 1 ||
          (submodules == 2 && previous.location.file_id != file_id);
      if (!first && !elsewhere) {
        emit_repeated_name(
            *current, previous,
            std::format("duplicate declaration name `{}` in module `{}`",
                        current->name, module_name),
            current->file_function != previous.file_function &&
                    current->kind_name == previous.kind_name
                ? "Only one of them is a `file def`, so the code of its file "
                  "sees both. Rename one of them."
            : current->kind_name == "function" &&
                    previous.kind_name == "function"
                ? "A module has one function of each name. Rename one of "
                  "them. To have one function take several types, give it a "
                  "type parameter, or declare a trait and an `impl` for each "
                  "type."
                : "Give each declaration of a module a name of its own.",
            diag, file_has_errors);
      }
    }

    if (const auto [members, where] = members_of_block(*item);
        members != nullptr) {
      auto listed = std::vector<declared_name>{};
      for (const auto &member : *members) {
        if (member == nullptr || member->has_error) {
          continue;
        }
        check_type_params(*member);
        report_mut_on_shared_self(*member, file_id, diag, file_has_errors);
        if (auto name = declared_name_of(*member, file_id)) {
          listed.push_back(std::move(*name));
        }
      }
      report_repeated_names(listed, where,
                            "A use says only the name, so it could not tell "
                            "the two apart. Rename or remove one of them.",
                            diag, file_has_errors);
    }
    if (item->kind == ast::node_kind::sub_module_decl) {
      const auto &decl = ast::cast<const ast::sub_module_decl>(*item);
      validate_repeated_names(decl.items,
                              append_module_name(module_name, decl.name),
                              file_id, names, diag, file_has_errors);
    }
  }
}

/// Outcome of trying to resolve a qualified path against the session.
enum class qualified_path_status : uint8_t {
  resolved,   ///< The path names a declared module or module-scope symbol.
  unresolved, ///< No prefix of the path names a declared module.
  blocked,    ///< A prefix resolved, but its file already has a recorded error.
};

/// Result of matching a (possibly relative) qualified path against the
/// session's known modules and their symbols.
struct qualified_path_resolution {
  qualified_path_status status =
      qualified_path_status::unresolved; ///< Overall outcome.
  std::string absolute_path{}; ///< Absolute path text that was checked.
  std::string
      containing_module_name{}; ///< Longest module-path prefix that resolved.
  size_t resolved_module_prefix =
      0; ///< Segment count consumed by that module prefix.
  const module_scope_symbol_record *symbol =
      nullptr; ///< Symbol the remaining segment named, if any.
  /// Set when the path's first segment names a root module this program
  /// declares but the referring module cannot see — see
  /// `root_visible_without_import`. The diagnostic then points at the
  /// missing `use` instead of at the path's contents.
  std::string invisible_root{};
};

/// Ambient state threaded through the qualified-path validation walk: the
/// fully-qualified module and file the currently-visited node belongs to.
struct semantic_walk_context {
  std::string module_name;
  file_id_type file_id = 0;
  /// The enclosing *file*'s import aliases, owned by `validate_qualified_
  /// paths` for the length of the walk. Borrowed rather than copied because
  /// an inline submodule inherits its file's imports unchanged.
  const module_alias_map *aliases = nullptr;
  /// The names of the type parameters of every enclosing declaration.
  std::vector<std::string> type_params{};
};

/// The names of the type parameters `node` declares.
auto declared_type_params(const ast::node &node) -> std::vector<std::string> {
  return type_params_of(node, 0) | std::views::transform(&declared_name::name) |
         std::ranges::to<std::vector>();
}

/// Only multi-segment or `super`-rooted named-type paths are qualified
/// references worth resolving here; a single unqualified segment is an
/// ordinary type name handled elsewhere.
auto should_validate_named_type_path(const ast::named_type &type) -> bool {
  if (type.path.empty()) {
    return false;
  }
  // `self.output` names an associated type on the implementing/self type,
  // not a module-qualified path; that reference is resolved and validated
  // by the semantic checker, which knows the enclosing trait/impl.
  if (type.path.front() == "self") {
    return false;
  }
  return type.path.front() == "super" || type.path.size() > 1;
}

/// Only a `super`-rooted or session-owned dotted path is a module
/// reference worth resolving here; anything else may be an external
/// namespace this session doesn't know about.
auto should_validate_module_reference(const ast::module_path_expr &expr,
                                      const module_session_index &index)
    -> bool {
  return !expr.segments.empty() &&
         (expr.segments.front() == "super" ||
          session_owns_root_module(index, expr.segments.front()));
}

/// Prefers `resolved` over `blocked` over `unresolved`, then the longer
/// matched module prefix, then a candidate that stopped at a known symbol —
/// used to pick the best of several relative/absolute interpretations of
/// one path.
auto is_better_resolution_candidate(const qualified_path_resolution &candidate,
                                    const qualified_path_resolution &current)
    -> bool {
  if (candidate.status != current.status) {
    if (candidate.status == qualified_path_status::resolved) {
      return true;
    }
    if (current.status == qualified_path_status::resolved) {
      return false;
    }
    if (candidate.status == qualified_path_status::blocked) {
      return true;
    }
    if (current.status == qualified_path_status::blocked) {
      return false;
    }
  }

  if (candidate.resolved_module_prefix != current.resolved_module_prefix) {
    return candidate.resolved_module_prefix > current.resolved_module_prefix;
  }
  return candidate.symbol != nullptr && current.symbol == nullptr;
}

/// Resolves an already-absolute segment list against the session: follows any
/// `pub use` on the way (`program_index::resolve_path`), finds the longest
/// prefix that names a declared module, then (if segments remain)
/// looks up the next segment as a module-scope symbol.
auto resolve_absolute_qualified_path(const module_graph &graph,
                                     const std::vector<std::string> &path,
                                     const std::vector<bool> &file_has_errors)
    -> qualified_path_resolution {
  auto result = qualified_path_resolution{
      .status = qualified_path_status::unresolved,
      .absolute_path = join_strings(path, "."),
      .containing_module_name = {},
      .resolved_module_prefix = 0,
      .symbol = nullptr,
  };

  const auto absolute_segments = graph.program.resolve_path(path);
  if (absolute_segments.empty()) {
    result.status = qualified_path_status::resolved;
    return result;
  }

  for (size_t i = 1; i <= absolute_segments.size(); ++i) {
    const auto prefix = join_module_path_prefix(absolute_segments, i);
    if (!session_contains_module(graph.session, prefix)) {
      continue;
    }

    result.resolved_module_prefix = i;
    result.containing_module_name = prefix;
  }

  if (result.resolved_module_prefix == 0) {
    return result;
  }

  if (module_resolution_blocked_by_errors(
          graph.session, result.containing_module_name, file_has_errors)) {
    result.status = qualified_path_status::blocked;
    return result;
  }

  if (result.resolved_module_prefix == absolute_segments.size()) {
    result.status = qualified_path_status::resolved;
    return result;
  }

  result.symbol = find_module_scope_symbol(
      graph.semantic, result.containing_module_name,
      absolute_segments[result.resolved_module_prefix]);
  if (result.symbol == nullptr) {
    return result;
  }

  if (result.resolved_module_prefix + 1 == absolute_segments.size()) {
    result.status = qualified_path_status::resolved;
  }

  return result;
}

/// Resolves a named-type path, which may start with `super` (relative to
/// the current module's parent), be implicitly relative to the current
/// module, be absolute if its root is a session-owned module, or lead with a
/// name one of the file's imports bound — trying each interpretation and
/// keeping the better one.
auto resolve_named_type_path(const module_graph &graph,
                             std::string_view current_module_name,
                             const std::vector<std::string> &path,
                             const std::vector<bool> &file_has_errors,
                             const module_alias_map *aliases = nullptr)
    -> qualified_path_resolution {
  if (path.empty()) {
    return qualified_path_resolution{.status = qualified_path_status::resolved};
  }

  if (path.front() == "super") {
    const auto absolute = absolute_module_path(path, current_module_name);
    return absolute.has_value() ? resolve_absolute_qualified_path(
                                      graph, *absolute, file_has_errors)
                                : qualified_path_resolution{};
  }

  auto best = qualified_path_resolution{};

  auto relative_segments = split_module_name(current_module_name);
  relative_segments.insert(relative_segments.end(), path.begin(), path.end());
  auto relative = resolve_absolute_qualified_path(graph, relative_segments,
                                                  file_has_errors);
  best = std::move(relative);

  const auto session_root =
      session_owns_root_module(graph.session, path.front());
  const auto root_visible =
      root_visible_without_import(current_module_name, path.front());
  if (session_root && root_visible) {
    auto absolute =
        resolve_absolute_qualified_path(graph, path, file_has_errors);
    if (is_better_resolution_candidate(absolute, best)) {
      best = std::move(absolute);
    }
  }

  // Through the file's own imports last, and only as an improvement: after
  // `use p.q`, the `q` in `q.holder` is the imported module, not a submodule
  // of the current one. Without this the relative reading is the only one
  // tried, and the path is reported unresolved while naming an absolute path
  // (`app.q.holder`) the user never wrote — pointing them at declaring the
  // symbol locally rather than at the import that already brought it in.
  if (aliases != nullptr) {
    if (const auto alias = aliases->find(path.front());
        alias != aliases->end()) {
      auto aliased = alias->second;
      aliased.insert(aliased.end(), path.begin() + 1, path.end());
      auto through_import =
          resolve_absolute_qualified_path(graph, aliased, file_has_errors);
      if (is_better_resolution_candidate(through_import, best)) {
        best = std::move(through_import);
      }
    }
  }

  if (best.status == qualified_path_status::unresolved && session_root &&
      !root_visible &&
      (aliases == nullptr || !aliases->contains(path.front()))) {
    best.invisible_root = path.front();
  }
  return best;
}

/// Resolves a module-qualified value reference. Unlike named-type paths,
/// these are only reached here when already known to be `super`-rooted or
/// rooted at a session-owned module name (see
/// `should_validate_module_reference`), so no relative-path guessing is
/// needed. An import binding that name wins; otherwise the root must be
/// visible without one.
/// A value-position path may run past the member it names when that member
/// is a `static`: `geo.origin.y` is the module `geo`, its `static origin`,
/// then field access (spec "Dotted Names", rule 3 — the rest of the path is
/// resolved inside the module, and inside a value that means fields). The
/// checker types the projection; this only stops the path from being
/// reported as running past a declaration.
auto accept_static_field_projection(qualified_path_resolution result)
    -> qualified_path_resolution {
  if (result.status == qualified_path_status::unresolved &&
      result.symbol != nullptr &&
      result.symbol->kind == semantic_symbol_kind::static_binding_symbol) {
    result.status = qualified_path_status::resolved;
  }
  return result;
}

auto resolve_module_reference_path(const module_graph &graph,
                                   std::string_view current_module_name,
                                   const std::vector<std::string> &path,
                                   const std::vector<bool> &file_has_errors,
                                   const module_alias_map *aliases)
    -> qualified_path_resolution {
  if (path.empty()) {
    return qualified_path_resolution{.status = qualified_path_status::resolved};
  }

  if (path.front() == "super") {
    const auto absolute = absolute_module_path(path, current_module_name);
    return absolute.has_value() ? resolve_absolute_qualified_path(
                                      graph, *absolute, file_has_errors)
                                : qualified_path_resolution{};
  }

  if (aliases != nullptr) {
    if (const auto alias = aliases->find(path.front());
        alias != aliases->end()) {
      auto aliased = alias->second;
      aliased.insert(aliased.end(), path.begin() + 1, path.end());
      return resolve_absolute_qualified_path(graph, aliased, file_has_errors);
    }
  }
  if (!root_visible_without_import(current_module_name, path.front())) {
    return qualified_path_resolution{.absolute_path = join_strings(path, "."),
                                     .invisible_root = path.front()};
  }
  return resolve_absolute_qualified_path(graph, path, file_has_errors);
}

/// Emits the "`super` has no parent module here" diagnostic for a `super`-
/// rooted path used from a top-level (parentless) module.
auto emit_invalid_super_path(std::string_view kind_name,
                             std::string_view path_text,
                             source_location location,
                             std::string_view module_name, diagnostic_bag &diag,
                             std::vector<bool> &file_has_errors) -> void {
  auto invalid =
      diagnostic(diagnostic_level::error,
                 std::format("{} `{}` cannot be resolved from root module `{}`",
                             kind_name, path_text, module_name),
                 location.file_id);
  invalid.with_label(location.span, "`super` has no parent module here");
  invalid.with_help("Use a session-owned module path, or remove the "
                    "parent-qualified prefix.");
  diag.emit(invalid);
  mark_file_has_error(file_has_errors, location.file_id);
}

/// Emits the "path does not resolve from module" diagnostic, adding a note
/// pointing at whichever declaration the path search got closest to (the
/// symbol it stopped at, or the nearest resolved module).
auto emit_unresolved_qualified_path(
    std::string_view kind_name, std::string_view path_text,
    source_location location, std::string_view module_name,
    const qualified_path_resolution &resolution, const module_graph &graph,
    diagnostic_bag &diag, std::vector<bool> &file_has_errors) -> void {
  auto unresolved =
      diagnostic(diagnostic_level::error,
                 std::format("{} `{}` does not resolve from module `{}`",
                             kind_name, path_text, module_name),
                 location.file_id);
  unresolved.with_label(location.span, std::format("unresolved {}", kind_name));

  if (!resolution.absolute_path.empty() &&
      resolution.absolute_path != path_text) {
    unresolved.children.emplace_back(
        diagnostic_level::note,
        std::format("checked absolute path `{}`", resolution.absolute_path),
        location.file_id);
  }

  if (resolution.symbol != nullptr) {
    unresolved.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("`{}` is declared here as a {}",
                               resolution.symbol->name,
                               resolution.symbol->kind_name),
                   resolution.symbol->location.file_id)
            .with_label(resolution.symbol->location.span,
                        "path stops at this declaration"));
  } else if (!resolution.containing_module_name.empty()) {
    if (const auto anchor = find_nearest_module_anchor(
            graph.session, resolution.containing_module_name)) {
      unresolved.children.push_back(
          diagnostic(
              diagnostic_level::note,
              std::format("module `{}` is declared here", anchor->module_name),
              anchor->location.file_id)
              .with_label(anchor->location.span, "nearest resolved module"));
    }
  }

  if (!resolution.invisible_root.empty()) {
    unresolved.with_help(std::format(
        "Module `{0}` exists, but `{1}` can't see it: from inside `{1}`, a "
        "path can start with `{2}` (this module's own root), `std`, or a "
        "name brought in by `use`. Add `use {0}` (or `use` the specific "
        "module you need) to this file.",
        resolution.invisible_root, module_name, module_root_name(module_name)));
  } else {
    unresolved.with_help(
        "Declare the referenced symbol in that module, or change the path to "
        "one that exists in this compilation session.");
  }
  diag.emit(unresolved);
  mark_file_has_error(file_has_errors, location.file_id);
}

/// Emits the "resolves to a X, not a type" diagnostic when a qualified type
/// path fully resolves but to a symbol kind that cannot be used as a type
/// (e.g. a function). A no-op if the resolution has no symbol to blame.
auto emit_non_type_qualified_path(std::string_view path_text,
                                  source_location location,
                                  const qualified_path_resolution &resolution,
                                  diagnostic_bag &diag,
                                  std::vector<bool> &file_has_errors) -> void {
  if (resolution.symbol == nullptr) {
    return;
  }

  auto wrong_kind = diagnostic(
      diagnostic_level::error,
      std::format("qualified type path `{}` resolves to a {}, not a type",
                  path_text, resolution.symbol->kind_name),
      location.file_id);
  wrong_kind.with_label(location.span, "used here as a type");
  wrong_kind.children.push_back(
      diagnostic(diagnostic_level::note,
                 std::format("`{}` is declared here as a {}",
                             resolution.symbol->name,
                             resolution.symbol->kind_name),
                 resolution.symbol->location.file_id)
          .with_label(
              resolution.symbol->location.span,
              std::format("{} declaration", resolution.symbol->kind_name)));
  wrong_kind.with_help("Type positions currently accept types, traits, "
                       "concepts, and modules only.");
  diag.emit(wrong_kind);
  mark_file_has_error(file_has_errors, location.file_id);
}

/// Reports what `resolution` found if code in `module_name` may not name it.
auto report_private_target(const qualified_path_resolution &resolution,
                           const module_graph &graph,
                           std::string_view module_name,
                           source_location location, diagnostic_bag &diag,
                           std::vector<bool> &file_has_errors) -> bool {
  if (resolution.symbol == nullptr ||
      names_visible_member(graph.semantic, resolution.containing_module_name,
                           resolution.symbol->name, module_name,
                           location.file_id)) {
    return false;
  }
  emit_private_name(*resolution.symbol, resolution.containing_module_name,
                    location, diag, file_has_errors);
  return true;
}

/// Resolves the qualified path of a named type (when it qualifies, see
/// `should_validate_named_type_path`) and reports an invalid `super`, an
/// unresolved path, or a target that is not a type.
auto validate_named_type_path(const ast::named_type &named,
                              const semantic_walk_context &context,
                              const module_graph &graph, diagnostic_bag &diag,
                              std::vector<bool> &file_has_errors) -> void {
  if (!should_validate_named_type_path(named) || named.path.empty()) {
    return;
  }
  // `T.item` is an associated type of the type parameter `T`; the checker
  // knows the bounds that say which.
  if (std::ranges::contains(context.type_params, named.path.front())) {
    return;
  }

  const auto path_text = join_strings(named.path, ".");
  const auto location = source_location{
      .file_id = context.file_id,
      .span = named.span,
  };

  if (!absolute_module_path(named.path, context.module_name).has_value()) {
    emit_invalid_super_path("qualified type path", path_text, location,
                            context.module_name, diag, file_has_errors);
    return;
  }

  const auto resolution = resolve_named_type_path(
      graph, context.module_name, named.path, file_has_errors, context.aliases);
  if (resolution.status == qualified_path_status::blocked) {
    return;
  }
  if (resolution.status != qualified_path_status::resolved) {
    emit_unresolved_qualified_path("qualified type path", path_text, location,
                                   context.module_name, resolution, graph, diag,
                                   file_has_errors);
    return;
  }
  if (resolution.symbol != nullptr &&
      !can_resolve_named_type(resolution.symbol->kind)) {
    emit_non_type_qualified_path(path_text, location, resolution, diag,
                                 file_has_errors);
    return;
  }
  report_private_target(resolution, graph, context.module_name, location, diag,
                        file_has_errors);
}

/// Walks the tree under `node` looking for qualified type paths worth
/// checking. Only the kinds with their own rule are handled here; every
/// other node's children come from `ast::for_each_child`.
auto validate_ast_node(const ast::node &node,
                       const semantic_walk_context &context,
                       const module_graph &graph, diagnostic_bag &diag,
                       std::vector<bool> &file_has_errors) -> void;

/// Validates each item in `items` in order, skipping null entries.
auto validate_node_list(const std::vector<ast::ptr<ast::node>> &items,
                        const semantic_walk_context &context,
                        const module_graph &graph, diagnostic_bag &diag,
                        std::vector<bool> &file_has_errors) -> void {
  for (const auto &item : items) {
    if (item != nullptr) {
      validate_ast_node(*item, context, graph, diag, file_has_errors);
    }
  }
}

/// Validates the paths in the items of `module_name`, in `file_id`, with the
/// imports its code sees.
auto validate_module_paths(const std::vector<ast::ptr<ast::node>> &items,
                           const std::string &module_name, file_id_type file_id,
                           const module_graph &graph, diagnostic_bag &diag,
                           std::vector<bool> &file_has_errors) -> void {
  const auto aliases =
      module_aliases(graph.program.imports_seen_from(file_id, module_name));
  validate_node_list(items,
                     semantic_walk_context{.module_name = module_name,
                                           .file_id = file_id,
                                           .aliases = &aliases},
                     graph, diag, file_has_errors);
}

auto validate_ast_node(const ast::node &node,
                       const semantic_walk_context &context,
                       const module_graph &graph, diagnostic_bag &diag,
                       std::vector<bool> &file_has_errors) -> void {
  if (node.has_error) {
    return;
  }

  const auto recurse = [&](const ast::node &child) -> void {
    validate_ast_node(child, context, graph, diag, file_has_errors);
  };

  switch (node.kind) {
  case ast::node_kind::named_type: {
    // Type arguments first, then the path itself.
    ast::for_each_child(node, recurse);
    const auto *named = ast::as<ast::named_type>(&node);
    if (named != nullptr) {
      validate_named_type_path(*named, context, graph, diag, file_has_errors);
    }
    return;
  }

  case ast::node_kind::use_decl:
  case ast::node_kind::quote_expr:
  case ast::node_kind::quote_type:
    // Imports are validated by the import pass, and quoted code is not
    // resolved until it is spliced.
  case ast::node_kind::module_path_expr:
    // Deliberately not validated here: `a.b` is field access when `a` is a
    // binding in scope and a module reference otherwise, and only the
    // checker knows every binding in scope. It classifies the path and calls
    // `validate_module_reference` for the module-rooted ones — deciding
    // here instead, with no local scopes, is how a user `module s` once
    // broke every `for s in ...: s.field` in the standard library.
    // A struct-literal head (`q.holder { ... }`) is always a type path and
    // is resolved by the checker's `find_type_decl_by_path`.
    return;

  case ast::node_kind::sub_module_decl: {
    const auto *decl = ast::as<ast::sub_module_decl>(&node);
    if (decl == nullptr || decl->is_functor()) {
      // A functor's body references its module parameters (`DB.conn`), which
      // only resolve once instantiated. It is name-resolved and type-checked
      // per instantiation, so it is skipped here (see
      // `spec/module-values-design.md` §4).
      return;
    }
    validate_module_paths(decl->items,
                          append_module_name(context.module_name, decl->name),
                          context.file_id, graph, diag, file_has_errors);
    return;
  }

  default: {
    auto inner = context;
    inner.type_params.append_range(declared_type_params(node));
    // A `use` inside a function names modules for the statements after it.
    auto aliases = module_alias_map{};
    ast::for_each_child(node, [&](const ast::node &child) -> void {
      if (const auto *use = ast::as<const ast::use_decl>(&child);
          use != nullptr && !use->has_error) {
        auto bound = module_alias_map{};
        for (const auto &binding : bindings_of_use(*use, context.module_name)) {
          for (const auto &settled :
               graph.program.settle_import(binding, context.file_id)) {
            add_module_alias(settled, bound);
          }
        }
        if (inner.aliases != nullptr) {
          bound.insert(inner.aliases->begin(), inner.aliases->end());
        }
        aliases = std::move(bound);
        inner.aliases = &aliases;
      }
      validate_ast_node(child, inner, graph, diag, file_has_errors);
    });
    return;
  }
  }
}

} // namespace

auto add_module_alias(const import_binding &binding, module_alias_map &aliases)
    -> void {
  if (!binding.is_wildcard) {
    aliases.emplace(binding.local_name, import_target(binding));
  }
}

auto module_aliases(const std::vector<const import_binding *> &imports)
    -> module_alias_map {
  auto aliases = module_alias_map{};
  for (const auto *binding : imports) {
    add_module_alias(*binding, aliases);
  }
  return aliases;
}

/// For each module with a dotted parent, requires the parent's file to
/// declare it as a submodule, and rejects a submodule that is declared both
/// inline and as a separate external file.
auto validate_module_boundaries(const module_session_index &index,
                                diagnostic_bag &diag,
                                std::vector<bool> &file_has_errors) -> void {
  for (const auto &module_file : index.module_files) {
    if (module_file.parent_module_name.empty() ||
        has_file_error(file_has_errors, module_file.file_id)) {
      continue;
    }

    const auto *parent =
        find_module_file(index.module_files, module_file.parent_module_name);
    if (parent == nullptr || has_file_error(file_has_errors, parent->file_id)) {
      continue;
    }

    const auto *declaration = find_submodule_declaration(
        index.submodule_declarations, parent->file_id, module_file.module_name);
    if (declaration == nullptr) {
      auto missing = diagnostic(
          diagnostic_level::error,
          std::format("module `{}` is not declared by parent module `{}`",
                      module_file.module_name, parent->module_name),
          module_file.file_id);
      missing.with_label(module_file.location.span,
                         "child module defined here");
      missing.children.push_back(
          diagnostic(diagnostic_level::note,
                     std::format("parent module `{}` is declared here",
                                 parent->module_name),
                     parent->file_id)
              .with_label(parent->location.span, "parent module declaration"));
      missing.with_help(std::format(
          "Add `module {}` to `{}`, or stop compiling `{}` as a separate "
          "module.",
          module_file.child_name, parent->module_name,
          module_file.module_name));
      diag.emit(missing);

      mark_file_has_error(file_has_errors, module_file.file_id);
      mark_file_has_error(file_has_errors, parent->file_id);
      continue;
    }

    if (!declaration->is_inline) {
      continue;
    }

    auto conflict = diagnostic(
        diagnostic_level::error,
        std::format(
            "module `{}` is declared inline and cannot also be defined in a "
            "separate file",
            module_file.module_name),
        module_file.file_id);
    conflict.with_label(module_file.location.span,
                        "separate file module declaration");
    conflict.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("inline submodule `{}` is declared here",
                               module_file.child_name),
                   declaration->location.file_id)
            .with_label(declaration->location.span,
                        "inline submodule declaration"));
    conflict.with_help(std::format(
        "Keep `module {}:` inline in `{}` or move it to its own file, but "
        "not both.",
        module_file.child_name, parent->module_name));
    diag.emit(conflict);

    mark_file_has_error(file_has_errors, module_file.file_id);
    mark_file_has_error(file_has_errors, declaration->location.file_id);
  }
}

auto validate_import(const import_binding &binding,
                     const use_decl_record &import_record,
                     const module_graph &graph, diagnostic_bag &diag,
                     std::vector<bool> &file_has_errors) -> bool {
  const auto is_module = [&](const std::vector<std::string> &path) -> bool {
    return session_contains_module(graph.session, join_strings(path, "."));
  };
  const auto validate_module = [&](const std::vector<std::string> &path) {
    return validate_import_target(graph.session, import_record,
                                  join_strings(path, "."), binding.span, diag,
                                  file_has_errors);
  };
  const auto written = import_target(binding);
  const auto target = graph.program.resolve_path(written);
  if (binding.is_wildcard || is_module(target) || written.size() == 1) {
    return validate_module(target);
  }
  auto parent = target;
  const auto member = parent.back();
  parent.pop_back();
  if (!is_module(parent)) {
    emit_unresolved_import(graph.session, import_record,
                           join_strings(written, "."), binding.span, diag,
                           file_has_errors);
    return false;
  }
  // A re-exported name may come from a module that the importer cannot see.
  if (target == written && !validate_module(parent)) {
    return false;
  }
  const auto parent_name = join_strings(parent, ".");
  if (const auto *symbol =
          find_module_scope_symbol(graph.semantic, parent_name, member)) {
    if (names_visible_member(graph.semantic, parent_name, member,
                             import_record.importer_module_name,
                             import_record.file_id)) {
      // `pub use` offers the name to everyone, which only a `pub`
      // declaration allows.
      if (import_record.decl->visibility != ast::visibility::pub ||
          declares_pub_member(graph.semantic, parent_name, member)) {
        return true;
      }
      emit_private_reexport(*symbol, parent_name,
                            {.file_id = import_record.file_id,
                             .span = binding.span},
                            diag, file_has_errors);
      return false;
    }
    emit_private_name(*symbol, parent_name,
                      {.file_id = import_record.file_id, .span = binding.span},
                      diag, file_has_errors);
    return false;
  }
  emit_missing_import_member(graph.session, graph.semantic, import_record,
                             parent_name, member, binding.span, diag,
                             file_has_errors);
  return false;
}

auto validate_use(const use_decl_record &import_record,
                  const module_graph &graph, diagnostic_bag &diag,
                  std::vector<bool> &file_has_errors) -> void {
  const auto &decl = *import_record.decl;
  const auto &importer = import_record.importer_module_name;
  // `use audited[postgres] as db` names a parameterized module, which is not
  // in the module graph: the checker looks it up and makes the instance
  // (`check_functor_instantiation`).
  if (!decl.instantiation_args.empty()) {
    return;
  }
  const auto refuse = [&](std::string message, std::string label,
                          std::string help) -> void {
    auto refused = diagnostic(diagnostic_level::error, std::move(message),
                              import_record.file_id);
    refused.with_label(decl.span, std::move(label));
    refused.with_help(std::move(help));
    diag.emit(refused);
    mark_file_has_error(file_has_errors, import_record.file_id);
  };
  const auto path = absolute_module_path(decl.path, importer);
  if (!path.has_value()) {
    refuse(std::format("`super` has no parent module in `{}`", importer),
           "`super` names the module around this one",
           "Write the path from its root module, like `use std.mem.size_of`.");
    return;
  }
  if (const auto &root = path->front();
      !session_owns_root_module(graph.session, root)) {
    const auto child = append_module_name(importer, root);
    refuse(std::format("there is no module named `{}`", root),
           "the path starts here",
           session_contains_module(graph.session, child)
               ? std::format("The path of a `use` starts at a root module. To "
                             "import from the submodule, write `use {}...`.",
                             child)
               : "The path of a `use` starts at a root module, like `std` or "
                 "the first part of this file's own module name.");
    return;
  }
  for (const auto &binding : bindings_of_use(decl, importer)) {
    if (!validate_import(binding, import_record, graph, diag,
                         file_has_errors)) {
      return;
    }
  }
}

auto validate_session_imports(const std::vector<parsed_module> &inputs,
                              const module_graph &graph, diagnostic_bag &diag,
                              std::vector<bool> &file_has_errors) -> void {
  // A path into a file with errors is not checked. One bad `use` is no reason
  // to leave out another, so each is checked as if it were the first.
  const auto before = file_has_errors;
  for (const auto &import_record :
       collect_use_decl_records(inputs, file_has_errors)) {
    if (import_record.decl != nullptr && !import_record.decl->has_error &&
        !import_record.decl->path.empty()) {
      auto marked = before;
      validate_use(import_record, graph, diag, marked);
      for (size_t file = 0; file < marked.size(); ++file) {
        file_has_errors[file] = file_has_errors[file] || marked[file];
      }
    }
  }
}

namespace {

/// A module name visible in some module because that module *declares* or
/// *imports* it — the names `validate_module_name_conflicts` checks every
/// other module-scope name against.
struct introduced_module_name {
  std::string module_name;  ///< Absolute path of the visible module.
  source_location location; ///< The `module`/`use` that made it visible.
  bool imported = false;    ///< Brought in by `use` rather than declared.
};

/// A non-module name in a module's scope: a declaration (`def`, `static`,
/// `type`, `trait`, `concept`, `signature`) or a name a `use` brings in
/// that is not itself a module (`use p.{f}`).
struct scope_name {
  std::string name;
  std::string kind_name;     ///< "function", "type", "import of `p.f`", ...
  source_location location;  ///< The declaration, or the `use` item.
  bool imported = false;     ///< Brought in by `use` rather than declared.
  std::string imported_path; ///< What an import names (`p.f`); else empty.
  symbol_namespace name_space = symbol_namespace::module_type_namespace;
  const semantic_symbol *symbol = nullptr; ///< The declaration, if known.
  bool through_wildcard = false; ///< Not named by the `use` itself.
  /// For an import: what the name is where it comes from, a type, a value or
  /// both.
  std::vector<symbol_namespace> meanings{};
};

/// Every non-module name declared at the top of `module_name`, across every
/// file of the module. A child module is a submodule symbol here and is the
/// other side of the comparison, not a candidate.
auto module_scope_names(const semantic_resolution_index &semantic_index,
                        std::string_view module_name)
    -> std::vector<scope_name> {
  auto names = std::vector<scope_name>{};
  const auto *scope = find_module_scope(semantic_index, module_name);
  if (scope == nullptr) {
    return names;
  }
  for (const auto id : scope->symbols) {
    const auto *symbol = find_semantic_symbol(semantic_index.session, id);
    if (symbol != nullptr &&
        symbol->kind != semantic_symbol_kind::submodule_symbol) {
      names.push_back(scope_name{.name = symbol->name,
                                 .kind_name = symbol->kind_name,
                                 .location = symbol->location,
                                 .imported = false,
                                 .imported_path = {},
                                 .name_space = symbol->name_space,
                                 .symbol = symbol});
    }
  }
  return names;
}

/// Whether the path of `use` starts at a parameter of `functor`.
auto starts_at_parameter(const ast::use_decl &use,
                         const ast::sub_module_decl &functor) -> bool {
  return !use.path.empty() &&
         std::ranges::contains(functor.type_params, use.path.front(),
                               &ast::type_param::name);
}

/// The names a parameterized module declares. It is no module of the session
/// until it is given its arguments, so they are read from its body.
auto functor_scope_names(const ast::sub_module_decl &functor,
                         file_id_type file_id) -> std::vector<scope_name> {
  auto names = std::vector<scope_name>{};
  for (const auto &item : functor.items) {
    if (item == nullptr || item->has_error ||
        item->kind == ast::node_kind::sub_module_decl) {
      continue;
    }
    if (auto name = declared_name_of(*item, file_id)) {
      names.push_back(scope_name{.name = std::move(name->name),
                                 .kind_name = std::move(name->kind_name),
                                 .location = name->location,
                                 .imported_path = {},
                                 .name_space = name->name_space});
    }
  }
  return names;
}

/// The absolute path of what `path`, written in the module `module_name`,
/// names: the first reading that `is_wanted` accepts, or none.
auto absolute_path_of(const std::vector<std::string> &path,
                      std::string_view module_name, file_id_type file_id,
                      const program_index &program, const auto &is_wanted)
    -> std::optional<std::vector<std::string>> {
  if (path.empty()) {
    return std::nullopt;
  }
  const auto read =
      [&](std::vector<std::string> base,
          size_t skipped) -> std::optional<std::vector<std::string>> {
    base.insert(base.end(), path.begin() + static_cast<std::ptrdiff_t>(skipped),
                path.end());
    auto found = program.resolve_path(std::move(base));
    return is_wanted(found) ? std::optional(std::move(found)) : std::nullopt;
  };
  if (path.front() == "super") {
    auto absolute = absolute_module_path(path, module_name);
    return absolute.has_value() ? read(std::move(*absolute), path.size())
                                : std::nullopt;
  }
  if (auto own = read(split_module_name(module_name), 0)) {
    return own;
  }
  for (const auto *binding : program.imports_seen_from(file_id, module_name)) {
    const auto by_name = !binding->is_wildcard;
    if (by_name && binding->local_name != path.front()) {
      continue;
    }
    if (auto imported = read(import_target(*binding), by_name ? 1 : 0)) {
      return imported;
    }
  }
  return read({}, 0);
}

/// The declaration at the absolute path `path` in the table `table` of its
/// module, or null.
template <typename Ref>
auto find_in_table(const program_index &program,
                   const std::vector<std::string> &path,
                   std::unordered_map<std::string, Ref> module_members::*table)
    -> const Ref * {
  if (path.empty()) {
    return nullptr;
  }
  const auto *module =
      program.find_module(join_module_path_prefix(path, path.size() - 1));
  if (module == nullptr) {
    return nullptr;
  }
  const auto found = (module->*table).find(path.back());
  return found != (module->*table).end() ? &found->second : nullptr;
}

/// The signature that bounds the parameter `param` of a parameterized module
/// declared in `module_name`, or null when the bound names none, which the
/// checker reports.
auto signature_of_parameter(const ast::type_param &param,
                            std::string_view module_name, file_id_type file_id,
                            const program_index &program)
    -> const ast::signature_decl * {
  const auto *bound = param.bound_or_type.get();
  if (const auto *terms = ast::as<const ast::bound_type>(bound);
      terms != nullptr && terms->value.terms.size() == 1) {
    bound = terms->value.terms.front().type.get();
  }
  const auto *named = ast::as<const ast::named_type>(bound);
  if (named == nullptr) {
    return nullptr;
  }
  const signature_decl_ref *signature = nullptr;
  absolute_path_of(named->path, module_name, file_id, program,
                   [&](const std::vector<std::string> &path) -> bool {
                     signature = find_in_table(program, path,
                                               &module_members::signatures);
                     return signature != nullptr;
                   });
  return signature != nullptr ? signature->decl : nullptr;
}

/// What `use`, which gives a parameterized module its arguments, names, like
/// `app.audited[app.postgres]`. Two spellings of one module are the same.
auto instance_name(const ast::use_decl &use, std::string_view module_name,
                   file_id_type file_id, const program_index &program)
    -> std::string {
  const auto absolute = [&](const std::vector<std::string> &path,
                            const auto &is_wanted) -> std::vector<std::string> {
    return absolute_path_of(path, module_name, file_id, program, is_wanted)
        .value_or(path);
  };
  auto args = std::vector<std::string>{};
  for (const auto &arg : use.instantiation_args) {
    // An argument that is no module is reported by the checker.
    const auto *named = ast::as<const ast::named_type>(arg.value.get());
    const auto path = absolute(
        named != nullptr ? named->path : std::vector<std::string>{"?"},
        [&](const std::vector<std::string> &found) -> bool {
          return program.find_module(join_strings(found, ".")) != nullptr;
        });
    args.push_back(join_strings(path, "."));
  }
  const auto functor =
      absolute(use.path, [&](const std::vector<std::string> &found) -> bool {
        return find_in_table(program, found, &module_members::functors) !=
               nullptr;
      });
  return std::format("{}[{}]", join_strings(functor, "."),
                     join_strings(args, ", "));
}

/// What `name` is in `module_name`: a type, a value, or both.
auto meanings_in_module(const semantic_resolution_index &index,
                        std::string_view module_name, std::string_view name)
    -> std::vector<symbol_namespace> {
  auto meanings = std::vector<symbol_namespace>{};
  if (const auto *scope = find_module_scope(index, module_name)) {
    for (const auto id : scope->symbols) {
      const auto *symbol = find_semantic_symbol(index.session, id);
      if (symbol != nullptr && symbol->name == name) {
        meanings.push_back(symbol->name_space);
      }
    }
  }
  return meanings;
}

/// What `name` is in every module that satisfies `signature`.
auto meanings_in_signature(const ast::signature_decl *signature,
                           std::string_view name)
    -> std::vector<symbol_namespace> {
  auto meanings = std::vector<symbol_namespace>{};
  if (signature != nullptr) {
    for (const auto &item : signature->items) {
      if (item == nullptr || item->has_error) {
        continue;
      }
      if (const auto member = declared_name_of(*item, file_id_type{});
          member.has_value() && member->name == name) {
        meanings.push_back(member->name_space);
      }
    }
  }
  return meanings;
}

/// Reports one clash between `name` and a module visible under the same
/// name. It is reported once, where the clash was introduced: at the `use`
/// when that `use` is what brought the module in, otherwise at `name`, with
/// a note at the other side.
auto emit_module_name_conflict(const scope_name &name,
                               std::string_view module_name,
                               const introduced_module_name &visible,
                               bool report_at_module, diagnostic_bag &diag,
                               std::vector<bool> &file_has_errors) -> void {
  const auto &primary = report_at_module ? visible.location : name.location;
  auto conflict = diagnostic(
      diagnostic_level::error,
      std::format("`{}` names both {} {} and the module `{}` visible in `{}`",
                  name.name, name.imported ? "an" : "a", name.kind_name,
                  visible.module_name, module_name),
      primary.file_id);
  if (report_at_module) {
    conflict.with_label(primary.span,
                        std::format("imports module `{}` as `{}`",
                                    visible.module_name, name.name));
    conflict.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("the {} `{}` is {} here", name.kind_name,
                               name.name,
                               name.imported ? "imported" : "declared"),
                   name.location.file_id)
            .with_label(name.location.span, "same name"));
  } else {
    conflict.with_label(
        primary.span,
        std::format("this {} is named like a visible module", name.kind_name));
    conflict.children.push_back(
        diagnostic(diagnostic_level::note,
                   std::format("module `{}` is {} here", visible.module_name,
                               visible.imported ? "imported" : "declared"),
                   visible.location.file_id)
            .with_label(visible.location.span, "same name"));
  }
  const auto remedy = [&]() -> std::string {
    if (name.imported) {
      return "Import one of the two under another name with `as`.";
    }
    if (!visible.imported) {
      return std::format("Rename the {} or the submodule.", name.kind_name);
    }
    return std::format("Rename the {}, or import the module under another "
                       "name: `use {} as {}_mod`.",
                       name.kind_name, visible.module_name, name.name);
  }();
  const auto other =
      name.imported ? std::format("the imported `{}`", name.imported_path)
                    : std::format("the {} `{}`", name.kind_name, name.name);
  conflict.with_help(std::format(
      "`{0}.x` could reach into the module `{1}` or into {2}, so Cinder "
      "rejects the pair rather than guess. {3}",
      name.name, visible.module_name, other, remedy));
  diag.emit(conflict);
  mark_file_has_error(file_has_errors, primary.file_id);
}

/// Reports two modules visible under one name: `imported` (a `use`, where
/// the diagnostic goes) and `other` (a declared child or an earlier `use`).
auto emit_module_module_conflict(std::string_view local_name,
                                 std::string_view module_name,
                                 const introduced_module_name &imported,
                                 const introduced_module_name &other,
                                 diagnostic_bag &diag,
                                 std::vector<bool> &file_has_errors) -> void {
  auto conflict = diagnostic(
      diagnostic_level::error,
      std::format("`{}` names both the module `{}` and the module `{}` "
                  "visible in `{}`",
                  local_name, imported.module_name, other.module_name,
                  module_name),
      imported.location.file_id);
  conflict.with_label(imported.location.span,
                      std::format("imports module `{}` as `{}`",
                                  imported.module_name, local_name));
  conflict.children.push_back(
      diagnostic(diagnostic_level::note,
                 std::format("module `{}` is {} here", other.module_name,
                             other.imported ? "imported" : "declared"),
                 other.location.file_id)
          .with_label(other.location.span, "same name"));
  conflict.with_help(std::format(
      "`{0}.x` could reach into either module, so Cinder rejects the pair "
      "rather than guess. Import `{1}` under another name: `use {1} as "
      "{0}_mod`.",
      local_name, imported.module_name));
  diag.emit(conflict);
  mark_file_has_error(file_has_errors, imported.location.file_id);
}

/// The names the imports that a module sees bind, split by what they bind:
/// a module in this session, or anything else (a member of one).
struct seen_imports {
  std::vector<std::pair<std::string, introduced_module_name>> modules;
  std::vector<scope_name> members;
  /// The submodules a wildcard brings in. They clash with other imports of the
  /// same module only: a name declared there hides them.
  std::vector<std::pair<std::string, introduced_module_name>> wildcard_modules;
};

/// Every name declared in `module_name` that an import may not repeat: the
/// parameterized modules also, which are no modules of the session.
auto names_beside_imports(const module_graph &graph,
                          std::string_view module_name)
    -> std::vector<scope_name> {
  auto names = module_scope_names(graph.semantic, module_name);
  if (const auto *members = graph.program.find_module(module_name)) {
    for (const auto &[name, functor] : members->functors) {
      names.push_back(scope_name{
          .name = name,
          .kind_name = "parameterized module",
          .location = {.file_id = functor.file_id, .span = functor.decl->span},
          .imported_path = {}});
    }
  }
  return names;
}

/// Adds `binding`, written in `file_id`, to `imports`. Only imports rooted
/// in this session can be classified; a member import from outside it is left
/// alone, since nothing here can tell whether it names a module. A wildcard
/// contributes every name it brings in — the checker reads a
/// wildcard-imported `def` or `static` as a module-level value
/// (`find_module_scope_value`), so it must meet the same rule as a named
/// import.
auto add_import(const import_binding &binding, file_id_type file_id,
                const module_graph &graph, seen_imports &imports) -> void {
  const auto location =
      source_location{.file_id = file_id, .span = binding.span};
  const auto path = import_target(binding);
  const auto target = join_strings(path, ".");
  if (binding.is_wildcard) {
    for (auto &name : module_scope_names(graph.semantic, target)) {
      imports.members.push_back(scope_name{
          .name = name.name,
          .kind_name = std::format("import of `{}.{}` (through `{}.*`)", target,
                                   name.name, target),
          .location = location,
          .imported = true,
          .imported_path = append_module_name(target, name.name),
          .name_space = name.name_space,
          .through_wildcard = true});
    }
  } else if (session_contains_module(graph.session, target)) {
    auto &modules =
        binding.from_wildcard ? imports.wildcard_modules : imports.modules;
    modules.emplace_back(binding.local_name,
                         introduced_module_name{.module_name = target,
                                                .location = location,
                                                .imported = true});
  } else if (session_owns_root_module(graph.session,
                                      module_root_name(target))) {
    imports.members.push_back(scope_name{
        .name = binding.local_name,
        .kind_name = std::format("import of `{}`", target),
        .location = location,
        .imported = true,
        .imported_path = target,
        .through_wildcard = binding.from_wildcard,
        .meanings = meanings_in_module(
            graph.semantic, parent_module_name(target), path.back())});
  }
}

/// The imports written in the module `scope` of the file, whose items are
/// `items`. The index has none for a `use` that gives a parameterized module
/// its arguments: the checker makes the instance.
auto collect_imports_of(const std::vector<ast::ptr<ast::node>> &items,
                        std::string_view scope, file_id_type file_id,
                        const module_graph &graph) -> seen_imports {
  auto imports = seen_imports{};
  if (const auto written = graph.program.imports.find(file_id);
      written != graph.program.imports.end()) {
    for (const auto &binding : written->second) {
      if (binding.scope == scope) {
        add_import(binding, file_id, graph, imports);
      }
    }
  }
  for (const auto &item : items) {
    const auto *use = ast::as<const ast::use_decl>(item.get());
    if (use != nullptr && !use->has_error && !use->instantiation_args.empty()) {
      auto name = instance_name(*use, scope, file_id, graph.program);
      const auto functor = split_module_name(name.substr(0, name.find('[')));
      imports.modules.emplace_back(
          instance_alias(*use, functor.back()),
          introduced_module_name{
              .module_name = std::move(name),
              .location = {.file_id = file_id, .span = use->span},
              .imported = true});
    }
  }
  return imports;
}

/// The imports written in the body of `functor`, a parameterized module
/// declared in `module_name`. The index leaves them out, since each instance
/// has its own. One that starts at a parameter (`use DB.{conn}`) names what
/// the parameter's signature says.
auto collect_functor_imports(const ast::sub_module_decl &functor,
                             std::string_view module_name, file_id_type file_id,
                             const module_graph &graph) -> seen_imports {
  auto imports = seen_imports{};
  const auto functor_path = append_module_name(module_name, functor.name);
  for (const auto &item : functor.items) {
    const auto *use = ast::as<const ast::use_decl>(item.get());
    if (use == nullptr || use->has_error) {
      continue;
    }
    for (auto &binding : bindings_of_use(*use, functor_path)) {
      if (!starts_at_parameter(*use, functor)) {
        for (const auto &settled :
             graph.program.settle_import(std::move(binding), file_id)) {
          add_import(settled, file_id, graph, imports);
        }
        continue;
      }
      if (binding.is_wildcard) {
        continue; // gives way to every other name
      }
      const auto location =
          source_location{.file_id = file_id, .span = binding.span};
      const auto target = join_strings(binding.path, ".");
      if (binding.path.size() == 1) {
        imports.modules.emplace_back(
            binding.local_name, introduced_module_name{.module_name = target,
                                                       .location = location,
                                                       .imported = true});
        continue;
      }
      const auto param = std::ranges::find(
          functor.type_params, use->path.front(), &ast::type_param::name);
      imports.members.push_back(
          scope_name{.name = binding.local_name,
                     .kind_name = std::format("import of `{}`", target),
                     .location = location,
                     .imported = true,
                     .imported_path = target,
                     .meanings = meanings_in_signature(
                         signature_of_parameter(*param, module_name, file_id,
                                                graph.program),
                         binding.path.back())});
    }
  }
  return imports;
}

/// Reports a module import and another import (of a module or a member) that
/// bind the same local name, at the later of the two. At least one of them is
/// in `own`, the imports of the module itself; the other may be in `around`,
/// those of the modules around it.
auto check_import_import_conflicts(const seen_imports &own,
                                   const seen_imports &around,
                                   std::string_view module_name,
                                   diagnostic_bag &diag,
                                   std::vector<bool> &file_has_errors) -> void {
  const auto check_modules = [&](const auto &one, const auto &other) -> void {
    if (one.first != other.first ||
        one.second.module_name == other.second.module_name) {
      return;
    }
    const auto other_is_later =
        one.second.location.span.start < other.second.location.span.start;
    emit_module_module_conflict(
        one.first, module_name, other_is_later ? other.second : one.second,
        other_is_later ? one.second : other.second, diag, file_has_errors);
  };
  const auto check_members = [&](const seen_imports &modules,
                                 const seen_imports &members) -> void {
    for (const auto &[name, visible] : modules.modules) {
      for (const auto &member : members.members) {
        if (member.name == name) {
          emit_module_name_conflict(member, module_name, visible,
                                    member.location.span.start <
                                        visible.location.span.start,
                                    diag, file_has_errors);
        }
      }
    }
  };
  for (size_t i = 0; i < own.modules.size(); ++i) {
    for (size_t j = i + 1; j < own.modules.size(); ++j) {
      check_modules(own.modules[i], own.modules[j]);
    }
    for (const auto &outer : around.modules) {
      check_modules(own.modules[i], outer);
    }
  }
  check_members(own, own);
  check_members(own, around);
  check_members(around, own);
}

/// Reports that the import `member` has the name of `other`, something else in
/// the same module. `clash` is the message, and `note` says where `other` is
/// introduced.
auto emit_import_name_conflict(const scope_name &member,
                               const scope_name &other, std::string clash,
                               std::string note, diagnostic_bag &diag,
                               std::vector<bool> &file_has_errors) -> void {
  auto conflict = diagnostic(diagnostic_level::error, std::move(clash),
                             member.location.file_id);
  conflict.with_label(
      member.location.span,
      std::format("imports `{}` as `{}`", member.imported_path, member.name));
  conflict.children.push_back(
      diagnostic(diagnostic_level::note, std::move(note),
                 other.location.file_id)
          .with_label(other.location.span, "same name"));
  conflict.with_help(std::format(
      "`{0}` could mean either one. Import `{1}` under another name: `use "
      "{1} as other_{0}`.",
      member.name, member.imported_path));
  diag.emit(conflict);
  mark_file_has_error(file_has_errors, member.location.file_id);
}

/// Reports a name that two `use` declarations of `module_name` bind to
/// different things, a type and a value also: only one of them could be found
/// by it. The later one is reported. Importing one thing twice gives it no
/// second meaning, and a name that a wildcard brings in gives way.
auto check_repeated_imports(const seen_imports &own,
                            std::string_view module_name, diagnostic_bag &diag,
                            std::vector<bool> &file_has_errors) -> void {
  for (auto it = own.members.begin(); it != own.members.end(); ++it) {
    if (it->through_wildcard) {
      continue;
    }
    const auto first = std::ranges::find_if(
        own.members.begin(), it, [&](const scope_name &other) -> bool {
          return !other.through_wildcard && other.name == it->name &&
                 other.imported_path != it->imported_path;
        });
    if (first != it) {
      emit_import_name_conflict(
          *it, *first,
          std::format("`{}` names two imports of the module `{}`", it->name,
                      module_name),
          std::format("`{}` is imported here", first->imported_path), diag,
          file_has_errors);
    }
  }
}

/// Reports a name that the `use` declarations of `module_name` bind, and that
/// the module declares as something else, `declared`: a use of the name could
/// mean either. As with two declarations, a value and a type may share a
/// name, and a name that a wildcard brings in gives way to the declaration.
auto check_import_declaration_conflicts(const seen_imports &own,
                                        const std::vector<scope_name> &declared,
                                        std::string_view module_name,
                                        diagnostic_bag &diag,
                                        std::vector<bool> &file_has_errors)
    -> void {
  for (const auto &member : own.members) {
    if (member.through_wildcard ||
        member.imported_path == append_module_name(module_name, member.name)) {
      continue;
    }
    const auto clash =
        std::ranges::find_if(declared, [&](const scope_name &name) -> bool {
          return name.name == member.name &&
                 (name.symbol == nullptr ||
                  is_symbol_seen_from(*name.symbol, member.location.file_id)) &&
                 std::ranges::contains(member.meanings, name.name_space);
        });
    if (clash != declared.end()) {
      emit_import_name_conflict(
          member, *clash,
          std::format("`{}` names both an import and a {} of the module `{}`",
                      member.name, clash->kind_name, module_name),
          std::format("the {} `{}` is declared here", clash->kind_name,
                      clash->name),
          diag, file_has_errors);
    }
  }
}

/// Reports a name that a `use` in the body of a parameterized module binds
/// and that is one of its parameters. A parameter is a module there, so the
/// name may have no other meaning.
auto check_import_parameter_conflicts(
    const seen_imports &own, const ast::sub_module_decl &functor,
    std::string_view module_name, file_id_type file_id, diagnostic_bag &diag,
    std::vector<bool> &file_has_errors) -> void {
  for (const auto &param : functor.type_params) {
    const auto as_module = introduced_module_name{
        .module_name = param.name,
        .location = {.file_id = file_id, .span = param.span}};
    for (const auto &[local_name, visible] : own.modules) {
      if (local_name == param.name && visible.module_name != param.name) {
        emit_module_module_conflict(local_name, module_name, visible, as_module,
                                    diag, file_has_errors);
      }
    }
    for (const auto &member : own.members) {
      if (member.name == param.name && !member.through_wildcard) {
        emit_module_name_conflict(member, module_name, as_module,
                                  /*report_at_module=*/false, diag,
                                  file_has_errors);
      }
    }
  }
}

/// Whether the module named `module_name` is an instance of the parameterized
/// module at `path`. An instance made without `as` takes the name of its
/// parameterized module, which is allowed where that module is declared.
auto is_instance_of(std::string_view module_name, std::string_view path)
    -> bool {
  return module_name.size() > path.size() && module_name.starts_with(path) &&
         module_name[path.size()] == '[';
}

/// Checks `module_name` (a file's module, or an inline submodule inside it)
/// against the imports it sees, its own and those of the modules `around` it
/// in the file, recursing into inline submodules: an imported module may not
/// share its local name with a declaration of the module, and an imported
/// member may not share its local name with a declared child module. A
/// parameterized module, `functor`, is checked as it is written, once for all
/// of its instances.
auto check_import_conflicts(const std::vector<ast::ptr<ast::node>> &items,
                            const ast::sub_module_decl *functor,
                            std::string_view module_name, file_id_type file_id,
                            const seen_imports &around,
                            const module_graph &graph, diagnostic_bag &diag,
                            std::vector<bool> &file_has_errors) -> void {
  auto imports =
      functor != nullptr
          ? collect_functor_imports(*functor, parent_module_name(module_name),
                                    file_id, graph)
          : collect_imports_of(items, module_name, file_id, graph);
  const auto declared = functor != nullptr
                            ? functor_scope_names(*functor, file_id)
                            : names_beside_imports(graph, module_name);
  if (functor != nullptr) {
    check_import_parameter_conflicts(imports, *functor, module_name, file_id,
                                     diag, file_has_errors);
  }
  check_repeated_imports(imports, module_name, diag, file_has_errors);
  check_import_declaration_conflicts(imports, declared, module_name, diag,
                                     file_has_errors);
  auto own = imports;
  own.modules.append_range(own.wildcard_modules);
  check_import_import_conflicts(own, around, module_name, diag,
                                file_has_errors);
  imports.modules.append_range(around.modules);
  imports.members.append_range(around.members);
  if (!imports.modules.empty() || !imports.members.empty()) {
    for (const auto &name : declared) {
      for (const auto &[local_name, visible] : imports.modules) {
        if (local_name == name.name &&
            !is_instance_of(visible.module_name,
                            append_module_name(module_name, name.name))) {
          emit_module_name_conflict(name, module_name, visible,
                                    /*report_at_module=*/true, diag,
                                    file_has_errors);
        }
      }
    }
    for (const auto &child : graph.session.submodule_declarations) {
      if (child.parent_module_name != module_name) {
        continue;
      }
      const auto submodule =
          introduced_module_name{.module_name = child.module_name,
                                 .location = child.location,
                                 .imported = false};
      for (const auto &[local_name, visible] : imports.modules) {
        // Importing the child itself gives its name no second meaning.
        if (local_name == child.child_name &&
            visible.module_name != child.module_name) {
          emit_module_module_conflict(local_name, module_name, visible,
                                      submodule, diag, file_has_errors);
        }
      }
      for (const auto &member : imports.members) {
        if (member.name == child.child_name) {
          emit_module_name_conflict(member, module_name, submodule,
                                    /*report_at_module=*/false, diag,
                                    file_has_errors);
        }
      }
    }
  }
  for (const auto &item : items) {
    if (item == nullptr || item->kind != ast::node_kind::sub_module_decl) {
      continue;
    }
    const auto &sub = ast::cast<const ast::sub_module_decl>(*item);
    if (!sub.has_error && !sub.items.empty()) {
      check_import_conflicts(sub.items, sub.is_functor() ? &sub : nullptr,
                             append_module_name(module_name, sub.name), file_id,
                             imports, graph, diag, file_has_errors);
    }
  }
}

} // namespace

/// Two passes, so each clash is reported exactly once and where it was
/// introduced: a clash with a *declared* child is a property of the module
/// (reported at the declaration), and a clash involving an import is a
/// property of the importing file (reported at the `use`). A file already
/// marked failing is skipped, which is also what keeps a same-file
/// `type c` + `module c` pair — already a duplicate declaration — from being
/// reported twice.
auto validate_module_name_conflicts(const std::vector<parsed_module> &inputs,
                                    const module_graph &graph,
                                    diagnostic_bag &diag,
                                    std::vector<bool> &file_has_errors)
    -> void {
  for (const auto &child : graph.session.submodule_declarations) {
    for (const auto &name :
         module_scope_names(graph.semantic, child.parent_module_name)) {
      if (name.name == child.child_name &&
          !has_file_error(file_has_errors, name.location.file_id) &&
          !has_file_error(file_has_errors, child.location.file_id)) {
        emit_module_name_conflict(
            name, child.parent_module_name,
            introduced_module_name{.module_name = child.module_name,
                                   .location = child.location,
                                   .imported = false},
            /*report_at_module=*/false, diag, file_has_errors);
      }
    }
  }

  for (const auto &input : inputs) {
    if (input.ast_file == nullptr || input.ast_file->module_decl == nullptr ||
        input.ast_file->module_decl->has_error ||
        input.ast_file->module_decl->path.empty() ||
        has_file_error(file_has_errors, input.file_id)) {
      continue;
    }
    check_import_conflicts(input.ast_file->items, /*functor=*/nullptr,
                           join_strings(input.ast_file->module_decl->path, "."),
                           input.file_id, seen_imports{}, graph, diag,
                           file_has_errors);
  }
}

/// Runs `validate_repeated_names` over each input file's top-level items.
auto validate_declaration_scopes(const std::vector<parsed_module> &inputs,
                                 diagnostic_bag &diag,
                                 std::vector<bool> &file_has_errors) -> void {
  auto names = module_names{};
  for (const auto &input : inputs) {
    if (input.ast_file == nullptr || input.ast_file->module_decl == nullptr ||
        input.ast_file->module_decl->has_error ||
        input.ast_file->module_decl->path.empty() ||
        has_file_error(file_has_errors, input.file_id)) {
      continue;
    }

    validate_repeated_names(
        input.ast_file->items,
        join_strings(input.ast_file->module_decl->path, "."), input.file_id,
        names, diag, file_has_errors);
  }
}

/// Only paths touching a session-owned module (or `super`) are checked —
/// see `should_validate_module_reference`; a path rooted anywhere else is
/// left to the checker's own lookup, exactly as before the checker became
/// the caller.
auto validate_module_reference(const ast::module_path_expr &path,
                               std::string_view module_name,
                               file_id_type file_id, const module_graph &graph,
                               const module_alias_map *aliases,
                               diagnostic_bag &diag,
                               std::vector<bool> &file_has_errors) -> bool {
  if (!should_validate_module_reference(path, graph.session) ||
      path.segments.empty()) {
    return true;
  }

  const auto path_text = join_strings(path.segments, ".");
  const auto location = source_location{
      .file_id = file_id,
      .span = path.span,
  };

  if (!absolute_module_path(path.segments, module_name).has_value()) {
    emit_invalid_super_path("module-qualified reference", path_text, location,
                            module_name, diag, file_has_errors);
    return false;
  }

  const auto resolution =
      accept_static_field_projection(resolve_module_reference_path(
          graph, module_name, path.segments, file_has_errors, aliases));
  if (resolution.status == qualified_path_status::blocked) {
    return true;
  }
  if (resolution.status != qualified_path_status::resolved ||
      (resolution.symbol != nullptr &&
       !can_resolve_module_reference(resolution.symbol->kind))) {
    emit_unresolved_qualified_path("module-qualified reference", path_text,
                                   location, module_name, resolution, graph,
                                   diag, file_has_errors);
    return false;
  }
  return !report_private_target(resolution, graph, module_name, location, diag,
                                file_has_errors);
}

/// Runs `validate_node_list` over each input file's top-level items,
/// walking the whole AST to find and resolve qualified type/module paths.
auto validate_qualified_paths(const std::vector<parsed_module> &inputs,
                              const module_graph &graph, diagnostic_bag &diag,
                              std::vector<bool> &file_has_errors) -> void {
  for (const auto &input : inputs) {
    if (input.ast_file == nullptr || input.ast_file->module_decl == nullptr ||
        input.ast_file->module_decl->has_error ||
        input.ast_file->module_decl->path.empty() ||
        has_file_error(file_has_errors, input.file_id)) {
      continue;
    }

    validate_module_paths(input.ast_file->items,
                          join_strings(input.ast_file->module_decl->path, "."),
                          input.file_id, graph, diag, file_has_errors);
  }
}

} // namespace cinder::semantic
