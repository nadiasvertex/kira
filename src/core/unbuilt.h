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
  asm_block,
  async_contract,
  async_generator,
  async_without_return_type,
  bare_yield,
  compound_index_set,
  float128,
  local_static,
  membership,
  nested_declaration,
  open_range,
  pipe,
  range_value_index,
  static_expression,
  static_function_value,
  static_reference_read,
  too_many_alternatives,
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
