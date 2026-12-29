#include <algorithm>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "src/core/shapes.h"
#include "src/hir/lower_core_lowerer.h"

/// The forms that arrive as a core `match_expr`: `match`, `if let`,
/// `while let`, a pattern `let`, `or else`, `?` and a `for` loop's element.
/// Each is lowered to the HIR shape the old lowerer builds for it, which
/// storage lowering and the reference check read.
namespace cinder::hir {

namespace {

[[nodiscard]] auto find_shape(const core::program_facts &facts,
                              type_id type)
    -> const semantic::aggregate_shape * {
  if (const auto found = facts.shapes().find(type);
      found != facts.shapes().end()) {
    return &found->second;
  }
  if (const auto found = facts.open_shapes().find(type);
      found != facts.open_shapes().end()) {
    return &found->second;
  }
  return nullptr;
}

/// The name of the local the old lowerer binds a subject of `form` to.
[[nodiscard]] auto subject_name(core::match_form form) -> std::string {
  using f = core::match_form;
  switch (form) {
  case f::match: return "<match subject>";
  case f::if_let: return "<if subject>";
  case f::while_let: return "<while subject>";
  case f::let_pattern: return "<let subject>";
  case f::or_else: return "<or else subject>";
  case f::try_operator: return "<try subject>";
  case f::for_element:
  case f::for_next:
  case f::for_option: return "<for subject>";
  }
  return "<match subject>";
}

/// The arm an elaboration made up for "anything else".
[[nodiscard]] auto is_fallback(const core::match_arm &arm) -> bool {
  return arm.key == node_key::none && arm.alternatives.size() == 1 &&
         arm.alternatives.front().test.kind == core::pattern_test::form::any &&
         arm.alternatives.front().bindings.empty() && arm.guard == nullptr;
}

/// The test of an arm's whole subject.
[[nodiscard]] auto whole_test(const core::pattern_alternative &alternative)
    -> const core::pattern_test & {
  return alternative.test;
}

/// The test of the element a loop takes out of its `option`.
[[nodiscard]] auto payload_test(const core::pattern_alternative &alternative)
    -> const core::pattern_test & {
  return alternative.test.parts.front();
}

/// Moves the statements of `from` to the end of `out`.
auto splice(ptr_vec<hir_node> &from, ptr_vec<hir_node> &out) -> void {
  out.insert(out.end(), std::make_move_iterator(from.begin()),
             std::make_move_iterator(from.end()));
  from.clear();
}

} // namespace

auto core_lowerer::subject_type(const core::match_expr &source) const
    -> type_id {
  const auto &path = source.subject.path;
  const auto kept = path.size() - std::min(path.size(), source.subject_derefs);
  return hir_type(kept == 0 ? source.subject.root.type : path[kept - 1].type);
}

auto core_lowerer::subject_value(const core::match_expr &source)
    -> core_result<ptr<hir_expr>> {
  auto made = place(source.subject, source.span);
  if (!made.has_value()) {
    return made;
  }
  for (std::size_t i = 0; i < source.subject_derefs; ++i) {
    auto *deref = dynamic_cast<hir_unary *>(made->get());
    if (deref == nullptr || deref->op != ast::unary_op::deref) {
      return refuse("match subject without its added derefs", source.span);
    }
    made = std::move(deref->operand);
  }
  if (source.subject_key == node_key::none) {
    return made;
  }
  // A temporary subject was read by `expr`, keyed by its own key.
  const auto &root = source.subject.root;
  if (root.kind == core::place_root::origin::temporary &&
      root.value != nullptr && root.value->key == source.subject_key) {
    return made;
  }
  auto cleared = drops_.clear_moved(source.subject_key, std::move(*made));
  if (!cleared.has_value()) {
    return refuse_drop(cleared.error());
  }
  return std::move(*cleared);
}

auto core_lowerer::pattern(const core::pattern_test &test, const place_fn &part,
                           std::vector<pattern_step> &path,
                           const core::pattern_alternative &alternative,
                           std::size_t &next_binding, arm_lets &lets)
    -> core_result<ptr<hir_pattern>> {
  using form = core::pattern_test::form;
  const auto span = test.span;
  // The parts first, each through its projection of `part`.
  const auto parts = [&](auto projection, auto step_of)
      -> core_result<ptr_vec<hir_pattern>> {
    auto made = ptr_vec<hir_pattern>{};
    for (std::size_t i = 0; i < test.parts.size(); ++i) {
      const auto &inner = test.parts[i];
      const auto inner_type = hir_type(inner.subject_type);
      const place_fn inner_place = [part, projection, inner_type, i,
                                    span]() -> ptr<hir_expr> {
        return projection(part(), inner_type, i, span);
      };
      path.push_back(step_of(i));
      auto lowered =
          pattern(inner, inner_place, path, alternative, next_binding, lets);
      path.pop_back();
      if (!lowered.has_value()) {
        return std::unexpected(lowered.error());
      }
      made.push_back(std::move(*lowered));
    }
    return made;
  };
  const auto positional = [](ptr<hir_expr> of, type_id type, std::size_t i,
                             source_span at) -> ptr<hir_expr> {
    return hir::make<hir_tuple_index>(at, type, std::move(of), i);
  };
  // `_` and a `|` with no names bind nothing, so nothing else would drop this
  // part.
  const auto drop_left_whole = [&]() -> core_result<void> {
    if (test.key == node_key::none ||
        !drops_.schedule().leftover_drops.contains(test.key)) {
      return {};
    }
    auto dropped = drops_.build_drop_calls(part, hir_type(test.subject_type),
                                           span, lets.taken);
    if (!dropped.has_value()) {
      return refuse_drop(dropped.error());
    }
    return {};
  };
  auto made = ptr<hir_pattern>{};
  switch (test.kind) {
  case form::any:
    if (auto dropped = drop_left_whole(); !dropped) {
      return std::unexpected(dropped.error());
    }
    made = hir::make<hir_wildcard_pattern>(span);
    break;
  case form::literal:
    made = hir::make<hir_literal_pattern>(span, test.low->token,
                                          test.low->spelling);
    break;
  case form::range: {
    auto low = ptr<hir_expr>{};
    auto high = ptr<hir_expr>{};
    if (test.low != nullptr) {
      auto lowered = literal(*test.low);
      if (!lowered.has_value()) {
        return std::unexpected(lowered.error());
      }
      low = std::move(*lowered);
    }
    if (test.high != nullptr) {
      auto lowered = literal(*test.high);
      if (!lowered.has_value()) {
        return std::unexpected(lowered.error());
      }
      high = std::move(*lowered);
    }
    made = hir::make<hir_range_pattern>(span, std::move(low), std::move(high),
                                        test.high_inclusive);
    break;
  }
  case form::variant: {
    const auto *shape = find_shape(facts_, test.subject_type);
    if (shape == nullptr || test.variant_index >= shape->variants.size()) {
      return refuse("variant test with no shape", span);
    }
    const auto name = shape->variants[test.variant_index].name;
    auto args = parts(
        [name](ptr<hir_expr> of, type_id type, std::size_t i,
               source_span at) -> ptr<hir_expr> {
          return hir::make<hir_variant_payload>(at, type, std::move(of), name,
                                                i);
        },
        [&](std::size_t i) {
          return pattern_step{.kind = core::projection::step::variant_payload,
                              .index = i,
                              .name = name};
        });
    if (!args.has_value()) {
      return std::unexpected(args.error());
    }
    for (std::size_t i = 0; i < args->size(); ++i) {
      (*args)[i]->subject_type = hir_type(test.parts[i].subject_type);
    }
    made = hir::make<hir_constructor_pattern>(span, name, std::move(*args));
    break;
  }
  case form::deref: {
    // The value the reference points at, tested in its place.
    if (test.parts.size() != 1) {
      return refuse("deref test with no referent test", span);
    }
    const auto inner_type = hir_type(test.parts.front().subject_type);
    const place_fn inner_place = [part, inner_type, span]() -> ptr<hir_expr> {
      return hir::make<hir_unary>(span, inner_type, ast::unary_op::deref,
                                  part());
    };
    path.push_back(pattern_step{
        .kind = core::projection::step::deref, .index = 0, .name = {}});
    auto lowered = pattern(test.parts.front(), inner_place, path, alternative,
                           next_binding, lets);
    path.pop_back();
    if (!lowered.has_value()) {
      return std::unexpected(lowered.error());
    }
    made = std::move(*lowered);
    break;
  }
  case form::any_of: {
    // Each alternative tests this same part, and none binds a name.
    auto alternatives = ptr_vec<hir_pattern>{};
    for (const auto &one : test.parts) {
      auto lowered = pattern(one, part, path, alternative, next_binding, lets);
      if (!lowered.has_value()) {
        return std::unexpected(lowered.error());
      }
      alternatives.push_back(std::move(*lowered));
    }
    if (auto dropped = drop_left_whole(); !dropped) {
      return std::unexpected(dropped.error());
    }
    made = hir::make<hir_or_pattern>(span, std::move(alternatives));
    break;
  }
  case form::tuple:
  case form::array: {
    const auto step = test.kind == form::tuple
                          ? core::projection::step::tuple_element
                          : core::projection::step::element;
    auto elements = parts(positional, [&](std::size_t i) {
      return pattern_step{.kind = step, .index = i, .name = {}};
    });
    if (!elements.has_value()) {
      return std::unexpected(elements.error());
    }
    if (test.kind == form::tuple) {
      made = hir::make<hir_tuple_pattern>(span, std::move(*elements));
    } else {
      auto sequence = hir::make<hir_array_pattern>(span, std::move(*elements));
      sequence->tests_length =
          facts_.types().sequence_element(test.subject_type).has_value();
      made = std::move(sequence);
    }
    break;
  }
  case form::record: {
    const auto *shape = find_shape(facts_, test.subject_type);
    if (shape == nullptr) {
      return refuse("record test with no shape", span);
    }
    auto names = std::vector<std::string>{};
    for (const auto index : test.field_indices) {
      if (index >= shape->fields.size()) {
        return refuse("record test with no such field", span);
      }
      names.push_back(shape->fields[index].name);
    }
    auto lowered = parts(
        [&names](ptr<hir_expr> of, type_id type, std::size_t i,
                 source_span at) -> ptr<hir_expr> {
          return hir::make<hir_field>(at, type, std::move(of), names[i]);
        },
        [&](std::size_t i) {
          return pattern_step{.kind = core::projection::step::field,
                              .index = test.field_indices[i],
                              .name = {}};
        });
    if (!lowered.has_value()) {
      return std::unexpected(lowered.error());
    }
    auto fields = std::vector<hir_struct_pattern_field>{};
    for (std::size_t i = 0; i < lowered->size(); ++i) {
      // A shorthand `{x}` field has no pattern of its own.
      if (test.parts[i].key != node_key::none) {
        (*lowered)[i]->subject_type = hir_type(test.parts[i].subject_type);
      }
      fields.push_back(hir_struct_pattern_field{
          .name = names[i], .pattern = std::move((*lowered)[i])});
    }
    // `..` binds nothing, so the fields it skips would never be dropped.
    const auto struct_type = hir_type(test.subject_type);
    if (test.key != node_key::none &&
        drops_.schedule().leftover_drops.contains(test.key)) {
      if (const auto plan = facts_.drop_plans().find(struct_type);
          plan != facts_.drop_plans().end()) {
        for (const auto &[field_name, field_type] :
             plan->second.droppable_fields) {
          if (std::ranges::find(names, field_name) != names.end()) {
            continue;
          }
          const place_fn skipped = [part, field_name, field_type,
                                    span]() -> ptr<hir_expr> {
            return hir::make<hir_field>(span, field_type, part(), field_name);
          };
          auto dropped =
              drops_.build_drop_calls(skipped, field_type, span, lets.taken);
          if (!dropped.has_value()) {
            return refuse_drop(dropped.error());
          }
        }
      }
    }
    made = hir::make<hir_struct_pattern>(span, std::move(fields));
    break;
  }
  }
  // Then the names bound to this part, in the order the pattern wrote them.
  const auto at_path = [&](const core::pattern_binding &binding) {
    if (binding.path.size() != path.size()) {
      return false;
    }
    for (std::size_t i = 0; i < path.size(); ++i) {
      const auto &step = binding.path[i];
      if (step.kind != path[i].kind) {
        return false;
      }
      switch (step.kind) {
      case core::projection::step::element:
        if (step.subscript == nullptr ||
            step.subscript->kind != core::node_kind::literal ||
            static_cast<const core::literal &>(*step.subscript).spelling !=
                std::to_string(path[i].index)) {
          return false;
        }
        break;
      case core::projection::step::variant_payload:
        if (step.index != path[i].index || step.name != path[i].name) {
          return false;
        }
        break;
      case core::projection::step::deref:
        break;
      default:
        if (step.index != path[i].index) {
          return false;
        }
      }
    }
    return true;
  };
  const auto &bindings = alternative.bindings;
  while (next_binding < bindings.size() && at_path(bindings[next_binding])) {
    if (auto done = bind_part(bindings[next_binding++], part, lets); !done) {
      return std::unexpected(done.error());
    }
  }
  return made;
}

auto core_lowerer::bind_part(const core::pattern_binding &binding,
                             const place_fn &part, arm_lets &lets)
    -> core_result<void> {
  using mode = core::pattern_binding::mode;
  if (binding.key == node_key::none) {
    // A name the elaboration made up: the part itself.
    if (lets.shares_symbols) {
      return refuse("a made-up name in a `|`", binding.span);
    }
    aliases_.insert_or_assign(binding.symbol, part);
    return {};
  }
  const auto symbol = lets.shares_symbols
                          ? symbols_.at(binding.symbol)
                          : declare(binding.symbol, binding.name);
  const auto let = [&](symbol_id as, hir_let::form how) -> ptr<hir_node> {
    auto bound = hir::make<hir_let>(binding.span, as, binding.name, part());
    bound->how = how;
    return bound;
  };
  if (binding.how == mode::copy || lets.copied.contains(binding.symbol)) {
    lets.names.push_back(let(symbol, hir_let::form::copy));
    return {};
  }
  if (binding.how == mode::alias && !lets.owner.has_value()) {
    lets.names.push_back(let(symbol, hir_let::form::alias));
    return {};
  }
  // The name takes a part of the subject, or names a part of what the arm
  // takes: the guard sees the part where it stands.
  if (lets.guarded) {
    const auto known = std::ranges::find(lets.guard_names, binding.symbol,
                                         &arm_lets::guard_name::core);
    auto view = symbol_id{};
    if (known != lets.guard_names.end()) {
      view = known->guard;
    } else {
      view = mint();
      names_.insert_or_assign(view, binding.name);
      lets.guard_names.push_back(
          {.core = binding.symbol, .guard = view, .body = symbol});
    }
    lets.names.push_back(let(view, hir_let::form::alias));
  }
  *lets.from_owner = lets.owner.has_value();
  lets.taken.push_back(let(symbol, binding.how == mode::alias
                                       ? hir_let::form::alias
                                       : hir_let::form::value));
  *lets.from_owner = false;
  if (!lets.shares_symbols &&
      drops_.schedule().owned_bindings.contains(binding.key)) {
    own(binding.key, symbol);
    drops_.declare_flags(binding.key, binding.span, lets.flags);
  }
  return {};
}

auto core_lowerer::open_arm(const core::match_arm &arm, const place_fn &subject,
                            arm_lets &lets) -> place_fn {
  lets.guarded = arm.guard != nullptr;
  if (arm.key == node_key::none ||
      !drops_.schedule().owning_subjects.contains(arm.key)) {
    return subject;
  }
  const auto owner = mint();
  const auto name = std::string("<subject>");
  names_.insert_or_assign(owner, name);
  lets.owner = owner;
  own(arm.key, owner);
  drops_.declare_flags(arm.key, arm.span, lets.flags);
  return [subject, owner, name, from_owner = lets.from_owner,
          span = arm.span]() -> ptr<hir_expr> {
    auto made = subject();
    if (*from_owner) {
      const auto type = made->type;
      return hir::make<hir_local_ref>(span, type, owner, name);
    }
    return made;
  };
}

auto core_lowerer::arm_pattern(const core::match_arm &arm, const place_fn &part,
                               const head_fn &head,
                               const std::vector<pattern_step> &prefix,
                               arm_lets &lets)
    -> core_result<ptr<hir_pattern>> {
  const auto several = arm.alternatives.size() > 1;
  auto binds_names = false;
  for (const auto &alternative : arm.alternatives) {
    for (const auto &binding : alternative.bindings) {
      binds_names = true;
      if (several && binding.how == core::pattern_binding::mode::copy) {
        lets.copied.insert(binding.symbol);
      }
    }
  }
  auto patterns = ptr_vec<hir_pattern>{};
  auto binds = std::vector<hir_alternative_binds>{};
  for (const auto &alternative : arm.alternatives) {
    if (lets.owner.has_value() && (patterns.empty() || binds_names)) {
      lets.taken.push_back(
          hir::make<hir_let>(arm.span, *lets.owner, "<subject>", part()));
    }
    auto path = prefix;
    auto next = std::size_t{0};
    auto lowered =
        pattern(head(alternative), part, path, alternative, next, lets);
    if (!lowered.has_value()) {
      return lowered;
    }
    if (next != alternative.bindings.size()) {
      return refuse("pattern bindings out of order", alternative.test.span);
    }
    patterns.push_back(std::move(*lowered));
    if (several && binds_names) {
      binds.push_back(
          hir_alternative_binds{.names = std::exchange(lets.names, {}),
                                .taken = std::exchange(lets.taken, {})});
    }
    lets.shares_symbols = true;
  }
  lets.shares_symbols = false;
  if (!several) {
    return std::move(patterns.front());
  }
  return ptr<hir_pattern>(hir::make<hir_or_pattern>(
      arm.span, std::move(patterns), std::move(binds)));
}

auto core_lowerer::arm_into(const core::match_arm &arm, const place_fn &subject,
                            type_id body_type, std::vector<hir_match_arm> &out)
    -> core_result<void> {
  push_scope();
  auto done = [&]() -> core_result<void> {
    auto lets = arm_lets{};
    const auto part = open_arm(arm, subject, lets);
    auto made = arm_pattern(arm, part, whole_test, {}, lets);
    if (!made.has_value()) {
      return std::unexpected(made.error());
    }
    auto guard = ptr<hir_expr>{};
    if (arm.guard != nullptr) {
      // Leaving from inside the guard drops the subject, which no arm has.
      if (const auto whole = subject();
          whole->kind == hir_node_kind::hir_local_ref) {
        own(arm.guard->key, static_cast<const hir_local_ref &>(*whole).symbol);
      }
      for (const auto &name : lets.guard_names) {
        symbols_.insert_or_assign(name.core, name.guard);
      }
      ++conditional_depth_;
      auto lowered = full_expr(*arm.guard);
      --conditional_depth_;
      for (const auto &name : lets.guard_names) {
        symbols_.insert_or_assign(name.core, name.body);
      }
      if (!lowered.has_value()) {
        return std::unexpected(lowered.error());
      }
      guard = std::move(*lowered);
      // The guard reads the arm's names, so their `hir_let`s run ahead of it.
      if (!lets.names.empty()) {
        const auto guard_span = guard->span;
        const auto guard_type = guard->type;
        auto stmts = std::exchange(lets.names, {});
        stmts.push_back(hir::make<hir_expr_stmt>(guard_span, std::move(guard)));
        guard = hir::make<hir_block>(guard_span, guard_type, std::move(stmts));
      }
    }
    auto body = block_in_scope(*arm.body, body_type);
    if (!body.has_value()) {
      return std::unexpected(body.error());
    }
    auto stmts = ptr_vec<hir_node>{};
    splice(lets.names, stmts);
    splice(lets.taken, stmts);
    splice(lets.flags, stmts);
    splice((*body)->stmts, stmts);
    (*body)->stmts = std::move(stmts);
    out.push_back(hir_match_arm{.pattern = std::move(*made),
                                .guard = std::move(guard),
                                .body = std::move(*body)});
    return {};
  }();
  pop_scope();
  return done;
}

auto core_lowerer::match(const core::match_expr &source, type_id type)
    -> core_result<ptr<hir_match>> {
  using f = core::match_form;
  // `?`'s failure arm leaves as the old lowerer's does: the crews it leaves
  // end and the drops run before the value handed back is made.
  if (source.form == f::try_operator && source.arms.size() == 2 &&
      source.arms[1].body != nullptr &&
      !source.arms[1].body->statements.empty()) {
    try_failure_exit_ =
        core::exit_block(source.arms[1].body->statements.front().get());
  }
  auto value = subject_value(source);
  if (!value.has_value()) {
    return std::unexpected(value.error());
  }
  const auto symbol = mint();
  const auto name = subject_name(source.form);
  names_.insert_or_assign(symbol, name);
  const auto stype = subject_type(source);
  const auto subject_span = source.subject.root.kind ==
                                    core::place_root::origin::temporary &&
                                    source.subject.root.value != nullptr
                                ? source.subject.root.value->span
                                : source.span;
  const place_fn subject = [symbol, stype, subject_span,
                            name]() -> ptr<hir_expr> {
    return hir::make<hir_local_ref>(subject_span, stype, symbol, name);
  };
  // The other variant of an `option` or `result`, as a constructor
  // pattern: the arm `or else` and a `for` over an `option` take when the
  // value is absent.
  const auto other_variant = [&](const core::match_arm &first)
      -> core_result<ptr<hir_pattern>> {
    const auto &test = first.alternatives.front().test;
    const auto *shape = find_shape(facts_, test.subject_type);
    if (test.kind != core::pattern_test::form::variant || shape == nullptr ||
        shape->variants.size() != 2) {
      return refuse("fallback of a match on no wrapper", source.span);
    }
    const auto &variant = shape->variants[1 - test.variant_index];
    auto args = ptr_vec<hir_pattern>{};
    if (!variant.payload.empty()) {
      args.push_back(hir::make<hir_wildcard_pattern>(source.span));
    }
    return ptr<hir_pattern>(hir::make<hir_constructor_pattern>(
        source.span, variant.name, std::move(args)));
  };
  auto arms = std::vector<hir_match_arm>{};
  for (std::size_t i = 0; i < source.arms.size(); ++i) {
    const auto &arm = source.arms[i];
    // A `for` over an `option`: the body runs on `@some`.
    if (source.form == f::for_option && i == 0) {
      const auto &alternative = arm.alternatives.front();
      if (alternative.test.parts.size() != 1) {
        return refuse("option loop with no payload test", source.span);
      }
      const auto element_type = hir_type(alternative.test.parts[0].subject_type);
      const auto span = source.span;
      const place_fn element = [subject, element_type, span]() -> ptr<hir_expr> {
        return hir::make<hir_variant_payload>(span, element_type, subject(),
                                              "some", 0);
      };
      push_scope();
      auto stmts = ptr_vec<hir_node>{};
      auto done = loop_body_into(
          arm, element, payload_test,
          {pattern_step{.kind = core::projection::step::variant_payload,
                        .index = 0,
                        .name = "some"}},
          element_from::iterator, stmts);
      pop_scope();
      if (!done.has_value()) {
        return std::unexpected(done.error());
      }
      auto args = ptr_vec<hir_pattern>{};
      args.push_back(hir::make<hir_wildcard_pattern>(span));
      arms.push_back(hir_match_arm{
          .pattern = hir::make<hir_constructor_pattern>(span, "some",
                                                        std::move(args)),
          .guard = nullptr,
          .body = hir::make<hir_block>(span, k_unknown_type, std::move(stmts))});
      continue;
    }
    // `?` with nothing to convert hands back the subject itself.
    if (source.form == f::try_operator && i == 1 &&
        arm.body->statements.size() == 1 &&
        arm.body->statements[0]->kind == core::node_kind::return_stmt) {
      const auto &leave =
          static_cast<const core::jump &>(*arm.body->statements[0]);
      const auto *rebuilt = leave.value == nullptr
                                ? nullptr
                                : dynamic_cast<const core::variant_init *>(
                                      leave.value.get());
      const auto unconverted =
          rebuilt != nullptr &&
          (rebuilt->payload.empty() ||
           (rebuilt->payload.size() == 1 &&
            rebuilt->payload[0]->kind == core::node_kind::use &&
            !arm.alternatives.front().bindings.empty() &&
            static_cast<const core::use &>(*rebuilt->payload[0])
                    .from.root.symbol ==
                arm.alternatives.front().bindings.front().symbol));
      if (unconverted) {
        auto lets = arm_lets{};
        auto made = arm_pattern(arm, subject, whole_test, {}, lets);
        if (!made.has_value()) {
          return std::unexpected(made.error());
        }
        auto stmts = ptr_vec<hir_node>{};
        if (leave.key != node_key::none) {
          auto dropped = drops_.emit_scope_exit_drops(leave.key, stmts);
          if (!dropped.has_value()) {
            return refuse_drop(dropped.error());
          }
        }
        // A task hands the failure back with a `yield`, then finishes.
        if (in_task_body_) {
          stmts.push_back(hir::make<hir_yield>(leave.span, subject()));
          stmts.push_back(hir::make<hir_return>(leave.span, nullptr));
        } else {
          stmts.push_back(hir::make<hir_return>(leave.span, subject()));
        }
        arms.push_back(hir_match_arm{
            .pattern = std::move(*made),
            .guard = nullptr,
            .body = hir::make<hir_block>(source.span, k_unknown_type,
                                         std::move(stmts))});
        continue;
      }
    }
    if (i == 0 || !is_fallback(arm)) {
      const auto body_type = source.form == f::or_else ||
                                     source.form == f::try_operator
                                 ? k_unknown_type
                                 : type;
      if (auto done = arm_into(arm, subject, body_type, arms); !done) {
        return std::unexpected(done.error());
      }
      continue;
    }
    // The arm for anything else.
    auto made = ptr<hir_pattern>{};
    if (source.form == f::or_else || source.form == f::for_option) {
      auto other = other_variant(source.arms.front());
      if (!other.has_value()) {
        return std::unexpected(other.error());
      }
      made = std::move(*other);
    } else {
      made = hir::make<hir_wildcard_pattern>(arm.span);
    }
    auto body = ptr<hir_block>{};
    // A jump as `or else`'s fallback is the arm's statements.
    const auto *jumped =
        source.form == f::or_else && arm.body->result != nullptr &&
                arm.body->result->kind == core::node_kind::block
            ? static_cast<const core::block *>(arm.body->result.get())
            : nullptr;
    if (jumped != nullptr && jumped->result == nullptr &&
        jumped->statements.size() == 1 &&
        (jumped->statements[0]->kind == core::node_kind::return_stmt ||
         jumped->statements[0]->kind == core::node_kind::break_stmt ||
         jumped->statements[0]->kind == core::node_kind::continue_stmt)) {
      auto lowered = block(*jumped, k_unknown_type);
      if (!lowered.has_value()) {
        return std::unexpected(lowered.error());
      }
      body = std::move(*lowered);
    } else {
      auto lowered =
          block(*arm.body, source.form == f::or_else ? k_unknown_type : type);
      if (!lowered.has_value()) {
        return std::unexpected(lowered.error());
      }
      body = std::move(*lowered);
    }
    // The subject was moved into the test and nothing bound it.
    const auto key = source.form == f::or_else ? source.key
                                                : source.arms.front().key;
    if (key != node_key::none && drops_.schedule().unmatched_drops.contains(key)) {
      auto drops = ptr_vec<hir_node>{};
      auto dropped = drops_.build_drop_calls(subject, stype, source.span, drops);
      if (!dropped.has_value()) {
        return refuse_drop(dropped.error());
      }
      for (auto &stmt : body->stmts) {
        drops.push_back(std::move(stmt));
      }
      body->stmts = std::move(drops);
    }
    arms.push_back(hir_match_arm{
        .pattern = std::move(made), .guard = nullptr, .body = std::move(body)});
  }
  return hir::make<hir_match>(source.span, type, std::move(*value), symbol,
                              std::move(arms));
}

auto core_lowerer::let_pattern_into(const core::match_expr &source,
                                    node_key statement, ptr_vec<hir_node> &out)
    -> core_result<const core::block *> {
  const auto &arm = source.arms.front();
  if (arm.alternatives.empty() || arm.guard != nullptr) {
    return refuse("pattern let with a guard", source.span);
  }
  auto value = subject_value(source);
  if (!value.has_value()) {
    return std::unexpected(value.error());
  }
  // A `let` on a reference matches what it points at. Its bindings live in
  // the enclosing block, outside the node that tests the pattern, so the
  // dereference is written here rather than left to
  // `make_references_explicit`.
  const auto stype = hir_type(source.subject.type());
  for (std::size_t i = 0; i < source.subject_derefs; ++i) {
    const auto referent = facts_.types().entry((*value)->type).result;
    const auto at = (*value)->span;
    *value = hir::make<hir_unary>(at, referent, ast::unary_op::deref,
                                  std::move(*value));
  }
  const auto span = source.span;
  // A part that stays in its temporary is matched there.
  if (drops_.schedule().lent_subjects.contains(arm.key)) {
    const auto at = mint();
    const auto type = interning_types().ref_to(stype, false);
    out.push_back(hir::make<hir_let>(
        span, at, "<let subject place>",
        hir::make<hir_unary>(span, type, ast::unary_op::addr_of,
                             std::move(*value))));
    value = hir::make<hir_unary>(
        span, stype, ast::unary_op::deref,
        hir::make<hir_local_ref>(span, type, at, "<let subject place>"));
  }
  const auto symbol = mint();
  const auto name = std::string("<let subject>");
  names_.insert_or_assign(symbol, name);
  const place_fn subject = [symbol, stype, span, name]() -> ptr<hir_expr> {
    return hir::make<hir_local_ref>(span, stype, symbol, name);
  };
  // The bindings live in the enclosing block's scope.
  auto lets = arm_lets{};
  const auto part = open_arm(arm, subject, lets);
  auto made = arm_pattern(arm, part, whole_test, {}, lets);
  if (!made.has_value()) {
    return std::unexpected(made.error());
  }
  if (source.arms.size() == 1 && arm.alternatives.size() > 1) {
    // Which alternative held says what the names read, so the pattern is
    // tested though one of them always holds.
    out.push_back(hir::make<hir_let_else>(span, symbol, std::move(*value),
                                          std::move(*made), nullptr));
  } else if (source.arms.size() == 1) {
    out.push_back(hir::make<hir_let>(span, symbol, name, std::move(*value)));
  } else {
    auto otherwise = block(*source.arms[1].body, k_unknown_type);
    if (!otherwise.has_value()) {
      return std::unexpected(otherwise.error());
    }
    auto drops = ptr_vec<hir_node>{};
    if (arm.key != node_key::none &&
        drops_.schedule().unmatched_drops.contains(arm.key)) {
      auto dropped = drops_.build_drop_calls(subject, stype, span, drops);
      if (!dropped.has_value()) {
        return refuse_drop(dropped.error());
      }
    }
    if (auto ended = end_statement(statement, drops); !ended) {
      return std::unexpected(ended.error());
    }
    splice((*otherwise)->stmts, drops);
    (*otherwise)->stmts = std::move(drops);
    out.push_back(hir::make<hir_let_else>(span, symbol, std::move(*value),
                                          std::move(*made),
                                          std::move(*otherwise)));
  }
  splice(lets.names, out);
  splice(lets.taken, out);
  splice(lets.flags, out);
  // The temporaries of the `let` end once the pattern has taken its parts.
  if (auto ended = end_statement(statement, out); !ended) {
    return std::unexpected(ended.error());
  }
  return arm.body.get();
}

auto core_lowerer::loop_body_into(const core::match_arm &arm,
                                  const place_fn &element, const head_fn &head,
                                  const std::vector<pattern_step> &prefix,
                                  element_from from, ptr_vec<hir_node> &out)
    -> core_result<void> {
  const auto &bindings = arm.alternatives.front().bindings;
  const auto &first = head(arm.alternatives.front());
  const auto span = arm.span;
  const auto plain = arm.alternatives.size() == 1 &&
                     first.kind == core::pattern_test::form::any &&
                     bindings.size() == 1 &&
                     bindings.front().path.size() == prefix.size() &&
                     bindings.front().key != node_key::none &&
                     !drops_.schedule().leftover_drops.contains(first.key);
  if (plain) {
    const auto &binding = bindings.front();
    const auto symbol = declare(binding.symbol, binding.name);
    auto bound = hir::make<hir_let>(span, symbol, binding.name, element());
    if (binding.how == core::pattern_binding::mode::alias) {
      bound->how = hir_let::form::alias;
    }
    out.push_back(std::move(bound));
    if (from == element_from::iterator &&
        drops_.schedule().owned_bindings.contains(binding.key)) {
      own(binding.key, symbol);
      drops_.declare_flags(binding.key, span, out);
    }
  } else {
    // A destructuring head binds the element once, then reads the names
    // out of it.
    const auto symbol = mint();
    const auto name = std::format("<for subject {}>", symbol);
    names_.insert_or_assign(symbol, name);
    auto value = element();
    const auto type = value->type;
    auto bound = hir::make<hir_let>(span, symbol, name, std::move(value));
    if (from == element_from::container) {
      bound->how = hir_let::form::alias;
    }
    out.push_back(std::move(bound));
    const place_fn subject = [symbol, type, span, name]() -> ptr<hir_expr> {
      return hir::make<hir_local_ref>(span, type, symbol, name);
    };
    auto lets = arm_lets{};
    auto made = arm_pattern(arm, subject, head, prefix, lets);
    if (!made.has_value()) {
      return std::unexpected(made.error());
    }
    if (arm.alternatives.size() > 1) {
      out.push_back(hir::make<hir_let_else>(span, mint(), subject(),
                                            std::move(*made), nullptr));
    }
    splice(lets.names, out);
    splice(lets.taken, out);
    splice(lets.flags, out);
  }
  // The body's own block, spliced; a guard wraps it in an `if`.
  if (arm.body->key != node_key::none) {
    auto body = block(*arm.body, k_unknown_type);
    if (!body.has_value()) {
      return std::unexpected(body.error());
    }
    for (auto &stmt : (*body)->stmts) {
      out.push_back(std::move(stmt));
    }
    return {};
  }
  auto group = node_key::none;
  for (std::size_t i = 0; i < arm.body->statements.size(); ++i) {
    if (auto done = stmt_into(*arm.body->statements[i], out, std::nullopt);
        !done) {
      return done;
    }
    if (auto ended = end_group(arm.body->statements, i, group, out); !ended) {
      return ended;
    }
  }
  return {};
}

auto core_lowerer::for_element_into(const core::match_expr &source,
                                    ptr_vec<hir_node> &out)
    -> core_result<void> {
  if (source.arms.size() != 1 || source.arms[0].alternatives.empty()) {
    return refuse("loop element match", source.span);
  }
  auto element = place(source.subject, source.span);
  if (!element.has_value()) {
    return std::unexpected(element.error());
  }
  // The element is read once, by the one `let` that binds it.
  auto held = std::make_shared<ptr<hir_expr>>(std::move(*element));
  const place_fn read = [held]() -> ptr<hir_expr> { return std::move(*held); };
  const auto &arm = source.arms[0];
  // An element that moves cannot be taken out of the array or the slice, so
  // the names stand for it where it is.
  const auto stays =
      source.subject.root.kind != core::place_root::origin::temporary &&
      !facts_.is_copy(source.subject.type(), {});
  return loop_body_into(arm, read, whole_test, {},
                        stays ? element_from::container : element_from::copy,
                        out);
}

auto core_lowerer::while_let_into(const core::match_expr &source,
                                  node_key statement, ptr_vec<hir_node> &out)
    -> core_result<void> {
  using f = core::match_form;
  if (source.arms.size() != 2 || !is_fallback(source.arms[1])) {
    return refuse("while let shape", source.span);
  }
  // In a task, what the subject waits for runs at the top of every
  // iteration.
  auto hoisted = ptr_vec<hir_node>{};
  auto value = [&] {
    if (source.form == f::while_let && in_task_body_ && hoist_ != nullptr) {
      auto *const enclosing = std::exchange(hoist_, &hoisted);
      auto made = subject_value(source);
      hoist_ = enclosing;
      return made;
    }
    return subject_value(source);
  }();
  if (!value.has_value()) {
    return std::unexpected(value.error());
  }
  const auto symbol = mint();
  const auto name = subject_name(source.form);
  names_.insert_or_assign(symbol, name);
  const auto stype = subject_type(source);
  const auto span = source.span;
  const place_fn subject = [symbol, stype, span, name]() -> ptr<hir_expr> {
    return hir::make<hir_local_ref>(span, stype, symbol, name);
  };
  const auto &arm = source.arms.front();
  const auto &miss = *source.arms[1].body;
  if (miss.statements.size() != 1 ||
      miss.statements.front()->kind != core::node_kind::break_stmt) {
    return refuse("while let whose miss does not leave", source.span);
  }
  const auto left = drops_.schedule().exits.find(miss.statements.front()->key);
  const auto leaves_temporaries =
      ends_temporaries(statement) ||
      (left != drops_.schedule().exits.end() && !left->second.empty());
  if (source.form == f::for_next && leaves_temporaries) {
    return refuse("for loop whose `next` holds a temporary", source.span);
  }
  if (source.form == f::for_next) {
    const auto &test = arm.alternatives.front().test;
    if (test.parts.size() != 1) {
      return refuse("for loop with no element test", span);
    }
    const auto payload_type = hir_type(test.parts[0].subject_type);
    // A loop over a borrowed collection of `copy` elements gets each `&T`
    // from `iter` and binds the element it points at
    // (`iterator_loop_dispatch::copy_elements`): the name's path goes
    // through a dereference of the payload.
    const auto &head_bindings = arm.alternatives.front().bindings;
    const auto copied =
        test.parts[0].kind == core::pattern_test::form::any &&
        head_bindings.size() == 1 && head_bindings.front().path.size() == 2 &&
        head_bindings.front().path[1].kind == core::projection::step::deref;
    const auto element_type =
        copied ? hir_type(head_bindings.front().type) : payload_type;
    const place_fn element = [subject, element_type, payload_type, copied,
                              span]() -> ptr<hir_expr> {
      auto payload = ptr<hir_expr>(hir::make<hir_variant_payload>(
          span, payload_type, subject(), "some", 0));
      if (!copied) {
        return payload;
      }
      return hir::make<hir_unary>(span, element_type, ast::unary_op::deref,
                                  std::move(payload));
    };
    auto prefix = std::vector<pattern_step>{
        pattern_step{.kind = core::projection::step::variant_payload,
                     .index = 0,
                     .name = "some"}};
    if (copied) {
      prefix.push_back(pattern_step{
          .kind = core::projection::step::deref, .index = 0, .name = {}});
    }
    push_scope();
    auto stmts = ptr_vec<hir_node>{};
    auto done = loop_body_into(arm, element, payload_test, prefix,
                               element_from::iterator, stmts);
    pop_scope();
    if (!done.has_value()) {
      return done;
    }
    auto args = ptr_vec<hir_pattern>{};
    args.push_back(hir::make<hir_wildcard_pattern>(span));
    out.push_back(hir::make<hir_while_let>(
        span, std::move(*value), symbol,
        hir::make<hir_constructor_pattern>(span, "some", std::move(args)),
        hir::make<hir_block>(span, k_unknown_type, std::move(stmts))));
    return {};
  }
  auto arms = std::vector<hir_match_arm>{};
  if (auto done = arm_into(arm, subject, k_unknown_type, arms); !done) {
    return done;
  }
  const auto drops_unmatched =
      drops_.schedule().unmatched_drops.contains(arm.key);
  if (!drops_unmatched && !leaves_temporaries && hoisted.empty()) {
    out.push_back(hir::make<hir_while_let>(span, std::move(*value), symbol,
                                           std::move(arms[0].pattern),
                                           std::move(arms[0].body)));
    return {};
  }
  // A miss still owns the subject, or the subject's temporaries: `while true:
  // match subject: pattern => body, _ => drop them and break`. A subject that
  // waits for a task takes the same form, with the wait at the top of the
  // loop.
  auto exit = ptr_vec<hir_node>{};
  if (drops_unmatched) {
    auto dropped = drops_.build_drop_calls(subject, stype, span, exit);
    if (!dropped.has_value()) {
      return refuse_drop(dropped.error());
    }
  }
  if (auto left_loop = stmt_into(*miss.statements.front(), exit, std::nullopt);
      !left_loop) {
    return left_loop;
  }
  arms.push_back(hir_match_arm{
      .pattern = hir::make<hir_wildcard_pattern>(span),
      .guard = nullptr,
      .body = hir::make<hir_block>(span, k_unknown_type, std::move(exit))});
  auto body = std::move(hoisted);
  body.push_back(hir::make<hir_expr_stmt>(
      span, hir::make<hir_match>(span, k_unknown_type, std::move(*value),
                                 symbol, std::move(arms))));
  if (auto ended = end_statement(statement, body); !ended) {
    return ended;
  }
  out.push_back(hir::make<hir_while>(
      span,
      hir::make<hir_literal>(span, facts_.types().bool_type(),
                             token_kind::kw_true, "true"),
      hir::make<hir_block>(span, k_unknown_type, std::move(body))));
  return {};
}

} // namespace cinder::hir
