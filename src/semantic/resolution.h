#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "src/parser/diagnostic.h"
#include "src/semantic/module_index.h"
#include "src/semantic/program_index.h"

namespace cinder::semantic {

/// The session's modules, as the passes below look at them: which exist and
/// where, what each declares, and what each file imports and re-exports.
struct module_graph {
  const module_session_index &session;
  const semantic_resolution_index &semantic;
  const program_index &program;
};

/// What each name a file's `use` declarations bind locally stands for, as an
/// absolute module path: `use p.q` binds `q` to `p.q`, and `use p.q.{r as s}`
/// binds `s` to `p.q.r` for as long as `r` is itself a module.
using module_alias_map =
    std::unordered_map<std::string, std::vector<std::string>>;

/// Whether a path whose first segment is `root` may be read as an absolute
/// module path from inside `current_module_name` without an import: only
/// through the module's own root or `std` (spec "Visible Modules"). Shared
/// by path validation and the checker's own path lookups so the two can
/// never disagree about what is visible.
auto root_visible_without_import(std::string_view current_module_name,
                                 std::string_view root) -> bool;

/// Adds the name `binding` binds to `aliases`; a name already there keeps its
/// meaning.
auto add_module_alias(const import_binding &binding, module_alias_map &aliases)
    -> void;

/// What each name of `imports`, nearest first, stands for, so a qualified path
/// written through one (`q.holder` after `use p.q`) resolves through it.
auto module_aliases(const std::vector<const import_binding *> &imports)
    -> module_alias_map;

/// Validates that every module with a dotted parent (e.g. `a.b`) has a
/// corresponding submodule declaration in its parent module's file, and that
/// a module declared inline is not also given a separate external file.
auto validate_module_boundaries(const module_session_index &index,
                                diagnostic_bag &diag,
                                std::vector<bool> &file_has_errors) -> void;

/// Validates every `use` at the top of a file or a submodule, or in the body
/// of a parameterized module, with `validate_use`.
auto validate_session_imports(const std::vector<parsed_module> &inputs,
                              const module_graph &graph, diagnostic_bag &diag,
                              std::vector<bool> &file_has_errors) -> void;

/// Validates what one name of a `use` stands for: a module, which has to be
/// visible to the importer, or a member of one, which may be there through a
/// `pub use`. Returns whether it resolved.
auto validate_import(const import_binding &binding,
                     const use_decl_record &import_record,
                     const module_graph &graph, diagnostic_bag &diag,
                     std::vector<bool> &file_has_errors) -> bool;

/// Whether some declaration of `name` in `owner` may be named by code in
/// `module_name` and `file_id`; true when `owner` declares none.
auto names_visible_member(const semantic_resolution_index &index,
                          std::string_view owner, std::string_view name,
                          std::string_view module_name, file_id_type file_id)
    -> bool;

/// Reports the use at `location` of `symbol`, which `owner` keeps private.
auto emit_private_name(const semantic_symbol &symbol, std::string_view owner,
                       source_location location, diagnostic_bag &diag,
                       std::vector<bool> &file_has_errors) -> void;

/// Validates one `use`: its path starts at a root module of the session or
/// with `super`, and each name it brings in is a module visible to the
/// importer, or a declaration or a `pub use` of the module the rest of the
/// path names. The checker calls it for a `use` inside a function.
auto validate_use(const use_decl_record &import_record,
                  const module_graph &graph, diagnostic_bag &diag,
                  std::vector<bool> &file_has_errors) -> void;

/// Rejects a repeated name: two declarations of a module, over all of its
/// files, two functions or two associated types of one block, and two type
/// parameters of one list.
auto validate_declaration_scopes(const std::vector<parsed_module> &inputs,
                                 diagnostic_bag &diag,
                                 std::vector<bool> &file_has_errors) -> void;

/// Rejects a name in a module's scope that is also the name of a module
/// *visible* there: a declaration (`def`, `static`, `type`, `trait`,
/// `concept`, `signature`) or an imported member, against a child the module
/// declares or a module the file imports. `c.x` would otherwise mean two
/// things (spec "Dotted Names", rule 2). A module that is merely *present*
/// in the program — declared somewhere, but neither declared here nor
/// imported — is no conflict, so the check never depends on names outside
/// the files involved. Also rejects a named import that has the name of a
/// declaration of its module or of another import of something else, in a
/// parameterized module too.
auto validate_module_name_conflicts(const std::vector<parsed_module> &inputs,
                                    const module_graph &graph,
                                    diagnostic_bag &diag,
                                    std::vector<bool> &file_has_errors) -> void;

/// Walks every parsed module's AST validating qualified type paths
/// (`pkg.mod.Thing` in type position) and qualified module-value references
/// (`pkg.mod.thing` in expression position) that touch a session-owned
/// module or the `super` keyword, reporting unresolved or wrong-kind targets.
auto validate_qualified_paths(const std::vector<parsed_module> &inputs,
                              const module_graph &graph, diagnostic_bag &diag,
                              std::vector<bool> &file_has_errors) -> void;

/// Validates one expression-position dotted path (`a.b.c`) that the checker
/// has classified as a module reference rather than field access on a
/// binding in scope. Called by the checker, not by `validate_qualified_
/// paths`: only the checker knows every local binding, and a path whose
/// first segment is a local is never a module path (see the "Dotted Names"
/// section of `spec/specification/01-core/12-modules-and-imports.md`).
/// `aliases` are the imports in scope there (`module_aliases`).
/// Returns false after reporting a diagnostic.
auto validate_module_reference(const ast::module_path_expr &path,
                               std::string_view module_name,
                               file_id_type file_id, const module_graph &graph,
                               const module_alias_map *aliases,
                               diagnostic_bag &diag,
                               std::vector<bool> &file_has_errors) -> bool;

} // namespace cinder::semantic
