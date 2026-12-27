#include "src/core/keys.h"

#include <unordered_set>

#include "src/core/children.h"

namespace cinder::core {
namespace {

class key_completer {
public:
  explicit key_completer(std::uint32_t &next) : next_(next) {}

  auto visit(node &at) -> void {
    if (at.kind == node_kind::block) {
      taken_.insert(at.key); // The scope's name, which stays.
      return children(at);
    }
    children(at);
    if (!named(at.kind) && at.key == node_key::none) {
      return;
    }
    // A coercion around a value was given the value's own key.
    const auto statement = is_statement(at.kind);
    if (at.key == node_key::none || (!statement && taken_.contains(at.key))) {
      at.key = static_cast<node_key>(next_++);
    }
    if (!statement) {
      taken_.insert(at.key);
    }
  }

private:
  std::uint32_t &next_;
  /// The keys of the expressions read so far.
  std::unordered_set<node_key> taken_{};

  [[nodiscard]] static auto is_statement(node_kind kind) -> bool {
    switch (kind) {
    case node_kind::let:
    case node_kind::assign:
    case node_kind::expr_stmt:
    case node_kind::while_loop:
    case node_kind::break_stmt:
    case node_kind::continue_stmt:
    case node_kind::return_stmt:
    case node_kind::yield_stmt:
    case node_kind::contract_check:
    case node_kind::borrow_end_check:
      return true;
    default:
      return false;
    }
  }

  /// Whether a missing key of this kind of node says nothing.
  [[nodiscard]] static auto named(node_kind kind) -> bool {
    switch (kind) {
    case node_kind::block:
    case node_kind::if_expr:
    case node_kind::match_expr:
    case node_kind::while_loop:
    case node_kind::literal:
    case node_kind::function_ref:
    case node_kind::value_param:
      return false;
    default:
      return true;
    }
  }

  auto children(node &at) -> void {
    for_each_child(at, [this](node &child) { visit(child); });
    // The checks kept for where a borrow ends are named as the rest is.
    if (at.kind == node_kind::borrow) {
      guards(static_cast<borrow &>(at).guards);
    } else if (at.kind == node_kind::match_expr) {
      for (auto &arm : static_cast<match_expr &>(at).arms) {
        for (auto &alternative : arm.alternatives) {
          for (auto &bound : alternative.bindings) {
            guards(bound.guards);
          }
        }
      }
    }
  }

  auto guards(ptr_vec<borrow_guard> &of) -> void {
    for (auto &guard : of) {
      for (auto *part : {&guard->holder, &guard->hold, &guard->check}) {
        if (*part != nullptr) {
          visit(**part);
        }
      }
    }
  }
};

} // namespace

auto complete_keys(function &body, std::uint32_t &next) -> void {
  if (body.body != nullptr) {
    key_completer(next).visit(*body.body);
  }
}

} // namespace cinder::core
