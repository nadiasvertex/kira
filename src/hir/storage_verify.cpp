#include "src/hir/storage_verify.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cinder::hir {

namespace {

using semantic::type_id;

/// Which parts of one slot hold a value. A node is either a whole value or a
/// set of initialized children; an absent child is uninitialized.
struct init_node {
  bool whole = false;
  std::map<std::string, init_node> children;
  /// A sum that needs a drop only: the variants it can still hold, where an
  /// `if` on a variant test has narrowed them. Unset means any variant. A write
  /// builds a fresh node, so it starts over.
  std::optional<std::set<std::string>> variants;
  /// The value is readable and has nothing left to drop: it was one of two
  /// variants of a nested sum, on two paths that met, and neither held a part
  /// that needs a drop.
  bool owes_nothing = false;

  [[nodiscard]] auto empty() const -> bool {
    return !whole && children.empty();
  }

  [[nodiscard]] auto operator==(const init_node &) const -> bool = default;
};

[[nodiscard]] auto member_key(size_t index) -> std::string {
  return "m" + std::to_string(index);
}
[[nodiscard]] auto element_key(size_t index) -> std::string {
  return "e" + std::to_string(index);
}
[[nodiscard]] auto payload_key(const std::string &variant, size_t index)
    -> std::string {
  return "p" + variant + ":" + std::to_string(index);
}

[[nodiscard]] auto step_key(const projection &step) -> std::string {
  switch (step.kind) {
  case projection_kind::member:
    return member_key(step.index);
  case projection_kind::element:
    return element_key(step.index);
  case projection_kind::payload:
    return payload_key(step.name, step.index);
  case projection_kind::deref:
    return "*";
  case projection_kind::length:
    return "len";
  case projection_kind::data:
    return "data";
  }
  return "?";
}

/// Whether two places can name the same bytes: same slot, and one path is a
/// prefix of the other.
[[nodiscard]] auto overlaps(const place &a, const place &b) -> bool {
  if (a.base != b.base) {
    return false;
  }
  const auto shared = std::min(a.steps.size(), b.steps.size());
  for (size_t i = 0; i < shared; ++i) {
    if (!(a.steps[i] == b.steps[i])) {
      return false;
    }
  }
  return true;
}

/// The place a place names, once resolved against layouts.
struct resolved_place {
  /// `types[i]` is the type of the value after `i` steps; `types[0]` is the
  /// slot's type.
  std::vector<type_id> types;
  /// How many leading steps the replay tracks: all of them, or those before
  /// the first `deref`. Bytes behind an address are borrowed and untracked.
  size_t tracked = 0;
  bool through_deref = false;
  /// Whether one of the dereferences is of a raw pointer. Raw memory has no
  /// owner the compiler tracks (chapter 38): a read gives the reader the
  /// value, and a write never drops what the slot held.
  bool through_raw = false;
  /// Whether the slot is a variable the closure captured. The closure owns an
  /// environment value, or borrows the variable it points at, and either way a
  /// call to the closure can happen again, so nothing moves out of it.
  bool captured = false;
};

class replay {
public:
  replay(const storage_function &function, storage_env &env,
         const storage_module *callees, const verify_options &options)
      : fn_(function), env_(env), callees_(callees), options_(options),
        state_(function.slots.size()), dropped_(function.slots.size()),
        dead_(function.slots.size(), false), known_(function.slots.size()),
        maybe_(function.slots.size()) {}

  [[nodiscard]] auto run() -> std::expected<void, verify_error> {
    if (auto ok = check_slots(); !ok.has_value()) {
      return ok;
    }
    for (op_index_ = 0; op_index_ < fn_.ops.size(); ++op_index_) {
      const auto &op = fn_.ops[op_index_];
      span_ = op.span;
      if (ruled_out_ && skips(op)) {
        continue;
      }
      if (!reachable_ && !continues_dead_path(op.kind)) {
        return fail(verify_error_kind::code_after_return,
                    "an operation follows a return or an exit");
      }
      if (op.kind == op_kind::call_into && op.tail_call &&
          !is_safe_tail_call(fn_, op_index_)) {
        return fail(verify_error_kind::bad_operation,
                    "a tail call that could reach the frame it replaces, or "
                    "that is not followed by the return of its result");
      }
      if (auto ok = apply(op); !ok.has_value()) {
        return ok;
      }
      if (reachable_) {
        if (auto ok = track_flags(op); !ok.has_value()) {
          return ok;
        }
      }
    }
    op_index_ = static_cast<size_t>(-1);
    if (!regions_.empty()) {
      return fail(verify_error_kind::bad_operation,
                  "a conditional, loop, or block is never closed");
    }
    if (reachable_) {
      return fail(verify_error_kind::missing_return,
                  "the function can end without returning");
    }
    return {};
  }

private:
  using result = std::expected<void, verify_error>;

  [[nodiscard]] auto types() const -> const semantic::type_table & {
    return env_.types();
  }

  [[nodiscard]] auto fail(verify_error_kind kind, std::string message) const
      -> std::unexpected<verify_error> {
    return std::unexpected(verify_error{.kind = kind,
                                        .function = fn_.name,
                                        .op_index = op_index_,
                                        .span = span_,
                                        .message = std::move(message)});
  }

  [[nodiscard]] auto name_of(type_id id) const -> std::string {
    return "`" + types().spelling(id) + "`";
  }

  [[nodiscard]] auto is_never(type_id id) const -> bool {
    const auto &entry = types().entry(types().strip_refinement(id));
    return entry.kind == semantic::type_kind::builtin_kind &&
           entry.name == "never";
  }

  [[nodiscard]] auto same_type(type_id a, type_id b) const -> bool {
    return types().strip_refinement(a) == types().strip_refinement(b);
  }

  /// `a` and `b` are the same type, or one is `str` and the other
  /// `slice[byte]`: one descriptor, which `s.as_bytes()` views as the other.
  [[nodiscard]] auto same_bytes(type_id a, type_id b) const -> bool {
    if (same_type(a, b)) {
      return true;
    }
    const auto is_str = [&](type_id t) { return is_builtin(t, "str"); };
    const auto is_byte_slice = [&](type_id t) {
      const auto &entry = types().entry(types().strip_refinement(t));
      return entry.kind == semantic::type_kind::builtin_generic_kind &&
             entry.name == "slice" && entry.args.size() == 1 &&
             is_builtin(entry.args.front(), "byte");
    };
    return (is_str(a) && is_byte_slice(b)) || (is_byte_slice(a) && is_str(b));
  }

  [[nodiscard]] auto checks_leaks() const -> bool {
    return options_.check_leaks && !fn_.keeps_temporaries;
  }

  /// Whether the module holds the static `name` as constant data.
  [[nodiscard]] auto is_constant_data(std::string_view name) const -> bool {
    return callees_ != nullptr &&
           std::ranges::any_of(
               callees_->globals, [&](const storage_global &global) {
                 return global.name == name && global.data.has_value();
               });
  }

  [[nodiscard]] auto is_builtin(type_id id, std::string_view name) const
      -> bool {
    const auto &entry = types().entry(types().strip_refinement(id));
    return entry.kind == semantic::type_kind::builtin_kind &&
           entry.name == name;
  }

  /// A descriptor's `length` is a `usize`; its `data` is a raw pointer to
  /// the element type (`byte` for a `str`).
  [[nodiscard]] auto check_descriptor_part(type_id descriptor,
                                           const projection &step) -> result {
    if (step.kind == projection_kind::length) {
      if (!is_builtin(step.type, "usize")) {
        return fail(verify_error_kind::type_mismatch,
                    "the length of " + name_of(descriptor) +
                        " is a `usize`, not " + name_of(step.type));
      }
      return {};
    }
    const auto &part = types().entry(types().strip_refinement(step.type));
    const auto &whole = types().entry(types().strip_refinement(descriptor));
    const auto matches =
        part.kind == semantic::type_kind::ptr_kind &&
        (whole.name == "str"
             ? is_builtin(part.result, "byte")
             : !whole.args.empty() && same_type(part.result, whole.args[0]));
    if (!matches) {
      return fail(verify_error_kind::type_mismatch,
                  "the data of " + name_of(descriptor) +
                      " is a pointer to its elements, not " +
                      name_of(step.type));
    }
    return {};
  }

  [[nodiscard]] auto layout_of(type_id id)
      -> std::expected<const runtime::value_layout *, verify_error> {
    const auto layout = env_.layouts.layout(id);
    if (!layout.has_value()) {
      return fail(verify_error_kind::layout_failed, layout.error().message);
    }
    return *layout;
  }

  // ------------------------------------------------------------------
  //  Slots and signature
  // ------------------------------------------------------------------

  [[nodiscard]] auto check_slots() -> result {
    op_index_ = static_cast<size_t>(-1);
    for (size_t i = 0; i < fn_.slots.size(); ++i) {
      const auto &slot = fn_.slots[i];
      if (slot.id != i) {
        return fail(verify_error_kind::bad_slot, "slot s" + std::to_string(i) +
                                                     " carries id s" +
                                                     std::to_string(slot.id));
      }
      if (slot.owner >= fn_.slots.size()) {
        return fail(verify_error_kind::bad_slot,
                    "slot s" + std::to_string(i) + " has no valid owner");
      }
      span_ = slot.span;
      if (auto layout = layout_of(slot.type); !layout.has_value()) {
        return std::unexpected(layout.error());
      }
      if (slot.cls == storage_class::closure_environment &&
          (!slot.initially_initialized || !fn_.signature.takes_environment)) {
        return fail(verify_error_kind::bad_slot,
                    "slot s" + std::to_string(i) +
                        " is a captured value of a function with no "
                        "environment, or one that starts empty");
      }
      if (slot.cls == storage_class::coroutine_frame && !fn_.coroutine_step) {
        return fail(verify_error_kind::bad_slot,
                    "slot s" + std::to_string(i) +
                        " lives in a state block, but the function is not a "
                        "generator step");
      }
      // A static is written once, by its module's static init, and read by
      // every other function. Constant data is written from the start.
      if (slot.cls == storage_class::global &&
          slot.initially_initialized == fn_.static_init &&
          !(slot.initially_initialized && is_constant_data(slot.name))) {
        return fail(verify_error_kind::bad_slot,
                    "static s" + std::to_string(i) +
                        (fn_.static_init ? " starts written in the function "
                                           "that builds it"
                                         : " starts unwritten outside the "
                                           "function that builds it"));
      }
      state_[i].whole = slot.initially_initialized;
    }
    if (fn_.param_slots.size() != fn_.signature.params.size()) {
      return fail(
          verify_error_kind::bad_slot,
          "the signature has " + std::to_string(fn_.signature.params.size()) +
              " parameters but " + std::to_string(fn_.param_slots.size()) +
              " parameter slots");
    }
    for (size_t i = 0; i < fn_.param_slots.size(); ++i) {
      const auto id = fn_.param_slots[i];
      if (id >= fn_.slots.size() ||
          fn_.slots[id].cls != storage_class::parameter ||
          !fn_.slots[id].initially_initialized ||
          !same_type(fn_.slots[id].type, fn_.signature.params[i].type)) {
        return fail(verify_error_kind::bad_slot,
                    "parameter " + std::to_string(i) +
                        " is not an initialized parameter slot of its type");
      }
    }
    const auto through_address = fn_.signature.returns_through_address();
    if (through_address) {
      if (fn_.result_slot >= fn_.slots.size() ||
          fn_.slots[fn_.result_slot].cls != storage_class::caller_result ||
          fn_.slots[fn_.result_slot].initially_initialized ||
          !same_type(fn_.slots[fn_.result_slot].type,
                     fn_.signature.result.type)) {
        return fail(verify_error_kind::bad_slot,
                    "the result needs an uninitialized caller_result slot of "
                    "its type");
      }
    } else if (fn_.result_slot != k_invalid_storage) {
      return fail(verify_error_kind::bad_slot,
                  "a result returned directly has no result slot");
    }
    for (const auto &slot : fn_.slots) {
      if (slot.cls == storage_class::caller_result &&
          slot.id != fn_.result_slot) {
        return fail(verify_error_kind::bad_slot,
                    "slot s" + std::to_string(slot.id) +
                        " is a second caller_result");
      }
    }
    return {};
  }

  // ------------------------------------------------------------------
  //  Places
  // ------------------------------------------------------------------

  [[nodiscard]] auto resolve(const place &where)
      -> std::expected<resolved_place, verify_error> {
    if (where.base >= fn_.slots.size()) {
      return fail(verify_error_kind::bad_place, "place names slot s" +
                                                    std::to_string(where.base) +
                                                    ", which does not exist");
    }
    if (dead_[where.base]) {
      return fail(verify_error_kind::use_after_dead,
                  "slot s" + std::to_string(where.base) +
                      " is used after its storage ended");
    }
    auto out = resolved_place{};
    out.tracked = where.steps.size();
    out.captured =
        fn_.slots[where.base].cls == storage_class::closure_environment;
    auto current = fn_.slots[where.base].type;
    out.types.push_back(current);
    for (size_t i = 0; i < where.steps.size(); ++i) {
      const auto &step = where.steps[i];
      if (step.kind == projection_kind::deref) {
        const auto referent = env_.pointee(current);
        if (!referent.has_value()) {
          return fail(verify_error_kind::bad_place,
                      "cannot dereference " + name_of(current));
        }
        if (!out.through_deref) {
          out.through_deref = true;
          out.tracked = i;
        }
        if (types().entry(types().strip_refinement(current)).kind ==
            semantic::type_kind::ptr_kind) {
          out.through_raw = true;
        }
        current = *referent;
        out.types.push_back(current);
        continue;
      }
      const auto layout = layout_of(current);
      if (!layout.has_value()) {
        return std::unexpected(layout.error());
      }
      const auto &found = **layout;
      switch (step.kind) {
      case projection_kind::member: {
        if (found.kind != runtime::value_layout_kind::structure &&
            found.kind != runtime::value_layout_kind::tuple) {
          return fail(verify_error_kind::bad_place,
                      name_of(current) + " has no members");
        }
        if (step.index >= found.members.size()) {
          return fail(verify_error_kind::bad_place,
                      "member " + std::to_string(step.index) + " is past the " +
                          std::to_string(found.members.size()) +
                          " members of " + name_of(current));
        }
        const auto &member = found.members[step.index];
        if (!step.name.empty() && step.name != member.name) {
          return fail(verify_error_kind::bad_place,
                      "member " + std::to_string(step.index) + " of " +
                          name_of(current) + " is `" + member.name +
                          "`, not `" + step.name + "`");
        }
        current = member.type;
        break;
      }
      case projection_kind::element:
        if (found.kind != runtime::value_layout_kind::array) {
          return fail(verify_error_kind::bad_place,
                      name_of(current) + " is not an array");
        }
        if (step.index >= found.count) {
          return fail(verify_error_kind::bad_place,
                      "element " + std::to_string(step.index) +
                          " is past the end of " + name_of(current));
        }
        current = found.element;
        break;
      case projection_kind::payload: {
        if (found.kind != runtime::value_layout_kind::sum) {
          return fail(verify_error_kind::bad_place,
                      name_of(current) + " is not a sum");
        }
        const auto *variant = found.find_variant(step.name);
        if (variant == nullptr) {
          return fail(verify_error_kind::bad_place,
                      name_of(current) + " has no variant `" + step.name + "`");
        }
        if (step.index >= variant->payload.size()) {
          return fail(verify_error_kind::bad_place,
                      "payload slot " + std::to_string(step.index) +
                          " is past the end of variant `" + step.name + "`");
        }
        current = variant->payload[step.index].type;
        break;
      }
      case projection_kind::length:
      case projection_kind::data: {
        if (found.kind != runtime::value_layout_kind::descriptor) {
          return fail(verify_error_kind::bad_place,
                      name_of(current) + " is not a `str` or `slice`");
        }
        if (auto ok = check_descriptor_part(current, step); !ok.has_value()) {
          return std::unexpected(ok.error());
        }
        current = step.type;
        break;
      }
      case projection_kind::deref:
        break;
      }
      out.types.push_back(current);
    }
    if (!same_type(current, where.type)) {
      return fail(verify_error_kind::type_mismatch,
                  "place is typed " + name_of(where.type) +
                      " but its projections arrive at " + name_of(current));
    }
    return out;
  }

  // ------------------------------------------------------------------
  //  Initialization state
  // ------------------------------------------------------------------

  [[nodiscard]] auto is_sum(type_id id) -> bool {
    const auto layout = env_.layouts.layout(id);
    return layout.has_value() &&
           (*layout)->kind == runtime::value_layout_kind::sum;
  }

  /// Whether `node`, holding a `type`, is a complete value.
  [[nodiscard]] auto covered(const init_node &node, type_id type) -> bool {
    if (node.whole) {
      return true;
    }
    const auto layout = env_.layouts.layout(type);
    if (!layout.has_value()) {
      return false;
    }
    const auto &found = **layout;
    switch (found.kind) {
    case runtime::value_layout_kind::structure:
    case runtime::value_layout_kind::tuple:
      if (found.members.empty()) {
        return false;
      }
      for (size_t i = 0; i < found.members.size(); ++i) {
        const auto child = node.children.find(member_key(i));
        if (child == node.children.end() ||
            !covered(child->second, found.members[i].type)) {
          return false;
        }
      }
      return true;
    case runtime::value_layout_kind::array:
      // Each element written is one child, so an array with fewer children
      // than elements is incomplete without looking at them; a literal of
      // many thousands of elements stays cheap to track while it is built.
      if (found.count == 0 || node.children.size() < found.count) {
        return false;
      }
      for (size_t i = 0; i < found.count; ++i) {
        const auto child = node.children.find(element_key(i));
        if (child == node.children.end() ||
            !covered(child->second, found.element)) {
          return false;
        }
      }
      return true;
    case runtime::value_layout_kind::descriptor:
      // Both words are scalars, so each part is whole once written.
      return node.children.contains("len") && node.children.contains("data");
    case runtime::value_layout_kind::sum: {
      // A pattern split it to test a payload, and every payload is there.
      if (!node.variants.has_value() || node.variants->size() != 1) {
        return false;
      }
      const auto &name = *node.variants->begin();
      const auto *variant = found.find_variant(name);
      if (variant == nullptr) {
        return false;
      }
      for (size_t i = 0; i < variant->payload.size(); ++i) {
        const auto child = node.children.find(payload_key(name, i));
        if (child == node.children.end() ||
            !covered(child->second, variant->payload[i].type)) {
          return false;
        }
      }
      return true;
    }
    default:
      return false;
    }
  }

  /// Whether a test narrowed the variants of `node` or of a part of it.
  [[nodiscard]] static auto narrowed(const init_node &node) -> bool {
    return node.variants.has_value() ||
           std::ranges::any_of(node.children, [](const auto &entry) {
             return narrowed(entry.second);
           });
  }

  /// The same state with every complete part folded into a whole value, so
  /// two ways of building one value compare equal.
  [[nodiscard]] auto normalize(init_node node, type_id type) -> init_node {
    if (node.whole) {
      // A write to a part of a value that is already complete leaves the part
      // recorded; the whole says all there is to say.
      node.children.clear();
      return node;
    }
    // A part whose variants a test narrowed stays a part, so the join still
    // knows what it can hold.
    if (covered(node, type) && !narrowed(node)) {
      auto out = init_node{};
      out.whole = true;
      return out;
    }
    const auto layout = env_.layouts.layout(type);
    if (!layout.has_value()) {
      return node;
    }
    const auto &found = **layout;
    const auto is_aggregate =
        found.kind == runtime::value_layout_kind::structure ||
        found.kind == runtime::value_layout_kind::tuple;
    if (is_aggregate) {
      for (size_t i = 0; i < found.members.size(); ++i) {
        const auto child = node.children.find(member_key(i));
        if (child != node.children.end()) {
          child->second = normalize(child->second, found.members[i].type);
        }
      }
    } else if (found.kind == runtime::value_layout_kind::array) {
      // Every child of an array is an element.
      for (auto &entry : node.children) {
        entry.second = normalize(entry.second, found.element);
      }
    }
    return node;
  }

  /// Whether any byte of the first `count` steps of `where` holds a value.
  [[nodiscard]] auto any_init(const place &where, size_t count) const -> bool {
    const auto *node = &state_[where.base];
    for (size_t i = 0; i < count; ++i) {
      if (node->whole) {
        return true;
      }
      const auto child = node->children.find(step_key(where.steps[i]));
      if (child == node->children.end()) {
        return false;
      }
      node = &child->second;
    }
    return !node->empty();
  }

  /// Whether the first `count` steps of `where` name a complete value.
  [[nodiscard]] auto fully_init(const place &where, const resolved_place &at,
                                size_t count) -> bool {
    const auto *node = &state_[where.base];
    for (size_t i = 0; i < count; ++i) {
      if (node->whole) {
        return true;
      }
      if (is_sum(at.types[i]) &&
          where.steps[i].kind != projection_kind::payload) {
        return false; // The variant is not published yet.
      }
      const auto child = node->children.find(step_key(where.steps[i]));
      if (child == node->children.end()) {
        return false;
      }
      node = &child->second;
    }
    return covered(*node, at.types[count]);
  }

  auto mark_init(const place &where, size_t count) -> void {
    auto *node = &state_[where.base];
    for (size_t i = 0; i < count; ++i) {
      node = &node->children[step_key(where.steps[i])];
    }
    node->whole = true;
    node->children.clear();
    node->variants.reset();
    node->owes_nothing = false;
  }

  /// Splits a whole value into its members so one can leave.
  /// A sum splits into the payload slots of the variant the step names, which
  /// is the variant the code that reaches the step has already tested.
  [[nodiscard]] auto explode(init_node &node, type_id type,
                             const projection &step) -> result {
    const auto layout = layout_of(type);
    if (!layout.has_value()) {
      return std::unexpected(layout.error());
    }
    const auto &found = **layout;
    if (found.kind == runtime::value_layout_kind::sum &&
        step.kind == projection_kind::payload) {
      // A sum that owes drops is split only where the variant is known, so the
      // payloads left behind are the ones that variant owns.
      if (env_.needs_drop(type) &&
          !(node.variants.has_value() && node.variants->size() == 1 &&
            node.variants->contains(step.name))) {
        return fail(verify_error_kind::partial_move,
                    "cannot take the payload of " + name_of(type) +
                        " before an `if` on a variant test shows which "
                        "variant it holds");
      }
      const auto *variant = found.find_variant(step.name);
      if (variant != nullptr) {
        for (size_t i = 0; i < variant->payload.size(); ++i) {
          auto &payload = node.children[payload_key(step.name, i)];
          payload.whole = true;
          payload.owes_nothing = node.owes_nothing;
        }
        node.whole = false;
        return {};
      }
    }
    if (found.kind == runtime::value_layout_kind::structure ||
        found.kind == runtime::value_layout_kind::tuple) {
      for (size_t i = 0; i < found.members.size(); ++i) {
        auto &member = node.children[member_key(i)];
        member.whole = true;
        member.owes_nothing = node.owes_nothing;
      }
      node.whole = false;
      return {};
    }
    if (found.kind == runtime::value_layout_kind::array &&
        step.kind == projection_kind::element) {
      for (size_t i = 0; i < found.count; ++i) {
        auto &element = node.children[element_key(i)];
        element.whole = true;
        element.owes_nothing = node.owes_nothing;
      }
      node.whole = false;
      return {};
    }
    return fail(verify_error_kind::partial_move,
                "cannot take part of " + name_of(type) +
                    "; it is moved or dropped whole");
  }

  /// Marks the first `count` steps of `where` as holding no value.
  [[nodiscard]] auto invalidate(const place &where, const resolved_place &at,
                                size_t count) -> result {
    if (at.through_deref) {
      // Out of raw memory (moves out of a reference are refused before
      // this): the memory is untracked, and the pointer itself stays.
      return {};
    }
    if (count == 0) {
      state_[where.base] = init_node{};
      return {};
    }
    auto trail = std::vector<std::pair<init_node *, std::string>>{};
    auto *node = &state_[where.base];
    for (size_t i = 0; i < count; ++i) {
      if (node->whole) {
        if (auto ok = explode(*node, at.types[i], where.steps[i]);
            !ok.has_value()) {
          return ok;
        }
      }
      auto key = step_key(where.steps[i]);
      const auto child = node->children.find(key);
      if (child == node->children.end()) {
        return {};
      }
      trail.emplace_back(node, std::move(key));
      node = &child->second;
    }
    trail.back().first->children.erase(trail.back().second);
    for (size_t j = trail.size() - 1; j-- > 0;) {
      const auto child = trail[j].first->children.find(trail[j].second);
      if (child != trail[j].first->children.end() && child->second.empty()) {
        trail[j].first->children.erase(child);
      }
    }
    return {};
  }

  /// A value the operation reads must be complete. Behind an address the
  /// referent is borrowed, so only the address itself is checked.
  [[nodiscard]] auto require_init(const place &where, const resolved_place &at,
                                  bool allow_dropped = false) -> result {
    if (!fully_init(where, at, at.tracked)) {
      return fail(verify_error_kind::uninitialized,
                  "s" + std::to_string(where.base) + " is read before it is " +
                      "completely initialized");
    }
    if (!allow_dropped && touches_dropped(where, at.tracked)) {
      return fail(verify_error_kind::use_after_drop,
                  describe(where, at.tracked) + " is used after its drop ran");
    }
    return {};
  }

  /// A destination must hold no value, hold one that needs no drop, or hold
  /// one whose drops have all run.
  [[nodiscard]] auto require_writable(const place &where,
                                      const resolved_place &at) -> result {
    if (at.through_deref) {
      return require_init(where, at);
    }
    if (fn_.slots[where.base].cls == storage_class::global &&
        !fn_.static_init) {
      return fail(verify_error_kind::already_initialized,
                  describe(where, at.tracked) +
                      " is a static, which only its module's static init "
                      "writes");
    }
    // Writing a field of a value whose own drop ran would build on a value
    // that is already finished.
    if (above_dropped(where, at.tracked)) {
      return fail(verify_error_kind::use_after_drop,
                  describe(where, at.tracked) +
                      " is written inside a value whose drop ran");
    }
    if (!any_init(where, at.tracked)) {
      return {};
    }
    if (!env_.needs_drop(where.type)) {
      if (fully_init(where, at, at.tracked)) {
        return {};
      }
    } else if (!owed_drop(where, at.tracked).has_value()) {
      return {};
    }
    return fail(verify_error_kind::already_initialized,
                "s" + std::to_string(where.base) +
                    " already holds a value; drop it before writing again");
  }

  auto commit_write(const place &where, const resolved_place &at) -> void {
    if (!at.through_deref) {
      mark_init(where, at.tracked);
      forget_drops(where, at.tracked);
    }
  }

  // ------------------------------------------------------------------
  //  Drops
  // ------------------------------------------------------------------

  [[nodiscard]] static auto path_key(const place &where, size_t count)
      -> std::string {
    auto out = std::string{};
    for (size_t i = 0; i < count; ++i) {
      out += "/" + step_key(where.steps[i]);
    }
    return out;
  }

  [[nodiscard]] static auto is_prefix(const std::string &prefix,
                                      const std::string &path) -> bool {
    return path == prefix ||
           (path.size() > prefix.size() && path.starts_with(prefix) &&
            path[prefix.size()] == '/');
  }

  [[nodiscard]] auto describe(const place &where, size_t count) const
      -> std::string {
    return "s" + std::to_string(where.base) + path_key(where, count);
  }

  /// Whether the drop of `where`, of anything it contains, or of anything
  /// that contains it has run.
  [[nodiscard]] auto touches_dropped(const place &where, size_t count) const
      -> bool {
    const auto path = path_key(where, count);
    for (const auto &done : dropped_[where.base]) {
      if (is_prefix(done, path) || is_prefix(path, done)) {
        return true;
      }
    }
    return false;
  }

  /// Whether the value at `where`, or a part of it, has had its drop run.
  [[nodiscard]] auto part_dropped(const place &where, size_t count) const
      -> bool {
    const auto path = path_key(where, count);
    return std::ranges::any_of(
        dropped_[where.base],
        [&](const std::string &done) { return is_prefix(path, done); });
  }

  /// Whether a value that contains `where` has had its own drop run.
  [[nodiscard]] auto above_dropped(const place &where, size_t count) const
      -> bool {
    const auto path = path_key(where, count);
    for (const auto &done : dropped_[where.base]) {
      if (done != path && is_prefix(done, path)) {
        return true;
      }
    }
    return false;
  }

  /// A fresh value at `where` owes its drops again.
  auto forget_drops(const place &where, size_t count) -> void {
    const auto path = path_key(where, count);
    auto &done = dropped_[where.base];
    for (auto it = done.begin(); it != done.end();) {
      it = is_prefix(path, *it) ? done.erase(it) : std::next(it);
    }
  }

  /// The first place under `node` whose drop is still owed, if any. `node` is
  /// null for a part that was never initialized or was moved out.
  [[nodiscard]] auto first_owed(const init_node *node, type_id type,
                                storage_id slot, const std::string &path,
                                const std::set<std::string> &dropped)
      -> std::optional<std::string> {
    static const auto whole_value = [] {
      auto node = init_node{};
      node.whole = true;
      return node;
    }();
    if (node == nullptr || node->empty() || node->owes_nothing ||
        (slot < fn_.slots.size() && fn_.slots[slot].owns_nothing)) {
      return std::nullopt;
    }
    const auto stripped = types().strip_refinement(type);
    const auto here = "s" + std::to_string(slot) + path;
    const auto child_of = [&](const std::string &key) -> const init_node * {
      if (node->whole) {
        return &whole_value;
      }
      const auto found = node->children.find(key);
      return found == node->children.end() ? nullptr : &found->second;
    };
    const auto *plan = env_.drop_plan(stripped);
    // An array's plan only says how its elements drop; what it still owes
    // follows from its layout below.
    if (plan != nullptr && !plan->element.has_value()) {
      const auto has_own = plan->own_drop.has_value() ||
                           plan->closure_glue.has_value() ||
                           plan->cancels_generator;
      // One left while it was built has no value for its own `drop` yet, only
      // the parts it got so far.
      if (has_own && !dropped.contains(path) && covered(*node, stripped)) {
        return here;
      }
      if (plan->closure_glue.has_value() || plan->cancels_generator) {
        return std::nullopt;
      }
      if (!plan->variant_drops.empty()) {
        if (!node->whole) {
          // A sum split by a payload move owes what is left of that variant.
          for (const auto &vd : plan->variant_drops) {
            for (const auto &[index, payload] : vd.droppable_payloads) {
              const auto key = payload_key(vd.variant, index);
              const auto found = node->children.find(key);
              if (found == node->children.end()) {
                continue;
              }
              if (auto owed = first_owed(&found->second, payload, slot,
                                         path + "/" + key, dropped);
                  owed.has_value()) {
                return owed;
              }
            }
          }
          return std::nullopt;
        }
        if (!node->variants.has_value()) {
          return here; // Only `drop_in_place` ends a sum of unknown variant.
        }
        // A whole sum whose variant is narrowed owes the payload drops of the
        // variants it can still be.
        for (const auto &vd : plan->variant_drops) {
          if (!node->variants->contains(vd.variant)) {
            continue;
          }
          for (const auto &[index, payload] : vd.droppable_payloads) {
            const auto key = payload_key(vd.variant, index);
            if (auto owed = first_owed(&whole_value, payload, slot,
                                       path + "/" + key, dropped);
                owed.has_value()) {
              return owed;
            }
          }
        }
        return std::nullopt;
      }
      const auto layout = env_.layouts.layout(stripped);
      if (!layout.has_value()) {
        return here;
      }
      // A tuple's plan names its members by position.
      const auto is_tuple =
          (*layout)->kind == runtime::value_layout_kind::tuple;
      for (const auto &[name, field_type] : plan->droppable_fields) {
        for (size_t i = 0; i < (*layout)->members.size(); ++i) {
          if (is_tuple ? semantic::tuple_index_of(name) != i
                       : (*layout)->members[i].name != name) {
            continue;
          }
          if (auto owed = first_owed(child_of(member_key(i)), field_type, slot,
                                     path + "/" + member_key(i), dropped);
              owed.has_value()) {
            return owed;
          }
        }
      }
      return std::nullopt;
    }
    if (types().entry(stripped).kind == semantic::type_kind::fn_kind) {
      return dropped.contains(path) ? std::nullopt : std::optional{here};
    }
    const auto layout = env_.layouts.layout(stripped);
    if (!layout.has_value()) {
      return std::nullopt;
    }
    const auto &found = **layout;
    if (found.kind == runtime::value_layout_kind::tuple ||
        found.kind == runtime::value_layout_kind::structure) {
      for (size_t i = 0; i < found.members.size(); ++i) {
        if (auto owed =
                first_owed(child_of(member_key(i)), found.members[i].type, slot,
                           path + "/" + member_key(i), dropped);
            owed.has_value()) {
          return owed;
        }
      }
    } else if (found.kind == runtime::value_layout_kind::array &&
               env_.needs_drop(found.element)) {
      if (node->whole) {
        return here; // Only `drop_in_place` ends a finished array's elements.
      }
      // One left while it was built owes the elements it got so far.
      for (const auto &[key, element] : node->children) {
        if (auto owed = first_owed(&element, found.element, slot,
                                   path + "/" + key, dropped);
            owed.has_value()) {
          return owed;
        }
      }
    }
    return std::nullopt;
  }

  /// The first drop still owed by the value at `where`, if any.
  [[nodiscard]] auto owed_drop(const place &where, size_t count)
      -> std::optional<std::string> {
    const auto *node = &state_[where.base];
    auto type = std::optional{fn_.slots[where.base].type};
    for (size_t i = 0; i < count; ++i) {
      if (node->whole) {
        // Nothing inside a value that owes nothing owes a drop, such as a
        // payload of a variant the value does not hold.
        if (type.has_value() &&
            !first_owed(node, *type, where.base, path_key(where, i),
                        dropped_[where.base])
                 .has_value()) {
          return std::nullopt;
        }
        node = nullptr;
        break;
      }
      const auto key = step_key(where.steps[i]);
      const auto child = node->children.find(key);
      if (child == node->children.end()) {
        return std::nullopt;
      }
      node = &child->second;
      type = type.has_value() ? part_type(*type, key) : std::nullopt;
    }
    if (node == nullptr) {
      // A whole ancestor: the value here is initialized and untouched.
      static const auto whole_value = [] {
        auto node = init_node{};
        node.whole = true;
        return node;
      }();
      node = &whole_value;
    }
    return first_owed(node, where.type, where.base, path_key(where, count),
                      dropped_[where.base]);
  }

  // ------------------------------------------------------------------
  //  Operands
  // ------------------------------------------------------------------

  [[nodiscard]] auto check_operand(const operand &value) -> result {
    switch (value.kind) {
    case operand_kind::constant:
      return {};
    case operand_kind::address_of: {
      const auto at = resolve(value.where);
      if (!at.has_value()) {
        return std::unexpected(at.error());
      }
      // The drops of an array's elements start from its address, and come
      // after the drop of a value the array is a field of.
      const auto elements_taken =
          !part_dropped(value.where, at->tracked) && forgotten_next(value.where);
      if (auto ok = require_init(value.where, *at, elements_taken);
          !ok.has_value()) {
        return ok;
      }
      const auto &entry = types().entry(types().strip_refinement(value.type));
      // An array's address is also the address of its first element, which
      // is what `as_ptr()` hands back even when there are no elements.
      const auto layout = env_.layouts.layout(value.where.type);
      const auto element_pointer =
          entry.kind == semantic::type_kind::ptr_kind && layout.has_value() &&
          (*layout)->kind == runtime::value_layout_kind::array &&
          same_type(entry.result, (*layout)->element);
      if ((entry.kind != semantic::type_kind::ref_kind &&
           entry.kind != semantic::type_kind::ptr_kind) ||
          (!same_bytes(entry.result, value.where.type) && !element_pointer)) {
        return fail(verify_error_kind::type_mismatch,
                    "the address of " + name_of(value.where.type) +
                        " is typed " + name_of(value.type));
      }
      return {};
    }
    case operand_kind::read: {
      const auto at = resolve(value.where);
      if (!at.has_value()) {
        return std::unexpected(at.error());
      }
      if (!same_type(value.type, value.where.type)) {
        return fail(verify_error_kind::type_mismatch,
                    "operand is typed " + name_of(value.type) + " but reads " +
                        name_of(value.where.type));
      }
      const auto cls = classify_value(env_.layouts, value.type);
      if (!cls.has_value()) {
        return fail(verify_error_kind::layout_failed, cls.error().message);
      }
      if (is_indirect(cls->cls)) {
        return fail(verify_error_kind::bad_operation,
                    name_of(value.type) +
                        " travels by address and cannot be an operand");
      }
      if (auto ok = require_init(value.where, *at); !ok.has_value()) {
        return ok;
      }
      if (value.consume) {
        if (at->through_deref) {
          if (at->through_raw) {
            return {}; // The reader owns the value; the slot is now empty.
          }
          return fail(verify_error_kind::move_from_reference,
                      "cannot take ownership of a value behind a reference");
        }
        if (at->captured) {
          return fail(verify_error_kind::move_from_reference,
                      "cannot take ownership of a captured value");
        }
        return invalidate(value.where, *at, at->tracked);
      }
      return {};
    }
    }
    return {};
  }

  // ------------------------------------------------------------------
  //  Operations
  // ------------------------------------------------------------------

  [[nodiscard]] auto apply(const storage_op &op) -> result {
    switch (op.kind) {
    case op_kind::compute:
      return do_compute(op);
    case op_kind::init_empty:
      return do_init_empty(op);
    case op_kind::zero_fill:
      return do_zero_fill(op);
    case op_kind::copy_into:
    case op_kind::move_into:
      return do_transfer(op);
    case op_kind::replicate:
      return do_replicate(op);
    case op_kind::begin_variant:
      return do_begin(op);
    case op_kind::publish_variant:
      return do_publish(op);
    case op_kind::test_variant:
      return do_test_variant(op);
    case op_kind::drop_in_place:
    case op_kind::forget:
      return do_drop(op);
    case op_kind::call_into:
      return do_call(op);
    case op_kind::make_closure:
      return do_make_closure(op);
    case op_kind::make_generator:
      return do_make_generator(op);
    case op_kind::generator_resume:
      return do_generator_resume(op);
    case op_kind::generator_take:
      return do_generator_take(op);
    case op_kind::coroutine_item:
      return do_coroutine_item(op);
    case op_kind::coroutine_dispatch:
      return do_coroutine_dispatch(op);
    case op_kind::coroutine_suspend:
      return do_coroutine_suspend(op);
    case op_kind::coroutine_await:
      return do_coroutine_await(op);
    case op_kind::task_block_on_group:
      return do_task_block_on_group(op);
    case op_kind::coroutine_cancelled:
      return do_coroutine_cancelled(op);
    case op_kind::coroutine_finish:
      return do_coroutine_finish(op);
    case op_kind::release_environment:
      if (!fn_.signature.takes_environment) {
        return fail(verify_error_kind::bad_operation,
                    "only a closure body or its drop glue releases an "
                    "environment");
      }
      return {};
    case op_kind::storage_dead:
      return do_dead(op);
    case op_kind::return_value:
      return do_return(op);
    case op_kind::string_literal:
      return do_string_literal(op);
    case op_kind::unreachable:
      // Only a call that does not return may precede it (the ends of the
      // call's outgoing slots aside), or patterns that cover every value, so
      // nothing on this path is checked further.
      if (!op.covered) {
        auto before = op_index_;
        while (before > 0 &&
               fn_.ops[before - 1].kind == op_kind::storage_dead) {
          --before;
        }
        if (before == 0 || fn_.ops[before - 1].kind != op_kind::call_into ||
            !is_never(fn_.ops[before - 1].dest.type)) {
          return fail(verify_error_kind::bad_operation,
                      "`unreachable` must follow a call that returns `never`");
        }
      }
      reachable_ = false;
      return {};
    case op_kind::if_begin:
      return do_if_begin(op);
    case op_kind::check:
      return check_operand(op.condition);
    case op_kind::else_begin:
      return do_else();
    case op_kind::if_end:
      return do_if_end();
    case op_kind::loop_begin:
      return open_region(region_kind::loop);
    case op_kind::loop_end:
      return do_loop_end();
    case op_kind::block_begin:
      return open_region(region_kind::block);
    case op_kind::block_end:
      return do_block_end();
    case op_kind::exit:
      return do_exit(op);
    }
    return {};
  }

  // ------------------------------------------------------------------
  //  Control flow
  // ------------------------------------------------------------------

  /// Everything the replay knows at one point of the function.
  /// A value moved on some paths and not on others. Its slot reads as empty;
  /// an `if` on one of `flags` gives the `then` side `live` back.
  struct maybe_value {
    init_node live;
    std::set<std::string> dropped;
    /// The drop flags that were `true` on every path where the value is
    /// held and `false` on every other, and have not been written since.
    std::set<storage_id> flags;
    /// The member keys from the slot to the part that may be held (a field
    /// moved on one path only); empty when it is the whole slot. The rest of
    /// a slot with a part that may be held keeps its state as usual.
    std::vector<std::string> keys;
    auto operator==(const maybe_value &) const -> bool = default;
  };

  [[nodiscard]] static auto path_of(const std::vector<std::string> &keys)
      -> std::string {
    auto out = std::string{};
    for (const auto &key : keys) {
      out += "/" + key;
    }
    return out;
  }

  /// The node for the part at `keys` of `node`, or null when it is not held;
  /// a part of a whole value is whole.
  [[nodiscard]] static auto part_at(const init_node &node,
                                    const std::vector<std::string> &keys)
      -> const init_node * {
    static const auto whole_value = [] {
      auto out = init_node{};
      out.whole = true;
      return out;
    }();
    const auto *at = &node;
    for (const auto &key : keys) {
      if (at->whole) {
        return &whole_value;
      }
      const auto found = at->children.find(key);
      if (found == at->children.end()) {
        return nullptr;
      }
      at = &found->second;
    }
    return at;
  }

  /// Puts `part` back at `keys` in `node`, which does not hold it.
  static auto put_part(init_node &node, const std::vector<std::string> &keys,
                       const init_node &part) -> void {
    auto *at = &node;
    for (const auto &key : keys) {
      at = &at->children[key];
    }
    *at = part;
  }

  /// Where `held` and `empty` differ only in one part of a structure or
  /// tuple, which `held` owes a drop for and `empty` does not hold at all:
  /// that part's keys, appended to `keys`.
  [[nodiscard]] auto differing_part(type_id type, storage_id slot,
                                    const std::string &path,
                                    const init_node *held,
                                    const std::set<std::string> &dropped_held,
                                    const init_node *empty,
                                    const std::set<std::string> &dropped_empty,
                                    std::vector<std::string> &keys) -> bool {
    static const auto nothing = init_node{};
    const auto &node_h = held != nullptr ? *held : nothing;
    const auto &node_e = empty != nullptr ? *empty : nothing;
    if (!path.empty() && node_e.empty() &&
        dropped_under(dropped_empty, path).empty() &&
        first_owed(&node_h, type, slot, path, dropped_held).has_value()) {
      return true;
    }
    const auto stripped = types().strip_refinement(type);
    const auto *plan = env_.drop_plan(stripped);
    const auto own = plan != nullptr && (plan->own_drop.has_value() ||
                                         plan->closure_glue.has_value() ||
                                         plan->cancels_generator);
    const auto layout = env_.layouts.layout(stripped);
    if (own || !layout.has_value() || (node_h.whole && node_e.whole) ||
        ((*layout)->kind != runtime::value_layout_kind::structure &&
         (*layout)->kind != runtime::value_layout_kind::tuple)) {
      return false;
    }
    auto differs = std::optional<size_t>{};
    for (size_t m = 0; m < (*layout)->members.size(); ++m) {
      const auto key = std::vector<std::string>{member_key(m)};
      const auto sub = path + "/" + key.front();
      const auto *part_h = part_at(node_h, key);
      const auto *part_e = part_at(node_e, key);
      const auto member_type = (*layout)->members[m].type;
      const auto same =
          normalize(part_h != nullptr ? *part_h : nothing, member_type) ==
              normalize(part_e != nullptr ? *part_e : nothing, member_type) &&
          dropped_under(dropped_held, sub) == dropped_under(dropped_empty, sub);
      if (!same) {
        if (differs.has_value()) {
          return false;
        }
        differs = m;
      }
    }
    if (!differs.has_value()) {
      return false;
    }
    const auto key = member_key(*differs);
    keys.push_back(key);
    return differing_part((*layout)->members[*differs].type, slot,
                          path + "/" + key, part_at(node_h, {key}),
                          dropped_held, part_at(node_e, {key}), dropped_empty,
                          keys);
  }

  struct flow_state {
    std::vector<init_node> state;
    std::vector<std::set<std::string>> dropped;
    std::vector<bool> dead;
    /// Per drop flag, the constant it holds on this path, when known.
    std::vector<std::optional<bool>> known;
    std::vector<std::optional<maybe_value>> maybe;
  };
  using maybe_flow = std::optional<flow_state>;

  /// Slot `i` where a path that holds a part of it meets one that holds all
  /// the rest and not that part, told apart by a drop flag: the rest's state
  /// and drops, and the part as a value that may be held.
  [[nodiscard]] auto join_maybe_part(size_t i, const flow_state &a,
                                     const flow_state &b)
      -> std::optional<
          std::tuple<init_node, std::set<std::string>, maybe_value>> {
    const auto type = fn_.slots[i].type;
    const auto id = static_cast<storage_id>(i);
    for (const auto &[held, empty] : {std::pair{&a, &b}, std::pair{&b, &a}}) {
      auto keys = std::vector<std::string>{};
      const auto state_h = normalize(held->state[i], type);
      const auto state_e = normalize(empty->state[i], type);
      if (!differing_part(type, id, "", &state_h, held->dropped[i], &state_e,
                          empty->dropped[i], keys) ||
          keys.empty()) {
        continue;
      }
      const auto flags = telling_flags(*held, *empty);
      if (flags.empty()) {
        continue;
      }
      const auto *live = part_at(state_h, keys);
      return std::tuple{
          state_e, empty->dropped[i],
          maybe_value{.live = live != nullptr ? *live : init_node{},
                      .dropped = dropped_under(held->dropped[i], path_of(keys)),
                      .flags = flags,
                      .keys = keys}};
    }
    return std::nullopt;
  }

  enum class region_kind : uint8_t { branch, loop, block };

  struct region {
    region_kind kind = region_kind::branch;
    flow_state entry{};
    /// A branch: the state at the end of the `then` side, once `else` began.
    maybe_flow then_end{};
    /// The `then` side ended on a path that is ruled out (`skips`).
    bool then_ruled_out = false;
    bool has_else = false;
    /// A loop or block: the join of the states at each `exit` that reaches it.
    maybe_flow exits{};
    /// A path that the variant tests before it rule out leaves this region.
    bool ruled_out_exit = false;
    /// A branch on a variant test of a sum that needs a drop, held in a slot
    /// or in a payload or member of one: what each side learns.
    std::optional<place> tested_place{};
    std::string tested_variant{};
    /// A branch on a drop flag: the flag, and the values it gives back to the
    /// `then` side.
    std::optional<storage_id> tested_flag{};
    std::vector<storage_id> flagged{};
    /// A branch on a drop flag whose value is known on this path: the side
    /// that runs. The other cannot be reached.
    std::optional<bool> known_side{};
  };

  [[nodiscard]] static auto continues_dead_path(op_kind kind) -> bool {
    return kind == op_kind::else_begin || kind == op_kind::if_end ||
           kind == op_kind::loop_end || kind == op_kind::block_end;
  }

  /// Whether an operation on a path the variant tests before it rule out is
  /// passed over: every one but the `else` or the end of the region the path
  /// is in. A pattern tests a sum it has tested already (the drop of what a
  /// nested pattern left behind), so one side of the second test never runs.
  [[nodiscard]] auto skips(const storage_op &op) -> bool {
    const auto is_frame =
        op.kind != op_kind::if_begin && op.kind != op_kind::if_end;
    switch (op.kind) {
    case op_kind::if_begin:
    case op_kind::loop_begin:
    case op_kind::block_begin:
      ++skipped_regions_;
      skipped_frames_ += is_frame ? 1U : 0U;
      return true;
    case op_kind::if_end:
    case op_kind::loop_end:
    case op_kind::block_end:
      if (skipped_regions_ == 0) {
        return false;
      }
      --skipped_regions_;
      skipped_frames_ -= is_frame ? 1U : 0U;
      return true;
    case op_kind::exit:
      if (op.depth >= skipped_frames_) {
        if (auto *left = frame_at(op.depth - skipped_frames_);
            left != nullptr) {
          left->ruled_out_exit = true;
        }
      }
      return true;
    case op_kind::else_begin:
      return skipped_regions_ != 0;
    default:
      return true;
    }
  }

  auto rule_out() -> void {
    reachable_ = false;
    ruled_out_ = true;
    skipped_regions_ = 0;
    skipped_frames_ = 0;
  }

  /// The open loop or block that `exit depth` leaves, or null.
  [[nodiscard]] auto frame_at(size_t depth) -> region * {
    for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
      if (it->kind != region_kind::branch && depth-- == 0) {
        return &*it;
      }
    }
    return nullptr;
  }

  [[nodiscard]] auto snapshot() const -> flow_state {
    return flow_state{state_, dropped_, dead_, known_, maybe_};
  }

  auto restore(flow_state from) -> void {
    state_ = std::move(from.state);
    dropped_ = std::move(from.dropped);
    dead_ = std::move(from.dead);
    known_ = std::move(from.known);
    maybe_ = std::move(from.maybe);
  }

  /// Whether slot `id` is a drop flag HIR declared, in the frame or, in a
  /// generator or task step, in the coroutine's state block.
  [[nodiscard]] auto is_drop_flag(size_t id) const -> bool {
    return id < fn_.slots.size() &&
           fn_.slots[id].name == "<drop flag>" &&
           (fn_.slots[id].cls == storage_class::frame_local ||
            fn_.slots[id].cls == storage_class::coroutine_frame);
  }

  /// After `op`: what each drop flag is known to hold, and that no value that
  /// may still be held is written over.
  [[nodiscard]] auto track_flags(const storage_op &op) -> result {
    if (op.kind == op_kind::compute && op.dest.steps.empty() &&
        is_drop_flag(op.dest.base)) {
      const auto flag = op.dest.base;
      known_[flag] = op.computation == compute_kind::constant &&
                             (op.text == "true" || op.text == "false")
                         ? std::optional<bool>{op.text == "true"}
                         : std::nullopt;
      for (auto &maybe : maybe_) {
        if (maybe.has_value()) {
          maybe->flags.erase(flag);
        }
      }
    }
    for (size_t i = 0; i < maybe_.size(); ++i) {
      if (!maybe_[i].has_value()) {
        continue;
      }
      const auto *part = part_at(state_[i], maybe_[i]->keys);
      if (part != nullptr && !part->empty()) {
        return fail(verify_error_kind::join_mismatch,
                    "s" + std::to_string(i) +
                        " is written while it may still hold a value that "
                        "needs its drop");
      }
    }
    return {};
  }

  /// The drop flags whose known value says which of two paths holds a value:
  /// `true` where it is held and `false` where it is not.
  [[nodiscard]] auto telling_flags(const flow_state &held,
                                   const flow_state &empty) const
      -> std::set<storage_id> {
    auto out = std::set<storage_id>{};
    for (size_t f = 0; f < fn_.slots.size(); ++f) {
      if (is_drop_flag(f) && held.known[f] == std::optional<bool>{true} &&
          empty.known[f] == std::optional<bool>{false}) {
        out.insert(static_cast<storage_id>(f));
      }
    }
    return out;
  }

  /// Slot `i` where a path that holds it (or may) meets one that does not:
  /// a value that may be held, told apart by a drop flag, or nothing.
  [[nodiscard]] auto join_maybe(size_t i, const flow_state &a,
                                const flow_state &b)
      -> std::optional<maybe_value> {
    const auto type = fn_.slots[i].type;
    // Not held: nothing written, or everything written already dropped (a
    // drop call leaves the bytes in place).
    const auto empty_on = [&](const flow_state &s) -> bool {
      return !s.maybe[i].has_value() &&
             !first_owed(&s.state[i], type, static_cast<storage_id>(i), "",
                         s.dropped[i])
                  .has_value();
    };
    const auto as_held =
        [&](const flow_state &held,
            const flow_state &empty) -> std::optional<maybe_value> {
      if (held.maybe[i].has_value()) {
        auto out = *held.maybe[i];
        std::erase_if(out.flags, [&](storage_id f) {
          return empty.known[f] != std::optional<bool>{false};
        });
        return out.flags.empty() ? std::nullopt : std::optional{out};
      }
      auto out = maybe_value{.live = held.state[i],
                             .dropped = held.dropped[i],
                             .flags = telling_flags(held, empty),
                             .keys = {}};
      return out.flags.empty() ? std::nullopt : std::optional{out};
    };
    if (a.maybe[i].has_value() && b.maybe[i].has_value()) {
      if (normalize(a.maybe[i]->live, type) !=
              normalize(b.maybe[i]->live, type) ||
          a.maybe[i]->dropped != b.maybe[i]->dropped) {
        return std::nullopt;
      }
      auto out = *a.maybe[i];
      std::erase_if(out.flags, [&](storage_id f) {
        return !b.maybe[i]->flags.contains(f);
      });
      return out.flags.empty() ? std::nullopt : std::optional{out};
    }
    if (empty_on(b)) {
      return as_held(a, b);
    }
    if (empty_on(a)) {
      return as_held(b, a);
    }
    // A value held on one path and possibly held on the other.
    const auto &maybe_side = a.maybe[i].has_value() ? a : b;
    const auto &held_side = a.maybe[i].has_value() ? b : a;
    if (!maybe_side.maybe[i].has_value() ||
        normalize(maybe_side.maybe[i]->live, type) !=
            normalize(held_side.state[i], type) ||
        maybe_side.maybe[i]->dropped != held_side.dropped[i]) {
      return std::nullopt;
    }
    auto out = *maybe_side.maybe[i];
    std::erase_if(out.flags, [&](storage_id f) {
      return held_side.known[f] != std::optional<bool>{true};
    });
    return out.flags.empty() ? std::nullopt : std::optional{out};
  }

  [[nodiscard]] static auto intersect(const init_node &a, const init_node &b)
      -> init_node {
    if (a.whole && b.whole) {
      auto out = init_node{};
      out.whole = true;
      return out;
    }
    if (a.whole) {
      return b;
    }
    if (b.whole) {
      return a;
    }
    auto out = init_node{};
    for (const auto &[key, child] : a.children) {
      const auto other = b.children.find(key);
      if (other == b.children.end()) {
        continue;
      }
      auto both = intersect(child, other->second);
      if (!both.empty()) {
        out.children.emplace(key, std::move(both));
      }
    }
    return out;
  }

  /// The variants a sum can hold where two paths meet; unset when any.
  [[nodiscard]] auto merge_variants(type_id type, const init_node &a,
                                    const init_node &b)
      -> std::optional<std::set<std::string>> {
    if (!a.variants.has_value() || !b.variants.has_value()) {
      return std::nullopt;
    }
    auto both = *a.variants;
    both.insert(b.variants->begin(), b.variants->end());
    const auto layout = env_.layouts.layout(type);
    if (layout.has_value() && both.size() == (*layout)->variants.size()) {
      return std::nullopt;
    }
    return both;
  }

  /// The type of the part of `type` that `key` names, for the keys of a split
  /// structure, tuple, or sum.
  [[nodiscard]] auto part_type(type_id type, const std::string &key)
      -> std::optional<type_id> {
    const auto layout = env_.layouts.layout(types().strip_refinement(type));
    if (!layout.has_value() || key.empty()) {
      return std::nullopt;
    }
    const auto &found = **layout;
    if (key[0] == 'm') {
      const auto index = std::stoull(key.substr(1));
      if (index < found.members.size()) {
        return found.members[index].type;
      }
    } else if (key[0] == 'e' &&
               found.kind == runtime::value_layout_kind::array) {
      return found.element;
    } else if (key[0] == 'p') {
      const auto colon = key.rfind(':');
      const auto *variant = found.find_variant(key.substr(1, colon - 1));
      const auto index = std::stoull(key.substr(colon + 1));
      if (variant != nullptr && index < variant->payload.size()) {
        return variant->payload[index].type;
      }
    }
    return std::nullopt;
  }

  /// A sum that a nested test split, and in which every payload of its one
  /// possible variant is still there, as the whole sum. What the test learned
  /// about the payloads is forgotten; tests after the join learn it again.
  [[nodiscard]] auto rejoined(type_id type, const init_node &node)
      -> std::optional<init_node> {
    if (node.whole) {
      return node;
    }
    if (!node.variants.has_value() || node.variants->size() != 1) {
      return std::nullopt;
    }
    const auto layout = env_.layouts.layout(types().strip_refinement(type));
    if (!layout.has_value()) {
      return std::nullopt;
    }
    const auto &name = *node.variants->begin();
    const auto *variant = (*layout)->find_variant(name);
    if (variant == nullptr || node.children.size() != variant->payload.size()) {
      return std::nullopt;
    }
    for (size_t i = 0; i < variant->payload.size(); ++i) {
      const auto child = node.children.find(payload_key(name, i));
      if (child == node.children.end() || !child->second.whole) {
        return std::nullopt;
      }
    }
    auto out = init_node{};
    out.whole = true;
    out.variants = node.variants;
    out.owes_nothing = node.owes_nothing;
    return out;
  }

  /// One state for two that differ only in the variants a sum can still hold,
  /// at the top or inside parts both paths have split the same way. A sum
  /// that one path split and the other did not is merged as a whole sum when
  /// the split one has all its payloads.
  [[nodiscard]] auto merge_nodes(type_id type, const init_node &a,
                                 const init_node &b)
      -> std::optional<init_node> {
    // Two paths that split a sum into different variants have no part in
    // common.
    const auto other_parts = !a.whole && !b.whole && a.variants.has_value() &&
                             b.variants.has_value() &&
                             *a.variants != *b.variants;
    if (a.whole != b.whole || other_parts) {
      const auto whole_a = rejoined(type, a);
      const auto whole_b = rejoined(type, b);
      if (!whole_a.has_value() || !whole_b.has_value()) {
        return std::nullopt;
      }
      return merge_nodes(type, *whole_a, *whole_b);
    }
    auto out = a;
    out.owes_nothing = a.owes_nothing && b.owes_nothing;
    if (a.whole) {
      out.variants = merge_variants(type, a, b);
      return out;
    }
    if (a.children.size() != b.children.size()) {
      return std::nullopt;
    }
    for (auto &[key, child] : out.children) {
      const auto other = b.children.find(key);
      const auto child_type = part_type(type, key);
      if (other == b.children.end() || !child_type.has_value()) {
        return std::nullopt;
      }
      auto merged = merge_nodes(*child_type, child, other->second);
      if (!merged.has_value()) {
        return std::nullopt;
      }
      child = std::move(*merged);
    }
    out.variants = merge_variants(type, a, b);
    return out;
  }

  /// The state where two paths meet. A value that owes a drop must be in the
  /// same state on both; anything else is reduced to what both paths know.
  [[nodiscard]] auto join(const flow_state &a, const flow_state &b)
      -> std::expected<flow_state, verify_error> {
    auto out = a;
    for (size_t i = 0; i < fn_.slots.size(); ++i) {
      if (a.known[i] != b.known[i]) {
        out.known[i] = std::nullopt;
      }
    }
    for (size_t i = 0; i < fn_.slots.size(); ++i) {
      const auto &slot = fn_.slots[i];
      const auto id = static_cast<storage_id>(i);
      const auto state_a = normalize(a.state[i], slot.type);
      const auto state_b = normalize(b.state[i], slot.type);
      const auto same = state_a == state_b && a.dropped[i] == b.dropped[i] &&
                        a.maybe[i] == b.maybe[i];
      if (same && a.dead[i] == b.dead[i]) {
        continue;
      }
      // A part that may be held, on both paths alike.
      const auto is_part = [&](const flow_state &s) -> bool {
        return s.maybe[i].has_value() && !s.maybe[i]->keys.empty();
      };
      if (is_part(a) || is_part(b)) {
        if (is_part(a) && is_part(b) && a.dead[i] == b.dead[i] &&
            a.maybe[i]->keys == b.maybe[i]->keys &&
            a.maybe[i]->live == b.maybe[i]->live &&
            a.maybe[i]->dropped == b.maybe[i]->dropped && state_a == state_b &&
            a.dropped[i] == b.dropped[i]) {
          auto maybe = *a.maybe[i];
          std::erase_if(maybe.flags, [&](storage_id f) {
            return !b.maybe[i]->flags.contains(f);
          });
          if (!maybe.flags.empty()) {
            out.maybe[i] = std::move(maybe);
            continue;
          }
        }
        return fail(verify_error_kind::join_mismatch,
                    "s" + std::to_string(i) +
                        " may hold a part on one path, and no drop flag "
                        "tells the paths apart");
      }
      // A value that owes its drop on one path and is not held on the other.
      const auto owes = [&](const flow_state &s) -> bool {
        return first_owed(&s.state[i], slot.type, id, "", s.dropped[i])
            .has_value();
      };
      if (a.dead[i] == b.dead[i] && !a.dead[i] && env_.needs_drop(slot.type) &&
          (a.maybe[i].has_value() || b.maybe[i].has_value() ||
           (state_a.empty() && owes(b)) || (state_b.empty() && owes(a)))) {
        if (auto maybe = join_maybe(i, a, b); maybe.has_value()) {
          out.state[i] = init_node{};
          out.dropped[i].clear();
          out.maybe[i] = std::move(maybe);
          continue;
        }
        if (a.maybe[i].has_value() || b.maybe[i].has_value()) {
          return fail(verify_error_kind::join_mismatch,
                      "s" + std::to_string(i) +
                          " may hold a value on one path, and no drop flag "
                          "tells the paths apart");
        }
      }
      if (a.dead[i] != b.dead[i]) {
        const auto &live = a.dead[i] ? state_b : state_a;
        // A value whose parts were all dropped in place holds nothing.
        const auto spent =
            env_.needs_drop(slot.type) && !owes(a.dead[i] ? b : a);
        if (!live.empty() && !spent) {
          return fail(verify_error_kind::join_mismatch,
                      "s" + std::to_string(i) +
                          " ends on one path while still holding a value on "
                          "the other");
        }
        out.dead[i] = true;
        out.state[i] = init_node{};
        out.dropped[i].clear();
        continue;
      }
      if (env_.needs_drop(slot.type)) {
        auto dropped = std::set<std::string>{};
        auto joined = join_part(slot.type, id, "", &state_a, a.dropped[i],
                                &state_b, b.dropped[i], dropped);
        if (!joined.has_value()) {
          // A part moved on one path only, told apart by a drop flag.
          if (auto part = join_maybe_part(i, a, b); part.has_value()) {
            out.state[i] = std::get<0>(*part);
            out.dropped[i] = std::get<1>(*part);
            out.maybe[i] = std::get<2>(*part);
            continue;
          }
          // Held on one path and dropped in place on the other.
          if (auto maybe = join_maybe(i, a, b); maybe.has_value()) {
            out.state[i] = init_node{};
            out.dropped[i].clear();
            out.maybe[i] = std::move(maybe);
            continue;
          }
          return fail(verify_error_kind::join_mismatch,
                      "s" + std::to_string(i) + " owes a drop on one path " +
                          "and not on the other; that needs a drop flag");
        }
        out.state[i] = std::move(*joined);
        out.dropped[i] = std::move(dropped);
      } else {
        out.state[i] = intersect(state_a, state_b);
        out.dropped[i].clear();
      }
    }
    return out;
  }

  /// The drops recorded at or under `path`.
  [[nodiscard]] static auto dropped_under(const std::set<std::string> &dropped,
                                          const std::string &path)
      -> std::set<std::string> {
    auto out = std::set<std::string>{};
    for (const auto &each : dropped) {
      if (is_prefix(path, each)) {
        out.insert(each);
      }
    }
    return out;
  }

  /// Where two paths meet, the state of the part at `path` of a value that
  /// needs a drop, and the drops recorded under it (added to `dropped`). Each
  /// part settles on its own: a part in the same state on both paths keeps
  /// it, a structure, tuple or array joins part by part, and a part that owes
  /// nothing on either path is spent. Null nodes are parts that were never
  /// written or were moved out. Unset when one path owes a drop the other
  /// does not.
  [[nodiscard]] auto
  join_part(type_id type, storage_id slot, const std::string &path,
            const init_node *a, const std::set<std::string> &dropped_a,
            const init_node *b, const std::set<std::string> &dropped_b,
            std::set<std::string> &dropped) -> std::optional<init_node> {
    static const auto nothing = init_node{};
    const auto &node_a = a != nullptr ? *a : nothing;
    const auto &node_b = b != nullptr ? *b : nothing;
    if (!env_.needs_drop(type)) {
      return intersect(node_a, node_b);
    }
    const auto under_a = dropped_under(dropped_a, path);
    const auto under_b = dropped_under(dropped_b, path);
    const auto owes_a = first_owed(&node_a, type, slot, path, dropped_a);
    const auto owes_b = first_owed(&node_b, type, slot, path, dropped_b);
    if (under_a == under_b) {
      // Two sums that differ only in which variants they can still be are one
      // sum that can be either.
      if (auto merged = merge_nodes(type, node_a, node_b); merged.has_value()) {
        merged->owes_nothing = !owes_a.has_value() && !owes_b.has_value();
        dropped.insert(under_a.begin(), under_a.end());
        return merged;
      }
    }
    if (!owes_a.has_value() && !owes_b.has_value()) {
      return init_node{}; // Neither path owes anything.
    }
    // A structure, tuple or array settles part by part, unless its own drop
    // has run, or is owed, on one path only. A sum field can be spent on both
    // paths before the value's own drop, when a new value is written over it.
    const auto stripped = types().strip_refinement(type);
    const auto *plan = env_.drop_plan(stripped);
    const auto ran = dropped_a.contains(path) && dropped_b.contains(path);
    const auto runs_later = [&](const init_node &node,
                                const std::set<std::string> &done) -> bool {
      return !done.contains(path) && covered(node, stripped);
    };
    const auto alike =
        dropped_a.contains(path) == dropped_b.contains(path) &&
        runs_later(node_a, dropped_a) == runs_later(node_b, dropped_b);
    const auto own =
        plan != nullptr && ((plan->own_drop.has_value() && !alike) ||
                            plan->closure_glue.has_value() ||
                            plan->cancels_generator);
    const auto layout = env_.layouts.layout(stripped);
    if (own || !layout.has_value() || (node_a.whole && node_b.whole) ||
        ((*layout)->kind != runtime::value_layout_kind::structure &&
         (*layout)->kind != runtime::value_layout_kind::tuple &&
         (*layout)->kind != runtime::value_layout_kind::array)) {
      return std::nullopt;
    }
    static const auto whole_value = [] {
      auto node = init_node{};
      node.whole = true;
      return node;
    }();
    const auto child = [&](const init_node &node,
                           const std::string &key) -> const init_node * {
      if (node.whole) {
        return &whole_value;
      }
      const auto found = node.children.find(key);
      return found == node.children.end() ? nullptr : &found->second;
    };
    const auto is_array = (*layout)->kind == runtime::value_layout_kind::array;
    const auto count = is_array ? (*layout)->count : (*layout)->members.size();
    auto out = init_node{};
    if (ran) {
      dropped.insert(path);
    }
    for (size_t m = 0; m < count; ++m) {
      const auto key = is_array ? element_key(m) : member_key(m);
      auto part =
          join_part(is_array ? (*layout)->element : (*layout)->members[m].type,
                    slot, path + "/" + key, child(node_a, key), dropped_a,
                    child(node_b, key), dropped_b, dropped);
      if (!part.has_value()) {
        return std::nullopt;
      }
      if (!part->empty()) {
        out.children.emplace(key, std::move(*part));
      }
    }
    return out;
  }

  [[nodiscard]] auto join(const maybe_flow &a, const maybe_flow &b)
      -> std::expected<maybe_flow, verify_error> {
    if (!a.has_value()) {
      return b;
    }
    if (!b.has_value()) {
      return a;
    }
    auto joined = join(*a, *b);
    if (!joined.has_value()) {
      return std::unexpected(joined.error());
    }
    return maybe_flow{std::move(*joined)};
  }

  /// Continues from `where`, or marks the path unreachable.
  auto resume(maybe_flow where) -> void {
    reachable_ = where.has_value();
    if (where.has_value()) {
      ruled_out_ = false;
      restore(std::move(*where));
    }
  }

  [[nodiscard]] auto current() const -> maybe_flow {
    return reachable_ ? maybe_flow{snapshot()} : std::nullopt;
  }

  [[nodiscard]] auto open_region(region_kind kind) -> result {
    regions_.push_back(region{.kind = kind, .entry = snapshot()});
    return {};
  }

  [[nodiscard]] auto innermost(region_kind kind, std::string_view what)
      -> std::expected<region *, verify_error> {
    if (regions_.empty() || regions_.back().kind != kind) {
      return fail(verify_error_kind::bad_operation,
                  std::string{what} + " does not close the innermost region");
    }
    return &regions_.back();
  }

  /// The `else` side of a branch on drop flag `flag`: the flag is `false`,
  /// and the values it tells about are not held.
  auto flag_is_false(flow_state &state, storage_id flag,
                     const std::vector<storage_id> &flagged) const -> void {
    state.known[flag] = false;
    for (const auto id : flagged) {
      const auto part =
          state.maybe[id].has_value() && !state.maybe[id]->keys.empty();
      state.maybe[id] = std::nullopt;
      if (!part) {
        state.state[id] = init_node{};
        state.dropped[id].clear();
      }
    }
  }

  [[nodiscard]] auto do_if_begin(const storage_op &op) -> result {
    if (auto ok = check_operand(op.condition); !ok.has_value()) {
      return ok;
    }
    if (auto ok = open_region(region_kind::branch); !ok.has_value()) {
      return ok;
    }
    // An `if` on a drop flag: the `then` side holds what the flag tells about.
    if (op.condition.kind == operand_kind::read &&
        op.condition.where.steps.empty() &&
        is_drop_flag(op.condition.where.base)) {
      const auto flag = op.condition.where.base;
      auto &reg = regions_.back();
      reg.tested_flag = flag;
      reg.known_side = known_[flag];
      for (size_t i = 0; i < maybe_.size(); ++i) {
        if (maybe_[i].has_value() && maybe_[i]->flags.contains(flag)) {
          reg.flagged.push_back(static_cast<storage_id>(i));
          if (maybe_[i]->keys.empty()) {
            state_[i] = maybe_[i]->live;
            dropped_[i] = maybe_[i]->dropped;
          } else {
            put_part(state_[i], maybe_[i]->keys, maybe_[i]->live);
            dropped_[i].insert(maybe_[i]->dropped.begin(),
                               maybe_[i]->dropped.end());
          }
          maybe_[i] = std::nullopt;
        }
      }
      known_[flag] = true;
      if (reg.known_side == std::optional<bool>{false}) {
        rule_out(); // The flag was cleared on every path here.
        return {};
      }
    }
    // `test_variant` on a sum, read at once by this `if`, tells each side
    // which variant the sum holds. The sum may be a payload or member of a
    // value whose own variant is already known (a nested pattern).
    if (op_index_ > 0 && op.condition.kind == operand_kind::read &&
        op.condition.where.steps.empty()) {
      const auto &test = fn_.ops[op_index_ - 1];
      if (test.kind == op_kind::test_variant && test.dest.steps.empty() &&
          test.dest.base == op.condition.where.base &&
          test.source.base < fn_.slots.size() &&
          std::ranges::all_of(
              test.source.steps,
              [](const projection &step) {
                return step.kind == projection_kind::member ||
                       step.kind == projection_kind::element ||
                       step.kind == projection_kind::payload;
              }) &&
          env_.needs_drop(fn_.slots[test.source.base].type) &&
          !dead_[test.source.base]) {
        auto &reg = regions_.back();
        reg.tested_place = test.source;
        reg.tested_variant = test.variant;
        if (auto ok = narrow(test.source, test.variant, true);
            !ok.has_value()) {
          return ok;
        }
      }
    }
    return {};
  }

  /// Records that the sum at `where` holds `variant`, or anything but it. A
  /// whole value on the way is split into its parts so the sum has a node of
  /// its own to narrow; the split needs the variant of an enclosing sum, which
  /// the enclosing `if` has already shown.
  [[nodiscard]] auto narrow(const place &where, const std::string &variant,
                            bool is_it) -> result {
    const auto at = resolve(where);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    auto *node = &state_[where.base];
    for (size_t i = 0; i < where.steps.size(); ++i) {
      if (node->whole) {
        if (auto ok = explode(*node, at->types[i], where.steps[i]);
            !ok.has_value()) {
          return ok;
        }
      }
      const auto child = node->children.find(step_key(where.steps[i]));
      if (child == node->children.end()) {
        return {};
      }
      node = &child->second;
    }
    if (!node->whole) {
      if (node->variants.has_value() &&
          (is_it ? !node->variants->contains(variant)
                 : *node->variants == std::set<std::string>{variant})) {
        rule_out();
      }
      return {};
    }
    const auto layout = layout_of(at->types.back());
    if (!layout.has_value()) {
      return std::unexpected(layout.error());
    }
    auto possible = std::set<std::string>{};
    if (node->variants.has_value()) {
      possible = *node->variants;
    } else {
      for (const auto &each : (*layout)->variants) {
        possible.insert(each.name);
      }
    }
    if (is_it) {
      possible = possible.contains(variant) ? std::set<std::string>{variant}
                                            : std::set<std::string>{};
    } else {
      possible.erase(variant);
    }
    if (possible.empty()) {
      rule_out();
      return {};
    }
    node->variants = std::move(possible);
    return {};
  }

  [[nodiscard]] auto do_else() -> result {
    const auto top = innermost(region_kind::branch, "`else`");
    if (!top.has_value()) {
      return std::unexpected(top.error());
    }
    auto &reg = **top;
    if (reg.has_else) {
      return fail(verify_error_kind::bad_operation, "a second `else`");
    }
    reg.has_else = true;
    reg.then_end = current();
    reg.then_ruled_out = ruled_out_;
    resume(reg.entry);
    if (reg.known_side == std::optional<bool>{true}) {
      rule_out();
      return {};
    }
    if (reg.tested_flag.has_value()) {
      auto here = snapshot();
      flag_is_false(here, *reg.tested_flag, reg.flagged);
      restore(std::move(here));
    }
    if (reg.tested_place.has_value()) {
      return narrow(*reg.tested_place, reg.tested_variant, false);
    }
    return {};
  }

  [[nodiscard]] auto do_if_end() -> result {
    const auto top = innermost(region_kind::branch, "`end_if`");
    if (!top.has_value()) {
      return std::unexpected(top.error());
    }
    auto reg = std::move(**top);
    regions_.pop_back();
    if (!reg.has_else && reg.tested_flag.has_value()) {
      flag_is_false(reg.entry, *reg.tested_flag, reg.flagged);
    }
    // The side a known flag rules out adds nothing to the join.
    const auto skipped =
        !reg.has_else && reg.known_side == std::optional<bool>{true};
    const auto joined = reg.has_else ? join(reg.then_end, current())
                        : skipped    ? join(current(), maybe_flow{})
                                     : join(current(), maybe_flow{reg.entry});
    if (!joined.has_value()) {
      return std::unexpected(joined.error());
    }
    const auto ruled_out = ruled_out_ || reg.then_ruled_out;
    resume(*joined);
    if (!reachable_ && ruled_out) {
      rule_out(); // The side that can run has left.
    }
    return {};
  }

  /// A loop runs its body again from the top, so the state at the end of an
  /// iteration must be the state the loop was entered with. Storage that
  /// ended inside the body starts over on the next iteration.
  [[nodiscard]] auto do_loop_end() -> result {
    const auto top = innermost(region_kind::loop, "`end_loop`");
    if (!top.has_value()) {
      return std::unexpected(top.error());
    }
    auto reg = std::move(**top);
    regions_.pop_back();
    if (reachable_) {
      for (size_t i = 0; i < fn_.slots.size(); ++i) {
        if (dead_[i] && !reg.entry.dead[i]) {
          continue;
        }
        const auto type = fn_.slots[i].type;
        if (dead_[i] != reg.entry.dead[i] ||
            normalize(state_[i], type) != normalize(reg.entry.state[i], type) ||
            dropped_[i] != reg.entry.dropped[i] ||
            maybe_[i] != reg.entry.maybe[i]) {
          return fail(verify_error_kind::join_mismatch,
                      "s" + std::to_string(i) +
                          " is in a different state at the end of the loop "
                          "body than at its start");
        }
      }
    }
    resume(reg.exits);
    if (!reachable_ && reg.ruled_out_exit) {
      rule_out();
    }
    return {};
  }

  [[nodiscard]] auto do_block_end() -> result {
    const auto top = innermost(region_kind::block, "`end_block`");
    if (!top.has_value()) {
      return std::unexpected(top.error());
    }
    auto reg = std::move(**top);
    regions_.pop_back();
    const auto joined = join(current(), reg.exits);
    if (!joined.has_value()) {
      return std::unexpected(joined.error());
    }
    const auto ruled_out = ruled_out_ || reg.ruled_out_exit;
    resume(*joined);
    if (!reachable_ && ruled_out) {
      rule_out(); // Only paths that cannot run go on after the block.
    }
    return {};
  }

  [[nodiscard]] auto do_exit(const storage_op &op) -> result {
    if (auto *left = frame_at(op.depth); left != nullptr) {
      const auto joined = join(left->exits, current());
      if (!joined.has_value()) {
        return std::unexpected(joined.error());
      }
      left->exits = *joined;
      reachable_ = false;
      return {};
    }
    return fail(verify_error_kind::bad_operation,
                "`exit " + std::to_string(op.depth) +
                    "` names a loop or block that is not open");
  }

  /// A raw pointer is retyped freely (`ptr_cast`): every one has the same
  /// representation, so a copy between two of them changes only the type.
  [[nodiscard]] auto is_raw_pointer(type_id id) -> bool {
    return types().entry(types().strip_refinement(id)).kind ==
           semantic::type_kind::ptr_kind;
  }

  /// `ptr_cast` of a reference (ch. 38): a raw pointer to the place it
  /// borrows, which may write only when the reference may.
  [[nodiscard]] auto reference_to_pointer(type_id from, type_id to) -> bool {
    const auto &source = types().entry(types().strip_refinement(from));
    const auto &target = types().entry(types().strip_refinement(to));
    return source.kind == semantic::type_kind::ref_kind &&
           target.kind == semantic::type_kind::ptr_kind &&
           (source.is_mut || !target.is_mut);
  }

  [[nodiscard]] auto do_compute(const storage_op &op) -> result {
    const auto at = resolve(op.dest);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    const auto cls = classify_value(env_.layouts, op.dest.type);
    if (!cls.has_value()) {
      return fail(verify_error_kind::layout_failed, cls.error().message);
    }
    if (cls->cls != pass_class::scalar && cls->cls != pass_class::address) {
      return fail(verify_error_kind::type_mismatch,
                  "compute writes a scalar or an address, not " +
                      name_of(op.dest.type));
    }
    const auto expected_operands =
        op.computation == compute_kind::constant ? 0U
        : op.computation == compute_kind::binary ||
                op.computation == compute_kind::pointer_offset ||
                op.computation == compute_kind::checked_index ||
                op.computation == compute_kind::checked_end
            ? 2U
            : 1U;
    if (op.operands.size() != expected_operands) {
      return fail(verify_error_kind::bad_operation,
                  "compute has " + std::to_string(op.operands.size()) +
                      " operands, expected " +
                      std::to_string(expected_operands));
    }
    for (const auto &value : op.operands) {
      if (auto ok = check_operand(value); !ok.has_value()) {
        return ok;
      }
    }
    if (op.computation == compute_kind::copy &&
        !same_type(op.operands[0].type, op.dest.type) &&
        !(is_raw_pointer(op.operands[0].type) &&
          is_raw_pointer(op.dest.type)) &&
        !reference_to_pointer(op.operands[0].type, op.dest.type)) {
      return fail(verify_error_kind::type_mismatch,
                  "a copy joins " + name_of(op.operands[0].type) + " and " +
                      name_of(op.dest.type));
    }
    if (op.computation == compute_kind::pointer_offset) {
      if (!is_raw_pointer(op.operands[0].type) ||
          !is_raw_pointer(op.dest.type)) {
        return fail(verify_error_kind::type_mismatch,
                    "an offset advances a raw pointer and gives one, not " +
                        name_of(op.operands[0].type) + " to " +
                        name_of(op.dest.type));
      }
      // The stride is the size of what the result points at, so an offset of
      // n lands on element n and not inside the one before it.
      const auto element =
          types().entry(types().strip_refinement(op.dest.type)).result;
      const auto size = env_.layouts.size_of(element);
      if (!size.has_value()) {
        return fail(verify_error_kind::layout_failed, size.error().message);
      }
      if (op.stride != *size) {
        return fail(verify_error_kind::type_mismatch,
                    "an offset steps " + std::to_string(op.stride) +
                        " bytes at a time over " + name_of(element) +
                        ", which is " + std::to_string(*size) + " bytes");
      }
    }
    if ((op.computation == compute_kind::checked_index ||
         op.computation == compute_kind::checked_end) &&
        !(is_builtin(op.dest.type, "usize") &&
          is_builtin(op.operands[0].type, "usize") &&
          is_builtin(op.operands[1].type, "usize"))) {
      return fail(verify_error_kind::type_mismatch,
                  "a bounds check compares `usize` values, not " +
                      name_of(op.operands[0].type) + " and " +
                      name_of(op.operands[1].type));
    }
    if (auto ok = require_writable(op.dest, *at); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *at);
    return {};
  }

  /// A string literal initializes a `str` descriptor whole.
  [[nodiscard]] auto do_string_literal(const storage_op &op) -> result {
    const auto at = resolve(op.dest);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    const auto &entry = types().entry(types().strip_refinement(op.dest.type));
    if (entry.kind != semantic::type_kind::builtin_kind ||
        entry.name != "str") {
      return fail(verify_error_kind::type_mismatch,
                  "a string literal writes a `str`, not " +
                      name_of(op.dest.type));
    }
    if (auto ok = require_writable(op.dest, *at); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *at);
    return {};
  }

  [[nodiscard]] auto do_init_empty(const storage_op &op) -> result {
    const auto at = resolve(op.dest);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    const auto layout = layout_of(op.dest.type);
    if (!layout.has_value()) {
      return std::unexpected(layout.error());
    }
    if (!(*layout)->is_zero_sized()) {
      return fail(verify_error_kind::type_mismatch, "init_empty on " +
                                                        name_of(op.dest.type) +
                                                        ", which has bytes");
    }
    if (auto ok = require_writable(op.dest, *at); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *at);
    return {};
  }

  /// Zeroing an `uninit` buffer writes it: its bytes promise no value, so
  /// any bytes are a whole one. No other type may be made this way.
  [[nodiscard]] auto do_zero_fill(const storage_op &op) -> result {
    const auto at = resolve(op.dest);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    const auto &entry = env_.facts.types().entry(
        env_.facts.types().strip_refinement(op.dest.type));
    if (entry.kind != semantic::type_kind::builtin_generic_kind ||
        entry.name != "uninit") {
      return fail(verify_error_kind::type_mismatch,
                  "zero on " + name_of(op.dest.type) +
                      ", which is not an `uninit` buffer");
    }
    if (auto ok = require_writable(op.dest, *at); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *at);
    return {};
  }

  [[nodiscard]] auto do_transfer(const storage_op &op) -> result {
    const auto moving = op.kind == op_kind::move_into;
    const auto from = resolve(op.source);
    if (!from.has_value()) {
      return std::unexpected(from.error());
    }
    const auto to = resolve(op.dest);
    if (!to.has_value()) {
      return std::unexpected(to.error());
    }
    if (!same_bytes(op.source.type, op.dest.type)) {
      return fail(verify_error_kind::type_mismatch,
                  std::string{moving ? "move" : "copy"} + " joins " +
                      name_of(op.source.type) + " and " +
                      name_of(op.dest.type));
    }
    if (overlaps(op.source, op.dest)) {
      return fail(verify_error_kind::overlapping_transfer,
                  "source and destination share bytes");
    }
    if (auto ok = require_init(op.source, *from); !ok.has_value()) {
      return ok;
    }
    if (moving) {
      if (from->through_deref && !from->through_raw) {
        return fail(verify_error_kind::move_from_reference,
                    "cannot move " + name_of(op.source.type) +
                        " out of a reference");
      }
      if (from->captured && !from->through_deref) {
        return fail(verify_error_kind::move_from_reference,
                    "cannot move " + name_of(op.source.type) +
                        " out of a closure's environment");
      }
      if (fn_.slots[op.source.base].cls == storage_class::global &&
          !from->through_deref) {
        return fail(verify_error_kind::move_from_reference,
                    "cannot move " + name_of(op.source.type) +
                        " out of a static, which every function shares");
      }
    } else if (op.shallow) {
      if (!from->through_deref || from->through_raw ||
          fn_.slots[op.dest.base].cls != storage_class::outgoing_argument ||
          !op.dest.steps.empty()) {
        return fail(verify_error_kind::bad_operation,
                    "a shallow copy reads through a reference into an "
                    "outgoing argument");
      }
    } else if (!env_.is_copy(op.source.type) &&
               env_.needs_drop(op.source.type)) {
      // A name bound ahead of a guard is a copy of a part that needs no drop,
      // whether or not the language lets the program copy it.
      return fail(verify_error_kind::not_copy,
                  name_of(op.source.type) +
                      " is moved, not copied; use a move or an explicit clone");
    }
    if (auto ok = require_writable(op.dest, *to); !ok.has_value()) {
      return ok;
    }
    if (moving) {
      if (auto ok = invalidate(op.source, *from, from->tracked);
          !ok.has_value()) {
        return ok;
      }
    }
    commit_write(op.dest, *to);
    return {};
  }

  /// Copies an array's written element 0 over the rest of it, which leaves the
  /// whole array written. Element 0 is the only source that can be correct:
  /// any other place is a different value, or one the copies would overwrite.
  [[nodiscard]] auto do_replicate(const storage_op &op) -> result {
    const auto from = resolve(op.source);
    if (!from.has_value()) {
      return std::unexpected(from.error());
    }
    const auto to = resolve(op.dest);
    if (!to.has_value()) {
      return std::unexpected(to.error());
    }
    const auto layout = layout_of(op.dest.type);
    if (!layout.has_value()) {
      return std::unexpected(layout.error());
    }
    if ((*layout)->kind != runtime::value_layout_kind::array ||
        (*layout)->count == 0) {
      return fail(verify_error_kind::type_mismatch,
                  "replicate fills an array of at least one element, not " +
                      name_of(op.dest.type));
    }
    const auto &steps = op.source.steps;
    const auto is_first =
        op.source.base == op.dest.base &&
        steps.size() == op.dest.steps.size() + 1 &&
        std::equal(op.dest.steps.begin(), op.dest.steps.end(), steps.begin()) &&
        steps.back().kind == projection_kind::element &&
        steps.back().index == 0;
    if (!is_first) {
      return fail(verify_error_kind::bad_operation,
                  "replicate copies element 0 of the array it fills, not " +
                      describe(op.source, from->tracked));
    }
    if (!env_.is_copy(op.source.type)) {
      return fail(verify_error_kind::not_copy,
                  name_of(op.source.type) +
                      " is moved, not copied, so it cannot fill an array");
    }
    if (auto ok = require_init(op.source, *from); !ok.has_value()) {
      return ok;
    }
    if (!to->through_deref && above_dropped(op.dest, to->tracked)) {
      return fail(verify_error_kind::use_after_drop,
                  describe(op.dest, to->tracked) +
                      " is written inside a value whose drop ran");
    }
    commit_write(op.dest, *to);
    return {};
  }

  /// Reads the tag of an initialized sum into a scalar. The sum stays as it is.
  [[nodiscard]] auto do_test_variant(const storage_op &op) -> result {
    const auto from = resolve(op.source);
    if (!from.has_value()) {
      return std::unexpected(from.error());
    }
    const auto to = resolve(op.dest);
    if (!to.has_value()) {
      return std::unexpected(to.error());
    }
    const auto layout = layout_of(op.source.type);
    if (!layout.has_value()) {
      return std::unexpected(layout.error());
    }
    if ((*layout)->kind != runtime::value_layout_kind::sum) {
      return fail(verify_error_kind::type_mismatch,
                  name_of(op.source.type) + " is not a sum");
    }
    if ((*layout)->find_variant(op.variant) == nullptr) {
      return fail(verify_error_kind::bad_place, name_of(op.source.type) +
                                                    " has no variant `" +
                                                    op.variant + "`");
    }
    const auto cls = classify_value(env_.layouts, op.dest.type);
    if (!cls.has_value()) {
      return fail(verify_error_kind::layout_failed, cls.error().message);
    }
    if (cls->cls != pass_class::scalar) {
      return fail(verify_error_kind::type_mismatch,
                  "a variant test gives a scalar, not " +
                      name_of(op.dest.type));
    }
    if (!tag_known(op.source, *from)) {
      if (auto ok = require_init(op.source, *from, /*allow_dropped=*/true);
          !ok.has_value()) {
        return ok;
      }
    }
    // The drop of a value runs before those of its fields, which read the tag
    // of a field that is a sum.
    if (part_dropped(op.source, from->tracked)) {
      return fail(verify_error_kind::use_after_drop,
                  describe(op.source, from->tracked) +
                      " is used after its drop ran");
    }
    if (auto ok = require_writable(op.dest, *to); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *to);
    return {};
  }

  /// Whether the sum at `where` has a tag that can be read. A whole sum does,
  /// and so does one that a nested test split or a payload move left, as long
  /// as an `if` showed which variant it holds: the tag stays in place when
  /// parts of the payload leave.
  [[nodiscard]] auto tag_known(const place &where,
                               const resolved_place &at) const -> bool {
    const auto *node = &state_[where.base];
    for (size_t i = 0; i < at.tracked; ++i) {
      if (node->whole) {
        return true;
      }
      const auto child = node->children.find(step_key(where.steps[i]));
      if (child == node->children.end()) {
        return false;
      }
      node = &child->second;
    }
    return node->whole || node->variants.has_value();
  }

  /// The state of the value at `where`: null when it holds nothing, and the
  /// whole value around it when that was never split.
  [[nodiscard]] auto node_at(const place &where, size_t count) const
      -> const init_node * {
    const auto *node = &state_[where.base];
    for (size_t i = 0; i < count && !node->whole; ++i) {
      const auto child = node->children.find(step_key(where.steps[i]));
      if (child == node->children.end()) {
        return nullptr;
      }
      node = &child->second;
    }
    return node;
  }

  /// The sum at `op.dest`, which the function builds in its own storage.
  [[nodiscard]] auto resolve_built_sum(const storage_op &op)
      -> std::expected<resolved_place, verify_error> {
    auto at = resolve(op.dest);
    if (!at.has_value()) {
      return at;
    }
    if (at->through_deref) {
      return fail(verify_error_kind::bad_operation,
                  "a sum is built in its own storage, not behind a reference");
    }
    const auto layout = layout_of(op.dest.type);
    if (!layout.has_value()) {
      return std::unexpected(layout.error());
    }
    if ((*layout)->kind != runtime::value_layout_kind::sum) {
      return fail(verify_error_kind::type_mismatch,
                  name_of(op.dest.type) + " is not a sum");
    }
    if ((*layout)->find_variant(op.variant) == nullptr) {
      return fail(verify_error_kind::bad_place, name_of(op.dest.type) +
                                                    " has no variant `" +
                                                    op.variant + "`");
    }
    return at;
  }

  /// A new value starts in a sum that owes no drop. From here on the sum holds
  /// only the payloads written into it, until it is published.
  [[nodiscard]] auto do_begin(const storage_op &op) -> result {
    const auto at = resolve_built_sum(op);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    if (const auto owed = owed_drop(op.dest, at->tracked); owed.has_value()) {
      return fail(verify_error_kind::leaked_value,
                  *owed + " still owes its drop when a new `" + op.variant +
                      "` is started over it");
    }
    if (above_dropped(op.dest, at->tracked)) {
      return fail(verify_error_kind::use_after_drop,
                  describe(op.dest, at->tracked) +
                      " is written inside a value whose drop ran");
    }
    forget_drops(op.dest, at->tracked);
    return invalidate(op.dest, *at, at->tracked);
  }

  [[nodiscard]] auto do_publish(const storage_op &op) -> result {
    const auto at = resolve_built_sum(op);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    const auto layout = layout_of(op.dest.type);
    if (!layout.has_value()) {
      return std::unexpected(layout.error());
    }
    const auto *variant = (*layout)->find_variant(op.variant);
    const auto *node = node_at(op.dest, at->tracked);
    if (node != nullptr && node->whole) {
      return fail(verify_error_kind::already_initialized,
                  "the sum's variant is already published");
    }
    for (size_t i = 0; i < variant->payload.size(); ++i) {
      const auto child =
          node == nullptr ? std::map<std::string, init_node>::const_iterator{}
                          : node->children.find(payload_key(op.variant, i));
      if (node == nullptr || child == node->children.end() ||
          !covered(child->second, variant->payload[i].type)) {
        return fail(verify_error_kind::incomplete_variant,
                    "payload slot " + std::to_string(i) + " of `" + op.variant +
                        "` is not initialized when the variant is published");
      }
    }
    if (node != nullptr && node->children.size() != variant->payload.size()) {
      return fail(verify_error_kind::incomplete_variant,
                  "payload of another variant is still present");
    }
    mark_init(op.dest, at->tracked);
    return {};
  }

  [[nodiscard]] auto do_drop(const storage_op &op) -> result {
    const auto at = resolve(op.dest);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    if (auto ok = require_init(op.dest, *at, true); !ok.has_value()) {
      return ok;
    }
    if (at->through_deref) {
      return {}; // The referent's owner tracks what it holds.
    }
    forget_drops(op.dest, at->tracked);
    return invalidate(op.dest, *at, at->tracked);
  }

  /// A synthesized `drop` call: its one argument borrows a value this
  /// function owns, and the call runs that value's own drop once. The value
  /// stays in place, because its droppable fields are dropped by later calls.
  [[nodiscard]] auto check_drop_call(const storage_op &op) -> result {
    if (!op.callee.is_direct() || op.args.size() != 1 ||
        op.args[0].cls != pass_class::address ||
        op.args[0].value.kind != operand_kind::address_of) {
      return fail(verify_error_kind::bad_argument,
                  "a drop call takes the address of one value");
    }
    const auto &target = op.args[0].value.where;
    const auto at = resolve(target);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    if (at->through_raw) {
      return {}; // Raw memory: the program says what it holds.
    }
    if (at->through_deref) {
      // `*r = v` through a `&mut`: the old value is dropped in place and the
      // new one written over it before anything else happens, so the owner
      // still holds a value.
      if (behind_mut_reference(*at) && replaced_next(target)) {
        return {};
      }
      return fail(verify_error_kind::move_from_reference,
                  "a drop of bytes behind a reference; their owner drops them");
    }
    if (auto ok = require_init(target, *at, true); !ok.has_value()) {
      return ok;
    }
    const auto *plan = env_.drop_plan(target.type);
    if (plan == nullptr || !plan->own_drop.has_value()) {
      return fail(verify_error_kind::bad_operation,
                  name_of(target.type) + " has no drop of its own to call");
    }
    const auto path = path_key(target, at->tracked);
    if (!dropped_[target.base].insert(path).second) {
      return fail(verify_error_kind::double_drop,
                  describe(target, at->tracked) + " is dropped twice");
    }
    return {};
  }

  /// Whether the first dereference on the way to `at` is of a `&mut`.
  [[nodiscard]] auto behind_mut_reference(const resolved_place &at) const
      -> bool {
    if (at.tracked >= at.types.size()) {
      return false;
    }
    const auto &entry =
        types().entry(types().strip_refinement(at.types[at.tracked]));
    return entry.kind == semantic::type_kind::ref_kind && entry.is_mut;
  }

  /// Whether the next operation gives up the value at `target`, as the address
  /// of an array whose elements are about to be dropped is taken.
  [[nodiscard]] auto forgotten_next(const place &target) const -> bool {
    if (op_index_ + 1 >= fn_.ops.size()) {
      return false;
    }
    const auto &next = fn_.ops[op_index_ + 1];
    return next.kind == op_kind::forget && next.dest.base == target.base &&
           next.dest.steps == target.steps;
  }

  /// Whether the next operations write a new value over `target`: after the
  /// drop calls of its other parts and the ends of temporaries, the first
  /// other operation writes all of `target`, or a value `target` is part of.
  /// The drops of a sum's payload sit in the `if` that tested its variant
  /// (`self.cur = @none` over `@some(inner)`), so the scan leaves enclosing
  /// `if`s, skipping each `else` branch the path does not take.
  [[nodiscard]] auto replaced_next(const place &target) const -> bool {
    const auto prefix_of = [](const place &outer, const place &inner) -> bool {
      return outer.base == inner.base &&
             inner.steps.size() >= outer.steps.size() &&
             std::equal(outer.steps.begin(), outer.steps.end(),
                        inner.steps.begin());
    };
    for (auto j = op_index_ + 1; j < fn_.ops.size(); ++j) {
      const auto &next = fn_.ops[j];
      if (next.kind == op_kind::storage_dead || next.kind == op_kind::if_end) {
        continue;
      }
      if (next.kind == op_kind::else_begin) {
        // The `then` side ends here: go on after this `if`'s end.
        auto depth = std::size_t{0};
        for (++j; j < fn_.ops.size(); ++j) {
          if (fn_.ops[j].kind == op_kind::if_begin) {
            ++depth;
          } else if (fn_.ops[j].kind == op_kind::if_end) {
            if (depth == 0) {
              break;
            }
            --depth;
          }
        }
        continue;
      }
      if (next.kind == op_kind::call_into && next.is_drop &&
          next.args.size() == 1 &&
          prefix_of(target, next.args[0].value.where)) {
        continue;
      }
      switch (next.kind) {
      case op_kind::move_into:
      case op_kind::copy_into:
      case op_kind::compute:
      case op_kind::call_into:
      case op_kind::init_empty:
        return prefix_of(next.dest, target) &&
               next.dest.steps.size() <= target.steps.size();
      default:
        return false;
      }
    }
    return false;
  }

  /// The function a direct call names, when its module is known here: this
  /// module when the call names no other, else the named module of the
  /// program. Null when it cannot be found (an intrinsic, or a module not
  /// given).
  [[nodiscard]] auto find_callee(const call_target &callee) const
      -> const storage_function * {
    if (callees_ == nullptr) {
      return nullptr;
    }
    if (!callee.owner_module.has_value() ||
        *callee.owner_module == callees_->name) {
      return callees_->find(callee.name);
    }
    for (const auto *module : options_.program) {
      if (module->name == *callee.owner_module) {
        return module->find(callee.name);
      }
    }
    return nullptr;
  }

  [[nodiscard]] auto do_call(const storage_op &op) -> result {
    const auto &sig = op.signature;
    if (sig.params.size() != op.args.size()) {
      return fail(verify_error_kind::bad_argument,
                  "call passes " + std::to_string(op.args.size()) +
                      " arguments to a signature of " +
                      std::to_string(sig.params.size()));
    }
    if (op.callee.host) {
      // Answered by the host running compile-time code; nothing to look up.
    } else if (op.callee.is_direct()) {
      // The callee is looked up in the module that owns it: this one when
      // the call names no other, since modules may share a function's name.
      const auto *target = find_callee(op.callee);
      if (target != nullptr && !target->signature.agrees_with(sig)) {
        return fail(verify_error_kind::signature_mismatch,
                    "the call to `" + op.callee.name + "` is " +
                        format_signature(sig) + " but the function is " +
                        format_signature(target->signature));
      }
    } else {
      const auto &callable = *op.callee.callable;
      const auto at = resolve(callable);
      if (!at.has_value()) {
        return std::unexpected(at.error());
      }
      if (auto ok = require_init(callable, *at); !ok.has_value()) {
        return ok;
      }
      const auto indirect =
          classify_fn_type(env_.layouts, types(), callable.type);
      if (!indirect.has_value()) {
        return fail(verify_error_kind::signature_mismatch,
                    indirect.error().message);
      }
      if (!indirect->agrees_with(sig)) {
        return fail(verify_error_kind::signature_mismatch,
                    "the call is " + format_signature(sig) +
                        " but the function value is " +
                        format_signature(*indirect));
      }
    }
    const auto dest = resolve(op.dest);
    if (!dest.has_value()) {
      return std::unexpected(dest.error());
    }
    if (!same_type(op.dest.type, sig.result.type)) {
      return fail(verify_error_kind::type_mismatch,
                  "the call returns " + name_of(sig.result.type) +
                      " but its destination is " + name_of(op.dest.type));
    }
    if (op.is_drop) {
      if (auto ok = check_drop_call(op); !ok.has_value()) {
        return ok;
      }
    }
    auto used = std::unordered_set<storage_id>{};
    for (size_t i = 0; i < op.args.size(); ++i) {
      const auto &arg = op.args[i];
      if (arg.source_index != i || arg.cls != sig.params[i].cls) {
        return fail(verify_error_kind::bad_argument,
                    "argument " + std::to_string(i) +
                        " does not match the signature");
      }
      if (arg.cls == pass_class::zero_sized) {
        // No bytes are passed. A value that needs a drop names the slot it
        // moves out of, into the callee that drops it.
        if (arg.slot.base != k_invalid_storage) {
          const auto at = resolve(arg.slot);
          if (!at.has_value()) {
            return std::unexpected(at.error());
          }
          if (!same_type(arg.slot.type, sig.params[i].type)) {
            return fail(verify_error_kind::bad_argument,
                        "argument " + std::to_string(i) +
                            " moves a value of another type");
          }
          if (auto ok = require_init(arg.slot, *at); !ok.has_value()) {
            return ok;
          }
          if (auto ok = invalidate(arg.slot, *at, at->tracked);
              !ok.has_value()) {
            return ok;
          }
        }
        continue;
      }
      if (is_indirect(arg.cls)) {
        const auto at = resolve(arg.slot);
        if (!at.has_value()) {
          return std::unexpected(at.error());
        }
        if (fn_.slots[arg.slot.base].cls != storage_class::outgoing_argument ||
            !arg.slot.steps.empty() || !used.insert(arg.slot.base).second ||
            !same_type(arg.slot.type, sig.params[i].type)) {
          return fail(verify_error_kind::bad_argument,
                      "argument " + std::to_string(i) +
                          " must be its own outgoing slot of its type");
        }
        if (auto ok = require_init(arg.slot, *at); !ok.has_value()) {
          return ok;
        }
        if (auto ok = invalidate(arg.slot, *at, at->tracked); !ok.has_value()) {
          return ok;
        }
        continue;
      }
      if (!op.is_drop) { // `check_drop_call` read the borrowed value.
        if (auto ok = check_operand(arg.value); !ok.has_value()) {
          return ok;
        }
      }
      const auto cls = classify_value(env_.layouts, arg.value.type);
      if (!cls.has_value() || cls->cls != arg.cls) {
        return fail(verify_error_kind::bad_argument,
                    "argument " + std::to_string(i) + " is not a " +
                        pass_class_name(arg.cls));
      }
      // A callee that builds its result in caller storage writes it while it
      // runs, so a borrow of that storage would see it half built. A result
      // returned in a register is written after the call and cannot clash.
      if (sig.returns_through_address() &&
          arg.value.kind == operand_kind::address_of &&
          overlaps(arg.value.where, op.dest)) {
        return fail(verify_error_kind::result_aliases_argument,
                    "the result is built in s" + std::to_string(op.dest.base) +
                        ", which an argument borrows");
      }
    }
    if (auto ok = require_writable(op.dest, *dest); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *dest);
    return {};
  }

  /// Builds a `fn` value in `dest`. The body and drop glue are functions of the
  /// module that take the environment first; every captured variable is filled
  /// into the environment block at an offset that suits its type.
  [[nodiscard]] auto do_make_closure(const storage_op &op) -> result {
    const auto dest = resolve(op.dest);
    if (!dest.has_value()) {
      return std::unexpected(dest.error());
    }
    if (dest->through_deref ||
        types().entry(types().strip_refinement(op.dest.type)).kind !=
            semantic::type_kind::fn_kind) {
      return fail(
          verify_error_kind::type_mismatch,
          "a closure is built in a `fn` value of its own storage, not " +
              name_of(op.dest.type));
    }
    if (callees_ != nullptr) {
      const auto indirect =
          classify_fn_type(env_.layouts, types(), op.dest.type);
      if (!indirect.has_value()) {
        return fail(verify_error_kind::signature_mismatch,
                    indirect.error().message);
      }
      const auto *entry = callees_->find(op.entry);
      if (entry == nullptr || !entry->signature.takes_environment ||
          !entry->signature.agrees_with(*indirect)) {
        return fail(verify_error_kind::signature_mismatch,
                    "`" + op.entry + "` is not a closure body of " +
                        name_of(op.dest.type));
      }
      if (!op.glue.empty()) {
        const auto *glue = callees_->find(op.glue);
        if (glue == nullptr || !glue->signature.takes_environment ||
            !glue->signature.params.empty() ||
            glue->signature.result.cls != pass_class::zero_sized) {
          return fail(verify_error_kind::signature_mismatch,
                      "`" + op.glue +
                          "` is not drop glue taking only an environment");
        }
      }
    }
    if (op.env_size != 0 && op.glue.empty()) {
      return fail(verify_error_kind::bad_operation,
                  "a closure with an environment block has no drop glue to "
                  "free it");
    }
    // An empty environment holds only zero-sized values: its captures are
    // the ones it takes ownership of, which its glue drops.
    if (op.env_size == 0 &&
        std::ranges::any_of(op.captures, [&](const closure_capture &c) {
          return c.kind != capture_kind::move;
        })) {
      return fail(verify_error_kind::bad_operation,
                  "a closure with an empty environment captures only the "
                  "zero-sized values it owns");
    }
    if (op.env_size == 0 && !op.captures.empty() && op.glue.empty()) {
      return fail(verify_error_kind::bad_operation,
                  "a closure that owns zero-sized values has no drop glue to "
                  "drop them");
    }
    if (auto ok = check_captures(op); !ok.has_value()) {
      return ok;
    }
    if (auto ok = require_writable(op.dest, *dest); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *dest);
    return {};
  }

  /// Checks that each capture fits the block `op` fills, and that moving one in
  /// is allowed, then applies the moves.
  [[nodiscard]] auto check_captures(const storage_op &op) -> result {
    for (const auto &capture : op.captures) {
      const auto at = resolve(capture.source);
      if (!at.has_value()) {
        return std::unexpected(at.error());
      }
      const auto layout = layout_of(capture.source.type);
      if (!layout.has_value()) {
        return std::unexpected(layout.error());
      }
      const auto size = capture.kind == capture_kind::reference
                            ? runtime::k_word_size
                            : (*layout)->size;
      const auto align = capture.kind == capture_kind::reference
                             ? runtime::k_word_size
                             : (*layout)->align;
      if (capture.offset % align != 0 || capture.offset + size > op.env_size ||
          align > op.env_align) {
        return fail(verify_error_kind::bad_operation,
                    "a capture of " + name_of(capture.source.type) + " at " +
                        std::to_string(capture.offset) +
                        " does not fit the environment of " +
                        std::to_string(op.env_size) + " bytes");
      }
      if (capture.kind == capture_kind::reference) {
        continue; // Only the variable's address is taken; the owner keeps it.
      }
      if (auto ok = require_init(capture.source, *at); !ok.has_value()) {
        return ok;
      }
      if (capture.kind == capture_kind::move) {
        if (at->through_deref && !at->through_raw) {
          return fail(verify_error_kind::move_from_reference,
                      "cannot move " + name_of(capture.source.type) +
                          " out of a reference into a closure");
        }
        if (at->captured) {
          return fail(verify_error_kind::move_from_reference,
                      "cannot move a captured value into another closure");
        }
        if (!at->through_deref) {
          if (auto ok = invalidate(capture.source, *at, at->tracked);
              !ok.has_value()) {
            return ok;
          }
        }
      }
    }
    return {};
  }

  // ------------------------------------------------------------------
  //  Generators
  // ------------------------------------------------------------------

  /// Which kind of coroutine handle `type` is. A task is a coroutine that
  /// yields its result once.
  enum class handle_kind : uint8_t { generator, task };

  [[nodiscard]] auto handle_kind_of(type_id type) const
      -> std::optional<handle_kind> {
    const auto &entry = types().entry(types().strip_refinement(type));
    if (entry.kind != semantic::type_kind::builtin_generic_kind ||
        entry.args.empty()) {
      return std::nullopt;
    }
    if (entry.name == "generator") {
      return handle_kind::generator;
    }
    if (entry.name == "task" && entry.args.size() >= 2) {
      return handle_kind::task;
    }
    return std::nullopt;
  }

  /// Whether `item` is what the coroutine `handle` hands over: a generator's
  /// element, or a task's value (`result[value, error]` for a fallible one).
  [[nodiscard]] auto item_matches(type_id handle, type_id item) const -> bool {
    const auto &entry = types().entry(types().strip_refinement(handle));
    if (entry.name == "generator") {
      return same_type(entry.args[0], item);
    }
    if (types().entry(entry.args[1]).name == "never") {
      return same_type(entry.args[0], item);
    }
    const auto &given = types().entry(types().strip_refinement(item));
    return given.kind == semantic::type_kind::builtin_generic_kind &&
           given.name == "result" && given.args.size() == 2 &&
           same_type(given.args[0], entry.args[0]) &&
           same_type(given.args[1], entry.args[1]);
  }

  /// A coroutine handle that is initialized and read in place. `generators`
  /// and `tasks` say which sorts of handle the operation accepts; the
  /// handle's type comes back.
  [[nodiscard]] auto require_handle(const place &where, const char *what,
                                    bool generators, bool tasks)
      -> std::expected<type_id, verify_error> {
    const auto at = resolve(where);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    const auto kind = handle_kind_of(where.type);
    if (!kind.has_value() ||
        (*kind == handle_kind::generator ? !generators : !tasks)) {
      return fail(verify_error_kind::type_mismatch,
                  std::string{what} + " needs " +
                      (generators && tasks ? "a generator or a task"
                       : generators        ? "a generator"
                                           : "a task") +
                      ", not " + name_of(where.type));
    }
    if (auto ok = require_init(where, *at); !ok.has_value()) {
      return std::unexpected(ok.error());
    }
    return where.type;
  }

  /// A scalar `dest` of `expected` that the operation then writes.
  [[nodiscard]] auto write_scalar(const place &dest, const char *what,
                                  size_t size) -> result {
    const auto at = resolve(dest);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    const auto cls = classify_value(env_.layouts, dest.type);
    if (!cls.has_value()) {
      return fail(verify_error_kind::layout_failed, cls.error().message);
    }
    if (cls->cls != pass_class::scalar || cls->size != size) {
      return fail(verify_error_kind::type_mismatch,
                  std::string{what} + " gives a " + std::to_string(size) +
                      "-byte scalar, not " + name_of(dest.type));
    }
    if (auto ok = require_writable(dest, *at); !ok.has_value()) {
      return ok;
    }
    commit_write(dest, *at);
    return {};
  }

  [[nodiscard]] auto require_step(const char *what) -> result {
    if (!fn_.coroutine_step) {
      return fail(verify_error_kind::bad_operation,
                  std::string{what} +
                      " belongs to a generator's step function");
    }
    return {};
  }

  [[nodiscard]] auto do_make_generator(const storage_op &op) -> result {
    const auto dest = resolve(op.dest);
    if (!dest.has_value()) {
      return std::unexpected(dest.error());
    }
    if (dest->through_deref || !handle_kind_of(op.dest.type).has_value()) {
      return fail(verify_error_kind::type_mismatch,
                  "a coroutine is built in a generator or task of its own "
                  "storage, not " +
                      name_of(op.dest.type));
    }
    if (callees_ != nullptr) {
      const auto *entry = callees_->find(op.entry);
      if (entry == nullptr || !entry->coroutine_step) {
        return fail(verify_error_kind::signature_mismatch,
                    "`" + op.entry + "` is not a generator step");
      }
    }
    // An empty state block holds only zero-sized values: its captures are
    // the ones the step takes ownership of.
    if (op.env_size == 0 &&
        std::ranges::any_of(op.captures, [&](const closure_capture &c) {
          return c.kind != capture_kind::move;
        })) {
      return fail(verify_error_kind::bad_operation,
                  "a generator with an empty state block captures only the "
                  "zero-sized values it owns");
    }
    if (auto ok = check_captures(op); !ok.has_value()) {
      return ok;
    }
    if (auto ok = require_writable(op.dest, *dest); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *dest);
    return {};
  }

  [[nodiscard]] auto do_generator_resume(const storage_op &op) -> result {
    if (auto handle = require_handle(op.source, "resume", true, false);
        !handle.has_value()) {
      return std::unexpected(handle.error());
    }
    return write_scalar(op.dest, "resume", runtime::k_word_size);
  }

  [[nodiscard]] auto do_generator_take(const storage_op &op) -> result {
    const auto handle = require_handle(op.source, "take", true, true);
    if (!handle.has_value()) {
      return std::unexpected(handle.error());
    }
    if (!item_matches(*handle, op.dest.type)) {
      return fail(verify_error_kind::type_mismatch,
                  name_of(*handle) + " yields no " + name_of(op.dest.type));
    }
    if (op.shallow && !env_.is_copy(op.dest.type)) {
      return fail(verify_error_kind::bad_operation,
                  "a read that leaves " + name_of(op.dest.type) +
                      " in its coroutine would give it a second owner");
    }
    const auto to = resolve(op.dest);
    if (!to.has_value()) {
      return std::unexpected(to.error());
    }
    if (auto ok = require_writable(op.dest, *to); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *to);
    return {};
  }

  [[nodiscard]] auto do_coroutine_dispatch(const storage_op &op) -> result {
    if (auto ok = require_step("a dispatch"); !ok.has_value()) {
      return ok;
    }
    if (op_index_ != 0) {
      return fail(verify_error_kind::bad_operation,
                  "the dispatch is the first operation of a step");
    }
    const auto at = resolve(op.source);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    if (auto ok = require_init(op.source, *at); !ok.has_value()) {
      return ok;
    }
    dispatch_points_ = op.depth;
    return {};
  }

  /// A resume point of a step: one of the dispatch's, placed once.
  [[nodiscard]] auto place_suspension_point(const storage_op &op) -> result {
    if (!dispatch_points_.has_value() || op.depth == 0 ||
        op.depth > *dispatch_points_) {
      return fail(verify_error_kind::bad_operation,
                  "suspension point " + std::to_string(op.depth) +
                      " is not one of the dispatch's " +
                      std::to_string(dispatch_points_.value_or(0)));
    }
    const auto [seen, fresh] = suspensions_.emplace(op.depth, op_index_);
    if (!fresh && seen->second != op_index_) {
      return fail(verify_error_kind::bad_operation,
                  "suspension point " + std::to_string(op.depth) +
                      " is placed twice");
    }
    return {};
  }

  /// `await`: the step's own coroutine is a task, and it waits for another.
  [[nodiscard]] auto do_coroutine_await(const storage_op &op) -> result {
    if (auto ok = require_step("an await"); !ok.has_value()) {
      return ok;
    }
    if (auto ok = place_suspension_point(op); !ok.has_value()) {
      return ok;
    }
    if (auto self = require_handle(op.dest, "an await", false, true);
        !self.has_value()) {
      return std::unexpected(self.error());
    }
    if (op.waits == wait_mode::reschedule) {
      return {};
    }
    if (op.waits == wait_mode::crew) {
      return require_crew(op.source, "an await");
    }
    if (op.waits != wait_mode::one) {
      return require_task_group(op.source, "an await");
    }
    if (auto awaited = require_handle(op.source, "an await", false, true);
        !awaited.has_value()) {
      return std::unexpected(awaited.error());
    }
    return {};
  }

  /// `await par` / `await race` outside a task: the thread waits.
  [[nodiscard]] auto do_task_block_on_group(const storage_op &op) -> result {
    if (fn_.coroutine_step) {
      return fail(verify_error_kind::bad_operation,
                  "a step waits for a group with an await, not by blocking");
    }
    if (op.waits == wait_mode::one) {
      return fail(verify_error_kind::bad_operation,
                  "blocking on a group needs `all` or `any`");
    }
    return require_task_group(op.source, "blocking on a group");
  }

  /// A `crew` handle, initialized.
  [[nodiscard]] auto require_crew(const place &where, const char *what)
      -> result {
    const auto at = resolve(where);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    const auto &entry = types().entry(types().strip_refinement(where.type));
    if (entry.kind != semantic::type_kind::builtin_generic_kind ||
        entry.name != "crew") {
      return fail(verify_error_kind::type_mismatch,
                  std::string{what} + " of a crew needs a crew, not " +
                      name_of(where.type));
    }
    return require_init(where, *at);
  }

  /// A tuple of tasks, initialized and read in place.
  [[nodiscard]] auto require_task_group(const place &where, const char *what)
      -> result {
    const auto at = resolve(where);
    if (!at.has_value()) {
      return std::unexpected(at.error());
    }
    const auto &entry = types().entry(types().strip_refinement(where.type));
    auto all_tasks =
        entry.kind == semantic::type_kind::tuple_kind && !entry.args.empty();
    for (const auto member : entry.args) {
      all_tasks = all_tasks && handle_kind_of(member) == handle_kind::task;
    }
    if (!all_tasks) {
      return fail(verify_error_kind::type_mismatch,
                  std::string{what} + " needs a tuple of tasks, not " +
                      name_of(where.type));
    }
    return require_init(where, *at);
  }

  [[nodiscard]] auto do_coroutine_suspend(const storage_op &op) -> result {
    if (auto ok = require_step("a suspension"); !ok.has_value()) {
      return ok;
    }
    if (auto ok = place_suspension_point(op); !ok.has_value()) {
      return ok;
    }
    const auto handle = require_handle(op.dest, "a suspension", true, true);
    if (!handle.has_value()) {
      return std::unexpected(handle.error());
    }
    const auto from = resolve(op.source);
    if (!from.has_value()) {
      return std::unexpected(from.error());
    }
    if (!item_matches(*handle, op.source.type)) {
      return fail(verify_error_kind::type_mismatch,
                  name_of(*handle) + " cannot yield " +
                      name_of(op.source.type));
    }
    if (auto ok = require_init(op.source, *from); !ok.has_value()) {
      return ok;
    }
    if (from->through_deref && !from->through_raw) {
      return fail(verify_error_kind::move_from_reference,
                  "cannot yield " + name_of(op.source.type) +
                      " out of a reference");
    }
    return invalidate(op.source, *from, from->tracked);
  }

  /// A borrow of the result a task keeps: `dest` is a `&` to what the task
  /// hands over, and the task is left as it was.
  [[nodiscard]] auto do_coroutine_item(const storage_op &op) -> result {
    const auto handle = require_handle(op.source, "a borrow of a result",
                                       false, true);
    if (!handle.has_value()) {
      return std::unexpected(handle.error());
    }
    const auto &reference =
        types().entry(types().strip_refinement(op.dest.type));
    if (reference.kind != semantic::type_kind::ref_kind ||
        reference.is_mut || !item_matches(*handle, reference.result)) {
      return fail(verify_error_kind::type_mismatch,
                  "a borrow of the result of " + name_of(*handle) +
                      " is no " + name_of(op.dest.type));
    }
    const auto to = resolve(op.dest);
    if (!to.has_value()) {
      return std::unexpected(to.error());
    }
    if (auto ok = require_writable(op.dest, *to); !ok.has_value()) {
      return ok;
    }
    commit_write(op.dest, *to);
    return {};
  }

  [[nodiscard]] auto do_coroutine_cancelled(const storage_op &op) -> result {
    if (auto ok = require_step("a cancellation test"); !ok.has_value()) {
      return ok;
    }
    if (auto handle =
            require_handle(op.source, "a cancellation test", true, true);
        !handle.has_value()) {
      return std::unexpected(handle.error());
    }
    return write_scalar(op.dest, "a cancellation test", 1);
  }

  [[nodiscard]] auto do_coroutine_finish(const storage_op &op) -> result {
    if (auto ok = require_step("finishing"); !ok.has_value()) {
      return ok;
    }
    if (auto handle = require_handle(op.source, "finishing", true, true);
        !handle.has_value()) {
      return std::unexpected(handle.error());
    }
    return {};
  }

  [[nodiscard]] auto do_dead(const storage_op &op) -> result {
    if (op.slot >= fn_.slots.size()) {
      return fail(verify_error_kind::bad_slot,
                  "storage_dead names slot s" + std::to_string(op.slot));
    }
    const auto &slot = fn_.slots[op.slot];
    if (dead_[op.slot]) {
      return fail(verify_error_kind::use_after_dead,
                  "slot s" + std::to_string(op.slot) + " ends twice");
    }
    if (slot.cls != storage_class::frame_local &&
        slot.cls != storage_class::coroutine_frame &&
        slot.cls != storage_class::outgoing_argument &&
        slot.cls != storage_class::parameter) {
      return fail(verify_error_kind::bad_lifetime_end,
                  std::string{"a "} + storage_class_name(slot.cls) +
                      " slot does not end inside the function");
    }
    if (checks_leaks() && maybe_[op.slot].has_value()) {
      return fail(verify_error_kind::leaked_value,
                  "slot s" + std::to_string(op.slot) +
                      " ends while it may still hold a value that needs its "
                      "drop");
    }
    const auto holds = !state_[op.slot].empty();
    if (slot.cls == storage_class::outgoing_argument && holds) {
      return fail(verify_error_kind::bad_lifetime_end,
                  "outgoing slot s" + std::to_string(op.slot) +
                      " still holds an argument no call consumed");
    }
    if (checks_leaks() && holds && env_.needs_drop(slot.type)) {
      if (const auto owed = first_owed(&state_[op.slot], slot.type, op.slot, "",
                                       dropped_[op.slot]);
          owed.has_value()) {
        return fail(verify_error_kind::leaked_value,
                    "slot s" + std::to_string(op.slot) + " ends while " +
                        *owed + " still owes its drop");
      }
    }
    dead_[op.slot] = true;
    state_[op.slot] = init_node{};
    dropped_[op.slot].clear();
    return {};
  }

  [[nodiscard]] auto do_return(const storage_op &op) -> result {
    const auto &sig = fn_.signature;
    if (sig.returns_through_address()) {
      if (op.value.has_value()) {
        return fail(verify_error_kind::bad_result,
                    "a result built in caller storage returns no value");
      }
      if (dead_[fn_.result_slot] ||
          !covered(state_[fn_.result_slot], sig.result.type)) {
        return fail(verify_error_kind::bad_result,
                    "the result is not completely initialized on return");
      }
    } else if (sig.result.cls == pass_class::zero_sized) {
      if (op.value.has_value()) {
        return fail(verify_error_kind::bad_result,
                    "a zero-sized result returns no value");
      }
    } else {
      if (!op.value.has_value()) {
        return fail(verify_error_kind::bad_result,
                    "return carries no value for a " +
                        std::string{pass_class_name(sig.result.cls)} +
                        " result");
      }
      if (auto ok = check_operand(*op.value); !ok.has_value()) {
        return ok;
      }
      if (!same_type(op.value->type, sig.result.type)) {
        return fail(verify_error_kind::bad_result,
                    "return carries " + name_of(op.value->type) +
                        " for a result of " + name_of(sig.result.type));
      }
    }
    for (const auto &slot : fn_.slots) {
      if (fn_.static_init && slot.cls == storage_class::global &&
          !covered(state_[slot.id], slot.type)) {
        return fail(verify_error_kind::bad_result,
                    "static s" + std::to_string(slot.id) +
                        " is not completely built when its static init "
                        "returns");
      }
      if (dead_[slot.id] || slot.id == fn_.result_slot) {
        continue;
      }
      if (checks_leaks() && maybe_[slot.id].has_value()) {
        return fail(verify_error_kind::leaked_value,
                    "s" + std::to_string(slot.id) +
                        " may still owe its drop at return");
      }
      // A later argument can return before the call: what the earlier ones
      // hold is dropped first, and bytes that owe no drop are just left.
      if (slot.cls == storage_class::outgoing_argument &&
          env_.needs_drop(slot.type) &&
          first_owed(&state_[slot.id], slot.type, slot.id, "",
                     dropped_[slot.id])
              .has_value()) {
        return fail(verify_error_kind::bad_lifetime_end,
                    "outgoing slot s" + std::to_string(slot.id) +
                        " still holds an argument no call consumed");
      }
      // A step's own parameters are the resumer's: the coroutine it was handed
      // is dropped by whoever holds the handle, not by the step.
      if (checks_leaks() &&
          (slot.cls == storage_class::frame_local ||
           slot.cls == storage_class::coroutine_frame ||
           (slot.cls == storage_class::parameter && !fn_.coroutine_step)) &&
          !state_[slot.id].empty() && env_.needs_drop(slot.type)) {
        if (const auto owed = first_owed(&state_[slot.id], slot.type, slot.id,
                                         "", dropped_[slot.id]);
            owed.has_value()) {
          return fail(verify_error_kind::leaked_value,
                      *owed + " still owes its drop at return");
        }
      }
    }
    reachable_ = false;
    return {};
  }

  const storage_function &fn_;
  storage_env &env_;
  const storage_module *callees_;
  verify_options options_;
  std::vector<init_node> state_;
  /// Per slot, the places whose own drop has run. A drop call leaves the
  /// bytes in place, because the fields still need their drops, so this is
  /// kept apart from `state_`.
  std::vector<std::set<std::string>> dropped_;
  std::vector<bool> dead_;
  std::vector<std::optional<bool>> known_;
  std::vector<std::optional<maybe_value>> maybe_;
  /// A step only: how many suspension points the dispatch names, and the
  /// operation that holds each.
  std::optional<size_t> dispatch_points_;
  std::map<size_t, size_t> suspensions_;
  size_t op_index_ = static_cast<size_t>(-1);
  source_span span_;
  bool reachable_ = true;
  /// The path being read is one the variant tests before it rule out.
  bool ruled_out_ = false;
  /// Regions opened on that path and not closed yet.
  int skipped_regions_ = 0;
  /// How many of them are loops or blocks, which `exit` counts.
  size_t skipped_frames_ = 0;
  std::vector<region> regions_;
};

} // namespace

auto verify_error_kind_name(verify_error_kind kind) -> const char * {
  switch (kind) {
  case verify_error_kind::bad_slot:
    return "bad_slot";
  case verify_error_kind::bad_place:
    return "bad_place";
  case verify_error_kind::type_mismatch:
    return "type_mismatch";
  case verify_error_kind::bad_operation:
    return "bad_operation";
  case verify_error_kind::uninitialized:
    return "uninitialized";
  case verify_error_kind::already_initialized:
    return "already_initialized";
  case verify_error_kind::move_from_reference:
    return "move_from_reference";
  case verify_error_kind::partial_move:
    return "partial_move";
  case verify_error_kind::not_copy:
    return "not_copy";
  case verify_error_kind::incomplete_variant:
    return "incomplete_variant";
  case verify_error_kind::overlapping_transfer:
    return "overlapping_transfer";
  case verify_error_kind::signature_mismatch:
    return "signature_mismatch";
  case verify_error_kind::bad_argument:
    return "bad_argument";
  case verify_error_kind::result_aliases_argument:
    return "result_aliases_argument";
  case verify_error_kind::use_after_dead:
    return "use_after_dead";
  case verify_error_kind::bad_lifetime_end:
    return "bad_lifetime_end";
  case verify_error_kind::bad_result:
    return "bad_result";
  case verify_error_kind::leaked_value:
    return "leaked_value";
  case verify_error_kind::join_mismatch:
    return "join_mismatch";
  case verify_error_kind::double_drop:
    return "double_drop";
  case verify_error_kind::use_after_drop:
    return "use_after_drop";
  case verify_error_kind::missing_return:
    return "missing_return";
  case verify_error_kind::code_after_return:
    return "code_after_return";
  case verify_error_kind::layout_failed:
    return "layout_failed";
  case verify_error_kind::duplicate_name:
    return "duplicate_name";
  case verify_error_kind::bad_static_data:
    return "bad_static_data";
  }
  return "?";
}

auto verify(const storage_function &function, storage_env &env,
            const storage_module *callees, const verify_options &options)
    -> std::expected<void, verify_error> {
  return replay(function, env, callees, options).run();
}

namespace {

/// A constant static's pieces stay inside its bytes, and no two write the
/// same ones.
[[nodiscard]] auto check_static_data(const storage_global &global,
                                     storage_env &env)
    -> std::expected<void, verify_error> {
  if (!global.data.has_value()) {
    return {};
  }
  const auto fail = [&](verify_error_kind kind, std::string message) {
    return std::unexpected(verify_error{.kind = kind,
                                        .function = global.name,
                                        .span = global.span,
                                        .message = std::move(message)});
  };
  const auto size = env.layouts.size_of(global.type);
  if (!size.has_value()) {
    return fail(verify_error_kind::layout_failed, size.error().message);
  }
  auto written = std::vector<bool>(*size);
  for (const auto &piece : *global.data) {
    // A repeat copies its first element, which other pieces wrote.
    const auto repeats = piece.what == static_piece::kind::repeat;
    const auto from = piece.offset + (repeats ? piece.size : 0);
    const auto end = piece.offset + piece.size * piece.count;
    if (piece.size == 0 || end > *size) {
      return fail(verify_error_kind::bad_static_data,
                  "the data at byte " + std::to_string(piece.offset) +
                      " of a static of " + std::to_string(*size) +
                      " bytes does not fit it");
    }
    for (auto at = from; at < end; ++at) {
      if (written[at]) {
        return fail(verify_error_kind::bad_static_data,
                    "byte " + std::to_string(at) +
                        " of a static is written twice");
      }
      written[at] = true;
    }
  }
  return {};
}

} // namespace

auto verify(const storage_module &module, storage_env &env,
            const verify_options &options)
    -> std::expected<void, verify_error> {
  for (const auto &global : module.globals) {
    if (auto ok = check_static_data(global, env); !ok.has_value()) {
      return ok;
    }
  }
  if (module.needs_static_init() &&
      module.find(k_static_init_name) == nullptr) {
    return std::unexpected(verify_error{
        .kind = verify_error_kind::bad_static_data,
        .function = std::string{k_static_init_name},
        .span = {},
        .message = "a static is not constant data, and no function builds "
                   "it"});
  }
  // A call names the function it reaches, so a second one with its name would
  // be reached as the first, or replace it.
  auto names = std::unordered_set<std::string_view>{};
  for (const auto &function : module.functions) {
    if (!names.insert(function.name).second) {
      return std::unexpected(verify_error{
          .kind = verify_error_kind::duplicate_name,
          .function = function.name,
          .span = {},
          .message = "another function of the module has this name"});
    }
    if (auto ok = verify(function, env, &module, options); !ok.has_value()) {
      return ok;
    }
  }
  return {};
}

} // namespace cinder::hir
