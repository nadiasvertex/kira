#pragma once

#include <cstddef>
#include <cstdlib>
#include <format>
#include <fstream>
#include <optional>

#include "src/testing/test_assert.h"

namespace cinder::testing {

/// The part of a test's cases one process runs. Bazel splits a target with a
/// `shard_count` over that many processes; a test that lists its cases in a
/// fixed order runs those whose position its shard owns. Every position has
/// exactly one owner, so together the shards run every case once.
struct shard {
  std::size_t index = 0;
  std::size_t total = 1;

  [[nodiscard]] constexpr auto owns(std::size_t position) const -> bool {
    return position % total == index;
  }
};

/// The shard Bazel asked this process for (`TEST_TOTAL_SHARDS`,
/// `TEST_SHARD_INDEX`), or the only one when it asked for none. Creates
/// `TEST_SHARD_STATUS_FILE`, which tells Bazel the test splits its cases:
/// without it every process would be taken to run them all.
[[nodiscard]] inline auto current_shard() -> shard {
  const auto number = [](const char *name) -> std::optional<std::size_t> {
    const char *value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
      return std::nullopt;
    }
    return static_cast<std::size_t>(std::strtoull(value, nullptr, 10));
  };
  const auto asked = shard{.index = number("TEST_SHARD_INDEX").value_or(0),
                           .total = number("TEST_TOTAL_SHARDS").value_or(1)};
  if (asked.index >= asked.total) {
    fail(std::format("invalid shard {} of {}", asked.index, asked.total));
  }
  if (const char *status = std::getenv("TEST_SHARD_STATUS_FILE");
      status != nullptr && *status != '\0') {
    std::ofstream{status};
  }
  return asked;
}

} // namespace cinder::testing
