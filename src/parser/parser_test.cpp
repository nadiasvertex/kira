#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "parser.h"
#include "src/testing/test_assert.h"
#include "src/testing/test_data.h"

namespace {

// Cinder programs used by this file are stored in src/testdata/parser_test/.
auto read_program(std::string_view name) -> std::string {
  static const auto dir = cinder::testing::find_test_data_dir("parser_test");
  return cinder::testing::load_test_data_file(dir.string(), name);
}

} // namespace

namespace {

using cinder::testing::expect;
using cinder::testing::fail;

template <typename T>
auto expect_node(cinder::ast::node *node, cinder::ast::node_kind kind,
                 std::string_view message) -> T * {
  expect(node != nullptr, message);
  expect(node->kind == kind, message);
  return static_cast<T *>(node);
}

template <typename T>
auto expect_expr(cinder::ast::expr *expr, cinder::ast::node_kind kind,
                 std::string_view message) -> T * {
  expect(expr != nullptr, message);
  expect(expr->kind == kind, message);
  return static_cast<T *>(expr);
}

template <typename T>
auto expect_pattern(cinder::ast::pattern *pattern, cinder::ast::node_kind kind,
                    std::string_view message) -> T * {
  expect(pattern != nullptr, message);
  expect(pattern->kind == kind, message);
  return static_cast<T *>(pattern);
}

struct parsed_source {
  cinder::ast::ptr<cinder::ast::file> file;
  std::string diagnostics;
  uint32_t error_count = 0;
};

auto parse_source(std::string_view source) -> parsed_source {
  cinder::diagnostic_bag diag;
  auto sources = cinder::source_manager{};
  auto file_id = sources.add_file("test.cn", std::string(source));
  expect(file_id.has_value(), "expected test source to register");

  auto *file = sources.get(*file_id);
  expect(file != nullptr, "expected registered test source");

  cinder::lexer lexer(file->source(), file->id(), diag);
  auto tokens = lexer.tokenize();
  cinder::parser parser(std::move(tokens), file->id(), diag);

  parsed_source parsed{
      .file = parser.parse_file(),
      .diagnostics =
          cinder::diagnostic_renderer(sources, false).render_all(diag),
      .error_count = diag.error_count(),
  };
  return parsed;
}

/// `pre` and `post` stand under the `def`, indented or at its column (chapter
/// 34). Each form gives the function both clauses and the whole body, and
/// leaves the next declaration to be read.
auto test_contract_clauses_may_be_indented() -> void {
  const auto after = std::string{"\n\ndef next() -> int32: 1\n"};
  const auto head = std::string{"module m\n\ndef f(x: int32) -> int32\n"};
  struct form {
    std::string text;
    std::size_t statements; ///< 0 for an inline expression.
  };
  for (const auto &[text, statements] : std::vector<form>{
           {"    pre x > 0, \"m\"\n    post return > 0:\n    let y = x\n"
            "    return y",
            2},
           {"    pre x > 0\n\n    # note\n    post return > 0:\n"
            "        let y = x\n        return y",
            2},
           {"    pre x > 0\n    post return > 0: x", 0},
           {"    pre x > 0\n    post return > 0\n    :\n    return x", 1},
           {"    pre x > 0\n    post return > 0\n: x", 0},
           {"pre x > 0\npost return > 0:\n    return x", 1},
           {"pre x > 0\npost return > 0\n:\n    return x", 1},
           {"pre x > 0\npost return > 0\n: x", 0},
       }) {
    const auto parsed = parse_source(head + text + after);
    expect(parsed.error_count == 0,
           "expected this form to parse:\n" + text + "\n" + parsed.diagnostics);
    expect(parsed.file->items.size() == 2,
           "expected `next` to be read after:\n" + text);
    const auto &f = static_cast<const cinder::ast::func_decl &>(
        *parsed.file->items.front());
    expect(f.contracts.size() == 2 && f.contracts.front().is_pre &&
               !f.contracts.back().is_pre,
           "expected both clauses of:\n" + text);
    expect(f.body_stmts.size() == statements &&
               (f.body_expr != nullptr) == (statements == 0),
           "expected the body of:\n" + text);
  }

  // A method without a body ends at its last clause, in either place.
  const auto trait = parse_source(
      "module m\n\ntrait t:\n    def a(self) -> int32\n        pre true\n"
      "        post return > 0\n    def b(self) -> int32\n    pre true\n"
      "    def c(self) -> int32\n");
  expect(trait.error_count == 0,
         "expected clauses on methods without a body: " + trait.diagnostics);
  const auto &items = static_cast<const cinder::ast::trait_decl &>(
                          *trait.file->items.front())
                          .items;
  expect(items.size() == 3, "expected the three methods of the trait");

  // A missing `:` is reported once, and the next declaration is read.
  const auto missing =
      parse_source(head + "    pre x > 0\n    return x" + after);
  expect(missing.error_count == 1 && missing.file->items.size() == 2,
         "expected one error for a missing `:`: " + missing.diagnostics);
  expect(missing.diagnostics.find("expected `:` to start the body") !=
             std::string::npos,
         "expected the error to ask for the `:`: " + missing.diagnostics);
}

/// A keyword used as a method's name is one error, not a cascade.
auto test_keyword_method_name_is_one_error() -> void {
  const auto parsed =
      parse_source("module m\n\ntrait sized_thing:\n"
                   "    def unit(self) -> int32\n"
                   "    def other(self) -> int32\n");
  expect(parsed.error_count == 1,
         "expected exactly one error for a keyword method name");
}

/// A keyword in the `module` line (`module deriving`) left an empty path
/// segment behind with the declaration unmarked, and every later pass keyed
/// the file on a module named "" — the compiler crashed with no message
/// instead of printing this diagnostic.
auto test_keyword_module_name_is_a_diagnosed_error() -> void {
  const auto parsed =
      parse_source(read_program("keyword_module_name_is_a_diagnosed_error.cn"));
  expect(parsed.error_count == 1,
         "expected exactly one error for a keyword module name");
  expect(parsed.diagnostics.find("`deriving` is a Cinder keyword") !=
             std::string::npos,
         "expected the diagnostic to say the name is a keyword: " +
             parsed.diagnostics);
  expect(parsed.file != nullptr && parsed.file->module_decl != nullptr &&
             parsed.file->module_decl->has_error,
         "expected the module declaration to be marked as erroneous");
}

/// `static for ... => e` in expression position is the inline `static for`
/// declaration, held by a `block_expr` — not `static` applied to a runtime
/// `for` comprehension. The block form has no value and is reported once.
auto test_static_for_inline_as_value() -> void {
  const auto parsed = parse_source("module m\n"
                                   "def f[T]() -> int32:\n"
                                   "    let names = static for f in T.fields() "
                                   "if f.name != \"a\" => f.name\n"
                                   "    return 0\n");
  expect(parsed.error_count == 0, parsed.diagnostics);
  const auto *fn = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected a function declaration");
  const auto *let = expect_node<cinder::ast::let_stmt>(
      fn->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected a let statement");
  const auto *block = expect_expr<cinder::ast::block_expr>(
      let->initializer.get(), cinder::ast::node_kind::block_expr,
      "expected `static for` as a value to be a block expression");
  expect(block->stmts.size() == 1, "expected one statement in the block");
  const auto *decl = expect_node<cinder::ast::static_decl>(
      block->stmts[0].get(), cinder::ast::node_kind::static_decl,
      "expected the block to hold a static declaration");
  expect(decl->decl_kind == cinder::ast::static_decl_kind::for_inline,
         "expected an inline static for");
  expect(decl->for_guard != nullptr && decl->for_yield != nullptr,
         "expected the guard and the yield to be parsed");

  const auto block_form =
      parse_source("module m\n"
                   "def f() -> int32:\n"
                   "    let names = static for f in xs: f.name\n"
                   "    return 0\n");
  expect(block_form.error_count == 1,
         "expected one error for a block-form `static for` used as a value:\n" +
             block_form.diagnostics);
  expect(block_form.diagnostics.find(
             "a `static for` used as a value needs `=> value`") !=
             std::string::npos,
         "expected the missing-`=>` diagnostic: " + block_form.diagnostics);
}

auto test_lexer_emits_indent_and_dedent() -> void {
  cinder::diagnostic_bag diag;
  std::string source = read_program("lexer_emits_indent_and_dedent.cn");
  cinder::lexer lexer(source, 0, diag);
  auto tokens = lexer.tokenize();

  expect(!diag.has_errors(), "expected lexer test source to tokenize cleanly");

  const auto indent_count = std::count_if(
      tokens.begin(), tokens.end(), [](const cinder::token &token) -> bool {
        return token.kind == cinder::token_kind::indent;
      });
  const auto dedent_count = std::count_if(
      tokens.begin(), tokens.end(), [](const cinder::token &token) -> bool {
        return token.kind == cinder::token_kind::dedent;
      });

  expect(indent_count == 1, "expected one indent token for function body");
  expect(dedent_count == 1, "expected one dedent token for function body");
}

auto test_parser_builds_type_body_nodes() -> void {
  auto parsed = parse_source(read_program("parser_builds_type_body_nodes.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 2,
         "expected two top-level type declarations");

  auto *person_decl = expect_node<cinder::ast::type_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::type_decl,
      "expected first item to be a type declaration");
  auto *person_def = expect_node<cinder::ast::struct_type_def>(
      person_decl->definition.get(), cinder::ast::node_kind::struct_type_def,
      "expected struct type definition node");
  expect(person_def->body.fields.size() == 2,
         "expected struct body to preserve both fields");
  expect(person_def->body.fields[0].name == "name",
         "expected first struct field name");
  expect(person_def->body.fields[1].name == "age",
         "expected second struct field name");

  auto *shape_decl = expect_node<cinder::ast::type_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::type_decl,
      "expected second item to be a type declaration");
  auto *shape_def = expect_node<cinder::ast::sum_type_def>(
      shape_decl->definition.get(), cinder::ast::node_kind::sum_type_def,
      "expected sum type definition node");
  expect(shape_def->body.variants.size() == 2,
         "expected sum body to preserve both variants");
  expect(shape_def->body.variants[0].name == "circle",
         "expected first sum variant name");
  expect(shape_def->body.variants[0].payload_types.size() == 1,
         "expected payload type for first sum variant");
  expect(shape_def->body.variants[1].name == "point",
         "expected second sum variant name");
}

/// The multi-line sum form the specification documents: `=` followed by an
/// indented block of `| @variant` lines. Only the single-line form parsed
/// before, so every declaration in `src/std` uses that one and this stayed
/// invisible. `deriving` may follow the variants inside the same block, or
/// ride on the last variant's line, and a `#:` line documents the variant
/// beneath it.
auto test_parser_accepts_multiline_sum_type() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_multiline_sum_type.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 3,
         "expected three top-level type declarations");

  auto *shape_decl = expect_node<cinder::ast::type_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::type_decl,
      "expected first item to be a type declaration");
  auto *shape_def = expect_node<cinder::ast::sum_type_def>(
      shape_decl->definition.get(), cinder::ast::node_kind::sum_type_def,
      "expected the multi-line form to build a sum type definition");
  expect(shape_def->body.variants.size() == 3,
         "expected all three variant lines to be preserved");
  expect(shape_def->body.variants[0].name == "circle",
         "expected first multi-line sum variant name");
  expect(shape_def->body.variants[0].payload_types.size() == 1,
         "expected one payload type on `@circle`");
  expect(shape_def->body.variants[1].name == "rect",
         "expected second multi-line sum variant name");
  expect(shape_def->body.variants[1].payload_types.size() == 2,
         "expected two payload types on `@rect`");
  expect(shape_def->body.variants[2].name == "point",
         "expected the unit variant to close the block");
  expect(shape_def->body.variants[2].payload_types.empty(),
         "expected no payload types on `@point`");

  auto *error_decl = expect_node<cinder::ast::type_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::type_decl,
      "expected second item to be a type declaration");
  auto *error_def = expect_node<cinder::ast::sum_type_def>(
      error_decl->definition.get(), cinder::ast::node_kind::sum_type_def,
      "expected a sum type definition after a leading doc comment");
  expect(error_def->body.variants.size() == 2,
         "expected both variants of the documented sum type");
  expect(error_def->body.variants[0].documentation == "the file was missing",
         "expected the `#:` line to document the variant beneath it");
  expect(error_decl->deriving.size() == 2,
         "expected a `deriving` line inside the block to be collected");
  expect(error_decl->deriving[0] == "eq" && error_decl->deriving[1] == "show",
         "expected both derived trait names");

  auto *step_decl = expect_node<cinder::ast::type_decl>(
      parsed.file->items[2].get(), cinder::ast::node_kind::type_decl,
      "expected third item to be a type declaration");
  auto *step_def = expect_node<cinder::ast::sum_type_def>(
      step_decl->definition.get(), cinder::ast::node_kind::sum_type_def,
      "expected a sum type definition with inline deriving");
  expect(step_def->body.variants.size() == 2,
         "expected both variants when `deriving` rides the last line");
  expect(step_decl->deriving.size() == 1 && step_decl->deriving[0] == "show",
         "expected the trailing inline `deriving` to be collected");
}

/// A dropped leading `|` gets its own diagnostic, and parsing continues
/// through the rest of the variants rather than spilling the block's
/// remaining lines into the top level.
auto test_parser_reports_missing_sum_variant_pipe() -> void {
  auto parsed =
      parse_source(read_program("parser_reports_missing_sum_variant_pipe.cn"));

  expect(parsed.error_count == 1,
         "expected exactly one diagnostic for the missing `|`");
  expect(parsed.diagnostics.find("expected `|` before this sum-type variant") !=
             std::string::npos,
         parsed.diagnostics);

  auto *shape_decl = expect_node<cinder::ast::type_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::type_decl,
      "expected the type declaration to survive the missing `|`");
  auto *shape_def = expect_node<cinder::ast::sum_type_def>(
      shape_decl->definition.get(), cinder::ast::node_kind::sum_type_def,
      "expected a sum type definition despite the missing `|`");
  expect(shape_def->body.variants.size() == 3,
         "expected recovery to keep parsing the remaining variants");
}

auto test_parser_captures_doc_comments() -> void {
  auto parsed = parse_source("#: The sample module.\n"
                             "module sample\n"
                             "\n"
                             "#: Adds two numbers.\n"
                             "#: Wraps on overflow.\n"
                             "def add(a: int, b: int) -> int:\n"
                             "    a + b\n"
                             "\n"
                             "# an ordinary comment\n"
                             "def plain() -> int:\n"
                             "    0\n"
                             "\n"
                             "#: A person.\n"
                             "type person = {\n"
                             "    #: The person's name.\n"
                             "    name: str,\n"
                             "    age: int,\n"
                             "}\n"
                             "\n"
                             "#: A shape.\n"
                             "trait shape:\n"
                             "    #: Returns the area.\n"
                             "    def area(self) -> int\n");

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 4, "expected four top-level items");

  // Module docstring lives on the module declaration.
  expect(parsed.file->module_decl != nullptr, "expected a module declaration");
  expect(parsed.file->module_decl->documentation == "The sample module.",
         "expected module docstring on module_decl");

  // Multi-line doc comment concatenates with `\n`.
  auto *add_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected first item to be a function");
  expect(add_decl->documentation == "Adds two numbers.\nWraps on overflow.",
         "expected joined multi-line docstring on `add`");

  // A plain `#` comment leaves no documentation.
  auto *plain_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::func_decl,
      "expected second item to be a function");
  expect(plain_decl->documentation.empty(),
         "expected no docstring from an ordinary `#` comment");

  // Type docstring, plus a field docstring inside the `{ ... }` body.
  auto *person_decl = expect_node<cinder::ast::type_decl>(
      parsed.file->items[2].get(), cinder::ast::node_kind::type_decl,
      "expected third item to be a type declaration");
  expect(person_decl->documentation == "A person.",
         "expected docstring on `person` type");
  auto *person_def = expect_node<cinder::ast::struct_type_def>(
      person_decl->definition.get(), cinder::ast::node_kind::struct_type_def,
      "expected struct type definition node");
  expect(person_def->body.fields.size() == 2, "expected two struct fields");
  expect(person_def->body.fields[0].documentation == "The person's name.",
         "expected docstring on the `name` field");
  expect(person_def->body.fields[1].documentation.empty(),
         "expected no docstring on the undocumented `age` field");

  // Trait docstring, plus a docstring on a nested method.
  auto *shape_decl = expect_node<cinder::ast::trait_decl>(
      parsed.file->items[3].get(), cinder::ast::node_kind::trait_decl,
      "expected fourth item to be a trait declaration");
  expect(shape_decl->documentation == "A shape.",
         "expected docstring on `shape` trait");
  expect(shape_decl->items.size() == 1, "expected one trait member");
  expect(shape_decl->items[0]->documentation == "Returns the area.",
         "expected docstring on the nested `area` method");
}

auto test_parser_preserves_associated_types_where_and_aliases() -> void {
  auto parsed = parse_source(
      read_program("parser_preserves_associated_types_where_and_aliases.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 3,
         "expected trait, impl, and function items");

  auto *trait_decl = expect_node<cinder::ast::trait_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::trait_decl,
      "expected first item to be a trait declaration");
  expect(trait_decl->items.size() == 3,
         "expected trait to preserve its associated types");
  const auto assoc_at = [&](size_t i) {
    return expect_node<cinder::ast::associated_type_decl_node>(
        trait_decl->items[i].get(),
        cinder::ast::node_kind::associated_type_decl_node,
        "expected a trait associated type node");
  };
  const auto *several = assoc_at(1);
  expect(several->value.name == "iter" && several->value.bound != nullptr &&
             several->value.bound->kind == cinder::ast::node_kind::bound_type &&
             several->value.default_type == nullptr,
         "expected `iter` to have a bound of two terms and no default");
  const auto *one = assoc_at(2);
  expect(one->value.bound != nullptr &&
             one->value.bound->kind == cinder::ast::node_kind::named_type &&
             one->value.default_type != nullptr,
         "expected `both` to have a bound of one term and a default");
  auto *trait_assoc = expect_node<cinder::ast::associated_type_decl_node>(
      trait_decl->items[0].get(),
      cinder::ast::node_kind::associated_type_decl_node,
      "expected trait associated type node");
  expect(trait_assoc->value.name == "item",
         "expected trait associated type name");
  expect(trait_assoc->value.default_type != nullptr,
         "expected trait associated type default type");

  auto *impl_decl = expect_node<cinder::ast::impl_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::impl_decl,
      "expected second item to be an impl declaration");
  expect(impl_decl->items.size() == 1,
         "expected impl to preserve associated type item");
  auto *impl_assoc = expect_node<cinder::ast::associated_type_def_node>(
      impl_decl->items[0].get(),
      cinder::ast::node_kind::associated_type_def_node,
      "expected impl associated type node");
  expect(impl_assoc->value.name == "item",
         "expected impl associated type name");
  expect(impl_assoc->value.type != nullptr,
         "expected impl associated type definition type");

  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[2].get(), cinder::ast::node_kind::func_decl,
      "expected third item to be a function declaration");
  expect(func_decl->body_stmts.size() == 3,
         "expected function block body to preserve statements");

  auto *let_stmt = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected let statement in function body");
  auto *where_expr = expect_expr<cinder::ast::where_expr>(
      let_stmt->initializer.get(), cinder::ast::node_kind::where_expr,
      "expected let initializer to be a where expression");
  expect(where_expr->bindings.size() == 1, "expected one where binding");
  expect(where_expr->bindings[0].name == "base", "expected where binding name");

  auto *chosen_stmt = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
      "expected second statement to bind match expression");
  auto *match_expr = expect_expr<cinder::ast::match_expr>(
      chosen_stmt->initializer.get(), cinder::ast::node_kind::match_expr,
      "expected bound value to be a match expression");
  expect(match_expr->arms.size() == 2, "expected two match arms");

  auto *aliased_pattern = expect_pattern<cinder::ast::group_pattern>(
      dynamic_cast<cinder::ast::pattern *>(match_expr->arms[0].pattern.get()),
      cinder::ast::node_kind::group_pattern,
      "expected first match arm to preserve aliased pattern");
  expect(aliased_pattern->alias.has_value(),
         "expected aliased pattern name to be preserved");
  if (aliased_pattern->alias.has_value()) {
    expect(*aliased_pattern->alias == "alias",
           "expected aliased pattern alias name");
  }

  auto *some_pattern = expect_pattern<cinder::ast::constructor_pattern>(
      aliased_pattern->inner.get(), cinder::ast::node_kind::constructor_pattern,
      "expected `@some(...)` to parse as a constructor pattern");
  expect(some_pattern->name == "some",
         "expected the constructor pattern to name `some`");
  expect(some_pattern->args.size() == 1,
         "expected `@some(...)` to carry one payload pattern");

  auto *return_stmt = expect_node<cinder::ast::return_stmt>(
      func_decl->body_stmts[2].get(), cinder::ast::node_kind::return_stmt,
      "expected return statement in function body");
  auto *return_ident = expect_expr<cinder::ast::ident_expr>(
      return_stmt->value.get(), cinder::ast::node_kind::ident_expr,
      "expected return value to preserve chosen identifier");
  expect(return_ident->name == "chosen", "expected return identifier name");
}

auto test_parser_preserves_function_signature_and_control_flow() -> void {
  auto parsed = parse_source(
      read_program("parser_preserves_function_signature_and_control_flow.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 2, "expected two function declarations");

  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected top-level signature function declaration");
  expect(func_decl->visibility == cinder::ast::visibility::pub,
         "expected function visibility to be preserved");
  expect(func_decl->modifiers.is_async, "expected async modifier");
  expect(func_decl->modifiers.async_context != nullptr,
         "expected async context type");
  expect(func_decl->params.size() == 2, "expected two function parameters");
  expect(func_decl->params[0].type_annotation != nullptr,
         "expected first parameter type annotation");
  expect(func_decl->params[1].default_value != nullptr,
         "expected second parameter default value");
  expect(func_decl->return_type != nullptr, "expected return type");
  expect(func_decl->where_constraints.size() == 1,
         "expected one where constraint");
  expect(func_decl->body_expr != nullptr,
         "expected first function to preserve inline body");

  auto *drive_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::func_decl,
      "expected second control-flow function declaration");
  expect(drive_decl->body_stmts.size() == 7,
         "expected seven statements in function body");

  auto *branch_stmt = expect_node<cinder::ast::let_stmt>(
      drive_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected branch binding statement");
  auto *if_expr = expect_expr<cinder::ast::if_expr>(
      branch_stmt->initializer.get(), cinder::ast::node_kind::if_expr,
      "expected inline if-expression initializer");
  expect(if_expr->branches.size() == 1,
         "expected single branch in inline if-expression");
  expect(if_expr->else_body.size() == 1,
         "expected else body in inline if-expression");

  auto *if_stmt = expect_node<cinder::ast::if_stmt>(
      drive_decl->body_stmts[1].get(), cinder::ast::node_kind::if_stmt,
      "expected if statement");
  expect(if_stmt->branches.size() == 2, "expected if and elif branches");
  expect(if_stmt->else_body.size() == 1, "expected else body");

  auto *while_stmt = expect_node<cinder::ast::while_stmt>(
      drive_decl->body_stmts[2].get(), cinder::ast::node_kind::while_stmt,
      "expected while statement");
  expect(while_stmt->let_pattern != nullptr,
         "expected while-let pattern to be preserved");
  expect(while_stmt->let_expr != nullptr,
         "expected while-let expression to be preserved");
  expect(while_stmt->body.size() == 1, "expected single while body statement");

  auto *for_stmt = expect_node<cinder::ast::for_stmt>(
      drive_decl->body_stmts[3].get(), cinder::ast::node_kind::for_stmt,
      "expected for statement");
  expect(for_stmt->patterns.size() == 1,
         "expected two loop names to make one tuple pattern");
  expect(for_stmt->guard != nullptr, "expected for-loop guard");
  expect(for_stmt->body.size() == 1, "expected single for-loop body statement");

  auto *produced_stmt = expect_node<cinder::ast::let_stmt>(
      drive_decl->body_stmts[4].get(), cinder::ast::node_kind::let_stmt,
      "expected produced binding statement");
  auto *for_expr = expect_expr<cinder::ast::for_expr>(
      produced_stmt->initializer.get(), cinder::ast::node_kind::for_expr,
      "expected guarded for-expression initializer");
  expect(for_expr->clauses.size() == 1, "expected one for-expression clause");
  expect(for_expr->guard != nullptr, "expected guarded for-expression guard");
  expect(for_expr->yield_expr != nullptr,
         "expected guarded for-expression yield value");

  auto *processed_stmt = expect_node<cinder::ast::let_stmt>(
      drive_decl->body_stmts[5].get(), cinder::ast::node_kind::let_stmt,
      "expected processed binding statement");
  auto *await_expr = expect_expr<cinder::ast::await_expr>(
      processed_stmt->initializer.get(), cinder::ast::node_kind::await_expr,
      "expected await-expression initializer");
  auto *try_expr = expect_expr<cinder::ast::try_expr>(
      await_expr->operand.get(), cinder::ast::node_kind::try_expr,
      "expected try expression inside await expression");
  auto *cast_expr = expect_expr<cinder::ast::cast_expr>(
      try_expr->operand.get(), cinder::ast::node_kind::cast_expr,
      "expected cast expression inside try expression");
  expect(cast_expr->target_type != nullptr, "expected cast target type");

  auto *return_stmt = expect_node<cinder::ast::return_stmt>(
      drive_decl->body_stmts[6].get(), cinder::ast::node_kind::return_stmt,
      "expected final return statement");
  expect(return_stmt->value != nullptr, "expected final return value");
}

/// `static def` is a *function* wherever a static binding is also legal.
///
/// `cinder-grammar.ebnf` lists `static` as an unrestricted `func_modifier`, but
/// the parser used to honor it only at module scope — a `trait` body read
/// `static` as the start of `static NAME: Type` and failed on the `def`.
/// The disambiguation (`parser::at_static_func_decl`) has to look past a run
/// of modifiers, so the interesting cases are the ones where `def` is not the
/// very next token.
auto test_parser_accepts_static_def_in_member_blocks() -> void {
  auto parsed = parse_source(
      read_program("parser_accepts_static_def_in_member_blocks.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);

  auto *trait_decl = expect_node<cinder::ast::trait_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::trait_decl,
      "expected trait declaration");
  expect(trait_decl->items.size() == 2, "expected two trait members");
  for (const auto &item : trait_decl->items) {
    auto *method = expect_node<cinder::ast::func_decl>(
        item.get(), cinder::ast::node_kind::func_decl,
        "a `static def` in a trait is a function, not a static binding");
    expect(method->modifiers.is_static,
           "the `static` modifier must survive onto the declaration");
  }

  auto *impl_decl = expect_node<cinder::ast::impl_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::impl_decl,
      "expected impl declaration");
  expect(impl_decl->items.size() == 2, "expected two impl members");
  for (const auto &item : impl_decl->items) {
    auto *method = expect_node<cinder::ast::func_decl>(
        item.get(), cinder::ast::node_kind::func_decl,
        "a `static def` in an impl is a function, not a static binding");
    expect(method->modifiers.is_static,
           "the `static` modifier must survive onto the declaration");
  }

  auto *extend_decl = expect_node<cinder::ast::extend_decl>(
      parsed.file->items[2].get(), cinder::ast::node_kind::extend_decl,
      "expected extend declaration");
  expect(extend_decl->items.size() == 1, "expected one extend member");
  auto *extend_method = expect_node<cinder::ast::func_decl>(
      extend_decl->items[0].get(), cinder::ast::node_kind::func_decl,
      "a `static def` in an extend block is a function");
  expect(extend_method->modifiers.is_static,
         "the `static` modifier must survive onto the declaration");
}

/// The other side of the same disambiguation: `static` followed by anything
/// that is not eventually a `def` is still a static *binding*. Without this,
/// a lookahead that guessed "function" too eagerly would break every existing
/// `static counter = 0` and nothing above would notice.
auto test_parser_still_reads_static_bindings_as_bindings() -> void {
  auto parsed = parse_source(
      read_program("parser_still_reads_static_bindings_as_bindings.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);

  auto *impl_decl = expect_node<cinder::ast::impl_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::impl_decl,
      "expected impl declaration");
  expect(impl_decl->items.size() == 2, "expected binding and function");
  expect_node<cinder::ast::static_decl>(
      impl_decl->items[0].get(), cinder::ast::node_kind::static_decl,
      "`static counter = 0` is a binding, not a function");
  expect_node<cinder::ast::func_decl>(
      impl_decl->items[1].get(), cinder::ast::node_kind::func_decl,
      "`static def` beside a binding is still a function");
}

/// Regression test for todo item 9: a `static if`/`static else` branch body
/// used to accept only declarations (`parse_top_level_item`); it must also
/// accept ordinary statements like `return`, so a generic `static def` can
/// select per-instantiation behavior with a real statement rather than being
/// limited to declarations.
auto test_parser_accepts_statements_in_static_if_branches() -> void {
  auto parsed = parse_source(
      read_program("parser_accepts_statements_in_static_if_branches.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);

  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected a static function declaration");
  expect(func_decl->body_stmts.size() == 1,
         "expected the `static if` to be the function's only statement");

  auto *static_decl = expect_node<cinder::ast::static_decl>(
      func_decl->body_stmts[0].get(), cinder::ast::node_kind::static_decl,
      "expected a static declaration");
  expect(static_decl->decl_kind ==
             cinder::ast::static_decl_kind::conditional_compilation,
         "expected a `static if` declaration kind");
  expect(static_decl->if_body.size() == 2,
         "expected the `if` branch to keep both statements (`let` and "
         "`return`), not just a declaration");
  expect_node<cinder::ast::let_stmt>(
      static_decl->if_body[0].get(), cinder::ast::node_kind::let_stmt,
      "expected a `let` statement inside the `static if` branch");
  expect_node<cinder::ast::return_stmt>(
      static_decl->if_body[1].get(), cinder::ast::node_kind::return_stmt,
      "expected a `return` statement inside the `static if` branch");
  expect(static_decl->else_body.size() == 1,
         "expected the `else` branch to keep its `return` statement");
  expect_node<cinder::ast::return_stmt>(
      static_decl->else_body[0].get(), cinder::ast::node_kind::return_stmt,
      "expected a `return` statement inside the `static else` branch");
}

auto test_parser_accepts_scope_and_inline_where() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_scope_and_inline_where.cn"));
  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected function declaration");
  expect(func_decl->body_stmts.size() == 3, "expected three statements");
  auto *scope_stmt = expect_node<cinder::ast::scope_stmt>(
      func_decl->body_stmts[0].get(), cinder::ast::node_kind::scope_stmt,
      "expected `scope:` to parse as a scope statement");
  expect(scope_stmt->body.size() == 1, "expected the scope body to be kept");
  auto *let_stmt = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
      "expected let statement");
  auto *where_expr = expect_expr<cinder::ast::where_expr>(
      let_stmt->initializer.get(), cinder::ast::node_kind::where_expr,
      "expected an inline where expression");
  expect(where_expr->bindings.size() == 2, "expected two inline bindings");
  expect(where_expr->bindings[0].name == "x" &&
             where_expr->bindings[1].name == "y",
         "expected inline binding names in source order");
}

auto test_parser_preserves_trait_impl_and_block_expressions() -> void {
  auto parsed = parse_source(
      read_program("parser_preserves_trait_impl_and_block_expressions.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 3,
         "expected trait, impl, and function declarations");

  auto *trait_decl = expect_node<cinder::ast::trait_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::trait_decl,
      "expected trait declaration");
  expect(trait_decl->type_params.size() == 1, "expected trait type parameter");
  expect(trait_decl->requires_bound.has_value(),
         "expected trait requires bound");
  expect(trait_decl->items.size() == 2,
         "expected static and function trait items");
  auto *trait_static = expect_node<cinder::ast::static_decl>(
      trait_decl->items[0].get(), cinder::ast::node_kind::static_decl,
      "expected trait static item");
  expect(trait_static->visibility == cinder::ast::visibility::pub,
         "expected trait static visibility");
  auto *trait_func = expect_node<cinder::ast::func_decl>(
      trait_decl->items[1].get(), cinder::ast::node_kind::func_decl,
      "expected trait function item");
  expect(trait_func->return_type != nullptr,
         "expected trait function return type");

  auto *impl_decl = expect_node<cinder::ast::impl_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::impl_decl,
      "expected impl declaration");
  expect(impl_decl->where_constraints.size() == 1,
         "expected impl where constraint");
  expect(impl_decl->items.size() == 2,
         "expected static and function impl items");

  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[2].get(), cinder::ast::node_kind::func_decl,
      "expected orchestrate function declaration");
  expect(func_decl->body_stmts.size() == 4,
         "expected four statements in orchestrate body");

  auto *par_binding = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected par-binding let statement");
  auto *par_expr = expect_expr<cinder::ast::par_expr>(
      par_binding->initializer.get(), cinder::ast::node_kind::par_expr,
      "expected par expression initializer");
  expect(par_expr->branches.size() == 2, "expected two par branches");

  auto *race_binding = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
      "expected race-binding let statement");
  auto *race_expr = expect_expr<cinder::ast::race_expr>(
      race_binding->initializer.get(), cinder::ast::node_kind::race_expr,
      "expected race expression initializer");
  expect(race_expr->branches.size() == 2, "expected two race branches");

  auto *on_binding = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[2].get(), cinder::ast::node_kind::let_stmt,
      "expected on-binding let statement");
  auto *on_expr = expect_expr<cinder::ast::on_expr>(
      on_binding->initializer.get(), cinder::ast::node_kind::on_expr,
      "expected on expression initializer");
  expect(on_expr->context_type != nullptr,
         "expected on-expression context type");
  expect(on_expr->sender != nullptr, "expected on-expression sender");
  expect(on_expr->body.size() == 1, "expected on-expression body statement");
  auto *on_stmt_expr = expect_node<cinder::ast::expr_stmt>(
      on_expr->body[0].get(), cinder::ast::node_kind::expr_stmt,
      "expected inline on-expression body to become an expression statement");
  expect(on_stmt_expr->expr != nullptr,
         "expected preserved inline expression inside on-expression body");

  auto *return_stmt = expect_node<cinder::ast::return_stmt>(
      func_decl->body_stmts[3].get(), cinder::ast::node_kind::return_stmt,
      "expected final return statement");
  expect(return_stmt->value != nullptr, "expected final return value");
}

auto test_parser_reports_missing_module_and_recovers() -> void {
  auto parsed = parse_source(
      read_program("parser_reports_missing_module_and_recovers.cn"));

  expect(parsed.error_count > 0,
         "expected parser to diagnose missing module declaration");
  expect(
      parsed.diagnostics.find(
          "every Cinder source file must start with a `module` declaration") !=
          std::string::npos,
      "expected missing-module diagnostic message");
  expect(parsed.file->module_decl != nullptr,
         "expected synthesized module declaration during recovery");
  expect(parsed.file->module_decl->has_error,
         "expected synthesized module declaration to be marked erroneous");
  expect(parsed.file->items.size() == 1,
         "expected parser to recover and preserve following function");
  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected recovered function declaration");
  expect(func_decl->name == "greet", "expected recovered function name");
}

auto test_parser_recovers_missing_colon_in_where_clause() -> void {
  auto parsed = parse_source(
      read_program("parser_recovers_missing_colon_in_where_clause.cn"));

  expect(parsed.error_count > 0,
         "expected malformed where clause to produce diagnostics");
  expect(
      parsed.diagnostics.find("expected `:` after `where` but found newline") !=
          std::string::npos,
      "expected precise missing-colon diagnostic for where clause");
  expect(parsed.diagnostics.find(
             "Write it as `expr where:` followed by an indented block") !=
             std::string::npos,
         "expected recovery help text for malformed where clause");

  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected function declaration despite malformed where clause");
  auto *let_stmt = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected let statement despite malformed where clause");
  auto *where_expr = expect_expr<cinder::ast::where_expr>(
      let_stmt->initializer.get(), cinder::ast::node_kind::where_expr,
      "expected recovered where-expression node");
  expect(where_expr->has_error,
         "expected recovered where-expression to be marked erroneous");
  expect(where_expr->bindings.size() == 1,
         "expected recovered where-expression binding");
  expect(where_expr->bindings[0].name == "base",
         "expected recovered where binding name");
}

auto test_parser_accepts_spec_valid_regressions() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_spec_valid_regressions.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 4,
         "expected use, concept, static, and function items");

  auto *use_decl = expect_node<cinder::ast::use_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::use_decl,
      "expected first item to be a use declaration");
  expect(use_decl->path.size() == 2,
         "expected aliased import path to keep the module path only");
  expect(use_decl->path[0] == "std", "expected first import path segment");
  expect(use_decl->path[1] == "io", "expected second import path segment");
  expect(use_decl->selector.has_value(),
         "expected aliased import to produce a selector");
  if (use_decl->selector.has_value()) {
    const auto &selector = *use_decl->selector;
    expect(selector.kind == cinder::ast::use_selector_kind::single,
           "expected aliased import selector kind");
    expect(selector.items.size() == 1,
           "expected one imported item in aliased import");
    expect(selector.items[0].name == "reader", "expected imported item name");
    const auto &alias = selector.items[0].alias;
    expect(alias.has_value(), "expected imported item alias");
    if (alias.has_value()) {
      expect(*alias == "rdr", "expected imported item alias name");
    }
  }

  auto *concept_decl = expect_node<cinder::ast::concept_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::concept_decl,
      "expected second item to be a concept declaration");
  expect(concept_decl->constraints.size() == 1,
         "expected one concept constraint");
  expect(concept_decl->constraints[0].subject == nullptr,
         "expected value constraint to leave type subject empty");
  auto *concept_expr = expect_node<cinder::ast::binary_expr>(
      concept_decl->constraints[0].bound_or_expr.get(),
      cinder::ast::node_kind::binary_expr,
      "expected concept value constraint expression");
  expect(concept_expr->op == cinder::ast::binary_op::add,
         "expected concept value constraint to preserve addition");

  auto *static_decl = expect_node<cinder::ast::static_decl>(
      parsed.file->items[2].get(), cinder::ast::node_kind::static_decl,
      "expected third item to be a static declaration");
  expect(static_decl->decl_kind == cinder::ast::static_decl_kind::for_inline,
         "expected static for inline declaration kind");
  auto *static_iterable = expect_expr<cinder::ast::ident_expr>(
      static_decl->for_iterable.get(), cinder::ast::node_kind::ident_expr,
      "expected bare identifier iterable in static for");
  expect(static_iterable->name == "items",
         "expected static for iterable identifier name");

  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[3].get(), cinder::ast::node_kind::func_decl,
      "expected final item to be a function declaration");
  expect(func_decl->body_stmts.size() == 4,
         "expected four statements in regression function");

  auto *label_stmt = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected label binding statement");
  auto *label_if = expect_expr<cinder::ast::if_expr>(
      label_stmt->initializer.get(), cinder::ast::node_kind::if_expr,
      "expected trailing conditional expression to parse as if-expression");
  expect(label_if->branches.size() == 1,
         "expected one branch in trailing conditional expression");
  expect(label_if->else_body.size() == 1,
         "expected else body in trailing conditional expression");

  auto *point_stmt = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
      "expected point binding statement");
  auto *point_expr = expect_expr<cinder::ast::struct_expr>(
      point_stmt->initializer.get(), cinder::ast::node_kind::struct_expr,
      "expected typed struct literal initializer");
  expect(point_expr->type_name != nullptr,
         "expected typed struct literal to preserve its type name");
  auto *point_type = expect_expr<cinder::ast::ident_expr>(
      point_expr->type_name.get(), cinder::ast::node_kind::ident_expr,
      "expected typed struct literal type name expression");
  expect(point_type->name == "point",
         "expected typed struct literal type name");
  expect(point_expr->fields.size() == 2,
         "expected both typed struct literal fields");

  auto *produced_stmt = expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[2].get(), cinder::ast::node_kind::let_stmt,
      "expected produced binding statement");
  auto *produced_expr = expect_expr<cinder::ast::for_expr>(
      produced_stmt->initializer.get(), cinder::ast::node_kind::for_expr,
      "expected bare iterable for-expression initializer");
  expect(produced_expr->clauses.size() == 1,
         "expected one for-expression clause");
  auto *produced_iterable = expect_expr<cinder::ast::ident_expr>(
      produced_expr->clauses[0].iterable.get(),
      cinder::ast::node_kind::ident_expr,
      "expected bare identifier iterable in for-expression");
  expect(produced_iterable->name == "items",
         "expected for-expression iterable identifier name");
}

/// Regression test: a `let x = match ...:` statement
/// whose arms span multiple indented lines consumes its own closing DEDENT
/// internally (the match block's arms end back at the enclosing statement's
/// indentation). The *following* statement's leading `if` was being stolen
/// as a trailing `expr if cond else expr` continuation of the match
/// expression instead of starting a new `if` statement, cascading into
/// "expected `else` in conditional expression" errors. Exercises the
/// preceding-`var`-statement shape from the bug report, since the fix must
/// not depend on the match statement's position in the block.
/// A guard ending in a bare name or a parenthesized expression must not take
/// the arm's `=>` for a lambda arrow.
auto test_parser_match_guard_ending_in_name_is_not_lambda() -> void {
  auto parsed = parse_source(
      read_program("parser_match_guard_ending_in_name_is_not_lambda.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected pick function declaration");
  auto *ret = expect_node<cinder::ast::return_stmt>(
      func_decl->body_stmts[0].get(), cinder::ast::node_kind::return_stmt,
      "expected return statement");
  auto *match_expr = expect_expr<cinder::ast::match_expr>(
      ret->value.get(), cinder::ast::node_kind::match_expr,
      "expected returned match expression");
  expect(match_expr->arms.size() == 3, "expected three match arms");
  expect(match_expr->arms[0].guard != nullptr &&
             match_expr->arms[0].guard->kind !=
                 cinder::ast::node_kind::lambda_expr,
         "expected first guard to be a plain expression");
  expect(match_expr->arms[1].guard != nullptr &&
             match_expr->arms[1].guard->kind !=
                 cinder::ast::node_kind::lambda_expr,
         "expected second guard to be a plain expression");
}

auto test_parser_disambiguates_if_stmt_after_multiline_match_let() -> void {
  auto parsed = parse_source(read_program(
      "parser_disambiguates_if_stmt_after_multiline_match_let.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1, "expected one function item");

  auto *func_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected classify function declaration");
  expect(func_decl->body_stmts.size() == 4,
         "expected var, let, if, and return statements");

  expect_node<cinder::ast::let_stmt>(
      func_decl->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
      "expected multi-line match to still parse as a let binding");

  auto *if_stmt = expect_node<cinder::ast::if_stmt>(
      func_decl->body_stmts[2].get(), cinder::ast::node_kind::if_stmt,
      "expected the following `if` to parse as its own if-statement, not "
      "get consumed as a trailing conditional on the match expression");
  expect(if_stmt->branches.size() == 1, "expected one if-branch");
  expect(if_stmt->else_body.size() == 1, "expected an else body");

  expect_node<cinder::ast::return_stmt>(
      func_decl->body_stmts[3].get(), cinder::ast::node_kind::return_stmt,
      "expected trailing return statement to still parse");
}

auto test_parser_accepts_remaining_phase1_constructs() -> void {
  auto parsed = parse_source(
      "module sample\n"
      "\n"
      "type direction = @north | @south | @east | @west\n"
      "type option[T] = @some(T) | @none\n"
      "\n"
      "trait functor[F[_]]:\n"
      "  def map[A, B](fa: F[A], f: fn(A) -> B) -> F[B]\n"
      "\n"
      "static pure def align_up(n: usize, align: usize) -> usize:\n"
      "  (n + align - 1) & ~(align - 1)\n"
      "\n"
      "static def derive_show[T]() -> def_expr:\n"
      "  let fields = T.fields()\n"
      "  let target = describe[T]()\n"
      "  return `impl show for point:`\n"
      "\n"
      "static let increment: expr = `(x + 1)`\n"
      "\n"
      "def run[T: show + eq, n: usize](raw_index, items) -> option[value]:\n"
      "  let shared_cfg: shared config_t = shared load_config(\"app.toml\")\n"
      "  if let @some(i) = index[n].try_from(raw_index):\n"
      "    let sender = channel[str](capacity: 32)\n"
      "    let watcher = watch[config](initial: default_config())\n"
      "    let evens = for x in 0..20 if x % 2 == 0 => x\n"
      "    let handle = crew c(on_error: collect):\n"
      "      c.spawn(async:\n"
      "        while let @some(line) = await receiver.recv():\n"
      "          process(line)\n"
      "      )\n"
      "    match @some(items):\n"
      "      @some(value) => return @some(value)\n"
      "      @none => return @none\n"
      "  return @err(@cancelled)\n"
      "\n"
      "~derive_show[point]()\n");

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 8,
         "expected full phase 1 regression source to parse cleanly");

  auto *direction_decl = expect_node<cinder::ast::type_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::type_decl,
      "expected direction type declaration");
  auto *direction_sum = expect_node<cinder::ast::sum_type_def>(
      direction_decl->definition.get(), cinder::ast::node_kind::sum_type_def,
      "expected unprefixed sum type to parse as sum body");
  expect(direction_sum->body.variants.size() == 4,
         "expected all direction variants to be preserved");

  auto *option_decl = expect_node<cinder::ast::type_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::type_decl,
      "expected option type declaration");
  auto *option_sum = expect_node<cinder::ast::sum_type_def>(
      option_decl->definition.get(), cinder::ast::node_kind::sum_type_def,
      "expected payload sum type to parse as sum body");
  expect(option_sum->body.variants.size() == 2,
         "expected option payload and nullary variants");

  auto *trait_decl = expect_node<cinder::ast::trait_decl>(
      parsed.file->items[2].get(), cinder::ast::node_kind::trait_decl,
      "expected higher-kinded trait declaration");
  expect(trait_decl->type_params.size() == 1,
         "expected higher-kinded trait parameter");
  expect(trait_decl->type_params[0].higher_kinded_arity == 1,
         "expected higher-kinded trait parameter arity of 1");

  auto *static_pure_func = expect_node<cinder::ast::func_decl>(
      parsed.file->items[3].get(), cinder::ast::node_kind::func_decl,
      "expected static pure def to parse as function declaration");
  expect(static_pure_func->modifiers.is_static,
         "expected static function modifier to be preserved");
  expect(static_pure_func->modifiers.is_pure,
         "expected pure function modifier to be preserved");

  auto *static_def = expect_node<cinder::ast::func_decl>(
      parsed.file->items[4].get(), cinder::ast::node_kind::func_decl,
      "expected static def to parse as function declaration");
  expect(static_def->modifiers.is_static,
         "expected static def modifier to be preserved");

  auto *static_let = expect_node<cinder::ast::static_decl>(
      parsed.file->items[5].get(), cinder::ast::node_kind::static_decl,
      "expected static let to parse as static declaration");
  expect(static_let->decl_kind == cinder::ast::static_decl_kind::binding,
         "expected static let binding kind");

  auto *run_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[6].get(), cinder::ast::node_kind::func_decl,
      "expected run function declaration");
  expect(run_decl->type_params.size() == 2,
         "expected bounded and value type parameters");
  expect(run_decl->type_params[1].is_value_param,
         "expected value type parameter to be preserved");
  expect(run_decl->return_type != nullptr,
         "expected super-qualified return type");

  expect(parsed.file->items[7]->kind == cinder::ast::node_kind::splice_stmt,
         "expected top-level derive splice statement");
}

auto test_parser_disambiguates_tilde_splice_from_bitwise_not() -> void {
  auto parsed = parse_source(
      read_program("parser_disambiguates_tilde_splice_from_bitwise_not.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1, "expected single function item");

  auto *run_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected run function declaration");
  expect(run_decl->body_stmts.size() == 7,
         "expected six let bindings plus a return statement");

  auto initializer_of =
      [](cinder::ast::node *stmt_node) -> cinder::ast::expr * {
    auto *let = expect_node<cinder::ast::let_stmt>(
        stmt_node, cinder::ast::node_kind::let_stmt, "expected let statement");
    return let->initializer.get();
  };

  auto *not_five = expect_expr<cinder::ast::unary_expr>(
      initializer_of(run_decl->body_stmts[0].get()),
      cinder::ast::node_kind::unary_expr,
      "expected `~5` to parse as bitwise complement, not a splice");
  expect(not_five->op == cinder::ast::unary_op::bit_not,
         "expected `~5` unary op to be bit_not");

  expect_expr<cinder::ast::unary_expr>(
      initializer_of(run_decl->body_stmts[1].get()),
      cinder::ast::node_kind::unary_expr,
      "expected `~true` to parse as bitwise complement, not a splice");

  expect_expr<cinder::ast::unary_expr>(
      initializer_of(run_decl->body_stmts[2].get()),
      cinder::ast::node_kind::unary_expr,
      "expected `~\"str\"` to parse as bitwise complement, not a splice");

  auto *neg_operand_owner = expect_expr<cinder::ast::unary_expr>(
      initializer_of(run_decl->body_stmts[3].get()),
      cinder::ast::node_kind::unary_expr,
      "expected `~-x` to parse as bitwise complement, not a splice");
  expect(neg_operand_owner->op == cinder::ast::unary_op::bit_not,
         "expected `~-x` outer op to be bit_not");
  expect(neg_operand_owner->operand->kind == cinder::ast::node_kind::unary_expr,
         "expected `~-x` operand to itself be a negation");

  expect_expr<cinder::ast::splice_expr>(
      initializer_of(run_decl->body_stmts[4].get()),
      cinder::ast::node_kind::splice_expr,
      "expected `~foo` to still parse as a splice expression");

  expect_expr<cinder::ast::splice_expr>(
      initializer_of(run_decl->body_stmts[5].get()),
      cinder::ast::node_kind::splice_expr,
      "expected `~foo[i32]()` to still parse as a splice expression");
}

auto test_parser_accepts_if_let_expression() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_if_let_expression.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1,
         "expected a single top-level function declaration");

  auto *run_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected run function declaration");
  expect(run_decl->body_stmts.size() == 2,
         "expected two statements in function body");

  auto *let_stmt = expect_node<cinder::ast::let_stmt>(
      run_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected let-binding statement");
  auto *if_expr = expect_expr<cinder::ast::if_expr>(
      let_stmt->initializer.get(), cinder::ast::node_kind::if_expr,
      "expected `if let` initializer to parse as an if-expression");

  expect(if_expr->branches.size() == 2,
         "expected the `if let` and `elif let` branches");
  expect(if_expr->else_body.size() == 1, "expected the `else` body");

  const auto &if_branch = if_expr->branches[0];
  expect(if_branch.let_pattern != nullptr,
         "expected `if let` pattern to be preserved");
  expect(if_branch.let_expr != nullptr,
         "expected `if let` scrutinee to be preserved");
  expect(if_branch.body.size() == 1, "expected the `if let` branch body");

  const auto &elif_branch = if_expr->branches[1];
  expect(elif_branch.let_pattern != nullptr,
         "expected `elif let` pattern to be preserved");
  expect(elif_branch.let_expr != nullptr,
         "expected `elif let` scrutinee to be preserved");
}

auto test_parser_accepts_multiline_if_expression() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_multiline_if_expression.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1,
         "expected a single top-level function declaration");

  auto *run_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected run function declaration");
  expect(run_decl->body_stmts.size() == 2,
         "expected two statements in function body");

  auto *let_stmt = expect_node<cinder::ast::let_stmt>(
      run_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected let-binding statement");
  auto *if_expr = expect_expr<cinder::ast::if_expr>(
      let_stmt->initializer.get(), cinder::ast::node_kind::if_expr,
      "expected multi-line `if` initializer to parse as an if-expression");

  expect(if_expr->branches.size() == 2,
         "expected the `if` and `elif` branches");
  expect(if_expr->else_body.size() == 1,
         "expected the block-form `else` body to be populated");
  expect(if_expr->branches[0].body.size() == 1,
         "expected the block-form `if` body to be populated");
  expect(if_expr->branches[1].body.size() == 1,
         "expected the block-form `elif` body to be populated");
}

auto test_parser_accepts_multi_arity_higher_kinded_params() -> void {
  auto parsed = parse_source(
      read_program("parser_accepts_multi_arity_higher_kinded_params.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *trait_decl = expect_node<cinder::ast::trait_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::trait_decl,
      "expected bifunctor trait declaration");
  expect(trait_decl->type_params.size() == 1,
         "expected one trait type parameter");
  expect(trait_decl->type_params[0].higher_kinded_arity == 2,
         "expected `F[_, _]` to record a higher-kinded arity of 2");
  expect(trait_decl->items.size() == 1, "expected the bimap signature");
}

auto test_parser_accepts_phase1_audit_regressions() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_phase1_audit_regressions.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 6,
         "expected audit regression source to parse cleanly");

  auto *module_use = expect_node<cinder::ast::use_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::use_decl,
      "expected module-visible use declaration");
  expect(module_use->visibility == cinder::ast::visibility::module,
         "expected module visibility on use declaration");

  auto *file_module = expect_node<cinder::ast::sub_module_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::sub_module_decl,
      "expected file-visible submodule declaration");
  expect(file_module->visibility == cinder::ast::visibility::file,
         "expected file visibility on module declaration");

  auto *impl_decl = expect_node<cinder::ast::impl_decl>(
      parsed.file->items[4].get(), cinder::ast::node_kind::impl_decl,
      "expected higher-kinded impl declaration");
  expect(impl_decl->trait_type != nullptr, "expected impl trait type");
  expect(impl_decl->for_type == nullptr,
         "expected impl without explicit `for` type to omit for_type");

  auto *handle_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[5].get(), cinder::ast::node_kind::func_decl,
      "expected async handle function");
  expect(handle_decl->body_stmts.size() == 3,
         "expected handle body statements to be preserved");

  auto *on_stmt = expect_node<cinder::ast::let_stmt>(
      handle_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected await on binding");
  auto *await_expr = expect_expr<cinder::ast::await_expr>(
      on_stmt->initializer.get(), cinder::ast::node_kind::await_expr,
      "expected await expression");
  auto *on_expr = expect_expr<cinder::ast::on_expr>(
      await_expr->operand.get(), cinder::ast::node_kind::on_expr,
      "expected single-argument on expression");
  expect(on_expr->context_type != nullptr, "expected on context type/value");
  expect(on_expr->sender == nullptr, "expected no second on argument");

  auto *crew_stmt = expect_node<cinder::ast::crew_stmt>(
      handle_decl->body_stmts[1].get(), cinder::ast::node_kind::crew_stmt,
      "expected plain crew statement");
  expect(crew_stmt->options.empty(), "expected plain crew without options");
}

auto test_parser_disambiguates_module_visibility_from_module_decl() -> void {
  // `module` is dual-purpose: the module-visibility modifier and the
  // sub_module_decl keyword share one spelling. `module inner:` (bare) must
  // parse as a default-visibility submodule; `module module inner:` (doubled)
  // must parse as an explicitly module-visible submodule.
  auto parsed = parse_source(read_program(
      "parser_disambiguates_module_visibility_from_module_decl.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 2, "expected two submodule declarations");

  auto *bare = expect_node<cinder::ast::sub_module_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::sub_module_decl,
      "expected bare submodule declaration");
  expect(bare->name == "inner", "expected submodule named `inner`");
  expect(bare->visibility == cinder::ast::visibility::def,
         "expected default visibility on bare `module inner:`");

  auto *explicit_module = expect_node<cinder::ast::sub_module_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::sub_module_decl,
      "expected explicitly module-visible submodule declaration");
  expect(explicit_module->name == "explicit_inner",
         "expected submodule named `explicit_inner`");
  expect(explicit_module->visibility == cinder::ast::visibility::module,
         "expected explicit module visibility on `module module ...:`");
}

/// A module body is a block and only a block. Both non-block spellings used
/// to be dropped in silence: the parser consumed the `:`, found no INDENT,
/// and left `items` empty — so `module inner: pub type holder = ...` declared
/// an *empty* `inner` and the caller went on to parse `pub type holder` as an
/// item of the parent module. No diagnostic anywhere, and `inner.holder`
/// resolved to nothing while a bare `holder` resolved fine.
auto test_parser_rejects_non_block_module_body() -> void {
  auto same_line =
      parse_source(read_program("parser_rejects_non_block_module_body_1.cn"));
  expect(same_line.error_count > 0,
         "expected a same-line module body to be reported, not dropped");
  expect(same_line.diagnostics.find("expected an indented block after `:`") !=
             std::string::npos,
         same_line.diagnostics);

  auto unindented =
      parse_source(read_program("parser_rejects_non_block_module_body_2.cn"));
  expect(unindented.error_count > 0,
         "expected `:` with no indented block to be reported");
  expect(unindented.diagnostics.find("expected an indented block after `:`") !=
             std::string::npos,
         unindented.diagnostics);

  // A bodyless `module child` (contents in another file) is a different
  // construct and stays valid — the diagnostic above must not swallow it.
  auto forward =
      parse_source(read_program("parser_rejects_non_block_module_body_3.cn"));
  expect(forward.error_count == 0, forward.diagnostics);
}

auto test_parser_disambiguates_index_from_generic_instantiation() -> void {
  auto parsed = parse_source(
      read_program("parser_disambiguates_index_from_generic_instantiation.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);

  auto *run_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected run function");
  expect(run_decl->body_stmts.size() == 3,
         "expected three statements in run's body");

  // A single unnamed bracket argument on a bare identifier is real indexing.
  auto *index_stmt = expect_node<cinder::ast::let_stmt>(
      run_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected indexing let binding");
  expect_expr<cinder::ast::index_expr>(
      index_stmt->initializer.get(), cinder::ast::node_kind::index_expr,
      "expected `values[0]` to parse as an index expression");

  // Bracket args immediately followed by a parenthesized call remain an
  // (outer) call expression — explicit generic instantiation.
  auto *call_stmt = expect_node<cinder::ast::let_stmt>(
      run_decl->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
      "expected generic-instantiation let binding");
  expect_expr<cinder::ast::call_expr>(
      call_stmt->initializer.get(), cinder::ast::node_kind::call_expr,
      "expected `identity[int32](5)` to parse as a call expression");
}

/// spec/todo.md item 7: a struct literal whose head carries explicit type
/// arguments, `box[int32] { cur: 0 }`, used to not parse at all. `box[int32]`
/// alone is the same ambiguous shape `test_parser_disambiguates_index_from_
/// generic_instantiation` exercises (indexing vs. generic instantiation), and
/// `parse_postfix` never considered a `{` following the resolved bracket
/// suffix, so the `{` was left as a stray token. This must be settled before
/// the postfix machinery sees the brackets at all — see
/// `parse_ident_or_path_expr` in parser.cpp.
auto test_parser_accepts_generic_struct_literal_type_args() -> void {
  auto parsed = parse_source(
      read_program("parser_accepts_generic_struct_literal_type_args.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);

  auto *run_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected run function");
  expect(run_decl->body_stmts.size() == 3,
         "expected three statements in run's body");

  auto *literal_stmt = expect_node<cinder::ast::let_stmt>(
      run_decl->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected generic struct literal let binding");
  auto *literal = expect_expr<cinder::ast::struct_expr>(
      literal_stmt->initializer.get(), cinder::ast::node_kind::struct_expr,
      "expected `box[int32] { cur: 0 }` to parse as a struct literal");
  expect(literal->type_name != nullptr,
         "expected the generic struct literal to preserve its type name");
  auto *type_name = expect_expr<cinder::ast::ident_expr>(
      literal->type_name.get(), cinder::ast::node_kind::ident_expr,
      "expected a bare identifier type name");
  expect(type_name->name == "box", "expected type name `box`");
  expect(literal->type_args.size() == 1, "expected one explicit type argument");
  expect(literal->type_args[0].value != nullptr &&
             literal->type_args[0].value->kind ==
                 cinder::ast::node_kind::named_type,
         "expected the explicit type argument to resolve as a named type");
  expect(literal->fields.size() == 1,
         "expected the one field initializer to survive");

  // A single unnamed bracket argument on a bare identifier with no `{`
  // following must still parse as ordinary indexing — the speculative
  // type-argument-list parse must back out cleanly.
  auto *index_stmt = expect_node<cinder::ast::let_stmt>(
      run_decl->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
      "expected indexing let binding");
  expect_expr<cinder::ast::index_expr>(
      index_stmt->initializer.get(), cinder::ast::node_kind::index_expr,
      "expected `values[0]` to still parse as an index expression");
}

auto test_parser_accepts_extend_block() -> void {
  auto parsed = parse_source(read_program("parser_accepts_extend_block.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1, "expected one top-level extend item");

  auto *extend_decl = expect_node<cinder::ast::extend_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::extend_decl,
      "expected extend declaration");
  expect(extend_decl->for_type != nullptr,
         "expected extend block to carry a target type");
  expect(extend_decl->items.size() == 1,
         "expected one method in the extend block");
  expect_node<cinder::ast::func_decl>(
      extend_decl->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected extend member to be a function declaration");
}

/// `extend[T] holder[T]:` — a parameterized inherent block. The type
/// parameters sit between `extend` and the target, as on `impl`, and are what
/// let the block name the type it is generic over (spec/todo.md items 7, 11).
auto test_parser_accepts_parameterized_extend_block() -> void {
  auto parsed = parse_source(
      read_program("parser_accepts_parameterized_extend_block.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1, "expected one top-level extend item");

  auto *extend_decl = expect_node<cinder::ast::extend_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::extend_decl,
      "expected extend declaration");
  expect(extend_decl->type_params.size() == 2,
         "expected extend block to carry both of its type parameters");
  expect(extend_decl->type_params[0].name == "A",
         "expected first extend type parameter to be `A`");
  expect(extend_decl->type_params[1].name == "B",
         "expected second extend type parameter to be `B`");
  expect(extend_decl->for_type != nullptr,
         "expected extend block to carry a target type");
  expect(extend_decl->items.size() == 1,
         "expected one method in the extend block");
}

auto test_parser_accepts_intrinsic_def() -> void {
  auto parsed = parse_source(read_program("parser_accepts_intrinsic_def.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 2, "expected two intrinsic decls");

  auto *rt_write = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected rt_write to parse as a function declaration");
  expect(rt_write->modifiers.is_intrinsic,
         "expected rt_write to carry the intrinsic modifier");
  expect(rt_write->body_expr == nullptr && rt_write->body_stmts.empty(),
         "expected intrinsic declaration to have no body");
  expect(rt_write->params.size() == 2, "expected two rt_write parameters");
  expect(rt_write->return_type != nullptr,
         "expected rt_write to carry a return type");

  auto *rt_stdout = expect_node<cinder::ast::func_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::func_decl,
      "expected rt_stdout to parse as a function declaration");
  expect(rt_stdout->modifiers.is_intrinsic,
         "expected rt_stdout to carry the intrinsic modifier");
  expect(rt_stdout->visibility == cinder::ast::visibility::pub,
         "expected pub intrinsic def to preserve visibility");
}

auto test_parser_rejects_intrinsic_def_with_body() -> void {
  auto parsed =
      parse_source(read_program("parser_rejects_intrinsic_def_with_body.cn"));

  expect(parsed.error_count > 0,
         "expected a body on an intrinsic def to be reported as an error");
}

auto test_parser_accepts_generator_def_and_yield() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_generator_def_and_yield.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 4, "expected four function declarations");

  auto *counter = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected counter to parse as a function declaration");
  expect(counter->modifiers.is_generator,
         "expected counter to carry the generator modifier");
  expect(counter->return_type != nullptr, "expected counter return type");
  expect(counter->return_type->kind == cinder::ast::node_kind::existential_type,
         "expected `some iterator[int32]` to parse as an existential type");
  auto *ety =
      dynamic_cast<cinder::ast::existential_type *>(counter->return_type.get());
  expect(ety->value.terms.size() == 1, "expected one bound term");
  expect(ety->value.terms[0].type != nullptr,
         "expected the bound term's type to be present");
  expect(ety->value.terms[0].type->kind == cinder::ast::node_kind::named_type,
         "expected `iterator[int32]` to parse as a named type");
  auto *iterator_type =
      dynamic_cast<cinder::ast::named_type *>(ety->value.terms[0].type.get());
  expect(iterator_type->path.size() == 1 &&
             iterator_type->path[0] == "iterator",
         "expected bound term to name `iterator`");
  expect(iterator_type->type_args.size() == 1,
         "expected `iterator[int32]` to carry one type argument");

  expect(counter->body_stmts.size() == 2,
         "expected two yield statements in counter's body");
  auto *first_yield_stmt = expect_node<cinder::ast::expr_stmt>(
      counter->body_stmts[0].get(), cinder::ast::node_kind::expr_stmt,
      "expected first yield to parse as an expression statement");
  auto *first_yield = expect_expr<cinder::ast::yield_expr>(
      first_yield_stmt->expr.get(), cinder::ast::node_kind::yield_expr,
      "expected `yield 1` to parse as a yield expression");
  expect(first_yield->value != nullptr, "expected yield to carry a value");

  auto *counter2 = expect_node<cinder::ast::func_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::func_decl,
      "expected counter2 to parse as a function declaration");
  expect(counter2->modifiers.is_pure && counter2->modifiers.is_generator,
         "expected `pure generator def` to set both modifiers");

  auto *counter3 = expect_node<cinder::ast::func_decl>(
      parsed.file->items[2].get(), cinder::ast::node_kind::func_decl,
      "expected counter3 to parse as a function declaration");
  expect(counter3->modifiers.is_pure && counter3->modifiers.is_generator,
         "expected `generator pure def` to set both modifiers regardless of "
         "order");

  // Regression: `await yield` (the no-value coroutine handoff form) must
  // still parse unchanged now that bare `yield <expr>` is also a primary
  // expression — the two are disambiguated by leading token.
  auto *check_await = expect_node<cinder::ast::func_decl>(
      parsed.file->items[3].get(), cinder::ast::node_kind::func_decl,
      "expected check_await to parse as a function declaration");
  expect(check_await->body_stmts.size() == 1,
         "expected a single statement in check_await's body");
  auto *await_stmt = expect_node<cinder::ast::expr_stmt>(
      check_await->body_stmts[0].get(), cinder::ast::node_kind::expr_stmt,
      "expected `await yield` to parse as an expression statement");
  auto *await_yield = expect_expr<cinder::ast::await_expr>(
      await_stmt->expr.get(), cinder::ast::node_kind::await_expr,
      "expected `await yield` to parse as an await expression");
  expect(await_yield->is_yield,
         "expected `await yield` to set the no-value coroutine handoff flag");
  expect(await_yield->operand == nullptr,
         "expected `await yield` to carry no operand");
}

/// A number in a pattern, and either end of a range, may have a `-`, and a
/// range ends at its bound, so that a guard or a `|` may follow it.
auto test_parser_reads_negative_patterns() -> void {
  auto parsed = parse_source("module t\n"
                             "def f(x: int32) -> int32:\n"
                             "    return match x:\n"
                             "        -5 => 1\n"
                             "        -9..=-7 if x > 0 => 2\n"
                             "        1..3 | 7.. => 3\n"
                             "        _ => 4\n");
  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *func = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected a function");
  auto *returned = expect_node<cinder::ast::return_stmt>(
      func->body_stmts[0].get(), cinder::ast::node_kind::return_stmt,
      "expected a return");
  auto *match = expect_node<cinder::ast::match_expr>(
      returned->value.get(), cinder::ast::node_kind::match_expr,
      "expected a match");
  expect(match->arms.size() == 4, "expected four arms");

  auto *literal = expect_node<cinder::ast::literal_pattern>(
      match->arms[0].pattern.get(), cinder::ast::node_kind::literal_pattern,
      "expected a literal pattern");
  expect(literal->negated && literal->value == "5",
         "expected the `-` kept apart from the digits");

  auto *range = expect_node<cinder::ast::range_pattern>(
      match->arms[1].pattern.get(), cinder::ast::node_kind::range_pattern,
      "expected a range pattern");
  expect(range->inclusive, "expected `..=`");
  for (const auto *bound : {range->start.get(), range->end.get()}) {
    expect(bound != nullptr &&
               bound->kind == cinder::ast::node_kind::unary_expr,
           "expected a `-` on both bounds");
  }
  expect(match->arms[1].guard != nullptr, "expected the guard after the range");

  auto *either = expect_node<cinder::ast::or_pattern>(
      match->arms[2].pattern.get(), cinder::ast::node_kind::or_pattern,
      "expected two alternatives");
  expect(either->alternatives.size() == 2, "expected two alternatives");
}

auto test_parser_accepts_mut_binding_pattern() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_mut_binding_pattern.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 2,
         "expected trait and function declarations");

  auto *trait_decl = expect_node<cinder::ast::trait_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::trait_decl,
      "expected trait declaration");
  auto *drop_func = expect_node<cinder::ast::func_decl>(
      trait_decl->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected drop function item");
  expect(drop_func->params.size() == 1, "expected a single self parameter");
  auto *self_pattern = expect_pattern<cinder::ast::binding_pattern>(
      drop_func->params[0].pattern.get(),
      cinder::ast::node_kind::binding_pattern,
      "expected self to parse as a binding pattern");
  expect(self_pattern->name == "self", "expected the parameter named self");
  expect(self_pattern->is_mut, "expected `mut self` to mark is_mut");

  auto *run_func = expect_node<cinder::ast::func_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::func_decl,
      "expected run function declaration");
  auto *let_stmt = expect_node<cinder::ast::let_stmt>(
      run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected let mut statement");
  auto *count_pattern = expect_pattern<cinder::ast::binding_pattern>(
      let_stmt->pattern.get(), cinder::ast::node_kind::binding_pattern,
      "expected count to parse as a binding pattern");
  expect(count_pattern->is_mut, "expected `let mut count` to mark is_mut");
}

auto test_parser_splits_string_interpolation() -> void {
  // Plain strings (even with a doubled `{{`/`}}` escape) stay a single
  // `literal_expr`, matching the "zero-cost by default" design goal.
  {
    auto parsed =
        parse_source(read_program("parser_splits_string_interpolation_1.cn"));
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *run_func = expect_node<cinder::ast::func_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
        "expected run function declaration");
    auto *let_a = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
        "expected let a statement");
    expect_expr<cinder::ast::literal_expr>(
        let_a->initializer.get(), cinder::ast::node_kind::literal_expr,
        "expected plain string literal to stay a literal_expr");
    auto *let_b = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
        "expected let b statement");
    auto *lit_b = expect_expr<cinder::ast::literal_expr>(
        let_b->initializer.get(), cinder::ast::node_kind::literal_expr,
        "expected doubled-brace string to stay a literal_expr");
    expect(lit_b->value.find("{{") != std::string::npos,
           "expected the doubled braces to remain in the raw token text "
           "unchanged (un-doubling happens later, when the literal is "
           "decoded)");
  }

  // A basic `{expr}` interpolation with no spec.
  {
    auto parsed =
        parse_source(read_program("parser_splits_string_interpolation_2.cn"));
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *run_func = expect_node<cinder::ast::func_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
        "expected run function declaration");
    auto *let_msg = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
        "expected let msg statement");
    auto *interp = expect_expr<cinder::ast::interpolated_string_expr>(
        let_msg->initializer.get(),
        cinder::ast::node_kind::interpolated_string_expr,
        "expected an interpolated_string_expr");
    expect(interp->segments.size() == 3,
           "expected literal/expr/literal segments");
    expect(interp->segments[0].is_literal &&
               interp->segments[0].literal_text == "Hello, ",
           "expected the leading literal segment text");
    expect(!interp->segments[1].is_literal,
           "expected the middle segment to be an embedded expression");
    auto *name_ident = expect_expr<cinder::ast::ident_expr>(
        interp->segments[1].value.get(), cinder::ast::node_kind::ident_expr,
        "expected the embedded expression to be a bare identifier");
    expect(name_ident->name == "name", "expected identifier name `name`");
    expect(!interp->segments[1].self_doc && !interp->segments[1].has_spec,
           "expected no self-doc/spec on a plain `{name}`");
    expect(interp->segments[2].is_literal &&
               interp->segments[2].literal_text == "!",
           "expected the trailing literal segment text");
  }

  // A format spec, a dynamic width, and self-documenting `=`.
  {
    auto parsed =
        parse_source(read_program("parser_splits_string_interpolation_3.cn"));
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *run_func = expect_node<cinder::ast::func_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
        "expected run function declaration");

    auto *let_a = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
        "expected let a statement");
    auto *interp_a = expect_expr<cinder::ast::interpolated_string_expr>(
        let_a->initializer.get(),
        cinder::ast::node_kind::interpolated_string_expr,
        "expected an interpolated_string_expr for `{total :.2f}`");
    expect(interp_a->segments.size() == 1, "expected a single segment");
    expect(interp_a->segments[0].has_spec, "expected a parsed format spec");
    expect(interp_a->segments[0].spec.type_char == 'f',
           "expected type char `f`");
    expect(
        std::holds_alternative<size_t>(interp_a->segments[0].spec.precision) &&
            std::get<size_t>(interp_a->segments[0].spec.precision) == 2,
        "expected literal precision 2");

    auto *let_b = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
        "expected let b statement");
    auto *interp_b = expect_expr<cinder::ast::interpolated_string_expr>(
        let_b->initializer.get(),
        cinder::ast::node_kind::interpolated_string_expr,
        "expected an interpolated_string_expr for the dynamic-width case");
    expect(interp_b->segments.size() == 1, "expected a single segment");
    expect(std::holds_alternative<cinder::ast::ptr<cinder::ast::expr>>(
               interp_b->segments[0].spec.width),
           "expected a dynamic (sub-expression) width");
    expect(std::holds_alternative<cinder::ast::ptr<cinder::ast::expr>>(
               interp_b->segments[0].spec.precision),
           "expected a dynamic (sub-expression) precision");

    auto *let_c = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[2].get(), cinder::ast::node_kind::let_stmt,
        "expected let c statement");
    auto *interp_c = expect_expr<cinder::ast::interpolated_string_expr>(
        let_c->initializer.get(),
        cinder::ast::node_kind::interpolated_string_expr,
        "expected an interpolated_string_expr for `{total=}`");
    expect(interp_c->segments.size() == 1, "expected a single segment");
    expect(interp_c->segments[0].self_doc, "expected self_doc to be set");
    expect(interp_c->segments[0].source_text == "total",
           "expected the self-documenting source text to be `total`");
    expect(!interp_c->segments[0].has_spec,
           "expected no format spec on `{total=}`");
  }

  // A named-argument `:` inside a nested call, and a nested struct literal's
  // own `{...}`, must not be mistaken for the interpolation's own `=`/`:`.
  {
    auto parsed =
        parse_source(read_program("parser_splits_string_interpolation_4.cn"));
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *run_func = expect_node<cinder::ast::func_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
        "expected run function declaration");
    auto *let_a = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
        "expected let a statement");
    auto *interp_a = expect_expr<cinder::ast::interpolated_string_expr>(
        let_a->initializer.get(),
        cinder::ast::node_kind::interpolated_string_expr,
        "expected an interpolated_string_expr for `{f(x: 1)}`");
    expect(interp_a->segments.size() == 1, "expected a single segment");
    expect(!interp_a->segments[0].has_spec,
           "expected the named-arg `:` to not be mistaken for a format spec");
    expect_expr<cinder::ast::call_expr>(
        interp_a->segments[0].value.get(), cinder::ast::node_kind::call_expr,
        "expected the embedded expression to be a call");

    auto *let_b = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
        "expected let b statement");
    auto *interp_b = expect_expr<cinder::ast::interpolated_string_expr>(
        let_b->initializer.get(),
        cinder::ast::node_kind::interpolated_string_expr,
        "expected an interpolated_string_expr for the struct-literal case");
    expect(interp_b->segments.size() == 1, "expected a single segment");
    expect(!interp_b->segments[0].has_spec,
           "expected the struct literal's own fields to not be mistaken for "
           "a format spec");
    expect_expr<cinder::ast::struct_expr>(
        interp_b->segments[0].value.get(), cinder::ast::node_kind::struct_expr,
        "expected the embedded expression to be a struct literal");
  }

  // Comparison operators ending in `=` (`==`, `!=`, `<=`, `>=`) must not be
  // mistaken for the self-documenting `expr=` marker, which only applies
  // when the `=` is immediately followed by `}` or `:`.
  {
    auto parsed =
        parse_source(read_program("parser_splits_string_interpolation_5.cn"));
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *run_func = expect_node<cinder::ast::func_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
        "expected run function declaration");
    const std::array<size_t, 4> stmt_indices = {0, 1, 2, 3};
    const std::array<std::string_view, 4> labels = {"==", "!=", "<=", ">="};
    for (size_t i = 0; i < stmt_indices.size(); ++i) {
      auto *let_stmt = expect_node<cinder::ast::let_stmt>(
          run_func->body_stmts.at(stmt_indices.at(i)).get(),
          cinder::ast::node_kind::let_stmt, "expected a let statement");
      auto *interp = expect_expr<cinder::ast::interpolated_string_expr>(
          let_stmt->initializer.get(),
          cinder::ast::node_kind::interpolated_string_expr,
          "expected an interpolated_string_expr");
      expect(interp->segments.size() == 1, "expected a single segment");
      expect(!interp->segments[0].self_doc,
             std::string("expected no self-doc marker for `") +
                 std::string(labels.at(i)) + "`");
      expect(!interp->segments[0].has_spec,
             std::string("expected no format spec for `") +
                 std::string(labels.at(i)) + "`");
      expect_expr<cinder::ast::binary_expr>(
          interp->segments[0].value.get(), cinder::ast::node_kind::binary_expr,
          std::string("expected the embedded expression to be a `") +
              std::string(labels.at(i)) + "` comparison");
    }
  }

  // `\u{...}` escapes are variable-width; the interpolation scanner must
  // skip their whole `{...}` span rather than one character past the `\`,
  // or the escape's own `{` gets mistaken for a real interpolation hole.
  {
    auto parsed = parse_source(
        read_program("parser_splits_string_interpolation_unicode_escape.cn"));
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *run_func = expect_node<cinder::ast::func_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
        "expected run function declaration");
    auto *let_a = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
        "expected let a statement");
    expect_expr<cinder::ast::literal_expr>(
        let_a->initializer.get(), cinder::ast::node_kind::literal_expr,
        "expected a `\\u{...}`-only string to stay a literal_expr, not be "
        "mistaken for an interpolation");

    auto *let_b = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[1].get(), cinder::ast::node_kind::let_stmt,
        "expected let b statement");
    auto *interp_b = expect_expr<cinder::ast::interpolated_string_expr>(
        let_b->initializer.get(),
        cinder::ast::node_kind::interpolated_string_expr,
        "expected the real `{name}` interpolation to still be recognized "
        "past the `\\u{...}` escape");
    expect(interp_b->segments.size() == 2,
           "expected a leading literal segment and the `name` expr segment");
    expect(!interp_b->has_error,
           "expected the `\\u{1F600}` escape to decode cleanly rather than "
           "being reported as an invalid escape sequence");
    const std::string decoded_emoji = "\xF0\x9F\x98\x80"; // U+1F600
    expect(interp_b->segments[0].is_literal &&
               interp_b->segments[0].literal_text ==
                   "emoji " + decoded_emoji + " and ",
           "expected the `\\u{1F600}` escape to decode to its UTF-8 bytes "
           "within the leading literal segment");
    expect(!interp_b->segments[1].is_literal,
           "expected the middle segment to be the embedded `name` "
           "expression");
  }
}

auto test_parser_classifies_quote_fragment_kind() -> void {
  // `value` — a bare identifier, no statement structure: expr fragment.
  {
    auto parsed = parse_source("module sample\n"
                               "\n"
                               "def run(value):\n"
                               "  let quoted = `value`\n");
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *run_func = expect_node<cinder::ast::func_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
        "expected run function");
    auto *let_quoted = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
        "expected let-quoted statement");
    auto *quote = expect_expr<cinder::ast::quote_expr>(
        let_quoted->initializer.get(), cinder::ast::node_kind::quote_expr,
        "expected a quote_expr initializer");
    expect(quote->fragment_kind == cinder::ast::quote_fragment_kind::expr,
           "expected `value` to classify as an expr fragment");
    expect_node<cinder::ast::ident_expr>(quote->parsed_body.get(),
                                         cinder::ast::node_kind::ident_expr,
                                         "expected the fragment body to be the "
                                         "bare identifier `value`");
  }

  // `(value + 1)` — the outer `(...)` right after the opening backtick is
  // consumed by `parse_quote_expr` itself as a grouping delimiter for the
  // quote syntax (so nested backticks stay unambiguous), not literal
  // parenthesized-expression content — so the captured tokens are just
  // `value + 1`, an ordinary binary expression, still an expr fragment.
  {
    auto parsed = parse_source("module sample\n"
                               "\n"
                               "def run(value):\n"
                               "  let grouped = `(value + 1)`\n");
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *run_func = expect_node<cinder::ast::func_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
        "expected run function");
    auto *let_grouped = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
        "expected let-grouped statement");
    auto *quote = expect_expr<cinder::ast::quote_expr>(
        let_grouped->initializer.get(), cinder::ast::node_kind::quote_expr,
        "expected a quote_expr initializer");
    expect(quote->fragment_kind == cinder::ast::quote_fragment_kind::expr,
           "expected `(value + 1)` to classify as an expr fragment");
    expect_node<cinder::ast::binary_expr>(
        quote->parsed_body.get(), cinder::ast::node_kind::binary_expr,
        "expected the fragment body to be the binary expression `value + 1`, "
        "with the wrapping parens consumed as quote-grouping syntax rather "
        "than becoming a group_expr node");
  }

  // `x = 5` — real statement structure: stmt fragment.
  {
    auto parsed = parse_source("module sample\n"
                               "\n"
                               "def run(x):\n"
                               "  let assigned = `x = 5`\n");
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *run_func = expect_node<cinder::ast::func_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
        "expected run function");
    auto *let_assigned = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
        "expected let-assigned statement");
    auto *quote = expect_expr<cinder::ast::quote_expr>(
        let_assigned->initializer.get(), cinder::ast::node_kind::quote_expr,
        "expected a quote_expr initializer");
    expect(quote->fragment_kind == cinder::ast::quote_fragment_kind::stmt,
           "expected `x = 5` to classify as a stmt fragment");
    expect_node<cinder::ast::assign_stmt>(
        quote->parsed_body.get(), cinder::ast::node_kind::assign_stmt,
        "expected the fragment body to be an assignment statement");
  }

  // `impl show for point:` — an item: def_expr fragment. `static def`
  // doesn't exist in the grammar yet (see comptime-evaluation plan's R1),
  // so this uses a plain `static let` binding instead of the reference
  // doc's `static def derive_show[T]()` shape — classification doesn't
  // care which kind of `static` form is holding the quote.
  {
    auto parsed = parse_source("module sample\n"
                               "\n"
                               "static let derive_show: def_expr = "
                               "`impl show for point:`\n");
    expect(parsed.error_count == 0, parsed.diagnostics);
    auto *derive_decl = expect_node<cinder::ast::static_decl>(
        parsed.file->items[0].get(), cinder::ast::node_kind::static_decl,
        "expected the derive_show static let");
    auto *quote = expect_expr<cinder::ast::quote_expr>(
        derive_decl->initializer.get(), cinder::ast::node_kind::quote_expr,
        "expected the static binding's initializer to be a quote_expr");
    expect(quote->fragment_kind == cinder::ast::quote_fragment_kind::def_expr,
           "expected `impl show for point:` to classify as a def_expr "
           "fragment");
    expect_node<cinder::ast::impl_decl>(
        quote->parsed_body.get(), cinder::ast::node_kind::impl_decl,
        "expected the fragment body to be an impl declaration");
  }
}

/// A `` `(...)` `` quote wraps its content in a real, literal `(` — which
/// the lexer treats as an ordinary bracket, suppressing NEWLINE/INDENT/
/// DEDENT synthesis for its whole span (`bracket_depth_ > 0`, `lexer.h`).
/// Left unhandled, that means indentation-block-sensitive content (an
/// `impl` with a method body) can never lex correctly inside `` `(...)` ``:
/// the lexer would never see the INDENT that starts the block, so the
/// parser would see an empty body with no diagnostic at all. `lexer.h`'s
/// `(`/`)` cases special-case the wrapper paren pair (not bumping
/// `bracket_depth_`, and force-emitting the DEDENTs the quoted block owes
/// right at the closing `)`, regardless of nested real parens like a
/// `(self)` parameter list in between — mirrored by `parse_quote_expr`'s
/// own real-paren-nesting tracking, so lexer and parser agree on exactly
/// which `)` closes the wrapper. This test is the regression check for
/// that whole mechanism, using the shape `semantic::checker::
/// resolve_item_splices` (item-level splice, check.cpp) actually needs:
/// a multi-line `impl` block, with a method that has a parenthesized
/// parameter list, quoted inside `` `(...)` ``.
auto test_parser_parses_multiline_indented_paren_quote() -> void {
  auto parsed = parse_source("module sample\n"
                             "\n"
                             "static def make_show_impl() -> def_expr:\n"
                             "    return `(impl show for point:\n"
                             "        def show(self) -> int32:\n"
                             "            return 42)`\n");
  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *fn_decl = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected the make_show_impl function");
  auto *return_stmt = expect_node<cinder::ast::return_stmt>(
      fn_decl->body_stmts[0].get(), cinder::ast::node_kind::return_stmt,
      "expected a return statement");
  auto *quote = expect_expr<cinder::ast::quote_expr>(
      return_stmt->value.get(), cinder::ast::node_kind::quote_expr,
      "expected the returned value to be a quote_expr");
  expect(quote->fragment_kind == cinder::ast::quote_fragment_kind::def_expr,
         "expected the quoted `impl` to classify as a def_expr fragment");
  auto *impl = expect_node<cinder::ast::impl_decl>(
      quote->parsed_body.get(), cinder::ast::node_kind::impl_decl,
      "expected the fragment body to be an impl declaration");
  expect(impl->items.size() == 1,
         "expected the quoted impl to contain exactly one method — if the "
         "lexer failed to preserve indentation inside `` `(...)` ``, this "
         "would be empty instead");
  auto *method = expect_node<cinder::ast::func_decl>(
      impl->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected the quoted impl's item to be the `show` method");
  expect(method->name == "show", "expected the method to be named `show`");
  expect(method->body_stmts.size() == 1,
         "expected `show`'s body to contain exactly one statement — if the "
         "closing `)` didn't emit the DEDENTs the block owed, this body "
         "would be empty instead");
}

auto test_script_module_synthesizes_main() -> void {
  auto parsed = parse_source(read_program("script_module_synthesizes_main.cn"));
  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 2,
         "expected the greet declaration plus one synthesized `main`");
  auto *greet = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected the greet declaration to stay a top-level item");
  expect(greet->name == "greet", "expected greet to keep its name");
  auto *synthesized = expect_node<cinder::ast::func_decl>(
      parsed.file->items[1].get(), cinder::ast::node_kind::func_decl,
      "expected a synthesized function appended after the declarations");
  expect(synthesized->name == "main",
         "expected the synthesized function to be named `main`");
  expect(synthesized->body_stmts.size() == 2,
         "expected both top-level statements to become `main`'s body");
  expect_node<cinder::ast::let_stmt>(
      synthesized->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected the `let` to run first in `main`");
  auto *ret = expect_node<cinder::ast::named_type>(
      synthesized->return_type.get(), cinder::ast::node_kind::named_type,
      "expected the synthesized `main` to be annotated `-> unit`");
  expect(ret->path.size() == 1 && ret->path[0] == "unit",
         "expected the synthesized return type to name `unit`");
}

auto test_script_module_rejects_statements_with_explicit_main() -> void {
  auto parsed = parse_source(
      read_program("script_module_rejects_statements_with_explicit_main.cn"));
  expect(parsed.error_count == 1,
         "expected exactly one error for mixing top-level statements with an "
         "explicit `def main`");
  expect(parsed.diagnostics.find("mixes top-level statements") !=
             std::string::npos,
         parsed.diagnostics);
}

auto test_script_module_without_statements_keeps_explicit_main() -> void {
  auto parsed = parse_source(
      read_program("script_module_without_statements_keeps_explicit_main.cn"));
  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1,
         "expected no synthesized second `main` for a declaration-only file");
}

auto test_non_main_module_rejects_top_level_statements() -> void {
  auto parsed = parse_source(
      read_program("non_main_module_rejects_top_level_statements_1.cn"));
  expect(parsed.error_count > 0,
         "expected top-level statements outside `module main` to error");
  expect(parsed.diagnostics.find("module main") != std::string::npos,
         "expected the diagnostic to teach that `module main` scripts allow "
         "top-level statements");
}

auto test_parser_accepts_signature_decl() -> void {
  auto parsed = parse_source(read_program("parser_accepts_signature_decl.cn"));
  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1, "expected one signature item");

  auto *sig = expect_node<cinder::ast::signature_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::signature_decl,
      "expected a signature_decl");
  expect(sig->name == "backend", "expected signature name `backend`");
  expect(sig->items.size() == 4, "expected four signature members");
  expect(sig->items[0]->kind ==
             cinder::ast::node_kind::associated_type_decl_node,
         "expected abstract `type conn` member");
  expect(sig->items[1]->kind == cinder::ast::node_kind::func_decl,
         "expected `def connect` member");
  expect(sig->items[3]->kind == cinder::ast::node_kind::static_decl,
         "expected `static default_port` member");
}

auto test_parser_rejects_signature_abstract_type_bound() -> void {
  auto parsed = parse_source(
      read_program("parser_rejects_signature_abstract_type_bound.cn"));
  expect(parsed.error_count > 0,
         "expected a bound on a signature abstract type to error");
  expect(parsed.diagnostics.find("not supported yet") != std::string::npos,
         parsed.diagnostics);
}

auto test_parser_accepts_parameterized_module() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_parameterized_module.cn"));
  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1, "expected one module item");

  auto *mod = expect_node<cinder::ast::sub_module_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::sub_module_decl,
      "expected a sub_module_decl");
  expect(mod->name == "audited", "expected module name `audited`");
  expect(mod->is_functor(), "expected a parameterized module (functor)");
  expect(mod->type_params.size() == 1, "expected one module parameter");
  expect(mod->type_params[0].name == "DB", "expected parameter named `DB`");
  expect(mod->type_params[0].bound_or_type != nullptr,
         "expected the `DB` parameter to carry a signature bound");
  expect(mod->items.size() == 1, "expected one item in the functor body");
}

auto test_parser_plain_submodule_is_not_functor() -> void {
  auto parsed =
      parse_source(read_program("parser_plain_submodule_is_not_functor.cn"));
  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *mod = expect_node<cinder::ast::sub_module_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::sub_module_decl,
      "expected a sub_module_decl");
  expect(!mod->is_functor(), "a plain submodule must not be a functor");
  expect(mod->type_params.empty(), "expected no module parameters");
}

auto test_parser_accepts_functor_instantiation_use() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_functor_instantiation_use.cn"));
  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(parsed.file->items.size() == 1, "expected one use item");

  auto *use = expect_node<cinder::ast::use_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::use_decl,
      "expected a use_decl");
  expect(use->path.size() == 1 && use->path[0] == "audited",
         "expected functor path `audited` to be preserved intact");
  expect(use->instantiation_args.size() == 1,
         "expected one instantiation argument");
  expect(use->selector.has_value(), "expected an `as` alias selector");
  expect(use->selector->kind == cinder::ast::use_selector_kind::single,
         "expected a single-item selector for the alias");
  expect(use->selector->items[0].alias == "db",
         "expected the instantiation to be aliased `db`");
}

auto test_parser_accepts_nested_functor_instantiation() -> void {
  auto parsed = parse_source(
      read_program("parser_accepts_nested_functor_instantiation.cn"));
  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *use = expect_node<cinder::ast::use_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::use_decl,
      "expected a use_decl");
  expect(use->instantiation_args.size() == 1,
         "expected one (nested) instantiation argument");
  expect(!use->selector.has_value(),
         "expected no alias for an un-aliased instantiation");
}

auto test_parser_accepts_lambda_result_and_paren_params() -> void {
  // Every one of these but the `pure`-prefixed form used to be a syntax
  // error: an unprefixed `(` reached the tuple parser, and an `ident ->`
  // head was never recognized as a lambda at all. Only `pure`/`move` got
  // routed to the lambda parser, which had handled both shapes all along.
  auto parsed = parse_source(
      read_program("parser_accepts_lambda_result_and_paren_params.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *run_func = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected run function declaration");

  const auto lambda_at = [&](size_t index) -> cinder::ast::lambda_expr * {
    auto *let_stmt = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[index].get(), cinder::ast::node_kind::let_stmt,
        "expected a let statement");
    return expect_node<cinder::ast::lambda_expr>(
        let_stmt->initializer.get(), cinder::ast::node_kind::lambda_expr,
        "expected the initializer to parse as a lambda");
  };

  // A declared result type has to survive, not merely parse: it is what the
  // checker propagates into the body as the expected type.
  expect(lambda_at(2)->return_type != nullptr,
         "expected `(x: int32) -> int32 =>` to keep its declared result");
  expect(lambda_at(2)->params.size() == 1, "expected one parenthesized param");
  expect(lambda_at(3)->return_type != nullptr,
         "expected `x -> int32 =>` to keep its declared result");
  expect(lambda_at(4)->params.size() == 2,
         "expected `(x, y) =>` to parse as two params, not a tuple");

  // The disambiguation must not swallow ordinary grouping.
  auto *group_let = expect_node<cinder::ast::let_stmt>(
      run_func->body_stmts[5].get(), cinder::ast::node_kind::let_stmt,
      "expected a let statement");
  expect(group_let->initializer->kind != cinder::ast::node_kind::lambda_expr,
         "expected `(3 + 4) * 2` to stay a grouped expression");
}

auto test_parser_accepts_lambda_capture_lists() -> void {
  auto parsed =
      parse_source(read_program("parser_accepts_lambda_capture_lists.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *run_func = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected run function declaration");

  const auto lambda_at = [&](size_t index) -> cinder::ast::lambda_expr * {
    auto *let_stmt = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[index].get(), cinder::ast::node_kind::let_stmt,
        "expected a let statement");
    return expect_node<cinder::ast::lambda_expr>(
        let_stmt->initializer.get(), cinder::ast::node_kind::lambda_expr,
        "expected the initializer to parse as a lambda");
  };

  auto *single = lambda_at(0);
  expect(single->captures.has_value(), "expected `[n] x =>` to carry a list");
  expect(single->captures->size() == 1, "expected one capture entry");
  expect((*single->captures)[0].name == "n", "expected the entry to name `n`");
  expect((*single->captures)[0].mode == cinder::ast::capture_mode::by_value,
         "expected a bare name to capture by value");

  // `[]` (capture nothing) and no list at all (capture implicitly) are
  // opposite ends of the spectrum, so they must stay distinguishable.
  auto *empty = lambda_at(1);
  expect(empty->captures.has_value() && empty->captures->empty(),
         "expected `[]` to parse as an empty-but-present capture list");
  expect(!lambda_at(5)->captures.has_value(),
         "expected a lambda with no list to leave `captures` unset");

  auto *modes = lambda_at(2);
  expect(modes->captures.has_value() && modes->captures->size() == 2,
         "expected two entries, the trailing comma tolerated");
  expect((*modes->captures)[0].mode == cinder::ast::capture_mode::by_ref,
         "expected `&p` to capture by reference");
  expect((*modes->captures)[1].mode == cinder::ast::capture_mode::by_mut_ref,
         "expected `&mut q` to capture by mutable reference");

  auto *prefixed = lambda_at(3);
  expect(prefixed->is_pure && prefixed->is_move,
         "expected `pure move` to survive in front of a capture list");
  expect(prefixed->captures.has_value(),
         "expected the list after `pure move` to be recognized");
  expect(prefixed->return_type != nullptr,
         "expected the declared result to survive a capture list");
  expect((*prefixed->captures)[0].mode == cinder::ast::capture_mode::by_move,
         "expected a bare entry under `move [...]` to promote to by_move");

  expect(lambda_at(4)->params.size() == 2,
         "expected `[n] (x, y) =>` to parse as two params, not a tuple");
}

auto test_parser_move_prefix_only_promotes_bare_capture_entries() -> void {
  // `move` forces every *bare* `name` entry to move; `&name`/`&mut name`
  // entries already state their own mode and must be left untouched.
  auto parsed = parse_source(
      read_program("parser_move_prefix_only_promotes_bare_capture_entries.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *run_func = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected run function declaration");
  auto *let_stmt = expect_node<cinder::ast::let_stmt>(
      run_func->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected a let statement");
  auto *lambda = expect_node<cinder::ast::lambda_expr>(
      let_stmt->initializer.get(), cinder::ast::node_kind::lambda_expr,
      "expected the initializer to parse as a lambda");

  expect(lambda->is_move, "expected `move` to be recorded on the lambda");
  expect(lambda->captures.has_value() && lambda->captures->size() == 3,
         "expected all three capture entries to be recognized");
  expect((*lambda->captures)[0].mode == cinder::ast::capture_mode::by_ref,
         "expected `&p` to stay by-reference under `move`");
  expect((*lambda->captures)[1].mode == cinder::ast::capture_mode::by_move,
         "expected bare `q` to promote to by_move under `move`");
  expect((*lambda->captures)[2].mode == cinder::ast::capture_mode::by_mut_ref,
         "expected `&mut r` to stay by-mutable-reference under `move`");
}

auto test_parser_keeps_array_literals_out_of_the_capture_path() -> void {
  // The `[`-dispatch change is the whole risk of capture lists: every one of
  // these has to stay an array, an index, or a `for` iterable.
  auto parsed = parse_source(
      read_program("parser_keeps_array_literals_out_of_the_capture_path.cn"));

  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *run_func = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected run function declaration");

  for (size_t index = 0; index < 3; ++index) {
    auto *let_stmt = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[index].get(), cinder::ast::node_kind::let_stmt,
        "expected a let statement");
    expect(let_stmt->initializer->kind == cinder::ast::node_kind::array_expr,
           "expected a bracketed literal to stay an array expression");
  }

  for (size_t index = 3; index < 5; ++index) {
    auto *let_stmt = expect_node<cinder::ast::let_stmt>(
        run_func->body_stmts[index].get(), cinder::ast::node_kind::let_stmt,
        "expected a let statement");
    expect(let_stmt->initializer->kind == cinder::ast::node_kind::index_expr,
           "expected a bracketed index to stay an index expression");
  }
}

struct named_test {
  const char *name;
  void (*fn)();
};

/// A branch no expression can start with must not be read forever.
void test_block_with_syntax_errors_ends() {
  for (const auto *source :
       {"async def f() -> int32:\n    let c = await race:\n        g()\n"
        "        let (a, b) = h()\n    return 1\n",
        "async def f() -> int32:\n    let c = await par:\n        g()\n"
        "        type t = {\n        g()\n    return 1\n"}) {
    const auto parsed = parse_source("module m\n\n" + std::string(source));
    expect(parsed.error_count > 0, "expected the bad branch to be reported");
  }
}

} // namespace

/// `use a as b` renames a root module: the alias rides on the declaration
/// (there is no base path to hang a selector off), and it parses cleanly —
/// it used to be the diagnostic "expected `module_path.name as alias`".
auto test_parser_accepts_root_module_alias() -> void {
  const auto parsed =
      parse_source(read_program("parser_accepts_root_module_alias.cn"));
  expect(parsed.error_count == 0,
         "expected `use pkg as p` to parse cleanly:\n" + parsed.diagnostics);
  auto *use = expect_node<cinder::ast::use_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::use_decl,
      "expected a use declaration");
  expect(use->path == std::vector<std::string>{"pkg"},
         "expected the renamed root module to stay the whole path");
  expect(use->alias == std::optional<std::string>{"p"},
         "expected the alias on the declaration");
  expect(!use->selector.has_value(), "expected no selector for a root rename");
}

/// Parses `module m` with one function whose body is `body`, and returns
/// the initializer of its first `let` (or the value of its first `return`).
auto first_let_initializer(const parsed_source &parsed) -> cinder::ast::expr * {
  const auto *fn = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected a function declaration");
  const auto *let = expect_node<cinder::ast::let_stmt>(
      fn->body_stmts[0].get(), cinder::ast::node_kind::let_stmt,
      "expected a let statement");
  return let->initializer.get();
}

/// Brackets are one node after every kind of name, and an argument is a
/// `type_form_expr` only where no expression has its spelling.
void test_brackets_after_any_name() {
  using cinder::ast::node_kind;
  struct row {
    const char *written;
    std::vector<node_kind> args;
  };
  for (const auto &[written, args] : std::vector<row>{
           {"f[int32]", {node_kind::ident_expr}},
           {"a.f[int32]", {node_kind::ident_expr}},
           {"a.b.f[i + 0]", {node_kind::binary_expr}},
           {"a.f[(int32, str), 8]",
            {node_kind::tuple_expr, node_kind::literal_expr}},
           {"f[&int32]", {node_kind::unary_expr}},
           {"a.f[&array[int32, 2]]", {node_kind::type_form_expr}},
           {"f[fn(int32) -> int32]", {node_kind::type_form_expr}},
           {"f[*mut int32, 1]",
            {node_kind::type_form_expr, node_kind::literal_expr}},
           {"f[g[array[int32, 2]]]", {node_kind::index_expr}},
       }) {
    const auto parsed = parse_source(std::format(
        "module m\n\ndef r() -> unit:\n    let x = {}(1)\n", written));
    expect(parsed.error_count == 0, parsed.diagnostics);
    const auto *call = expect_expr<cinder::ast::call_expr>(
        first_let_initializer(parsed), node_kind::call_expr, "expected a call");
    const auto *brackets = expect_expr<cinder::ast::index_expr>(
        call->callee.get(), node_kind::index_expr,
        "expected brackets before the call");
    expect(std::ranges::equal(brackets->args, args, {},
                              [](const auto &arg) { return arg.value->kind; }),
           std::format("unexpected arguments in `{}`", written));
  }
}

void test_missing_types_and_empty_brackets_are_reported() {
  for (const auto &[line, message] :
       std::vector<std::pair<const char *, const char *>>{
           {"f[*mut](1)", "expected a type after `*mut` but found `]`"},
           {"let x: & = 1", "expected a type after `&` but found `=`"},
           {"f[array[int32]](1)", "expected `,` but found `]`"},
           {"f[](1)", "these brackets are empty"},
           {"a.f[](1)", "these brackets are empty"},
       }) {
    const auto parsed = parse_source(
        std::format("module m\n\ndef r() -> unit:\n    {}\n", line));
    expect(parsed.diagnostics.contains(message),
           std::format("expected \"{}\" for `{}`:\n{}", message, line,
                       parsed.diagnostics));
  }
}

/// `a or else b` binds more loosely than `or` and more tightly than `|`, and
/// groups to the right. The jump forms are accepted as the fallback only.
auto test_or_else_precedence_and_grouping() -> void {
  // `or` binds tighter: the operand is the whole `a or b`.
  auto parsed = parse_source("module m\n"
                             "def f() -> int32:\n"
                             "    let x = a or b or else 0\n"
                             "    return x\n");
  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *or_else = expect_expr<cinder::ast::or_else_expr>(
      first_let_initializer(parsed), cinder::ast::node_kind::or_else_expr,
      "expected an `or else` expression");
  auto *operand = expect_expr<cinder::ast::binary_expr>(
      or_else->operand.get(), cinder::ast::node_kind::binary_expr,
      "expected `a or b` as the operand");
  expect(operand->op == cinder::ast::binary_op::logical_or,
         "expected the operand to be the logical `or`");

  // It groups to the right: `a or else (b or else 0)`.
  parsed = parse_source("module m\n"
                        "def f() -> int32:\n"
                        "    let x = a or else b or else 0\n"
                        "    return x\n");
  expect(parsed.error_count == 0, parsed.diagnostics);
  or_else = expect_expr<cinder::ast::or_else_expr>(
      first_let_initializer(parsed), cinder::ast::node_kind::or_else_expr,
      "expected an `or else` expression");
  expect(or_else->operand->kind == cinder::ast::node_kind::ident_expr,
         "expected the outer operand to be just `a`");
  expect(or_else->fallback->kind == cinder::ast::node_kind::or_else_expr,
         "expected the fallback to be the inner `or else`");

  // It binds tighter than the pipe: `(a or else b) |> g`.
  parsed = parse_source("module m\n"
                        "def f() -> int32:\n"
                        "    let x = a or else b |> g\n"
                        "    return x\n");
  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *pipe = expect_expr<cinder::ast::call_expr>(
      first_let_initializer(parsed), cinder::ast::node_kind::call_expr,
      "expected the call a pipe is at the top");
  expect(pipe->args.size() == 1 && pipe->args.front().value->kind ==
                                       cinder::ast::node_kind::or_else_expr,
         "expected the `or else` to be what is passed on");

  // `a or else b if c else d` is `(a or else b) if c else d`.
  parsed = parse_source("module m\n"
                        "def f() -> int32:\n"
                        "    let x = a or else b if c else d\n"
                        "    return x\n");
  expect(parsed.error_count == 0, parsed.diagnostics);
  auto *conditional = expect_expr<cinder::ast::if_expr>(
      first_let_initializer(parsed), cinder::ast::node_kind::if_expr,
      "expected a trailing conditional at the top");
  expect(conditional->branches.size() == 1, "expected one `if` branch");
  const auto *then_stmt = expect_node<cinder::ast::expr_stmt>(
      conditional->branches[0].body[0].get(), cinder::ast::node_kind::expr_stmt,
      "expected the `then` value");
  expect(then_stmt->expr->kind == cinder::ast::node_kind::or_else_expr,
         "expected the `then` value to be the `or else`");

  // A plain `or` is untouched.
  parsed = parse_source("module m\n"
                        "def f() -> bool:\n"
                        "    let x = a or b\n"
                        "    return x\n");
  expect(parsed.error_count == 0, parsed.diagnostics);
  expect(first_let_initializer(parsed)->kind ==
             cinder::ast::node_kind::binary_expr,
         "expected a plain `or` to stay a binary expression");
}

/// `|` is an operator on two values and groups with `+` and `&`; `|>` is the
/// pipe, which binds the most loosely.
auto test_bitwise_or_and_pipe() -> void {
  using cinder::ast::binary_op;
  const auto top_of = [](std::string_view text) -> binary_op {
    static auto parsed = parsed_source{};
    parsed = parse_source(
        std::format("module m\ndef f() -> unit:\n    let x = {}\n", text));
    expect(parsed.error_count == 0, parsed.diagnostics);
    return expect_expr<cinder::ast::binary_expr>(
               first_let_initializer(parsed),
               cinder::ast::node_kind::binary_expr, "expected an operator")
        ->op;
  };
  expect(top_of("a | b") == binary_op::bit_or, "expected a bitwise or");
  expect(top_of("a | b == c") == binary_op::eq_eq,
         "expected `|` to bind more tightly than `==`");
  expect(top_of("a & b | c") == binary_op::bit_or, "expected `(a & b) | c`");
  expect(top_of("a | b & c") == binary_op::bit_and, "expected `(a | b) & c`");

  // `x |> f` is the call `f(x)`: the callee's kind, and how many arguments.
  struct piped {
    std::string_view text;
    cinder::ast::node_kind callee;
    size_t arguments;
    cinder::ast::node_kind first;
  };
  using cinder::ast::node_kind;
  for (const auto &[text, callee, arguments, first] : {
           piped{"a |> f", node_kind::ident_expr, 1, node_kind::ident_expr},
           piped{"a |> f(b)", node_kind::ident_expr, 2, node_kind::ident_expr},
           piped{"a or b |> f", node_kind::ident_expr, 1,
                 node_kind::binary_expr},
           piped{"a | b |> f", node_kind::ident_expr, 1,
                 node_kind::binary_expr},
           piped{"a |> f(b) |> g", node_kind::ident_expr, 1,
                 node_kind::call_expr},
           piped{"a |> b.f", node_kind::field_expr, 1, node_kind::ident_expr},
           piped{"a |> b.c.f", node_kind::field_expr, 1, node_kind::ident_expr},
           piped{"a |> (f(b))", node_kind::group_expr, 1,
                 node_kind::ident_expr},
       }) {
    const auto parsed = parse_source(
        std::format("module m\ndef f() -> unit:\n    let x = {}\n", text));
    expect(parsed.error_count == 0, parsed.diagnostics);
    const auto *call = expect_expr<cinder::ast::call_expr>(
        first_let_initializer(parsed), node_kind::call_expr,
        "expected a pipe to be a call");
    expect(call->callee->kind == callee && call->args.size() == arguments &&
               call->args.front().value->kind == first,
           std::format("expected `{}` to pass its left side first", text));
  }
  const auto wrong = parse_source("module m\n"
                                  "def f() -> unit:\n"
                                  "    let x = a |> b + 1\n");
  expect(wrong.error_count == 1 &&
             wrong.diagnostics.contains(
                 "the right side of `|>` has to be a function or a call") &&
             wrong.diagnostics.contains("`(x |> f) + 1`"),
         wrong.diagnostics);
}

/// `a..` ends where nothing that could be an end follows it, and `a..=` needs
/// an end. A number in parentheses may index what comes before it.
auto test_open_ranges() -> void {
  for (const auto *text :
       {"3..", "(3..)", "xs[3..]", "f(3.., 4)", "3.. if a else 4..",
        "(3..).into_iter()", "xs[(n - 1)..]", "xs[(xs.len() - 1)]"}) {
    const auto parsed = parse_source(
        std::format("module m\ndef f() -> unit:\n    let x = {}\n", text));
    expect(parsed.error_count == 0,
           std::format("{}: {}", text, parsed.diagnostics));
  }
  const auto closed = parse_source("module m\n"
                                   "def f() -> unit:\n"
                                   "    let x = 1..=\n");
  expect(closed.error_count == 1 &&
             closed.diagnostics.contains("`..=` needs an end"),
         closed.diagnostics);
}

/// `in` is a call that lends its operands in the order they are written, and
/// a range on its right is passed as its two ends.
auto test_membership_forms() -> void {
  using cinder::ast::call_form;
  struct row {
    std::string_view text;
    bool negated;
    call_form form;
    std::size_t args;
  };
  for (const auto &[text, negated, form, args] : std::vector<row>{
           {"a in b", false, call_form::membership, 2},
           {"a not in b", true, call_form::membership, 2},
           {"a in b | c", false, call_form::membership, 2},
           {"a in 1..5", false, call_form::in_range, 3},
           {"a in 1..=5", false, call_form::in_closed_range, 3},
           {"a not in (1..5)", true, call_form::in_range, 3},
           {"a in b + 1..c + 1", false, call_form::in_range, 3},
       }) {
    const auto parsed = parse_source(
        std::format("module m\ndef f() -> unit:\n    let x = {}\n", text));
    expect(parsed.error_count == 0, parsed.diagnostics);
    cinder::ast::expr *made = first_let_initializer(parsed);
    if (negated) {
      auto *inverted = expect_expr<cinder::ast::unary_expr>(
          made, cinder::ast::node_kind::unary_expr, "expected a `not`");
      expect(inverted->op == cinder::ast::unary_op::logical_not,
             "expected `not in` to negate");
      made = inverted->operand.get();
    }
    auto *call = expect_expr<cinder::ast::call_expr>(
        made, cinder::ast::node_kind::call_expr, "expected a call");
    expect(call->form == form, text);
    expect(call->args.size() == args, text);
    auto *item = expect_expr<cinder::ast::unary_expr>(
        call->args[0].value.get(), cinder::ast::node_kind::unary_expr,
        "expected a borrow of the item");
    expect(item->op == cinder::ast::unary_op::addr_of &&
               item->operand->kind == cinder::ast::node_kind::ident_expr,
           "expected `a` to be lent first");
  }
}

/// `return`, `break` and `continue` are accepted as the fallback, wrapped in
/// a one-statement block; they stay statements everywhere else.
auto test_or_else_jump_fallbacks() -> void {
  const auto parsed = parse_source("module m\n"
                                   "def f() -> option[int32]:\n"
                                   "    let a = x or else return @none\n"
                                   "    let b = y or else return\n"
                                   "    while true:\n"
                                   "        let c = z or else break\n"
                                   "        let d = w or else continue\n"
                                   "    return @some(a)\n");
  expect(parsed.error_count == 0, parsed.diagnostics);
  const auto *fn = expect_node<cinder::ast::func_decl>(
      parsed.file->items[0].get(), cinder::ast::node_kind::func_decl,
      "expected a function declaration");

  const auto fallback_jump =
      [](const cinder::ast::node *stmt) -> const cinder::ast::node * {
    const auto *let = expect_node<const cinder::ast::let_stmt>(
        const_cast<cinder::ast::node *>(stmt), cinder::ast::node_kind::let_stmt,
        "expected a let statement");
    const auto *or_else = expect_expr<cinder::ast::or_else_expr>(
        let->initializer.get(), cinder::ast::node_kind::or_else_expr,
        "expected an `or else` expression");
    const auto *block = expect_expr<cinder::ast::block_expr>(
        or_else->fallback.get(), cinder::ast::node_kind::block_expr,
        "expected a jump fallback to be a block");
    expect(block->stmts.size() == 1, "expected one statement in the block");
    return block->stmts[0].get();
  };

  const auto *ret = fallback_jump(fn->body_stmts[0].get());
  expect(ret->kind == cinder::ast::node_kind::return_stmt, "expected `return`");
  expect(static_cast<const cinder::ast::return_stmt *>(ret)->value != nullptr,
         "expected the returned value to be parsed");
  const auto *bare = fallback_jump(fn->body_stmts[1].get());
  expect(bare->kind == cinder::ast::node_kind::return_stmt,
         "expected a bare `return`");
  expect(static_cast<const cinder::ast::return_stmt *>(bare)->value == nullptr,
         "expected a bare `return` to carry no value");

  const auto *loop = expect_node<cinder::ast::while_stmt>(
      fn->body_stmts[2].get(), cinder::ast::node_kind::while_stmt,
      "expected a while loop");
  expect(fallback_jump(loop->body[0].get())->kind ==
             cinder::ast::node_kind::break_stmt,
         "expected `break`");
  expect(fallback_jump(loop->body[1].get())->kind ==
             cinder::ast::node_kind::continue_stmt,
         "expected `continue`");

  // Inside parentheses `return` ends at the closing parenthesis.
  const auto grouped = parse_source("module m\n"
                                    "def f() -> int32:\n"
                                    "    let a = (x or else return) + 1\n"
                                    "    return a\n");
  expect(grouped.error_count == 0, grouped.diagnostics);

  // `or else` needs a fallback.
  const auto missing = parse_source("module m\n"
                                    "def f() -> int32:\n"
                                    "    let a = x or else\n"
                                    "    return 0\n");
  expect(missing.error_count > 0, "expected `or else` without a fallback to be "
                                  "an error");
}

/// The braces inside a string hold one whole expression. What is not one is
/// reported once, where it stands (todo 98).
auto test_parser_reports_bad_interpolation() -> void {
  const auto expect_one = [](std::string_view literal, std::string_view message,
                             std::string_view place) -> void {
    const auto parsed =
        parse_source("module bad_interpolation\n\ndef main() -> int32:\n"
                     "    let s = " +
                     std::string(literal) + "\n    return 0\n");
    expect(parsed.error_count == 1 &&
               parsed.diagnostics.find(message) != std::string::npos &&
               parsed.diagnostics.find(place) != std::string::npos,
           std::format("expected one error `{}` at {}, got:\n{}", message,
                       place, parsed.diagnostics));
  };
  expect_one(R"("a{..}b")", "expected an expression inside `{...}`", ":4:16");
  expect_one(R"("a{ }b")", "expected an expression inside `{...}`", ":4:15");
  expect_one(R"("a{x y}b")", "expected `}` after the expression inside",
             ":4:18");
}

auto main(int argc, char *argv[]) -> int {
  const std::array<named_test, 65> tests = {{
      {.name = "block_with_syntax_errors_ends",
       .fn = test_block_with_syntax_errors_ends},
      {.name = "brackets_after_any_name", .fn = test_brackets_after_any_name},
      {.name = "missing_types_and_empty_brackets_are_reported",
       .fn = test_missing_types_and_empty_brackets_are_reported},
      {.name = "bad_interpolation",
       .fn = test_parser_reports_bad_interpolation},
      {.name = "or_else_precedence_and_grouping",
       .fn = test_or_else_precedence_and_grouping},
      {.name = "or_else_jump_fallbacks", .fn = test_or_else_jump_fallbacks},
      {.name = "bitwise_or_and_pipe", .fn = test_bitwise_or_and_pipe},
      {.name = "open_ranges", .fn = test_open_ranges},
      {.name = "membership_forms", .fn = test_membership_forms},
      {.name = "keyword_method_name",
       .fn = test_keyword_method_name_is_one_error},
      {.name = "keyword_module_name",
       .fn = test_keyword_module_name_is_a_diagnosed_error},
      {.name = "static_for_inline_as_value",
       .fn = test_static_for_inline_as_value},
      {.name = "lexer_indent_dedent", .fn = test_lexer_emits_indent_and_dedent},
      {.name = "type_body_nodes", .fn = test_parser_builds_type_body_nodes},
      {.name = "multiline_sum_type",
       .fn = test_parser_accepts_multiline_sum_type},
      {.name = "missing_sum_variant_pipe",
       .fn = test_parser_reports_missing_sum_variant_pipe},
      {.name = "doc_comments", .fn = test_parser_captures_doc_comments},
      {.name = "associated_types_where_aliases",
       .fn = test_parser_preserves_associated_types_where_and_aliases},
      {.name = "function_signature_and_control_flow",
       .fn = test_parser_preserves_function_signature_and_control_flow},
      {.name = "trait_impl_and_block_expressions",
       .fn = test_parser_preserves_trait_impl_and_block_expressions},
      {.name = "scope_and_inline_where",
       .fn = test_parser_accepts_scope_and_inline_where},
      {.name = "missing_module_recovery",
       .fn = test_parser_reports_missing_module_and_recovers},
      {.name = "missing_where_colon_recovery",
       .fn = test_parser_recovers_missing_colon_in_where_clause},
      {.name = "spec_valid_regressions",
       .fn = test_parser_accepts_spec_valid_regressions},
      {.name = "if_stmt_after_multiline_match_let",
       .fn = test_parser_disambiguates_if_stmt_after_multiline_match_let},
      {.name = "match_guard_is_not_lambda",
       .fn = test_parser_match_guard_ending_in_name_is_not_lambda},
      {.name = "remaining_phase1_constructs",
       .fn = test_parser_accepts_remaining_phase1_constructs},
      {.name = "tilde_splice_vs_bitwise_not",
       .fn = test_parser_disambiguates_tilde_splice_from_bitwise_not},
      {.name = "if_let_expression",
       .fn = test_parser_accepts_if_let_expression},
      {.name = "multiline_if_expression",
       .fn = test_parser_accepts_multiline_if_expression},
      {.name = "multi_arity_higher_kinded_params",
       .fn = test_parser_accepts_multi_arity_higher_kinded_params},
      {.name = "phase1_audit_regressions",
       .fn = test_parser_accepts_phase1_audit_regressions},
      {.name = "module_visibility_vs_module_decl",
       .fn = test_parser_disambiguates_module_visibility_from_module_decl},
      {.name = "non_block_module_body",
       .fn = test_parser_rejects_non_block_module_body},
      {.name = "index_vs_generic_instantiation",
       .fn = test_parser_disambiguates_index_from_generic_instantiation},
      {.name = "generic_struct_literal_type_args",
       .fn = test_parser_accepts_generic_struct_literal_type_args},
      {.name = "extend_block", .fn = test_parser_accepts_extend_block},
      {.name = "parameterized_extend_block",
       .fn = test_parser_accepts_parameterized_extend_block},
      {.name = "intrinsic_def", .fn = test_parser_accepts_intrinsic_def},
      {.name = "intrinsic_def_rejects_body",
       .fn = test_parser_rejects_intrinsic_def_with_body},
      {.name = "generator_def_and_yield",
       .fn = test_parser_accepts_generator_def_and_yield},
      {.name = "mut_binding_pattern",
       .fn = test_parser_accepts_mut_binding_pattern},
      {.name = "test_parser_reads_negative_patterns",
       .fn = test_parser_reads_negative_patterns},
      {.name = "string_interpolation",
       .fn = test_parser_splits_string_interpolation},
      {.name = "quote_fragment_kind",
       .fn = test_parser_classifies_quote_fragment_kind},
      {.name = "multiline_indented_paren_quote",
       .fn = test_parser_parses_multiline_indented_paren_quote},
      {.name = "script_module_synthesizes_main",
       .fn = test_script_module_synthesizes_main},
      {.name = "script_module_rejects_statements_with_explicit_main",
       .fn = test_script_module_rejects_statements_with_explicit_main},
      {.name = "script_module_without_statements_keeps_explicit_main",
       .fn = test_script_module_without_statements_keeps_explicit_main},
      {.name = "non_main_module_rejects_top_level_statements",
       .fn = test_non_main_module_rejects_top_level_statements},
      {.name = "signature_decl", .fn = test_parser_accepts_signature_decl},
      {.name = "signature_abstract_type_bound",
       .fn = test_parser_rejects_signature_abstract_type_bound},
      {.name = "parameterized_module",
       .fn = test_parser_accepts_parameterized_module},
      {.name = "plain_submodule_not_functor",
       .fn = test_parser_plain_submodule_is_not_functor},
      {.name = "functor_instantiation_use",
       .fn = test_parser_accepts_functor_instantiation_use},
      {.name = "nested_functor_instantiation",
       .fn = test_parser_accepts_nested_functor_instantiation},
      {.name = "lambda_result_and_paren_params",
       .fn = test_parser_accepts_lambda_result_and_paren_params},
      {.name = "lambda_capture_lists",
       .fn = test_parser_accepts_lambda_capture_lists},
      {.name = "move_prefix_only_promotes_bare_capture_entries",
       .fn = test_parser_move_prefix_only_promotes_bare_capture_entries},
      {.name = "array_literals_stay_arrays",
       .fn = test_parser_keeps_array_literals_out_of_the_capture_path},
      {.name = "static_def_in_member_blocks",
       .fn = test_parser_accepts_static_def_in_member_blocks},
      {.name = "static_bindings_stay_bindings",
       .fn = test_parser_still_reads_static_bindings_as_bindings},
      {.name = "static_if_branches_accept_statements",
       .fn = test_parser_accepts_statements_in_static_if_branches},
      {.name = "contract_clauses_may_be_indented",
       .fn = test_contract_clauses_may_be_indented},
      {.name = "root_module_alias",
       .fn = test_parser_accepts_root_module_alias},
  }};

  const std::span<char *> args(argv, static_cast<size_t>(argc));

  if (argc > 1) {
    for (const auto &test : tests) {
      if (std::strcmp(args[1], test.name) == 0) {
        test.fn();
        return 0;
      }
    }
    fail("unknown test name");
  }

  for (const auto &test : tests) {
    test.fn();
  }
  return 0;
}
