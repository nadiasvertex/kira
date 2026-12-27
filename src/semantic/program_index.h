#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "src/parser/ast.h"
#include "src/parser/source_location.h"
#include "src/semantic/analysis.h"

namespace cinder::semantic {

// ==========================================================================
//  Program index — session-wide declaration lookup tables.
// ==========================================================================

/// A `type` declaration plus the file it was declared in.
struct type_decl_ref {
  const ast::type_decl *decl = nullptr;
  file_id_type file_id = 0;
};

/// A `trait` declaration plus the file it was declared in.
struct trait_decl_ref {
  const ast::trait_decl *decl = nullptr;
  file_id_type file_id = 0;
};

/// A `concept` declaration plus the file it was declared in.
struct concept_decl_ref {
  const ast::concept_decl *decl = nullptr;
  file_id_type file_id = 0;
};

/// A `signature` declaration plus the file it was declared in.
struct signature_decl_ref {
  const ast::signature_decl *decl = nullptr;
  file_id_type file_id = 0;
};

/// A parameterized module (functor) declaration plus the file it was declared
/// in. Kept distinct from ordinary submodules because a functor's body is not
/// elaborated as a module in its own right — it is instantiated per argument
/// tuple by a `use m[args]` import.
struct functor_decl_ref {
  const ast::sub_module_decl *decl = nullptr;
  file_id_type file_id = 0;
};

/// A `def` declaration plus the file it was declared in.
struct func_decl_ref {
  const ast::func_decl *decl = nullptr;
  file_id_type file_id = 0;
};

/// A `static` binding declaration plus the file it was declared in.
struct static_decl_ref {
  const ast::static_decl *decl = nullptr;
  file_id_type file_id = 0;
};

/// One sum-type variant, plus the `type` declaration it belongs to — lets a
/// bare variant name (`@some`) be looked up without first knowing its sum
/// type.
struct variant_ref {
  const ast::type_decl *sum_decl = nullptr;
  const ast::sum_variant *variant = nullptr;
};

/// One `impl` block, plus the module and file it was declared in.
struct impl_ref {
  const ast::impl_decl *decl = nullptr;
  std::string module_name;
  file_id_type file_id = 0;
};

/// One `extend` block, plus the module and file it was declared in.
struct extend_ref {
  const ast::extend_decl *decl = nullptr;
  std::string module_name;
  file_id_type file_id = 0;
};

/// An inline or separate-file submodule, as its parent declares it.
struct submodule_ref {
  ast::visibility visibility = ast::visibility::def;
  file_id_type file_id = 0; ///< The file of the parent that declares it.
};

/// One name a `use` declaration binds into a file's local scope — either the
/// final path segment (`use a.b.c` binds `c`), a selected/renamed item
/// (`use a.b.{c as d}`), or a wildcard marker (`use a.b.*`). Paths are
/// absolute: a leading `super` is gone, and a settled binding (`settle_import`)
/// names the declaration itself rather than a `pub use` of it.
struct import_binding {
  std::string local_name;        ///< Name the import introduces locally.
  std::vector<std::string> path; ///< Source module path of the import.
  std::string leaf_name;         ///< Imported member name; empty for modules.
  bool is_wildcard = false;      ///< Whether this is a `use a.b.*` wildcard.
  source_span span;              ///< Location of the imported item/selector.
  std::string scope{};           ///< The module the `use` is written in.
  /// Whether a wildcard brought this name in. The members a wildcard's module
  /// declares have no binding of their own; its submodules and what it
  /// re-exports do.
  bool from_wildcard = false;
};

/// The absolute path of what `binding` names: a module or a module's member.
[[nodiscard]] auto import_target(const import_binding &binding)
    -> std::vector<std::string>;

/// The names `decl`, written in the module `scope`, binds: the trailing path
/// segment for a bare `use a.b.c`, one per selected or renamed item for
/// `use a.b.{c, d as e}`, or a single wildcard marker for `use a.b.*`. None
/// for the instantiation of a parameterized module, whose name the checker
/// binds to the instance, and none for a `super` above a root module.
[[nodiscard]] auto bindings_of_use(const ast::use_decl &decl,
                                   std::string_view scope)
    -> std::vector<import_binding>;

/// The name that `decl`, which gives a parameterized module its arguments,
/// binds to the instance: the one after `as`, or else `functor_name`.
[[nodiscard]] auto instance_alias(const ast::use_decl &decl,
                                  const std::string &functor_name)
    -> std::string;

/// Every declaration directly owned by one module, aggregated across every
/// file that contributes to it (a module may span several files).
struct module_members {
  std::string module_name;
  std::unordered_map<std::string, type_decl_ref> types;
  std::unordered_map<std::string, trait_decl_ref> traits;
  std::unordered_map<std::string, concept_decl_ref> concepts;
  std::unordered_map<std::string, signature_decl_ref> signatures;
  std::unordered_map<std::string, functor_decl_ref> functors;
  /// One function of each name. Another file of the module may have a `file
  /// def` of its own with the same name; those are in `file_functions`, and
  /// `find_function` picks the one a file means.
  std::unordered_map<std::string, func_decl_ref> functions;
  std::vector<func_decl_ref> file_functions;
  std::unordered_map<std::string, static_decl_ref> statics;
  std::unordered_map<std::string, variant_ref> variants;
  std::vector<impl_ref> impls;
  std::vector<extend_ref> extends;
  std::map<std::string, submodule_ref> submodules;
  /// What each `pub use` in the module makes a member of it, as written.
  std::vector<import_binding> reexports;
  /// For the module an instantiated functor makes: the module that declares
  /// the functor, whose names its members are written with, and the names
  /// only they see: each module parameter, bound to its argument, and the
  /// declaring module's own members.
  std::string functor_owner;
  /// The functor's own path. Its `super` is the declaring module.
  std::string functor_path;
  std::vector<import_binding> functor_imports;

  /// The function that `name` means in the code of `file`: a `file def` of
  /// that file, or else the module's function of that name, or null.
  [[nodiscard]] auto find_function(const std::string &name,
                                   file_id_type file) const
      -> const func_decl_ref *;

  /// The record of `decl`, or null when it is no function of the module: a
  /// method, a nested function, or an instance.
  [[nodiscard]] auto function_of(const ast::func_decl &decl) const
      -> const func_decl_ref *;

  /// Every function of the module, in no useful order.
  [[nodiscard]] auto all_functions() const -> std::vector<func_decl_ref>;

  /// Whether code in `module` and `file` sees a declaration of `name` here
  /// that is not a function.
  [[nodiscard]] auto shows(const std::string &name, std::string_view module,
                           file_id_type file) const -> bool;

  /// Whether the module itself declares `name`, other than as a submodule.
  [[nodiscard]] auto declares(const std::string &name) const -> bool;
};

/// Session-wide index of every module's declarations and every file's
/// imports, used by the checker to resolve names and types without
/// re-walking the AST for each lookup.
struct program_index {
  std::unordered_map<std::string, module_members> modules;
  std::unordered_map<file_id_type, std::vector<import_binding>> imports;

  /// Looks up a module by its fully-qualified dotted name, or `nullptr` if
  /// no file in the session declares it.
  [[nodiscard]] auto find_module(std::string_view module_name) const
      -> const module_members *;

  /// The absolute path of what `path` names once every `pub use` on the way
  /// is followed. A path that names nothing is returned as far as it could be
  /// followed.
  [[nodiscard]] auto resolve_path(std::vector<std::string> path) const
      -> std::vector<std::string>;

  /// `binding`, written in `file`, naming the declaration it stands for, and
  /// after a wildcard one binding for each submodule and each re-exported
  /// name it brings in. Needs every module to be indexed.
  [[nodiscard]] auto settle_import(import_binding binding,
                                   file_id_type file) const
      -> std::vector<import_binding>;

  /// Every import of `file` that code in `module` sees: those of the module
  /// itself, then of each module around it. One that names what it brings in
  /// comes before every wildcard.
  [[nodiscard]] auto imports_seen_from(file_id_type file,
                                       std::string_view module) const
      -> std::vector<const import_binding *>;
};

/// Builds a `program_index` by walking every input file's items, recording
/// each module's direct declarations and each file's `use` bindings
/// (recursing into inline submodules under their qualified name).
[[nodiscard]] auto build_program_index(const std::vector<parsed_module> &inputs)
    -> program_index;

} // namespace cinder::semantic
