#include "src/core/nodes.h"

#include <cstdint>
#include <memory>
#include <utility>

#include "src/core/keys.h"
#include "src/testing/test_assert.h"

namespace {

using cinder::testing::expect;
namespace core = cinder::core;

// A place's type is its root's type until a step is taken, then the type
// after the last step.
auto place_type_follows_the_path() -> void {
  auto p = core::place{};
  p.root.type = 7;
  expect(p.type() == 7, "a bare root has the root's type");

  auto field = core::projection{};
  field.kind = core::projection::step::field;
  field.type = 9;
  p.path.push_back(std::move(field));
  auto deref = core::projection{};
  deref.kind = core::projection::step::deref;
  deref.type = 11;
  p.path.push_back(std::move(deref));
  expect(p.type() == 11, "a place has the type after its last step");
}

// An or-pattern arm holds one test and one binding list per alternative.
auto arm_holds_one_binding_list_per_alternative() -> void {
  auto arm = core::match_arm{};
  for (auto index = std::size_t{0}; index < 2; ++index) {
    auto alternative = core::pattern_alternative{};
    alternative.test.kind = core::pattern_test::form::variant;
    alternative.test.variant_index = index;
    auto binding = core::pattern_binding{};
    binding.name = "n";
    alternative.bindings.push_back(std::move(binding));
    arm.alternatives.push_back(std::move(alternative));
  }
  expect(arm.alternatives.size() == 2, "two alternatives");
  expect(arm.alternatives[1].test.variant_index == 1,
         "each alternative keeps its own test");
  expect(arm.alternatives[1].bindings.front().name == "n",
         "each alternative binds the name");
}

// A value and the borrow written around it are given one key by the emitter.
// Each is a node the ownership graph names, so each ends with a key of its own;
// the inner one keeps the key, and a missing key is filled.
auto complete_keys_leaves_no_two_expressions_one_key() -> void {
  const auto span = cinder::source_span::dummy();
  const auto shared_key = static_cast<core::node_key>(3);
  auto made = std::make_unique<core::call>(span, 7);
  made->key = shared_key;
  const auto *inner = made.get();
  auto lent = std::make_unique<core::borrow>(span, 7);
  lent->key = shared_key;
  lent->of.root.kind = core::place_root::origin::temporary;
  lent->of.root.value = std::move(made);
  const auto *outer = lent.get();
  auto statement = std::make_unique<core::expr_stmt>(span);
  const auto *stmt = statement.get();
  statement->value = std::move(lent);
  auto body = core::function{};
  body.body = std::make_unique<core::block>(span, 7);
  body.body->statements.push_back(std::move(statement));
  auto next = std::uint32_t{4};
  core::complete_keys(body, next);
  expect(inner->key == shared_key, "the value keeps its key");
  expect(outer->key != shared_key && outer->key != core::node_key::none,
         "the borrow of the value gets a key of its own");
  expect(stmt->key != core::node_key::none && stmt->key != outer->key,
         "a statement with no key gets one");
  expect(next == 6, "the keys given are not given again");
}

} // namespace

auto main() -> int {
  place_type_follows_the_path();
  arm_holds_one_binding_list_per_alternative();
  complete_keys_leaves_no_two_expressions_one_key();
  return 0;
}
