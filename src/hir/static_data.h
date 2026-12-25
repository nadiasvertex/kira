#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "src/hir/abi.h"
#include "src/hir/nodes.h"
#include "src/hir/storage.h"

namespace cinder::hir {

/// The pieces that make up the value of `global`, or `nullopt` when code has
/// to build it: a collection, whose elements live in a heap block, or a `str`
/// in a packed struct, whose address no linker can fill in at an unaligned
/// offset. The value is made of literals, arrays, tuples, structs and variants
/// alone otherwise, and its layout says where each literal goes.
[[nodiscard]] auto static_pieces(const hir_static_global &global,
                                 storage_env &env)
    -> std::optional<std::vector<static_piece>>;

/// Whether every element is the same literal (same kind, spelling, and
/// type), so building the first and copying it builds them all.
[[nodiscard]] auto all_same_literal(const ptr_vec<hir_expr> &elements) -> bool;

/// A constant static as its bytes, with the addresses it holds left zero:
/// each is the address of a `text`, which the backend fills in.
struct static_image {
  struct address {
    size_t offset = 0;
    std::string text;
  };
  std::vector<std::byte> bytes;
  std::vector<address> addresses;
};

/// Builds the image of `pieces`, a static of `size` bytes. `encode(piece, at)`
/// writes a scalar piece's `piece.size` bytes at `at` and returns
/// `std::expected<void, Error>`: each backend decodes literals itself, as it
/// does in code, so that a mistake in one shows as a difference between them.
template <typename Error, typename Encode>
[[nodiscard]] auto build_static_image(std::span<const static_piece> pieces,
                                      size_t size, const Encode &encode)
    -> std::expected<static_image, Error> {
  auto image = static_image{.bytes = std::vector<std::byte>(size),
                            .addresses = {}};
  for (const auto &piece : pieces) {
    const auto at = std::span<std::byte>(image.bytes).subspan(piece.offset);
    switch (piece.what) {
    case static_piece::kind::scalar:
      if (auto ok = encode(piece, at.first(piece.size)); !ok.has_value()) {
        return std::unexpected(std::move(ok.error()));
      }
      break;
    case static_piece::kind::text: {
      const auto length = static_cast<uint64_t>(piece.text.size());
      std::memcpy(at.data() + runtime::k_descriptor_len_offset, &length,
                  sizeof(length));
      image.addresses.push_back(
          {.offset = piece.offset + runtime::k_descriptor_data_offset,
           .text = piece.text});
      break;
    }
    case static_piece::kind::repeat: {
      auto inside = std::vector<static_image::address>{};
      for (const auto &address : image.addresses) {
        if (address.offset >= piece.offset &&
            address.offset < piece.offset + piece.size) {
          inside.push_back(address);
        }
      }
      for (size_t i = 1; i < piece.count; ++i) {
        std::ranges::copy(at.first(piece.size),
                          at.subspan(i * piece.size).begin());
        for (const auto &address : inside) {
          image.addresses.push_back({.offset = address.offset + i * piece.size,
                                     .text = address.text});
        }
      }
      break;
    }
    }
  }
  return image;
}

} // namespace cinder::hir
