#include "src/hir/static_data.h"

#include <algorithm>
#include <string>

#include "src/parser/text_escape.h"

namespace cinder::hir {

namespace {

using runtime::value_layout_kind;
using semantic::type_id;

template <typename T> [[nodiscard]] auto as(const hir_node &node) -> const T & {
  return static_cast<const T &>(node);
}

class piece_collector {
public:
  explicit piece_collector(storage_env &env) : env_(env) {}

  /// Adds the pieces of `value`, a `type` that starts `offset` bytes into the
  /// static. False when some part of it is not constant.
  [[nodiscard]] auto add(const hir_expr &value, type_id type, size_t offset)
      -> bool {
    const auto found = env_.layouts.layout(type);
    if (!found.has_value()) {
      return false;
    }
    const auto &layout = **found;
    switch (value.kind) {
    case hir_node_kind::hir_literal:
      return add_literal(as<hir_literal>(value), layout, type, offset);
    case hir_node_kind::hir_array_init:
      return add_array(as<hir_array_init>(value), layout, offset);
    case hir_node_kind::hir_tuple: {
      const auto &tuple = as<hir_tuple>(value);
      if (layout.members.size() != tuple.elements.size()) {
        return false;
      }
      for (size_t i = 0; i < tuple.elements.size(); ++i) {
        const auto &member = layout.members[i];
        if (!add(*tuple.elements[i], member.type, offset + member.offset)) {
          return false;
        }
      }
      return true;
    }
    case hir_node_kind::hir_struct_init: {
      const auto &init = as<hir_struct_init>(value);
      if (layout.members.size() != init.fields.size()) {
        return false;
      }
      return std::ranges::all_of(init.fields, [&](const auto &field) -> bool {
        const auto *member = layout.find_field(field.name);
        return member != nullptr &&
               add(*field.value, member->type, offset + member->offset);
      });
    }
    case hir_node_kind::hir_variant_init: {
      const auto &init = as<hir_variant_init>(value);
      const auto *variant = layout.find_variant(init.variant_name);
      if (variant == nullptr || variant->payload.size() != init.args.size()) {
        return false;
      }
      for (size_t i = 0; i < init.args.size(); ++i) {
        const auto &part = variant->payload[i];
        if (!add(*init.args[i], part.type, offset + part.offset)) {
          return false;
        }
      }
      pieces_.push_back(
          static_piece{.what = static_piece::kind::scalar,
                       .offset = offset + layout.tag_offset,
                       .size = runtime::k_sum_tag_size,
                       .type = env_.facts.types().builtin("uint64"),
                       .literal = token_kind::int_lit,
                       .text = std::to_string(variant->tag)});
      return true;
    }
    default:
      return false;
    }
  }

  [[nodiscard]] auto take() -> std::vector<static_piece> {
    return std::move(pieces_);
  }

private:
  [[nodiscard]] auto add_literal(const hir_literal &literal,
                                 const runtime::value_layout &layout,
                                 type_id type, size_t offset) -> bool {
    if (literal.question.has_value()) {
      return false;
    }
    if (layout.is_zero_sized()) {
      return true;
    }
    auto piece = static_piece{.what = static_piece::kind::scalar,
                              .offset = offset,
                              .size = layout.size,
                              .type = type,
                              .literal = literal.lit_kind,
                              .text = literal.value};
    const auto &types = env_.facts.types();
    if (layout.kind == value_layout_kind::descriptor &&
        literal.lit_kind == token_kind::string_lit &&
        types.entry(types.strip_refinement(type)).name == "str") {
      auto text = decode_string_literal(literal.value);
      if (!text.has_value() || offset % runtime::k_word_size != 0) {
        return false;
      }
      piece.what = static_piece::kind::text;
      piece.text = std::move(*text);
    } else if (layout.kind != value_layout_kind::scalar) {
      return false;
    }
    pieces_.push_back(std::move(piece));
    return true;
  }

  [[nodiscard]] auto add_array(const hir_array_init &init,
                               const runtime::value_layout &layout,
                               size_t offset) -> bool {
    if (init.fill_value != nullptr || layout.kind != value_layout_kind::array ||
        layout.count != init.elements.size()) {
      return false;
    }
    if (init.elements.size() > 1 && all_same_literal(init.elements)) {
      if (!add(*init.elements.front(), layout.element, offset)) {
        return false;
      }
      if (!layout.is_zero_sized()) {
        pieces_.push_back(static_piece{.what = static_piece::kind::repeat,
                                       .offset = offset,
                                       .size = layout.stride,
                                       .type = layout.element,
                                       .count = init.elements.size()});
      }
      return true;
    }
    for (size_t i = 0; i < init.elements.size(); ++i) {
      if (!add(*init.elements[i], layout.element, offset + i * layout.stride)) {
        return false;
      }
    }
    return true;
  }

  storage_env &env_;
  std::vector<static_piece> pieces_;
};

} // namespace

auto static_pieces(const hir_static_global &global, storage_env &env)
    -> std::optional<std::vector<static_piece>> {
  auto collector = piece_collector(env);
  if (!collector.add(*global.value, global.type, 0)) {
    return std::nullopt;
  }
  auto pieces = collector.take();
  // An offset is aligned only as far as the static itself is.
  const auto align = env.layouts.align_of(global.type);
  if (std::ranges::contains(pieces, static_piece::kind::text,
                            &static_piece::what) &&
      (!align.has_value() || *align < runtime::k_word_size)) {
    return std::nullopt;
  }
  return pieces;
}

auto all_same_literal(const ptr_vec<hir_expr> &elements) -> bool {
  const auto *first = elements.front().get();
  if (first->kind != hir_node_kind::hir_literal ||
      as<hir_literal>(*first).question.has_value()) {
    return false;
  }
  const auto &want = as<hir_literal>(*first);
  return std::ranges::all_of(elements, [&](const auto &element) {
    if (element->kind != hir_node_kind::hir_literal) {
      return false;
    }
    const auto &have = as<hir_literal>(*element);
    return !have.question.has_value() && have.lit_kind == want.lit_kind &&
           have.value == want.value && have.type == want.type;
  });
}

} // namespace cinder::hir
