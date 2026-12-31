#pragma once

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "src/parser/ast.h"
#include "src/semantic/checker_results.h"

namespace cinder::core {

using semantic::type_id;

/// The checker's records the emitter reads, and how a type read from them is
/// settled. Each member refers to a table the checker owns, so a source is
/// cheap to copy and lives no longer than the checker's tables.
///
/// The tables may be live: the checker emits compile-time code while it is
/// still checking. A type read from a record then may still be an inference
/// leaf, so every type the emitter reads goes through `settle` (or one of the
/// `settled` lookups, which copy a record out and settle the types in it).
/// The copy matters too: the checker's queries that `settle` and
/// `need_signature` run can insert into the tables being read.
struct emit_source {
  semantic::type_table &types;
  /// The name a function is compiled under (`checker::function_name`).
  std::function<std::string(const ast::func_decl &decl,
                            std::string_view owner_module, std::string written)>
      function_name;
  /// Written by the emitter for an `option` it makes (`for` over an
  /// iterator), and read for every struct and sum it builds.
  semantic::aggregate_shapes &shapes;
  const semantic::aggregate_shapes &open_shapes;

  const std::unordered_map<const ast::node *, type_id> &node_types;
  const std::unordered_map<const ast::call_expr *,
                           semantic::call_argument_mapping>
      &call_argument_mappings;
  const std::unordered_map<const ast::call_expr *, semantic::resolved_callee>
      &resolved_callees;
  const std::unordered_map<const ast::for_stmt *,
                           semantic::iterator_loop_dispatch>
      &for_iterator_dispatches;
  const std::unordered_map<const ast::node *, semantic::iterator_loop_dispatch>
      &comprehension_iterator_dispatches;
  const std::unordered_map<const ast::func_decl *, type_id>
      &inferred_return_types;
  const std::unordered_map<const ast::node *, const ast::node *>
      &spliced_fragments;
  const std::unordered_map<const ast::node *, std::string> &static_global_refs;
  const std::unordered_map<const ast::node *, std::vector<std::string>>
      &static_part_paths;
  const std::unordered_map<const ast::node *, std::string> &static_refs;
  const std::unordered_map<const void *, bool> &immutable_pattern_bindings;
  const std::unordered_map<const void *, semantic::pattern_name>
      &pattern_names;
  const std::unordered_map<const ast::module_path_expr *, std::vector<type_id>>
      &value_path_types;
  /// Every place expression's record (`semantic::place_record`).
  const std::unordered_map<const ast::node *, semantic::place_record> &places;
  const std::unordered_map<const ast::func_decl *,
                           semantic::trait_method_signature>
      &trait_method_signatures;

  // What the checker decided for lowering.
  const std::unordered_map<const ast::field_pattern *, type_id>
      &struct_pattern_field_types;
  const std::unordered_map<const ast::struct_field_init *, type_id>
      &struct_literal_field_types;
  const std::unordered_map<const ast::struct_field_init *, type_id>
      &struct_literal_field_expected;
  const std::unordered_map<const ast::node *, semantic::resolved_callee>
      &resolved_fn_values;
  /// Keyed by the `binary_expr` or the unary `-`'s `unary_expr`.
  const std::unordered_map<const ast::node *, semantic::resolved_callee>
      &operator_dispatches;
  /// A compound assignment dispatched to its operator's method.
  const std::unordered_map<const ast::assign_stmt *, semantic::resolved_callee>
      &compound_dispatches;
  const std::unordered_map<const ast::binary_expr *, type_id>
      &ord_dispatch_result_types;
  const std::unordered_map<const ast::array_expr *,
                           semantic::array_literal_conversion>
      &array_literal_conversions;
  const std::unordered_map<const ast::expr *, semantic::interp_dispatch>
      &interp_dispatches;
  /// The task each `async def` and task block makes.
  const std::unordered_map<const ast::node *, semantic::task_record>
      &task_types;
  const std::unordered_map<const ast::call_expr *,
                           semantic::type_param_reflection>
      &type_param_reflections;
  const std::unordered_map<const ast::call_expr *, semantic::reified_value>
      &reflection_folds;
  const std::unordered_map<const ast::call_expr *, semantic::type_query>
      &type_queries;
  const std::unordered_map<const ast::for_expr *,
                           semantic::comprehension_dispatch>
      &comprehension_dispatches;
  const std::unordered_map<const ast::array_expr *,
                           semantic::comprehension_dispatch>
      &runtime_fill_dispatches;
  const std::unordered_map<const ast::call_expr *,
                           semantic::comprehension_dispatch>
      &crew_error_dispatches;
  const std::unordered_map<const ast::call_expr *, type_id>
      &crew_error_task_types;
  const std::unordered_map<const ast::static_decl *,
                           std::vector<semantic::reified_value>>
      &static_for_elements;
  const std::unordered_map<const ast::static_decl *,
                           semantic::comprehension_dispatch>
      &static_for_dispatches;
  const std::unordered_map<const ast::static_decl *,
                           std::vector<semantic::static_for_iteration>>
      &static_for_iterations;
  const std::unordered_map<const ast::try_expr *, semantic::resolved_callee>
      &try_conversions;
  const std::unordered_map<const ast::try_expr *, type_id>
      &try_conversion_types;
  const semantic::fmt_runtime_types &fmt_types;
  const std::vector<semantic::synthesized_method> &synthesized_trait_defaults;
  const std::vector<semantic::const_generic_instance> &const_generic_instances;
  /// Those that a call in a template names, by declaration.
  const std::unordered_map<const ast::func_decl *, semantic::symbolic_instance>
      &symbolic_instances;
  /// Whether a function is generic over its unannotated parameters.
  std::function<bool(const ast::func_decl &)> is_open_param_template;
  /// Whether a template holds a call whose result only its instances know.
  std::function<bool(const ast::func_decl &)> has_unsaid_call;
  const std::unordered_set<const ast::func_decl *> &comptime_only_functions;
  const std::vector<semantic::functor_instance> &functor_instances;
  const std::vector<semantic::synthesized_item_splice>
      &synthesized_item_splices;
  const std::unordered_map<const ast::node *, semantic::reified_value>
      &static_values;
  const std::unordered_map<const ast::call_expr *, semantic::reified_value>
      &folded_comptime_calls;
  const std::unordered_map<const ast::call_expr *, semantic::layout_query>
      &layout_queries;
  const std::unordered_map<const ast::call_expr *, type_id> &ptr_casts;
  const std::unordered_set<const ast::call_expr *> &slice_from_raw_parts_calls;
  /// Calls whose method takes no `self`; what stands before the dot is
  /// evaluated all the same.
  const std::unordered_set<const ast::call_expr *> &unused_receiver_calls;
  const std::unordered_map<const ast::call_expr *,
                           semantic::stack_buffer_request> &stack_buffers;
  const std::unordered_map<const ast::static_decl *,
                           semantic::static_global_def> &static_global_defs;
  const std::unordered_map<const ast::static_decl *, bool>
      &static_if_taken_branch;
  /// A template's `static if` that only an instance decides: what each arm
  /// may assume (`static_if_arms`).
  const std::unordered_map<const ast::static_decl *, semantic::static_if_arms>
      &static_if_arms;
  const std::unordered_map<const ast::node *, std::string>
      &unreadable_static_refs;
  const std::unordered_map<const ast::node *, const ast::static_decl *>
      &static_fragment_refs;
  const std::unordered_map<std::string, std::string> &static_global_owners;
  const std::unordered_set<const ast::index_expr *> &proven_in_bounds;
  const std::unordered_set<const ast::contract_clause *> &elided_contracts;
  /// The conversion the checker applied at each value boundary.
  const std::unordered_map<const ast::node *, semantic::conversion>
      &conversions;
  /// The same for each shorthand struct field (`{x}`).
  const std::unordered_map<const ast::struct_field_init *, semantic::conversion>
      &shorthand_conversions;
  /// How each method receiver and dispatch operand reaches its parameter.
  const std::unordered_map<const ast::expr *, semantic::lending> &lendings;

  // What the ownership check reads, and the emitter with it.
  const std::unordered_map<const ast::lambda_expr *,
                           std::vector<const ast::lambda_expr *>>
      &generic_lambda_instances;
  const std::unordered_map<const void *, const ast::lambda_expr *>
      &generic_lambda_refs;
  const std::unordered_map<const ast::lambda_expr *,
                           semantic::generic_lambda_origin>
      &generic_lambda_uses;
  /// Each use of a generic function or an intrinsic as a value, and the
  /// lambda calling it that the use stands for.
  const std::unordered_map<const ast::expr *, const ast::lambda_expr *>
      &function_lambdas;
  const std::unordered_map<const ast::func_decl *, semantic::implicit_signature>
      &implicit_signatures;
  const std::unordered_map<const ast::func_decl *, const ast::func_decl *>
      &instance_templates;
  const std::unordered_map<const ast::func_decl *, std::vector<type_id>>
      &instance_generic_args;
  const semantic::type_classes &classes;
  /// What a declaration's bounds state about type parameters, keyed by the parameter list (a function's, or an `impl` or
  /// `extend` block's): `function::bounds`.
  const std::unordered_map<const std::vector<ast::type_param> *,
                           core::declared_bounds> &declared_bounds;
  /// The type parameters a category bound limits in every body that can name
  /// them, as of now.
  std::function<std::vector<generic_domain>()> declared_domains;

  /// Settles a type read from a record: leaves replaced by their solutions
  /// and refinements erased. Empty when the records are settled already.
  std::function<type_id(type_id)> settle_type;
  /// Settles a type that an instance keeps in its template's parameters
  /// (`semantic::pattern_name`), which `settle_type` reports as unfinished
  /// when the code runs at compile time. Empty to use `settle_type`.
  std::function<type_id(type_id)> settle_template_type;
  /// Runs before the emitter reads a callee's signature records, so a
  /// callee the checker has not reached yet is checked first. Empty when
  /// checking is over.
  std::function<void(const ast::func_decl &)> need_signature;
  /// Runs when the emitter has read that signature.
  std::function<void()> signature_done;
  /// Whether a value of a type copies, decided now. Set when types the
  /// emitter settles may be newer than `classes`; empty to read `classes`.
  std::function<bool(type_id, std::span<const type_id>)> copy_type;
  /// Whether a type as the checker recorded it does not copy where the type
  /// it settles to does (`expr::opaque`).
  std::function<bool(type_id)> hides_copy;
  /// Adds the shape of every struct and sum type interned since `shapes`
  /// and `open_shapes` were filled, for a type the emitter settled just now.
  /// Empty when the shapes cover every type the emitter can meet.
  std::function<void()> add_shapes;

  [[nodiscard]] auto settle(type_id id) const -> type_id {
    return settle_type ? settle_type(id) : id;
  }
  auto settle_in_place(type_id &id) const -> void { id = settle(id); }
  auto settle_in_place(std::vector<type_id> &ids) const -> void;
  auto settle_in_place(semantic::reified_value &value) const -> void;
  auto settle_in_place(std::vector<semantic::reified_value> &values) const
      -> void;
  auto settle_in_place(std::vector<semantic::deref_step> &steps) const -> void;
  auto settle_in_place(semantic::place_reach &reach) const -> void;
  auto settle_in_place(semantic::place_record &record) const -> void;
  auto settle_in_place(semantic::iterator_loop_dispatch &dispatch) const
      -> void;
  auto settle_in_place(semantic::comprehension_dispatch &dispatch) const
      -> void;
  auto settle_in_place(semantic::array_literal_conversion &conversion) const
      -> void;
  auto settle_in_place(semantic::interp_dispatch &dispatch) const -> void;
  auto settle_in_place(semantic::task_record &record) const -> void;
  auto settle_in_place(semantic::layout_query &query) const -> void;
  auto settle_in_place(semantic::stack_buffer_request &request) const -> void;
  auto settle_in_place(std::vector<semantic::static_for_iteration> &iterations)
      const -> void;
  auto settle_in_place(semantic::static_global_def &def) const -> void;
  auto settle_in_place(semantic::implicit_signature &signature) const -> void;
  /// Settles both types, and decides a `pending` conversion from them.
  auto settle_in_place(semantic::conversion &record) const -> void;
  /// Settles `have`, and decides a `pending` lending from it.
  auto settle_in_place(semantic::lending &record) const -> void;
  auto settle_in_place(semantic::resolved_callee &callee) const -> void;
  auto settle_in_place(semantic::pattern_name &name) const -> void {
    name.type = settle_template_type ? settle_template_type(name.type)
                                     : settle(name.type);
  }
  /// A record that holds no type the emitter reads.
  template <typename Record> auto settle_in_place(Record &) const -> void {}

  /// `map[key]`, copied out and settled; `nullopt` when there is none.
  template <typename Map, typename Key>
  [[nodiscard]] auto settled(const Map &map, const Key &key) const
      -> std::optional<typename Map::mapped_type> {
    const auto found = map.find(key);
    if (found == map.end()) {
      return std::nullopt;
    }
    auto copy = found->second;
    settle_in_place(copy);
    return copy;
  }

  /// Whether a value of `id` copies rather than moves, where the parameters
  /// `here` are known to copy (as `core::program_facts::is_copy`).
  [[nodiscard]] auto is_copy(type_id id, std::span<const type_id> here) const
      -> bool {
    return copy_type ? copy_type(id, here)
                     : semantic::copies_here(types, classes, id, here);
  }
};

} // namespace cinder::core
