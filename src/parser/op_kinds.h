#pragma once

#include <cstdint>
#include <string_view>

/// The operators and capture modes the parser normalizes the source to. They
/// are vocabulary, not syntax: the stages after the checker (the core, HIR,
/// the storage form) name operators by them without reading the AST.
namespace cinder::ast {

/// @brief Normalized binary operators produced by expression and pattern
/// parsing.
///
/// Surface syntax maps onto this enum so later phases can reason about operator
/// semantics without carrying token kinds around.
enum class binary_op : uint8_t {
  // Pipe
  pipe, ///< Pipeline or low-precedence `|` operator.
  // Logical
  logical_or,  ///< Logical disjunction.
  logical_and, ///< Logical conjunction.
  // Comparison
  eq_eq,   ///< Equality comparison.
  bang_eq, ///< Inequality comparison.
  lt,      ///< Less-than comparison.
  lt_eq,   ///< Less-than-or-equal comparison.
  gt,      ///< Greater-than comparison.
  gt_eq,   ///< Greater-than-or-equal comparison.
  in,      ///< Membership comparison.
  not_in,  ///< Negated membership comparison.
  // Arithmetic
  add, ///< Addition.
  sub, ///< Subtraction.
  mul, ///< Multiplication.
  div, ///< Division.
  mod, ///< Remainder.
  // Wrapping
  add_wrap, ///< Wrapping addition.
  sub_wrap, ///< Wrapping subtraction.
  mul_wrap, ///< Wrapping multiplication.
  // Saturating
  add_sat, ///< Saturating addition.
  sub_sat, ///< Saturating subtraction.
  mul_sat, ///< Saturating multiplication.
  // Shifts
  shl, ///< Left shift.
  shr, ///< Right shift.
  // Bitwise
  bit_and, ///< Bitwise conjunction.
  bit_or,  ///< Bitwise disjunction.
  bit_xor, ///< Bitwise exclusive-or.
  // Range (used in patterns)
  range,           ///< Half-open range operator.
  range_inclusive, ///< Inclusive range operator.
};

/// @brief Returns the canonical surface spelling for a binary operator.
///
/// This is primarily for diagnostics and debugging; semantic code should switch
/// on the enum directly.
///
/// @param op Binary operator to describe.
[[nodiscard]] inline auto binary_op_name(binary_op op) noexcept
    -> std::string_view {
  switch (op) {
  case binary_op::pipe:
    return "|";
  case binary_op::logical_or:
    return "or";
  case binary_op::logical_and:
    return "and";
  case binary_op::eq_eq:
    return "==";
  case binary_op::bang_eq:
    return "!=";
  case binary_op::lt:
    return "<";
  case binary_op::lt_eq:
    return "<=";
  case binary_op::gt:
    return ">";
  case binary_op::gt_eq:
    return ">=";
  case binary_op::in:
    return "in";
  case binary_op::not_in:
    return "not in";
  case binary_op::add:
    return "+";
  case binary_op::sub:
    return "-";
  case binary_op::mul:
    return "*";
  case binary_op::div:
    return "/";
  case binary_op::mod:
    return "%";
  case binary_op::add_wrap:
    return "+%";
  case binary_op::sub_wrap:
    return "-%";
  case binary_op::mul_wrap:
    return "*%";
  case binary_op::add_sat:
    return "+|";
  case binary_op::sub_sat:
    return "-|";
  case binary_op::mul_sat:
    return "*|";
  case binary_op::shl:
    return "<<";
  case binary_op::shr:
    return ">>";
  case binary_op::bit_and:
    return "&";
  case binary_op::bit_or:
    return "|";
  case binary_op::bit_xor:
    return "^";
  case binary_op::range:
    return "..";
  case binary_op::range_inclusive:
    return "..=";
  }
  return "<?>";
}

/// @brief Normalized unary operators.
enum class unary_op : uint8_t {
  neg,         ///< Arithmetic negation.
  bit_not,     ///< Bitwise inversion.
  deref,       ///< Indirection / dereference.
  addr_of,     ///< Address-of or borrow.
  addr_of_mut, ///< Mutable address-of or borrow.
  logical_not, ///< Logical negation.
};

/// @brief Returns the canonical surface spelling for a unary operator.
///
/// @param op Unary operator to describe.
[[nodiscard]] inline auto unary_op_name(unary_op op) noexcept
    -> std::string_view {
  switch (op) {
  case unary_op::neg:
    return "-";
  case unary_op::bit_not:
    return "~";
  case unary_op::deref:
    return "*";
  case unary_op::addr_of:
    return "&";
  case unary_op::addr_of_mut:
    return "&mut";
  case unary_op::logical_not:
    return "not";
  }
  return "<?>";
}

/// How one entry of an explicit capture list reaches its variable.
enum class capture_mode : uint8_t {
  by_value,   ///< `name` — a copy of the enclosing local.
  by_ref,     ///< `&name` — reads go through the enclosing local's storage.
  by_mut_ref, ///< `&mut name` — reads *and* writes go through it.
  by_move,    ///< `name` inside a `move [...]` list — ownership transfers
              ///< into the closure; the enclosing binding is moved from,
              ///< same as any other move. Codegen-wise this is a value
              ///< capture like `by_value`; only the move-checker and the
              ///< enclosing binding's liveness distinguish the two.
};

/// Whether `mode` reaches its variable through the enclosing local's
/// storage (`&name`/`&mut name`) rather than moving or copying a value into
/// the closure's environment (`name`, or `name` forced to move by an
/// enclosing `move [...]` list). Codegen and the borrow checker only care
/// about this reference/value distinction; only the move-checker cares
/// whether a value capture is a copy or a move.
constexpr auto is_reference_capture(capture_mode mode) -> bool {
  return mode == capture_mode::by_ref || mode == capture_mode::by_mut_ref;
}

/// @brief Normalized assignment operators.
enum class assign_op : uint8_t {
  assign,          ///< Plain assignment `=`.
  add_assign,      ///< Compound add assignment `+=`.
  sub_assign,      ///< Compound subtract assignment `-=`.
  mul_assign,      ///< Compound multiply assignment `*=`.
  div_assign,      ///< Compound divide assignment `/=`.
  mod_assign,      ///< Compound remainder assignment `%=`.
  and_assign,      ///< Compound bitwise-and assignment `&=`.
  or_assign,       ///< Compound bitwise-or assignment `|=`.
  xor_assign,      ///< Compound bitwise-xor assignment `^=`.
  shl_assign,      ///< Compound left-shift assignment `<<=`.
  shr_assign,      ///< Compound right-shift assignment `>>=`.
  add_wrap_assign, ///< Compound wrapping add assignment `+%=`.
  sub_wrap_assign, ///< Compound wrapping subtract assignment `-%=`.
  mul_wrap_assign, ///< Compound wrapping multiply assignment `*%=`.
  add_sat_assign,  ///< Compound saturating add assignment `+|=`.
  sub_sat_assign,  ///< Compound saturating subtract assignment `-|=`.
  mul_sat_assign,  ///< Compound saturating multiply assignment `*|=`.
};

} // namespace cinder::ast
