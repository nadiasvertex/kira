#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "src/parser/ast.h"
#include "src/semantic/type_table.h"

namespace cinder::core {

using semantic::type_id;

/// One satisfaction term: what a type must meet. A generic parameter's
/// bound (`T: ord + show`) is one `bound` per term, and so is each
/// requirement an impl, a trait's `requires` clause or a concept states.
///
/// `subject` and `args` are types in the terms of whoever states the bound:
/// a template's own parameters, an impl's parameters, a trait's or a
/// concept's. An argument that is `k_unknown_type` was not written and
/// matches any type (`T: iterator` with no element type).
struct bound {
  enum class form : std::uint8_t {
    copy,     ///< `copy`.
    trait,    ///< `trait[args]`; `send` and `share` are traits too.
    concept_, ///< A concept that is not a category: `concept[args]`.
    category, ///< A category concept (`integer`): one of `members`.
  };
  form kind = form::trait;
  type_id subject = semantic::k_unknown_type;
  const ast::trait_decl *trait = nullptr;
  const ast::concept_decl *concept_decl = nullptr;
  /// The trait's arguments, or the concept's arguments after its subject.
  std::vector<type_id> args;
  /// A category's builtin types, sorted by id.
  std::vector<type_id> members;
  /// How the term is written, for a message: `ord`, `iterator[T]`.
  std::string spelled;
};

/// A generic parameter and the builtin types it ranges over
/// (`function::domains`). Sorted members; an empty list is code no
/// instance reaches.
struct generic_domain {
  type_id param = semantic::k_unknown_type;
  std::vector<type_id> members;
};

/// What the bounds of one declaration say about type parameters.
struct declared_bounds {
  std::vector<bound> bounds;
  /// What they say in this declaration alone, because another one introduces
  /// the parameter: those that copy, and those a category limits.
  std::vector<type_id> copy_params;
  std::vector<generic_domain> domains;
};

/// One `impl` of a trait, or what stands for one: a `deriving` clause, or
/// a builtin type's trait the compiler supplies (`str: eq`). `target` and
/// `trait_args` are patterns over `params`, and an empty `trait_args` says
/// nothing about the trait's arguments; `bounds` are what the impl needs of
/// its parameters (their inline bounds and its `where` clause).
struct impl_entry {
  std::vector<type_id> params;
  type_id target = semantic::k_unknown_type;
  std::vector<type_id> trait_args;
  std::vector<bound> bounds;
  /// The associated types the impl sets, over `params`.
  std::unordered_map<std::string, type_id> assoc;
  /// A `deriving` clause: every instance of this declaration has the trait,
  /// whatever its arguments. `target` is then unused.
  const ast::type_decl *any_instance_of = nullptr;
};

/// A trait's parameters and what its `requires` clause adds: each required
/// term's `subject` is the trait's `Self`, and its arguments are in terms
/// of `params`.
struct trait_entry {
  std::vector<type_id> params;
  std::vector<bound> required;
  /// Each associated type with a default, over `params` and `self`: what an
  /// impl that does not set it has.
  std::unordered_map<std::string, type_id> assoc_defaults;
  /// What the trait says of its associated types. Each term's `subject` is
  /// the projection of `self`, and its arguments are over `params` and `self`.
  std::vector<bound> assoc_bounds;
  type_id self = semantic::k_unknown_type;
};

/// A concept that is not a category: its parameters (the first is its
/// subject) and the trait, concept and `copy` terms its body states over
/// them. `value_constraints` counts the constraints that are compile-time
/// expressions (`size_of[T]() <= 64`), which the verifier does not
/// evaluate.
struct concept_entry {
  std::vector<type_id> params;
  std::vector<bound> constraints;
  std::size_t value_constraints = 0;
};

/// The program's impl table and its trait and concept definitions: what
/// the verifier's own satisfaction check (rules B1 to B3) reads. The checker
/// builds it once it has registered every impl.
struct bound_table {
  std::unordered_map<const ast::trait_decl *, std::vector<impl_entry>> impls;
  std::unordered_map<const ast::trait_decl *, trait_entry> traits;
  std::unordered_map<const ast::concept_decl *, concept_entry> concepts;
  /// `std.traits`'s `send` and `share`, which a type meets by its parts
  /// (B3) rather than by an impl. Null when the program has no `std.traits`.
  const ast::trait_decl *send = nullptr;
  const ast::trait_decl *share = nullptr;
  /// The standard traits whose calls the ownership check reads: the ones
  /// `xs[i]` and a handle's field access call.
  /// Null like `send`; a module's own trait of the same name is none of them.
  const ast::trait_decl *index = nullptr;
  const ast::trait_decl *index_ref = nullptr;
  const ast::trait_decl *index_set = nullptr;
  const ast::trait_decl *deref = nullptr;
  const ast::trait_decl *deref_mut = nullptr;
};

} // namespace cinder::core
