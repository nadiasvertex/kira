// String interpolation (spec/unified-checker-plan.md, phase 2).
//
// Each `{value:spec}` segment is rendered by the `std.fmt` helper the
// checker named in its `interp_dispatches` entry, with the arguments the
// entry lists and a `format_spec` built from the written spec, and the
// pieces are joined left to right with the `rt_str_concat` intrinsic.

#include <algorithm>
#include <format>
#include <string>
#include <utility>
#include <variant>

#include "src/semantic/emit_builder.h"
#include "src/parser/text_escape.h"

namespace cinder::core {

namespace {

/// A `char_lit` spelling for one ASCII byte (lowering's
/// `quote_char_for_literal`).
auto quote_char(char c) -> std::string {
  switch (c) {
  case '\'':
    return "'\\''";
  case '\\':
    return "'\\\\'";
  case '\n':
    return "'\\n'";
  case '\t':
    return "'\\t'";
  case '\r':
    return "'\\r'";
  case '\0':
    return "'\\0'";
  default:
    return std::string("'") + c + "'";
  }
}

} // namespace

auto body_builder::fmt_call(const semantic::resolved_callee &helper,
                            ptr_vec<expr> args, source_span span)
    -> result<ptr<expr>> {
  CORE_TRY(target, callee_of(helper, span));
  const auto params = src_.types.entry(target.signature).args;
  if (params.size() != args.size()) {
    return fail("interpolated_string_expr",
                std::format("`std.fmt.{}` takes {} arguments",
                            helper.decl->name, params.size()),
                span);
  }
  for (std::size_t i = 0; i < args.size(); ++i) {
    CORE_TRY(fitted, text_piece(std::move(args[i]), params[i]));
    args[i] = std::move(fitted);
  }
  return direct_call(std::move(target), std::move(args), span);
}

auto body_builder::format_spec_of(const ast::interp_segment &seg,
                                  source_span span) -> result<ptr<expr>> {
  const auto &fmt = src_.fmt_types;
  const auto usize = src_.types.usize_type();
  const auto variant = [&](type_id type, std::string_view name,
                           ptr<expr> payload) -> result<ptr<expr>> {
    CORE_TRY(index, variant_index(type, name, span));
    auto made = make_node<variant_init>(span, type);
    made->variant = std::string(name);
    made->variant_index = index;
    if (payload != nullptr) {
      made->payload.push_back(std::move(payload));
    }
    return ptr<expr>(std::move(made));
  };
  // A width or precision: absent, a literal, or a `usize` expression.
  const auto slot =
      [&](const std::variant<std::monostate, size_t, ast::ptr<ast::expr>>
              &written) -> result<ptr<expr>> {
    if (const auto *literal = std::get_if<size_t>(&written)) {
      return variant(fmt.option_usize, "some",
                     int_literal(*literal, usize, span));
    }
    if (const auto *dynamic = std::get_if<ast::ptr<ast::expr>>(&written);
        dynamic != nullptr && *dynamic != nullptr) {
      CORE_TRY(value, value_as(**dynamic, usize));
      return variant(fmt.option_usize, "some", std::move(value));
    }
    return variant(fmt.option_usize, "none", nullptr);
  };
  const auto has = seg.has_spec;
  auto values = ptr_vec<expr>{};
  auto names = std::vector<std::string>{};
  const auto add = [&](std::string name, ptr<expr> value) {
    names.push_back(std::move(name));
    values.push_back(std::move(value));
  };
  auto fill = make_node<literal>(span, src_.types.char_type());
  fill->token = token_kind::char_lit;
  fill->spelling = quote_char(has ? seg.spec.fill : ' ');
  add("fill", std::move(fill));
  if (has && seg.spec.align.has_value()) {
    const auto *name = *seg.spec.align == ast::format_align::left    ? "left"
                       : *seg.spec.align == ast::format_align::right ? "right"
                                                                      : "center";
    CORE_TRY(mode, variant(fmt.align_mode, name, nullptr));
    CORE_TRY(align, variant(fmt.option_align_mode, "some", std::move(mode)));
    add("align", std::move(align));
  } else {
    CORE_TRY(align, variant(fmt.option_align_mode, "none", nullptr));
    add("align", std::move(align));
  }
  const auto *sign = !has ? "negative_only"
                     : seg.spec.sign == ast::format_sign::always ? "always"
                     : seg.spec.sign == ast::format_sign::space  ? "space"
                                                                 : "negative_only";
  CORE_TRY(sign_value, variant(fmt.sign_mode, sign, nullptr));
  add("sign", std::move(sign_value));
  add("alternate", bool_literal(has && seg.spec.alternate, span));
  add("zero_pad", bool_literal(has && seg.spec.zero_pad, span));
  const auto none = std::variant<std::monostate, size_t, ast::ptr<ast::expr>>{};
  CORE_TRY(width, slot(has ? seg.spec.width : none));
  add("width", std::move(width));
  CORE_TRY(precision, slot(has ? seg.spec.precision : none));
  add("precision", std::move(precision));

  const auto *shape = find_shape(src_, fmt.format_spec);
  if (shape == nullptr) {
    return fail("missing record: shapes", "no shape for `format_spec`", span);
  }
  const auto &fields = shape->fields;
  auto made = make_node<aggregate_init>(node_kind::struct_init, span,
                                        fmt.format_spec);
  for (std::size_t i = 0; i < names.size(); ++i) {
    const auto field =
        std::ranges::find(fields, names[i], &semantic::field_shape::name);
    if (field == fields.end()) {
      return fail("missing record: shapes",
                  std::format("`format_spec` has no field `{}`", names[i]),
                  span);
    }
    CORE_TRY(value, exactly(std::move(values[i]), field->type));
    made->field_names.push_back(names[i]);
    made->field_indices.push_back(
        static_cast<std::size_t>(field - fields.begin()));
    made->elements.push_back(std::move(value));
  }
  if (made->elements.size() != fields.size()) {
    return fail("interpolated_string_expr",
                "`format_spec` has fields the interpolation does not set",
                span);
  }
  return ptr<expr>(std::move(made));
}

auto body_builder::interpolation_of(const ast::interpolated_string_expr &node)
    -> result<ptr<expr>> {
  const auto &fmt = src_.fmt_types;
  const auto span = node.span;
  if (fmt.format_spec == 0) {
    return fail("missing record: fmt_types", "`std.fmt` is not compiled",
                span);
  }
  const auto str = fmt.str_type;
  const auto text = [&](std::string_view written) -> ptr<expr> {
    auto lit = make_node<literal>(span, str);
    lit->token = token_kind::string_lit;
    lit->spelling = encode_string_literal(written);
    return lit;
  };
  const auto as_type = [&](ptr<expr> value, type_id target) -> ptr<expr> {
    if (same_here(value->type, target)) {
      return value;
    }
    auto made = make_node<cast>(span, target);
    made->operand = std::move(value);
    return made;
  };
  auto pieces = ptr_vec<expr>{};
  for (const auto &seg : node.segments) {
    if (seg.is_literal) {
      pieces.push_back(text(seg.literal_text));
      continue;
    }
    if (seg.value == nullptr) {
      return fail("interpolated_string_expr", "a segment has no expression",
                  span);
    }
    if (seg.self_doc) {
      pieces.push_back(text(seg.source_text + "="));
    }
    const auto found = src_.settled(src_.interp_dispatches, seg.value.get());
    if (!found.has_value()) {
      // A value with no type has no way to be formatted (`"{str}"`); its type
      // is what is missing then.
      CORE_TRY(type, type_of(*seg.value));
      static_cast<void>(type);
      return fail("missing record: interp_dispatches",
                  "an interpolated expression", seg.value->span);
    }
    const auto &dispatch = (*found);
    using kind = semantic::interp_dispatch::kind_t;
    using arg = semantic::interp_argument::kind_t;
    if (dispatch.kind == kind::trait_method && dispatch.decl == nullptr) {
      return fail("interpolated_string_expr",
                  "a capability that comes only from `deriving`",
                  seg.value->span);
    }
    CORE_TRY(spec, format_spec_of(seg, seg.value->span));
    CORE_TRY(value_type, settle(dispatch.value_type, seg.value->span));
    if (dispatch.helper.decl == nullptr && is_open(value_type) &&
        dispatch.kind != kind::trait_method) {
      // A parameter's value formatted the builtin way (`T: integer` in
      // hex): which `std.fmt` helper renders it is each instance's choice,
      // so the template reads the rendering as `format_any`, which lends
      // the value and gives a new `string`.
      const auto owned = fmt.string_type != 0 ? fmt.string_type : str;
      CORE_TRY(value, value_as(*seg.value, value_type));
      CORE_TRY(lent, lend(place_from_value(std::move(value)), 0,
                          src_.types.ref_to(value_type, false),
                          seg.value->span));
      auto args = ptr_vec<expr>{};
      args.push_back(std::move(lent));
      pieces.push_back(intrinsic_call("format_any", owned, std::move(args), {},
                                      seg.value->span));
      continue;
    }
    if (dispatch.helper.decl == nullptr) {
      return fail("interpolated_string_expr",
                  std::format("no builtin rendering of `{}`",
                              src_.types.display(value_type)),
                  seg.value->span);
    }
    auto rendered = ptr<expr>{};
    if (dispatch.kind == kind::trait_method) {
      CORE_TRY(called, dispatch_call(
                           semantic::resolved_callee{
                               .decl = dispatch.decl,
                               .owner_module = dispatch.owner_module,
                               .impl_target_type = dispatch.impl_target_type,
                               .receiver = seg.value.get(),
                               .trait = nullptr,
                               .template_args = dispatch.template_args,
                               .bound = dispatch.bound},
                           *seg.value, {}, seg.value->span));
      rendered = std::move(called);
    }
    auto args = ptr_vec<expr>{};
    for (const auto &argument : dispatch.helper_args) {
      switch (argument.kind) {
      case arg::value: {
        CORE_TRY(value, value_as(*seg.value, value_type));
        value->opaque = k_unknown_type; // A rendered value is lent.
        args.push_back(as_type(std::move(value), argument.type));
        break;
      }
      case arg::rendered:
        if (rendered == nullptr) {
          return fail("interpolated_string_expr",
                      "a helper takes a rendered value, but the segment "
                      "calls no trait method",
                      seg.value->span);
        }
        args.push_back(std::move(rendered));
        break;
      case arg::spec:
        if (spec == nullptr) {
          return fail("interpolated_string_expr",
                      "a helper takes the format spec twice", seg.value->span);
        }
        args.push_back(std::move(spec));
        break;
      case arg::precision: {
        const auto usize = src_.types.usize_type();
        if (const auto *literal = std::get_if<size_t>(&seg.spec.precision);
            seg.has_spec && literal != nullptr) {
          args.push_back(int_literal(*literal, usize, span));
        } else if (const auto *dynamic =
                       std::get_if<ast::ptr<ast::expr>>(&seg.spec.precision);
                   seg.has_spec && dynamic != nullptr && *dynamic != nullptr) {
          CORE_TRY(digits, value_as(**dynamic, usize));
          args.push_back(std::move(digits));
        } else {
          args.push_back(int_literal(argument.number, usize, span));
        }
        break;
      }
      case arg::integer:
        args.push_back(int_literal(argument.number, argument.type, span));
        break;
      case arg::boolean:
        args.push_back(bool_literal(argument.flag, span));
        break;
      case arg::text:
        args.push_back(text(argument.text));
        break;
      }
    }
    CORE_TRY(piece, fmt_call(dispatch.helper, std::move(args), seg.value->span));
    pieces.push_back(std::move(piece));
  }
  // The pieces are joined into one owned `string`. An owned piece is lent
  // to the join from a temporary, which the end of the statement drops.
  const auto owned = fmt.string_type != 0 ? fmt.string_type : str;
  if (pieces.size() == 1 && pieces.front()->type == owned) {
    return std::move(pieces.front());
  }
  // Fewer than two pieces are joined with empty text, so the result is
  // always a new block the caller owns.
  while (pieces.size() < 2) {
    pieces.push_back(text(""));
  }
  auto folded = std::move(pieces.front());
  for (std::size_t i = 1; i < pieces.size(); ++i) {
    CORE_TRY(left, text_piece(std::move(folded), str));
    CORE_TRY(right, text_piece(std::move(pieces[i]), str));
    auto args = ptr_vec<expr>{};
    args.push_back(std::move(left));
    args.push_back(std::move(right));
    folded = intrinsic_call("rt_str_concat", owned, std::move(args), {}, span);
  }
  return folded;
}

} // namespace cinder::core
