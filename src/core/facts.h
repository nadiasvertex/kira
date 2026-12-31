#pragma once

#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "src/core/bounds.h"
#include "src/parser/ast.h"
#include "src/semantic/aggregate_shape.h"
#include "src/semantic/checker_facts.h"
#include "src/semantic/ids.h"
#include "src/semantic/instantiation_notes.h"
#include "src/semantic/program_override.h"
#include "src/semantic/type_table.h"

namespace cinder::core {

using semantic::type_id;

/// What the stages after the checker read about the whole program, as
/// opposed to what one function's core holds. It views tables the checker
/// owns, so it is cheap to copy and lives no longer than they do. The type
/// table is mutable: lowering and the storage form intern the types they
/// make (a reference to a value, a pointer to an element).
///
/// The checker's other records are its working state, which only the
/// checker and its emitter read.
class program_facts {
public:
  /// The tables a `program_facts` views.
  struct tables {
    semantic::type_table *types = nullptr;
    /// Concrete members of every settled struct and sum instance.
    const semantic::aggregate_shapes *shapes = nullptr;
    /// Members of struct and sum types that mention a generic parameter, in
    /// terms of those parameters; read only to check generic templates.
    const semantic::aggregate_shapes *open_shapes = nullptr;
    const std::unordered_map<type_id, semantic::drop_plan> *drop_plans =
        nullptr;
    /// Each trait method whose signature settles in its trait's terms.
    const std::unordered_map<const ast::func_decl *,
                             semantic::trait_method_signature>
        *trait_method_signatures = nullptr;
    /// The trait method each method of a trait impl implements.
    const std::unordered_map<const ast::func_decl *, const ast::func_decl *>
        *impl_trait_methods = nullptr;
    const semantic::type_classes *classes = nullptr;
    /// The top-level statics stored as globals, by declaration.
    const std::unordered_map<const ast::static_decl *,
                             semantic::static_global_def> *static_globals =
        nullptr;
    /// Each global's name, to the module that declares it.
    const std::unordered_map<std::string, std::string> *static_global_owners =
        nullptr;
    const semantic::fmt_runtime_types *fmt_types = nullptr;
    /// The impl table and the trait and concept definitions the verifier's
    /// bound rules read. Null reads as an empty table.
    const bound_table *bounds = nullptr;
    /// Where the library reached a method of the program by name. Null reads
    /// as none.
    const std::vector<semantic::program_override> *overrides = nullptr;
    /// The calls that led to each instance, outermost first. Null reads as
    /// none.
    const std::unordered_map<const ast::func_decl *,
                             std::vector<semantic::instantiation_frame>>
        *instance_sites = nullptr;
  };

  program_facts() = default;
  explicit program_facts(const tables &viewed) : tables_(viewed) {}

  [[nodiscard]] auto types() const -> semantic::type_table & {
    return *tables_.types;
  }
  [[nodiscard]] auto overrides() const
      -> const std::vector<semantic::program_override> & {
    static const auto none = std::vector<semantic::program_override>{};
    return tables_.overrides != nullptr ? *tables_.overrides : none;
  }
  [[nodiscard]] auto sites_of(const ast::func_decl *instance) const
      -> std::span<const semantic::instantiation_frame> {
    if (tables_.instance_sites == nullptr) {
      return {};
    }
    const auto found = tables_.instance_sites->find(instance);
    return found != tables_.instance_sites->end()
               ? std::span<const semantic::instantiation_frame>{found->second}
               : std::span<const semantic::instantiation_frame>{};
  }
  [[nodiscard]] auto shapes() const -> const semantic::aggregate_shapes & {
    return *tables_.shapes;
  }
  [[nodiscard]] auto open_shapes() const
      -> const semantic::aggregate_shapes & {
    return *tables_.open_shapes;
  }
  [[nodiscard]] auto drop_plans() const
      -> const std::unordered_map<type_id, semantic::drop_plan> & {
    return *tables_.drop_plans;
  }
  [[nodiscard]] auto trait_method_signatures() const
      -> const std::unordered_map<const ast::func_decl *,
                                  semantic::trait_method_signature> & {
    return *tables_.trait_method_signatures;
  }
  [[nodiscard]] auto impl_trait_methods() const
      -> const std::unordered_map<const ast::func_decl *,
                                  const ast::func_decl *> & {
    return *tables_.impl_trait_methods;
  }
  [[nodiscard]] auto classes() const -> const semantic::type_classes & {
    return *tables_.classes;
  }
  [[nodiscard]] auto static_globals() const
      -> const std::unordered_map<const ast::static_decl *,
                                  semantic::static_global_def> & {
    return *tables_.static_globals;
  }
  [[nodiscard]] auto static_global_owners() const
      -> const std::unordered_map<std::string, std::string> & {
    return *tables_.static_global_owners;
  }
  [[nodiscard]] auto fmt_types() const -> const semantic::fmt_runtime_types & {
    return *tables_.fmt_types;
  }
  [[nodiscard]] auto bounds() const -> const bound_table & {
    static const auto k_empty = bound_table{};
    return tables_.bounds != nullptr ? *tables_.bounds : k_empty;
  }

  /// Whether a value of `id` copies rather than moves: `type_table::is_copy`,
  /// a type parameter bounded by `copy`, or a sum or range whose parts copy.
  /// `here` are the parameters known to copy only where the question is
  /// asked: `function::copy_params`, and those of the `static_if` arms around
  /// it (`arm_facts::copy_params`).
  [[nodiscard]] auto is_copy(type_id id, std::span<const type_id> here) const
      -> bool {
    return semantic::copies_here(*tables_.types, *tables_.classes, id, here);
  }

private:
  tables tables_{};
};

} // namespace cinder::core
