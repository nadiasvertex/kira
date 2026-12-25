#pragma once

#include <cstdint>

namespace cinder::ast {
struct func_decl;
} // namespace cinder::ast

namespace cinder::semantic {

/// How a method takes its receiver. The mode fixes the type of the first
/// parameter, with `S` the type the method is on:
///
///   shared     `&S`      exclusive  `&mut S`
///   by_value   `S`, and `S` is a scalar
///   consuming  `S`, and the callee owns it
enum class receiver_mode : std::uint8_t {
  none,      ///< Not a method: no `self`.
  shared,    ///< `self`, or `self: &S`: lent.
  exclusive, ///< `mut self`, or `self: &mut S`: lent mutably.
  by_value,  ///< `self` or `mut self` of a scalar, which is passed as it is.
  consuming, ///< `self: S`: an ordinary parameter taken by value.
};

/// The receiver mode `decl` states (ch. 14). It is a property of how `self`
/// is written and of nothing else: not of the trait, the method's name or the
/// type the method is on. Every stage that needs to know how a method takes
/// its receiver asks this, or reads the answer the core records with each
/// function and callee. Never `by_value`: a lent `self` becomes that where the
/// type is a scalar, which only the type can tell.
[[nodiscard]] auto declared_receiver(const ast::func_decl &decl)
    -> receiver_mode;

} // namespace cinder::semantic
