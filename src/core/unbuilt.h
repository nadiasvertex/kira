#pragma once

#include <cstdint>
#include <string_view>

/// The features of the language the compiler does not build yet.
namespace cinder::core {

/// One feature the compiler does not build yet. This is the only list: a
/// program that uses one is reported by the checker, at the construct, in the
/// words `describe` gives. Nothing after the checker refuses a program for a
/// missing feature. When a feature is built, its entry goes.
enum class unbuilt : std::uint8_t {
  alternatives_outside_match,
  asm_block,
  async_contract,
  async_generator,
  async_without_return_type,
  bare_yield,
  borrowed_loop,
  captured_part,
  compound_index_set,
  computed_value_in_type,
  conditional_wait,
  destructuring_in_spliced_code,
  exit_from_value,
  field_write_with_invariant,
  float128,
  generic_default,
  generic_length_pattern,
  guard_on_owned_part,
  infallible_result_task,
  local_static,
  membership,
  nested_declaration,
  open_range,
  owned_alternatives,
  owned_array_iteration,
  owned_array_pattern,
  owned_array_task_result,
  owned_element_write,
  owned_part_test,
  pipe,
  range_value_index,
  range_value_loop,
  self_by_value,
  sequence_pattern,
  static_expression,
  static_function_value,
  static_reference_read,
  too_many_alternatives,
  trait_object,
  unnamed_coroutine,
  yield_in_expression,
};

struct unbuilt_feature {
  /// Completes "... is not supported yet".
  std::string_view what;
  /// What to write until it is built.
  std::string_view help;
};

[[nodiscard]] auto describe(unbuilt feature) -> unbuilt_feature;

} // namespace cinder::core
