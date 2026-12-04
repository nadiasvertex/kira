// Checks that the core libraries do not depend on the checker.
//
// The checker builds the core, so `//src/semantic:semantic` depends on
// `//src/core:core`. The core and the libraries that only read it depend on
// the checker's base (`//src/semantic:base`) instead. Each argument is the
// output of a `genquery` listing one target's transitive dependencies, one
// label per line.

#include <fstream>
#include <set>
#include <string>
#include <string_view>

#include "src/testing/test_assert.h"

namespace {

using cinder::testing::expect;
using cinder::testing::fail;

auto read_labels(std::string_view path) -> std::set<std::string> {
  auto in = std::ifstream{std::string(path)};
  if (!in) {
    fail("cannot open " + std::string(path));
  }
  auto labels = std::set<std::string>{};
  for (auto line = std::string{}; std::getline(in, line);) {
    if (!line.empty()) {
      labels.insert(line);
    }
  }
  return labels;
}

/// The checker targets no core library may reach.
constexpr std::string_view k_forbidden[] = {
    "//src/semantic:semantic",
    "//src/semantic:checker_results",
};

auto check_one(std::string_view path) -> void {
  const auto labels = read_labels(path);
  expect(labels.contains("//src/semantic:base"),
         std::string(path) +
             ": the query does not list //src/semantic:base, so it is not "
             "the dependency list of a core library");
  for (const auto forbidden : k_forbidden) {
    expect(!labels.contains(std::string(forbidden)),
           std::string(path) + " depends on " + std::string(forbidden) +
               "; the core libraries may depend on //src/semantic:base only");
  }
}

} // namespace

auto main(int argc, char **argv) -> int {
  expect(argc > 1, "expected the genquery outputs as arguments");
  for (auto i = 1; i < argc; ++i) {
    check_one(argv[i]);
  }
  return 0;
}
