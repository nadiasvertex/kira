// Every type a diagnostic shows as code is one a program could write: each
// kind of type is displayed, sent through a diagnostic, and the code in the
// result is parsed.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "src/parser/ast.h"
#include "src/parser/diagnostic.h"
#include "src/parser/lexer.h"
#include "src/parser/parser.h"
#include "src/semantic/linear_poly.h"
#include "src/semantic/type_table.h"
#include "src/testing/test_assert.h"

namespace {

namespace ast = cinder::ast;
using cinder::semantic::type_id;
using cinder::semantic::type_kind;
using cinder::testing::expect;

auto parses_as_type(const std::string &code) -> bool {
  const auto source = "module m\n\ndef f(x: fn(" + code + ") -> unit) -> int32: 0\n";
  auto diag = cinder::diagnostic_bag{};
  auto lexer = cinder::lexer(source, 0, diag);
  auto parser = cinder::parser(lexer.tokenize(), 0, diag);
  const auto file = parser.parse_file();
  return file != nullptr && diag.error_count() == 0;
}

/// The message and notes of a diagnostic that found a `type`.
auto shown(const cinder::semantic::type_table &types, type_id type)
    -> std::vector<std::string> {
  auto bag = cinder::diagnostic_bag{};
  bag.emit(cinder::diagnostic(cinder::diagnostic_level::error,
                              "found `" + types.display(type) + "`"));
  const auto &made = bag.diagnostics().front();
  auto out = std::vector{made.message};
  for (const auto &child : made.children) {
    out.push_back(child.message);
  }
  return out;
}

auto expect_writable(const std::vector<std::string> &texts) -> void {
  for (const auto &text : texts) {
    for (auto at = text.find('`'); at != std::string::npos;) {
      const auto end = text.find('`', at + 1);
      expect(end != std::string::npos, "an open quote in: " + text);
      const auto code = text.substr(at + 1, end - at - 1);
      expect(code == "where" || code == "x" || parses_as_type(code),
             "`" + code + "` is not a type a program could write, in: " + text);
      at = text.find('`', end + 1);
    }
  }
}

} // namespace

auto main() -> int {
  using cinder::semantic::poly_constant;
  using cinder::semantic::poly_scale;
  using cinder::semantic::poly_sub;
  using cinder::semantic::poly_variable;

  expect(parses_as_type("list[int32]") && !parses_as_type("(&C).iter") &&
             !parses_as_type("list[_]"),
         "the parser tells a type from what is not one");

  auto types = cinder::semantic::type_table{};
  const auto number = types.builtin("int32");
  const auto param = types.type_param("C");
  auto decl = ast::type_decl{};
  decl.name = "pair";
  auto iterable = ast::trait_decl{};
  iterable.name = "into_iterator";
  auto holds = ast::trait_decl{};
  holds.name = "holds";
  const auto written = ast::existential_type{};
  const auto iter_of_ref =
      types.projection(types.ref_to(param, false), iterable, {}, "iter");

  /// A type of each kind. A new kind does not compile until it is added.
  const auto examples = [&](type_kind kind) -> std::vector<type_id> {
    switch (kind) {
    case type_kind::unknown_kind:
      return {cinder::semantic::k_unknown_type};
    case type_kind::error_kind:
      return {cinder::semantic::k_error_type};
    case type_kind::builtin_kind:
      return {number, types.builtin("never")};
    case type_kind::builtin_generic_kind:
      return {types.builtin_generic("crew", {}),
              types.builtin_generic("generator", {number}),
              types.builtin_generic("slice_mut", {types.fresh_type_var()})};
    case type_kind::tuple_kind:
      return {types.tuple_of({number, param}), types.tuple_of({number})};
    case type_kind::array_kind:
      return {types.array_of(number, 3), types.array_of(number, std::nullopt)};
    case type_kind::fn_kind:
      return {types.fn_of({number, param}, types.fresh_type_var())};
    case type_kind::ref_kind:
      return {types.ref_to(types.ref_to(number, true), false)};
    case type_kind::ptr_kind:
      return {types.ptr_to(number, true)};
    case type_kind::struct_kind:
    case type_kind::sum_kind:
    case type_kind::opaque_kind:
      return {types.user_type(decl, "m", {number, iter_of_ref})};
    case type_kind::existential_kind:
      return {types.existential(
          &written,
          {{.trait_name = "show", .trait_args = {types.fresh_type_var()}}}, {})};
    case type_kind::type_param_kind:
      return {param,
              types.type_param(cinder::semantic::implicit_param_name("x")),
              types.projection(types.type_param(
                                   cinder::semantic::implicit_param_name("_0")),
                               holds, {}, "item"),
              types.projection(param, holds, {}, "item"),
              types.projection(types.projection(param, holds, {}, "item"),
                               holds, {}, "item"),
              iter_of_ref,
              types.projection(iter_of_ref, holds, {}, "item"),
              types.projection(types.ref_to(types.fresh_type_var(), true),
                               holds, {}, "item")};
    case type_kind::ctor_ref_kind:
      return {types.ctor_ref("option", "m", nullptr, 1)};
    case type_kind::param_app_kind:
      return {types.param_app(types.type_param("F", 1), {number})};
    case type_kind::const_value_kind:
      return {types.array_of(number, 0)};
    case type_kind::symbolic_value_kind:
      return {types.user_type(
          decl, "m",
          {types.symbolic_value(types.builtin("usize"),
                                poly_sub(poly_scale(poly_variable("m"), 2),
                                         poly_constant(3)))})};
    case type_kind::const_variant_kind:
      return {types.user_type(decl, "m",
                              {types.const_variant(decl, "m", "open")})};
    case type_kind::refinement_kind:
      return {types.refinement_of(&decl, "index", "m", number, {}, nullptr),
              types.refinement_of(nullptr, "int32 where ...", "m", number, {},
                                  nullptr)};
    case type_kind::type_var_kind:
      return {types.fresh_type_var(),
              types.builtin_generic("list", {types.fresh_type_var()})};
    }
    return {};
  };
  for (auto at = 0; at <= static_cast<int>(type_kind::refinement_kind); ++at) {
    const auto kind = static_cast<type_kind>(at);
    const auto shapes = examples(kind);
    expect(!shapes.empty(), "a kind with no example");
    for (const auto type : shapes) {
      expect_writable(shown(types, type));
      // A dump shows the type plainly.
      expect(types.spelling(type).find('\x01') == std::string::npos,
             "a mark in a dump: " + types.spelling(type));
    }
  }
  expect(shown(types, iter_of_ref).front() ==
             "found the iterator of a loop over `&C`",
         shown(types, iter_of_ref).front());
  return 0;
}
