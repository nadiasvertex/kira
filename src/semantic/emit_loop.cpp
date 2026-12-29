#include <format>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "src/semantic/emit_builder.h"
#include "src/parser/ast_traversal.h"
#include "src/parser/operators.h"

/// `for` loops, comprehensions and run-time fills. Each is a `let` of its
/// loop state followed by a `while_loop`, as `hir::lower_for_stmt` and its
/// siblings build them; the loop variables are a one-arm `match` on the
/// element, so their binding modes follow the same rule as any pattern.
namespace cinder::core {

using semantic::type_kind;

namespace {

[[nodiscard]] auto local_root(const let &bound) -> place {
  auto p = place{};
  p.root.kind = place_root::origin::local;
  p.root.symbol = bound.symbol;
  p.root.name = bound.name;
  p.root.type = bound.type;
  return p;
}

} // namespace

auto body_builder::let_of(std::string name, type_id type, bool is_mut,
                          ptr<expr> value, source_span span) -> ptr<let> {
  auto made = make_node<let>(span);
  made->name = std::move(name);
  made->type = type;
  made->is_mut = is_mut;
  made->value = std::move(value);
  made->symbol = declare(made->name, type, is_mut);
  return made;
}

auto body_builder::read_local(const let &bound, source_span span)
    -> ptr<expr> {
  return use_of(local_root(bound), span);
}

auto body_builder::int_literal(std::uint64_t value, type_id type,
                               source_span span) -> ptr<expr> {
  auto lit = make_node<literal>(span, type);
  lit->token = token_kind::int_lit;
  lit->spelling = std::to_string(value);
  return lit;
}

auto body_builder::head_test(std::span<const ast::node *const> patterns,
                             type_id type, const std::vector<projection> &path,
                             binding_context &context,
                             std::vector<pattern_binding> &bindings)
    -> result<pattern_test> {
  if (patterns.size() == 1) {
    return test_of(*patterns.front(), type, path, context, bindings);
  }
  // `for k, v in ...`: the patterns test the elements of a tuple.
  const auto &entry = src_.types.entry(type);
  if (entry.kind != type_kind::tuple_kind ||
      entry.args.size() != patterns.size()) {
    return fail("for_stmt",
                std::format("{} loop patterns against `{}`", patterns.size(),
                            src_.types.display(type)),
                patterns.front()->span);
  }
  auto test = pattern_test{};
  test.kind = pattern_test::form::tuple;
  test.span = patterns.front()->span;
  test.subject_type = type;
  for (std::size_t i = 0; i < patterns.size(); ++i) {
    auto step = projection{};
    step.kind = projection::step::tuple_element;
    step.type = entry.args[i];
    step.index = i;
    auto element_path = std::vector<projection>{};
    for (const auto &existing : path) {
      auto copy = projection{};
      copy.kind = existing.kind;
      copy.type = existing.type;
      copy.name = existing.name;
      copy.index = existing.index;
      element_path.push_back(std::move(copy));
    }
    element_path.push_back(std::move(step));
    CORE_TRY(part, test_of(*patterns[i], entry.args[i], element_path, context,
                           bindings));
    test.parts.push_back(std::move(part));
  }
  return test;
}

auto body_builder::bind_element(place element,
                                std::span<const ast::node *const> patterns,
                                const loop_body &body, source_span span)
    -> result<ptr<expr>> {
  auto context = binding_context{};
  context.subject_access = access_of(element);
  context.subject_type = element.type();
  const auto build = [&]() -> result<pattern_alternative> {
    auto alternative = pattern_alternative{};
    CORE_TRY(test, head_test(patterns, element.type(), {}, context,
                             alternative.bindings));
    alternative.test = std::move(test);
    return alternative;
  };
  CORE_TRY(alternatives, alternatives_from(build, context, span));
  CORE_TRY(arm, arm_of(std::move(alternatives), nullptr, body, span, nullptr));
  auto made = make_node<match_expr>(span, unit_type());
  made->subject = std::move(element);
  made->form = match_form::for_element;
  made->arms.push_back(std::move(arm));
  return ptr<expr>(std::move(made));
}

auto body_builder::next_loop(ptr<expr> next, type_id element_type,
                             std::span<const ast::node *const> patterns,
                             const loop_body &body, source_span span,
                             bool copied) -> result<ptr<stmt>> {
  // `while_loop{null, match next: @some(x) => body, _ => break}`
  const auto option_type = next->type;
  CORE_TRY(some, variant_index(option_type, "some", span));
  auto context = binding_context{};
  auto subject = temporary(std::move(next));
  context.subject_access = access_of(subject);
  context.subject_type = option_type;
  auto step = projection{};
  step.kind = projection::step::variant_payload;
  step.type = copied ? src_.types.ref_to(element_type, false)
                     : element_type;
  step.name = "some";
  auto path = std::vector<projection>{};
  path.push_back(std::move(step));
  if (copied) {
    auto through = projection{};
    through.kind = projection::step::deref;
    through.type = element_type;
    path.push_back(std::move(through));
  }
  const auto build = [&]() -> result<pattern_alternative> {
    auto alternative = pattern_alternative{};
    alternative.test.kind = pattern_test::form::variant;
    alternative.test.span = span;
    alternative.test.subject_type = option_type;
    alternative.test.variant_index = some;
    CORE_TRY(part, head_test(patterns, element_type, path, context,
                             alternative.bindings));
    if (copied) {
      // The payload is the `&T`, and the pattern binds the `T` behind it: a
      // name directly, a destructuring pattern through a `deref` test.
      if (part.kind == pattern_test::form::any) {
        part.subject_type = path.front().type;
      } else {
        auto through = pattern_test{};
        through.kind = pattern_test::form::deref;
        through.span = part.span;
        through.subject_type = path.front().type;
        through.disjoint = part.disjoint;
        through.parts.push_back(std::move(part));
        part = std::move(through);
      }
    }
    alternative.test.parts.push_back(std::move(part));
    return alternative;
  };
  CORE_TRY(alternatives, alternatives_from(build, context, span));
  CORE_TRY(arm, arm_of(std::move(alternatives), nullptr, body, span, nullptr));
  auto matched = make_node<match_expr>(span, unit_type());
  matched->subject = std::move(subject);
  matched->form = match_form::for_next;
  matched->arms.push_back(std::move(arm));
  auto stop = make_node<block>(span, unit_type());
  stop->statements.push_back(make_node<jump>(node_kind::break_stmt, span));
  matched->arms.push_back(fallback_arm(option_type, std::move(stop), span));
  auto loop = make_node<while_loop>(span);
  loop->body = make_node<block>(span, unit_type());
  loop->body->statements.push_back(expr_stmt_of(std::move(matched), span));
  return ptr<stmt>(std::move(loop));
}

auto body_builder::counting_loop(const let &counter, ptr<expr> bound,
                                 ptr<block> body, source_span span)
    -> ptr<while_loop> {
  const auto type = counter.type;
  // Without a bound, only a `break` ends the loop.
  auto condition = ptr<primitive>{};
  if (bound != nullptr) {
    condition = make_node<primitive>(span, src_.types.bool_type());
    condition->binary = ast::binary_op::lt;
    condition->operands.push_back(read_local(counter, span));
    condition->operands.push_back(std::move(bound));
  }
  // The increment is the loop's step, so `continue` still advances.
  auto next = make_node<primitive>(span, type);
  next->binary = ast::binary_op::add;
  next->operands.push_back(read_local(counter, span));
  next->operands.push_back(int_literal(1, type, span));
  auto advance = make_node<assign>(span);
  advance->target = local_root(counter);
  advance->value = std::move(next);
  auto loop = make_node<while_loop>(span);
  loop->condition = std::move(condition);
  loop->body = std::move(body);
  loop->step = make_node<block>(span, unit_type());
  loop->step->statements.push_back(std::move(advance));
  return loop;
}

auto body_builder::closed_counting_loop(const let &counter, const let &last,
                                        ptr<block> body, source_span span)
    -> std::pair<ptr<let>, ptr<while_loop>> {
  const auto compare = [&](ast::binary_op op) -> ptr<expr> {
    auto test = make_node<primitive>(span, src_.types.bool_type());
    test->binary = op;
    test->operands.push_back(read_local(counter, span));
    test->operands.push_back(read_local(last, span));
    return test;
  };
  auto more = let_of("<for more>", src_.types.bool_type(), true,
                     compare(ast::binary_op::lt_eq), span);
  auto loop = counting_loop(counter, nullptr, std::move(body), span);
  loop->condition = read_local(*more, span);
  auto again = make_node<assign>(span);
  again->target = local_root(*more);
  again->value = compare(ast::binary_op::lt);
  auto advance = make_node<if_expr>(span, unit_type());
  advance->condition = read_local(*more, span);
  advance->then_branch = std::move(loop->step);
  loop->step = make_node<block>(span, unit_type());
  loop->step->statements.push_back(std::move(again));
  loop->step->statements.push_back(expr_stmt_of(std::move(advance), span));
  return {std::move(more), std::move(loop)};
}

auto body_builder::container_len(place container, source_span span)
    -> result<ptr<expr>> {
  const auto type = container.type();
  auto args = ptr_vec<expr>{};
  if (src_.types.is_view(type) && is_copy(type)) {
    args.push_back(use_of(std::move(container), span));
  } else {
    CORE_TRY(lent, lend(std::move(container), 0,
                        src_.types.ref_to(type, false), span));
    args.push_back(std::move(lent));
  }
  return intrinsic_call("len", src_.types.usize_type(), std::move(args),
                        {}, span);
}

auto body_builder::loop_of(const ast::expr &iterable,
                           std::span<const ast::node *const> patterns,
                           const semantic::iterator_loop_dispatch *dispatch,
                           const loop_body &body, source_span span,
                           const void *handle_key, const void *loop_key)
    -> result<ptr<expr>> {
  push_scope();
  auto made = make_node<block>(span, unit_type());
  made->key = key_of(handle_key);
  auto built = [&]() -> result<void> {
    // Integers written in the loop's head: `let start; let end; let mut i =
    // start; while i < end`, or `closed_counting_loop` for `start..=end`.
    // Characters go through the range's iterator.
    if (dispatch == nullptr && iterable.kind == ast::node_kind::binary_expr) {
      const auto &range = ast::cast<const ast::binary_expr>(iterable);
      if (ast::is_range(range.op)) {
        if (range.lhs == nullptr) {
          return fail("for_stmt", "a range has no start", span);
        }
        CORE_TRY(start_type, type_of(*range.lhs));
        auto bound_type = strip_refs(start_type);
        if (src_.types.is_never(bound_type) && range.rhs != nullptr) {
          CORE_TRY(end_type, type_of(*range.rhs));
          bound_type = strip_refs(end_type);
        }
        CORE_TRY(start, operand_value(*range.lhs, bound_type));
        auto end_let = ptr<let>{};
        auto end = ptr<expr>{};
        if (range.rhs != nullptr) {
          CORE_TRY(written_end, operand_value(*range.rhs, bound_type));
          end = std::move(written_end);
        }
        auto start_let =
            let_of("<for start>", bound_type, false, std::move(start), span);
        if (end != nullptr) {
          end_let =
              let_of("<for end>", bound_type, false, std::move(end), span);
        }
        auto index_let = let_of("<for index>", bound_type, true,
                                read_local(*start_let, span), span);
        CORE_TRY(matched,
                 bind_element(local_root(*index_let), patterns, body, span));
        auto loop_body_block = make_node<block>(span, unit_type());
        loop_body_block->statements.push_back(
            expr_stmt_of(std::move(matched), span));
        auto more_let = ptr<let>{};
        auto loop = ptr<while_loop>{};
        if (range.op == ast::binary_op::range_inclusive) {
          std::tie(more_let, loop) = closed_counting_loop(
              *index_let, *end_let, std::move(loop_body_block), span);
        } else {
          loop = counting_loop(
              *index_let,
              end_let != nullptr ? read_local(*end_let, span) : ptr<expr>{},
              std::move(loop_body_block), span);
        }
        made->statements.push_back(std::move(start_let));
        if (end_let != nullptr) {
          made->statements.push_back(std::move(end_let));
        }
        made->statements.push_back(std::move(index_let));
        if (more_let != nullptr) {
          made->statements.push_back(std::move(more_let));
        }
        loop->key = key_of(loop_key);
        made->statements.push_back(std::move(loop));
        return {};
      }
    }
    CORE_TRY(iterable_type, type_of(iterable));
    const auto &entry = src_.types.entry(iterable_type);
    const auto generic_named = [&](std::string_view name) {
      return entry.kind == type_kind::builtin_generic_kind && entry.name == name;
    };
    // An `option`: the body runs once on `@some(x)`.
    if (generic_named("option")) {
      if (entry.args.size() != 1) {
        return fail("for_stmt", "an `option` with no element type", span);
      }
      CORE_TRY(subject, place_of(iterable));
      CORE_TRY(some, variant_index(iterable_type, "some", span));
      auto context = binding_context{};
      context.subject_access = access_of(subject);
      context.subject_type = iterable_type;
      auto step = projection{};
      step.kind = projection::step::variant_payload;
      step.type = entry.args[0];
      step.name = "some";
      auto path = std::vector<projection>{};
      path.push_back(std::move(step));
      const auto element_type = entry.args[0];
      const auto build = [&]() -> result<pattern_alternative> {
        auto alternative = pattern_alternative{};
        alternative.test.kind = pattern_test::form::variant;
        alternative.test.span = span;
        alternative.test.subject_type = iterable_type;
        alternative.test.variant_index = some;
        CORE_TRY(part, head_test(patterns, element_type, path, context,
                                 alternative.bindings));
        alternative.test.parts.push_back(std::move(part));
        return alternative;
      };
      CORE_TRY(alternatives, alternatives_from(build, context, span));
      CORE_TRY(arm,
               arm_of(std::move(alternatives), nullptr, body, span, nullptr));
      auto matched = make_node<match_expr>(span, unit_type());
      matched->subject = std::move(subject);
      matched->form = match_form::for_option;
      matched->subject_key = key_of(&iterable);
      matched->arms.push_back(std::move(arm));
      matched->arms.push_back(
          fallback_arm(iterable_type, make_node<block>(span, unit_type()), span));
      made->statements.push_back(expr_stmt_of(std::move(matched), span));
      return {};
    }
    // A generator, or a `&mut` of one, which the loop advances:
    // `let mut g = e; while: match generator_next(&mut g)`.
    auto generator_type = iterable_type;
    auto derefs = std::size_t{0};
    while (is_ref(generator_type) && src_.types.entry(generator_type).is_mut) {
      generator_type = src_.types.entry(generator_type).result;
      ++derefs;
    }
    if (const auto generator = src_.types.entry(generator_type);
        generator.kind == type_kind::builtin_generic_kind &&
        generator.name == "generator") {
      if (generator.args.empty()) {
        return fail("for_stmt", "a generator with no item type", span);
      }
      CORE_TRY(handle, value_of(iterable));
      auto handle_let =
          let_of("<for iterator>", iterable_type, true, std::move(handle), span);
      handle_let->binding_key = key_of(handle_key);
      // The checker never names `option[T]` for a loop over a generator,
      // so it may have no shape yet. The shape of an `option` is fixed by
      // the language: `some(T)`, then `none`.
      const auto item_type = generator.args[0];
      const auto option_type =
          src_.types.builtin_generic("option", {item_type});
      if (!src_.shapes.contains(option_type)) {
        auto shape = semantic::aggregate_shape{};
        shape.variants.push_back(
            semantic::variant_shape{.name = "some", .payload = {item_type}});
        shape.variants.push_back(
            semantic::variant_shape{.name = "none", .payload = {}});
        src_.shapes.emplace(option_type, std::move(shape));
      }
      auto args = ptr_vec<expr>{};
      CORE_TRY(handle_arg, lend(local_root(*handle_let), derefs,
                                src_.types.ref_to(generator_type, true), span));
      args.push_back(std::move(handle_arg));
      auto next = intrinsic_call("generator_next", option_type, std::move(args),
                                 {}, span);
      CORE_TRY(loop,
               next_loop(std::move(next), item_type, patterns, body, span));
      made->statements.push_back(std::move(handle_let));
      loop->key = key_of(loop_key);
      made->statements.push_back(std::move(loop));
      return {};
    }
    // An iterator, or a collection through `into_iter`/`iter`/`iter_mut`.
    if (dispatch != nullptr) {
      CORE_TRY(element_type, settle(dispatch->element_type, span));
      auto handle = ptr<expr>{};
      if (dispatch->adapter_decl != nullptr) {
        CORE_TRY(adapter,
                 callee_of(
                     semantic::resolved_callee{
                         .decl = dispatch->adapter_decl,
                         .owner_module = dispatch->adapter_owner_module,
                         .impl_target_type = dispatch->adapter_impl_target_type,
                         .receiver = nullptr,
                         .trait = nullptr,
                         .template_args = dispatch->adapter_template_args,
                         .bound = dispatch->adapter_bound},
                     span));
        const auto params = src_.types.entry(adapter.signature).args;
        if (params.size() != 1) {
          return fail("missing record: for_iterator_dispatches",
                      "the adapter does not take one parameter", span);
        }
        auto args = ptr_vec<expr>{};
        CORE_TRY(argument, operand_argument(iterable, params[0]));
        args.push_back(std::move(argument));
        handle = direct_call(std::move(adapter), std::move(args), span);
      } else {
        CORE_TRY(value, value_of(iterable));
        handle = std::move(value);
      }
      const auto handle_type = handle->type;
      auto handle_let =
          let_of("<for iterator>", handle_type, true, std::move(handle), span);
      handle_let->binding_key = key_of(handle_key);
      CORE_TRY(next_target,
               callee_of(
                   semantic::resolved_callee{
                       .decl = dispatch->decl,
                       .owner_module = dispatch->owner_module,
                       .impl_target_type = dispatch->impl_target_type,
                       .receiver = nullptr,
                       .trait = nullptr,
                       .template_args = dispatch->template_args,
                       .bound = dispatch->bound},
                   span));
      const auto params = src_.types.entry(next_target.signature).args;
      if (params.size() != 1) {
        return fail("missing record: for_iterator_dispatches",
                    "`next` does not take one parameter", span);
      }
      auto args = ptr_vec<expr>{};
      // A loop over `&mut it` advances the iterator the reference points at.
      auto reads = std::size_t{0};
      for (auto held = handle_type; is_ref(held);
           held = src_.types.entry(held).result) {
        ++reads;
      }
      CORE_TRY(handle_arg,
               lend(local_root(*handle_let), reads, params[0], span));
      args.push_back(std::move(handle_arg));
      auto next = direct_call(std::move(next_target), std::move(args), span);
      CORE_TRY(loop, next_loop(std::move(next), element_type, patterns, body,
                               span, dispatch->copy_elements));
      made->statements.push_back(std::move(handle_let));
      loop->key = key_of(loop_key);
      made->statements.push_back(std::move(loop));
      return {};
    }
    // A container indexed by a counter: `let c = e; let mut i = 0;
    // while i < len(c): match c[i]`. `str` decodes scalars instead.
    CORE_TRY(container, value_of(iterable));
    // The loop owns an array it is given, and drops it at its end. A `mut` name
    // of an element changes it there.
    auto container_let = let_of("<for container>", iterable_type, true,
                                std::move(container), span);
    container_let->binding_key = key_of(handle_key);
    const auto stripped = strip_refs(iterable_type);
    const auto &stripped_entry = src_.types.entry(stripped);
    const auto usize = src_.types.usize_type();
    // The counter indexes what the container refers to, through the
    // layers the checker recorded.
    const auto through = through_of(iterable);
    CORE_CHECK(read_through(local_root(*container_let), through, span));
    auto container_place = [&]() {
      auto p = local_root(*container_let);
      for (std::uint8_t i = 0; i < through->derefs; ++i) {
        add_deref(p);
      }
      return p;
    };
    if (stripped_entry.kind == type_kind::builtin_kind &&
        stripped_entry.name == "str") {
      auto cursor_let =
          let_of("<for cursor>", usize, true, int_literal(0, usize, span), span);
      const auto char_type = src_.types.char_type();
      const auto str_arg = [&]() { return use_of(container_place(), span); };
      auto decode_args = ptr_vec<expr>{};
      decode_args.push_back(str_arg());
      decode_args.push_back(read_local(*cursor_let, span));
      auto decoded = intrinsic_call("str_decode_scalar", char_type,
                                    std::move(decode_args), {}, span);
      CORE_TRY(matched, bind_element(temporary(std::move(decoded)), patterns,
                                     body, span));
      auto loop_body_block = make_node<block>(span, unit_type());
      loop_body_block->statements.push_back(
          expr_stmt_of(std::move(matched), span));
      auto condition = make_node<primitive>(span, src_.types.bool_type());
      condition->binary = ast::binary_op::lt;
      condition->operands.push_back(read_local(*cursor_let, span));
      CORE_TRY(len, container_len(container_place(), span));
      condition->operands.push_back(std::move(len));
      auto width_args = ptr_vec<expr>{};
      width_args.push_back(str_arg());
      width_args.push_back(read_local(*cursor_let, span));
      auto advance_value = make_node<primitive>(span, usize);
      advance_value->binary = ast::binary_op::add;
      advance_value->operands.push_back(read_local(*cursor_let, span));
      advance_value->operands.push_back(intrinsic_call(
          "str_scalar_width", usize, std::move(width_args), {}, span));
      auto advance = make_node<assign>(span);
      advance->target = local_root(*cursor_let);
      advance->value = std::move(advance_value);
      auto loop = make_node<while_loop>(span);
      loop->condition = std::move(condition);
      loop->body = std::move(loop_body_block);
      loop->step = make_node<block>(span, unit_type());
      loop->step->statements.push_back(std::move(advance));
      made->statements.push_back(std::move(container_let));
      made->statements.push_back(std::move(cursor_let));
      loop->key = key_of(loop_key);
      made->statements.push_back(std::move(loop));
      return {};
    }
    auto element_type = k_unknown_type;
    auto bound = ptr<expr>{};
    if (stripped_entry.kind == type_kind::array_kind) {
      element_type = stripped_entry.result;
      if (stripped_entry.array_size.has_value()) {
        bound = int_literal(*stripped_entry.array_size, usize, span);
      } else {
        // The length is a parameter of this template.
        CORE_TRY(len, container_len(container_place(), span));
        bound = std::move(len);
      }
    } else if (stripped_entry.kind == type_kind::builtin_generic_kind &&
               (stripped_entry.name == "slice" ||
                stripped_entry.name == "slice_mut") &&
               stripped_entry.args.size() == 1) {
      element_type = stripped_entry.args[0];
      CORE_TRY(len, container_len(container_place(), span));
      bound = std::move(len);
    } else if (stripped_entry.kind == type_kind::type_param_kind &&
               stripped == iterable_type) {
      // A loop over a parameter bounded by `iterator[E]` or
      // `into_iterator[E]` has a route through the bound.
      return fail("for over a type parameter",
                  std::format("`{}` has no `iterator` bound to call `next` "
                              "through",
                              src_.types.display(iterable_type)),
                  span);
    } else {
      return fail("for_stmt",
                  std::format("`{}` has no iterator",
                              src_.types.display(iterable_type)),
                  span);
    }
    auto index_let =
        let_of("<for index>", usize, true, int_literal(0, usize, span), span);
    auto element = container_place();
    auto step = projection{};
    step.kind = projection::step::element;
    step.type = element_type;
    step.subscript = read_local(*index_let, span);
    element.path.push_back(std::move(step));
    CORE_TRY(matched, bind_element(std::move(element), patterns, body, span));
    auto loop_body_block = make_node<block>(span, unit_type());
    loop_body_block->statements.push_back(expr_stmt_of(std::move(matched), span));
    auto loop = counting_loop(*index_let, std::move(bound),
                              std::move(loop_body_block), span);
    made->statements.push_back(std::move(container_let));
    made->statements.push_back(std::move(index_let));
    loop->key = key_of(loop_key);
    made->statements.push_back(std::move(loop));
    return {};
  }();
  pop_scope();
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::guarded_body(const ast::expr *guard,
                                const std::vector<ast::ptr<ast::node>> &stmts,
                                source_span span) -> result<ptr<block>> {
  if (guard == nullptr) {
    return block_of(stmts, span, unit_type());
  }
  CORE_TRY(condition, value_as(*guard, src_.types.bool_type()));
  CORE_TRY(inner, block_of(stmts, span, unit_type()));
  auto check = make_node<if_expr>(span, unit_type());
  check->condition = std::move(condition);
  check->then_branch = std::move(inner);
  auto made = make_node<block>(span, unit_type());
  // The loop variable's scope, keyed apart from the body's own block: what
  // it binds drops here whether the guard keeps the element or skips it.
  made->key = key_of(guard);
  made->statements.push_back(expr_stmt_of(std::move(check), span));
  return made;
}

auto body_builder::for_of(const ast::for_stmt &loop) -> result<ptr<stmt>> {
  if (loop.iterable == nullptr || loop.patterns.empty()) {
    return fail("for_stmt", "no iterable or loop variable", loop.span);
  }
  auto patterns = std::vector<const ast::node *>{};
  for (const auto &pattern : loop.patterns) {
    if (pattern == nullptr || pattern->has_error) {
      return fail("error node", "a loop pattern carries a parse error",
                  loop.span);
    }
    patterns.push_back(pattern.get());
  }
  const auto found = src_.settled(src_.for_iterator_dispatches, &loop);
  const auto *dispatch =
      found.has_value() ? &(*found) : nullptr;
  CORE_TRY(made, loop_of(*loop.iterable, patterns, dispatch,
                         [&]() -> result<ptr<block>> {
                           return guarded_body(loop.guard.get(), loop.body,
                                               loop.span);
                         },
                         loop.span, &loop.iterable, &loop));
  return expr_stmt_of(std::move(made), loop.span);
}

auto body_builder::list_builder_call(const semantic::resolved_callee &resolved,
                                     ptr_vec<expr> args, source_span span)
    -> result<ptr<expr>> {
  CORE_TRY(target, callee_of(resolved, span));
  const auto params = src_.types.entry(target.signature).args;
  if (params.size() != args.size()) {
    return fail("missing record: comprehension_dispatches",
                std::format("`{}` takes {} parameters, given {}", target.name,
                            params.size(), args.size()),
                span);
  }
  for (std::size_t i = 0; i < args.size(); ++i) {
    CORE_TRY(converted, exactly(std::move(args[i]), params[i]));
    args[i] = std::move(converted);
  }
  return direct_call(std::move(target), std::move(args), span);
}

auto body_builder::push_onto(const let &acc,
                             const semantic::comprehension_dispatch &dispatch,
                             ptr<expr> value, source_span span)
    -> result<ptr<stmt>> {
  CORE_TRY(target, callee_of(dispatch.push_callee, span));
  const auto params = src_.types.entry(target.signature).args;
  if (params.size() != 2) {
    return fail("missing record: comprehension_dispatches",
                "`push` does not take two parameters", span);
  }
  auto args = ptr_vec<expr>{};
  CORE_TRY(receiver, lend(local_root(acc), 0, params[0], span));
  args.push_back(std::move(receiver));
  CORE_TRY(converted, exactly(std::move(value), params[1]));
  args.push_back(std::move(converted));
  return expr_stmt_of(direct_call(std::move(target), std::move(args), span),
                      span);
}

auto body_builder::comprehension_of(const ast::for_expr &comprehension)
    -> result<ptr<expr>> {
  const auto found =
      src_.settled(src_.comprehension_dispatches, &comprehension);
  if (!found.has_value()) {
    return fail("missing record: comprehension_dispatches",
                "a comprehension with no `new`/`push`", comprehension.span);
  }
  if (comprehension.yield_expr == nullptr || comprehension.clauses.empty()) {
    return fail("for_expr", "no yield or no clauses", comprehension.span);
  }
  const auto &dispatch = (*found);
  const auto span = comprehension.span;
  CORE_TRY(type, type_of(comprehension));
  push_scope();
  auto made = make_node<block>(span, type);
  auto built = [&]() -> result<void> {
    CORE_TRY(fresh, list_builder_call(dispatch.new_callee, {}, span));
    auto acc = let_of("<comprehension result>", fresh->type, true,
                      std::move(fresh), span);
    // The drop schedule names it here when a part leaves the function.
    acc->binding_key = key_of(&comprehension.yield_expr);
    // The innermost body pushes the yield; each clause wraps the next.
    std::function<result<ptr<block>>(std::size_t)> clause_body =
        [&](std::size_t index) -> result<ptr<block>> {
      if (index == comprehension.clauses.size()) {
        auto inner = make_node<block>(span, unit_type());
        CORE_TRY(value, value_of(*comprehension.yield_expr));
        CORE_TRY(push, push_onto(*acc, dispatch, std::move(value), span));
        if (comprehension.guard == nullptr) {
          inner->statements.push_back(std::move(push));
          return inner;
        }
        CORE_TRY(condition,
                 value_as(*comprehension.guard, src_.types.bool_type()));
        auto then_branch = make_node<block>(span, unit_type());
        then_branch->statements.push_back(std::move(push));
        auto check = make_node<if_expr>(span, unit_type());
        check->condition = std::move(condition);
        check->then_branch = std::move(then_branch);
        inner->statements.push_back(expr_stmt_of(std::move(check), span));
        return inner;
      }
      const auto &clause = comprehension.clauses[index];
      if (clause.iterable == nullptr || clause.patterns.empty()) {
        return fail("for_expr", "a clause with no iterable or variable", span);
      }
      auto patterns = std::vector<const ast::node *>{};
      for (const auto &pattern : clause.patterns) {
        if (pattern == nullptr || pattern->has_error) {
          return fail("error node", "a loop pattern carries a parse error",
                      span);
        }
        patterns.push_back(pattern.get());
      }
      const auto record = src_.settled(src_.comprehension_iterator_dispatches,
          static_cast<const ast::node *>(clause.iterable.get()));
      const auto *loop_dispatch =
          record.has_value()
              ? &(*record)
              : nullptr;
      // The clause's body is the scope its variables are dropped at the
      // end of, which the drop schedule names by the clause.
      const auto scoped_body = [&]() -> result<ptr<block>> {
        CORE_TRY(inner, clause_body(index + 1));
        auto scoped = make_node<block>(span, unit_type());
        scoped->key = key_of(&clause);
        scoped->statements = std::move(inner->statements);
        return scoped;
      };
      CORE_TRY(loop, loop_of(*clause.iterable, patterns, loop_dispatch,
                             scoped_body, clause.iterable->span,
                             &clause.iterable, &clause));
      auto wrapper = make_node<block>(span, unit_type());
      wrapper->statements.push_back(expr_stmt_of(std::move(loop), span));
      return wrapper;
    };
    CORE_TRY(loops, clause_body(0));
    const auto acc_type = acc->type;
    auto result_place = local_root(*acc);
    made->statements.push_back(std::move(acc));
    made->statements.push_back(expr_stmt_of(std::move(loops), span));
    CORE_TRY(result_value, exactly(use_of(std::move(result_place), span), type));
    (void)acc_type;
    made->result = std::move(result_value);
    return {};
  }();
  pop_scope();
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::runtime_fill_of(const ast::array_expr &array,
                                   const semantic::comprehension_dispatch
                                       &dispatch) -> result<ptr<expr>> {
  if (array.fill_value == nullptr || array.fill_count == nullptr) {
    return fail("array_expr", "a fill literal needs a value and a count",
                array.span);
  }
  const auto span = array.span;
  CORE_TRY(type, type_of(array));
  const auto usize = src_.types.usize_type();
  push_scope();
  auto made = make_node<block>(span, type);
  auto built = [&]() -> result<void> {
    CORE_TRY(fresh, list_builder_call(dispatch.new_callee, {}, span));
    auto acc =
        let_of("<fill result>", fresh->type, true, std::move(fresh), span);
    // The drop schedule names it here when a part leaves the function.
    acc->binding_key = key_of(&array.fill_value);
    CORE_TRY(count, value_as(*array.fill_count, usize));
    auto count_let = let_of("<fill count>", usize, false, std::move(count), span);
    auto index_let =
        let_of("<fill index>", usize, true, int_literal(0, usize, span), span);
    CORE_TRY(value, value_of(*array.fill_value));
    CORE_TRY(push, push_onto(*acc, dispatch, std::move(value), span));
    auto body = make_node<block>(span, unit_type());
    body->statements.push_back(std::move(push));
    auto loop = counting_loop(*index_let, read_local(*count_let, span),
                              std::move(body), span);
    auto result_place = local_root(*acc);
    made->statements.push_back(std::move(acc));
    made->statements.push_back(std::move(count_let));
    made->statements.push_back(std::move(index_let));
    made->statements.push_back(std::move(loop));
    CORE_TRY(result_value, exactly(use_of(std::move(result_place), span), type));
    made->result = std::move(result_value);
    return {};
  }();
  pop_scope();
  if (!built.has_value()) {
    return std::unexpected(built.error());
  }
  return ptr<expr>(std::move(made));
}

} // namespace cinder::core
