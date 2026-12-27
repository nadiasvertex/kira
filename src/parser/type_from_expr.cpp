#include "type_from_expr.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ast_clone.h"
#include "ast_traversal.h"

namespace cinder::ast {

namespace {

/// The name `written` is, as the parts between its dots.
[[nodiscard]] auto dotted_name(const expr &written)
    -> std::optional<std::vector<std::string>> {
  if (const auto *ident = as<const ident_expr>(&written)) {
    return std::vector{ident->name};
  }
  if (const auto *path = as<const module_path_expr>(&written)) {
    return path->segments;
  }
  // Before a bracket the last part of a path is a field.
  const auto *field = as<const field_expr>(&written);
  if (field == nullptr || field->object == nullptr) {
    return std::nullopt;
  }
  auto path = dotted_name(*field->object);
  if (path.has_value()) {
    path->push_back(field->field_name);
  }
  return path;
}

[[nodiscard]] auto quoted_kind(const std::string &name)
    -> std::optional<quote_fragment_kind> {
  return name == "expr"        ? std::optional{quote_fragment_kind::expr}
         : name == "stmt"      ? std::optional{quote_fragment_kind::stmt}
         : name == "def_expr"  ? std::optional{quote_fragment_kind::def_expr}
         : name == "type_expr" ? std::optional{quote_fragment_kind::type_expr}
                               : std::nullopt;
}

[[nodiscard]] auto named(std::vector<std::string> path) -> ptr<named_type> {
  auto type = make<named_type>();
  type->path = std::move(path);
  return type;
}

/// An argument of a named type, which can also be a value.
[[nodiscard]] auto type_arg_from(const call_arg &written)
    -> std::optional<type_arg> {
  if (written.value == nullptr) {
    return std::nullopt;
  }
  auto arg = type_arg{};
  arg.span = written.span;
  arg.name = written.name;
  arg.value = type_from_expr(*written.value);
  if (arg.value == nullptr) {
    auto value = clone_expr(*written.value);
    if (!value.has_value()) {
      return std::nullopt;
    }
    arg.value = std::move(*value);
  }
  return arg;
}

[[nodiscard]] auto applied_type(const index_expr &applied) -> ptr<type_expr> {
  auto head =
      applied.object != nullptr ? dotted_name(*applied.object) : std::nullopt;
  if (!head.has_value() || applied.args.empty()) {
    return nullptr;
  }
  auto type = named(std::move(*head));
  for (const auto &written : applied.args) {
    auto arg = type_arg_from(written);
    if (!arg.has_value()) {
      return nullptr;
    }
    type->type_args.push_back(std::move(*arg));
  }
  return type;
}

[[nodiscard]] auto tuple_from(const tuple_expr &written) -> ptr<type_expr> {
  auto type = make<tuple_type>();
  for (const auto &element : written.elements) {
    auto part = element != nullptr ? type_from_expr(*element) : nullptr;
    if (part == nullptr) {
      return nullptr;
    }
    type->elements.push_back(std::move(part));
  }
  return type;
}

/// `&T`, `&mut T` and `*T`. An expression cannot spell `*mut T`.
[[nodiscard]] auto pointer_from(const unary_expr &written) -> ptr<type_expr> {
  auto inner =
      written.operand != nullptr ? type_from_expr(*written.operand) : nullptr;
  if (inner == nullptr) {
    return nullptr;
  }
  if (written.op == unary_op::addr_of || written.op == unary_op::addr_of_mut) {
    auto type = make<ref_type>();
    type->is_mut = written.op == unary_op::addr_of_mut;
    type->inner = std::move(inner);
    return type;
  }
  if (written.op == unary_op::deref) {
    auto type = make<ptr_type>();
    type->inner = std::move(inner);
    return type;
  }
  return nullptr;
}

[[nodiscard]] auto type_without_span(const expr &written) -> ptr<type_expr> {
  if (auto path = dotted_name(written)) {
    const auto quoted =
        path->size() == 1 ? quoted_kind(path->front()) : std::nullopt;
    if (quoted.has_value()) {
      return make<quote_type>(*quoted);
    }
    return path->empty() ? nullptr : named(std::move(*path));
  }
  switch (written.kind) {
  case node_kind::index_expr:
    return applied_type(cast<const index_expr>(written));
  case node_kind::tuple_expr:
    return tuple_from(cast<const tuple_expr>(written));
  case node_kind::unary_expr:
    return pointer_from(cast<const unary_expr>(written));
  case node_kind::group_expr: {
    const auto &group = cast<const group_expr>(written);
    return group.inner != nullptr ? type_from_expr(*group.inner) : nullptr;
  }
  case node_kind::literal_expr:
    // `()` is the value; the type is written `unit`.
    return cast<const literal_expr>(written).value == "unit" ? named({"unit"})
                                                             : nullptr;
  case node_kind::array_expr: {
    // `[T]`, a slice.
    const auto &array = cast<const array_expr>(written);
    if (array.elements.size() != 1 || array.elements.front() == nullptr) {
      return nullptr;
    }
    auto type = make<slice_type>();
    type->element = type_from_expr(*array.elements.front());
    return type->element != nullptr ? std::move(type) : nullptr;
  }
  case node_kind::type_form_expr: {
    const auto &form = cast<const type_form_expr>(written);
    if (form.type == nullptr) {
      return nullptr;
    }
    auto type = clone_type(*form.type);
    return type.has_value() ? std::move(*type) : nullptr;
  }
  default:
    return nullptr;
  }
}

} // namespace

auto type_from_expr(const expr &written) -> ptr<type_expr> {
  if (written.has_error) {
    return nullptr;
  }
  auto type = type_without_span(written);
  if (type != nullptr) {
    type->span = written.span;
  }
  return type;
}

} // namespace cinder::ast
