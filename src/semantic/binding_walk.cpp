#include "binding_walk.h"

#include <algorithm>

#include "src/parser/ast_traversal.h"

namespace cinder::semantic {
namespace {

auto collect(const ast::node &node, std::vector<pattern_binding> &out) -> void {
  if (!ast::is_pattern_kind(node.kind)) {
    return;
  }
  switch (node.kind) {
  case ast::node_kind::binding_pattern: {
    const auto &binding = ast::cast<const ast::binding_pattern>(node);
    if (!binding.name.empty()) {
      out.push_back(
          pattern_binding{.name = binding.name,
                          .node = &ast::cast<const ast::pattern>(node),
                          .span = binding.span});
    }
    return;
  }

  case ast::node_kind::struct_pattern: {
    const auto &struct_pattern = ast::cast<const ast::struct_pattern>(node);
    for (const auto &field : struct_pattern.fields) {
      if (field.is_rest) {
        continue;
      }
      if (field.pattern != nullptr) {
        collect(*field.pattern, out);
        continue;
      }
      if (!field.name.empty()) {
        out.push_back(pattern_binding{
            .name = field.name, .field = &field, .span = field.span});
      }
    }
    return;
  }

  case ast::node_kind::group_pattern: {
    const auto &group = ast::cast<const ast::group_pattern>(node);
    if (group.inner != nullptr) {
      collect(*group.inner, out);
    }
    if (group.alias.has_value()) {
      out.push_back(pattern_binding{
          .name = *group.alias, .alias_of = &group, .span = group.span});
    }
    return;
  }

  default:
    // Tuple, constructor, array, option, result, ref and or patterns bind
    // exactly what their sub-patterns bind.
    ast::for_each_child(
        node, [&out](const ast::node &child) { collect(child, out); });
    return;
  }
}

/// The names `node` binds, each once, adding to `repeated` those that two
/// parts matched together both bind.
auto distinct(
    const ast::node &node,
    std::vector<std::pair<pattern_binding, pattern_binding>> &repeated)
    -> std::vector<pattern_binding> {
  auto out = std::vector<pattern_binding>{};
  if (!ast::is_pattern_kind(node.kind)) {
    return out;
  }
  const auto one_of_several = node.kind == ast::node_kind::or_pattern;
  const auto add = [&](const pattern_binding &binding) {
    const auto found =
        std::ranges::find(out, binding.name, &pattern_binding::name);
    if (found == out.end()) {
      out.push_back(binding);
    } else if (!one_of_several) {
      repeated.emplace_back(*found, binding);
    }
  };
  if (node.kind == ast::node_kind::binding_pattern) {
    collect(node, out);
    return out;
  }
  if (node.kind == ast::node_kind::struct_pattern) {
    for (const auto &field :
         ast::cast<const ast::struct_pattern>(node).fields) {
      if (field.is_rest) {
        continue;
      }
      if (field.pattern != nullptr) {
        std::ranges::for_each(distinct(*field.pattern, repeated), add);
      } else if (!field.name.empty()) {
        add(pattern_binding{
            .name = field.name, .field = &field, .span = field.span});
      }
    }
    return out;
  }
  ast::for_each_child(node, [&](const ast::node &child) {
    std::ranges::for_each(distinct(child, repeated), add);
  });
  if (const auto *group = ast::as<const ast::group_pattern>(&node);
      group != nullptr && group->alias.has_value()) {
    add(pattern_binding{
        .name = *group->alias, .alias_of = group, .span = group->span});
  }
  return out;
}

auto disjoint(const ast::node *node) -> bool {
  if (node == nullptr) {
    return true;
  }
  switch (node->kind) {
  case ast::node_kind::tuple_pattern: {
    const auto &tuple = ast::cast<const ast::tuple_pattern>(*node);
    return std::ranges::all_of(tuple.elements,
                               [](const auto &e) { return disjoint(e.get()); });
  }
  case ast::node_kind::constructor_pattern: {
    const auto &ctor = ast::cast<const ast::constructor_pattern>(*node);
    return std::ranges::all_of(ctor.args,
                               [](const auto &e) { return disjoint(e.get()); });
  }
  case ast::node_kind::struct_pattern: {
    const auto &fields = ast::cast<const ast::struct_pattern>(*node).fields;
    return std::ranges::all_of(fields, [](const auto &f) {
      return f.is_rest || disjoint(f.pattern.get());
    });
  }
  case ast::node_kind::group_pattern: {
    const auto &group = ast::cast<const ast::group_pattern>(*node);
    return !group.alias.has_value() && disjoint(group.inner.get());
  }
  case ast::node_kind::ref_pattern:
    return disjoint(ast::cast<const ast::ref_pattern>(*node).inner.get());
  case ast::node_kind::array_pattern: {
    const auto &array = ast::cast<const ast::array_pattern>(*node);
    return std::ranges::all_of(array.elements,
                               [](const auto &e) { return disjoint(e.get()); });
  }
  case ast::node_kind::or_pattern: {
    // A `|` that binds nothing skips the part it tests, as `_` does.
    auto bound = std::vector<pattern_binding>{};
    collect(*node, bound);
    return bound.empty();
  }
  default:
    return true;
  }
}

} // namespace

auto pattern_bindings_are_disjoint(const ast::pattern &pattern) -> bool {
  return disjoint(&pattern);
}

auto repeated_bindings(std::span<const ast::pattern *const> patterns)
    -> std::vector<std::pair<pattern_binding, pattern_binding>> {
  auto repeated = std::vector<std::pair<pattern_binding, pattern_binding>>{};
  auto seen = std::vector<pattern_binding>{};
  for (const auto *pattern : patterns) {
    if (pattern == nullptr) {
      continue;
    }
    for (const auto &binding : distinct(*pattern, repeated)) {
      const auto found =
          std::ranges::find(seen, binding.name, &pattern_binding::name);
      if (found == seen.end()) {
        seen.push_back(binding);
      } else {
        repeated.emplace_back(*found, binding);
      }
    }
  }
  return repeated;
}

auto collect_pattern_bindings(const ast::pattern &pattern)
    -> std::vector<pattern_binding> {
  auto out = std::vector<pattern_binding>{};
  collect(pattern, out);
  return out;
}

} // namespace cinder::semantic
