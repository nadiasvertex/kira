#include "src/core/keys.h"

#include <unordered_set>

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

  template <typename T> auto one(ptr<T> &at) -> void {
    if (at != nullptr) {
      visit(*at);
    }
  }

  template <typename T> auto all(ptr_vec<T> &of) -> void {
    for (auto &at : of) {
      one(at);
    }
  }

  auto in_place(place &at) -> void {
    one(at.root.value);
    for (auto &step : at.path) {
      one(step.subscript);
    }
  }

  auto children(node &at) -> void {
    using k = node_kind;
    switch (at.kind) {
    case k::literal:
    case k::function_ref:
    case k::value_param:
      return;
    case k::use:
      return in_place(static_cast<use &>(at).from);
    case k::borrow:
      return in_place(static_cast<borrow &>(at).of);
    case k::call:
      one(static_cast<call &>(at).target.value);
      return all(static_cast<call &>(at).args);
    case k::primitive:
      return all(static_cast<primitive &>(at).operands);
    case k::cast:
      return one(static_cast<cast &>(at).operand);
    case k::tuple_init:
    case k::array_init:
    case k::struct_init:
      all(static_cast<aggregate_init &>(at).elements);
      return one(static_cast<aggregate_init &>(at).count);
    case k::variant_init:
      return all(static_cast<variant_init &>(at).payload);
    case k::lambda: {
      auto &made = static_cast<lambda &>(at);
      for (auto &held : made.captures) {
        in_place(held.from);
      }
      return one(made.body);
    }
    case k::block:
      all(static_cast<block &>(at).statements);
      return one(static_cast<block &>(at).result);
    case k::if_expr:
      one(static_cast<if_expr &>(at).condition);
      one(static_cast<if_expr &>(at).then_branch);
      return one(static_cast<if_expr &>(at).else_branch);
    case k::match_expr: {
      auto &matched = static_cast<match_expr &>(at);
      in_place(matched.subject);
      for (auto &arm : matched.arms) {
        one(arm.guard);
        one(arm.body);
      }
      return;
    }
    case k::await_expr:
      return one(static_cast<await_expr &>(at).task);
    case k::host_call:
      return all(static_cast<host_call &>(at).args);
    case k::let:
      return one(static_cast<let &>(at).value);
    case k::assign:
      in_place(static_cast<assign &>(at).target);
      return one(static_cast<assign &>(at).value);
    case k::expr_stmt:
      return one(static_cast<expr_stmt &>(at).value);
    case k::while_loop:
      one(static_cast<while_loop &>(at).condition);
      one(static_cast<while_loop &>(at).body);
      return one(static_cast<while_loop &>(at).step);
    case k::break_stmt:
    case k::continue_stmt:
    case k::return_stmt:
    case k::yield_stmt:
      return one(static_cast<jump &>(at).value);
    case k::contract_check:
      return one(static_cast<contract_check &>(at).condition);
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
