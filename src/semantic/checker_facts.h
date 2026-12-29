#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "src/parser/ast.h"
#include "src/semantic/ids.h"
#include "src/semantic/receiver.h"
#include "src/semantic/type_table.h"

/// The checker's results that the stages after it read about the whole
/// program, through `core::program_facts`: trait method signatures, drop
/// plans, static values, the `std.fmt` types, and the ownership type
/// classes. The rest of what the checker records is in `checker_results.h`,
/// which only the checker and the emitter read.
namespace cinder::semantic {

/// A trait method's signature as its trait declares it, in the trait's own
/// terms. A call through a bound is this signature with `generic_params`
/// replaced by `Self`, the bound's trait arguments and the call's own
/// arguments, in that order.
struct trait_method_signature {
  const ast::trait_decl *trait = nullptr;
  std::string trait_name;
  std::string owner_module;
  /// The trait's `self` (`type_param("self")`), then the trait's
  /// parameters, then the method's own.
  std::vector<type_id> generic_params;
  /// The `fn` type, receiver first: `&self` for `self`, `&mut self` for
  /// `mut self`, `self` for a consuming receiver.
  type_id signature = k_unknown_type;
  /// The mode the trait declares; never `by_value`.
  receiver_mode receiver = receiver_mode::none;
};

/// The declaration a module-qualified free-function call (`std.io.open(...)`),
/// a type-qualified associated-function call (`io_error.from(...)`), or a
/// genuine instance-method call (`x.method(...)`) resolved to — recorded by
/// `infer_qualified_call`/`infer_method_call` (`check.cpp`) since lowering
/// has no way to redo this resolution itself (it never re-walks
/// `program_index`). `owner_module` is the module that declares `decl`;
/// `impl_target_type` is the bare name of the target type an associated
/// function or method was resolved on (e.g. `io_error` for `io_error.from`,
/// `file` for `file_value.write(...)`), empty for an ordinary
/// module-qualified free function. `receiver` is the AST expression the
/// method was called on (`field.object`) for a real instance-method call —
/// lowering evaluates it and passes it as the callee's hidden first (`self`)
/// argument; null for every other call shape (there is no receiver to pass).
/// A call through a bound, as the template sees it: the trait, the type the
/// bound is on (`Self`), and the bound's trait arguments, all in the
/// template's own parameters.
struct bound_call {
  const ast::trait_decl *trait = nullptr;
  type_id self_type = k_unknown_type; ///< The bound's subject, e.g. `I`.
  std::vector<type_id> trait_args;    ///< The fact's arguments, e.g. `[T]`.
};

struct resolved_callee {
  const ast::func_decl *decl = nullptr;
  std::string owner_module{};
  std::string impl_target_type{};
  const ast::expr *receiver = nullptr;
  /// The trait whose method this call reaches, when it goes through a trait
  /// impl (`method_entry::trait_decl`) or a bound; null otherwise.
  const ast::trait_decl *trait = nullptr;
  /// Inside a template, for a callee that is itself a template: its generic
  /// arguments in its template parameter order (the enclosing block's, then
  /// its own), written in the caller's parameters. Empty everywhere else,
  /// including every instance: there the callee is an instance, whose
  /// arguments are `instance_generic_args`.
  std::vector<type_id> template_args{};
  /// A call through a bound (`x.next()` with `I: iterator[T]`, `T.zero()`):
  /// `decl` is the trait's method, `template_args` the method's own
  /// arguments, and the trait's signature for it is in
  /// `checker_output::trait_method_signatures`. Only inside a template;
  /// each instance's record names the impl's method instead.
  std::optional<bound_call> bound{};
};

/// A static value: a compile-time value written into the program, with the
/// type of every part resolved so lowering can rebuild it without the
/// checker's type queries. It is the one form for every such value: a read
/// of a `static` or of a part of one (`static_values`), a reified global
/// (`static_global_defs`), a folded call (`folded_comptime_calls`), a
/// reflection answer, and a `static for` loop binding or element.
/// `checker::reify_value` builds it from the evaluator's value.
/// `leaf` holds a `scalar`'s number, boolean or string. `names` holds a
/// `structure`'s field names (parallel to `parts`) or a `variant`'s tag (its
/// only entry). A `collection` is built by handing an array of `parts` to
/// `from_array`: `conversion` is the synthesized literal whose
/// `array_literal_conversions` entry (`core::emit_source`) names that
/// constructor. A `reference` points at a value of its own, stored as the
/// global `names` gives: its name, then the module that owns it.
struct reified_value {
  enum class shape : uint8_t {
    scalar,
    array,
    tuple,
    collection,
    structure,
    variant,
    reference
  };
  shape kind = shape::scalar;
  type_id type = 0;
  comptime::value leaf{};
  std::vector<std::string> names{};
  std::vector<reified_value> parts{};
  const ast::array_expr *conversion = nullptr;
};

/// What it takes to drop one value of a struct/sum type — see
/// `checker::resolve_drop_plans` (`check.cpp`). `own_drop` is this type's own
/// `impl drop`, if it has one; `droppable_fields` are the struct fields (in
/// declaration order), or a tuple's members (named "0", "1", ...), that are
/// themselves droppable, whether or not this
/// type has an `own_drop` of its own — the spec's implicit field-wise rule
/// applies regardless. A sum type instead lists `variant_drops`: for each
/// variant with a droppable payload slot, that variant's arity and the
/// droppable slots, so lowering can match on the active variant and drop
/// only that variant's payload. A `type_id` absent from
/// `checker_output::drop_plans` is not droppable at all; that absence is the
/// scope-exit drop pass's only "should I even look at this local" test.
struct variant_drop {
  std::string variant{};
  size_t arity = 0; ///< Total payload slots, droppable or not.
  std::vector<std::pair<size_t, type_id>> droppable_payloads{};
};

struct drop_plan {
  std::optional<resolved_callee> own_drop{};
  /// With `own_drop`: the name lowering calls it by, `impl_target_type::drop`
  /// or, for a monomorphized instance, the instance's own mangled name.
  std::string own_drop_name{};
  std::vector<std::pair<std::string, type_id>> droppable_fields{};
  std::vector<variant_drop> variant_drops{}; ///< Sum types only.
  /// A `generator[T]`: dropping one that has not finished resumes it once to
  /// return, which drops what its body still owns. The coroutine is then
  /// freed (`scheduler::release`).
  bool cancels_generator = false;
  /// A `fn` value: what its closure environment owns depends on which lambda
  /// made it, so dropping one runs the drop glue the closure carries, if any.
  /// The glue is a `fn() -> unit` of this type over the same environment.
  std::optional<type_id> closure_glue{};
  /// An `array[T, n]` whose elements need a drop: `T`. Dropping the array
  /// drops each element in index order, through `element_pointer` (`*mut T`).
  /// `length` is `n`.
  std::optional<type_id> element{};
  type_id element_pointer = k_unknown_type;
  std::uint64_t length = 0;
};

/// One value of the program stored once as a global: a top-level `static let`
/// that some read borrows, or the value a reference in one points at. Its text
/// and collections belong to the global, so nothing frees them: a read that
/// takes a value builds it again. `value` is its compile-time value with every
/// part typed (see `reified_value`). `hir::lower_module_items` looks a module's own
/// `static_decl` items up here (by declaration pointer) and lowers a
/// matching entry into an `hir_static_global`; `name` is unique across the
/// whole program, so every backend can key one flat global table by it
/// regardless of which module a reference lives in — mirroring how the
/// existing cross-module function table already works.
struct static_global_def {
  std::string name;
  type_id type;
  reified_value value;
  /// Set when a reference points at it, so that its declaration is not in the
  /// source: how many such globals were made before it. One is made after
  /// those that its own value points at.
  std::optional<std::size_t> referent{};
};

/// A copy of a generic lambda. A lambda bound by `let f = (x) => ...` with
/// an unannotated parameter is generic, and each use of `f` checks a copy of
/// it for that use's types. The ownership check names the uses when two
/// copies each move the same capture.
struct generic_lambda_copy {
  /// The lambda as written, by its key in the core of the function that
  /// holds the copies (`core::lambda::copy_of`).
  node_key generic = node_key::none;
  std::string name;                          ///< The name it is bound to.
  source_span use;                           ///< The use that made this copy.
  /// The use that made the copy before this one; absent for the first.
  std::optional<source_span> previous_use;
};

/// The `std.fmt` types and the builtin scalars lowering needs ahead of a
/// `std.fmt` helper call, resolved once from `std.fmt`'s declarations.
struct fmt_runtime_types {
  type_id format_spec = 0;
  type_id align_mode = 0;
  type_id sign_mode = 0;
  /// Builtin scalar types lowering needs for casts ahead of a `std.fmt`
  /// helper call (e.g. widening an `int32` to `int64` before
  /// `fmt_show_i64`) — resolved here for the same reason the `box_*`/
  /// `format_spec` ids above are: `type_table::builtin` needs mutable
  /// access to intern-or-fetch, which `hir::lower` (holding only a `const
  /// type_table&`) doesn't have. `bool`/`usize`/`char` aren't included
  /// since `type_table` already exposes those three as const lookups.
  type_id str_type = 0;
  /// `std.string.string`, and its `as_str`, which lowering calls where a
  /// `string` is lent as a `str`. Zero/null when the module is absent.
  type_id string_type = 0;
  const ast::func_decl *string_as_str = nullptr;
  type_id int64_type = 0;
  type_id uint64_type = 0;
  type_id uint32_type = 0;
  type_id uint8_type = 0;
  type_id float64_type = 0;
  /// `option[align_mode]`/`option[usize]` — needed to build a structurally
  /// correct `@some(...)`/`@none` `hir_variant_init` for `format_spec.align`/
  /// `.width`/`.precision`, since a sum-type value's tag/slot layout depends
  /// on its exact `type_id`, not just its variant name.
  type_id option_align_mode = 0;
  type_id option_usize = 0;
};

/// Which interned types carry borrows, own what, and copy: computed over the
/// whole type table once checking finishes. The ownership check reads them.
struct type_classes {
  /// Every interned `type_id` whose values can carry a borrow: a view
  /// (`slice`/`mut slice`, `cell`/`mut cell`), a reference (`&T`/`&mut T`),
  /// a callable (`fn(...)`, since a closure may hold `&`/`&mut` captures), or
  /// a type parameter (it may be instantiated with any of these) — directly
  /// or inside a struct field, sum variant payload, tuple element, array
  /// element, or generic argument. Computed over the whole table once
  /// checking finishes (`checker::type_carries_borrow`), because resolving a
  /// struct's field types needs the generic substitution only the checker
  /// has. The ownership checker (`check_ownership`) reads it to decide
  /// whether copying or moving a value also copies the borrows it holds.
  /// A `str` is a view too: it may borrow the `string` it was lent from.
  std::unordered_set<type_id> borrow_bearing_types;
  /// The subset of `borrow_bearing_types` that carries a borrow of its own,
  /// not only through a type parameter: `&T` and `box[&int32]` are in it,
  /// `T` and `box[T]` are not. A call whose declared result is outside this
  /// set can only hand back borrows that arrived through an argument typed
  /// with one of the result's type parameters.
  std::unordered_set<type_id> own_borrow_bearing_types;
  /// The subset of `borrow_bearing_types` whose values can hold a way to
  /// change storage they do not own: a `&mut`, a mutable view, a callable or
  /// coroutine, or a type parameter. A store through a value outside it
  /// cannot happen, so a store's target is found only through loans of
  /// these.
  std::unordered_set<type_id> mut_bearing_types;
  /// The types whose values hold a handle to shared storage a borrow may be
  /// stored in through a `&` of the handle: a lock, channel or watch of
  /// `std.sync`, or a guard of a lock, whose value can carry a borrow. The
  /// handle may be inside the type, behind a reference, or in the
  /// signature of a callable.
  std::unordered_set<type_id> cell_types;
  /// The table size the three sets above were computed at. A type interned
  /// later (the emitter makes `&fn(T) -> U` for a call through a held
  /// closure) is in none of them, which says nothing about it.
  std::size_t classified_types = 0;
  /// For each type in `own_borrow_bearing_types`, what the references and
  /// views in its own structure may point at, through every level of
  /// indirection; `k_unknown_type` stands for anything (a callable's
  /// environment, an unknown type). A type parameter contributes nothing: a
  /// body generic in `T` cannot make a `T` that points anywhere. The
  /// ownership check reads it, with `owned_components`, to decide whether a
  /// value of a type can hold a borrow of an argument's place.
  std::unordered_map<type_id, std::vector<type_id>> pointee_types;
  /// For each type, the type itself and every type a value of it owns, in
  /// fields, elements and payloads but not behind a reference or view;
  /// `k_unknown_type` stands for anything. A borrow of part of a value
  /// points at one of these.
  std::unordered_map<type_id, std::vector<type_id>> owned_components;
  /// The type parameters that the declaration which introduces them bounds
  /// by `copy`, or by a category of `copy` scalars, so they copy in every body
  /// that can name them. What another declaration says of a parameter (a
  /// method's bound on its block's `T`) is in `core::function::copy_params`.
  std::unordered_set<type_id> copy_type_params;
  /// The types that are `copy` when their parts are, with the type
  /// parameters that have to copy for that (none for `option[int32]`): the sum
  /// types (user sums, `option`, `result`) that have no `drop` and hold nothing
  /// that always moves, and the ranges (ch. 14, Copy and move). Computed over
  /// the whole table once checking finishes, because a generic sum's payload
  /// types need the checker's substitution.
  std::unordered_map<type_id, std::vector<type_id>> copy_when;
};

/// Whether a value of `id` copies, read from `classes`. `here` are the type
/// parameters known to copy only where the question is asked.
[[nodiscard]] inline auto copies_here(const type_table &types,
                                      const type_classes &classes, type_id id,
                                      std::span<const type_id> here) -> bool {
  const auto param_copies = [&](type_id param) -> bool {
    return classes.copy_type_params.contains(param) ||
           std::ranges::contains(here, param);
  };
  if (types.is_copy(id) || param_copies(id)) {
    return true;
  }
  const auto parts = classes.copy_when.find(types.strip_refinement(id));
  return parts != classes.copy_when.end() &&
         std::ranges::all_of(parts->second, param_copies);
}

} // namespace cinder::semantic
