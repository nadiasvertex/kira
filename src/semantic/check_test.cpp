#include <algorithm>
#include <cstdlib>
#include <exception>
#include <functional>
#include <fstream>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analysis.h"
#include "src/comptime_vm/backend.h"
#include "src/core/unbuilt.h"
#include "src/parser/parser.h"
#include "src/semantic/check.h"
#include "src/semantic/checker_results.h"
#include "src/semantic/emit.h"
#include "src/testing/shard.h"
#include "src/testing/stdlib_fixtures.h"
#include "src/testing/test_assert.h"
#include "src/testing/test_data.h"
#include "src/testing/unwritable_code.h"

namespace {

// Cinder programs used by this file are stored in
// src/testdata/semantic_check_test/.
auto read_program(std::string_view name) -> std::string {
  static const auto dir =
      cinder::testing::find_test_data_dir("semantic_check_test");
  return cinder::testing::load_test_data_file(dir.string(), name);
}

} // namespace

namespace {

using cinder::testing::expect;
using cinder::testing::fail;

struct source_fixture {
  std::string path;
  std::string text;
};

struct analyzed_session {
  std::string diagnostics;
  uint32_t error_count = 0;
};

/// Asserts a fixture produced no errors, dumping the rendered diagnostics
/// when it did. Without the dump a regression here reads only as
/// "expected ... to check cleanly", which says nothing about what actually
/// went wrong — the compiler's own standard for diagnostics applies to its
/// test output too.
auto expect_clean(const analyzed_session &analyzed, std::string_view message)
    -> void {
  if (analyzed.error_count != 0) {
    std::cerr << "check_test: expected a clean check, got:\n"
              << analyzed.diagnostics << '\n';
    fail(message);
  }
}

auto expect_diagnostic(
    const analyzed_session &analyzed,
    std::string_view needle, // NOLINT(bugprone-easily-swappable-parameters)
    std::string_view message) -> void {
  if (analyzed.diagnostics.find(needle) == std::string::npos) {
    std::cerr << "check_test: missing diagnostic `" << needle << "`\n"
              << "rendered diagnostics were:\n"
              << analyzed.diagnostics << '\n';
    fail(message);
  }
}

/// Fixtures for the real auto-injected prelude — the same stdlib sources
/// `inject_stdlib_prelude` (`src/driver/driver.cpp`) prepends to every real
/// `cinder` session, so bound positions like `T: eq` and `impl show for point`,
/// `prelude.cn`'s `use std.console`, and prelude types like `list` and
/// `option` resolve here exactly as they do for a real compile. The list
/// itself lives in `src/testing/stdlib_fixtures.h`, shared with the other
/// harnesses that drive `check_program` directly.
auto prelude_fixtures() -> std::vector<source_fixture> {
  auto fixtures = std::vector<source_fixture>{};
  for (auto &source : cinder::testing::load_stdlib_sources()) {
    fixtures.push_back(source_fixture{.path = std::move(source.path),
                                      .text = std::move(source.text)});
  }
  return fixtures;
}

/// With `as_the_driver`, the program is checked as `cinder` does it, up to the
/// core, where a type that nothing settled is reported.
auto analyze_sources(
    const std::vector<source_fixture> &extra_fixtures,
    const std::function<void(const cinder::semantic::checker_output &)>
        &inspect_output = {},
    bool as_the_driver = false) -> analyzed_session {
  auto fixtures = prelude_fixtures();
  // The driver puts the program before the library.
  fixtures.insert(as_the_driver ? fixtures.begin() : fixtures.end(),
                  extra_fixtures.begin(), extra_fixtures.end());

  auto sources = cinder::source_manager{};
  auto diag = cinder::diagnostic_bag{};
  auto file_has_errors = std::vector<bool>{};
  auto ast_files = std::vector<cinder::ast::ptr<cinder::ast::file>>{};
  auto parsed_modules = std::vector<cinder::semantic::parsed_module>{};
  ast_files.reserve(fixtures.size());
  parsed_modules.reserve(fixtures.size());

  for (const auto &fixture : fixtures) {
    auto file_id = sources.add_file(fixture.path, fixture.text);
    expect(file_id.has_value(), "expected fixture source to register");

    if (file_has_errors.size() <= static_cast<size_t>(*file_id)) {
      file_has_errors.resize(static_cast<size_t>(*file_id) + 1, false);
    }

    const auto *file = sources.get(*file_id);
    expect(file != nullptr, "expected registered fixture source");

    const auto errors_before = diag.error_count();
    auto lexer = cinder::lexer(file->source(), file->id(), diag);
    auto tokens = lexer.tokenize();
    auto parser = cinder::parser(std::move(tokens), file->id(), diag);
    auto ast_file = parser.parse_file();

    if (diag.error_count() > errors_before) {
      file_has_errors[*file_id] = true;
    }

    parsed_modules.push_back(cinder::semantic::parsed_module{
        .file_id = *file_id,
        .ast_file = ast_file.get(),
    });
    ast_files.push_back(std::move(ast_file));
  }

  if (diag.error_count() != 0) {
    std::cerr << cinder::diagnostic_renderer(sources, false).render_all(diag);
    fail("expected check test fixtures to parse");
  }
  auto comptime = cinder::comptime_vm::vm_backend{};
  const auto options =
      cinder::semantic::semantic_options{.comptime = &comptime,
                                         .report_unsettled_types = as_the_driver};
  if (as_the_driver) {
    (void)cinder::core::validate_program(parsed_modules, diag, file_has_errors,
                                         options);
  } else {
    const auto checked = cinder::semantic::validate_semantics(
        parsed_modules, diag, file_has_errors, options);
    if (inspect_output) {
      inspect_output(checked);
    }
  }

  auto rendered = cinder::diagnostic_renderer(sources, false).render_all(diag);
  const auto unwritable = cinder::testing::unwritable_code(rendered);
  expect(unwritable.empty(), unwritable);
  return analyzed_session{
      .diagnostics = std::move(rendered),
      .error_count = diag.error_count(),
  };
}

auto analyze_test_data_file(std::string_view filename) -> analyzed_session {
  const auto test_data_dir =
      cinder::testing::find_test_data_dir("semantic_check_test");
  const auto text =
      cinder::testing::load_test_data_file(test_data_dir.string(), filename);
  return analyze_sources({{.path = std::string(filename), .text = text}});
}

auto analyze_test_data_directory(std::string_view dirname) -> analyzed_session {
  const auto test_data_dir =
      cinder::testing::find_test_data_dir("semantic_check_test");
  const auto subdir = test_data_dir / dirname;
  auto fixtures = std::vector<source_fixture>{};

  for (const auto &entry : cinder::testing::fs::directory_iterator(subdir)) {
    if (entry.is_regular_file() && entry.path().extension().string() == ".cn") {
      const auto filename = entry.path().filename().string();
      const auto path = cinder::testing::fs::path(dirname) / filename;
      const auto text = cinder::testing::load_test_data_file(
          test_data_dir.string(), path.string());
      fixtures.push_back(source_fixture{
          .path = path.string(),
          .text = text,
      });
    }
  }

  return analyze_sources(fixtures);
}

/// The declarations of a program at module level, each with the lines it
/// spans. The `module` line and comments are left out.
auto declarations_of(const std::string &text) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  auto lines = std::istringstream{text};
  for (auto line = std::string{}; std::getline(lines, line);) {
    if (line.empty() || line.front() == '#' || line.starts_with("module ")) {
      continue;
    }
    if (line.front() != ' ' || out.empty()) {
      out.emplace_back();
    }
    out.back() += line + '\n';
  }
  return out;
}

/// Checks `filename` of the codegen corpus with its declarations in many
/// orders: each one first, forwards and backwards. What a program means does
/// not depend on where its functions stand.
auto expect_clean_in_any_order(std::string_view filename) -> void {
  const auto dir = cinder::testing::find_test_data_dir("codegen_stress");
  auto declarations = declarations_of(
      cinder::testing::load_test_data_file(dir.string(), filename));
  expect(declarations.size() > 2, "expected a program with declarations");
  for (const auto backwards : {false, true}) {
    if (backwards) {
      std::ranges::reverse(declarations);
    }
    for (std::size_t turn = 0; turn < declarations.size(); ++turn) {
      std::ranges::rotate(declarations, declarations.begin() + 1);
      auto text = std::string{"module any_order\n"};
      for (const auto &declaration : declarations) {
        text += declaration;
      }
      expect_clean(
          analyze_sources({{.path = std::string(filename), .text = text}}, {},
                          /*as_the_driver=*/true),
          std::format("expected {} to check in any order; it does not as\n{}",
                      filename, text));
    }
  }
}

// ==========================================================================
//  Programs that must check cleanly
// ==========================================================================

auto test_work_of_other_functions_in_any_order() -> void {
  expect_clean_in_any_order(
      "615_work_deferred_by_one_function_is_kept_by_the_next.cn");
}

auto test_call_results_in_any_order() -> void {
  expect_clean_in_any_order(
      "616_a_call_says_its_result_before_numbers_default.cn");
}

auto test_hidden_types_in_any_order() -> void {
  expect_clean_in_any_order(
      "617_hidden_types_wait_for_functions_checked_per_instance.cn");
}

auto test_compile_time_calls_in_any_order() -> void {
  expect_clean_in_any_order(
      "620_functions_checked_per_instance_at_compile_time.cn");
}

auto test_written_and_unwritten_types_in_any_order() -> void {
  expect_clean_in_any_order(
      "618_written_type_parameters_beside_parameters_without_types.cn");
}

auto test_accepts_typed_core_program() -> void {
  const auto analyzed = analyze_test_data_file("accept_typed_core_program.cn");
  expect_clean(analyzed, "expected typed core program to check cleanly");
}

auto test_accepts_async_task_types() -> void {
  const auto analyzed = analyze_test_data_file("accept_async_task_types.cn");
  expect_clean(analyzed,
               "expected `async def` calls to type as tasks that `await` "
               "unwraps");
}

auto test_reports_async_call_used_as_value() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_async_call_used_as_value.cn");
  expect_diagnostic(analyzed, "task[int32, never, io]",
                    "expected an un-awaited `async def` call to be a task");
}

auto test_reports_crew_errors_without_collect() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_crew_errors_without_collect.cn");
  expect_diagnostic(analyzed, "`errors()` needs a `crew` that collects errors",
                    "expected `errors()` on a plain crew to be rejected");
}

auto test_reports_crew_collect_mixed_tasks() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_crew_collect_mixed_tasks.cn");
  expect_diagnostic(analyzed, "collects errors, but this task is a",
                    "expected differing task types in a collecting crew to be "
                    "rejected");
}

auto test_reports_spawn_raw_pointer() -> void {
  const auto analyzed = analyze_test_data_file("reject_spawn_raw_pointer.cn");
  expect_diagnostic(analyzed, "`handle` cannot be sent to another task",
                    "expected a raw-pointer argument to a spawned task to be "
                    "rejected");
  // The library's own types are taken to be `send`, and a program's module
  // whose name only starts with `std` is not the library.
  const auto alike = analyze_sources(
      {{.path = "stdlike.cn",
        .text = "module stdlike\n"
                "type handle = { raw: *mut int32 }\n"
                "async def use_handle(h: handle) -> int32:\n    return 1\n"
                "async def start(h: handle) -> int32:\n    crew c:\n"
                "        let _ = c.spawn(use_handle(h))\n    return 0\n"}});
  expect_diagnostic(alike, "`handle` cannot be sent to another task",
                    "expected a module named like `std` to have no exemption");
}

/// A generic body is checked once, so a type parameter's value crosses to
/// another task only under a `send` bound, and the bound is checked against
/// each caller's type (todo item 80). `held` is `share` but not `send`.
auto test_type_parameter_crosses_a_task_only_when_send() -> void {
  const auto prefix = std::string(
      "module app\n"
      "type held = { p: *mut int32 }\n"
      "impl share for held:\n"
      "async def take[H](hh: H) -> int32:\n"
      "    return 1\n");
  const auto unbounded = analyze_sources(
      {{.path = "main.cn",
        .text = prefix + "async def run[H](hh: H) -> int32:\n"
                         "    crew c:\n"
                         "        let _ = c.spawn(take(hh))\n"
                         "    return 0\n"}});
  expect_diagnostic(unbounded, "Add the bound `H: send`",
                    "expected a type parameter spawned without a `send` "
                    "bound to be rejected");
  const auto bounded = std::string(
      "async def run[H: send](hh: H) -> int32:\n"
      "    crew c:\n"
      "        let _ = c.spawn(take(hh))\n"
      "    return 0\n");
  expect_clean(
      analyze_sources(
          {{.path = "main.cn",
            .text = prefix + bounded +
                    "async def go(n: int32, s: str) -> int32:\n"
                    "    let a = await run(n)\n"
                    "    let b = await run(s)\n"
                    "    return a + b\n"}}),
      "expected a `send` bound to admit the spawn, and scalar and `str` "
      "callers to meet it without an `impl`");
  const auto refused = analyze_sources(
      {{.path = "main.cn",
        .text = prefix + bounded +
                "async def go(d: held) -> int32:\n"
                "    return await run(d)\n"}});
  expect_diagnostic(refused, "send",
                    "expected a caller passing a non-`send` type to be "
                    "rejected at the call");
  expect(refused.error_count == 1,
         "expected the non-`send` caller to be reported once, got:\n" +
             refused.diagnostics);
}

auto test_reports_task_captures_raw_pointer() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_task_captures_raw_pointer.cn");
  expect_diagnostic(analyzed, "`p` is captured by this task",
                    "expected a raw pointer captured by an `async:` block to "
                    "be rejected");
}

auto test_accepts_spawn_vouched_pointer() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_spawn_vouched_pointer.cn");
  expect_clean(analyzed,
               std::string("expected `impl send` to vouch for a pointer "
                           "type:\n") +
                   analyzed.diagnostics);
}

auto test_reports_await_outside_async() -> void {
  const auto analyzed = analyze_test_data_file("reject_await_outside_async.cn");
  expect_diagnostic(analyzed, "`await` outside an `async` function",
                    "expected `await` in a plain function to be rejected");
}

auto test_reports_await_wrong_context() -> void {
  const auto analyzed = analyze_test_data_file("reject_await_wrong_context.cn");
  expect_diagnostic(analyzed, "needs the `io` context",
                    "expected awaiting an `io` task on `pool` to be rejected");
}

auto test_types_on_block_as_task() -> void {
  const auto accepted = analyze_test_data_file("accept_named_on_task.cn");
  expect_clean(accepted,
               std::string("expected an `on(ctx): body` block to be a task "
                           "that `await` reads:\n") +
                   accepted.diagnostics);
  const auto as_value =
      analyze_test_data_file("reject_named_on_task_as_value.cn");
  expect_diagnostic(as_value, "task[int32, never, io]",
                    "expected an un-awaited `on` block to be a task");
  const auto elsewhere =
      analyze_test_data_file("reject_named_on_task_wrong_context.cn");
  expect_diagnostic(elsewhere, "needs the `io` context",
                    "expected a named `on` task awaited on `cpu` to be "
                    "rejected");
}

auto test_reports_arithmetic_on_task() -> void {
  const auto analyzed = analyze_test_data_file("reject_arithmetic_on_task.cn");
  expect_diagnostic(analyzed, "is not defined for `task",
                    "expected `+` on a task operand to be rejected");
}

/// `==` on a tuple, an array, an `option` or a `result` goes through
/// `std.traits`' structural `eq` impls; each refusal names the part that
/// keeps it from applying, at the operator or the call, and never inside
/// the standard library.
auto expect_structural_refusal(std::string_view file,
                               std::initializer_list<std::string_view> needles,
                               std::string_view message) -> void {
  const auto analyzed = analyze_test_data_file(file);
  for (const auto needle : needles) {
    expect_diagnostic(analyzed, needle, message);
  }
  expect(analyzed.diagnostics.find("traits.structural.cn") == std::string::npos,
         "expected the structural-equality refusal to point at user code");
}

auto test_reports_structural_equality_refusals() -> void {
  expect_structural_refusal(
      "reject_eq_tuple_with_fn.cn",
      {"operator `==` is not defined for `(int64, fn() -> int64)`",
       "`fn() -> int64` has no `eq`", "compares element by element"},
      "expected `==` on a tuple holding a function to be refused");
  expect_structural_refusal(
      "reject_eq_long_tuple.cn",
      {"this tuple has 13 elements", "defined for up to 12 elements"},
      "expected `==` on a 13-element tuple to be refused");
  expect_structural_refusal("reject_order_on_tuple.cn",
                            {"operator `<` is not defined for `(int32, int32)`",
                             "a tuple has no order"},
                            "expected `<` on a tuple to be refused");
  expect_structural_refusal(
      "reject_eq_option_of_plain_struct.cn",
      {"operator `==` is not defined for `option[thing]`",
       "Add `deriving eq` to `thing`"},
      "expected `==` on an option of a type without `eq` to be refused");
  expect_structural_refusal(
      "reject_generic_eq_tuple_with_fn.cn",
      {"`same` needs `T: eq`", "A tuple has `eq` when what it holds does"},
      "expected `T: eq` to refuse a tuple holding a function");
}

/// Expects `file` to give exactly `errors` errors, since a type that never ends
/// must not lead to others, and each of `parts` in what they say.
auto expect_endless(std::string_view file, std::size_t errors,
                    std::initializer_list<std::string_view> parts) -> void {
  const auto analyzed = analyze_test_data_file(file);
  expect(analyzed.error_count == errors,
         std::format("expected {} error(s) in {}, got {}:\n{}", errors, file,
                     analyzed.error_count, analyzed.diagnostics));
  for (const auto &part : parts) {
    expect(analyzed.diagnostics.contains(part),
           std::format("expected `{}` in the diagnostics of {}:\n{}", part,
                       file, analyzed.diagnostics));
  }
}

auto test_accepts_types_that_name_themselves() -> void {
  expect_clean(
      analyze_test_data_file("accept_types_that_name_themselves.cn"),
      "expected types that name themselves behind a list to be accepted");
}

auto test_reports_types_without_end() -> void {
  expect_endless("report_type_stores_itself.cn", 2,
                 {"`first` contains itself, so it has no finite size",
                  "this stores another `first`",
                  "this stores another `first`, inside `cell[first]`",
                  "`second` contains itself, so it has no finite size",
                  "this stores another `second`, inside `third`",
                  "in a `list[second]` or a `shared[second]`"});
  expect_endless("report_type_argument_grows.cn", 2,
                 {"`grows` needs endlessly many types",
                  "this needs `grows[grows[T]]`",
                  "`longer` needs endlessly many types",
                  "this needs `longer[n + 1]`"});
  expect_endless("report_alias_of_itself.cn", 1,
                 {"`pair` is another name for a type that contains `pair`"});
  expect_endless("report_type_contains_itself_at_arguments.cn", 1,
                 {"`node[numbers]` contains itself, so it has no finite size"});
  expect_endless("report_member_type_nests_too_deep.cn", 1,
                 {"`node` needs endlessly many types",
                  "the types this needs nest more than 64 deep"});
  expect_endless("report_type_chain_without_end.cn", 1,
                 {"`g` needs endlessly many types",
                  "the types this needs nest more than 64 deep"});
  expect_endless("report_type_chain_that_counts.cn", 1,
                 {"`g` needs endlessly many types",
                  "this leads to more than 256 types"});
}

auto test_reports_function_without_end() -> void {
  // The type doubles in each copy, and its name must not fill the report.
  expect_endless("report_function_type_doubles.cn", 1,
                 {"`twice` instantiates itself endlessly",
                  "more calls like these lead here from the first one"});
  expect(analyze_test_data_file("report_function_type_doubles.cn")
                 .diagnostics.size() < 10000,
         "expected long instance names to be cut short");
}

auto test_accepts_try_from_conversion() -> void {
  const auto analyzed = analyze_test_data_file("accept_try_from_conversion.cn");
  expect_clean(
      analyzed,
      "expected `?` with a matching `impl from[...]` to check cleanly");
}

auto test_accepts_structs_and_methods() -> void {
  const auto analyzed = analyze_test_data_file("accept_structs_and_methods.cn");
  expect_clean(analyzed, "expected struct/impl program to check cleanly");
}

auto test_accepts_packed_struct() -> void {
  const auto analyzed = analyze_test_data_file("accept_packed_struct.cn");
  expect_clean(analyzed,
               "expected a packed struct declaration to check cleanly");
}

auto test_accepts_capture_lists() -> void {
  const auto analyzed = analyze_test_data_file("accept_capture_lists.cn");
  expect_clean(analyzed,
               std::string("expected capture lists to check cleanly:\n") +
                   analyzed.diagnostics);
  // Every capture in the fixture is read by its body; a stray "captured but
  // never used" warning here would mean use-tracking has stopped following
  // some reference shape.
  expect(analyzed.diagnostics.find("captured but never used") ==
             std::string::npos,
         std::string("expected no unused-capture warnings:\n") +
             analyzed.diagnostics);
}

auto test_reports_capture_list_omits_name() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_capture_list_omits_name.cn");
  expect(analyzed.error_count != 0,
         "expected an out-of-list reference to be rejected");
  expect_diagnostic(analyzed, "`offset` is not in this lambda's capture list",
                    "expected the capture list to be named as the cause");
  expect_diagnostic(analyzed, "Add `offset` to the capture list",
                    "expected the diagnostic to say how to fix it");
}

auto test_reports_empty_capture_list_blocks_everything() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_capture_list_empty_blocks_all.cn");
  expect(analyzed.error_count != 0,
         "expected `[]` to put every outer name out of reach");
  expect_diagnostic(analyzed, "this lambda captures nothing",
                    "expected `[]` to be explained as capturing nothing");
}

auto test_reports_capture_list_unknown_name() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_capture_list_unknown_name.cn");
  expect(analyzed.error_count != 0,
         "expected capturing an undeclared name to be rejected");
  expect_diagnostic(analyzed, "cannot capture `nope`",
                    "expected the unknown capture to be named");
}

auto test_reports_capture_list_module_level_name() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_capture_list_module_level.cn");
  expect(analyzed.error_count != 0,
         "expected capturing a module-level item to be rejected");
  expect_diagnostic(analyzed, "`bump` does not need to be captured",
                    "expected module-level items to get their own message");
}

auto test_reports_duplicate_capture() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_capture_list_duplicate.cn");
  expect(analyzed.error_count != 0,
         "expected a duplicated capture entry to be rejected");
  expect_diagnostic(analyzed, "is captured twice in this list",
                    "expected the duplicate to be reported as such");
}

auto test_reports_mut_ref_capture_of_immutable() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_capture_mut_ref_of_let.cn");
  expect(analyzed.error_count != 0,
         "expected `&mut` of a `let` binding to be rejected");
  expect_diagnostic(analyzed, "cannot capture `factor` by mutable reference",
                    "expected the mutability requirement to be reported");
  expect_diagnostic(analyzed, "Declare it with `var`",
                    "expected the diagnostic to say how to fix it");
}

auto test_reports_ref_capture_through_by_value_capture() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_capture_ref_through_by_value.cn");
  expect(analyzed.error_count != 0,
         "expected a `&mut` reaching through a `move` capture to be "
         "rejected rather than silently writing into the copy");
  expect_diagnostic(analyzed, "through an enclosing `move` capture",
                    "expected the intervening move to be named as the cause");
}

auto test_accepts_collections_and_lambdas() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_collections_and_lambdas.cn");
  expect_clean(analyzed, "expected collection/lambda program to check cleanly");
}

auto test_accepts_option_result_flow() -> void {
  const auto analyzed = analyze_test_data_file("accept_option_result_flow.cn");
  expect_clean(analyzed, "expected option/result program to check cleanly");
}

auto test_accepts_cross_module_qualified_types() -> void {
  const auto analyzed =
      analyze_test_data_directory("accept_cross_module_qualified_types");
  expect_clean(
      analyzed,
      "expected qualified types from other session modules to resolve");
}

auto test_accepts_module_qualified_call() -> void {
  const auto analyzed =
      analyze_test_data_directory("accept_module_qualified_call");
  expect_clean(
      analyzed,
      "expected a call through a whole-module `use` import to resolve");
}

auto test_accepts_member_import_call() -> void {
  const auto analyzed =
      analyze_test_data_directory("accept_member_import_call");
  expect_clean(
      analyzed,
      "expected `use module.member` / `use module.{a, b as c}` imports "
      "to resolve unqualified");
}

auto test_accepts_wildcard_import() -> void {
  const auto analyzed = analyze_test_data_directory("accept_wildcard_import");
  expect_clean(
      analyzed,
      "expected a session-owned `use module.*` wildcard import to bring "
      "functions, types, traits, statics, and variants into scope");
}

/// Spec "Visible Modules": a path may start at another root module only
/// through an import. The same path is accepted once imported.
auto test_rejects_unimported_root_module_path() -> void {
  const auto analyzed =
      analyze_test_data_directory("reject_unimported_root_module_path");
  expect_diagnostic(analyzed, "Module `pkg` exists, but `app` can't see it",
                    "expected a path through an unimported root module to be "
                    "rejected with a pointer at the missing `use`");
  expect_clean(analyze_test_data_directory("accept_imported_root_module_path"),
               "expected the same path to resolve through an import");
}

/// Spec "Dotted Names", rule 2: a module-scope value may not share its name
/// with a module the module declares or imports — reported once, where the
/// clash was introduced — but may share it with one merely present.
auto test_value_module_name_conflicts() -> void {
  const auto child =
      analyze_test_data_directory("reject_value_named_like_child_module");
  expect_diagnostic(child,
                    "`c` names both a static binding and the module `main.c` "
                    "visible in `main`",
                    "expected a static named like a declared child module to "
                    "be rejected");
  expect(child.error_count == 1,
         "expected the child-module clash to be reported exactly once");

  const auto imported =
      analyze_test_data_directory("reject_value_named_like_imported_module");
  expect_diagnostic(imported,
                    "`other` names both a function and the module `other` "
                    "visible in `main`",
                    "expected a function named like an imported module to be "
                    "rejected");
  expect_diagnostic(imported, "imports module `other` as `other`",
                    "expected the clash to be reported at the `use`");

  expect_clean(
      analyze_test_data_directory("accept_value_named_like_unimported_module"),
      "expected a value named like a module nobody here declares or imports "
      "to be accepted");
}

/// Rule 2 is general: *any* non-module name in a module's scope — a type,
/// a trait, an imported member — clashes with a module visible under the
/// same name, as do two imports binding one name when either is a module.
/// Each is reported once.
auto test_module_name_conflicts_are_general() -> void {
  const auto pkg = source_fixture{
      .path = "pkg.cn",
      .text = read_program("module_name_conflicts_are_general_1.cn"),
  };
  const auto expect_one = [&](std::string_view main_text,
                              std::string_view needle,
                              std::string_view what) -> void {
    const auto analyzed =
        analyze_sources({pkg, source_fixture{.path = "main.cn",
                                             .text = std::string(main_text)}});
    expect_diagnostic(analyzed, needle,
                      std::format("expected {} to be rejected", what));
    expect(analyzed.error_count == 1,
           std::format("expected {} to be reported exactly once, got:\n{}",
                       what, analyzed.diagnostics));
  };

  expect_one(read_program("module_name_conflicts_are_general_2.cn"),
             "`pkg` names both a type and the module `pkg` visible in `main`",
             "a type named like an imported module");
  expect_one(read_program("module_name_conflicts_are_general_3.cn"),
             "`pkg` names both a trait and the module `pkg` visible in `main`",
             "a trait named like an imported module");
  expect_one(read_program("module_name_conflicts_are_general_4.cn"),
             "`inner` names both an import of `pkg.seven` and the module "
             "`main.inner`",
             "an imported member named like a declared child module");
  expect_one(read_program("module_name_conflicts_are_general_5.cn"),
             "`seven` names both an import of `pkg.seven` and the module "
             "`pkg`",
             "a member import and a module import binding one name");

  expect_one(read_program("module_name_conflicts_are_general_6.cn"),
             "`seven` names both an import of `pkg.seven` (through `pkg.*`) "
             "and the module `main.seven`",
             "a wildcard-imported name matching a declared child module");

  // Across the files of one module: the per-file duplicate-declaration
  // check can't see a `type` in one file and the `module` in another.
  const auto split = analyze_sources({
      source_fixture{
          .path = "split_a.cn",
          .text = read_program("module_name_conflicts_are_general_7.cn")},
      source_fixture{
          .path = "split_b.cn",
          .text = read_program("module_name_conflicts_are_general_8.cn")},
  });
  expect_diagnostic(split,
                    "`part` names both a type and the module `split.part`",
                    "expected a type named like a child module declared in "
                    "another file of the module to be rejected");
  expect(split.error_count == 1,
         "expected the cross-file type/child clash to be reported once");
}

/// `use a as b` renames a root module: `b.f()` and `b.t` reach it, and the
/// original name is no longer visible — with a diagnostic that says so.
auto test_root_module_alias() -> void {
  const auto pkg = source_fixture{
      .path = "pkg.cn",
      .text = read_program("root_module_alias_1.cn"),
  };
  expect_clean(
      analyze_sources({pkg,
                       source_fixture{
                           .path = "main.cn",
                           .text = read_program("root_module_alias_2.cn"),
                       }}),
      "expected `use pkg as p` to make `p.seven()` and `p.holder` "
      "resolve");
  const auto hidden = analyze_sources(
      {pkg, source_fixture{.path = "main.cn",
                           .text = read_program("root_module_alias_3.cn")}});
  expect_diagnostic(hidden, "imports `pkg` under the name `p`",
                    "expected the original name of a renamed import to be "
                    "reported with a pointer at the rename");
}

/// A dotted name rooted at a module-level `static` is field access, typed
/// through the static's type: `origin.x`, an imported `origin.x`, and the
/// module-qualified `geo.origin.x`. A `def` root is field access too, and
/// is reported as a function having no fields rather than as a module.
auto test_dotted_name_rooted_at_module_value() -> void {
  const auto geo = source_fixture{
      .path = "geo.cn",
      .text = read_program("dotted_name_rooted_at_module_value_1.cn"),
  };
  expect_clean(
      analyze_sources(
          {geo,
           source_fixture{
               .path = "main.cn",
               .text = read_program("dotted_name_rooted_at_module_value_2.cn"),
           }}),
      "expected field access on module-level statics to type-check");
  const auto wrong = analyze_sources(
      {geo, source_fixture{.path = "main.cn",
                           .text = read_program(
                               "dotted_name_rooted_at_module_value_3.cn")}});
  expect_diagnostic(wrong, "expected `bool`, found `int32`",
                    "expected `origin.x` to be typed as the field's type");
  const auto fn_root = analyze_sources({source_fixture{
      .path = "main.cn",
      .text = read_program("dotted_name_rooted_at_module_value_4.cn")}});
  expect(fn_root.error_count > 0 &&
             fn_root.diagnostics.find("module") == std::string::npos,
         "expected `helper.x` on a function to be a field error, not a module "
         "lookup:\n" +
             fn_root.diagnostics);
}

/// `use a.b as c` names the module `a.b` even when no file declares `a` —
/// the import itself validates. (That `c.seven()` then reaches the right
/// function is asserted by value in `cli_test`'s
/// `test_aliased_import_of_parentless_module_runs`; this check alone can't
/// see it, since an unresolved qualified call types as unknown.)
auto test_accepts_aliased_module_without_parent() -> void {
  expect_clean(
      analyze_test_data_directory("accept_aliased_module_without_parent"),
      "expected a parentless module to be importable under an alias");
}

/// Spec "Dotted Names", rule 1: a local shadows a visible module.
auto test_accepts_local_shadowing_visible_module() -> void {
  expect_clean(
      analyze_test_data_directory("accept_local_shadows_visible_module"),
      "expected `inner.value` on a local `inner` to be field access, not a "
      "path into the visible child module `main.inner`");
}

auto test_accepts_fully_qualified_call() -> void {
  const auto analyzed =
      analyze_test_data_directory("accept_fully_qualified_call");
  expect_clean(analyzed, "expected a fully module-qualified call to resolve");
}

auto test_accepts_type_qualified_associated_call() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_type_qualified_associated_call.cn");
  expect_clean(analyzed,
               "expected a type-qualified associated-function call to resolve");
}

auto test_accepts_indexing_local_bindings() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_indexing_local_bindings.cn");
  expect_clean(analyzed,
               "expected indexing a local list binding to check cleanly");
}

auto test_accepts_str_byte_index() -> void {
  const auto analyzed = analyze_test_data_file("accept_str_byte_index.cn");
  expect_clean(analyzed,
               "expected a scalar `str` index to check cleanly as a `byte`");
}

auto test_reports_str_index_non_integer() -> void {
  const auto analyzed =
      analyze_test_data_file("report_str_index_non_integer.cn");
  expect_diagnostic(analyzed, "index must be an integer type",
                    "expected a non-integer `str` index to be rejected");
}

auto test_accepts_for_over_user_iterator() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_for_over_user_iterator.cn");
  expect_clean(
      analyzed,
      "expected a `for` loop over a user type implementing "
      "`std.iter.iterator[T]` to check cleanly (the loop variable typed "
      "as the iterator's element type)");
}

auto test_accepts_type_generic_free_function() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_type_generic_free_function.cn");
  expect_clean(
      analyzed,
      "expected a type-generic free function to check cleanly, each call "
      "typed at the concrete type its arguments solve for");
}

auto test_reports_type_generic_unsolved() -> void {
  const auto analyzed =
      analyze_test_data_file("report_type_generic_unsolved.cn");
  expect_diagnostic(analyzed, "cannot tell what `T` is",
                    "expected a call that leaves a type parameter unsolved to "
                    "be rejected");
}

// Chapter 4, "Bounds of implicit generics": each use of an unannotated
// parameter implies a bound, the body is checked once against them, and a
// call is checked against them at the call.

/// How each implicit generic of `module_name` in the fixture `filename` was
/// classified: a template with its bounds, or checked per instance.
struct implicit_generic_classes {
  analyzed_session analyzed;
  std::unordered_map<std::string, std::vector<std::string>> bounded;
  std::vector<std::string> per_instance;
};

auto classify_implicit_generics(std::string_view filename,
                                std::string_view module_name)
    -> implicit_generic_classes {
  auto out = implicit_generic_classes{};
  out.analyzed = analyze_sources(
      {{.path = std::string(filename), .text = read_program(filename)}},
      [&](const cinder::semantic::checker_output &output) -> void {
        for (const auto &module : output.core.modules) {
          if (module->name != module_name) {
            continue;
          }
          for (const auto &function : module->functions) {
            if (function->generic_params.empty() ||
                function->instance_of != nullptr) {
              continue;
            }
            if (function->checked_per_instance) {
              out.per_instance.push_back(function->declared_name);
              continue;
            }
            auto &spelled = out.bounded[function->declared_name];
            for (const auto &bound : function->bounds) {
              spelled.push_back(bound.spelled);
            }
          }
        }
      });
  return out;
}

/// Requires `name` to be a template whose bounds are `expected` (sorted).
auto expect_implicit_bounds(const implicit_generic_classes &classes,
                            const std::string &name,
                            const std::vector<std::string> &expected) -> void {
  const auto found = classes.bounded.find(name);
  auto spelled = found != classes.bounded.end() ? found->second
                                                : std::vector<std::string>{};
  std::ranges::sort(spelled);
  if (found == classes.bounded.end() || spelled != expected) {
    std::cerr << "check_test: `" << name << "` has bounds [";
    for (const auto &bound : spelled) {
      std::cerr << bound << ' ';
    }
    std::cerr << "]\n";
    fail(std::format("expected `{}` to be a template with the bounds its "
                     "body implies",
                     name));
  }
}

auto expect_no_per_instance(const implicit_generic_classes &classes) -> void {
  for (const auto &name : classes.per_instance) {
    std::cerr << "check_test: `" << name << "` was checked per instance\n";
  }
  expect(classes.per_instance.empty(),
         "expected no implicit generic in the fixture to fall back to "
         "per-instance checking");
}

auto test_accepts_implicit_generic_bounds() -> void {
  // A clean check alone would pass with every function checked per
  // instance, as before bounds were inferred, so each template is also
  // required to be checked against its bounds, with the bounds its uses
  // imply.
  const auto classes = classify_implicit_generics(
      "accept_implicit_generic_bounds.cn", "check.implicit_generic_bounds");
  expect_clean(classes.analyzed,
               "expected calls that satisfy the bounds an implicit "
               "generic's body implies to check cleanly");
  expect_no_per_instance(classes);
  expect_implicit_bounds(classes, "twice", {"add"});
  expect_implicit_bounds(classes, "add_one", {"numeric"});
  expect_implicit_bounds(classes, "less", {"ord"});
  expect_implicit_bounds(classes, "same", {"eq"});
  expect_implicit_bounds(classes, "widen", {"numeric_convertible"});
  expect_implicit_bounds(classes, "label", {"show"});
  expect_implicit_bounds(classes, "measure", {"sized"});
  expect_implicit_bounds(classes, "quad", {"add"});
  expect_implicit_bounds(classes, "bump_twice", {"numeric"});
  expect_implicit_bounds(classes, "sum_to", {"numeric"});
  expect_implicit_bounds(classes, "added", {"add"});
  expect_implicit_bounds(classes, "lowered", {"sub"});
  expect_implicit_bounds(classes, "counted_up", {"numeric"});
  expect_implicit_bounds(classes, "collect", {});
  expect_implicit_bounds(classes, "guarded", {});
}

// A numeric conversion accepts `bool`, so it implies `numeric_convertible`,
// and `to_int(true)` is valid. The bounds are required too: a clean check
// would also pass with `to_int` checked per instance.
auto test_accepts_implicit_generic_bool_conversion() -> void {
  const auto classes =
      classify_implicit_generics("accept_implicit_generic_bool_conversion.cn",
                                 "check.implicit_generic_bool_conversion");
  expect_clean(classes.analyzed,
               "expected a `bool` passed to an implicit generic that converts "
               "its parameter to a number to check cleanly");
  expect_no_per_instance(classes);
  expect_implicit_bounds(classes, "to_int", {"numeric_convertible"});
  expect_implicit_bounds(classes, "scaled", {"numeric"});
  expect_implicit_bounds(classes, "either", {"numeric_convertible"});
}

// A method name implies its trait only when no inherent method has that
// name, so a type that answers the call with its own `extend` method is a
// valid argument, and the function is checked per instance.
auto test_accepts_implicit_generic_inherent_method() -> void {
  const auto classes =
      classify_implicit_generics("accept_implicit_generic_inherent_method.cn",
                                 "check.implicit_generic_inherent_method");
  expect_clean(classes.analyzed,
               "expected a type with an inherent method of the called name to "
               "be a valid argument to an implicit generic");
  // A template the emitter refuses is not in the core, so a function
  // checked per instance may be absent; none may be a bounded template.
  for (const auto *name : {"dup", "measure", "first"}) {
    if (classes.bounded.contains(name)) {
      fail(std::format("expected `{}`, whose method name has an inherent "
                       "method, to be checked per instance",
                       name));
    }
  }
}

auto test_reports_implicit_generic_bound_at_call() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_implicit_generic_bound_at_call.cn");
  expect_diagnostic(analyzed,
                    "`w` does not satisfy `add`, which `twice` needs for `+`",
                    "expected a call that lacks an implied bound to be "
                    "reported at the call, naming the bound and the use");
}

auto test_accepts_implicit_generic_standard_traits() -> void {
  // The module's own `show`, `add`, `eq` and `ord` must not become the
  // bounds: each function is a template over the standard trait, so the
  // calls with builtin values check cleanly.
  const auto classes =
      classify_implicit_generics("accept_implicit_generic_standard_traits.cn",
                                 "check.implicit_generic_standard_traits");
  expect_clean(classes.analyzed,
               "expected implicit generics in a module with its own `show`, "
               "`add`, `eq` and `ord` to be bounded by the standard traits");
  expect_no_per_instance(classes);
  expect_implicit_bounds(classes, "label", {"show"});
  expect_implicit_bounds(classes, "twice", {"add"});
  expect_implicit_bounds(classes, "same", {"eq"});
  expect_implicit_bounds(classes, "less", {"ord"});
}

auto test_reports_implicit_generic_module_show_at_call() -> void {
  const auto analyzed = analyze_test_data_file(
      "reject_implicit_generic_module_show_at_call.cn");
  expect_diagnostic(analyzed,
                    "`p` does not satisfy `show`, which `label` needs for "
                    "interpolation",
                    "expected a type with only the module's own `show` to "
                    "fail the standard `show` bound at the call");
  expect_diagnostic(analyzed,
                    "this `show` is "
                    "`check.implicit_generic_module_show_at_call.show`, a "
                    "different trait with the same name",
                    "expected the call's diagnostic to name the module's "
                    "own `show`");
}

auto test_reports_interpolation_with_module_show() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_interpolation_module_show.cn");
  expect_diagnostic(analyzed,
                    "`p` does not support the requested formatting",
                    "expected interpolating a type with only the module's "
                    "own `show` to be rejected");
  expect_diagnostic(analyzed,
                    "this `show` is `check.interpolation_module_show.show`, "
                    "a different trait with the same name: interpolation "
                    "uses the standard `show`",
                    "expected the interpolation diagnostic to name the "
                    "module's own `show`");
}

auto test_reports_operator_with_module_trait() -> void {
  const auto analyzed = analyze_test_data_file("reject_operator_module_add.cn");
  expect_diagnostic(analyzed,
                    "operator `+` is not defined for type `money`",
                    "expected `+` on a type with only the module's own "
                    "`add` to be rejected");
  expect_diagnostic(analyzed,
                    "operator `==` is not defined for type `money`",
                    "expected `==` on a type with only the module's own "
                    "`eq` to be rejected");
  expect_diagnostic(analyzed,
                    "this `add` is `check.operator_module_add.add`, a "
                    "different trait with the same name",
                    "expected the operator diagnostic to name the module's "
                    "own `add`");
}

auto test_accepts_impl_of_imported_trait_named_like_standard() -> void {
  // `use shapes.show` (and `use shapes.*`) bring in a trait named like the
  // standard `show`. The file's `impl show for p` implements the imported
  // trait, so `p` satisfies a `T: show` bound that names it.
  const auto analyzed = analyze_test_data_directory(
      "accept_impl_of_imported_trait_named_like_standard");
  expect_clean(analyzed,
               "expected an impl of an imported trait named `show` to "
               "implement that trait, not the standard `show`");
}

auto test_reports_implicit_generic_bound_through_call() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_implicit_generic_bound_through_call.cn");
  expect_diagnostic(analyzed,
                    "`w` does not satisfy `add`, which `quad` needs for its "
                    "call to `twice`",
                    "expected a callee's implied bounds to become the "
                    "caller's");
}

auto test_reports_implicit_generic_uncalled_body() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_implicit_generic_uncalled_body.cn");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected an implicit generic with bounds to have its "
                    "body checked even with no call");
}

// A unary `-` implies `neg`, and the template calls `neg` through the bound
// (todo 109). `not` fixes its operand to `bool`, so `flip` is a plain
// function. The bounds are required as well as a clean check: a clean check
// also passes with every function checked per instance.
auto test_accepts_implicit_generic_unary() -> void {
  const auto classes = classify_implicit_generics(
      "accept_implicit_generic_unary.cn", "check.implicit_generic_unary");
  expect_clean(classes.analyzed,
               "expected calls that satisfy the `neg` bound a unary `-` "
               "implies to check cleanly");
  expect_no_per_instance(classes);
  expect_implicit_bounds(classes, "negate", {"neg"});
  expect_implicit_bounds(classes, "shifted", {"neg", "numeric"});
  expect_implicit_bounds(classes, "twice_negated", {"neg"});
  expect(!classes.bounded.contains("flip"),
         "expected `not` to fix `flip`'s parameter to `bool`, leaving no "
         "implicit generic");
}

auto test_reports_implicit_generic_unary_at_call() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_implicit_generic_unary_at_call.cn");
  expect_diagnostic(analyzed,
                    "`w` does not satisfy `neg`, which `negate` needs for "
                    "unary `-`",
                    "expected a call whose argument lacks `neg` to be "
                    "reported at the call, naming the unary `-`");
  expect_diagnostic(analyzed, "type mismatch: expected `bool`, found `int32`",
                    "expected `not` to make its operand's parameter a "
                    "`bool`, so an integer argument is a mismatch");
}

// A bound fixes an associated type with a default to that default, so a
// type whose impl sets `output` otherwise does not meet `neg` or `add`,
// whether the bound is inferred or written (todo 117).
auto test_reports_bound_assoc_output_override() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_bound_assoc_output_override.cn");
  expect_diagnostic(analyzed,
                    "`money` does not satisfy `neg`, which `negate` needs "
                    "for unary `-`",
                    "expected an implicit generic's `neg` bound to refuse a "
                    "type whose `output` is not itself");
  expect_diagnostic(analyzed,
                    "`str` does not satisfy `add`, which `plus` needs for "
                    "`+`",
                    "expected an implicit generic's `add` bound to refuse "
                    "`str`, whose `output` is `string`");
  expect_diagnostic(analyzed,
                    "`negate_t` needs `T: neg`, and `money` does not "
                    "satisfy it",
                    "expected a written `T: neg` bound to refuse a type "
                    "whose `output` is not itself");
  expect_diagnostic(analyzed,
                    "`money` implements `neg`, but its `output` is "
                    "`flipped`",
                    "expected the help to name the impl's `output`");
}

// A default with an unannotated parameter has the bounds its body implies,
// and a call is checked against them on the type and through a bound (todo
// 77, 190).
auto test_reports_implicit_bound_of_trait_default() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_implicit_bound_of_trait_default.cn");
  expect_diagnostic(analyzed,
                    "`str` does not satisfy `numeric`, which `tag` needs for "
                    "the literal `1`",
                    "expected a call on the type to refuse a `str`");
  expect_diagnostic(analyzed,
                    "`R` does not satisfy `numeric`, which `tag` needs for "
                    "the literal `1`",
                    "expected a call through a bound to refuse a parameter "
                    "with no bounds");
}

auto test_accepts_bound_assoc_output_self() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_bound_assoc_output_self.cn");
  expect_clean(analyzed, "expected an impl whose `output` is the type itself, "
                         "written or by default, to meet a `neg` bound");
}

// A loop over a parameter bounded by `iterator[E]` or `into_iterator[E]`
// yields `E` in the template, so a use of the element is checked there.
auto test_reports_bound_loop_element_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_bound_loop_element_mismatch.cn");
  expect_diagnostic(analyzed, "expected `int64`, found `str`",
                    "expected a template's loop over an `iterator[str]` "
                    "bound to give its variable the type `str`");
  expect_diagnostic(analyzed, "expected `int64`, found `bool`",
                    "expected a template's loop over an "
                    "`into_iterator[bool]` bound to give its variable the "
                    "type `bool`");
}

auto test_accepts_implicit_generic_per_instance() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_implicit_generic_per_instance.cn");
  expect_clean(analyzed, "expected an implicit generic with a use no bound "
                         "describes to be checked per instance only");
}

auto test_reports_generic_lambda_as_value() -> void {
  const auto analyzed =
      analyze_test_data_file("report_generic_lambda_as_value.cn");
  expect_diagnostic(analyzed, "cannot tell which type of `f` is meant here",
                    "expected a generic lambda used as a value with no "
                    "function type expected to be rejected");
}

auto test_reports_generic_lambda_member() -> void {
  const auto analyzed =
      analyze_test_data_file("report_generic_lambda_member.cn");
  expect_diagnostic(analyzed, "cannot tell which type of `f` is meant here",
                    "expected a member access on a generic lambda to be "
                    "rejected");
}

auto test_reports_generic_lambda_shorthand() -> void {
  const auto analyzed =
      analyze_test_data_file("report_generic_lambda_shorthand.cn");
  expect_diagnostic(analyzed, "cannot tell which type of `f` is meant here",
                    "expected a generic lambda as the shorthand of a "
                    "non-function field to be rejected");
}

auto test_generic_lambda_copy_error_names_use() -> void {
  const auto analyzed =
      analyze_test_data_file("report_generic_lambda_copy_error.cn");
  expect_diagnostic(analyzed,
                    "operator `-` requires numeric operands, found `bool`",
                    "expected `x - x` on `bool` to be rejected in the copy "
                    "for `f(true)`");
  expect_diagnostic(analyzed, "found in the copy of `f` checked for this use",
                    "expected an error in a generic lambda's copy to name "
                    "the use that asked for it");
  expect_diagnostic(analyzed, "6 |     let b = f(true)",
                    "expected the note to point at `f(true)`, not `f(1)`");
}

auto test_reports_mutable_generic_lambda() -> void {
  const auto analyzed =
      analyze_test_data_file("report_mutable_generic_lambda.cn");
  expect_diagnostic(analyzed,
                    "`f` is mutable, so its lambda needs annotated parameters",
                    "expected a `var` bound to a lambda with an unannotated "
                    "parameter to be rejected");
}

auto test_reports_copy_bound_unsatisfied() -> void {
  const auto analyzed =
      analyze_test_data_file("report_copy_bound_unsatisfied.cn");
  expect_diagnostic(analyzed,
                    "`larger` needs `T: copy + ord`, and `list[int32]` does "
                    "not satisfy it",
                    "expected a `list` passed to a `T: copy` parameter to be "
                    "rejected");
  expect_diagnostic(analyzed, "no `impl` can make `list[int32]` one",
                    "expected the help to say `copy` cannot be implemented");
}

auto test_reports_trait_requires_copy() -> void {
  const auto analyzed =
      analyze_test_data_file("report_trait_requires_copy.cn");
  for (const auto *message :
       {"trait `small` requires `copy`, but `point` is not `copy`",
        "trait `small` requires `copy`, but `option[T]` is not `copy`",
        "a trait cannot require `integer`, which is a concept",
        "trait `a` requires `small`, but `string` does not implement it"}) {
    expect_diagnostic(analyzed, message,
                      "expected `requires copy` to be checked at each impl");
  }
  expect(analyzed.error_count == 4,
         std::string("expected one error per declaration:\n") +
             analyzed.diagnostics);
}

auto test_reports_copy_bound_never_met() -> void {
  const auto analyzed =
      analyze_test_data_file("report_copy_bound_never_met.cn");
  for (const auto *type : {"(T, T)", "option[list[T]]", "string", "wrap[T]"}) {
    expect_diagnostic(analyzed, std::format("`{}` can never be `copy`", type),
                      "expected a `copy` bound no type meets to be an error");
  }
  expect(analyzed.error_count == 4,
         std::string("expected `option[T]: copy` to be accepted:\n") +
             analyzed.diagnostics);
}

auto test_reports_bounds_kept_to_their_method() -> void {
  const auto analyzed =
      analyze_test_data_file("report_bounds_kept_to_their_method.cn");
  for (const auto *needle :
       {"`+` on `T` needs `T` to implement `add`",
        "method `go` needs `T: copy`, but trait `goes` does not ask for it",
        "`string` is not `copy` as the bound promises",
        "`needs_copy` needs"}) {
    expect_diagnostic(analyzed, needle,
                      "expected a bound to hold only where it is written");
  }
  expect(analyzed.error_count == 4,
         std::string("expected four errors:\n") + analyzed.diagnostics);
}

auto test_reports_reference_to_category_bound() -> void {
  const auto analyzed =
      analyze_test_data_file("report_reference_to_category_bound.cn");
  expect_diagnostic(analyzed,
                    "`pick` needs `T: numeric`, and `&int32` does not "
                    "satisfy it",
                    "expected a `&int32` bound to a `T: numeric` parameter to "
                    "be rejected, since a category parameter carries no "
                    "borrow");
}

auto test_reports_fn_value_reference_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_fn_value_reference_mismatch.cn");
  expect_diagnostic(analyzed,
                    "expected `fn(&int32) -> bool`, found `fn(int32) -> bool`",
                    "expected a `fn(int32)` passed as a `fn(&int32)` to be "
                    "rejected");
}

auto test_accepts_associated_type_self_output() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_associated_type_self_output.cn");
  expect_clean(
      analyzed,
      "expected `self.output` associated-type return to check cleanly");
}

auto test_accepts_extend_on_builtin_type() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_extend_on_builtin_type.cn");
  expect_clean(analyzed,
               "expected an extend block on a builtin type to check cleanly");
}

auto test_accepts_extend_on_user_type() -> void {
  const auto analyzed = analyze_test_data_file("accept_extend_on_user_type.cn");
  expect_clean(analyzed,
               "expected an extend block on a user type to check cleanly");
}

auto test_reports_extend_method_arity_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_extend_method_arity_mismatch.cn");
  expect(analyzed.error_count > 0,
         "expected an extend method call to be checked like a real function");
  expect_diagnostic(analyzed, "missing argument `factor`",
                    "expected real arity checking against the extend method");
}

/// `extend gen:` where `gen` is generic names a constructor, not a type, so
/// no member can know what `self`'s fields hold. This used to type-check and
/// then die in lowering with "no concrete checked type is available for this
/// node" — a compiler-internals message for what is really a mistake in the
/// `extend` head, and one that named the field access rather than the head.
/// `ord`'s `cmp` returns `ordering`, which is a real sum type in `std.traits`
/// rather than the variant-less builtin name it used to be. `cmp` has no
/// lowering yet -- `deriving ord` stays on the type-check-only path -- so the
/// only thing that can be checked about it is its *type*, and that is exactly
/// what would have been lost by answering `k_unknown_type`: unknown unifies
/// with everything, so a wrong annotation would have been accepted in
/// silence.
/// A static member reached through a *type parameter* solved to a primitive.
/// Both spellings that can put one there have to work: `impl <trait> for
/// int32` (which the standard library's `zero`/`one` use) and `extend int32:`
/// (which the missing-static diagnostic's help text recommends). Neither was
/// consulted, so the help told the user to write a block that was being
/// ignored -- and the `impl` form was parsed, coherence-checked, and then
/// silently dropped from the method table.
///
/// The two are separate tests because the standard library exercises only the
/// `impl` form: a single test covering both would pass with the `extend`
/// lookup deleted.
auto test_finds_static_on_primitive_through_impl() -> void {
  const auto analyzed = analyze_sources({{
      .path = "primitive_static_impl.cn",
      .text = read_program("finds_static_on_primitive_through_impl.cn"),
  }});
  expect_clean(
      analyzed,
      "expected `impl <trait> for int32` to provide a reachable static");
}

auto test_finds_static_on_primitive_through_extend() -> void {
  const auto analyzed = analyze_sources({{
      .path = "primitive_static_extend.cn",
      .text = read_program("finds_static_on_primitive_through_impl.cn"),
  }});
  expect_clean(analyzed,
               "expected `impl unit_of for int32:` to satisfy `T: unit_of` and "
               "provide the static `T.unit_of()` reaches");
}

auto test_derived_cmp_returns_the_ordering_sum_type() -> void {
  const auto analyzed = analyze_sources({{
      .path = "derived_cmp.cn",
      .text = read_program("derived_cmp_returns_the_ordering_sum_type.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected `cmp`'s result to be rejected where an `int32` is wanted");
  expect_diagnostic(analyzed, "ordering",
                    "expected the diagnostic to name the type `cmp` returns");
}

/// The other half: the variants of that type are constructible and matchable
/// without an import, since `std.traits` is prelude-re-exported. A test that
/// only checked the rejection above would pass against an `ordering` no one
/// could ever write a `match` arm for.
///
/// The bare `let o = @less` is the case that needs the prelude *variant*
/// lookup specifically. In `return @less` the declared return type is already
/// the expected type, and `resolve_variant_value` matches the variant against
/// it before ever reaching a by-name search -- so a version of this test
/// without the bare binding passes with that lookup deleted.
auto test_ordering_variants_are_prelude_reachable() -> void {
  const auto analyzed = analyze_sources({{
      .path = "ordering_variants.cn",
      .text = read_program("ordering_variants_are_prelude_reachable.cn"),
  }});
  expect_clean(
      analyzed,
      "expected `ordering` and its variants to resolve without a `use`");
}

auto test_reports_extend_on_unapplied_generic() -> void {
  const auto analyzed = analyze_sources({{
      .path = "extend_unapplied.cn",
      .text = read_program("reports_extend_on_unapplied_generic.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected `extend` on an unapplied generic to be diagnosed");
  expect_diagnostic(analyzed, "still takes type arguments",
                    "expected the diagnostic to name the real mistake");
  // The help is the part that matters: it has to point at the two spellings
  // that work, since neither is guessable from the error alone.
  expect_diagnostic(analyzed, "extend[T] gen[T]:",
                    "expected a suggestion of the parameterized form");
}

/// The parameterized form the diagnostic above recommends must itself check —
/// otherwise that help text sends users into a second wall.
/// A generic method's body may call a function its *own* module imported
/// (spec/todo.md item 8).
///
/// Each call site builds a fresh instance of the body and re-checks it, and
/// name resolution reads imports out of the file being checked — so an
/// instance checked under the caller's file could not see the callee module's
/// imports at all. `twice` below is imported by the module declaring the
/// `extend` block and by nobody else, which is exactly the arrangement that
/// used to report ``undefined name `twice` `` against a line in the caller.
auto test_generic_method_body_sees_its_own_imports() -> void {
  const auto analyzed = analyze_sources({
      {
          .path = "xmod_helper.cn",
          .text = read_program("generic_method_body_sees_its_own_imports_1.cn"),
      },
      {
          .path = "xmod_methods.cn",
          .text = read_program("generic_method_body_sees_its_own_imports_2.cn"),
      },
      {
          .path = "xmod_caller.cn",
          .text = read_program("generic_method_body_sees_its_own_imports_3.cn"),
      },
  });
  expect_clean(analyzed,
               "expected a generic method to resolve a name its own module "
               "imported");
}

/// A qualified type path may lead with a name a `use` bound (spec/todo.md
/// item 9): after `use pkg.inner`, `inner.holder` means that module's
/// `holder`, not a submodule of the current one.
auto test_qualified_type_path_through_import() -> void {
  const auto analyzed = analyze_sources({
      {
          .path = "qpath_inner.cn",
          .text = read_program("qualified_type_path_through_import_1.cn"),
      },
      {
          .path = "qpath_app.cn",
          .text = read_program("qualified_type_path_through_import_2.cn"),
      },
  });
  expect_clean(analyzed,
               "expected a qualified type path through an import to resolve");

  // Resolving *through* the import must not make the path check permissive:
  // a member the imported module does not declare is still an error, and
  // without this case the fix above would be indistinguishable from deleting
  // the check.
  const auto missing = analyze_sources({
      {
          .path = "qpath_inner_missing.cn",
          .text = read_program("qualified_type_path_through_import_1.cn"),
      },
      {
          .path = "qpath_app_missing.cn",
          .text = read_program("qualified_type_path_through_import_4.cn"),
      },
  });
  expect(missing.error_count > 0,
         "expected an absent member of an imported module to stay an error");
  expect(missing.diagnostics.find("qpath.inner.absent") != std::string::npos,
         "expected the diagnostic to name the path resolved through the "
         "import, not one rooted at the current module");
}

/// A submodule declared inline in the same file is reachable both fully
/// qualified (`main.inner.holder`) and relative to the module it is declared
/// in (`inner.holder`), in every position a qualified path can appear:
/// a type annotation, a struct-literal head, and a call (spec/todo.md item 8).
auto test_inline_submodule_paths_resolve() -> void {
  const auto analyzed = analyze_sources({
      {
          .path = "submod_app.cn",
          .text = read_program("inline_submodule_paths_resolve_1.cn"),
      },
  });
  expect_clean(analyzed,
               "expected an inline submodule to resolve both qualified and "
               "relative, in type, struct-literal, and call position");

  // The relative reading must not become a way to reach anything at all: a
  // member the submodule does not declare is still an error, and one that
  // names no module at all must not silently fall back to the parent's own
  // `holder` (which is what a longest-prefix lookup would do).
  const auto missing = analyze_sources({
      {
          .path = "submod_missing.cn",
          .text = read_program("inline_submodule_paths_resolve_2.cn"),
      },
  });
  expect(missing.error_count > 0,
         "expected an absent submodule member to stay an error");
  expect_diagnostic(missing, "inner.absent",
                    "expected the absent submodule member to be reported");

  // Separate fixture: the first error above marks the file, which suppresses
  // later stages, so this case has to be the only one in its program.
  const auto undeclared = analyze_sources({
      {
          .path = "submod_undeclared.cn",
          .text = read_program("inline_submodule_paths_resolve_3.cn"),
      },
  });
  expect(undeclared.error_count > 0,
         "expected a path through an undeclared module to stay an error, not "
         "resolve to the parent module's own `holder`");
  expect_diagnostic(undeclared, "nosuch.holder",
                    "expected the undeclared module path to be reported");
}

/// A `use`d module and a same-named inline submodule are two modules
/// visible under one name: `inner.holder` could mean either, so the pair is
/// rejected at the `use` (spec "Dotted Names", rule 2) rather than resolved
/// by a precedence rule the reader has to know.
auto test_import_conflicts_with_inline_submodule() -> void {
  const auto analyzed = analyze_sources({
      {
          .path = "subprec_inner.cn",
          .text = read_program("import_conflicts_with_inline_submodule_1.cn"),
      },
      {
          .path = "subprec_app.cn",
          .text = read_program("import_conflicts_with_inline_submodule_2.cn"),
      },
  });
  expect(analyzed.error_count == 1,
         "expected exactly one error for an import named like an inline "
         "submodule");
  expect_diagnostic(analyzed,
                    "`inner` names both the module `subprec.inner` and the "
                    "module `main.inner`",
                    "expected the import/submodule clash to be reported");
}

auto test_accepts_parameterized_extend() -> void {
  const auto analyzed = analyze_sources({{
      .path = "extend_parameterized.cn",
      .text = read_program("accepts_parameterized_extend_1.cn"),
  }});
  expect_clean(analyzed,
               "expected a parameterized extend block to check cleanly");

  // The clean check above cannot, on its own, show that `-> T` *solved*:
  // an unsolved `T` stays `k_unknown_type`, which unifies with everything, so
  // the `int32` annotation would be satisfied either way. Only a deliberately
  // wrong annotation tells the two apart — it errors when `T` really became
  // `int32`, and passes silently when it did not.
  const auto mismatched = analyze_sources({{
      .path = "extend_parameterized_mismatch.cn",
      .text = read_program("accepts_parameterized_extend_2.cn"),
  }});
  expect(mismatched.error_count > 0,
         "expected `-> T` to solve to the receiver's argument `int32`, so "
         "binding it to `str` is a type error rather than silently accepted");
}

auto test_reports_missing_return_value() -> void {
  const auto analyzed =
      analyze_test_data_file("report_missing_return_value.cn");
  expect(analyzed.error_count > 0,
         "expected a value-returning function whose body never returns to "
         "be rejected");
  expect_diagnostic(analyzed, "not every path through its body returns",
                    "expected the missing-return diagnostic for a body "
                    "ending in a `let`");
}

auto test_reports_missing_return_on_if_without_else() -> void {
  const auto analyzed =
      analyze_test_data_file("report_missing_return_if_without_else.cn");
  expect(analyzed.error_count >= 2,
         "expected both fall-through `if` shapes to be rejected");
  expect_diagnostic(analyzed, "not every path through its body returns",
                    "expected the missing-return diagnostic for a tail "
                    "`if` with no `else`");
}

auto test_accepts_all_paths_returning() -> void {
  const auto analyzed = analyze_test_data_file("accept_all_paths_return.cn");
  expect_clean(analyzed,
               "expected functions returning on every path (tail expressions, "
               "if/else, match arms, `while true`) to check cleanly: " +
                   analyzed.diagnostics);
}

auto expect_reports(std::string_view source,
                    const std::vector<std::string_view> &parts) -> void {
  const auto analyzed =
      analyze_sources({{.path = "probe.cn", .text = std::string(source)}});
  expect(analyzed.error_count > 0,
         std::format("expected an error for:\n{}", source));
  for (const auto part : parts) {
    expect(analyzed.diagnostics.find(part) != std::string::npos,
           std::format("expected \"{}\" in:\n{}", part, analyzed.diagnostics));
  }
}

auto test_reports_impl_method_stricter_than_its_trait() -> void {
  // No call, so no instance would find it.
  expect_reports("module probe\n"
                 "trait shape:\n"
                 "    def pick[U](self, u: U) -> int64\n"
                 "type w = { n: int64 }\n"
                 "impl shape for w:\n"
                 "    def pick[U: copy](self, u: U) -> int64: self.n\n"
                 "def main() -> int64: 3\n",
                 {"method `pick` needs `U: copy`, but trait `shape` does not "
                  "ask for it"});
}

auto test_reports_private_types_and_traits_from_outside() -> void {
  expect_reports("module probe\n"
                 "module lib:\n"
                 "    trait hidden:\n"
                 "        def peek(self) -> int32\n"
                 "    type held = { pub n: int32 }\n"
                 "def get[T: lib.hidden](x: &T) -> int32: x.peek()\n"
                 "def main() -> int32: 0\n",
                 {"the trait `hidden` is private"});
  expect_reports("module probe\n"
                 "module lib:\n"
                 "    type held = { pub n: int32 }\n"
                 "def main() -> int32:\n"
                 "    let x = lib.held { n: 3 }\n"
                 "    return 0\n",
                 {"the type `held` is private"});
  expect_reports("module probe\n"
                 "module lib:\n"
                 "    type held = { pub n: int32 }\n"
                 "    pub use probe.lib.held as shown\n"
                 "def main() -> int32: 0\n",
                 {"`pub use` cannot offer the type `held`, which is not `pub`"});
  expect_reports("module probe\n"
                 "module lib:\n"
                 "    def hidden() -> int32: 1\n"
                 "def main() -> int32:\n"
                 "    let f = probe.lib.hidden\n"
                 "    return f()\n",
                 {"`hidden` is private to module `probe.lib`"});
  expect_reports("module probe\n"
                 "trait shape:\n"
                 "    def id(self) -> int32\n"
                 "def main() -> int32:\n"
                 "    let f = shape.id\n"
                 "    return 0\n",
                 {"`shape.id` is a trait's method, which is not a value"});
}

auto test_impl_method_takes_priority_over_extend() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_impl_method_priority_over_extend.cn");
  expect_clean(analyzed,
               "expected impl/extend method name collision to check cleanly, "
               "with the impl method winning");
}

auto test_reports_associated_type_output_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_associated_type_output_mismatch.cn");
  expect(analyzed.error_count > 0,
         "expected `self.output` to resolve to the impl's concrete type");
  expect_diagnostic(analyzed, "expected `str`, found `vec2`",
                    "expected the resolved associated type to drive checking");
}

auto test_accepts_string_interpolation() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_string_interpolation.cn");
  expect_clean(analyzed,
               "expected string interpolation program to check cleanly: " +
                   analyzed.diagnostics);
}

// ==========================================================================
//  Programs that must be rejected, with teaching diagnostics
// ==========================================================================

auto test_reports_undefined_name_with_suggestion() -> void {
  const auto analyzed =
      analyze_test_data_file("report_undefined_name_with_suggestion.cn");
  expect(analyzed.error_count > 0, "expected undefined name to fail");
  expect_diagnostic(analyzed, "undefined name `totl`",
                    "expected undefined-name diagnostic");
  expect_diagnostic(analyzed, "did you mean `total`?",
                    "expected a suggestion for the near-miss name");
}

auto test_reports_undefined_type() -> void {
  const auto analyzed = analyze_test_data_file("report_undefined_type.cn");
  expect(analyzed.error_count > 0, "expected undefined type to fail");
  expect_diagnostic(analyzed, "undefined type `pont`",
                    "expected undefined-type diagnostic");
}

/// An undefined explicit type argument is reported once, as an undefined
/// type; the call must not add a second "not a type this call can name".
auto test_undefined_explicit_type_argument_reported_once() -> void {
  const auto analyzed = analyze_sources({{
      .path = "undefined_explicit_type_arg.cn",
      .text = read_program("undefined_explicit_type_argument_reported_once.cn"),
  }});
  expect_diagnostic(analyzed, "undefined type `Q`",
                    "expected the undefined-type diagnostic");
  expect(analyzed.diagnostics.find("this call can name") == std::string::npos,
         "expected no second diagnostic for the same argument");
}

/// A bracketed `static def` call takes the explicit-generic path, so a
/// bracket that names a value or holds a literal is reported as a bracket
/// that is not a type. A local value is named as a value; it is not
/// reported as an undefined type, since it is in scope.
auto test_static_def_bracket_rejects_non_type() -> void {
  const auto analyzed = analyze_sources({{
      .path = "static_def_bracket_non_type.cn",
      .text = R"(module static_def_bracket_non_type

static def tname[T]() -> str:
    return T.name()

def from_local() -> str:
    let some_local = 5
    return tname[some_local]()

def from_literal() -> str:
    return tname[3]()
)",
  }});
  expect_diagnostic(analyzed, "`some_local` is a value, not a type",
                    "expected a local in brackets to be named as a value");
  expect(analyzed.diagnostics.find("undefined type `some_local`") ==
             std::string::npos,
         "expected a local in brackets not to be called undefined");
  expect_diagnostic(analyzed,
                    "`tname`'s compile-time argument `T` is not a type this "
                    "call can name",
                    "expected a literal in brackets to be rejected");
}

auto test_reports_packed_on_sum_type() -> void {
  const auto analyzed = analyze_test_data_file("report_packed_on_sum_type.cn");
  expect(analyzed.error_count > 0, "expected `packed` on a sum type to fail");
  expect_diagnostic(analyzed, "`packed` only applies to struct types",
                    "expected a packed-on-non-struct diagnostic");
  expect_diagnostic(analyzed, "has no field layout to pack",
                    "expected the diagnostic to explain why");
}

auto test_reports_annotation_mismatch() -> void {
  const auto analyzed = analyze_test_data_file("report_annotation_mismatch.cn");
  expect(analyzed.error_count > 0, "expected annotation mismatch to fail");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected annotation type-mismatch diagnostic");
}

auto test_reports_quote_type_annotation_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_quote_type_annotation_mismatch.cn");
  expect(analyzed.error_count > 0,
         "expected a quote-type (`expr`) annotation mismatch to fail");
  expect_diagnostic(analyzed, "expected `expr`, found `str`",
                    "expected quote-type annotation mismatch diagnostic; "
                    "quote_type must resolve to its own builtin instead of "
                    "falling through to `<unknown>`, which unifies with "
                    "everything and would silently accept this");
}

auto test_accepts_quote_expr_typed_by_fragment_kind() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_quote_expr_typed_by_fragment_kind.cn");
  expect_clean(analyzed,
               std::string("expected each quote to type-check against the "
                           "quote-value type matching its own classified "
                           "`fragment_kind` (`expr`/`stmt`/`def_expr`), not a "
                           "hardcoded `expr`:\n") +
                   analyzed.diagnostics);
}

auto test_accepts_splice_expr_reifies_quoted_value() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_splice_expr_reifies_quoted_value.cn");
  expect_clean(analyzed,
               std::string("expected `~doubled` to graft the quoted `21 + 21` "
                           "fragment in as `run`'s real return expression:\n") +
                   analyzed.diagnostics);
}

auto test_accepts_splice_stmt_reifies_quoted_statement() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_splice_stmt_reifies_quoted_statement.cn");
  expect_clean(analyzed,
               std::string("expected `~make_binding` to graft the quoted `if "
                           "true: let y = 10 return y` statement into `run`'s "
                           "body, with `y`'s declaration and its own reference "
                           "both inside the same quote resolving consistently "
                           "under M5 hygiene renaming:\n") +
                   analyzed.diagnostics);
}

auto test_accepts_expr_builder_constructs_fragment() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_expr_builder_constructs_fragment.cn");
  expect_clean(analyzed,
               std::string("expected `expr.lit(42)` to construct a real `expr` "
                           "quote value, spliceable via `~built`:\n") +
                   analyzed.diagnostics);
}

auto test_accepts_item_splice_injects_impl() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_item_splice_injects_impl.cn");
  expect_clean(
      analyzed,
      std::string("expected `~make_show_impl()` at module top level to "
                  "inject a real `impl show for point`, callable as "
                  "`p.show()`:\n") +
          analyzed.diagnostics);
}

auto test_accepts_type_reflection_primitives() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_type_reflection_primitives.cn");
  expect_clean(
      analyzed,
      std::string("expected `point.field_count()`/`.name()`/`.fields()` "
                  "to reflect over `point`'s own declaration at compile "
                  "time:\n") +
          analyzed.diagnostics);
}

auto test_accepts_module_reflection() -> void {
  const auto analyzed = analyze_test_data_file("accept_module_reflection.cn");
  expect_clean(
      analyzed,
      std::string("expected `sample.name()`/`.type_count()`/"
                  "`.function_count()`/`.types()`/`.functions()` to reflect "
                  "over the module's surface at compile time:\n") +
          analyzed.diagnostics);
}

auto test_accepts_expr_keyword_usable_as_identifier() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_expr_keyword_usable_as_identifier.cn");
  expect_clean(analyzed,
               std::string("expected `expr`/`stmt` to be usable as ordinary "
                           "identifiers outside type position (contextual "
                           "keywords, M4.5):\n") +
                   analyzed.diagnostics);
}

auto test_accepts_splice_type_reifies_quoted_type() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_splice_type_reifies_quoted_type.cn");
  expect_clean(analyzed,
               std::string("expected `~(int_type)` in return-type position to "
                           "resolve to the quoted `int32` type:\n") +
                   analyzed.diagnostics);
}

auto test_reports_splice_expr_wrong_fragment_kind() -> void {
  const auto analyzed =
      analyze_test_data_file("report_splice_expr_wrong_fragment_kind.cn");
  expect(analyzed.error_count > 0,
         "expected splicing a `stmt` fragment in expression position to "
         "fail: only a quoted expression can be spliced there");
  expect_diagnostic(analyzed, "must resolve to a quoted expression",
                    "expected a diagnostic explaining that a quoted "
                    "statement can't be spliced into expression position");
}

auto test_reports_hygiene_prevents_spliced_binding_leak() -> void {
  const auto analyzed =
      analyze_test_data_file("report_hygiene_prevents_spliced_binding_leak.cn");
  expect(analyzed.error_count > 0,
         "expected `y` (declared only inside the spliced `` `let y: int32 = "
         "10` `` fragment) to be undefined once referenced by hand-written "
         "code at the splice site — M5 hygiene renames it to a fresh "
         "synthetic name so it no longer leaks out as plain `y`");
  expect_diagnostic(analyzed, "undefined name `y`",
                    "expected an undefined-name diagnostic for `y`, proving "
                    "hygiene renamed the spliced binding rather than "
                    "leaving it visible under its original name");
}

auto test_reports_splice_requires_quote_value() -> void {
  const auto analyzed =
      analyze_test_data_file("report_splice_requires_quote_value.cn");
  expect(analyzed.error_count > 0,
         "expected `~(42)` to fail: a splice operand must be a quoted "
         "fragment, not an arbitrary value");
  expect_diagnostic(analyzed, "must be a quoted fragment",
                    "expected a diagnostic explaining that the splice "
                    "operand is not quoted syntax");
}

auto test_accepts_static_let_evaluates() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_static_let_evaluates.cn");
  expect_clean(
      analyzed,
      std::string("expected `static limit: int32 = 2 + 3 * 4` to check "
                  "cleanly:\n") +
          analyzed.diagnostics);
}

auto test_reports_static_assert_evaluates_false() -> void {
  const auto analyzed =
      analyze_test_data_file("report_static_assert_evaluates_false.cn");
  expect(analyzed.error_count > 0,
         "expected `static assert 1 == 2` to actually be evaluated and fail "
         "compilation, not just type-checked for `bool`-ness");
  expect_diagnostic(analyzed, "one is not two at compile time",
                    "expected the static assert's own message to be used "
                    "in the diagnostic");
}

auto test_accepts_static_def_call_evaluates() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_static_def_call_evaluates.cn");
  expect_clean(analyzed,
               std::string("expected `static def square` to be callable from "
                           "`static let nine: int32 = square(3)`:\n") +
                   analyzed.diagnostics);
}

auto test_accepts_static_generic_call_casts_to_bound_type_param() -> void {
  // Regression check for todo item 12: `src/comptime/eval.cpp` had no case
  // for `ast::node_kind::cast_expr` at all, so `v as T` inside a generic
  // `static def[T]` body — the pattern `std.limits.min`/`max` use — failed
  // every call with "this expression form is not yet supported in
  // compile-time evaluation".
  const auto analyzed = analyze_test_data_file(
      "accept_static_generic_call_casts_to_bound_type_param.cn");
  expect_clean(
      analyzed,
      std::string("expected `v as T` to cast a compile-time value down "
                  "to the type parameter `T` was bound to:\n") +
          analyzed.diagnostics);
}

auto test_reports_static_for_evaluates_each_iteration() -> void {
  const auto analyzed =
      analyze_test_data_file("report_static_for_evaluates_each_iteration.cn");
  expect(analyzed.error_count == 2,
         "expected exactly the two failing iterations to be reported, with "
         "no error from checking the body before the loop variable has a "
         "value:\n" +
             analyzed.diagnostics);
  expect_diagnostic(
      analyzed, "should fail on the third element of the list",
      "expected the per-iteration `static assert` message for n == 3");
  expect_diagnostic(analyzed, "should fail only for n == 7",
                    "expected a nested `static for` to run per outer "
                    "iteration, under the selected `static if` branch");
}

auto test_accepts_static_for_inline_as_function_tail() -> void {
  // Regression check for todo item 7: `static for field in T.fields() =>
  // field.name` used as a function's sole/tail statement was rejected with
  // "not every path... returns a value" because `check_body_node`'s
  // `static_decl` case hard-coded the tail type of every non-`static if`
  // kind to `unit`, discarding the inline form's yielded expression type.
  const auto analyzed =
      analyze_test_data_file("accept_static_for_inline_as_function_tail.cn");
  expect_clean(analyzed,
               std::string("expected an inline `static for ... => ...` as a "
                           "function's tail statement to be recognized as "
                           "returning a value:\n") +
                   analyzed.diagnostics);
}

auto test_reports_bool_value_index_mismatch() -> void {
  // Todo item 32: a `bool` value index was an unknown slot (`conn[_]`), so
  // `conn[false]` passed where `conn[true]` was required and lowering failed.
  const auto analyzed =
      analyze_test_data_file("report_bool_value_index_mismatch.cn");
  expect(analyzed.error_count == 1,
         "expected one error for the wrong typestate:\n" + analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "expected `conn[true]`, found `conn[false]`",
                    "expected the bool indices to be compared as values");
  expect_diagnostic(analyzed, "`bool` index is `false`",
                    "expected the bool-index help");
}

auto test_reports_bool_value_index_wrong_kind() -> void {
  // A number where a `bool` index goes, a `bool` where a number goes, and a
  // `bool` parameter's explicit argument written as a number.
  const auto analyzed =
      analyze_test_data_file("report_bool_value_index_wrong_kind.cn");
  expect(analyzed.error_count == 4,
         "expected four errors:\n" + analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "the `open` parameter takes a `bool`, written `true` or "
                    "`false`",
                    "expected `conn[1]` and `conn[x + 1]` to be rejected");
  expect_diagnostic(analyzed, "the `n` parameter takes a `usize`, not a `bool`",
                    "expected `arr[true]` to be rejected");
  expect_diagnostic(analyzed, "`flag`'s compile-time argument `b` takes a `bool`",
                    "expected `flag[1]()` to be rejected");
}

auto test_reports_rigid_value_index_not_chosen() -> void {
  // Ch. 33: a generic body's value parameter stands for every value, so
  // `conn[o]` is not a `conn[true]` and `arr[n]` is not an `arr[4]`. These
  // used to pass the checker and fail in lowering of the instance.
  const auto analyzed =
      analyze_test_data_file("report_rigid_value_index_not_chosen.cn");
  expect(analyzed.error_count == 2,
         "expected two errors, and none for `same_size`:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "expected `conn[true]`, found `conn[o]`",
                    "expected the rigid bool index to be held fixed");
  expect_diagnostic(analyzed, "expected `arr[4]`, found `arr[n]`",
                    "expected the rigid usize index to be held fixed");
}

auto test_rigid_value_renamed_apart_for_recursive_call() -> void {
  // A recursive call names the callee's value parameters, which are the
  // caller's own rigid ones; at the call they are new unknowns and are
  // renamed apart, so `grow(arr[n + 1] ...)` inside `grow[n]` is accepted.
  // The caller's `n` stays rigid everywhere else.
  const auto analyzed =
      analyze_test_data_file("rigid_value_recursive_call.cn");
  expect(analyzed.error_count == 1,
         "expected only `keep`'s return to fail:\n" + analyzed.diagnostics);
  expect_diagnostic(analyzed, "found `arr[n + 1]`",
                    "expected the rigid `n` to be held fixed in `keep`");
}

auto test_reports_implements_unknown_name() -> void {
  const auto analyzed =
      analyze_test_data_file("report_implements_unknown_name.cn");
  expect(analyzed.error_count == 1, "expected one error:\n" + analyzed.diagnostics);
  expect_diagnostic(analyzed, "`nothing` does not name a trait or concept here",
                    "expected `implements` to ask for a trait or concept");
}

auto test_reports_static_for_field_info_unknown_field() -> void {
  // A `static for` over `T.fields()` types its loop variable as the
  // `std.traits.field_info` struct, so a misspelled descriptor field is
  // reported in the generic template itself, with the fields that do exist.
  const auto analyzed =
      analyze_test_data_file("report_static_for_field_info_unknown_field.cn");
  expect(analyzed.error_count == 1,
         "expected one error for an unknown `field_info` field:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "no field `nmae` on struct `field_info`",
                    "expected the unknown-descriptor-field diagnostic");
  expect_diagnostic(analyzed, "`name`, `type_name`",
                    "expected the descriptor's fields to be listed");
}

auto test_reports_static_for_inline_unbuildable_value() -> void {
  // A yield that runs at run time gets each iteration's loop variable as a
  // constant, so a loop variable with no run-time form (quoted syntax) is
  // refused where it is used whole rather than failing later, at lowering.
  // A list loop variable has one, and corpus 279 runs it.
  const auto analyzed =
      analyze_test_data_file("report_static_for_inline_unbuildable_value.cn");
  expect(analyzed.error_count == 1,
         "expected one error for a quoted loop variable used in code that "
         "runs:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "uses `e` in code that runs",
                    "expected the unbuildable-loop-variable diagnostic");
}

auto test_accepts_static_for_inline_runtime_yield() -> void {
  // Todo item 6: an inline `static for` yield may read a run-time value; it
  // unrolls to one copy per iteration instead of being computed while
  // compiling.
  const auto analyzed =
      analyze_test_data_file("accept_static_for_inline_runtime_yield.cn");
  expect_clean(analyzed, std::string("expected a `static for` yield reading a "
                                     "parameter to be accepted:\n") +
                             analyzed.diagnostics);
}

auto test_accepts_static_struct_value_evaluates() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_static_struct_value_evaluates.cn");
  expect_clean(analyzed,
               std::string("expected a compile-time struct literal and field "
                           "access to evaluate:\n") +
                   analyzed.diagnostics);
}

auto test_accepts_static_let_forward_reference() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_static_let_forward_reference.cn");
  expect_clean(analyzed,
               std::string("expected `static let doubled` to forward-reference "
                           "`static let base` declared later in the file:\n") +
                   analyzed.diagnostics);
}

auto test_accepts_static_if_selects_taken_branch() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_static_if_selects_taken_branch.cn");
  expect_clean(
      analyzed,
      std::string("expected only the `else` branch (condition `false`) "
                  "to be checked, so the `if` branch's undefined-name "
                  "reference is never reached:\n") +
          analyzed.diagnostics);
}

auto test_accepts_static_if_selects_branch_by_sum_type_equality() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_static_if_selects_branch_by_sum_type_equality.cn");
  expect_clean(
      analyzed,
      std::string("expected `static if CURRENT == @unix` to evaluate the "
                  "sum-type equality at compile time and select the `if` "
                  "branch, so the `else` branch's undefined-name "
                  "reference is never reached:\n") +
          analyzed.diagnostics);
}

auto test_accepts_static_if_variant_equality_selects_else_branch() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_static_if_variant_equality_selects_else_branch.cn");
  expect_clean(
      analyzed,
      std::string("expected `static if CURRENT == @unix` (CURRENT bound "
                  "to `@windows`) to evaluate false at compile time and "
                  "select the `else` branch, so the `if` branch's "
                  "undefined-name reference is never reached:\n") +
          analyzed.diagnostics);
}

auto test_accepts_static_if_statement_body_in_generic_static_def() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_static_if_statement_body_in_generic_static_def.cn");
  expect_clean(
      analyzed,
      std::string("expected a `static if`/`else` branch inside a generic "
                  "`static def` to accept `return` statements (not just "
                  "declarations), select the `if` branch once `T` is "
                  "concretely bound to `int32` by `zero_or_one[int32]()`, "
                  "and pass the `static assert` on the result:\n") +
          analyzed.diagnostics);
}

auto test_accepts_static_if_narrows_in_bound_generic_instance() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_static_if_narrows_in_bound_generic_instance.cn");
  expect_clean(
      analyzed,
      std::string("expected `min_of[int32]()`'s recheck (with `T` bound "
                  "to `int32`) to narrow `static if T.name() == "
                  "\"int64\"` to its `else` branch, not spuriously "
                  "bounds-check the `if` branch's int64-only literal "
                  "against the bound `int32`:\n") +
          analyzed.diagnostics);
}

auto test_accepts_static_if_narrows_through_let_bound_name() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_static_if_narrows_through_let_bound_name.cn");
  expect_clean(
      analyzed,
      std::string("expected `min_of[int8]()`'s recheck to narrow `static "
                  "if n == \"int16\"` (where `n` is a plain `let n = "
                  "T.name()` local, not `T` itself) to its implicit "
                  "`else`, not spuriously bounds-check the `int16`-sized "
                  "literal against the bound `int8`:\n") +
          analyzed.diagnostics);
}

auto test_accepts_static_if_chain_with_trailing_static_assert() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_static_if_chain_with_trailing_static_assert.cn");
  expect_clean(
      analyzed,
      std::string("expected a trailing `static assert false` after a "
                  "chain of independent `static if n == \"...\": return "
                  "...` statements (`std.limits.max`'s shape) to never be "
                  "judged reachable — neither in the un-instantiated "
                  "template pass (where `T` is still abstract, so no "
                  "`static if` can be folded) nor in `max_of[int8]`'s own "
                  "instantiation (where the first `static if` resolves "
                  "and returns, leaving the assert an unreachable sibling "
                  "statement):\n") +
          analyzed.diagnostics);
}

auto test_accepts_static_assert_compares_variant_payloads() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_static_assert_compares_variant_payloads.cn");
  expect_clean(analyzed,
               std::string("expected `@other(\"bsd\") == @other(\"bsd\")` to "
                           "compare equal, differing payloads/tags to compare "
                           "unequal, all at compile time:\n") +
                   analyzed.diagnostics);
}

auto test_reports_integer_literal_overflow() -> void {
  const auto analyzed =
      analyze_test_data_file("report_integer_literal_overflow.cn");
  expect(analyzed.error_count > 0, "expected literal overflow to fail");
  expect_diagnostic(analyzed, "integer literal `300` does not fit in `uint8`",
                    "expected literal-fit diagnostic");
}

auto test_reports_conversion_literal_overflow() -> void {
  const auto analyzed =
      analyze_test_data_file("report_conversion_literal_overflow.cn");
  expect(analyzed.error_count > 0,
         "expected `uint8(256)` to fail: the literal takes the conversion's "
         "target type");
  expect_diagnostic(analyzed, "integer literal `256` does not fit in `uint8`",
                    "expected the literal to be range-checked against the "
                    "conversion's target, not the `int32` default");
  expect_diagnostic(analyzed, "integer literal `300` does not fit in `uint8`",
                    "expected a literal inside conversion arithmetic to be "
                    "range-checked against the conversion's target");
}

auto test_accepts_negative_min_integer_literals() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_negative_min_integer_literals.cn");
  expect_clean(analyzed,
               std::string("expected `-128`/`-32768`/`-2147483648`/"
                           "`-9223372036854775808` to type-check directly as "
                           "each width's minimum value:\n") +
                   analyzed.diagnostics);
}

auto test_reports_negated_integer_literal_still_too_large() -> void {
  const auto analyzed = analyze_test_data_file(
      "report_negated_integer_literal_still_too_large.cn");
  expect(analyzed.error_count > 0, "expected `-129` as `int8` to still fail");
  expect_diagnostic(analyzed, "integer literal `-129` does not fit in `int8`",
                    "expected literal-fit diagnostic for a negated literal");
}

auto test_reports_int64_positive_literal_still_too_large() -> void {
  const auto analyzed = analyze_test_data_file(
      "report_int64_positive_literal_still_too_large.cn");
  expect(analyzed.error_count > 0,
         "expected `9223372036854775808` as `int64` (no leading `-`) to "
         "still fail");
  expect_diagnostic(analyzed,
                    "integer literal `9223372036854775808` does not fit in "
                    "`int64`",
                    "expected literal-fit diagnostic for the un-negated "
                    "boundary value");
}

auto test_reports_128_bit_literals_too_large() -> void {
  const auto analyzed =
      analyze_test_data_file("report_int128_literal_too_large.cn");
  expect(analyzed.error_count == 3,
         "expected one literal-fit error per 128-bit literal past its "
         "range:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "integer literal `170141183460469231731687303715884105728` "
                    "does not fit in `int128`",
                    "expected `int128` max + 1 to be rejected");
  expect_diagnostic(analyzed,
                    "integer literal `340282366920938463463374607431768211456` "
                    "does not fit in `uint128`",
                    "expected `uint128` max + 1 to be rejected");
  expect_diagnostic(analyzed,
                    "integer literal "
                    "`-170141183460469231731687303715884105729` does not fit "
                    "in `int128`",
                    "expected `int128` min - 1 to be rejected");
}

auto test_accepts_negative_min_literal_through_cast() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_negative_min_literal_through_cast.cn");
  expect_clean(
      analyzed,
      std::string("expected `-2147483648 as int32` and "
                  "`-9223372036854775808 as int64` to type-check: `as` "
                  "binds tighter than unary `-`, so the cast's operand "
                  "must see its target width, not default to `int32`:\n") +
          analyzed.diagnostics);
}

auto test_accepts_wide_literal_in_generic_return() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_wide_literal_in_generic_return.cn");
  expect_clean(
      analyzed,
      std::string("expected a wide literal return (`int64::min`) inside a "
                  "`def f[T]() -> T` to type-check: the template pass "
                  "checks the body with `T` still unbound and must not "
                  "bounds-check the literal against a hardcoded `int32` "
                  "fallback:\n") +
          analyzed.diagnostics);
}

auto test_reports_generic_return_literal_overflow() -> void {
  const auto analyzed =
      analyze_test_data_file("report_generic_return_literal_overflow.cn");
  expect(analyzed.error_count == 1,
         "expected `-9223372036854775808 as T` under `T: numeric` to be one "
         "error, at the definition");
  expect_diagnostic(
      analyzed,
      "the literal `-9223372036854775808` cannot be a `T` when `T` is `usize`",
      "expected the literal to be checked against every type `T: numeric` "
      "admits, and the first it does not fit to be named — at the "
      "definition, not from an instance");
}

auto test_reports_mixed_numeric_types() -> void {
  const auto analyzed = analyze_test_data_file("report_mixed_numeric_types.cn");
  expect(analyzed.error_count > 0, "expected mixed numerics to fail");
  expect_diagnostic(analyzed, "mismatched numeric types `int32` and `float64`",
                    "expected mixed-numeric diagnostic");
}

/// `x += y` is `x = x + y`, so `y` must have `x`'s numeric type. It used
/// to pass the checker and reach LLVM as an `int64` add of an `int32`.
auto test_reports_compound_assign_mixed_numeric_types() -> void {
  const auto analyzed =
      analyze_test_data_file("report_compound_assign_mixed_numeric_types.cn");
  expect(analyzed.error_count == 1,
         "expected `total += k` with `int64` and `int32` to be one error");
  expect_diagnostic(analyzed, "type mismatch: expected `int64`, found `int32`",
                    "expected the compound assignment's value to be checked "
                    "against its target's type");
}

/// `bool`/`char` have the comparisons primitively but no arithmetic: `+` on
/// them is the user's mistake, reported by the checker — not a value-less
/// node left for lowering to call a gap in the compiler.
auto test_reports_non_numeric_builtin_arithmetic() -> void {
  struct arithmetic_case {
    std::string_view file;
    std::string_view message;
  };
  const auto cases = std::vector<arithmetic_case>{
      {"report_bool_arithmetic.cn",
       "operator `+` requires numeric operands, found `bool`"},
      {"report_char_arithmetic.cn",
       "operator `*` requires numeric operands, found `char`"},
      // `double`'s `x + x` gives it an `add` bound (chapter 4, "Bounds of
      // implicit generics"), so `double(true)` is reported at the call.
      {"report_bool_arithmetic_deferred.cn",
       "`bool` does not satisfy `add`, which `double` needs for `+`"},
      // Operand is an open leaf, settled by a later statement
      // (`defer_open_arithmetic`).
      {"report_bool_arithmetic_settled_later.cn",
       "operator `+` requires numeric operands, found `bool`"},
  };
  for (const auto &item : cases) {
    const auto analyzed = analyze_test_data_file(item.file);
    const auto context = std::string(item.file);
    expect(analyzed.error_count == 1,
           "expected exactly one error for " + context);
    expect_diagnostic(analyzed, item.message,
                      "expected a non-numeric operand diagnostic for " +
                          context);
  }
}

auto test_reports_non_bool_condition() -> void {
  const auto analyzed = analyze_test_data_file("report_non_bool_condition.cn");
  expect(analyzed.error_count > 0, "expected non-bool condition to fail");
  expect_diagnostic(analyzed, "must be `bool`, found `int32`",
                    "expected bool-condition diagnostic");
}

auto test_reports_assignment_to_immutable() -> void {
  const auto analyzed =
      analyze_test_data_file("report_assignment_to_immutable.cn");
  expect(analyzed.error_count > 0, "expected immutable assignment to fail");
  expect_diagnostic(analyzed, "cannot assign to immutable binding `count`",
                    "expected immutable-assignment diagnostic");
  const auto names =
      analyze_test_data_file("report_assignment_to_pattern_names.cn");
  expect(names.error_count == 3,
         "expected no name in a pattern to be assigned:\n" + names.diagnostics);
  expect_diagnostic(names, "`n` is a copy of part of a value",
                    "expected the copy behind a `&` to be explained");
  expect_diagnostic(names, "Bind it as `mut a` in the pattern",
                    "expected a part of an owned value not to be called shared");
  expect_diagnostic(names, "cannot assign to immutable binding `p`",
                    "expected a name to keep the reference it holds");
  const auto self =
      analyze_test_data_file("report_assignment_to_scalar_self.cn");
  expect(self.error_count == 2,
         "expected `self` of a `mut self` method on a scalar not to be "
         "assigned:\n" +
             self.diagnostics);
  expect_diagnostic(self, "Write `*self` to change the value it points to",
                    "expected the way to change a scalar `self`");
}

auto test_reports_let_element_write() -> void {
  const auto analyzed = analyze_test_data_file("report_let_element_write.cn");
  expect(analyzed.error_count == 3,
         std::format("expected 3 errors for element writes to immutable "
                     "bindings, got {}:\n{}",
                     analyzed.error_count, analyzed.diagnostics));
  expect_diagnostic(analyzed, "cannot mutate `xs` — it is bound with `let`",
                    "expected `xs[0] = 4` on a `let` list to be rejected");
  expect_diagnostic(analyzed, "cannot mutate `a` — it is bound with `let`",
                    "expected an element write to a destructured `let` to "
                    "be rejected");
  expect_diagnostic(analyzed, "cannot mutate `xs` — it is bound by a pattern",
                    "expected an element write to an `if let` binding to be "
                    "rejected");
}

auto test_accepts_let_mut_reassignment() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_let_mut_reassignment.cn");
  expect_clean(analyzed, "expected `let mut` to allow reassignment");
}

auto test_reports_return_type_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_return_type_mismatch.cn");
  expect(analyzed.error_count > 0, "expected return mismatch to fail");
  expect_diagnostic(analyzed, "return type mismatch: expected `str`",
                    "expected return-mismatch diagnostic");
}

auto test_reports_call_argument_problems() -> void {
  const auto analyzed =
      analyze_test_data_file("report_call_argument_problems.cn");
  expect(analyzed.error_count > 0, "expected call problems to fail");
  expect_diagnostic(analyzed, "too many arguments to `greet`",
                    "expected arity diagnostic");
  expect_diagnostic(analyzed, "unknown named argument `volume`",
                    "expected named-argument diagnostic");
  expect_diagnostic(analyzed, "missing argument `name`",
                    "expected missing-argument diagnostic");
  expect_diagnostic(analyzed, "expected `str`, found `int32`",
                    "expected argument type diagnostic");
}

auto test_reports_struct_literal_problems() -> void {
  const auto analyzed =
      analyze_test_data_file("report_struct_literal_problems.cn");
  expect(analyzed.error_count > 0, "expected struct literal problems to fail");
  expect_diagnostic(analyzed, "unknown field `z` in struct literal for `point`",
                    "expected unknown-field diagnostic");
  expect_diagnostic(analyzed, "missing field `y` in struct literal for `point`",
                    "expected missing-field diagnostic");
}

auto test_reports_unknown_field_and_method() -> void {
  const auto analyzed =
      analyze_test_data_file("report_unknown_field_and_method.cn");
  expect(analyzed.error_count > 0, "expected member problems to fail");
  expect_diagnostic(analyzed, "no field `z` on struct `point`",
                    "expected unknown-field diagnostic");
  expect_diagnostic(analyzed, "no method `normalize` on type `point`",
                    "expected unknown-method diagnostic");
}

auto test_reports_unknown_field_on_builtin_generic() -> void {
  const auto analyzed =
      analyze_test_data_file("report_unknown_field_on_builtin_generic.cn");
  expect(analyzed.error_count > 0,
         "expected unknown field on option[T] to fail");
  expect_diagnostic(analyzed, "no field `nonsense` on type `option[int32]`",
                    "expected unknown-field diagnostic on a builtin generic");
}

auto test_reports_non_exhaustive_match() -> void {
  const auto analyzed =
      analyze_test_data_file("report_non_exhaustive_match.cn");
  expect(analyzed.error_count > 0, "expected non-exhaustive match to fail");
  expect_diagnostic(analyzed,
                    "non-exhaustive match on `shape`: `@rect`, `@point` not "
                    "covered",
                    "expected exhaustiveness diagnostic");
}

// The coverage check looks inside tuples, structs, payloads and fixed
// arrays, and names one uncovered value (todo 108). Each function of the
// fixture leaves exactly one value uncovered, so the error count is exact.
auto test_reports_nested_match_not_covered() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_nested_match_not_covered.cn");
  const auto expected = std::vector<std::string_view>{
      "non-exhaustive match on `(bool, bool)`: `(true, false)` not covered",
      "non-exhaustive match on `option[bool]`: `@some(false)` not covered",
      "non-exhaustive match on `flags`: `{ left: false, right: false, .. }` "
      "not covered",
      "non-exhaustive match on `option[shape]`: `@some(@circle(false))` not "
      "covered",
      "non-exhaustive match on `(int32, bool)`: `(_, false)` not covered",
      "in `(_, false)`, each `_` stands for a value of that part that no arm "
      "covers",
      "non-exhaustive match on `array[bool, 2]`: `[false, true]` not covered",
      "non-exhaustive match on `(bool, bool)`: `(false, false)` not covered",
      "help: Add an arm for `(true, false)`, or a final `_ => ...` arm.",
  };
  for (const auto needle : expected) {
    expect_diagnostic(analyzed, needle,
                      "expected the coverage check to name the uncovered "
                      "value inside the pattern");
  }
  if (analyzed.error_count != 7) {
    std::cerr << analyzed.diagnostics << '\n';
    fail(std::format("expected exactly one error per match (7), got {}",
                     analyzed.error_count));
  }
}

// A parameter written as a pattern needs a type, since nothing infers one
// from the pattern's shape (todo 120). A lambda needs one where nothing it
// is used for gives it.
auto test_reports_untyped_pattern_parameters() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_untyped_pattern_parameters.cn");
  const auto expected = std::vector<std::string_view>{
      "a parameter written as a pattern needs a type",
      "a parameter written as `_` needs a type",
      "help: Write the type after the pattern, as in `(a, b): (int32, "
      "int32)`. Only a parameter that is a plain name can leave its type out.",
      "as in `{x, y}: point`.",
      "as in `[a, b]: array[int32, 2]`.",
      "as in `@some(x): option[int32]`.",
      "as in `_: int32`.",
      "as in `(a, b): (int32, int32)`, or pass the lambda where a function "
      "type is expected.",
      "reject_untyped_pattern_parameters.cn:8:14",
      "reject_untyped_pattern_parameters.cn:11:15",
      "reject_untyped_pattern_parameters.cn:14:14",
      "reject_untyped_pattern_parameters.cn:17:16",
      "reject_untyped_pattern_parameters.cn:20:17",
      "reject_untyped_pattern_parameters.cn:23:14",
      "reject_untyped_pattern_parameters.cn:26:18",
      "reject_untyped_pattern_parameters.cn:30:26",
      "reject_untyped_pattern_parameters.cn:34:23",
      "reject_untyped_pattern_parameters.cn:38:21",
      "reject_untyped_pattern_parameters.cn:42:16",
      "reject_untyped_pattern_parameters.cn:43:16",
  };
  for (const auto needle : expected) {
    expect_diagnostic(analyzed, needle,
                      "expected the untyped pattern parameter to be reported");
  }
  if (analyzed.error_count != 12) {
    std::cerr << analyzed.diagnostics << '\n';
    fail(std::format("expected exactly one error per parameter (12), got {}",
                     analyzed.error_count));
  }
}

// A lambda parameter that neither the lambda's body nor its uses give a type
// is reported at the parameter (todo 123).
auto test_reports_untyped_lambda_parameters() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_untyped_lambda_parameters.cn");
  const auto expected = std::vector<std::string_view>{
      "cannot tell the type of `x`",
      "nothing says what type this parameter has",
      "help: Write its type, as in `(x: int32) => ...`, or pass the lambda "
      "where a function type is expected.",
      "the lambda's body needs this type, and nothing before it says what it "
      "is",
      "cannot tell what this call returns",
      "undefined name `nope`",
      "missing argument `#2` in call to `f`",
      "reject_untyped_lambda_parameters.cn:12:15",
      "reject_untyped_lambda_parameters.cn:13:17",
      "reject_untyped_lambda_parameters.cn:14:19",
      "reject_untyped_lambda_parameters.cn:15:16",
      "reject_untyped_lambda_parameters.cn:16:19",
      "reject_untyped_lambda_parameters.cn:17:18",
      "reject_untyped_lambda_parameters.cn:18:18",
      "reject_untyped_lambda_parameters.cn:19:17",
      "reject_untyped_lambda_parameters.cn:20:21",
      "reject_untyped_lambda_parameters.cn:21:25",
      "reject_untyped_lambda_parameters.cn:23:15",
      "reject_untyped_lambda_parameters.cn:23:35",
  };
  for (const auto needle : expected) {
    expect_diagnostic(analyzed, needle,
                      "expected the untyped lambda parameter to be reported");
  }
  // Twelve for the types, one for `nope`, and one for the missing argument.
  if (analyzed.error_count != 14) {
    std::cerr << analyzed.diagnostics << '\n';
    fail(std::format("expected exactly one error per mistake (14), got {}",
                     analyzed.error_count));
  }
}

// A call of what a tuple's element, a struct's field or an array's element
// holds is checked as any call of a value is (todo 127).
auto test_reports_calls_of_stored_values() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_call_of_stored_value.cn");
  const auto at = [](std::string_view place) -> std::string {
    return std::format("reject_call_of_stored_value.cn:{}\n", place);
  };
  const auto expected = std::vector<std::string>{
      "`t.0` is not callable",
      "tuple `(int32, int32)` has no element at position 5",
      "no field `x` on tuple `(int32, int32)`",
      "`p.x` is not callable",
      "no field `0` on struct `point`",
      "this value is not callable",
      "too many arguments to `t.0`: expected 1, found 2",
      "`t.0` is a function value, so its arguments are positional",
      "type mismatch: expected `int32`, found `str`",
      "cannot index a value of type `fn(int32) -> int32`",
      "it takes no type arguments in brackets",
      "this is a type, and an index is a value",
      "an index is one value, and these brackets hold 2",
      "cannot index a value of type `(fn(int32) -> int32, int32)`",
      "`int32` is a type, not a value",
      "`n` is not callable",
      at("16:5"), at("17:5"), at("18:5"), at("19:5"),
      at("20:5"), at("21:5"), at("22:5"), at("25:12"),
      at("26:9"), at("27:9"), at("30:5"), at("31:5"),
      at("32:10"), at("33:5"), at("34:5"), at("35:12"),
      at("39:5"),
  };
  for (const auto &needle : expected) {
    expect_diagnostic(analyzed, needle,
                      "expected the call of a stored value to be reported");
  }
  if (analyzed.error_count != 17) {
    std::cerr << analyzed.diagnostics << '\n';
    fail(std::format("expected exactly one error per mistake (17), got {}",
                     analyzed.error_count));
  }
}

// A pattern in a parameter, a loop head or a `let` without `else` must match
// every value of its type (todo 121).
auto test_reports_refutable_patterns() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_refutable_patterns.cn");
  const auto at = [](std::string_view place) -> std::string {
    return std::format("reject_refutable_patterns.cn:{}", place);
  };
  const auto expected = std::vector<std::string>{
      "every value of `int32`: `1` is not matched",
      "every value of `option[int32]`: `@none` is not matched",
      "every value of `(int32, bool)`: `(_, false)` is not matched",
      "every value of `shape`: `@circle(0)` is not matched",
      "every value of `(option[T], int32)`: `(@none, _)` is not matched",
      "every value of `result[int32, str]`: `@err(_)` is not matched",
      "every value of `point`: `{ y: @none, .. }` is not matched",
      "every value of `option[int32]`: `@some(_)` is not matched",
      "a `list[int32]` can have any length",
      "array pattern has 2 elements, but `array[int32, 3]` has 3",
      "this pattern does not match every value of `str`\n",
      "a parameter's pattern must match every argument",
      "a `for` head must match every element",
      "a `let` without `else` must match every value",
      "take its value apart in the body with `match` or `if let`.",
      "take it apart in the loop's body with `if let` or `match`.",
      "take it apart after the `=>` with `match`.",
      "Add an `else:` block that leaves",
      "the literal `0` matches a number, but this value is a `str`",
      "this loop binds 2 names, but `int32` is not a tuple",
      at("12:13"),
      at("15:13"),
      at("18:12"),
      at("21:12"),
      at("24:17"),
      at("27:20"),
      at("33:19"),
      at("37:20"),
      at("43:14"),
      at("44:43"),
      at("48:9"),
      at("50:9"),
      at("52:18"),
      at("57:9"),
      at("58:9"),
      at("59:9"),
      at("60:9"),
      at("61:9"),
      at("62:9"),
      at("63:9"),
      at("64:9"),
      at("70:9"),
      at("71:9"),
      at("73:9"),
      at("78:9"),
      at("79:18"),
      "non-exhaustive match on `list[int32]`",
  };
  for (const auto &needle : expected) {
    expect_diagnostic(analyzed, needle,
                      "expected the refutable pattern to be reported");
  }
  if (analyzed.error_count != 26) {
    std::cerr << analyzed.diagnostics << '\n';
    fail(std::format("expected exactly one error per pattern (26), got {}",
                     analyzed.error_count));
  }
}

// Checks that `file` has each diagnostic of `expected`, a message and the
// place it is reported at, and no other error.
auto expect_exact_errors(
    const std::string &file,
    const std::vector<std::pair<std::string_view, std::string_view>> &expected)
    -> void {
  const auto analyzed = analyze_test_data_file(file);
  for (const auto &[message, place] : expected) {
    // The place is on the line after the message.
    const auto needle = std::format("error: {}\n  --> ", message);
    auto found = false;
    for (auto at = analyzed.diagnostics.find(needle);
         at != std::string::npos && !found;
         at = analyzed.diagnostics.find(needle, at + 1)) {
      const auto start = at + needle.size();
      const auto line = analyzed.diagnostics.substr(
          start, analyzed.diagnostics.find('\n', start) - start);
      found = line.ends_with(std::format("{}:{}", file, place));
    }
    if (!found) {
      std::cerr << analyzed.diagnostics << '\n';
      fail(std::format("expected `{}` at {}:{}", message, file, place));
    }
  }
  if (static_cast<std::size_t>(analyzed.error_count) != expected.size()) {
    std::cerr << analyzed.diagnostics << '\n';
    fail(
        std::format("expected exactly one error per mistake ({}) in {}, got {}",
                    expected.size(), file, analyzed.error_count));
  }
}

// A pattern of a shape its value does not have is reported once, wherever a
// pattern can stand (todo 126).
auto test_reports_wrong_pattern_shapes() -> void {
  expect_exact_errors(
      "reject_wrong_pattern_shapes.cn",
      {
          {"a tuple pattern matches a tuple, but this value is a `point`",
           "12:13"},
          {"the pattern `@some` matches a variant of a sum type, but this "
           "value is a `int32`",
           "15:12"},
          {"no field `zz` on struct `point`", "18:15"},
          {"array pattern has 2 elements, but `array[int32, 3]` has 3",
           "18:27"},
          {"a tuple pattern matches a tuple, but this value is a `unit`",
           "21:13"},
          {"a struct pattern matches a struct, but this value is a `T`",
           "24:20"},
          {"an array pattern matches an array, a list or a slice, but this "
           "value is a `T`",
           "24:31"},
          {"a tuple pattern matches a tuple, but this value is a `option[T]`",
           "24:39"},
          {"the pattern `@some` matches a variant of a sum type, but this "
           "value is a `F[A]`",
           "29:9"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "35:19"},
          {"unknown variant `@ok` for `option[int32]`", "39:20"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "45:14"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "47:29"},
          {"the pattern `@some` matches a variant of a sum type, but this "
           "value is a `int32`",
           "46:14"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "51:9"},
          {"no field `w` on struct `point`", "53:13"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "55:12"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "57:18"},
          {"the pattern `@some` matches a variant of a sum type, but this "
           "value is a `point`",
           "58:18"},
          {"a tuple pattern matches a tuple, but this value is a `point`",
           "62:9"},
          {"a struct pattern matches a struct, but this value is a `int32`",
           "63:9"},
          {"an array pattern matches an array, a list or a slice, but this "
           "value is a `point`",
           "64:9"},
          {"the pattern `@some` matches a variant of a sum type, but this "
           "value is a `int32`",
           "65:9"},
          {"the literal `\"a\"` matches a `str`, but this value is a `int32`",
           "66:9"},
          {"a range pattern matches a number or a `char`, but this value is a "
           "`str`",
           "67:9"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "68:10"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "69:9"},
          {"a `&` pattern matches a reference, but this value is a `point`",
           "71:9"},
      });
  expect_exact_errors(
      "reject_wrong_shape_branches.cn",
      {
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "13:12"},
          {"unknown variant `@cicle` for sum type `shape`", "15:12"},
          {"variant `@some` carries 1 value, but the pattern destructures 0",
           "17:12"},
          {"variant `@none` carries 0 values, but the pattern destructures 1",
           "19:12"},
          {"a struct pattern matches a struct, but this value is a "
           "`option[int32]`",
           "21:15"},
          {"an array pattern matches an array, a list or a slice, but this "
           "value is a `option[int32]`",
           "23:19"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "27:15"},
          {"a struct pattern matches a struct, but this value is a `int32`",
           "28:15"},
          {"an array pattern matches an array, a list or a slice, but this "
           "value is a `int32`",
           "29:15"},
          {"the literal `\"s\"` matches a `str`, but this value is a `int32`",
           "30:15"},
          {"the literal `'c'` matches a `char`, but this value is a `int32`",
           "30:21"},
          {"the pattern `@some` matches a variant of a sum type, but this "
           "value is a `int32`",
           "31:15"},
          {"variant `@rect` carries 2 values, but the pattern destructures 1",
           "33:9"},
          {"the literal `true` matches a `bool`, but this value is a `int32`",
           "34:17"},
          {"unknown variant `@none` for sum type `shape`", "35:10"},
          {"the literal `1.5` matches a floating-point number, but this value "
           "is a `int32`",
           "37:13"},
          {"the literal `'a'` matches a `char`, but this value is a `int32`",
           "37:21"},
          {"no field `xx` on struct `point`", "38:10"},
          {"a struct pattern matches a struct, but this value is a "
           "`option[int32]`",
           "40:10"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "40:15"},
          {"the literal `\"a\"` matches a `str`, but this value is a `string`",
           "42:9"},
          {"the pattern `@some` matches a variant of a sum type, but this "
           "value is a `int32`",
           "44:9"},
          {"the pattern `@some` matches a variant of a sum type, but this "
           "value is a `never`",
           "46:9"},
      });
  expect_exact_errors(
      "reject_late_pattern_shapes.cn",
      {
          {"a `&` pattern matches a reference, but this value is a `point`",
           "28:15"},
          {"type mismatch: expected `str`, found `int32`", "41:22"},
          {"type mismatch: this part of the pattern is used as a `int32`, but "
           "the value has a `str` there",
           "44:22"},
          {"a tuple pattern matches a tuple, but this value is a `int32`",
           "10:18"},
          {"a struct pattern matches a struct, but this value is a `int32`",
           "14:9"},
          {"this pattern does not match every value of `option[int32]`: "
           "`@none` is not matched",
           "18:9"},
          {"non-exhaustive match on `option[(bool, int32)]`: `@some((false, "
           "_))` not covered",
           "22:11"},
          {"this loop binds 2 names, but `int32` is not a tuple", "32:9"},
          {"the pattern `@some` matches a variant of a sum type, but this "
           "value is a `int32`",
           "51:9"},
          {"a tuple pattern matches a tuple, but this value is a "
           "`option[int32]`",
           "55:9"},
      });
  const auto help = analyze_test_data_file("reject_wrong_shape_branches.cn");
  for (const auto needle : std::vector<std::string_view>{
           "help: A pattern for a `int32` looks like `0`. A plain name matches "
           "any value.",
           "help: A pattern for a `option[int32]` looks like `@some(a)`.",
           "help: did you mean `@circle`?",
           "help: Write `@rect(a, b)`. Use `_` for a value you do not need.",
           "help: The fields of `point` are `x`, `y`.",
           "help: Match the text the `string` holds, which `.as_str()` lends.",
       }) {
    expect_diagnostic(help, needle, "expected the help to show a fix");
  }
  // A pattern that may fail is no fix where there is no other branch.
  expect(analyze_test_data_file("reject_wrong_pattern_shapes.cn")
                 .diagnostics.find("looks like `@some") == std::string::npos,
         "expected no refutable pattern to be suggested for a parameter");
}

// An operation on a value whose type is open, abstract or missing is reported
// once, at the operation, when the type is known. None reaches a later stage.
auto test_reports_open_type_mistakes() -> void {
  expect_exact_errors(
      "reject_open_type_mistakes.cn",
      {
          {"an `if` condition must be `bool`, found `int32`", "10:8"},
          {"`not` requires a `bool` operand, found `int32`", "15:12"},
          {"type mismatch: expected `int32`, found `str`", "19:10"},
          {"no field `zz` on struct `point`", "24:19"},
          {"cannot index a value of type `int32`", "30:21"},
          {"cannot iterate over a value of type `int32`", "36:18"},
          {"type mismatch: expected `bool`, found `str`", "45:15"},
          {"cannot iterate over a value of type `point`", "48:14"},
          {"cannot iterate over a value of type `point`", "52:24"},
          {"no field `zz` on `T`", "55:13"},
          {"cannot index a value of type `T`", "59:13"},
          {"cannot dereference a value of type `T`", "65:16"},
          {"trait `index` has no method `try_from`", "69:13"},
          {"module `inner` has no `nope`", "76:12"},
          {"module `inner` has no `yess`", "79:13"},
          {"operator `&` requires integer operands, found `str`", "84:17"},
          {"cannot index `list[int32]` with `str`", "90:20"},
      });
}

// Programs the language does not allow and only the checker can name: each is
// reported where the mistake is, and none is left for a later stage.
auto test_reports_illegal_programs() -> void {
  expect_exact_errors(
      "reject_illegal_programs.cn",
      {
          {"a default value cannot name the parameter `a`", "8:50"},
          {"`await` outside an `async` function", "12:5"},
          {"`gpu` is not a context a task can run on", "16:21"},
          {"`await` waits for a task, and this is not one", "19:18"},
          {"a variant's values are positional", "22:20"},
          {"`y` is not bound by every alternative of this pattern", "26:9"},
          {"`a` has a different type in two alternatives of this pattern",
           "30:23"},
          {"`a` is bound twice in one pattern", "33:13"},
          {"`as` cannot convert `pt` to `str`", "37:13"},
          {"`as` cannot convert `int32` to `str`", "38:13"},
          {"`as` cannot convert `int32` to `list[int32]`", "39:13"},
          {"operator `&` needs two operands of one type, found `int32` and "
           "`int64`",
           "42:12"},
          {"cannot index `array[int32, 3]` with `range[int32]`", "45:19"},
          {"cannot index `array[int32, 3]` with `int32`", "46:15"},
          {"operator `==` is not defined for `fn() -> int32`", "49:12"},
          {"a quote exists only while the program is compiled", "52:13"},
      });
}

auto test_accepts_irrefutable_patterns() -> void {
  expect_clean(analyze_test_data_file("accept_irrefutable_patterns.cn"),
               "expected patterns that match every value, and refutable ones "
               "with a branch to take, to check cleanly");
}

auto test_accepts_alternatives_outside_match() -> void {
  expect_clean(analyze_test_data_file("accept_alternatives_outside_match.cn"),
               "expected a `|` pattern in a parameter and a loop");
}

// `&p` matches only a reference, needs a type to match against, and gives
// `p`'s names no way to change what the reference points at (todo 119).
auto test_reports_reference_pattern_problems() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_reference_pattern_problems.cn");
  const auto expected =
      std::vector<std::pair<std::string_view, std::string_view>>{
          {"a `&` pattern matches a reference, but this value is a `int32`",
           "reject_reference_pattern_problems.cn:9:9"},
          {"a `&` pattern matches a reference, but this value is a `T`",
           "reject_reference_pattern_problems.cn:12:21"},
          {"help: Remove the `&`: the pattern after it matches the value "
           "itself.",
           "reject_reference_pattern_problems.cn:17:13"},
          {"a parameter written as a `&` pattern needs a type",
           "reject_reference_pattern_problems.cn:21:13"},
          {"a parameter written as a `&` pattern needs a type",
           "reject_reference_pattern_problems.cn:25:16"},
          {"this name cannot bind the `&int32` behind the `&`",
           "reject_reference_pattern_problems.cn:30:10"},
          {"cannot assign to immutable binding `v`",
           "reject_reference_pattern_problems.cn:33:5"},
          {"help: Bind it as `mut v` in the pattern to allow assignment.",
           "reject_reference_pattern_problems.cn:33:5"},
          {"cannot assign to immutable binding `xs`",
           "reject_reference_pattern_problems.cn:36:5"},
          {"help: A name below a `&` pattern only reads what the reference "
           "points at.",
           "reject_reference_pattern_problems.cn:36:5"},
          {"`mut xs` cannot name a `list[int32]` behind a reference",
           "reject_reference_pattern_problems.cn:38:15"},
      };
  for (const auto &[message, place] : expected) {
    expect_diagnostic(analyzed, message,
                      "expected the reference pattern to be reported");
    expect_diagnostic(analyzed, place,
                      "expected the report to point at the pattern or write");
  }
  if (analyzed.error_count != 9) {
    std::cerr << analyzed.diagnostics << '\n';
    fail(std::format("expected exactly nine errors, got {}",
                     analyzed.error_count));
  }
}

auto test_accepts_nested_match_covered() -> void {
  expect_clean(analyze_test_data_file("accept_nested_match_covered.cn"),
               "expected matches covered through nested patterns, or-patterns "
               "and wildcards to check cleanly");
}

// A block's bounds are checked at a call of its method, with the block's
// parameters solved from the receiver, the target, or a template's own
// parameters; an impl block's `where` clause too (todo 106).
auto test_reports_block_bound_at_call() -> void {
  const auto analyzed = analyze_test_data_file("reject_block_bound_at_call.cn");
  const auto expected = std::vector<std::pair<std::string_view,
                                              std::string_view>>{
      {"`get` needs `T: copy`, and `list[int32]` does not satisfy it",
       "reject_block_bound_at_call.cn:34:14"},
      {"`make` needs `T: copy`, and `list[int32]` does not satisfy it",
       "reject_block_bound_at_call.cn:38:13"},
      {"`get` needs `T: copy`, and nothing says this function's `U` is one",
       "reject_block_bound_at_call.cn:42:12"},
      {"`make` needs `T: copy`, and nothing says this function's `U` is one",
       "reject_block_bound_at_call.cn:45:12"},
      {"`apply` needs `T: copy`, and `list[int32]` does not satisfy it",
       "reject_block_bound_at_call.cn:49:12"},
      {"`size` needs `T: copy`, and `list[int32]` does not satisfy it",
       "reject_block_bound_at_call.cn:53:12"},
      {"`doubled` needs `T: copy`, and `list[int32]` does not satisfy it",
       "reject_block_bound_at_call.cn:57:12"},
  };
  for (const auto &[message, where] : expected) {
    expect_diagnostic(analyzed, message,
                      "expected a call to a method of a bounded block to be "
                      "checked against the block's bounds");
    expect_diagnostic(analyzed, where,
                      "expected the block's bound to be reported at the call");
  }
  expect_diagnostic(analyzed,
                    "`get` comes from a block that puts this bound on its `T`",
                    "expected a note pointing at the block's bound");
  if (analyzed.error_count != expected.size()) {
    std::cerr << analyzed.diagnostics << '\n';
    fail(std::format("expected exactly {} errors, got {}", expected.size(),
                     analyzed.error_count));
  }
}

auto test_accepts_block_bound_at_call() -> void {
  expect_clean(analyze_test_data_file("accept_block_bound_at_call.cn"),
               "expected calls whose receivers meet a block's bounds to check "
               "cleanly");
}

auto test_reports_unknown_variant_in_pattern() -> void {
  const auto analyzed =
      analyze_test_data_file("report_unknown_variant_in_pattern.cn");
  expect(analyzed.error_count > 0, "expected unknown variant to fail");
  expect_diagnostic(analyzed, "unknown variant `@square` for sum type `shape`",
                    "expected unknown-variant diagnostic");
}

auto test_reports_bare_variant_spelling() -> void {
  const auto analyzed =
      analyze_test_data_file("report_bare_variant_spelling.cn");
  expect(analyzed.error_count >= 4, "expected each bare variant to fail");
  expect_diagnostic(analyzed, "variant `some` must be written `@some`",
                    "expected bare `some(...)` diagnostic");
  expect_diagnostic(analyzed, "variant `none` must be written `@none`",
                    "expected bare `none` diagnostic");
  expect_diagnostic(analyzed, "variant `circle` must be written `@circle`",
                    "expected bare user-variant call diagnostic");
  expect_diagnostic(analyzed, "variant `point` must be written `@point`",
                    "expected bare user-variant value diagnostic");
}

auto test_reports_try_in_plain_function() -> void {
  const auto analyzed =
      analyze_test_data_file("report_try_in_plain_function.cn");
  expect(analyzed.error_count > 0, "expected `?` misuse to fail");
  expect_diagnostic(analyzed,
                    "cannot use `?` in a function that returns `int32`",
                    "expected try-propagation diagnostic");
}

auto test_reports_try_with_no_from_conversion() -> void {
  const auto analyzed =
      analyze_test_data_file("report_try_no_from_conversion.cn");
  expect(analyzed.error_count > 0,
         "expected `?` with no `impl from[...]` to fail");
  expect_diagnostic(analyzed,
                    "cannot propagate `parse_error` with `?` in a function "
                    "that returns a `result` whose error type is `app_error`",
                    "expected missing-from-conversion diagnostic");
}

auto test_reports_unannotated_pub_function() -> void {
  const auto analyzed =
      analyze_test_data_file("report_unannotated_pub_function.cn");
  expect(analyzed.error_count > 0, "expected unannotated pub fn to fail");
  expect_diagnostic(analyzed,
                    "public function `run` must annotate its parameters and "
                    "return type",
                    "expected pub-annotation diagnostic");
}

auto test_reports_duplicate_trait_impl() -> void {
  const auto analyzed =
      analyze_test_data_file("report_duplicate_trait_impl.cn");
  expect(analyzed.error_count > 0, "expected duplicate impl to fail");
  expect_diagnostic(analyzed,
                    "duplicate implementation of trait `show2` for `point`",
                    "expected coherence diagnostic");
}

auto test_reports_incomplete_trait_impl() -> void {
  const auto analyzed =
      analyze_test_data_file("report_incomplete_trait_impl.cn");
  expect(analyzed.error_count > 0, "expected incomplete impl to fail");
  expect_diagnostic(analyzed,
                    "implementation of trait `shape2` for `point` is missing "
                    "method `name`",
                    "expected missing-method diagnostic");
  expect_diagnostic(analyzed, "`extra` is not a member of trait `shape2`",
                    "expected extra-method diagnostic");
}

// An impl method reached through its trait receives what the trait declares.
// A by-value `other` where the trait says `&self` would drop a value the
// caller still owns.
auto test_reports_impl_signature_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_impl_signature_mismatch.cn");
  expect(analyzed.error_count == 4,
         std::format("expected four signature mismatches, got {}",
                     analyzed.error_count));
  expect_diagnostic(analyzed,
                    "parameter `other` of `same` has type `point`, but trait "
                    "`same` declares it as `&point`",
                    "expected by-value-vs-reference diagnostic");
  expect_diagnostic(analyzed,
                    "method `grow` takes `self`, but trait `grow` declares it "
                    "with `mut self`",
                    "expected receiver-mode diagnostic");
  expect_diagnostic(analyzed,
                    "method `measure` returns `int32`, but trait `measure` "
                    "declares it to return `float64`",
                    "expected return-type diagnostic");
  expect_diagnostic(analyzed,
                    "parameter `value` of `take` has type `int32`, but trait "
                    "`take` declares it as `int64`",
                    "expected the trait argument to be substituted");
}

auto test_accepts_impl_signature_match() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_impl_signature_match.cn");
  expect_clean(analyzed,
               "expected impl methods matching their trait to typecheck");
}

auto test_accepts_drop_impl() -> void {
  const auto analyzed = analyze_test_data_file("accept_drop_impl.cn");
  expect_clean(analyzed,
               "expected a well-formed `impl drop for T` to typecheck");
}

auto test_reports_duplicate_drop_impl() -> void {
  const auto analyzed = analyze_test_data_file("report_duplicate_drop_impl.cn");
  expect(analyzed.error_count > 0, "expected duplicate drop impl to fail");
  expect_diagnostic(analyzed,
                    "duplicate implementation of trait `drop` for `resource`",
                    "expected coherence diagnostic");
}

auto test_reports_incomplete_drop_impl() -> void {
  const auto analyzed =
      analyze_test_data_file("report_incomplete_drop_impl.cn");
  expect(analyzed.error_count > 0, "expected incomplete drop impl to fail");
  expect_diagnostic(analyzed,
                    "implementation of trait `drop` for `resource` is "
                    "missing method `drop`",
                    "expected missing-method diagnostic");
  expect_diagnostic(analyzed, "`close` is not a member of trait `drop`",
                    "expected extra-method diagnostic");
}

auto test_reports_unsatisfied_trait_requirement() -> void {
  const auto analyzed =
      analyze_test_data_file("report_unsatisfied_trait_requirement.cn");
  expect(analyzed.error_count > 0, "expected unsatisfied requires to fail");
  expect_diagnostic(analyzed,
                    "trait `basic_ord` requires `basic_eq`, but `point` does "
                    "not implement it",
                    "expected requires diagnostic");
}

auto test_reports_unknown_deriving() -> void {
  const auto analyzed = analyze_test_data_file("report_unknown_deriving.cn");
  expect(analyzed.error_count > 0, "expected unknown deriving to fail");
  expect_diagnostic(analyzed, "cannot derive `serialize` for `color`",
                    "expected deriving diagnostic");
}

auto test_reports_impure_contract_call() -> void {
  const auto analyzed =
      analyze_test_data_file("report_impure_contract_call.cn");
  expect(analyzed.error_count > 0, "expected impure contract call to fail");
  expect_diagnostic(analyzed,
                    "contract conditions may only call pure functions",
                    "expected contract-purity diagnostic");
}

auto test_reports_string_interpolation_unsupported_style() -> void {
  const auto analyzed = analyze_test_data_file(
      "report_string_interpolation_unsupported_style.cn");
  expect(analyzed.error_count > 0,
         "expected `str` with `:x` to fail — `str` has no `hex` capability");
  expect_diagnostic(analyzed, "does not support x formatting",
                    "expected an unsupported-format-style diagnostic");
}

auto test_reports_string_interpolation_precision_on_integer_style() -> void {
  const auto analyzed = analyze_test_data_file(
      "report_string_interpolation_precision_on_integer_style.cn");
  expect(analyzed.error_count > 0, "expected `.precision` on `x` to fail");
  expect_diagnostic(analyzed, "`.precision` is not allowed with `x`",
                    "expected a precision-on-integer-style diagnostic");
}

auto test_reports_string_interpolation_bad_dynamic_width() -> void {
  const auto analyzed = analyze_test_data_file(
      "report_string_interpolation_bad_dynamic_width.cn");
  expect(analyzed.error_count > 0,
         "expected a non-usize dynamic width to fail");
  expect_diagnostic(analyzed, "format width must be `usize`, found `str`",
                    "expected a dynamic-width-must-be-usize diagnostic");
}

// ==========================================================================
//  Persisted checker records (check_program)
// ==========================================================================

// ==========================================================================
//  Dependent and refinement types (`spec/dependent-types-design.md`)
// ==========================================================================

auto test_accepts_dependent_length_arithmetic() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_dependent_length_arithmetic.cn");
  expect_clean(analyzed,
               "expected symbolic const-generic arithmetic to check cleanly");
}

auto test_reports_dependent_length_refuted() -> void {
  const auto analyzed =
      analyze_test_data_file("report_dependent_length_refuted.cn");
  expect(analyzed.error_count > 0,
         "expected `head` on an empty vec to be rejected");
  // The diagnostic must explain the *arithmetic*, not just report a mismatch:
  // the whole point is that the reader learns why no `n` could ever work.
  expect_diagnostic(analyzed, "`n + 1` can never equal `0` for `n: usize`",
                    "expected the arithmetic impossibility to be explained");
}

auto test_accepts_proved_refinements() -> void {
  const auto analyzed = analyze_test_data_file("accept_refinement_proved.cn");
  expect_clean(analyzed,
               "expected provable refinement obligations to check cleanly");
}

auto test_reports_unproven_refinement() -> void {
  const auto analyzed = analyze_test_data_file("report_refinement_unproven.cn");
  expect(analyzed.error_count > 0,
         "expected an unprovable refinement obligation to be reported");
  // The failure UX *is* the feature (design doc section 6): name the goal, and
  // give both ways out. A bad message here makes the compiler feel broken
  // rather than conservative, so it is asserted on rather than left to drift.
  expect_diagnostic(analyzed, "cannot prove `y > 0`",
                    "expected the unproven goal to be named in source terms");
  expect_diagnostic(analyzed, "try_from",
                    "expected the runtime-proof escape hatch to be offered");
}

auto test_reports_refuted_refinement() -> void {
  const auto analyzed = analyze_test_data_file("report_refinement_refuted.cn");
  expect(analyzed.error_count > 0,
         "expected refuted refinement obligations to be reported");
  expect_diagnostic(analyzed, "`0 - 3 > 0` is never true here",
                    "expected a refuted narrowing to be reported as refuted, "
                    "not merely unproven");
  expect_diagnostic(analyzed, "`9 < 4` is never true here",
                    "expected an out-of-range refined index to be refuted");
  expect_diagnostic(analyzed, "index out of bounds: `9 < 4` is never true",
                    "expected a provably out-of-bounds index to be rejected");
  expect_diagnostic(analyzed, "`250 <= 100` is never true here",
                    "expected the refuted conjunct, not the first one, to be "
                    "named");
}

auto test_accepts_flow_narrowed_refinement() -> void {
  const auto analyzed = analyze_test_data_file("accept_refinement_flow.cn");
  expect_clean(
      analyzed,
      "expected a path condition to discharge a refinement obligation");
}

auto test_reports_refinement_outside_narrowed_path() -> void {
  const auto analyzed = analyze_test_data_file("report_refinement_flow.cn");
  expect(analyzed.error_count > 0,
         "expected narrowing to be scoped to the region it dominates");
  // In the `else`, the *negation* holds — so this isn't merely unproven, it
  // is refuted, and saying so is more useful than saying "cannot prove".
  expect_diagnostic(analyzed, "`y > 0` is never true here",
                    "expected the `else` branch to refute the predicate");
  // And an assignment must forget what was known: the value the condition
  // was about no longer exists.
  expect_diagnostic(analyzed, "cannot prove `y > 0`",
                    "expected assignment to invalidate a narrowed fact");
}

auto test_reports_refinement_after_dotted_path_write() -> void {
  // A dotted path (`s.a`) is rooted at its binding (`place_origin`), so an
  // assignment to it and a `&mut` of it forget what was known about `s`,
  // as they do for a field expression.
  const auto analyzed =
      analyze_test_data_file("report_refinement_flow_dotted_path.cn");
  expect_diagnostic(analyzed, "cannot prove `s.a > 0`",
                    "expected an assignment through a dotted path to "
                    "invalidate a narrowed fact");
  expect_diagnostic(analyzed, "cannot prove `s.b > 0`",
                    "expected a `&mut` of a dotted path to invalidate a "
                    "narrowed fact");
  // With nothing written, the narrowed fact discharges the obligation, so
  // the two errors above are not just paths that are never narrowed.
  expect(analyzed.diagnostics.find("`t.a > 0`") == std::string::npos,
         "expected a dotted path's narrowed fact to discharge an obligation "
         "when nothing writes it; got:\n" + analyzed.diagnostics);
}

auto test_accepts_proved_contracts() -> void {
  const auto analyzed = analyze_test_data_file("accept_contract_proved.cn");
  expect_clean(
      analyzed,
      "expected provable and unprovable contracts alike to check cleanly");
}

auto test_reports_refuted_precondition() -> void {
  const auto analyzed = analyze_test_data_file("report_contract_refuted.cn");
  expect(analyzed.error_count > 0,
         "expected a statically violated precondition to be a compile error");
  expect_diagnostic(analyzed, "precondition `0 > 0` is never true at this call",
                    "expected a refuted precondition to name the condition");
  expect_diagnostic(analyzed,
                    "precondition `9000 < 4096` is never true at this call",
                    "expected every refuted precondition to be reported");
  // The contract's own message is the best explanation available; use it.
  expect_diagnostic(analyzed, "cannot reserve zero bytes",
                    "expected the contract's message to be surfaced");
}

auto test_reports_return_outside_a_postcondition() -> void {
  const auto analyzed =
      analyze_test_data_file("report_contract_return_misuse.cn");
  expect(analyzed.error_count > 0,
         "expected `return` outside a postcondition to be an error");
  expect_diagnostic(analyzed, "may only appear in a `post` condition",
                    "expected `pre return > 0` to explain that a precondition "
                    "runs before there is a returned value");
  expect_diagnostic(analyzed, "this function returns `unit`",
                    "expected a `post` about a `unit` result to say why it "
                    "can never constrain anything");
}

namespace {

/// The checker's records a test reads, copied out at the end of checking
/// with their types settled (`semantic_options::inspect`), beside what the
/// checker leaves (`output`, whose `types` the ids are in).
struct checked_records {
  cinder::semantic::checker_output output;
  cinder::semantic::type_table &types = output.types;
  std::unordered_map<const cinder::ast::node *, cinder::semantic::type_id>
      node_types;
  std::unordered_map<const cinder::ast::node *, cinder::file_id_type>
      node_files;
  std::unordered_map<const cinder::ast::call_expr *,
                     cinder::semantic::resolved_callee>
      resolved_callees;
  std::unordered_map<const cinder::ast::node *, cinder::semantic::place_record>
      places;
  std::unordered_map<const cinder::ast::array_expr *,
                     cinder::semantic::array_literal_conversion>
      array_literal_conversions;
  std::unordered_map<const cinder::ast::for_stmt *,
                     cinder::semantic::iterator_loop_dispatch>
      for_iterator_dispatches;

  checked_records() = default;
  checked_records(const checked_records &) = delete;
  auto operator=(const checked_records &) -> checked_records & = delete;
  checked_records(checked_records &&) = delete;
  auto operator=(checked_records &&) -> checked_records & = delete;
  ~checked_records() = default;
};

/// Copies every record `into` holds out of the live records, settled.
auto copy_records(checked_records &into)
    -> std::function<void(const cinder::semantic::session_records &)> {
  return [&into](const cinder::semantic::session_records &records) -> void {
    const auto &source = records.source;
    for (const auto &[node, type] : source.node_types) {
      into.node_types.emplace(node, source.settle(type));
    }
    into.node_files = records.node_files;
    const auto copy = [&source](const auto &from, auto &to) -> void {
      for (const auto &[key, record] : from) {
        auto settled = record;
        source.settle_in_place(settled);
        to.emplace(key, std::move(settled));
      }
    };
    copy(source.resolved_callees, into.resolved_callees);
    copy(source.places, into.places);
    copy(source.array_literal_conversions, into.array_literal_conversions);
    copy(source.for_iterator_dispatches, into.for_iterator_dispatches);
  };
}

/// Checks `parsed_modules` as `semantic::check_program` does, keeping the
/// records a test reads.
auto check_keeping_records(
    const std::vector<cinder::semantic::parsed_module> &parsed_modules,
    cinder::diagnostic_bag &diag, std::vector<bool> &file_has_errors)
    -> std::unique_ptr<checked_records> {
  auto records = std::make_unique<checked_records>();
  auto comptime = cinder::comptime_vm::vm_backend{};
  records->output = cinder::semantic::check_program(
      parsed_modules, diag, file_has_errors,
      cinder::semantic::semantic_options{.comptime = &comptime,
                                         .inspect = copy_records(*records)});
  return records;
}

} // namespace

/// A feature the compiler does not build yet is reported by checking, at the
/// construct, in the words of the one list of them (`core::describe`), and
/// what the construct declares is not reported as undefined.
auto test_reports_unbuilt_feature_at_the_construct() -> void {
  const auto expect_unbuilt = [](std::string_view body,
                                 cinder::core::unbuilt feature,
                                 std::string_view at) -> void {
    const auto analyzed = analyze_sources(
        {{.path = "gap.cn", .text = std::format("module gap\n\n{}", body)}});
    const auto text = cinder::core::describe(feature);
    const auto what = std::string(text.what);
    expect(analyzed.error_count == 1,
           "expected one error for " + what + ": " + analyzed.diagnostics);
    expect_diagnostic(analyzed, what + " is not supported yet",
                      "expected the feature named for " + what);
    expect_diagnostic(analyzed, std::format("gap.cn:{}", at),
                      "expected " + what + " reported where it is written");
    expect_diagnostic(analyzed,
                      "this is a gap in the compiler, not a mistake in your "
                      "program",
                      "expected the note that the program is not wrong");
    expect_diagnostic(analyzed, text.help, "expected the help for " + what);
  };
  using enum cinder::core::unbuilt;
  expect_unbuilt("static if 1 == 1:\n"
                 "    static let x: int32 = 3\n",
                 static_if_declaration, "4:5");
  expect_unbuilt("def main() -> int32:\n"
                 "    let x: float128 = 1.0\n"
                 "    return 0\n",
                 float128, "4:12");
}

auto test_check_program_persists_expression_types() -> void {
  // The checker's record of a real expression's type reaches a reader at
  // the end of checking (`semantic_options::inspect`), and settles to the
  // resolved type.
  auto sources = cinder::source_manager{};
  auto diag = cinder::diagnostic_bag{};
  auto file_has_errors = std::vector<bool>{};

  const auto test_data_dir =
      cinder::testing::find_test_data_dir("semantic_check_test");
  const auto text = cinder::testing::load_test_data_file(
      test_data_dir.string(), "check_program_persists_expression_types.cn");
  const auto file_id = sources.add_file("sample.cn", text);
  expect(file_id.has_value(), "expected fixture source to register");
  file_has_errors.resize(static_cast<size_t>(*file_id) + 1, false);

  const auto *file = sources.get(*file_id);
  expect(file != nullptr, "expected registered fixture source");
  auto lexer = cinder::lexer(file->source(), file->id(), diag);
  auto tokens = lexer.tokenize();
  auto parser = cinder::parser(std::move(tokens), file->id(), diag);
  auto ast_file = parser.parse_file();
  expect(diag.error_count() == 0, "expected fixture to parse cleanly");

  const auto parsed_modules = std::vector<cinder::semantic::parsed_module>{
      cinder::semantic::parsed_module{.file_id = *file_id,
                                      .ast_file = ast_file.get()},
  };
  const auto checked_ptr =
      check_keeping_records(parsed_modules, diag, file_has_errors);
  const auto &checked = *checked_ptr;
  expect(diag.error_count() == 0, "expected fixture to check cleanly");

  const cinder::ast::func_decl *add_decl = nullptr;
  for (const auto &item : ast_file->items) {
    if (item != nullptr && item->kind == cinder::ast::node_kind::func_decl) {
      const auto &decl = dynamic_cast<const cinder::ast::func_decl &>(*item);
      if (decl.name == "add") {
        add_decl = &decl;
        break;
      }
    }
  }
  expect(add_decl != nullptr, "expected to find `add`'s declaration");
  expect(add_decl->body_stmts.size() == 1,
         "expected `add`'s body to be a single `return` statement");

  const auto &return_stmt = dynamic_cast<const cinder::ast::return_stmt &>(
      *add_decl->body_stmts.front());
  expect(return_stmt.value != nullptr,
         "expected `return x + y` to have a value");

  const auto it = checked.node_types.find(return_stmt.value.get());
  expect(it != checked.node_types.end(),
         "expected `x + y`'s resolved type to be persisted in node_types");
  expect(it->second == checked.types.builtin("int32"),
         "expected `x + y` to have been resolved to `int32`");
}

// ==========================================================================
//  Local parameter-usage inference
// ==========================================================================

auto test_bare_literal_never_forces_a_concrete_param_type() -> void {
  // Per spec/cinder-reference.md: "def double(x): return x * 2" must stay
  // callable with every numeric type, chosen at each call — arithmetic
  // against a bare literal must never collapse `x` to whichever type the
  // literal happens to default to (int32). Both an int and a float call
  // must be accepted.
  const auto analyzed = analyze_test_data_file(
      "bare_literal_never_forces_concrete_param_type.cn");
  expect_clean(analyzed,
               "expected `double` to stay generic over every numeric type, not "
               "collapse to whichever type the literal `2` defaults to");
}

auto test_infers_param_type_from_annotated_sibling() -> void {
  const auto analyzed =
      analyze_test_data_file("infer_param_type_from_annotated_sibling.cn");
  expect(analyzed.error_count > 0,
         "expected `x` to be inferred as `int32` from unifying with the "
         "annotated `y`");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a type mismatch naming the inferred parameter "
                    "type");
}

auto test_infers_param_type_from_call_to_annotated_function() -> void {
  const auto analyzed = analyze_test_data_file(
      "infer_param_type_from_call_to_annotated_function.cn");
  expect(analyzed.error_count > 0,
         "expected `relay`'s `x` to be inferred as `int32` from the call to "
         "`sink`");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a type mismatch naming the inferred parameter "
                    "type");
}

auto test_pinned_param_rejects_wrong_argument() -> void {
  // `relay`'s body hands `x` to an `int32` parameter, which pins it; a call
  // from a function declared earlier must still be held to that.
  const auto analyzed =
      analyze_test_data_file("pinned_param_rejects_wrong_argument.cn");
  expect(analyzed.error_count > 0,
         "expected `relay(\"oops\")` to be refused: `relay`'s body pins `x` "
         "to `int32`");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected the argument to be measured against the `int32` "
                    "the callee's body pins the parameter to");
}

auto test_inferred_return_type_is_held_against_the_caller() -> void {
  // `count` declares no return type; its body returns an `int32`, and the
  // caller — written earlier — must be measured against that.
  const auto analyzed =
      analyze_test_data_file("inferred_return_rejects_wrong_use.cn");
  expect(analyzed.error_count > 0,
         "expected `return count(2)` from a `-> str` function to be refused: "
         "`count` returns an `int32`");
  expect_diagnostic(analyzed, "expected `str`, found `int32`",
                    "expected the call to be measured against the return type "
                    "inferred from the callee's body");
}

auto test_pass_through_param_stays_unannotated() -> void {
  const auto analyzed =
      analyze_test_data_file("pass_through_param_stays_unannotated.cn");
  expect_clean(analyzed,
               "a parameter with no recognizable usage constraint must stay "
               "compatible with any argument type, exactly as it was before "
               "inference existed");
}

auto test_infers_param_type_from_struct_field_type() -> void {
  const auto analyzed =
      analyze_test_data_file("infer_param_type_from_struct_field_type.cn");
  expect(analyzed.error_count > 0,
         "expected `make`'s `x` to be inferred as `int32` from `point`'s "
         "`x` field");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a type mismatch naming the inferred parameter "
                    "type");
}

auto test_infers_param_type_from_struct_field_shorthand() -> void {
  const auto analyzed =
      analyze_test_data_file("infer_param_type_from_struct_field_shorthand.cn");
  expect(analyzed.error_count > 0,
         "expected `make`'s `x` to be inferred as `int32` from `point`'s "
         "`x` field via shorthand initialization");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a type mismatch naming the inferred parameter "
                    "type");
}

auto test_infers_param_type_from_annotated_let_binding() -> void {
  const auto analyzed =
      analyze_test_data_file("infer_param_type_from_annotated_let_binding.cn");
  expect(analyzed.error_count > 0,
         "expected `relay`'s `x` to be inferred as `int32` from the "
         "explicitly annotated local `y`");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a type mismatch naming the inferred parameter "
                    "type");
}

auto test_infers_param_type_from_annotated_var_binding() -> void {
  const auto analyzed =
      analyze_test_data_file("infer_param_type_from_annotated_var_binding.cn");
  expect(analyzed.error_count > 0,
         "expected `relay`'s `x` to be inferred as `int32` from the "
         "explicitly annotated local `var y`");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a type mismatch naming the inferred parameter "
                    "type");
}

auto test_infers_param_type_from_declared_return_type() -> void {
  const auto analyzed =
      analyze_test_data_file("infer_param_type_from_declared_return_type.cn");
  expect(analyzed.error_count > 0,
         "expected `identity`'s `x` to be inferred as `int32` from its own "
         "declared return type");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a type mismatch naming the inferred parameter "
                    "type");
}

auto test_infers_param_type_from_declared_return_type_on_expr_body() -> void {
  const auto analyzed = analyze_test_data_file(
      "infer_param_type_from_declared_return_type_on_expr_body.cn");
  expect(analyzed.error_count > 0,
         "expected `identity`'s `x` to be inferred as `int32` from its own "
         "declared return type on a compact expression body");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a type mismatch naming the inferred parameter "
                    "type");
}

auto test_method_call_receiver_subexpr_still_inferred() -> void {
  // `a`'s only usage is inside `(a + b)`, which becomes the *receiver* of a
  // method call (`.to_uppercase()`). The method call itself can't anchor
  // anything (no method-resolution table in this pass), but the arithmetic
  // link between `a` and the annotated `b` lives inside that receiver
  // subtree and must still be walked, not silently skipped because the
  // call's callee isn't a plain name.
  const auto analyzed =
      analyze_test_data_file("infer_param_in_method_call_receiver.cn");
  expect(analyzed.error_count > 0,
         "expected `combine`'s `a` to be inferred as `int32` via arithmetic "
         "with `b` inside a method-call receiver expression");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a type mismatch naming the inferred parameter "
                    "type");
}

auto test_recursive_function_param_inference_terminates() -> void {
  // `n`'s only usage is comparison/arithmetic against bare literals, so it
  // must stay generic (no anchor forces it to `int32`); this test exists to
  // confirm inference over a self-recursive call doesn't hang or crash, not
  // that `n` gets pinned to one type.
  const auto analyzed =
      analyze_test_data_file("infer_param_recursive_function.cn");
  expect_clean(
      analyzed,
      "expected self-recursive parameter inference to terminate cleanly "
      "without wrongly narrowing `n`");
}

auto test_reports_const_generic_value_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_const_generic_value_mismatch.cn");
  expect(analyzed.error_count > 0,
         "expected mismatched const-generic arguments to fail");
  expect_diagnostic(
      analyzed, "expected `vec[int32, 3]`, found `vec[int32, 5]`",
      "expected a diagnostic distinguishing const-generic instantiations");
}

auto test_accepts_const_generic_value_match() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_const_generic_value_match.cn");
  expect_clean(analyzed,
               "expected matching const-generic arguments to check cleanly");
}

auto test_accepts_const_generic_try_from() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_const_generic_try_from.cn");
  expect_clean(
      analyzed,
      "expected `index[n].try_from` inside a function generic over `n` to "
      "check cleanly — each call site monomorphizes it against a constant");
}

auto test_reports_unsolved_const_generic_value_param() -> void {
  const auto analyzed =
      analyze_test_data_file("report_const_generic_unsolved_value_param.cn");
  expect(analyzed.error_count > 0,
         "expected a call that fixes no value for `n` to fail");
  expect_diagnostic(analyzed, "cannot tell what `n` is in this call to `zeros`",
                    "expected the diagnostic to name the value parameter no "
                    "argument determines");
}

auto test_reports_underdetermined_value_params() -> void {
  const auto analyzed =
      analyze_test_data_file("report_value_param_underdetermined.cn");
  expect(analyzed.error_count > 0,
         "expected `m + n` against `5` to leave `m` unsolved, not split it");
  expect_diagnostic(analyzed, "cannot tell what `m` is in this call to `split`",
                    "expected the diagnostic to name the value parameter an "
                    "underdetermined equation leaves open");
}

auto test_reports_unsolved_impl_const_generic_value_param() -> void {
  // todo #8: an impl block parameterized by a value whose target type never
  // mentions it (`impl[n: usize] sized for holder`) still has to be
  // diagnosed — only a target that *does* mention its value parameter
  // (`buf[n]`) is solvable, exercised end-to-end in
  // testdata/codegen_stress/078_impl_const_generic_value_param.cn.
  const auto analyzed = analyze_test_data_file(
      "report_impl_const_generic_unsolved_value_param.cn");
  expect(analyzed.error_count > 0,
         "expected a call to a method whose impl's value parameter its "
         "target never mentions to fail");
  expect_diagnostic(analyzed,
                    "cannot tell which `n` this call to `capacity` means",
                    "expected the diagnostic to name the impl's unsolved "
                    "value parameter");
}

auto test_reports_deref_impl_param_off_the_handle() -> void {
  // A `deref` impl whose block parameter the handle does not mention
  // (`impl[T, U] deref for wrap[T]`) cannot be instantiated for any
  // handle. Looking a field up through it reports that, rather than only
  // the field the step would have reached.
  const auto analyzed = analyze_sources(
      {{.path = "deref_unpinned.cn", .text = R"(module deref_unpinned

type point = { a: int64 }

type wrap[T] = { inner: point }

impl[T, U] deref for wrap[T]:
    type target = point
    def deref(self) -> &point:
        return &self.inner

def main() -> int32:
    let w = wrap[int32] { inner: point { a: 5 } }
    return int32(w.a)
)"}});
  expect_diagnostic(analyzed,
                    "cannot tell which `U` this call to `deref` means",
                    "expected the deref step to name the impl parameter the "
                    "handle does not pin");
  expect_diagnostic(analyzed, "Remove `U` from the `impl` block",
                    "expected a trait method's fix to remove the parameter, "
                    "not move it onto the method");
}

auto test_accepts_explicit_generic_args() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_explicit_generic_args.cn");
  expect_clean(
      analyzed,
      "expected a call to give its callee's compile-time arguments in "
      "brackets, including for a parameter no argument could determine");
}

auto test_accepts_generic_methods() -> void {
  const auto analyzed = analyze_test_data_file("accept_generic_methods.cn");
  expect_clean(
      analyzed,
      "expected const-generic, type-generic, and mixed generic methods on "
      "an `extend` target to monomorphize like generic free functions");
}

auto test_reports_bad_explicit_generic_args() -> void {
  const auto analyzed =
      analyze_test_data_file("report_bad_explicit_generic_args.cn");
  expect(analyzed.error_count > 0,
         "expected unusable compile-time arguments to fail");
  expect_diagnostic(
      analyzed, "the value of `k` is not known at compile time",
      "expected a value argument that doesn't fold to be reported");
  expect_diagnostic(analyzed, "undefined type `nonexistent_type`",
                    "expected a type argument naming no type to be reported");
  expect_diagnostic(
      analyzed, "`zeros` takes 1 compile-time argument(s), and this call gives",
      "expected too many bracket arguments to be reported");
}

auto test_accepts_return_position_inference() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_return_position_inference.cn");
  expect_clean(
      analyzed,
      "expected a type parameter appearing only in the return type to be "
      "solved from the type each call site expects, in every position the "
      "checker knows one");
}

auto test_reports_unsolved_return_position_type_param() -> void {
  const auto analyzed =
      analyze_test_data_file("report_unsolved_return_position_type_param.cn");
  expect(analyzed.error_count > 0,
         "expected a call with neither arguments nor context to fail");
  expect_diagnostic(analyzed,
                    "cannot tell what `T` is in this call to `nothing`",
                    "expected an unannotated binding to leave `T` unsolved");
  // The expected type is a fallback, never a constraint: it must not be able
  // to re-solve `T` to `int64` and retype the call.
  expect_diagnostic(analyzed, "expected `int64`, found `int32`",
                    "expected an annotation disagreeing with the arguments to "
                    "stay an ordinary type mismatch");
}

auto test_accepts_method_explicit_generic_args() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_method_explicit_generic_args.cn");
  expect_clean(analyzed,
               "expected brackets on a method call to be honored, and a nested "
               "generic to be usable as an explicit type argument");
}

auto test_reports_bad_method_explicit_generic_args() -> void {
  const auto analyzed =
      analyze_test_data_file("report_bad_method_explicit_generic_args.cn");
  expect(analyzed.error_count > 0,
         "expected unusable brackets on a method call to fail");
  expect_diagnostic(analyzed,
                    "`echo`'s `T` is given as `int64` in brackets, but the "
                    "arguments make it `int32`",
                    "expected brackets disagreeing with the arguments to be "
                    "reported rather than silently discarded");
  expect_diagnostic(analyzed, "`plain` takes no compile-time parameters",
                    "expected brackets on a non-generic method to be reported");
}

auto test_accepts_qualified_generic_call() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_qualified_generic_call.cn");
  expect_clean(analyzed,
               "expected a module-qualified generic call (`helper."
               "identity[T](v)`) inside a generic function's body to "
               "monomorphize just like the unqualified spelling does");
}

auto test_accepts_type_param_static_dispatch() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_type_param_static_dispatch.cn");
  expect_clean(
      analyzed,
      "expected a static member reached through a solved type parameter to "
      "resolve against the type that parameter was solved to");
}

auto test_reports_type_param_static_not_found() -> void {
  const auto analyzed =
      analyze_test_data_file("report_type_param_static_not_found.cn");
  expect(analyzed.error_count > 0,
         "expected a type parameter solved to a type without the needed "
         "static to fail");
  expect_diagnostic(analyzed,
                    "`build` needs `C: maker`, and `int32` does not satisfy it",
                    "expected the bound to be checked at the call, naming the "
                    "solved type");
  expect(analyzed.diagnostics.find("instantiated from here") ==
             std::string::npos,
         "a failed bound is reported at the call and makes no instance, so "
         "nothing is reported from inside one");
  expect_diagnostic(analyzed,
                    "`C` was solved to `int32` from the type expected here",
                    "expected a note saying where the solution came from, "
                    "since the user never wrote `int32` as a type argument");
}

auto test_reports_refinement_predicate_not_bool() -> void {
  const auto analyzed =
      analyze_test_data_file("report_refinement_predicate_not_bool.cn");
  expect(analyzed.error_count > 0,
         "expected a non-bool refinement predicate to fail");
  expect_diagnostic(analyzed,
                    "a refinement predicate must be `bool`, found `int32`",
                    "expected a refinement-predicate bool-ness diagnostic");
}

auto test_accepts_refinement_predicate() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_refinement_predicate.cn");
  expect_clean(analyzed,
               "expected a well-formed refinement predicate to check cleanly");
}

auto test_accepts_concept_bound() -> void {
  const auto analyzed = analyze_test_data_file("accept_concept_bound.cn");
  expect_clean(
      analyzed,
      "expected a concept composing trait and value constraints, used as "
      "a function bound, to check cleanly");
}

auto test_reports_state_machine_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_state_machine_mismatch.cn");
  expect(analyzed.error_count > 0,
         "expected a connection[closed] argument where connection[open] is "
         "required to fail");
  expect_diagnostic(
      analyzed, "expected `connection[open]`, found `connection[closed]`",
      "expected a diagnostic rejecting the wrong connection state");
}

auto test_accepts_state_machine_match() -> void {
  const auto analyzed = analyze_test_data_file("accept_state_machine_match.cn");
  expect_clean(analyzed,
               "expected a connection[open] argument where connection[open] is "
               "required to check cleanly");
}

// ==========================================================================
//  The `machine` layer (spec/specification/03-advanced/38-machine-layer.md).
//  `machine` used to parse and compose with the other modifiers while
//  granting no capability at all — raw pointers were equally usable outside
//  one, which made the modifier decoration. These pin the gate down from
//  both sides.
// ==========================================================================

auto test_reports_raw_pointer_outside_machine() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_raw_pointer_outside_machine.cn");
  expect(analyzed.error_count > 0,
         "expected raw-memory operations in an ordinary function to be "
         "rejected");
  expect_diagnostic(analyzed,
                    "`as_mut_ptr` is only allowed inside a `machine` function",
                    "expected handing out a raw pointer to be gated");
  expect_diagnostic(
      analyzed,
      "indexing a raw pointer is only allowed inside a `machine` function",
      "expected indexing through a raw pointer to be gated");
  expect_diagnostic(
      analyzed, "`uninit[T, N]` is only allowed inside a `machine` function",
      "expected allocating an uninitialized buffer to be gated");
}

auto test_accepts_machine_pointer_ops() -> void {
  const auto analyzed = analyze_test_data_file("accept_machine_pointer_ops.cn");
  expect_clean(
      analyzed,
      "expected the same raw-memory operations to check cleanly inside a "
      "`machine` function");
}

auto test_reports_field_of_raw_pointer() -> void {
  const auto analyzed = analyze_test_data_file("reject_raw_pointer_field.cn");
  expect(analyzed.error_count == 3,
         "expected a field read, a field write and a method call on a raw "
         "pointer to be rejected once each");
  expect_diagnostic(analyzed, "no field `x` on the raw pointer `*point`",
                    "expected a field read through a raw pointer to be named");
  expect_diagnostic(analyzed, "no field `y` on the raw pointer `*mut point`",
                    "expected a field write through a raw pointer to be named");
  expect_diagnostic(analyzed, "`(*p).area`",
                    "expected the help to show the dereference");
}

auto test_reports_index_without_impl() -> void {
  const auto analyzed = analyze_test_data_file("reject_index_without_impl.cn");
  expect(analyzed.error_count > 0,
         "expected indexing a type with no `index` impl to be rejected");
  expect_diagnostic(analyzed, "cannot be indexed",
                    "expected the diagnostic to name the indexing attempt");
  expect_diagnostic(
      analyzed, "Indexing is a trait, not a builtin",
      "expected the help to explain that indexing is opt-in, and show the "
      "impl to write");
}

auto test_dispatches_index_by_key_type() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_index_range_dispatch.cn");
  expect_clean(analyzed, "expected a type with both an `index[usize]` and an "
                         "`index[range[usize]]` impl to check cleanly");
}

auto test_reports_index_wrong_key_type() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_index_wrong_key_type.cn");
  expect(analyzed.error_count > 0,
         "expected indexing with a key the `index` impl does not take to be "
         "rejected");
  expect_diagnostic(analyzed, "cannot index `readable` with `range",
                    "expected a range key to be rejected against an "
                    "`index[usize]`-only type, at the index itself");
  expect_diagnostic(analyzed, "expected an index of type `usize`",
                    "expected the label to name the key type the impl takes");
  expect_diagnostic(
      analyzed, "Indexing by a range is a separate impl with its own `output`",
      "expected the help to explain that a sub-view is its own impl");
  expect_diagnostic(analyzed, "cannot index `readable` with `str`",
                    "expected an unrelated key type to be rejected too");
}

auto test_reports_bare_generic_static_call_unsolved() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_bare_generic_static_call_unsolved.cn");
  expect(analyzed.error_count > 0, "expected `example_type.empty()` with no "
                                   "`T`-bearing argument to be rejected");
  expect_diagnostic(
      analyzed, "cannot tell which `T` this call to `example_type.empty` means",
      "expected the diagnostic to name the unsolved parameter");
  expect_diagnostic(analyzed, "`example_type[int32].empty(...)`",
                    "expected the help to show the applied spelling");
}

auto test_reports_generic_call_conflicting_args() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_generic_call_conflicting_args.cn");
  expect(analyzed.error_count == 3,
         std::format("expected each of the three conflicting calls to be "
                     "rejected, found {} error(s)",
                     analyzed.error_count));
  expect_diagnostic(analyzed,
                    "conflicting types for `T` in this call to `pick`",
                    "expected the conflict to name the parameter and callee");
  // An even split: neither argument is the authority, so both are shown.
  expect_diagnostic(analyzed, "this one is `str`",
                    "expected the tie to show the `str` argument");
  expect_diagnostic(analyzed, "this one is `int32`",
                    "expected the tie to show the `int32` argument too");
  expect_diagnostic(analyzed, "this is `bool`, but `T` is already `int32`",
                    "expected the explicit-bracket call to be checked too");
  expect_diagnostic(
      analyzed, "conflicting types for `T` in this call to `example_type.make`",
      "expected the bare-type static call to be checked too");
}

auto test_scope_and_where_bindings_end_with_their_scope() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_scope_binding_used_after.cn");
  expect(analyzed.error_count == 2,
         "expected one undefined-name error after `scope:` and one after "
         "`where`");
  expect_diagnostic(analyzed, "undefined name `inside`",
                    "expected a `scope:` binding to be gone after the block");
  expect_diagnostic(analyzed, "undefined name `helper`",
                    "expected a `where` binding to be gone after its `let`");
}

auto test_reports_direct_drop_call() -> void {
  const auto analyzed = analyze_test_data_file("reject_direct_drop_call.cn");
  expect(analyzed.error_count > 0,
         "expected a direct `x.drop()` call to be rejected");
  expect_diagnostic(analyzed, "may not be called directly",
                    "expected the diagnostic to name the call being rejected");
  expect_diagnostic(
      analyzed, "run it twice",
      "expected the diagnostic to explain the double-drop hazard");
}

auto test_accepts_bare_drop_call() -> void {
  const auto analyzed = analyze_test_data_file("accept_bare_drop_call.cn");
  expect_clean(analyzed, "expected the prelude's `drop(x)` to resolve next to "
                         "the `drop` trait");
}

auto test_accepts_needs_drop_query() -> void {
  const auto analyzed = analyze_test_data_file("accept_needs_drop_query.cn");
  expect_clean(analyzed, "expected `needs_drop[T]()` to type-check as a bool");
}

auto test_user_needs_drop_shadows_the_query() -> void {
  const auto analyzed = analyze_test_data_file("accept_user_needs_drop.cn");
  expect_clean(analyzed, "expected a user-defined `needs_drop` to win over "
                         "the prelude query");
}

auto test_reports_needs_drop_arguments() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_needs_drop_arguments.cn");
  expect(analyzed.error_count > 0,
         "expected `needs_drop[T](x)` to be rejected");
  expect_diagnostic(analyzed, "`needs_drop[T]()` takes no value arguments",
                    "expected the diagnostic to name the extra arguments");
}

auto test_reports_needs_drop_without_type() -> void {
  const auto analyzed = analyze_test_data_file("reject_needs_drop_no_type.cn");
  expect(analyzed.error_count > 0,
         "expected `needs_drop()` with no type to be rejected");
  expect_diagnostic(analyzed, "`needs_drop` takes one type argument",
                    "expected the diagnostic to ask for a type argument");
}

auto test_reports_interpolated_reference() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_interpolated_reference.cn");
  expect(analyzed.error_count > 0,
         "expected interpolating a `&int32` to be rejected");
  expect_diagnostic(analyzed, "cannot interpolate a reference",
                    "expected the diagnostic to name the reference type");
  expect_diagnostic(
      analyzed, "dereference it first with `*`",
      "expected the diagnostic to suggest `*x` instead of formatting the "
      "reference's address");
}

auto test_reports_borrowed_number_used_as_a_number() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_borrowed_number_used_as_a_number.cn");
  expect(analyzed.error_count > 0,
         "expected a `&int32` used as an `int32` to be rejected");
  // Both halves, because they are refused by different code: a value
  // flowing into a declared type goes through `type_table::compatible`, and
  // an operand goes through `infer_binary`. Only one of the two was enough
  // to leave the other silently adding an address to a number.
  expect_diagnostic(analyzed, "this is a borrow, not a number",
                    "expected the diagnostic to say what the value actually "
                    "is, not merely that two spellings differ");
  expect_diagnostic(
      analyzed, "reading the value back out through it is a load",
      "expected the help to explain why a number differs from an aggregate");
  expect_diagnostic(analyzed, "Write `*` in front of this",
                    "expected the help to name the fix");
  expect(analyzed.error_count == 4,
         "expected exactly the four bad uses to be reported — `xs.len()` "
         "through a `&list[int32]` is a borrow of something that is already "
         "an address, and must stay free");
}

auto test_reports_reference_key_for_ord_bound() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_reference_key_for_ord_bound.cn");
  expect_diagnostic(analyzed,
                    "`larger` needs `K: ord`, and `&int32` does not "
                    "satisfy it",
                    "expected the call whose lambda solved `K` to a "
                    "reference to be refused at the call");
  expect_diagnostic(analyzed, "write `x => *x` rather than `x => x`",
                    "expected the help to name the dereference in the lambda");
  expect_diagnostic(analyzed,
                    "`less` needs `K: ord`, and `&int32` does not "
                    "satisfy it",
                    "expected a reference argument solving `K` to be refused "
                    "at the call");
  expect_diagnostic(analyzed,
                    "`ordered` needs `K: ord`, and `&int32` does not "
                    "satisfy it",
                    "expected the method's own `where` to be checked at its "
                    "call");
  expect(!analyzed.diagnostics.contains("operator `<` is not defined"),
         "expected no instance of a method whose bound failed, so no error "
         "from inside its body");
  expect(analyzed.error_count == 3,
         "expected exactly the three reference uses to be reported — the "
         "`x => *x` call solves `K` to `int32` and must be accepted");
}

auto test_reports_method_where_bound_at_call() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_method_where_bound_at_call.cn");
  for (const auto *message :
       {"`ordered` needs `K: ord`, and `opaque` does not satisfy it",
        "`bigger_than` needs `U: ord`, and `opaque` does not satisfy it",
        "`same` needs `K: ord`, and `opaque` does not satisfy it",
        "`ordered` needs `K: ord`, and nothing says this function's `T` is "
        "one"}) {
    expect_diagnostic(analyzed, message,
                      "expected each method-call path to check the method's "
                      "own `where` at the call");
  }
  expect(!analyzed.diagnostics.contains("instantiated from here"),
         "expected the generic body's call to be reported against the "
         "template, not each instance");
  expect(analyzed.error_count == 4,
         "expected exactly the four unsatisfied calls to be reported — the "
         "int32 calls and `bounded` satisfy the bounds");
}

auto test_reports_index_write_without_index_set() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_index_write_without_index_set.cn");
  expect(analyzed.error_count > 0,
         "expected `v[i] = x` without an `index_set` impl to be rejected");
  expect_diagnostic(analyzed, "cannot assign to",
                    "expected the diagnostic to be about assignment");
  expect_diagnostic(
      analyzed, "can be read at an index but not written",
      "expected the diagnostic to distinguish a missing write capability "
      "from a type that is not indexable at all");
}

auto test_rejects_index_mut_output_an_impl_chooses() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_index_mut_output_chosen.cn");
  expect(analyzed.error_count > 0,
         "expected an `index_mut` impl that sets its own `output_mut` to be "
         "rejected");
  expect_diagnostic(
      analyzed, "`output_mut` of `index_mut` is `&mut int32`, not `&mut int64`",
      "expected the diagnostic to name both types");
  expect_diagnostic(analyzed, "impl index_view_mut[usize] for row:",
                    "expected the help to name the trait for views");
}

auto test_reports_index_mut_borrow_without_impl() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_index_mut_without_impl.cn");
  expect(analyzed.error_count > 0,
         "expected `&mut v[i]` without an `index_mut` impl to be rejected");
  expect_diagnostic(analyzed, "cannot borrow",
                    "expected the diagnostic to be about the mutable borrow");
  expect_diagnostic(
      analyzed, "can be read at an index but has no `index_mut` impl",
      "expected the diagnostic to distinguish a missing mutable-borrow "
      "capability from a type that is not indexable at all");
}

auto test_rejects_write_to_binding_through_shared_ref() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_write_to_binding_through_shared_ref.cn");
  expect(analyzed.error_count == 1,
         "expected one error for assigning a binding reached through `&`");
  expect_diagnostic(analyzed, "reached through a shared `&` reference",
                    "expected the help to say the binding is behind a `&`");
}

auto test_rejects_weakened_type_argument() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_weakened_type_argument.cn");
  expect(analyzed.error_count == 1,
         "expected one error for a `list[&mut int32]` used as `list[&int32]`");
  expect_diagnostic(analyzed,
                    "expected `list[&int32]`, found `list[&mut int32]`",
                    "expected the mismatch to name both list types");
  expect_diagnostic(analyzed, "Inside a type's arguments the two must match",
                    "expected the help to explain nested mutability");
}

/// `x op= y` dispatches to the operator's impl when the target's type has
/// one (`s += "cd"` on a `string`) and is rejected when it has none.
auto test_compound_assign_needs_operator_impl() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_compound_assign_without_operator.cn");
  expect(analyzed.error_count == 1,
         std::string("expected only the `counter` compound assignment to be "
                     "rejected:\n") +
             analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "compound assignment requires a numeric target, or one "
                    "whose type implements the operator, found `counter`",
                    "expected the target type to be named");
  expect_diagnostic(analyzed, "`counter` does not implement `add`",
                    "expected the missing trait to be named");
}

/// `s += t` assigns `s + t` back with no conversion, so a `str` target,
/// whose `+` makes a new `string`, is rejected rather than left to dangle.
/// On a type parameter the operator's trait must be among its bounds, as
/// for `+`.
auto test_compound_assign_checks_result_and_bounds() -> void {
  const auto str_target =
      analyze_test_data_file("reject_compound_assign_str_target.cn");
  expect(str_target.error_count == 1,
         std::string("expected one error for `+=` on a `str`:\n") +
             str_target.diagnostics);
  expect_diagnostic(str_target,
                    "`add` on a `str` gives a `string`, which cannot be "
                    "assigned back to it",
                    "expected the `str` target to be rejected");
  expect_diagnostic(str_target, "Declare the target `string` instead of `str`",
                    "expected the help to suggest a `string` target");
  const auto unbounded =
      analyze_test_data_file("reject_compound_assign_unbounded_param.cn");
  expect(unbounded.error_count == 1,
         std::string("expected one error for `+=` on an unbounded `T`:\n") +
             unbounded.diagnostics);
  expect_diagnostic(unbounded, "`+=` on `T` needs `T` to implement `add`",
                    "expected the missing bound to be named at the template");
}

auto test_rejects_writes_through_deref_handles() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_write_through_deref_handle.cn");
  expect(analyzed.error_count == 2,
         "expected one error for each write through a handle");
  expect_diagnostic(analyzed, "`deref_mut` borrows `g` mutably",
                    "expected the `let` guard to be reported");
  expect_diagnostic(analyzed, "does not implement `deref_mut`",
                    "expected the `shared` write to be reported");
}

auto test_rejects_mut_methods_through_deref_handles() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_mut_method_through_handle.cn");
  expect(analyzed.error_count == 3,
         "expected one error for each `mut self` call through a handle");
  expect_diagnostic(analyzed,
                    "cannot call `push` on a value reached through `guard`",
                    "expected the `let` guards to be reported");
  expect_diagnostic(analyzed, "through `shared[list[T]]`'s `deref`",
                    "expected the `shared` call to be reported");
}

auto test_call_forms_share_checks() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_call_forms_share_checks.cn");
  expect(analyzed.error_count == 7,
         "expected one error for each bad call, on every call form");
  const auto count = [&](std::string_view needle) -> int {
    auto found = 0;
    for (auto at = analyzed.diagnostics.find(needle);
         at != std::string::npos;
         at = analyzed.diagnostics.find(needle, at + needle.size())) {
      ++found;
    }
    return found;
  };
  const auto bound_errors =
      count("error: `max` needs `T: numeric`, and `str` does not satisfy it");
  const auto arity_errors = count(
      "error: `max` takes 1 compile-time argument(s), and this call gives 2");
  expect(bound_errors == 2,
         "expected the bound error on both `limits.max[str]` and `max[str]`");
  expect(arity_errors == 2,
         "expected the arity error on both the qualified and the bare call");
  expect_diagnostic(analyzed, "`counter` has no static function `nope`",
                    "expected a missing static on a user type");
  expect_diagnostic(analyzed, "`int64` has no static function `nope`",
                    "expected a missing static on a builtin type");
  expect_diagnostic(analyzed,
                    "`get` takes `self`, so it is called on a value of "
                    "`counter`",
                    "expected a `self` method called on a type name");
}

// ---- Call-form matrix -----------------------------------------------------
//
// `test_call_forms_share_checks` covers bare versus qualified calls. The
// matrix below runs one scenario at a time through every call form the
// checker has an entry point for, one program per form so a diagnostic is
// attributable to exactly one call:
//
//   bare             `two(1)`
//   qualified        `call_forms_lib.two(1)`
//   type static      `point.two(1)`
//   builtin static   `int64.two(1)`
//   generic static   `wrap[int32].two(1)`
//   method           `p.m_two(1)`
//   ufcs             `p.u_two(1)`           (free function, receiver first)
//   trait static     `T.make(1)` in a generic body, and `point.make(1)`
//
// Where the forms agree the case asserts the text. Where they differ today the
// case pins today's behavior and a comment says which form it differs from, so
// a refactor that merges the entry points has to decide each difference
// deliberately instead of changing one silently.

constexpr std::string_view call_forms_lib_source =
    R"(module semantic_check_test.call_forms_lib

pub def ident[T](v: T) -> T:
    return v

pub def two(a: int32, b: int32) -> int32:
    return a + b

pub def bounded[T: numeric](v: T) -> T:
    return v
)";

constexpr std::string_view call_forms_decls =
    R"(module semantic_check_test.call_forms

use semantic_check_test.call_forms_lib

type point = { pub x: int32 }

extend point:
    static def ident[T](v: T) -> T:
        return v
    static def two(a: int32, b: int32) -> int32:
        return a + b
    static def bounded[T: numeric](v: T) -> T:
        return v
    def m_ident[T](self, v: T) -> T:
        return v
    def m_two(self, a: int32, b: int32) -> int32:
        return a + b
    def m_bounded[T: numeric](self, v: T) -> T:
        return v

type wrap[T] = { pub v: T }

extend[T] wrap[T]:
    static def new(v: T) -> wrap[T]:
        return wrap { v: v }
    static def two(a: int32, b: int32) -> int32:
        return a + b
    static def ident[U](v: U) -> U:
        return v
    static def bounded[U: numeric](v: U) -> U:
        return v

extend int64:
    static def ident[T](v: T) -> T:
        return v
    static def two(a: int32, b: int32) -> int32:
        return a + b
    static def bounded[T: numeric](v: T) -> T:
        return v

def ident[T](v: T) -> T:
    return v
def two(a: int32, b: int32) -> int32:
    return a + b
def bounded[T: numeric](v: T) -> T:
    return v
def u_ident[T](p: point, v: T) -> T:
    return v
def u_two(p: point, a: int32, b: int32) -> int32:
    return a + b
def u_bounded[T: numeric](p: point, v: T) -> T:
    return v

trait maker:
    static def make(a: int32, b: int32) -> self
    static def conv[U](v: U) -> U

impl maker for int64:
    static def make(a: int32, b: int32) -> int64:
        return int64(a + b)
    static def conv[U](v: U) -> U:
        return v

impl maker for point:
    static def make(a: int32, b: int32) -> point:
        return point { x: a + b }
    static def conv[U](v: U) -> U:
        return v

def needs_maker[T: maker]() -> int32:
    return 0

trait picker:
    def pick[U](self, u: U) -> U
    def plain(self) -> int32
    static def narrow[U: numeric](u: U) -> U

impl picker for point:
    def pick[U](self, u: U) -> U:
        return u
    def plain(self) -> int32:
        return self.x
    static def narrow[U: numeric](u: U) -> U:
        return u

)";

/// One call written in one form. `statement` is the body of `main` after
/// `let p = point { x: 1 }`, `let v: int32 = 1` and `let w: int64 = 1`;
/// `top_level` is extra declarations (a generic function for the forms that
/// need a type parameter in scope). `errors` is the exact error count and
/// `needle` the text one diagnostic must contain (empty when none is expected).
struct call_form_case {
  std::string_view form;
  std::string_view statement;
  std::string_view top_level;
  uint32_t errors;
  std::string_view needle;
};

/// Checks every case of a scenario in one program, one function per case, so
/// the standard library is analyzed once per scenario rather than once per
/// form. A diagnostic belongs to the case whose function holds its primary
/// source line, so a failure still names the form.
auto run_call_forms(std::string_view scenario,
                    const std::vector<call_form_case> &cases) -> void {
  auto text = std::string(call_forms_decls);
  const auto line_count = [&]() -> size_t {
    return static_cast<size_t>(std::ranges::count(text, '\n')) + 1;
  };
  // [first, last] source lines of each case's text.
  auto ranges = std::vector<std::pair<size_t, size_t>>{};
  auto index = size_t{0};
  for (const auto &c : cases) {
    const auto first = line_count();
    auto top_level = std::string(c.top_level);
    if (const auto at = top_level.find("def g["); at != std::string::npos) {
      top_level.insert(at + 5, std::to_string(index));
    }
    text += top_level;
    text += std::format("\ndef f{}() -> int32:\n", index);
    text += "    let p = point { x: 1 }\n"
            "    let v: int32 = 1\n"
            "    let w: int64 = 1\n"
            "    ";
    text += c.statement;
    text += "\n    return 0\n";
    ranges.emplace_back(first, line_count());
    ++index;
  }
  const auto analyzed = analyze_sources({
      {.path = "call_forms_lib.cn", .text = std::string(call_forms_lib_source)},
      {.path = "call_forms.cn", .text = text},
  });

  // Split the rendered diagnostics into one block per error.
  auto blocks = std::vector<std::string>(cases.size());
  auto counts = std::vector<uint32_t>(cases.size(), 0);
  auto unattributed = std::string{};
  const auto &rendered = analyzed.diagnostics;
  for (auto at = rendered.find("error: "); at != std::string::npos;) {
    const auto next = rendered.find("\nerror: ", at + 1);
    const auto block = rendered.substr(
        at, next == std::string::npos ? std::string::npos : next + 1 - at);
    at = next == std::string::npos ? next : next + 1;
    const auto marker = block.find("--> call_forms.cn:");
    auto owner = cases.size();
    if (marker != std::string::npos) {
      const auto line = static_cast<size_t>(
          std::atoi(block.c_str() + marker +
                    std::string_view("--> call_forms.cn:").size()));
      for (size_t i = 0; i < ranges.size(); ++i) {
        if (line >= ranges[i].first && line <= ranges[i].second) {
          owner = i;
        }
      }
    }
    if (owner == cases.size()) {
      unattributed += block;
    } else {
      blocks[owner] += block;
      ++counts[owner];
    }
  }
  if (!unattributed.empty()) {
    std::cerr << "check_test: " << scenario
              << ": diagnostics outside any case:\n"
              << unattributed << '\n';
    fail("a call-form scenario gave an error outside its cases");
  }
  for (size_t i = 0; i < cases.size(); ++i) {
    const auto &c = cases[i];
    const auto label = std::format(
        "{} / {} (`{}`)", scenario, c.form,
        c.statement.empty() ? c.top_level.substr(0, c.top_level.find('\n'))
                            : c.statement);
    if (counts[i] != c.errors) {
      std::cerr << "check_test: " << label << ": expected " << c.errors
                << " error(s), got " << counts[i] << "\n"
                << blocks[i] << '\n';
      fail("a call form gave a different error count than expected");
    }
    if (!c.needle.empty() && blocks[i].find(c.needle) == std::string::npos) {
      std::cerr << "check_test: " << label << ": missing diagnostic `"
                << c.needle << "`\nrendered diagnostics were:\n"
                << blocks[i] << '\n';
      fail("a call form gave different diagnostic text than expected");
    }
  }
}

// Generic bodies that call a trait static through a bound.
constexpr std::string_view g_make_1 =
    "def g[T: maker]() -> int32:\n    let q = T.make(1)\n    return 0\n";
constexpr std::string_view g_make_3 =
    "def g[T: maker]() -> int32:\n    let q = T.make(1, 2, 3)\n    return 0\n";
constexpr std::string_view g_make_str =
    "def g[T: maker]() -> int32:\n    let q = T.make(1, \"s\")\n    return 0\n";
constexpr std::string_view g_nope =
    "def g[T: maker]() -> int32:\n    let q = T.nope(1)\n    return 0\n";

auto test_call_forms_too_few_arguments() -> void {
  run_call_forms("too few arguments",
                 {
                     {"bare", "let q = two(1)", "", 1,
                      "missing argument `b` in call to `two`"},
                     {"qualified", "let q = call_forms_lib.two(1)", "", 1,
                      "missing argument `b` in call to `two`"},
                     {"type static", "let q = point.two(1)", "", 1,
                      "missing argument `b` in call to `two`"},
                     {"builtin static", "let q = int64.two(1)", "", 1,
                      "missing argument `b` in call to `two`"},
                     {"generic static", "let q = wrap[int32].two(1)", "", 1,
                      "missing argument `b` in call to `two`"},
                     {"method", "let q = p.m_two(1)", "", 1,
                      "missing argument `b` in call to `m_two`"},
                     {"ufcs", "let q = p.u_two(1)", "", 1,
                      "missing argument `b` in call to `u_two`"},
                     {"trait static, concrete type", "let q = point.make(1)",
                      "", 1, "missing argument `b` in call to `make`"},
                     {"trait static, builtin type", "let q = int64.make(1)", "",
                      1, "missing argument `b` in call to `make`"},
                     {"trait static, through a bound", "", g_make_1, 1,
                      "missing argument `b` in call to `make`"},
                 });
}

auto test_call_forms_too_many_arguments() -> void {
  run_call_forms(
      "too many arguments",
      {
          {"bare", "let q = two(1, 2, 3)", "", 1,
           "too many arguments to `two`: expected 2, found 3"},
          {"qualified", "let q = call_forms_lib.two(1, 2, 3)", "", 1,
           "too many arguments to `two`: expected 2, found 3"},
          {"type static", "let q = point.two(1, 2, 3)", "", 1,
           "too many arguments to `two`: expected 2, found 3"},
          {"builtin static", "let q = int64.two(1, 2, 3)", "", 1,
           "too many arguments to `two`: expected 2, found 3"},
          {"generic static", "let q = wrap[int32].two(1, 2, 3)", "", 1,
           "too many arguments to `two`: expected 2, found 3"},
          {"generic static, bare", "let q = wrap.new(1, 2)", "", 1,
           "too many arguments to `new`: expected 1, found 2"},
          {"method", "let q = p.m_two(1, 2, 3)", "", 1,
           "too many arguments to `m_two`: expected 2, found 3"},
          {"ufcs", "let q = p.u_two(1, 2, 3)", "", 1,
           "too many arguments to `u_two`: expected 2, found 3"},
          {"trait static, concrete type", "let q = point.make(1, 2, 3)", "", 1,
           "too many arguments to `make`: expected 2, found 3"},
          {"trait static, builtin type", "let q = int64.make(1, 2, 3)", "", 1,
           "too many arguments to `make`: expected 2, found 3"},
          {"trait static, through a bound", "", g_make_3, 1,
           "too many arguments to `make`: expected 2, found 3"},
      });
}

auto test_call_forms_wrong_argument_type() -> void {
  run_call_forms(
      "wrong argument type",
      {
          {"bare", "let q = two(1, \"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
          {"qualified", "let q = call_forms_lib.two(1, \"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
          {"type static", "let q = point.two(1, \"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
          {"builtin static", "let q = int64.two(1, \"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
          {"generic static", "let q = wrap[int32].two(1, \"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
          {"method", "let q = p.m_two(1, \"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
          {"ufcs", "let q = p.u_two(1, \"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
          {"trait static, concrete type", "let q = point.make(1, \"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
          {"trait static, builtin type", "let q = int64.make(1, \"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
          {"trait static, through a bound", "", g_make_str, 1,
           "type mismatch: expected `int32`, found `str`"},
          // The argument's type comes from the block's own parameter `T`
          // (`new(v: T)` in `extend[T] wrap[T]`), read off `wrap[int32]`.
          {"generic static, argument typed by the impl parameter",
           "let q = wrap[int32].new(\"s\")", "", 1,
           "type mismatch: expected `int32`, found `str`"},
      });
}

auto test_call_forms_unmet_where_bound() -> void {
  const auto numeric_bound = [](std::string_view name,
                                std::string_view param) -> std::string {
    return std::format(
        "`{}` needs `{}: numeric`, and `str` does not satisfy it", name, param);
  };
  // The needles are kept alive by this vector: `call_form_case` holds views.
  const auto bare = numeric_bound("bounded", "T");
  const auto type_static = numeric_bound("bounded", "T");
  const auto generic_static = numeric_bound("bounded", "U");
  const auto method = numeric_bound("m_bounded", "T");
  const auto ufcs = numeric_bound("u_bounded", "T");
  run_call_forms(
      "unmet bound, inferred",
      {
          {"bare", "let q = bounded(\"s\")", "", 1, bare},
          {"qualified", "let q = call_forms_lib.bounded(\"s\")", "", 1, bare},
          {"type static", "let q = point.bounded(\"s\")", "", 1, type_static},
          {"builtin static", "let q = int64.bounded(\"s\")", "", 1,
           type_static},
          // The generic static names the method's own parameter `U`, which is
          // what the declaration calls it; the other forms name `T`.
          {"generic static", "let q = wrap[int32].bounded(\"s\")", "", 1,
           generic_static},
          {"method", "let q = p.m_bounded(\"s\")", "", 1, method},
          {"ufcs", "let q = p.u_bounded(\"s\")", "", 1, ufcs},
      });
  run_call_forms(
      "unmet bound, explicit type argument",
      {
          {"bare", "let q = bounded[str](\"s\")", "", 1, bare},
          {"qualified", "let q = call_forms_lib.bounded[str](\"s\")", "", 1,
           bare},
          {"type static", "let q = point.bounded[str](\"s\")", "", 1,
           type_static},
          {"builtin static", "let q = int64.bounded[str](\"s\")", "", 1,
           type_static},
          {"generic static", "let q = wrap[int32].bounded[str](\"s\")", "", 1,
           generic_static},
          {"method", "let q = p.m_bounded[str](\"s\")", "", 1, method},
          {"ufcs", "let q = p.u_bounded[str](\"s\")", "", 1, ufcs},
      });
  // A template that is never instantiated: its call is checked against its
  // own unbounded `T` (phase 9, rule 3), on every form.
  const auto at_template = [](std::string_view name) -> std::string {
    return std::format(
        "`{}` needs `T: numeric`, and nothing says this function's `T` is one",
        name);
  };
  const auto bare_template = at_template("bounded");
  const auto method_template = at_template("m_bounded");
  const auto ufcs_template = at_template("u_bounded");
  const auto generic_static_template =
      std::string("`bounded` needs `U: numeric`, and nothing says this "
                  "function's `T` is one");
  run_call_forms(
      "unmet bound, at an uninstantiated template",
      {
          {"bare", "", "def g[T](v: T) -> T:\n    return bounded(v)\n", 1,
           bare_template},
          {"type static", "",
           "def g[T](v: T) -> T:\n    return point.bounded(v)\n", 1,
           bare_template},
          {"generic static", "",
           "def g[T](v: T) -> T:\n    return wrap[int32].bounded(v)\n", 1,
           generic_static_template},
          {"method", "",
           "def g[T](p: point, v: T) -> T:\n    return p.m_bounded(v)\n", 1,
           method_template},
          {"ufcs", "",
           "def g[T](p: point, v: T) -> T:\n    return p.u_bounded(v)\n", 1,
           ufcs_template},
      });
  run_call_forms(
      "unmet trait bound on a trait static",
      {
          // A type with no impl of the trait: the missing impl is reported as a
          // missing static, not as an unmet bound.
          {"trait static, builtin type", "let q = int32.make(1, 2)", "", 1,
           "`int32` has no static function `make`"},
          {"trait static, str", "let q = str.make(1, 2)", "", 1,
           "`str` has no static function `make`"},
          {"trait static, user type", "let q = point.make(1, 2)", "", 0, ""},
          // A type parameter whose bounds lack the trait.
          {"trait static, bound missing", "",
           "def g[T]() -> int32:\n    let q = T.make(1, 2)\n    return 0\n", 1,
           "no static member `make` on `T`"},
          {"trait static, other bound", "",
           "def g[T: needs_nothing]() -> int32:\n    let q = T.make(1, 2)\n"
           "    return 0\ntrait needs_nothing:\n    def nothing(self) -> "
           "int32\n",
           1, "no static member `make` on `T`"},
          // The generic function's own bound, checked at its call.
          {"generic function bound", "let q = needs_maker[str]()", "", 1,
           "`needs_maker` needs `T: maker`, and `str` does not satisfy it"},
      });
}

auto test_call_forms_explicit_type_argument_binding() -> void {
  // `ident[int64](v)` with `v: int32` contradicts itself.
  run_call_forms(
      "explicit type argument against the arguments",
      {
          {"bare", "let q = ident[int64](v)", "", 1,
           "`ident`'s `T` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
          {"qualified", "let q = call_forms_lib.ident[int64](v)", "", 1,
           "`ident`'s `T` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
          {"method", "let q = p.m_ident[int64](v)", "", 1,
           "`m_ident`'s `T` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
          {"type static", "let q = point.ident[int64](v)", "", 1,
           "`ident`'s `T` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
          {"builtin static", "let q = int64.ident[int64](v)", "", 1,
           "`ident`'s `T` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
          {"generic static", "let q = wrap[int32].ident[int64](v)", "", 1,
           "`ident`'s `U` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
          {"ufcs", "let q = p.u_ident[int64](v)", "", 1,
           "`u_ident`'s `T` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
          {"trait static, concrete type", "let q = point.conv[int64](v)", "", 1,
           "`conv`'s `U` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
      });
  // The bracketed argument decides the result type: `ident[int64](1)` cannot
  // be an `int32`.
  run_call_forms(
      "explicit type argument against the result",
      {
          {"bare", "let q: int32 = ident[int64](1)", "", 1,
           "expected `int32`, found `int64`"},
          {"qualified", "let q: int32 = call_forms_lib.ident[int64](1)", "", 1,
           "expected `int32`, found `int64`"},
          {"method", "let q: int32 = p.m_ident[int64](1)", "", 1,
           "expected `int32`, found `int64`"},
          {"type static", "let q: int32 = point.ident[int64](1)", "", 1,
           "expected `int32`, found `int64`"},
          {"builtin static", "let q: int32 = int64.ident[int64](1)", "", 1,
           "expected `int32`, found `int64`"},
          {"generic static", "let q: int32 = wrap[int32].ident[int64](1)", "",
           1, "expected `int32`, found `int64`"},
          {"ufcs", "let q: int32 = p.u_ident[int64](1)", "", 1,
           "expected `int32`, found `int64`"},
      });
  // A bracketed argument that agrees with the argument and the annotation
  // is accepted by every form.
  run_call_forms(
      "explicit type argument, consistent",
      {
          {"bare", "let q: int64 = ident[int64](w)", "", 0, ""},
          {"qualified", "let q: int64 = call_forms_lib.ident[int64](w)", "", 0,
           ""},
          {"type static", "let q: int64 = point.ident[int64](w)", "", 0, ""},
          {"builtin static", "let q: int64 = int64.ident[int64](w)", "", 0, ""},
          {"generic static", "let q: int64 = wrap[int32].ident[int64](w)", "",
           0, ""},
          {"method", "let q: int64 = p.m_ident[int64](w)", "", 0, ""},
          {"ufcs", "let q: int64 = p.u_ident[int64](w)", "", 0, ""},
      });
  // A literal argument takes the bracketed type; `3000000000` fits `int64`
  // only (todo 70).
  run_call_forms(
      "explicit type argument, wide literal",
      {
          {"bare", "let q = ident[int64](3000000000)", "", 0, ""},
          {"qualified", "let q = call_forms_lib.ident[int64](3000000000)", "",
           0, ""},
          {"type static", "let q = point.ident[int64](3000000000)", "", 0, ""},
          {"builtin static", "let q = int64.ident[int64](3000000000)", "", 0,
           ""},
          {"generic static", "let q = wrap[int32].ident[int64](3000000000)", "",
           0, ""},
          // The block's `T` is read off `wrap[int64]` before the argument is
          // checked, so the literal is checked against `int64`, not a bracket.
          {"generic static, impl parameter",
           "let q = wrap[int64].new(3000000000)", "", 0, ""},
          {"method", "let q = p.m_ident[int64](3000000000)", "", 0, ""},
          {"ufcs", "let q = p.u_ident[int64](3000000000)", "", 0, ""},
      });
  // A trait static with its own type parameter, `static def conv[U](v: U) ->
  // U`, reached through a bound: `U` is solved at the template, so the
  // result is what the arguments or the brackets make it (todo 71).
  run_call_forms(
      "trait static with its own type parameter",
      {
          {"trait static, through a bound, inferred", "",
           "def g[T: maker](v: int32) -> int32:\n    let q = T.conv(v)\n    "
           "return q\n",
           0, ""},
          {"trait static, through a bound, explicit", "",
           "def g[T: maker](v: int64) -> int64:\n    return T.conv[int64](v)\n",
           0, ""},
          {"trait static, through a bound, explicit, wide literal", "",
           "def g[T: maker]() -> int64:\n    return "
           "T.conv[int64](3000000000)\n",
           0, ""},
          {"trait static, through a bound, explicit against the arguments", "",
           "def g[T: maker](v: int32) -> int64:\n    return T.conv[int64](v)\n",
           1,
           "`conv`'s `U` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
      });
}

auto test_call_forms_through_a_bound() -> void {
  // A trait method or static reached through a bound on a type parameter
  // goes through the same stages as every other form: its own parameters are
  // solved at the template, brackets are bound or refused, and its own
  // bounds are checked at the template.
  run_call_forms(
      "call through a bound",
      {
          {"bound method, inferred", "",
           "def g[T: picker](x: T, v: int32) -> int32:\n    return x.pick(v)\n",
           0, ""},
          {"bound method, explicit", "",
           "def g[T: picker](x: T) -> int64:\n"
           "    return x.pick[int64](3000000000)\n",
           0, ""},
          {"bound method, explicit against the arguments", "",
           "def g[T: picker](x: T, v: int32) -> int64:\n"
           "    return x.pick[int64](v)\n",
           1,
           "`pick`'s `U` is given as `int64` in brackets, but the arguments "
           "make it `int32`"},
          {"bound method, brackets on a non-generic method", "",
           "def g[T: picker](x: T) -> int32:\n    return x.plain[int64]()\n", 1,
           "takes no compile-time parameters"},
          {"bound static, own bound unmet at the template", "",
           "def g[T: picker, V](v: V) -> V:\n    return T.narrow(v)\n", 1,
           "`narrow` needs `U: numeric`, and nothing says this function's `V` "
           "is "
           "one"},
          {"bound static, own bound met", "",
           "def g[T: picker](v: int32) -> int32:\n    return T.narrow(v)\n", 0,
           ""},
          // `self` in the brackets is the caller's own `self` type, not the
          // bound's parameter, though the trait's signature reads `self` as
          // `T`.
          {"bound method, `self` in brackets inside a method", "",
           "type selfie = { n: int32 }\n\n"
           "extend selfie:\n"
           "    def g[T: picker](self, x: T) -> selfie:\n"
           "        return x.pick[self](selfie { n: 1 })\n",
           0, ""},
      });
}

auto test_call_forms_missing_callee() -> void {
  run_call_forms(
      "missing callee",
      {
          {"bare", "let q = nope(1)", "", 1, "undefined name `nope`"},
          {"type static", "let q = point.nope(1)", "", 1,
           "`point` has no static function `nope`"},
          {"builtin static", "let q = int64.nope(1)", "", 1,
           "`int64` has no static function `nope`"},
          {"generic static, bare", "let q = wrap.nope(1)", "", 1,
           "`wrap` has no static function `nope`"},
          {"method", "let q = p.nope(1)", "", 1,
           "no method `nope` on type `point`"},
          {"trait static, through a bound", "", g_nope, 1,
           "no static member `nope` on `T`"},
          {"qualified", "let q = call_forms_lib.nope(1)", "", 1,
           "module `call_forms_lib` has no `nope`"},
          {"generic static, explicit", "let q = wrap[int32].nope(1)", "", 1,
           "`wrap[int32]` has no static function `nope`"},
      });
}

// ---- One call pipeline: static members ------------------------------------

auto test_applied_static_checks_block_parameter() -> void {
  // `wrap[int32]` fixes the block's `T`, so `new` takes an `int32` and the
  // string is the argument's mistake, reported by the checker (todo 67).
  const auto analyzed = analyze_sources(
      {{.path = "applied_static.cn", .text = R"(module applied_static

type wrap[T] = { pub v: T }

extend[T] wrap[T]:
    static def new(v: T) -> wrap[T]:
        return wrap { v: v }

def main() -> int32:
    let good = wrap[int32].new(1)
    let bad = wrap[int32].new("s")
    return good.v
)"}});
  expect(analyzed.error_count == 1,
         "expected only the `str` argument to be rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "type mismatch: expected `int32`, found `str`",
                    "expected the argument to be checked against `int32`");
  expect_diagnostic(analyzed, "expected `int32` for this argument",
                    "expected the mismatch to point at the argument");
}

auto test_unresolved_bracket_type_reported_once() -> void {
  // A bracket naming an undefined type is reported, and a literal argument
  // is not then typed against the broken `list[<error>]` into a second
  // conflict (todo 70).
  const auto analyzed =
      analyze_sources({{.path = "bad_bracket.cn", .text = R"(module bad_bracket

def ident[T](v: T) -> T:
    return v

def main() -> int32:
    let b = ident[list[nope]](1)
    return 0
)"}});
  expect(analyzed.error_count == 1,
         "expected only the undefined type:\n" + analyzed.diagnostics);
  expect_diagnostic(analyzed, "undefined type `nope`",
                    "expected the undefined bracket type to be reported");
}

auto test_applied_type_value_call_is_reported() -> void {
  // A `self` method or a free function called on the type `wrap[int32]`
  // rather than on a value has no receiver. Both were once let through to
  // lowering ("no concrete checked type is available for this node").
  const auto analyzed = analyze_sources(
      {{.path = "applied_value_call.cn", .text = R"(module applied_value_call

type wrap[T] = { pub v: T }

extend wrap[int32]:
    def get(self) -> int32:
        return self.v

def helper(w: wrap[int32]) -> int32:
    return w.v

def main() -> int32:
    let a = wrap[int32].get()
    let b = wrap[int32].helper()
    return a + b
)"}});
  expect(analyzed.error_count == 2,
         "expected both calls on the type to be rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "`get` takes `self`, so it is called on a value of "
                    "`wrap[int32]`",
                    "expected the self method to ask for a value");
  expect_diagnostic(analyzed, "`wrap[int32]` has no static function `helper`",
                    "expected the free function to be reported as missing");
}

// ---- One call pipeline: free functions and UFCS --------------------------

auto test_binds_ufcs_explicit_type_argument() -> void {
  // The brackets name `T` outright, so the receiver `n: int32` contradicts
  // them, as it does for the bare `widen[int64](n)`.
  const auto analyzed = analyze_sources(
      {{.path = "ufcs_brackets.cn", .text = R"(module ufcs_brackets

def widen[T](x: T) -> T:
    return x

def main() -> int32:
    let n: int32 = 3
    let w = n.widen[int64]()
    return 0
)"}});
  expect(analyzed.error_count == 1,
         "expected the bracketed `T` on a UFCS call to be bound:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "`widen`'s `T` is given as `int64` in brackets, but the "
                    "arguments make it `int32`",
                    "expected the receiver to contradict the brackets");
}

auto test_rejects_ufcs_brackets_on_non_generic_function() -> void {
  const auto analyzed =
      analyze_sources({{.path = "ufcs_plain.cn", .text = R"(module ufcs_plain

def plain(x: int32) -> int32:
    return x

def main() -> int32:
    let n: int32 = 3
    let w = n.plain[int32]()
    return 0
)"}});
  expect(analyzed.error_count == 1,
         "expected brackets on a non-generic UFCS callee to be rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "`plain` takes no compile-time parameters, and this call "
                    "gives it 1 in brackets",
                    "expected the no-compile-time-parameters error");
}

auto test_missing_argument_note_points_into_callee_file() -> void {
  const auto analyzed = analyze_sources({
      {.path = "callee_file_lib.cn",
       .text = R"(module semantic_check_test.callee_file_lib

pub def two(a: int32, b: int32) -> int32:
    return a + b
)"},
      {.path = "callee_file_main.cn",
       .text = R"(module semantic_check_test.callee_file_main

use semantic_check_test.callee_file_lib.two

def main() -> int32:
    let x: int32 = 1
    let p = two(1)
    let q = x.two()
    return 0
)"},
  });
  expect(analyzed.error_count == 2,
         "expected the bare and the UFCS call to miss `b`:\n" +
             analyzed.diagnostics);
  const auto note = std::string_view("note: `two` is declared here");
  auto notes = 0;
  for (auto at = analyzed.diagnostics.find(note); at != std::string::npos;
       at = analyzed.diagnostics.find(note, at + note.size())) {
    const auto arrow = analyzed.diagnostics.find("--> ", at);
    expect(arrow != std::string::npos &&
               analyzed.diagnostics.compare(
                   arrow + 4, std::string_view("callee_file_lib.cn").size(),
                   "callee_file_lib.cn") == 0,
           "expected the \"declared here\" note in the callee's file:\n" +
               analyzed.diagnostics);
    ++notes;
  }
  expect(notes == 2, "expected a \"declared here\" note on both calls:\n" +
                         analyzed.diagnostics);
}

// ---- One call pipeline: receiver-style methods ----------------------------

auto test_receiver_style_method_checks() -> void {
  // `b.two(1)` and `b.bounded(v)` reach methods that take their receiver as
  // a first parameter (`b: bag[T]`) rather than `self`. The missing
  // argument's note points into the file that declares `two`; the bound
  // on `bounded`'s `U` is checked at the call and at a template that is
  // never instantiated, as it is for every other form.
  const auto analyzed = analyze_sources({
      {.path = "receiver_style_lib.cn",
       .text = R"(module semantic_check_test.receiver_style_lib

pub type bag[T] = { pub v: T }

extend[T] bag[T]:
    pub def two(b: bag[T], x: int32, y: int32) -> int32:
        return x + y
    pub def bounded[U: numeric](b: bag[T], v: U) -> U:
        return v
)"},
      {.path = "receiver_style_main.cn",
       .text = R"(module semantic_check_test.receiver_style_main

use semantic_check_test.receiver_style_lib.bag

def g[T](b: bag[int32], v: T) -> T:
    return b.bounded(v)

def main() -> int32:
    let b = bag[int32] { v: 1 }
    let p = b.two(1)
    let q = b.bounded("s")
    let r = b.bounded(2)
    return 0
)"},
  });
  expect(analyzed.error_count == 3,
         "expected the missing argument and both unmet bounds:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "missing argument `y` in call to `two`",
                    "expected the missing argument");
  const auto note = analyzed.diagnostics.find("note: `two` is declared here");
  const auto arrow = analyzed.diagnostics.find("--> ", note);
  expect(note != std::string::npos &&
             analyzed.diagnostics.compare(
                 arrow + 4, std::string_view("receiver_style_lib.cn").size(),
                 "receiver_style_lib.cn") == 0,
         "expected the \"declared here\" note in the callee's file:\n" +
             analyzed.diagnostics);
  expect_diagnostic(
      analyzed, "`bounded` needs `U: numeric`, and `str` does not satisfy it",
      "expected the bound checked at the call");
  expect_diagnostic(analyzed,
                    "`bounded` needs `U: numeric`, and nothing says this "
                    "function's `T` is one",
                    "expected the bound checked at the template");
}

// ---- One call pipeline: function values -----------------------------------

auto test_function_value_call_messages() -> void {
  // A function value's arguments are checked by the same stage as a named
  // function's, so arity errors use the declaration wording. Its parameters
  // have no names, so a missing one is numbered and a named argument is
  // refused.
  const auto analyzed = analyze_sources(
      {{.path = "fn_value_calls.cn", .text = R"(module fn_value_calls

type holder = { pub f: fn(int32, int32) -> int32 }

def main() -> int32:
    let add = (a: int32, b: int32) => a + b
    let x = add(1)
    let y = add(1, 2, 3)
    let z = add(a: 1, b: 2)
    let h = holder { f: add }
    let w = h.f(1)
    return 0
)"}});
  expect(analyzed.error_count == 4,
         "expected two arity errors and one named-argument error on `add`, "
         "and one arity error on `h.f`:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "missing argument `#2` in call to `add`",
                    "expected a missing argument on a local function value");
  expect_diagnostic(analyzed,
                    "too many arguments to `add`: expected 2, found 3",
                    "expected too many arguments on a function value");
  expect_diagnostic(
      analyzed, "`add` is a function value, so its arguments are positional",
      "expected a named argument to a function value refused");
  expect_diagnostic(analyzed, "missing argument `#2` in call to `f`",
                    "expected a missing argument on a function-typed field");
  expect(analyzed.diagnostics.find("is declared here") == std::string::npos,
         "expected no \"declared here\" note for a function value:\n" +
             analyzed.diagnostics);
}

auto test_borrowed_number_argument_hint_every_call_form() -> void {
  // A `&int32` passed where an `int32` is wanted is told to write `*`, on
  // every call form. Function values had the hint before the shared
  // argument stage and lost it there; the other forms never had it.
  const auto analyzed = analyze_sources(
      {{.path = "borrowed_arguments.cn", .text = R"(module borrowed_arguments

type counter = { pub n: int32 }

extend counter:
    def add(self, x: int32) -> int32:
        return self.n + x
    static def make(x: int32) -> counter:
        return counter { n: x }

def take(x: int32) -> int32:
    return x

def plus(a: int32, b: int32) -> int32:
    return a + b

def main() -> int32:
    let n: int32 = 4
    let r = &n
    let f: fn(int32) -> int32 = take
    let c = counter { n: 1 }
    let a = take(r)
    let b = f(r)
    let d = n.plus(r)
    let e = c.add(r)
    let g = counter.make(r)
    return 0
)"}});
  const auto hint = std::string_view{"this is a borrow, not a number"};
  auto count = 0;
  for (auto at = analyzed.diagnostics.find(hint); at != std::string::npos;
       at = analyzed.diagnostics.find(hint, at + hint.size())) {
    ++count;
  }
  expect(analyzed.error_count == 5 && count == 5,
         "expected each of the five calls to get the missing-`*` hint:\n" +
             analyzed.diagnostics);
}

auto test_ufcs_async_call_carries_its_arguments() -> void {
  // `c.spawn(t)` follows `t` back to the `async def` call that made it.
  // A UFCS call reaches `go` as surely as `go(x)` does, so its task carries
  // the receiver and nothing else (`async_calls_`); without the record the
  // spawn reports that it cannot tell what the task carries.
  const auto analyzed = analyze_sources({
      {.path = "ufcs_async_lib.cn",
       .text = R"(module semantic_check_test.ufcs_async_lib

pub async def go(x: int32) -> int32:
    return x
)"},
      {.path = "ufcs_async_main.cn",
       .text = R"(module semantic_check_test.ufcs_async_main

use semantic_check_test.ufcs_async_lib.go

async def main() -> int32:
    let x: int32 = 3
    crew c:
        let _ = c.spawn(go(x))
        let _ = c.spawn(x.go())
    return 0
)"},
  });
  expect_clean(analyzed, "expected the UFCS `async def` call to be known to "
                         "carry only its receiver");
}

auto test_async_receiver_carried_by_how_it_is_passed() -> void {
  // A task's receiver needs `share` only when the task borrows it through
  // `&`. Moved into a by-value first parameter, or lent through `mut self`
  // (a `&mut`, which moves with its referent), it needs `send`. `held` is
  // `share` but not `send`.
  const auto analyzed = analyze_sources(
      {{.path = "async_receiver.cn", .text = R"(module async_receiver

use std.mem.{alloc}

type held = { word: *mut usize }

impl share for held:

extend held:
    async def poke(mut self) -> int32:
        return 1
    async def peek(self) -> int32:
        return 2

machine def make_held() -> held:
    return held { word: alloc[usize](1) }

async def take(h: held) -> int32:
    return 1

async def look(h: &held) -> int32:
    return 2

async def main() -> int32:
    var a = make_held()
    let b = make_held()
    let d = make_held()
    crew c:
        let _ = c.spawn(on(pool, a.poke()))
        let _ = c.spawn(on(pool, b.peek()))
        let _ = c.spawn(on(pool, b.look()))
        let _ = c.spawn(on(pool, d.take()))
    return 0
)"}});
  expect(analyzed.error_count == 2,
         "expected the `mut self` and the by-value UFCS receiver to need "
         "`send`, and the two `&` receivers to pass:\n" +
             analyzed.diagnostics);
  const auto needle = std::string_view("`held` cannot be sent to another task");
  auto found = 0;
  for (auto at = analyzed.diagnostics.find(needle); at != std::string::npos;
       at = analyzed.diagnostics.find(needle, at + needle.size())) {
    ++found;
  }
  expect(found == 2, "expected both errors to say `held` cannot be sent:\n" +
                         analyzed.diagnostics);
}

auto test_async_bound_receiver_carried_by_trait_mode() -> void {
  // An `async` method called through a bound has a callee record naming
  // the trait's method, so the task's carrier reads the receiver's mode from
  // the trait (`mut self` moves with the task, `self` is lent through `&`).
  // Without the record each task was refused as a hidden carrier. The bounds
  // say the moved receiver may cross to another task and the lent one may
  // be read from several.
  const auto analyzed = analyze_sources({{.path = "async_bound_receiver.cn",
                                          .text = R"(module async_bound_receiver

trait worker:
    async def poke(mut self) -> int32
    async def peek(self) -> int32

async def run[S, H](s: S, h: H) -> int32 where S: worker + send, H: worker + share:
    var a = s
    let b = h
    crew c:
        let _ = c.spawn(on(pool, a.poke()))
        let _ = c.spawn(on(pool, b.peek()))
    return 0

async def main() -> int32:
    return 0
)"}});
  expect_clean(analyzed, "expected `async` calls through a bound to carry "
                         "their receiver by the trait's mode");
}

auto test_rejects_static_def_call_with_run_time_argument() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_static_def_with_run_time_argument.cn");
  expect(analyzed.error_count == 2,
         "expected the plain call and the `static for` call to be rejected");
  expect_diagnostic(analyzed,
                    "this call to the `static def` `score` cannot run at "
                    "compile time",
                    "expected the unfoldable `static def` call to be named");
}

auto test_dispatches_index_mut_borrow() -> void {
  // Not `analyze_test_data_file`: a bare error-count/diagnostic check here
  // could not fail on a broken dispatch. If `&mut w[0]` never reached
  // `index_mut` at all, `infer_unary`'s plain fallback (`ref_to(stripped,
  // true)`) would type `w[0]` as `int32` via the *read* `index_at` and the
  // whole expression as `&mut int32` -- an ordinary reference with no
  // annotation to contradict it, so the fixture would still check cleanly with
  // zero diagnostics either way. Only inspecting the recorded dispatch and the
  // expression's actual resolved type can tell the two apart.
  auto sources = cinder::source_manager{};
  auto diag = cinder::diagnostic_bag{};
  auto file_has_errors = std::vector<bool>{};
  auto ast_files = std::vector<cinder::ast::ptr<cinder::ast::file>>{};
  auto parsed_modules = std::vector<cinder::semantic::parsed_module>{};

  const auto test_data_dir =
      cinder::testing::find_test_data_dir("semantic_check_test");
  auto fixtures = prelude_fixtures();
  fixtures.push_back(source_fixture{
      .path = "accept_index_mut_dispatch.cn",
      .text = cinder::testing::load_test_data_file(
          test_data_dir.string(), "accept_index_mut_dispatch.cn"),
  });

  const cinder::ast::file *sample_file = nullptr;
  for (const auto &fixture : fixtures) {
    const auto file_id = sources.add_file(fixture.path, fixture.text);
    expect(file_id.has_value(), "expected fixture source to register");
    file_has_errors.resize(static_cast<size_t>(*file_id) + 1, false);

    const auto *file = sources.get(*file_id);
    expect(file != nullptr, "expected registered fixture source");
    auto lexer = cinder::lexer(file->source(), file->id(), diag);
    auto tokens = lexer.tokenize();
    auto parser = cinder::parser(std::move(tokens), file->id(), diag);
    auto ast_file = parser.parse_file();
    if (fixture.path == "accept_index_mut_dispatch.cn") {
      sample_file = ast_file.get();
    }
    parsed_modules.push_back(cinder::semantic::parsed_module{
        .file_id = *file_id, .ast_file = ast_file.get()});
    ast_files.push_back(std::move(ast_file));
  }
  expect(diag.error_count() == 0, "expected fixtures to parse cleanly");
  expect(sample_file != nullptr, "expected to find the sample fixture's AST");
  const auto &ast_file = *sample_file;

  const auto checked_ptr =
      check_keeping_records(parsed_modules, diag, file_has_errors);
  const auto &checked = *checked_ptr;
  if (diag.error_count() != 0) {
    std::cerr << cinder::diagnostic_renderer(sources, false).render_all(diag);
  }
  expect(diag.error_count() == 0,
         "expected `&mut w[i]` against an `index_mut` impl to check cleanly");

  expect(std::ranges::any_of(checked.places,
                             [](const auto &entry) {
                               return entry.second.at_mut.has_value();
                             }),
         "expected `&mut w[0]` to have been recorded as an `index_mut` "
         "dispatch");

  const cinder::ast::func_decl *borrow_it = nullptr;
  for (const auto &item : ast_file.items) {
    if (item != nullptr && item->kind == cinder::ast::node_kind::func_decl) {
      const auto &decl = dynamic_cast<const cinder::ast::func_decl &>(*item);
      if (decl.name == "borrow_it") {
        borrow_it = &decl;
        break;
      }
    }
  }
  expect(borrow_it != nullptr, "expected to find `borrow_it`'s declaration");
  expect(borrow_it->body_stmts.size() == 1,
         "expected `borrow_it`'s body to be a single `let` statement");

  const auto &let_stmt = dynamic_cast<const cinder::ast::let_stmt &>(
      *borrow_it->body_stmts.front());
  expect(let_stmt.initializer != nullptr,
         "expected `let c = &mut w[0]` to have an initializer");

  const auto it = checked.node_types.find(let_stmt.initializer.get());
  expect(it != checked.node_types.end(),
         "expected `&mut w[0]`'s resolved type to be persisted");
  const auto &entry = checked.types.entry(it->second);
  expect(entry.kind == cinder::semantic::type_kind::ref_kind && entry.is_mut,
         "expected `&mut w[0]` to resolve to `at_mut`'s `&mut T`");
}

auto test_accepts_intrinsic_decl() -> void {
  const auto analyzed = analyze_test_data_file("accept_intrinsic_decl.cn");
  expect_clean(analyzed,
               "expected recognized, fully-annotated intrinsic decls to check "
               "cleanly");
}

auto test_reports_unknown_intrinsic() -> void {
  const auto analyzed = analyze_test_data_file("report_unknown_intrinsic.cn");
  expect(analyzed.error_count > 0, "expected unknown intrinsic to fail");
  expect_diagnostic(analyzed, "is not a recognized intrinsic",
                    "expected unknown-intrinsic diagnostic");
  expect_diagnostic(analyzed, "did you mean `rt_write`?",
                    "expected a did-you-mean suggestion for `rt_writ`");
}

auto test_reports_unannotated_intrinsic() -> void {
  const auto analyzed =
      analyze_test_data_file("report_unannotated_intrinsic.cn");
  expect(analyzed.error_count > 0,
         "expected unannotated intrinsic parameter to fail");
  expect_diagnostic(analyzed, "must annotate every parameter",
                    "expected missing-annotation diagnostic");
}

auto test_accepts_generator_yields_typed_values() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_generator_yields_typed_values.cn");
  expect_clean(analyzed, "expected a well-typed generator to check cleanly");
}

auto test_accepts_for_loop_over_generator() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_for_loop_over_generator.cn");
  expect_clean(
      analyzed,
      "expected `for x in <generator>` to check cleanly, binding `x` to "
      "the generator's item type");
}

auto test_reports_yield_outside_generator() -> void {
  const auto analyzed =
      analyze_test_data_file("report_yield_outside_generator.cn");
  expect(analyzed.error_count > 0,
         "expected `yield` outside a generator to fail");
  expect_diagnostic(analyzed, "`yield` outside a `generator def` body",
                    "expected a yield-outside-generator diagnostic");
}

auto test_reports_generator_missing_return_type() -> void {
  const auto analyzed =
      analyze_test_data_file("report_generator_missing_return_type.cn");
  expect(analyzed.error_count > 0,
         "expected a generator with no declared return type to fail");
  expect_diagnostic(analyzed, "must declare a `some iterator[T]` return type",
                    "expected a missing-generator-return-type diagnostic");
}

auto test_reports_generator_yield_type_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_generator_yield_type_mismatch.cn");
  expect(analyzed.error_count > 0, "expected a mismatched yield value to fail");
  expect_diagnostic(analyzed, "expected `int32`, found `str`",
                    "expected a yield type-mismatch diagnostic");
}

auto test_reports_generator_return_with_value() -> void {
  const auto analyzed =
      analyze_test_data_file("report_generator_return_with_value.cn");
  expect(analyzed.error_count > 0,
         "expected `return <value>` inside a generator to fail");
  expect_diagnostic(analyzed,
                    "`return <value>` is not allowed inside a `generator def`",
                    "expected a return-with-value-in-generator diagnostic");
}

auto test_reports_generator_postcondition() -> void {
  const auto analyzed =
      analyze_test_data_file("report_generator_postcondition.cn");
  expect(analyzed.error_count > 0,
         "expected a `post` condition on a `generator def` to fail");
  expect_diagnostic(
      analyzed,
      "a `post` condition cannot be written on the `generator def` `counter`",
      "expected the diagnostic to name the generator the `post` is on");
  expect_diagnostic(analyzed, "a generator has no single result to describe",
                    "expected the diagnostic to explain why");
  // The `pre` on the same declaration keeps its ordinary meaning — only the
  // `post` face is refused, so the refusal is the *only* error reported.
  expect(analyzed.error_count == 1,
         "expected the generator's `pre` to be accepted, leaving the rejected "
         "`post` as the sole error");
}

auto test_reports_existential_type_outside_generator() -> void {
  // `some iterator[T]` is a perfectly legal *general* existential return
  // type now (not only generator sugar) — but `yield` still requires a
  // real `generator def`, and a bare `yield 1` gives this function no
  // concrete value to back the existential type with either, so it still
  // fails, just via two different (and more specific) diagnostics than the
  // old blanket "only supported on generator def" rejection.
  const auto analyzed =
      analyze_test_data_file("report_existential_type_outside_generator.cn");
  expect(analyzed.error_count > 0,
         "expected `yield` outside a generator, with no concrete return "
         "value, to fail");
  expect_diagnostic(analyzed, "`yield` outside a `generator def` body",
                    "expected a yield-outside-generator diagnostic");
  expect_diagnostic(analyzed,
                    "could not infer a concrete return type for `counter`",
                    "expected a no-concrete-value diagnostic");
}

auto test_accepts_existential_return_type() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_existential_return_type.cn");
  expect_clean(analyzed,
               "expected a general `some Trait` return type, backed by a real "
               "impl, to check cleanly");
}

auto test_accepts_existential_return_type_combined_bounds() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_existential_return_type_combined_bounds.cn");
  expect_clean(
      analyzed,
      "expected `some A + B` and a chained call staying opaque to check "
      "cleanly");
}

auto test_reports_existential_return_type_in_parameter() -> void {
  const auto analyzed =
      analyze_test_data_file("report_existential_return_type_in_parameter.cn");
  expect(analyzed.error_count > 0,
         "expected `some Trait` in parameter position to fail");
  expect_diagnostic(
      analyzed,
      "`some Trait[Args]` is only supported as a function's return type",
      "expected an existential-not-allowed-here diagnostic");
}

auto test_reports_concept_after_some() -> void {
  const auto analyzed = analyze_test_data_file("report_concept_after_some.cn");
  expect(analyzed.error_count == 14,
         "expected each wrong use of a concept after `some` to fail once");
  for (const auto *wrong : {
           "`float64` is not `integer` as the bound promises",
           "`str` is not `integer` as the bound promises",
           "`bool` is not `addable` as the bound promises",
           "`nothing` is not a known trait or concept",
           "`int32` is not a known trait or concept",
           "`int32` is not `float` as the bound promises",
           "expected `int32`, found `some show + integer`",
           "the literal `1.5` cannot be a `some show + integer`",
           "`takes` needs `T: float`, and `some show + integer` does not",
           "`+` on `some show + integer` needs another `some show + integer`, "
           "found `some show`",
           "`+` on `some show` needs `some show` to implement `add`",
           "`+` on `some show + integer` needs another `some show + integer`, "
           "found `int32`",
           "the literal `1000` cannot be a `some show + integer`",
           "the literal `7` matches a number, but this value is a `some show`",
       }) {
    expect_diagnostic(analyzed, wrong, wrong);
  }
}

auto test_reports_borrow_where_ownership_is_taken() -> void {
  const auto analyzed =
      analyze_test_data_file("report_borrow_where_ownership_is_taken.cn");
  expect(analyzed.error_count == 5,
         "expected a borrow to be refused where the bound takes ownership, "
         "and nowhere else");
  for (const auto *wrong : {
           "needs `T: closes`, and `&door` does not satisfy it",
           "needs `T: closes`, and `&mut door` does not satisfy it",
           "needs `C: into_iterator[door]`, and `&list[door]` does not",
           "needs `C: into_iterator[door]`, and `&array[door, 1]` does not",
           "nothing says this function's `&U` is one",
           "`&U` only lends the value, and `closes` can take it",
           "`&door` only lends the value, and `closes` can take it",
       }) {
    expect_diagnostic(analyzed, wrong, wrong);
  }
}

// `&t` meets the traits `t` does, so a block for a reference says nothing a
// block for `t` does not, and its methods could not be called.
auto test_reports_block_for_reference() -> void {
  const auto analyzed = analyze_test_data_file("report_block_for_reference.cn");
  expect(analyzed.error_count == 4,
         "expected each `impl` and `extend` for a reference to be reported");
  for (const auto *wrong : {
           "cannot be for a reference, like `&bag`",
           "cannot be for a reference, like `&mut bag`",
           "cannot be for a reference, like `&T`",
           "Write the block for `bag`.",
       }) {
    expect_diagnostic(analyzed, wrong, wrong);
  }
}

// A loop copies the elements out of a borrowed collection, so a borrow meets
// `into_iterator`. `into_iter` itself has nothing it may take.
auto test_reports_into_iter_of_a_borrow() -> void {
  const auto analyzed =
      analyze_test_data_file("report_into_iter_of_a_borrow.cn");
  expect(analyzed.error_count == 1,
         "expected `into_iter` to be reported for the borrow and not for the "
         "value or the loop");
  expect_diagnostic(analyzed,
                    "`into_iter` takes the value for itself, and a "
                    "`&list[int32]` only lends it",
                    "expected the message to name the method and the borrow");
  expect_diagnostic(analyzed, "instantiated from here",
                    "expected a note at the call that lends the list");
}

// The result of a function checked per instance has a type in a generic
// caller, so a wrong annotation is reported there without an instance.
auto test_reports_result_of_function_checked_per_instance() -> void {
  const auto analyzed = analyze_test_data_file(
      "report_result_of_function_checked_per_instance.cn");
  expect(analyzed.error_count == 1,
         "expected the annotation to be reported in `wrong` and not in "
         "`right`:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "expected `int32`, found `T`",
                    "expected the result to be a `T` in the template");
}

// A mistake that only the caller's type parameter causes is not one in the
// program, and a chain of copies that never ends is given up.
auto test_accepts_function_that_fails_for_type_parameter() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_function_checked_per_instance_fails_for_parameter.cn");
  expect(analyzed.error_count == 0,
         "expected the callers to be checked in their instances:\n" +
             analyzed.diagnostics);
}

auto test_reports_existential_bound_not_satisfied() -> void {
  const auto analyzed =
      analyze_test_data_file("report_existential_bound_not_satisfied.cn");
  expect(analyzed.error_count > 0,
         "expected a concrete type missing the bound trait to fail");
  expect_diagnostic(analyzed, "`box_thing` does not implement `describable`",
                    "expected an existential-bound-not-satisfied diagnostic");
}

auto test_reports_existential_return_type_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_existential_return_type_mismatch.cn");
  expect(analyzed.error_count > 0,
         "expected two branches returning different concrete types to fail");
  expect_diagnostic(analyzed,
                    "existential return branches have mismatched "
                    "types",
                    "expected an existential-return-mismatch diagnostic");
}

auto test_reports_existential_method_not_in_bound() -> void {
  const auto analyzed =
      analyze_test_data_file("report_existential_method_not_in_bound.cn");
  expect(analyzed.error_count > 0,
         "expected field access on an opaque existential value to fail");
  expect_diagnostic(analyzed, "no field `n` on the existential type",
                    "expected an existential-field-access diagnostic");
}

// ==========================================================================
//  Higher-kinded traits
// ==========================================================================

auto test_accepts_higher_kinded_functor_monad() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_higher_kinded_functor_monad.cn");
  expect_clean(analyzed,
               "expected the spec functor/monad program (HK traits, impls for "
               "`option`, and calls through them) to check cleanly");
}

auto test_reports_hk_impl_target_wrong_kind() -> void {
  const auto analyzed =
      analyze_test_data_file("report_hk_impl_target_wrong_kind.cn");
  expect(analyzed.error_count > 0,
         "expected `impl functor for point` (a plain type) to be rejected");
  expect_diagnostic(analyzed, "impl target has the wrong kind",
                    "expected the wrong-kind impl-target diagnostic");
}

auto test_reports_hk_ctor_arity_mismatch() -> void {
  const auto analyzed =
      analyze_test_data_file("report_hk_ctor_arity_mismatch.cn");
  expect(analyzed.error_count > 0,
         "expected `impl functor for result` (arity 2 vs required 1) to be "
         "rejected");
  expect_diagnostic(analyzed, "type constructor of the wrong kind",
                    "expected the constructor-arity kind diagnostic");
}

auto test_reports_hk_param_wrong_arity() -> void {
  const auto analyzed =
      analyze_test_data_file("report_hk_param_wrong_arity.cn");
  expect(analyzed.error_count > 0,
         "expected `F[A, B]` where `F` was declared `F[_]` to be rejected");
  expect_diagnostic(analyzed, "expects 1 type argument, found 2",
                    "expected the parameter-application arity diagnostic");
}

auto test_reports_hk_plain_param_applied() -> void {
  const auto analyzed =
      analyze_test_data_file("report_hk_plain_param_applied.cn");
  expect(analyzed.error_count > 0,
         "expected `T[int32]` where `T` is an ordinary parameter to be "
         "rejected");
  expect_diagnostic(analyzed,
                    "kind mismatch: applying an ordinary type parameter",
                    "expected the kind-* application diagnostic");
}

auto test_reports_hk_param_used_as_type() -> void {
  const auto analyzed =
      analyze_test_data_file("report_hk_param_used_as_type.cn");
  expect(analyzed.error_count > 0,
         "expected bare `F` where `F` was declared `F[_]` to be rejected");
  expect_diagnostic(analyzed, "higher-kinded parameter used as a type",
                    "expected the bare-constructor-parameter diagnostic");
}

// ==========================================================================
//  Modules as compile-time values: signatures and functors
// ==========================================================================

auto test_accepts_wellformed_signature_and_functor() -> void {
  // A signature, a module that satisfies it, and a functor bounded by it all
  // check without well-formedness errors. (The `use` instantiation itself
  // reports "elaboration pending", so it is checked separately below.)
  const auto analyzed = analyze_sources({{
      .path = "sig_ok.cn",
      .text = read_program("accepts_wellformed_signature_and_functor.cn"),
  }});
  expect_clean(analyzed,
               "expected a well-formed signature + satisfying module + functor "
               "declaration to check cleanly");
}

auto test_reports_module_missing_signature_member() -> void {
  const auto analyzed = analyze_sources({{
      .path = "sig_missing.cn",
      .text = read_program("reports_module_missing_signature_member.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a module missing a required signature member to be "
         "rejected at instantiation");
  expect_diagnostic(analyzed, "does not satisfy signature `backend`",
                    "expected the structural-satisfaction failure header");
  expect_diagnostic(analyzed, "missing function `close`",
                    "expected the specific missing-member note");
}

auto test_reports_signature_member_not_pub() -> void {
  const auto analyzed = analyze_sources({{
      .path = "sig_priv.cn",
      .text = read_program("reports_signature_member_not_pub.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a non-`pub` signature member to be rejected");
  expect_diagnostic(analyzed, "not `pub`",
                    "expected the visibility-failure note");
}

auto test_reports_signature_member_type_mismatch() -> void {
  // The module provides `connect` with the right name/arity/visibility but the
  // wrong parameter type (`int32` where the signature requires `str`). Deep
  // type-equality under the abstract-type binding must reject it.
  const auto analyzed = analyze_sources({{
      .path = "sig_type_mismatch.cn",
      .text = read_program("reports_signature_member_type_mismatch.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a module whose member type mismatches the signature to be "
         "rejected");
  expect_diagnostic(analyzed, "does not satisfy signature `backend`",
                    "expected the structural-satisfaction failure header");
  expect_diagnostic(analyzed, "parameter 1 has type",
                    "expected the parameter-type-mismatch note");
}

auto test_reports_signature_return_type_mismatch() -> void {
  // Right name/arity/params but the wrong return type: signature requires
  // `-> conn`, the module returns `-> str`.
  const auto analyzed = analyze_sources({{
      .path = "sig_ret_mismatch.cn",
      .text = read_program("reports_signature_return_type_mismatch.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a return-type mismatch against the signature to be "
         "rejected");
  expect_diagnostic(analyzed, "returns `str`, but the signature requires",
                    "expected the return-type-mismatch note");
}

auto test_reports_unknown_functor_instantiation() -> void {
  const auto analyzed = analyze_sources({{
      .path = "sig_unknown.cn",
      .text = read_program("reports_unknown_functor_instantiation.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected instantiating an unknown functor to be rejected");
  expect_diagnostic(analyzed, "no parameterized module named `nonexistent`",
                    "expected the unknown-functor diagnostic");
}

auto test_materializes_functor_and_resolves_alias() -> void {
  // `use audited[postgres] as db` materializes the instantiated module; a
  // call through the alias resolves and type-checks, and the functor body's
  // `DB.conn` projection resolves to postgres's concrete `conn`.
  const auto analyzed = analyze_sources({{
      .path = "mat_ok.cn",
      .text = read_program("materializes_functor_and_resolves_alias.cn"),
  }});
  expect_clean(
      analyzed,
      "expected a materialized functor instantiation and a call through "
      "its alias to check cleanly");
}

auto test_functor_body_impl_and_extend_members_check() -> void {
  // A functor body declares a local `type`, an `impl` of a trait for it, and
  // an `extend` block adding an inherent method — plus a `def` that calls both
  // through a value of the local type. All must materialize, register into the
  // method table/coherence, and check cleanly per instantiation.
  const auto analyzed = analyze_sources({{
      .path = "mat_impl.cn",
      .text = read_program("functor_body_impl_and_extend_members_check.cn"),
  }});
  expect_clean(
      analyzed,
      "expected a functor body with `impl`/`extend` on a local type to "
      "materialize and check cleanly");
}

auto test_functor_body_impl_coherence_across_instantiations() -> void {
  // Two instantiations of a functor that implements a trait for its own local
  // type must NOT collide in coherence: each instantiation clones the local
  // type into a distinct synthetic module, so the (trait, type) coherence key
  // differs. This would be a false "duplicate implementation" if the impls
  // shared a coherence key.
  const auto analyzed = analyze_sources({{
      .path = "mat_coherence.cn",
      .text =
          read_program("functor_body_impl_coherence_across_instantiations.cn"),
  }});
  expect_clean(
      analyzed,
      "expected two functor instantiations each implementing a trait for "
      "their own local type to be coherent (no false duplicate)");
}

auto test_impl_type_param_substituted_at_call_site() -> void {
  // G1: an `impl` block's own type parameter is in scope over its methods'
  // signatures without appearing on the method's `type_params`. Resolving
  // `def get(self) -> T` against the method's parameters alone left `T`
  // unresolvable, and the call's type came back as "unknown" — which unifies
  // with everything, so binding the result to a `str` was accepted in
  // silence. The bug here is a *missing* diagnostic, so what is asserted is
  // that the mismatch is now reported.
  const auto analyzed = analyze_sources({{
      .path = "impl_type_param.cn",
      .text = read_program("impl_type_param_substituted_at_call_site.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected `let s: str = h.get()` on a `holder[int32]` to be rejected "
         "— the impl's `T` must be solved to `int32` from the receiver");
  expect(analyzed.diagnostics.find("expected `str`, found `int32`") !=
             std::string::npos,
         std::format("expected a concrete `str`/`int32` mismatch, got: {}",
                     analyzed.diagnostics));
}

auto test_impls_on_distinct_instantiations_are_coherent() -> void {
  // Two impls of one trait on one generic type conflict only when their
  // targets can be the same type. Two genuinely different concrete types are
  // what the reference explicitly permits ("no two can apply to the same
  // concrete type").
  const auto analyzed = analyze_sources({{
      .path = "instantiation_coherence.cn",
      .text = read_program("impls_on_distinct_instantiations_are_coherent.cn"),
  }});
  expect_clean(
      analyzed,
      std::format("expected impls for `boxed[int32]` and `boxed[int64]` to "
                  "coexist — they are different concrete types, got: {}",
                  analyzed.diagnostics));
}

auto test_overlapping_generic_impl_still_conflicts() -> void {
  // The other direction, and the reason the conflict test stayed
  // conservative: a blanket impl and a concrete one for the same declaration
  // *do* both apply to `boxed[int32]`, so relaxing the key must not let this
  // through. Without this case, `impl_targets_overlap` could be weakened to
  // plain type-id equality and the suite would stay green.
  const auto analyzed = analyze_sources({{
      .path = "overlapping_impl.cn",
      .text = read_program("overlapping_generic_impl_still_conflicts.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a blanket `impl[T] ... for boxed[T]` to conflict with a "
         "concrete `impl ... for boxed[int32]` — both apply to `boxed[int32]`");
  expect(analyzed.diagnostics.find("duplicate implementation") !=
             std::string::npos,
         std::format("expected a duplicate-implementation diagnostic, got: {}",
                     analyzed.diagnostics));
}

auto test_functor_type_projection_resolves_concretely() -> void {
  // A `DB.conn` projection must resolve to the argument module's *concrete*
  // type (`postgres.conn` == int32), not silently to `k_unknown` — otherwise
  // a type error inside the functor body would go unreported (and lowering
  // would later choke on the un-typed nodes). Returning a `str` where the
  // projection demands an `int32` must be diagnosed.
  const auto analyzed = analyze_sources({{
      .path = "mat_proj.cn",
      .text = read_program("functor_type_projection_resolves_concretely.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a `str` body under a `DB.conn` (int32) return to be "
         "rejected, proving the projection resolves concretely");
}

auto test_functor_body_type_and_static_members_check() -> void {
  // A functor body may declare `type` and `static` members alongside `def`s;
  // `type row = DB.conn` projects through the parameter and a `static` is a
  // required constant. All are cloned and checked per instantiation.
  const auto analyzed = analyze_sources({{
      .path = "mat_members.cn",
      .text = read_program("functor_body_type_and_static_members_check.cn"),
  }});
  expect_clean(
      analyzed,
      "expected a functor with `type`/`static` members to check cleanly");
}

auto test_functor_instantiation_arity_mismatch() -> void {
  const auto analyzed = analyze_sources({{
      .path = "mat_arity.cn",
      .text = read_program("functor_instantiation_arity_mismatch.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a wrong-arity functor instantiation to be rejected");
  expect_diagnostic(analyzed, "takes 1 argument(s), but 2 were supplied",
                    "expected the arity-mismatch diagnostic");
}

/// The parenthesis-free `for k, v in pairs` head used to bind every name to
/// `k_unknown_type`, which unifies with everything — so a body using a loop
/// variable at the wrong type was accepted in silence, and the loop was then
/// lowered against a type nobody had checked. Asserting a *rejection* here is
/// the point: the previous behavior was "compiles cleanly", not "wrong
/// diagnostic".
auto test_bare_for_names_bind_tuple_components() -> void {
  const auto analyzed = analyze_sources({{
      .path = "for_bare.cn",
      .text = read_program("bare_for_names_bind_tuple_components.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected `v` to be bound as int32, not as an unknown type");
  expect_diagnostic(analyzed, "expected `str`, found `int32`",
                    "expected the loop variable to carry its component type");
}

auto test_for_head_arity_must_match_element() -> void {
  const auto analyzed = analyze_sources({{
      .path = "for_arity.cn",
      .text = read_program("for_head_arity_must_match_element.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected three loop variables over a 2-tuple to be rejected");
  expect_diagnostic(analyzed, "but each element of",
                    "expected the loop-head arity diagnostic");
}

auto test_for_head_cannot_split_a_non_tuple() -> void {
  const auto analyzed = analyze_sources({{
      .path = "for_non_tuple.cn",
      .text = read_program("for_head_cannot_split_a_non_tuple.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected splitting a non-tuple element to be rejected");
  expect_diagnostic(analyzed, "is not a tuple",
                    "expected the non-tuple loop-head diagnostic");
}

/// UFCS: a free function is callable with method syntax, and the receiver
/// really does fill the *first* parameter — `label` takes a second argument
/// of a different type, so routing the receiver into the wrong slot would
/// be a type error rather than a silent success.
///
/// The receiver is a struct, not an `int32`, for the reason spelled out on
/// `test_ufcs_skips_private_functions_in_other_modules`: on a builtin
/// receiver an unresolved method is silently `unknown`, so this assertion
/// would hold there even with UFCS removed outright.
auto test_free_function_callable_as_method() -> void {
  const auto analyzed = analyze_sources({{
      .path = "ufcs_basic.cn",
      .text = read_program("free_function_callable_as_method.cn"),
  }});
  expect_clean(analyzed, "expected a free function to be callable as a method");
}

/// The safety property the whole feature rests on: UFCS is the last arm, so
/// a free function of the same name can never take a call away from a real
/// method. Asserting the *return type* is what makes this able to fail — if
/// the free `tag` won, `s` would be `str` and the `int32` annotation would
/// be the error this expects not to see.
auto test_method_wins_over_ufcs() -> void {
  const auto analyzed = analyze_sources({{
      .path = "ufcs_shadow.cn",
      .text = read_program("method_wins_over_ufcs.cn"),
  }});
  expect_clean(analyzed,
               "expected the inherent method to win over the UFCS candidate");
}

/// Two visible free functions both accepting the receiver is the user's to
/// resolve — there is deliberately no most-specific tie-break.
auto test_ufcs_ambiguity_is_an_error() -> void {
  const auto analyzed = analyze_sources({
      {
          .path = "amb_a.cn",
          .text = read_program("ufcs_ambiguity_is_an_error_1.cn"),
      },
      {
          .path = "amb_b.cn",
          .text = read_program("ufcs_ambiguity_is_an_error_2.cn"),
      },
      {
          .path = "amb_main.cn",
          .text = read_program("ufcs_ambiguity_is_an_error_3.cn"),
      },
  });
  expect(analyzed.error_count > 0,
         "expected an ambiguous UFCS call to be rejected");
  expect_diagnostic(analyzed, "is ambiguous here",
                    "expected the UFCS ambiguity diagnostic");
}

/// `self` has the type the method is on, and shows whether it borrows.
auto test_self_of_the_wrong_type_is_an_error() -> void {
  const auto analyzed = analyze_sources({{
      .path = "self_type.cn",
      .text = read_program("self_of_the_wrong_type.cn"),
  }});
  for (const auto *needle :
       {"`self` of `other` has type `int32`, but the method is on `bag`",
        "the type of `self` hides that `hidden` borrows it",
        "`self` of `lent_twice` has type `&&bag`"}) {
    expect_diagnostic(analyzed, needle, "expected a wrong `self` type");
  }
  expect(analyzed.error_count == 3,
         "expected only the three wrong types of `self` to be rejected");
}

/// An impl's method takes its receiver as the trait's does.
auto test_self_mode_differs_from_trait_is_an_error() -> void {
  const auto analyzed = analyze_sources({{
      .path = "self_mode.cn",
      .text = read_program("self_mode_differs_from_trait.cn"),
  }});
  for (const auto *needle :
       {"method `close` takes `self`, but trait `closer` declares it with "
        "`self: self`",
        "method `peek` takes `self: self`, but trait `closer` declares it with "
        "`self`",
        "method `into_iter` takes `self`, but trait `into_iterator` declares "
        "it with `self: self`"}) {
    expect_diagnostic(analyzed, needle, "expected a receiver mismatch");
  }
  expect(analyzed.error_count == 3,
         "expected only the three receivers that differ from the trait");
}

/// A `&mut` first parameter against a non-`mut` binding is a hard error,
/// never a silently skipped candidate — otherwise `v.iter_mut()` on a `let`
/// collapses into a baffling "no method `iter_mut`", which is the opposite
/// of what the user needs to be told.
auto test_ufcs_mut_receiver_must_be_mutable() -> void {
  const auto analyzed = analyze_sources({{
      .path = "ufcs_mut.cn",
      .text = read_program("ufcs_mut_receiver_must_be_mutable.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a `&mut` UFCS receiver on a `let` binding to be rejected");
  expect_diagnostic(analyzed, "needs to mutate its receiver",
                    "expected the immutable-receiver diagnostic");
}

/// The name exists but nothing accepts this receiver — the message a
/// forgotten `.iter()` produces, and the one worth getting right.
/// An unknown method on a *builtin* receiver is an error, and suggests the
/// method that was probably meant.
///
/// This used to be silent. A user-defined receiver has always reported "no
/// method `x` on type `y`", but a builtin one fell through every lookup and
/// returned `k_unknown_type` with no diagnostic — and because
/// `k_unknown_type` deliberately unifies with everything so one gap does not
/// cascade, the bad call then propagated quietly through whatever consumed
/// it. Two committed fixtures were calling a `str` method that did not exist
/// anywhere, and checked "cleanly".
auto test_unknown_method_on_builtin_receiver_is_reported() -> void {
  const auto analyzed = analyze_sources({{
      .path = "builtin_unknown_method.cn",
      .text = read_program("unknown_method_on_builtin_receiver_is_reported.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected an unknown method on a `list` receiver to be rejected");
  expect_diagnostic(analyzed, "no method `pusk` on type `list[int32]`",
                    "expected the unknown-method error to name the builtin "
                    "receiver's full type");
  expect_diagnostic(analyzed, "did you mean `push`?",
                    "expected a suggestion drawn from the builtin method set");
}

/// The suggestion pool includes `extend` methods on the builtin, not just the
/// compiler's own inherent ones — otherwise a near-miss on a standard-library
/// method would report "no method" while listing an unrelated set.
auto test_builtin_method_suggestion_includes_extend_methods() -> void {
  const auto analyzed = analyze_sources({{
      .path = "builtin_extend_suggestion.cn",
      .text =
          read_program("builtin_method_suggestion_includes_extend_methods.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected an unknown method on a `str` receiver to be rejected");
  expect_diagnostic(analyzed, "did you mean `shout`?",
                    "expected an `extend` method to be offered as a "
                    "suggestion for a near-miss on a builtin receiver");
}

/// A method call on a value whose type is a type parameter is justified by a
/// bound or rejected at the line that makes it (ch. 19,
/// Bounded Generics, rule 2) — once, against `T`, and never again from the
/// instance.
///
/// The instance knows `T` is `int32`, but repeating the mistake there would
/// report it twice, the second time against a type the reader never wrote
/// and one level removed from their line. A template whose own check failed
/// is therefore never instantiated.
auto test_unknown_method_on_generic_receiver_reports_once() -> void {
  const auto analyzed = analyze_sources({{
      .path = "generic_receiver.cn",
      .text =
          read_program("unknown_method_on_generic_receiver_reports_once.cn"),
  }});
  expect(analyzed.error_count == 1,
         "an unknown method in a generic body should be reported exactly "
         "once, at the definition");
  expect_diagnostic(analyzed, "no method `whatever` on `T`",
                    "expected the error to name the type parameter the body "
                    "is written against");
  expect(analyzed.diagnostics.find("on type `int32`") == std::string::npos,
         "the instance must not repeat the template's mistake against the "
         "instantiated type");
}

/// A bound is what makes a method callable on `T`, and the help says which
/// bound: the one trait that declares the method, spelled with its
/// parameters so it can be written as-is.
auto test_method_on_type_param_needs_its_bound() -> void {
  const auto rejected = analyze_sources({{
      .path = "needs_bound.cn",
      .text = read_program("method_on_type_param_needs_its_bound_1.cn"),
  }});
  expect(rejected.error_count == 1,
         "calling `show` on an unbounded `T` should be one error");
  expect_diagnostic(rejected, "no method `show` on `T`",
                    "expected the unbounded call to be named");
  expect_diagnostic(rejected, "nothing is known about it",
                    "expected the note to say `T` has no bounds");
  expect_diagnostic(rejected, "`where T: show`",
                    "expected the help to name the bound that would fix it");

  const auto generic_trait = analyze_sources({{
      .path = "needs_generic_bound.cn",
      .text = read_program("method_on_type_param_needs_its_bound_2.cn"),
  }});
  expect_diagnostic(generic_trait, "`where I: iterator[T]`",
                    "expected a generic trait to be suggested with its "
                    "parameters, in a form that can be written as-is");

  const auto accepted = analyze_sources({{
      .path = "has_bound.cn",
      .text = read_program("method_on_type_param_needs_its_bound_3.cn"),
  }});
  expect_clean(accepted, "expected `where T: show` and `[T: show]` to make "
                         "`x.show()` legal");
}

/// A `string` branch and a `str` branch do not join: neither type can stand
/// for the other there, so the checker names `.to_string()` (ch. 7).
auto test_string_and_str_branches_do_not_join() -> void {
  const auto analyzed = analyze_sources({{
      .path = "string_branches.cn",
      .text = "module main\n"
              "def label(o: option[int32]) -> string:\n"
              "    let s = match o:\n"
              "        @some(i) => \"{i}\"\n"
              "        @none => \"none\"\n"
              "    return s\n"
              "def main() -> int32:\n"
              "    return label(@none).len() as int32\n",
  }});
  expect_diagnostic(analyzed,
                    "branches have mismatched types: `string` vs `str`",
                    "expected a `string` and a `str` branch to be rejected");
  expect_diagnostic(analyzed, "`.to_string()`",
                    "expected the help to name `.to_string()`");
}

/// Against an expected `str`, branches that all make a `string` join to one
/// `string`, lent as a `str` after the construct. A `str` branch and a
/// `string` branch still do not join, and the error points at the branch.
auto test_string_branches_join_against_expected_str() -> void {
  const auto accepted = analyze_sources({{
      .path = "string_branches_str.cn",
      .text = "module main\n"
              "def take(s: str) -> usize:\n"
              "    return s.len()\n"
              "def pick(i: int32) -> usize:\n"
              "    let n = take(if i > 0: \"q{i}\" else: \"r{i}\")\n"
              "    let m: str = match i:\n"
              "        0 => \"a{i}\"\n"
              "        _ => \"b{i}\"\n"
              "    return n\n"
              "def main() -> int32:\n"
              "    return pick(1) as int32\n",
  }});
  expect_clean(accepted, "expected `string` branches to join against an "
                         "expected `str`");

  const auto mixed = analyze_sources({{
      .path = "mixed_branches_str.cn",
      .text = "module main\n"
              "def main() -> int32:\n"
              "    let w: str = \"keep\"\n"
              "    let v: str = if true: w else: \"y{2}\"\n"
              "    return v.len() as int32\n",
  }});
  expect_diagnostic(mixed, "branches have mismatched types: `str` vs `string`",
                    "expected a `str` and a `string` branch to be rejected");
  expect_diagnostic(mixed, "4:35",
                    "expected the error to point at the `string` branch");
}

/// A `string` lends a `str` only as a whole value. Inside a `list`, an
/// `option`, a tuple, a reference or a function type, `string` and `str`
/// must match: these reached lowering as an internal compiler error, and a
/// `&mut list[str]` made from a `list[string]` could store a view where the
/// caller drops an owner.
auto test_string_does_not_lend_inside_a_type() -> void {
  const auto analyzed = analyze_sources({{
      .path = "string_inside_type.cn",
      .text = "module main\n"
              "def fill(xs: &mut list[str]) -> unit:\n"
              "    xs.push(\"static\")\n"
              "def run(f: fn(str) -> usize) -> usize:\n"
              "    return f(\"x\")\n"
              "def main() -> int32:\n"
              "    var xs: list[string] = []\n"
              "    fill(&mut xs)\n"
              "    let ys: list[str] = xs\n"
              "    let o: option[string] = @none\n"
              "    let p: option[str] = o\n"
              "    let g = (s: string) => s.len()\n"
              "    return run(g) as int32\n",
  }});
  for (const auto *needle :
       {"expected `&mut list[str]`, found `&mut list[string]`",
        "expected `list[str]`, found `list[string]`",
        "expected `option[str]`, found `option[string]`",
        "expected `fn(str) -> usize`, found `fn(string) -> usize`",
        "lent as a `str` only as a single value"}) {
    expect_diagnostic(analyzed, needle,
                      "expected a `string` inside a type not to lend a `str`");
  }
  expect(analyzed.error_count == 4,
         "expected one error per conversion inside a type:\n" +
             analyzed.diagnostics);
}

/// A bound brings in everything its trait `requires`: `T: ord` lets a body
/// call `eq`'s methods, because every `ord` type is an `eq` one.
auto test_bound_includes_required_traits() -> void {
  const auto analyzed = analyze_sources({{
      .path = "requires_closure.cn",
      .text = read_program("bound_includes_required_traits.cn"),
  }});
  expect_clean(analyzed, "expected `ord`'s required `eq` to be callable "
                         "through an `ord` bound");
}

/// An operator on `T` is its trait's method (phase 9, rule 2): it needs the
/// trait, or a category bound whose every member has the builtin operator.
auto test_operator_on_type_param_needs_a_bound() -> void {
  const auto rejected = analyze_sources({{
      .path = "operator_unbounded.cn",
      .text = read_program("operator_on_type_param_needs_a_bound_1.cn"),
  }});
  expect(rejected.error_count == 2,
         "expected one error per unbounded operator");
  expect_diagnostic(rejected, "`+` on `T` needs `T` to implement `add`",
                    "expected `+` to name the trait it needs");
  expect_diagnostic(rejected, "`<` on `T` needs `T` to implement `ord`",
                    "expected `<` to name the trait it needs");

  const auto accepted = analyze_sources({{
      .path = "operator_bounded.cn",
      .text = read_program("operator_on_type_param_needs_a_bound_2.cn"),
  }});
  expect_clean(accepted, "expected `T: add`, `T: ord`, and `T: numeric` to "
                         "justify their operators");
}

/// A literal written as a `T` has to fit every type `T` can be (phase 9,
/// rule 4): nothing when `T` is unbounded, every member of its category
/// otherwise — and inside a `static if` on `T`, only the narrowed members.
auto test_literal_as_type_param_follows_its_domain() -> void {
  const auto unbounded = analyze_sources({{
      .path = "literal_unbounded.cn",
      .text = read_program("literal_as_type_param_follows_its_domain_1.cn"),
  }});
  expect_diagnostic(unbounded, "the literal `0` cannot be a `T`",
                    "expected a literal to need a bound on `T`");
  expect_diagnostic(unbounded, "`where T: numeric`",
                    "expected the help to name the category bound");

  const auto too_wide = analyze_sources({{
      .path = "literal_too_wide.cn",
      .text = read_program("literal_as_type_param_follows_its_domain_2.cn"),
  }});
  expect_diagnostic(too_wide,
                    "the literal `300` cannot be a `T` when `T` is `int8`",
                    "expected the literal to be checked against every "
                    "member, naming the one it does not fit");

  const auto narrowed = analyze_sources({{
      .path = "literal_narrowed.cn",
      .text = read_program("literal_as_type_param_follows_its_domain_3.cn"),
  }});
  expect_clean(narrowed, "expected `static if T.name() == ...` to narrow `T` "
                         "so a 64-bit literal is legal in its branch");

  const auto flow = analyze_sources({{
      .path = "literal_flow_narrowed.cn",
      .text = read_program("literal_as_type_param_follows_its_domain_4.cn"),
  }});
  expect_clean(flow, "expected the code past a returning `static if` on a "
                     "`let` alias of `T.name()` to know `T` is not `int8`");

  const auto partial_and = analyze_sources({{
      .path = "literal_and_narrowed.cn",
      .text = read_program("literal_as_type_param_follows_its_domain_5.cn"),
  }});
  expect_clean(partial_and, "expected `is_float[T]() and <anything>` to "
                            "narrow `T` to floats in the branch, even when "
                            "the other side says nothing about `T`");
}

/// `as` on `T` needs every type `T` can be to be a number.
auto test_cast_with_type_param_needs_numeric() -> void {
  const auto rejected = analyze_sources({{
      .path = "cast_unbounded.cn",
      .text = read_program("cast_with_type_param_needs_numeric_1.cn"),
  }});
  expect(rejected.error_count == 1, "expected one error for the cast");
  expect_diagnostic(rejected, "`as` needs `T` to be a number",
                    "expected the cast to name what `T` lacks");

  const auto accepted = analyze_sources({{
      .path = "cast_bounded.cn",
      .text = read_program("cast_with_type_param_needs_numeric_2.cn"),
  }});
  expect_clean(accepted, "expected `T: integer` to make `x as usize` legal");
}

/// A call checks the callee's bounds against what it solved (phase 9, rule
/// 3): a concrete type by its impls, the caller's own parameter by *its*
/// bounds, a category by membership — reported at the call, and no instance
/// is made of a function whose bounds fail.
auto test_bounds_are_checked_at_the_call() -> void {
  const auto concrete = analyze_sources({{
      .path = "bound_concrete.cn",
      .text = read_program("bounds_are_checked_at_the_call_1.cn"),
  }});
  expect(concrete.error_count == 1, "expected exactly one error, at the call");
  expect_diagnostic(concrete,
                    "`describe` needs `T: show`, and `point` does not satisfy "
                    "it",
                    "expected the unmet bound to name the callee, the bound, "
                    "and the type that fails it");
  expect(concrete.diagnostics.find("instantiated from here") ==
             std::string::npos,
         "a failed bound makes no instance, so nothing is reported from one");

  const auto entailed = analyze_sources({{
      .path = "bound_entailed.cn",
      .text = read_program("bounds_are_checked_at_the_call_2.cn"),
  }});
  expect(entailed.error_count == 1,
         "expected only the unbounded caller to be rejected");
  expect_diagnostic(entailed,
                    "`describe` needs `T: show`, and nothing says this "
                    "function's `T` is one",
                    "expected a generic caller to need the callee's bound "
                    "among its own");
  expect_diagnostic(entailed, "Add the same bound",
                    "expected the help to say to pass the bound on");

  const auto category = analyze_sources({{
      .path = "bound_category.cn",
      .text = read_program("bounds_are_checked_at_the_call_3.cn"),
  }});
  expect(category.error_count == 1, "expected only `max[str]` to be rejected");
  expect_diagnostic(category,
                    "`max` needs `T: numeric`, and `str` does not satisfy it",
                    "expected a category bound to be checked by membership");
}

/// A type parameter is one fixed type in the body that declares it: `T`
/// against `int32` is a mismatch, and a call to another generic reads its
/// result through the solution, so `identity(x)` is the caller's `T`.
auto test_type_param_is_rigid_in_its_body() -> void {
  const auto rejected = analyze_sources({{
      .path = "rigid_mismatch.cn",
      .text = read_program("type_param_is_rigid_in_its_body_1.cn"),
  }});
  expect(rejected.error_count == 1, "expected `T` returned as `int32` to fail");
  expect_diagnostic(rejected, "expected `int32`, found `T`",
                    "expected the mismatch to name `T`");

  const auto accepted = analyze_sources({{
      .path = "rigid_through_call.cn",
      .text = read_program("type_param_is_rigid_in_its_body_2.cn"),
  }});
  expect_clean(accepted, "expected a generic call inside a generic body to "
                         "yield the caller's own `T`");
}

/// Two bounds that each declare the method leave the call ambiguous, and
/// the message names both.
auto test_method_ambiguous_between_bounds() -> void {
  const auto analyzed = analyze_sources({{
      .path = "ambiguous.cn",
      .text = read_program("method_ambiguous_between_bounds.cn"),
  }});
  expect(analyzed.error_count == 1, "expected one ambiguity error");
  expect_diagnostic(analyzed, "`speak` is ambiguous on `T`",
                    "expected the ambiguity to be named");
  expect_diagnostic(analyzed, "`loud` and `quiet`",
                    "expected both providing bounds to be listed");
}

auto test_ufcs_reports_receiver_mismatch() -> void {
  const auto analyzed = analyze_sources({{
      .path = "ufcs_mismatch.cn",
      .text = read_program("ufcs_reports_receiver_mismatch.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a UFCS call whose receiver does not fit to be rejected");
  expect_diagnostic(analyzed, "cannot be called on",
                    "expected the receiver-mismatch diagnostic");
  expect_diagnostic(analyzed, "wants `list[int32]` first",
                    "expected the mismatch note to name the parameter type");
}

/// `3000000000.id64()`: the literal receiver takes its type from the one
/// free function the call reaches, as `id64(3000000000)` would. Defaulting
/// it to `int32` first reported the call as a receiver mismatch, and the
/// literal as out of range. The second function pins a named literal the
/// same way, so a later `int32` use of it is the mistake.
auto test_ufcs_literal_receiver_takes_param_type() -> void {
  const auto ok = analyze_sources({{
      .path = "ufcs_literal.cn",
      .text = read_program("ufcs_literal_receiver_takes_param_type_1.cn"),
  }});
  expect(ok.error_count == 0,
         "expected a literal receiver to take the UFCS parameter's type");

  const auto pinned = analyze_sources({{
      .path = "ufcs_literal_pinned.cn",
      .text = read_program("ufcs_literal_receiver_takes_param_type_2.cn"),
  }});
  expect(pinned.error_count == 1,
         "expected the UFCS call to pin `a` to `int64`, so `int32` mismatches");
  expect_diagnostic(pinned, "expected `int32`, found `int64`",
                    "expected the annotation, not the call, to be the error");
}

/// A non-`pub` function in another module is not UFCS-eligible, so it never
/// enters the candidate pool — the call falls through to the ordinary
/// not-found error rather than reaching across the module boundary.
///
/// The receiver is a struct deliberately. On a *builtin* receiver an
/// unrecognized method name resolves to `unknown` with no diagnostic at all
/// (builtin method lookup is best-effort), so the same assertion made there
/// would pass whether or not eligibility were enforced — it has to be made
/// somewhere a missing method is actually reported.
auto test_ufcs_skips_private_functions_in_other_modules() -> void {
  const auto analyzed = analyze_sources({
      {
          .path = "priv_lib.cn",
          .text = read_program(
              "ufcs_skips_private_functions_in_other_modules_1.cn"),
      },
      {
          .path = "priv_main.cn",
          .text = read_program(
              "ufcs_skips_private_functions_in_other_modules_2.cn"),
      },
  });
  expect(analyzed.error_count > 0,
         "expected a private function in another module to stay out of the "
         "UFCS candidate pool");
  expect_diagnostic(analyzed, "no method `unwrap`",
                    "expected the ordinary not-found diagnostic");
}

/// A module that the tests of `use` inside a function import from.
constexpr auto k_shapes_module = std::string_view{R"(module shapes
pub type spot = { pub x: int32 }
pub def make(x: int32) -> spot: spot { x: x }
pub def twice(x: int32) -> int32: x * 2
pub module deep:
    pub def seven() -> int32: 7
)"};

/// Expects exactly one error for `body` in a module `inside`, at `line` of
/// the program, with every one of `parts` in what is printed.
auto expect_one_error(std::string_view body, int line,
                      const std::vector<std::string> &parts) -> void {
  const auto text = std::format("module inside\n{}", body);
  const auto analyzed = analyze_sources(
      {{.path = "inside.cn", .text = text},
       {.path = "shapes.cn", .text = std::string(k_shapes_module)}});
  if (analyzed.error_count != 1) {
    std::cerr << text << '\n' << analyzed.diagnostics << '\n';
    fail("expected exactly one error");
  }
  expect_diagnostic(analyzed, std::format("--> inside.cn:{}:", line),
                    "expected the error on its line");
  for (const auto &part : parts) {
    expect_diagnostic(analyzed, part, "expected the error to say this");
  }
}

/// A declaration other than a `use` inside a function is an error (todo 43
/// and 44). It is reported once, at the declaration, whatever its kind, and a
/// later use of its name is not reported as undefined.
auto test_reports_declaration_inside_a_function() -> void {
  struct row {
    std::string_view statement;
    std::string_view what;
    std::string_view help;
  };
  for (const auto &[statement, what, help] : std::vector<row>{
           {"def f(x: int32) -> int32:\n        return x\n    let r = f(3)",
            "a function cannot be declared inside another function",
            "bind a lambda: `let f = (x: int32) -> int32 => x + 1`"},
           {"static def f() -> int32: 3\n    let r = f()",
            "a function cannot be declared inside another function",
            "Move `f` to the top level of the file"},
           {"pub def f() -> int32: 3\n    let r = f()",
            "a function cannot be declared inside another function",
            "Move `f` to the top level of the file"},
           {"type q = { v: int32 }\n    let r: q = q { v: 1 }",
            "a type cannot be declared inside a function",
            "Move the `type` to the top level"},
           {"trait q:\n        def m(self) -> int32",
            "a trait cannot be declared inside a function",
            "Move the `trait` to the top level"},
           {"impl eq for pt:\n        def eq(self, other: &pt) -> bool: true",
            "an `impl` block cannot be declared inside a function",
            "Move the `impl` to the top level"},
           {"extend pt:\n        def m(self) -> int32: 1",
            "an `extend` block cannot be declared inside a function",
            "Move the `extend` to the top level"},
           {"concept q[T]:\n        T: eq",
            "a concept cannot be declared inside a function",
            "Move the `concept` to the top level"},
           {"signature q:\n        type conn",
            "a signature cannot be declared inside a function",
            "Move the `signature` to the top level"},
           {"module q:\n        pub def m() -> int32: 1",
            "a module cannot be declared inside a function",
            "Move the `module` to the top level"},
           {"static let k: int32 = 5\n    let r = k + 1",
            "a `static let` cannot be declared inside a function",
            "For a value that only this function uses, write `let`"}}) {
    expect_one_error(std::format("type pt = {{ x: int32 }}\n"
                                 "def main() -> int32:\n    {}\n"
                                 "    return 1\n",
                                 statement),
                     4, {std::string(what), std::string(help)});
  }
}

/// A `use` inside a function (todo 43) is checked like one at the top of a
/// file, and may not give a new meaning to a name that has one. A name it
/// could not bring in is not reported again where it is used.
auto test_reports_bad_use_inside_a_function() -> void {
  struct row {
    std::string_view body;
    int line;
    std::vector<std::string> parts;
  };
  for (const auto &[body, line, parts] : std::vector<row>{
           {"def f() -> int32:\n    use shapes.nope\n    return nope()\n",
            3,
            {"module `shapes` has no member named `nope`"}},
           {"def f() -> int32:\n    use nowhere.twice\n    return twice(1)\n",
            3,
            {"there is no module named `nowhere`"}},
           {"module near:\n    pub def one() -> int32: 1\n"
            "def f() -> int32:\n    use near.one\n    return one()\n",
            5,
            {"there is no module named `near`", "write `use inside.near...`"}},
           {"def f() -> int32:\n    use super.twice\n    return twice(1)\n",
            3,
            {"`super` has no parent module in `inside`"}},
           {"def f() -> int32:\n    pub use shapes.twice\n"
            "    return twice(1)\n",
            3,
            {"a `use` inside a function cannot have a visibility"}},
           {"signature s:\n    def m() -> int32\nmodule wrap[S: s]:\n"
            "    pub def m() -> int32: S.m()\ndef f() -> int32:\n"
            "    use wrap[shapes] as w\n    return w.m()\n",
            7,
            {"the parameterized module `wrap` cannot be given its arguments "
             "inside a function"}},
           {"def twice(x: int32) -> int32: x\ndef f() -> int32:\n"
            "    use shapes.twice\n    return twice(1)\n",
            4,
            {"this `use` brings in `twice`, which already has a meaning here",
             "a function of the module `inside`",
             "`use shapes.twice as other_twice`"}},
           {"def f(twice: int32) -> int32:\n    use shapes.twice\n"
            "    return twice\n",
            3,
            {"`twice` is a variable of this function"}},
           {"def f[T](x: T) -> int32:\n    use shapes.twice as T\n"
            "    return 1\n",
            3,
            {"`T` is a type parameter of this function"}},
           {"use shapes.make as g\ndef f() -> int32:\n"
            "    use shapes.twice as g\n    return 1\n",
            4,
            {"`g` is the import of `shapes.make`"}},
           // The names end with the block, and begin at the `use`.
           {"def f(k: bool) -> int32:\n    if k:\n        use shapes.twice\n"
            "        return twice(1)\n    return twice(2)\n",
            6,
            {"undefined name `twice`"}},
           {"def f() -> int32:\n    let a = twice(2)\n    use shapes.twice\n"
            "    return a\n",
            3,
            {"undefined name `twice`"}},
           {"def f(k: bool) -> int32:\n    if k:\n        use shapes\n"
            "    let s: shapes.spot = shapes.make(1)\n    return 1\n",
            5,
            {"`shapes.spot` does not resolve"}},
           // Another function does not see them.
           {"def f() -> int32:\n    use shapes.twice\n    return g()\n"
            "def g(): twice(2)\n",
            5,
            {"undefined name `twice`"}},
           // An error elsewhere in the file does not stop an import from it.
           {"def bad() -> int32: \"a\"\nmodule near:\n"
            "    pub type side = @left(int32) | @right(int32)\n"
            "def f() -> int32:\n    use inside.near.side\n"
            "    let s: side = @left(1)\n    return match s:\n"
            "        @left(n) => n\n        @right(n) => n\n",
            2,
            {"expected `int32`"}}}) {
    expect_one_error(body, line, parts);
  }
}

/// What a `use` inside a function may do besides bring in one name: import
/// the same thing again, be hidden by a later `let`, and repeat what the
/// module already names.
auto test_accepts_use_inside_a_function() -> void {
  expect_clean(analyze_sources({{.path = "inside.cn", .text = R"(module inside
use shapes.make
def one() -> int32: 1
def f() -> int32:
    use shapes.make
    use shapes.{twice, twice as again}
    use shapes.twice
    use inside.one
    use shapes.deep
    let s = make(twice(again(one())))
    let twice = deep.seven()
    return s.x + twice
module near:
    pub def g() -> int32:
        use super.one
        return one()
)"},
                                {.path = "shapes.cn",
                                 .text = std::string(k_shapes_module)}}),
               "expected these uses to be accepted");
}

/// A `use` in a submodule is for that submodule and the ones in it (chapter
/// 12). The rest of the file does not see its names, and is told where the
/// import is.
auto test_import_stays_in_its_submodule() -> void {
  expect_clean(analyze_sources({{.path = "inside.cn", .text = R"(module inside
module near:
    use shapes.{ spot, twice }
    use shapes.deep
    pub def f(s: spot) -> int32: twice(s.x) + deep.seven()
    module far:
        pub def g(s: spot) -> int32: twice(s.x) + deep.seven()
use shapes.make
def h() -> int32: near.f(make(1)) + near.far.g(make(2))
)"},
                                {.path = "shapes.cn",
                                 .text = std::string(k_shapes_module)}}),
               "expected a submodule's imports to serve it and its children");
  const auto import = std::string{"module near:\n    use shapes.{ spot, twice }"
                                  "\n    use shapes as sh\n"};
  for (const auto &[use, parts] :
       std::vector<std::pair<std::string, std::vector<std::string>>>{
           {"def f() -> int32: twice(1)\n",
            {"undefined name `twice`", "--> inside.cn:3:",
             "imported here, for the module `inside.near` only"}},
           {"def f(s: spot) -> int32: 1\n",
            {"undefined type `spot`",
             "imported here, for the module `inside.near` only"}},
           {"def f() -> int32: sh.twice(1)\n", {"undefined name `sh`"}},
           {"def f(s: sh.spot) -> int32: 1\n",
            {"`sh.spot` does not resolve"}},
           {"module other:\n    def f() -> int32: twice(1)\n",
            {"undefined name `twice`"}},
       }) {
    expect_one_error(import + use, use.starts_with("module") ? 6 : 5, parts);
  }
}

/// A `use` that names something may not stand beside a declaration of the
/// module with that name (chapter 12). It is reported at the `use`.
auto test_reports_import_beside_a_declaration() -> void {
  expect_one_error("use shapes.twice\ndef twice(x: int32) -> int32: x\n", 2,
                   {"`twice` names both an import and a function of the module "
                    "`inside`",
                    "--> inside.cn:3:", "use shapes.twice as other_twice"});
  expect_one_error("type spot = { n: int32 }\nuse shapes.{ make, spot }\n", 3,
                   {"`spot` names both an import and a type",
                    "use shapes.spot as other_spot"});
  expect_one_error("use shapes.make as one\nstatic let one: int32 = 1\n", 2,
                   {"`one` names both an import and a static binding"});
  expect_one_error("module near:\n    use shapes.twice\n"
                   "    def twice(x: int32) -> int32: x\n",
                   3, {"a function of the module `inside.near`"});

  // A value and a type may share a name, a wildcard gives way to a
  // declaration, a submodule's own names come before the imports around it,
  // and importing the module's own declaration gives no second meaning.
  expect_clean(analyze_sources({{.path = "inside.cn", .text = R"(module inside
use shapes.spot
use shapes.*
use shapes.twice as double
use inside.make
def spot(x: int32) -> int32: x
def make(x: int32) -> int32: x
module near:
    pub def double(x: str) -> str: x
    pub def f() -> str: double("a")
def g(s: spot) -> int32: spot(make(double(s.x)))
)"},
                                {.path = "shapes.cn",
                                 .text = std::string(k_shapes_module)}}),
               "expected these names to have one meaning each");
}

/// Two imports of one module may not bind one name to different things
/// (chapter 12). The later one is reported.
auto test_reports_two_imports_of_one_name() -> void {
  expect_one_error("module near:\n    pub def twice(x: int32) -> int32: x\n"
                   "use inside.near.twice\nuse shapes.{ make, twice }\n"
                   "def f() -> int32: twice(1)\n",
                   5,
                   {"`twice` names two imports of the module `inside`",
                    "`inside.near.twice` is imported here",
                    "--> inside.cn:4:", "use shapes.twice as other_twice"});
  // A type and a value also, and in a submodule.
  expect_one_error("use shapes.spot\nuse shapes.make as spot\n", 3,
                   {"`spot` names two imports"});
  expect_one_error("module near:\n    use shapes.twice\n"
                   "    use shapes.make as twice\n",
                   4,
                   {"`twice` names two imports of the module `inside.near`"});

  // One thing may be imported twice, also through a `pub use`. A wildcard
  // gives way to a name, and a submodule's import to the one around it.
  expect_clean(analyze_sources({{.path = "inside.cn", .text = R"(module inside
module near:
    pub use shapes.twice
    pub def make(x: str) -> str: x
use inside.near.*
use shapes.twice
use shapes.{ twice, make }
use inside.near.twice
module far:
    use inside.near.make
    pub def f() -> str: make("a")
def g() -> int32: twice(make(1).x)
)"},
                                {.path = "shapes.cn",
                                 .text = std::string(k_shapes_module)}}),
               "expected these names to have one meaning each");
}

/// The rules for imports hold in the body of a parameterized module, whether
/// it is given arguments or not, and are reported once for all its instances.
/// An instance is an import too.
auto test_reports_import_conflicts_of_parameterized_modules() -> void {
  const auto with = [](std::string_view body, std::string_view rest = "") {
    return std::format("signature s:\n    type item\n    def m() -> int32\n"
                       "module one:\n    pub type item = int32\n"
                       "    pub def m() -> int32: 1\n"
                       "module two:\n    pub type item = str\n"
                       "    pub def m() -> int32: 2\n"
                       "module wrap[S: s]:\n{}"
                       "    pub def g() -> int32: S.m()\n{}",
                       body, rest);
  };
  constexpr auto instances = std::string_view{
      "use inside.wrap[inside.one] as v\nuse inside.wrap[inside.two] as w\n"};
  constexpr auto twice = std::string_view{
      "    use shapes.twice\n    def twice(x: int32) -> int32: x\n"};
  for (const auto uses : {std::string_view{}, instances}) {
    expect_one_error(with(twice, uses), 12,
                     {"`twice` names both an import and a function of the "
                      "module `inside.wrap`",
                      "--> inside.cn:13:", "use shapes.twice as other_twice"});
  }
  expect_one_error(with("    use S.m\n    def m() -> int32: 3\n", instances),
                   12, {"both an import and a function", "imports `S.m`"});
  expect_one_error(with("    use S.item\n    type item = int32\n"), 12,
                   {"`item` names both an import and a type"});
  expect_one_error(with("    use S.m\n    use super.one.m\n"), 13,
                   {"`m` names two imports of the module `inside.wrap`",
                    "`S.m` is imported here"});
  expect_one_error(with("    use shapes.twice as S\n"), 12,
                   {"`S` names both an import of `shapes.twice` and the module "
                    "`S`"});
  expect_one_error(with("    use shapes.deep as S\n"), 12,
                   {"`S` names both the module `shapes.deep` and the module "
                    "`S`"});
  expect_one_error(with("    use shapes.deep\n    def deep() -> int32: 3\n"),
                   12, {"both a function and the module `shapes.deep`"});
  // The declaration may be the parameterized module.
  expect_one_error(with("", "use shapes.spot as wrap\n"), 13,
                   {"`wrap` names both an import and a parameterized module"});

  expect_one_error(with("", "use inside.wrap[inside.one] as w\n"
                            "use inside.wrap[inside.two] as w\n"),
                   14,
                   {"`w` names both the module `inside.wrap[inside.two]` and "
                    "the module `inside.wrap[inside.one]`"});
  expect_one_error(with("", "use inside.wrap[inside.one] as w\n"
                            "use shapes.twice as w\n"),
                   14, {"import of `shapes.twice`"});
  expect_one_error(with("", "use inside.wrap[inside.one] as w\n"
                            "def w() -> int32: 1\n"),
                   13, {"both a function and the module"});

  // A value and a type may share a name, one thing may be imported twice,
  // and two spellings may name one instance, which may go by the name of its
  // parameterized module.
  expect_clean(
      analyze_sources(
          {{.path = "inside.cn",
            .text = std::format(
                "module inside\n{}",
                with("    use S.{ item, m }\n    use S.m\n    use shapes.*\n"
                     "    def item() -> int32: 6\n"
                     "    def make() -> int32: 6\n"
                     "    pub def h(x: item) -> int32: m() + item() + make()\n",
                     "use inside.wrap[inside.one] as w\nuse wrap[one] as w\n"
                     "use inside.wrap[inside.two]\n"
                     "def f() -> int32: w.h(1) + wrap.h(\"a\") + w.g()\n"))},
           {.path = "shapes.cn", .text = std::string(k_shapes_module)}}),
      "expected these names to have one meaning each");
}

/// Files of one module may each have a `file def` of one name (chapter 12).
/// Any other pair of functions of one name is still repeated.
auto test_file_functions_of_one_name() -> void {
  const auto in_two_files = [](std::string_view first, std::string_view second)
      -> analyzed_session {
    return analyze_sources(
        {{.path = "one.cn", .text = std::format("module parts\n{}", first)},
         {.path = "two.cn", .text = std::format("module parts\n{}", second)}});
  };
  expect_clean(in_two_files("file def help(x: int32) -> int32: x\n"
                            "def f() -> int32: help(1) + parts.help(2)\n",
                            "file def help(x: str) -> str: x\n"
                            "def g() -> str: help(\"a\")\n"),
               "expected each file to call its own `help`");
  const auto third = analyze_sources(
      {{.path = "one.cn", .text = "module parts\nfile def help(): ()\n"},
       {.path = "two.cn", .text = "module parts\nfile def help(): ()\n"},
       {.path = "three.cn", .text = "module parts\ndef f(): help()\n"}});
  expect(third.error_count == 1, "expected one error in the third file:\n" +
                                     third.diagnostics);
  expect_diagnostic(third, "`help` is private to the file that declares it",
                    "expected the other files' `help` to be out of reach");
  const auto mixed = in_two_files("file def help() -> int32: 1\n",
                                  "def help() -> int32: 2\n");
  expect(mixed.error_count == 1, "expected one error:\n" + mixed.diagnostics);
  expect_diagnostic(mixed, "duplicate declaration name `help`",
                    "expected a `file def` beside a visible one to repeat it");
  expect_diagnostic(mixed, "the code of its file sees both",
                    "expected the help to say why");
  const auto same = in_two_files("file def help() -> int32: 1\n",
                                 "file def help() -> int32: 2\n"
                                 "file def help() -> int32: 3\n");
  expect(same.error_count == 1, "expected one error:\n" + same.diagnostics);
  expect_diagnostic(same, "--> two.cn:3:",
                    "expected the second `file def` of one file at fault");
}

/// Two traits that give a type a method of one name leave a call by that name
/// without a meaning (chapter 18), whether the method is written, a default,
/// or static, and whatever type it is on.
auto test_reports_method_of_two_traits() -> void {
  constexpr auto traits = std::string_view{
      "trait first:\n    def id(self) -> int32\n    def make() -> int32\n"
      "trait second:\n    def id(self) -> int32: 2\n    def make() -> int32\n"
      "type g[T] = { n: T }\n"
      "impl[T] first for g[T]:\n    def id(self) -> int32: 1\n"
      "    def make() -> int32: 1\n"
      "impl[T] second for g[T]:\n    def make() -> int32: 2\n"
      "impl first for int32:\n    def id(self) -> int32: 1\n"
      "    def make() -> int32: 1\n"
      "impl second for int32:\n    def make() -> int32: 2\n"};
  for (const auto &[use, name, on, help] :
       std::vector<std::array<std::string_view, 4>>{
           {"def f(x: &g[int32]) -> int32: x.id()\n", "id", "g[int32]",
            "`first.id(x)`"},
           {"def f[T](x: &g[T]) -> int32: x.id()\n", "id", "g[T]",
            "`first.id(x)`"},
           {"def f(x: int32) -> int32: x.id()\n", "id", "int32",
            "`first.id(x)`"},
           // Nothing in `make() -> int32` could say whose it is.
           {"def f() -> int32: g[str].make()\n", "make", "g[str]",
            "[T: first]"},
           {"def f() -> int32: g.make()\n", "make", "g", "[T: first]"},
       }) {
    expect_one_error(
        std::format("{}{}", traits, use), 19,
        {std::format("`{}` is ambiguous on `{}`", name, on),
         std::format("`first` declares `{}` here", name),
         std::format("`second` declares `{}` here", name),
         std::format("`{}` implements `first` and `second`", on),
         std::string(help)});
  }
  // The trait of a `deriving` clause counts, and two traits of one name are
  // told apart by their modules.
  expect_one_error("trait show:\n    def show(self) -> int32\n"
                   "type p[T] = { x: T }\n    deriving show\n"
                   "impl[T] show for p[T]:\n    def show(self) -> int32: 5\n"
                   "def f(x: &p[int32]) -> int32: x.show()\n",
                   8, {"implements `inside.show` and `std.traits.show`"});
}

/// A call that names the trait, `shape.id(x)`, is refused when the trait, its
/// arguments or the value do not say one method (chapter 18).
auto test_reports_wrong_trait_prefix() -> void {
  constexpr auto declared = std::string_view{
      "trait shape:\n    def id(self) -> int32\n    def make() -> self\n"
      "    def size() -> int32\n"
      "trait solid requires shape:\n    def mass(self) -> int32\n"
      "trait conv[T]:\n    def to(self) -> T\n"
      "type g = { n: int32 }\n"
      "impl shape for g:\n    def id(self) -> int32: 1\n"
      "    def make() -> g: g { n: 1 }\n    def size() -> int32: 4\n"
      "impl conv[int32] for g:\n    def to(self) -> int32: 1\n"
      "impl conv[str] for g:\n    def to(self) -> str: \"a\"\n"};
  struct row {
    std::string_view use;
    std::vector<std::string> parts;
  };
  for (const auto &[use, parts] : std::vector<row>{
           {"def f(x: &g) -> int32: shape.id()\n",
            {"`shape.id` needs a value to call `id` on", "`shape.id(x)`"}},
           {"def f(x: &g) -> int32: shape.id(self: x)\n",
            {"`shape.id` needs a value", "without a name"}},
           {"def f(x: &g) -> int32: shape.idd(x)\n",
            {"trait `shape` has no method `idd`", "did you mean `id`?"}},
           {"def f(x: &g) -> int32: solid.id(x)\n",
            {"`g` does not implement `solid`", "`impl solid for g`"}},
           {"def f[T: shape](x: &T) -> int32: solid.id(x)\n",
            {"`T` is not known to implement `solid`", "`T: solid`"}},
           {"def f(x: &g) -> int32: solid.idd(x)\n",
            {"trait `solid` has no method `idd`", "or in one it requires"}},
           {"def f(x: &g) -> int32: solid.mass(x)\n",
            {"`g` does not implement `solid`"}},
           {"def f(x: &g) -> int32: shape.id(x, 1)\n",
            {"too many arguments to `id`"}},
           {"def f(x: &g) -> int64: conv[int64].to(x)\n",
            {"`g` does not implement `conv[int64]`",
             "`g` implements `conv[int32]`, `conv[str]`"}},
           {"def f(x: &g) -> int32: conv[int32, str].to(x)\n",
            {"trait `conv` takes 1 argument, found 2"}},
           {"def f(x: &g) -> int32: shape[int32].id(x)\n",
            {"trait `shape` takes no arguments", "Drop the brackets"}},
           {"def f(x: &g) -> unit:\n    let y = conv.to(x)\n",
            {"`to` is ambiguous on `g`", "`conv[int32].to(x)`"}},
           {"def f() -> unit:\n    let y = shape.make()\n",
            {"cannot tell which `shape` this call to `make` means",
             "`some_type.make()`"}},
           {"def f() -> int32: shape.size()\n",
            {"cannot tell which `shape` this call to `size` means",
             "`some_type.size()`"}},
           {"def f() -> str: shape.make()\n",
            {"`str` does not implement `shape`"}},
           {"def f[T](x: &T) -> int32: shape.id(x)\n",
            {"`T` is not known to implement `shape`", "`T: shape`"}},
           {"def f[T: conv[int32] + conv[str]](x: &T) -> int32: x.to()\n",
            {"`to` is ambiguous on `T`", "`conv[int32].to(x)`"}},
           {"def f[T: drop](x: T) -> unit: drop.drop(x)\n",
            {"`drop` may not be called directly"}},
           {"def f() -> unit:\n    let x = g { n: 1 }\n    drop.drop(x)\n",
            {"`drop` may not be called directly"}},
       }) {
    const auto lines = std::ranges::count(use, '\n');
    expect_one_error(std::format("{}{}", declared, use),
                     18 + static_cast<int>(lines), parts);
  }
}

/// A trait's name reaches the methods of the traits it requires, and two of
/// those with one name are an error (chapter 18).
auto test_reports_ambiguous_required_method() -> void {
  constexpr auto declared = std::string_view{
      "trait first:\n    def go(self) -> int32\n    def make() -> int32\n"
      "trait second:\n    def go(self) -> int32\n    def make() -> int32\n"
      "trait middle requires second:\n    def own(self) -> int32\n"
      "trait both requires first + middle:\n    def x(self) -> int32\n"
      "trait ends requires drop:\n    def y(self) -> int32\n"};
  for (const auto &[use, parts] :
       std::vector<std::pair<std::string_view, std::vector<std::string>>>{
           {"def f[T: both](x: &T) -> int32: both.go(x)\n",
            {"`both.go` could mean more than one method",
             "`first` declares `go` here", "`second` declares `go` here",
             "`first.go(...)` or `second.go(...)`"}},
           {"def f() -> int32: both.make()\n",
            {"`both.make` could mean more than one method",
             "`first.make(...)` or `second.make(...)`"}},
           {"def f[T: ends](x: &T) -> unit: ends.drop(x)\n",
            {"`drop` may not be called directly"}},
       }) {
    expect_one_error(std::format("{}{}", declared, use), 14, parts);
  }
  const auto one_way = analyze_sources(
      {{.path = "one_way.cn",
        .text = std::format("module one_way\n{}def f[T: both](x: &T) -> int32: "
                            "middle.go(x) + both.own(x)\n",
                            declared)}});
  expect_clean(one_way, "expected a method one required trait has to be found");
}

/// What `in` and `|` say about operands they have no meaning for (chapter 20).
/// None of it names the functions the operator calls.
auto test_reports_wrong_operands_of_in_and_or() -> void {
  constexpr auto declared =
      std::string_view{"type pt = { x: int32 }\n"
                       "    deriving ord, eq\n"
                       "type bare = { x: int32 }\n"
                       "def inc(x: int32) -> int32: x + 1\n"};
  for (const auto &[use, parts] :
       std::vector<std::pair<std::string_view, std::vector<std::string>>>{
           {"def f() -> bool: \"a\" in [1, 2]\n",
            {"`in` looks for `int32` here, found `str`"}},
           {"def f(x: int64, xs: list[int32]) -> bool: x in xs\n",
            {"`in` looks for `int32` here, found `int64`",
             "Convert one of them"}},
           {"def f() -> bool: 3 in \"abc\"\n",
            {"`in` cannot look for `int32` in `str`",
             "`str` can be asked for `char`, `str`, `string`"}},
           {"def f(p: pt) -> bool: 3 not in p\n",
            {"`in` cannot look for `int32` in `pt`",
             "Write `impl contains[int32] for pt:`"}},
           {"def f(p: bare, ps: list[bare]) -> bool: p in ps\n",
            {"`in` cannot look for `bare` in `list[bare]`",
             "`bare` does not implement `eq`", "Add `deriving eq` to `bare`"}},
           {"def f[T](t: &T, ts: &list[T]) -> bool: t in ts\n",
            {"`in` cannot look for `T` in `list[T]`",
             "Add the bound: `T: eq`"}},
           {"def f[T, C](t: &T, c: &C) -> bool: t in c\n",
            {"`in` cannot look for `T` in `C`",
             "Add the bound: `C: contains[T]`"}},
           {"def f(x: int64, n: int32) -> bool: x in 0..n\n",
            {"`in` compares a value with the ends of a range of one type, "
             "found `int64` and `int32`"}},
           {"def f(p: pt) -> bool: p in pt { x: 0 }..pt { x: 3 }\n",
            {"a range after `in` needs numbers or characters, found `pt`"}},
           {"def f[T: ord](a: T, b: T) -> bool: a in b..b\n",
            {"a range after `in` needs numbers or characters, found `T`",
             "`T: numeric`"}},
           {"type digit = int32 where self in 0..10\n"
            "def f(v: int32) -> digit\n"
            "    pre v in 0..=10\n"
            ":\n"
            "    return v\n",
            {"cannot prove", "known here: `0 <= v`, `v <= 10`"}},
           {"def f() -> bool: 3 in zz\n", {"undefined name `zz`"}},
           {"def f() -> int32: 5 | inc\n",
            {"operator `|` requires integer operands, found a function",
             "The pipe operator is written `|>`"}},
           {"def f() -> int32: 5 | (v => v + 1)\n",
            {"The pipe operator is written `|>`"}},
           {"def f() -> bool: true | false\n",
            {"operator `|` requires integer operands, found `bool`"}},
       }) {
    const auto line = 5 + static_cast<int>(std::ranges::count(use, '\n'));
    expect_one_error(std::format("{}{}", declared, use), line, parts);
  }
}

/// An `impl` without a trait, or without a type for it, has no effect, so it
/// is an error whatever stands there.
auto test_reports_impl_headers_without_effect() -> void {
  const auto extended = [](std::string_view type,
                           std::string_view params = "") -> std::string {
    return std::format("write `extend{} {}:`", params, type);
  };
  for (const auto &[header, parts] :
       std::vector<std::pair<std::string_view, std::vector<std::string>>>{
           {"impl int32:",
            {"`int32` is a type, not a trait", extended("int32")}},
           {"impl point:",
            {"`point` is a type, not a trait", extended("point")}},
           {"impl list[int32]:",
            {"`list[int32]` is a type, not a trait", extended("list[int32]")}},
           {"impl[T] list[T]:",
            {"`list[T]` is a type, not a trait", extended("list[T]", "[...]")}},
           {"impl hello:",
            {"this `impl` does not say which type gets `hello`",
             "like `impl hello for point:`"}},
           {"impl int32 for point:",
            {"`int32` is a type, not a trait", "Name a trait before `for`"}},
           {"impl point for int32:",
            {"`point` is a type, not a trait", "Name a trait before `for`"}},
           {"impl integer for point:",
            {"`integer` is a concept, not a trait", "with no `impl`"}},
           {"impl nope:", {"undefined type `nope`"}},
       }) {
    expect_one_error(std::format("type point = {{ x: int32 }}\n"
                                 "trait hello:\n    def foo(self) -> int32\n"
                                 "{}\n    def foo(self) -> int32: 41\n",
                                 header),
                     5, parts);
  }
}

/// The methods of an `extend` block are there only where its module is
/// imported (chapter 22).
auto test_extensions_are_visible_where_imported() -> void {
  constexpr auto lib = std::string_view{
      "module lib\n"
      "pub type point = { pub x: int32 }\n"
      "pub def origin() -> point: point { x: 0 }\n"
      "extend int32:\n    pub def tripled(self) -> int32: self * 3\n"
      "    pub static def seven() -> int32: 7\n"
      "    pub def half(self) -> str: \"\"\n"
      "extend point:\n    pub def far(self) -> bool: self.x > 9\n"};
  constexpr auto other = std::string_view{
      "module other\n"
      "use lib\n"
      "pub def made() -> lib.point: lib.origin()\n"
      "extend int32:\n    pub def tripled(self) -> int32: self + 3\n"
      "    def half(self) -> int32: self\n"};
  constexpr auto facade = std::string_view{
      "module facade\npub use lib\npub static k: int32 = 1\n"};
  struct row {
    std::string_view program;
    int line; ///< 0 when the program is accepted.
    std::vector<std::string> parts;
  };
  const auto not_imported = [](std::string_view type, std::string_view name) {
    return std::format("`lib` gives `{}` a method `{}`. To call it here, "
                       "write `use lib`.",
                       type, name);
  };
  for (const auto &[program, line, parts] : std::vector<row>{
           {"def f(n: int32) -> int32: n.tripled()\n",
            2,
            {"no method `tripled` on type `int32`",
             not_imported("int32", "tripled")}},
           // A block beside its type goes where the type does.
           {"use other.made\ndef f() -> bool: made().far()\n", 0, {}},
           {"def f() -> int32: int32.seven()\n",
            2,
            {not_imported("int32", "seven")}},
           {"def g() -> int32:\n    use lib\n    return 1.tripled()\n"
            "def f(n: int32) -> int32: n.tripled()\n",
            5,
            {not_imported("int32", "tripled")}},
           {"use lib\nuse other\ndef f(n: int32) -> int32: n.tripled()\n",
            4,
            {"`tripled` is ambiguous on `int32`", "`lib` declares `tripled` here",
             "`other` declares `tripled` here",
             "Remove the `use` of `lib` or of `other`"}},
           {"use lib\ndef f(n: int32) -> int32: n.tripled()\n", 0, {}},
           {"use lib\ndef f() -> int32: int32.seven()\n", 0, {}},
           {"use lib.point\ndef f(p: point) -> bool: p.far()\n", 0, {}},
           {"use lib.{ origin }\ndef f() -> bool: origin().far()\n", 0, {}},
           {"use lib.*\ndef f(n: int32) -> int32: n.tripled()\n", 0, {}},
           {"use lib as l\ndef f(n: int32) -> int32: n.tripled()\n", 0, {}},
           {"use facade\ndef f(n: int32) -> int32: n.tripled()\n", 0, {}},
           {"use lib\nmodule inner:\n"
            "    pub def f(n: int32) -> int32: n.tripled()\n",
            0,
            {}},
           {"use lib\nuse other\n"
            "extend int32:\n    def tripled(self) -> int32: 0\n"
            "def f(n: int32) -> int32: n.tripled()\n",
            0,
            {}},
           {"extend int32:\n    def tripled(self) -> int32: 0\n"
            "module inner:\n"
            "    extend int32:\n        def tripled(self) -> str: \"\"\n"
            "    pub def f(n: int32) -> str: n.tripled()\n",
            0,
            {}},
           // A `use` of a name before one of its module.
           {"use facade.k\nuse facade\n"
            "def f(n: int32) -> int32: n.tripled() + k\n",
            0,
            {}},
           {"use facade\nuse facade.k\n"
            "def f(n: int32) -> int32: n.tripled() + k\n",
            0,
            {}},
           // One of the two is private, so it is not meant.
           {"use lib\nuse other\ndef f(n: int32) -> str: n.half()\n", 0, {}},
           {"use other\ndef f(n: int32) -> int32: n.half()\n",
            3,
            {"`half` is private to module `other`"}},
           {"use lib\nuse other\n"
            "trait three:\n    def tripled(self) -> int32\n"
            "impl three for int32:\n    def tripled(self) -> int32: 0\n"
            "def f(n: int32) -> int32: n.tripled()\n",
            0,
            {}},
           // The prelude's come with it, and the program's take their place.
           {"def f(s: str) -> bool: s.starts_with(\"a\")\n", 0, {}},
           {"extend str:\n    def starts_with(self, n: int32) -> int32: n\n"
            "def f(s: str) -> int32: s.starts_with(1)\n",
            0,
            {}},
       }) {
    const auto analyzed = analyze_sources({
        {.path = "lib.cn", .text = std::string(lib)},
        {.path = "other.cn", .text = std::string(other)},
        {.path = "facade.cn", .text = std::string(facade)},
        {.path = "app.cn", .text = std::format("module app\n{}", program)},
    });
    if (line == 0) {
      expect_clean(analyzed, std::format("expected no error for\n{}\ngot:\n{}",
                                         program, analyzed.diagnostics));
      continue;
    }
    expect(analyzed.error_count == 1,
           std::format("expected one error for\n{}\ngot:\n{}", program,
                       analyzed.diagnostics));
    expect_diagnostic(analyzed, std::format("--> app.cn:{}:", line),
                      "expected the error at the call");
    for (const auto &part : parts) {
      expect_diagnostic(analyzed, part, "expected the error to say this");
    }
  }
}

/// What a range, a loop, a `yield` and an `async def` cannot do, each said once
/// where it is written.
auto test_reports_range_and_yield_mistakes() -> void {
  struct row {
    std::string_view source;
    int line;
    std::vector<std::string> parts;
  };
  for (const auto &[source, line, parts] : {
           row{"def f():\n    for x in 0.0..1.0:\n        let y = x\n",
               3,
               {"cannot loop over a range of `float64`",
                "has no next value to go to", "Loop over integers"}},
           row{"def f():\n    let r = 0.0..1.0\n    for x in r:\n"
               "        let y = x\n",
               4,
               {"cannot loop over a range of `float64`"}},
           row{"def f():\n    for x in 0.5..:\n        break\n",
               3,
               {"cannot loop over a range of `float64`"}},
           row{"def f[T: numeric](a: T, b: T):\n    for x in a..b:\n"
               "        let y = 1\n",
               3,
               {"cannot loop over a range of `T`", "like `T: integer`"}},
           row{"def f():\n    let r = 0.0..=1.0\n    for x in r:\n"
               "        let y = 1\n",
               4,
               {"cannot loop over a range of `float64`"}},
           row{"def g(r: range[int32]) -> int32: r.end\n"
               "def f() -> int32: g(1..=3)\n",
               3,
               {"expected `range[int32]`, found `closed_range[int32]`",
                "`a..=b` is a `closed_range`"}},
           row{"type w = { a: int32 }\n"
               "impl index[range[usize]] for w:\n    type output = int32\n"
               "    def index_at(self, i: range[usize]) -> int32: self.a\n"
               "def f(x: w) -> int32: x[0..=1]\n",
               6,
               {"cannot index `w` with `closed_range[usize]`",
                "like `a..b + 1`"}},
           row{"def f():\n    let r = \"a\"..\"b\"\n",
               3,
               {"a range needs numbers or characters at its ends, found "
                "`str`"}},
           row{"def f(o: &option[list[int32]]):\n    for x in o:\n"
               "        let y = 1\n",
               3,
               {"cannot iterate over `o` by value"}},
           row{"generator def g() -> some iterator[int32]:\n    yield 1\n"
               "def f():\n    let it = g()\n    for x in &it:\n"
               "        let y = x\n",
               6,
               {"cannot loop over a generator through a `&generator[int32]`",
                "`for x in &mut it`"}},
           row{"generator def g() -> some iterator[int32]:\n"
               "    let x = yield 5\n",
               3,
               {"`yield` has no value, so it cannot be used as one",
                "as the whole value of a `match` arm"}},
           row{"generator def g() -> some iterator[int32]:\n    yield\n",
               3,
               {"yield"}},
           row{"async def f(n: int32):\n    if n == 0:\n        return 0\n"
               "    return await f(n - 1)\n",
               2,
               {"`f` needs a return type, because its body calls `f` again"}},
           row{"def f():\n    static for i in 3..:\n        let y = i\n",
               3,
               {"a compile-time loop needs a range with an end"}},
       }) {
    expect_one_error(source, line, parts);
  }
}

/// Two impls that some type could match are an error at the second, whatever
/// their bounds say (chapter 21).
auto test_reports_overlapping_impls() -> void {
  constexpr auto declared = std::string_view{
      "trait tr:\n    def f(self) -> int32\n"
      "trait conv[A]:\n    def to(self) -> int32\n"
      "type g = { n: int32 }\n"
      "type own[A, B] = { a: A, b: B }\n"
      "type buf[n: usize] = { n: int32 }\n"};
  struct row {
    std::string_view first;
    std::string_view second;
    std::vector<std::string> parts; ///< Empty for two that do not overlap.
  };
  const auto bound = std::string("A bound does not keep the two apart");
  for (const auto &[first, second, parts] : std::vector<row>{
           {"impl[T] tr for T", "impl tr for g",
            {"duplicate implementation of trait `tr` for `g`",
             "`impl tr for T` covers `g` too"}},
           {"impl tr for g", "impl[T] tr for T", {"`tr` for `T`"}},
           {"impl[T: eq] tr for T", "impl tr for g", {bound}},
           {"impl[T: eq] tr for T", "impl tr for int32", {bound}},
           {"impl[T] tr for T where T: eq", "impl tr for str", {bound}},
           {"impl[T: eq] tr for T", "impl[U: ord] tr for U",
            {"are both for every type", bound}},
           {"impl[T] tr for T", "impl[T] tr for list[T]", {"`list[T]`"}},
           {"impl[T] tr for T", "impl tr for (int32, str)", {"covers"}},
           {"impl[F[_], A] tr for F[A]", "impl tr for option[int32]",
            {"covers"}},
           {"impl[F[_], A] tr for F[A]", "impl tr for g", {}},
           {"impl[F[_], A] tr for F[A]", "impl tr for own[int32, str]", {}},
           {"impl[T] conv[int32] for T", "impl[T] conv[str] for T", {}},
           {"impl[T] conv[T] for T", "impl conv[str] for int32", {}},
           {"impl[T] conv[T] for T", "impl conv[int32] for int32", {"covers"}},
           {"impl[A] tr for own[A, int32]", "impl[A] tr for own[A, str]", {}},
           {"impl[A] tr for own[A, int32]", "impl[B] tr for own[str, B]",
            {"duplicate"}},
           {"impl[A] tr for own[A, A]", "impl[A] tr for own[A, str]",
            {"duplicate"}},
           {"impl[A] tr for own[A, A]", "impl[A] tr for own[A, list[A]]", {}},
           {"impl[A] tr for own[A, A]", "impl tr for own[int32, str]", {}},
           {"impl[n: usize] tr for buf[n + 1]", "impl tr for buf[0]", {}},
           {"impl[n: usize] tr for buf[n + 1]", "impl tr for buf[1]",
            {"duplicate"}},
           {"impl[I: iterator] conv[I.item] for own[I, I]",
            "impl[I: iterator] conv[int32] for own[I, I]", {"duplicate"}},
       }) {
    const auto body_of = [](std::string_view header) -> std::string_view {
      return header.contains(" conv") ? ":\n    def to(self) -> int32: 1\n"
                                      : ":\n    def f(self) -> int32: 1\n";
    };
    const auto text = std::format("{}{}{}{}{}", declared, first, body_of(first),
                                  second, body_of(second));
    if (!parts.empty()) {
      expect_one_error(text, 11, parts);
      continue;
    }
    const auto analyzed = analyze_sources(
        {{.path = "apart.cn", .text = std::format("module apart\n{}", text)}});
    expect_clean(analyzed, std::format("expected `{}` and `{}` to coexist: {}",
                                       first, second, analyzed.diagnostics));
  }
}

/// An impl for every type is for those its bounds admit, belongs with its
/// trait, and a call its type misses says which bound that is (chapter 21).
auto test_reports_blanket_impl_mistakes() -> void {
  constexpr auto declared = std::string_view{
      "trait base:\n    def b(self) -> int32\n"
      "trait tr:\n    def m(self) -> int32\n"
      "impl[T: base] tr for T:\n    def m(self) -> int32: self.b()\n"
      "type g = { n: int32 }\n"};
  const auto short_of = std::string(
      "`tr` is implemented for every type that has `base`, and ");
  for (const auto &[use, parts] :
       std::vector<std::pair<std::string_view, std::vector<std::string>>>{
           {"def f(x: &g) -> int32: x.m()\n",
            {"no method `m` on type `g`",
             short_of + "`g` does not. Implement `base` for `g`."}},
           {"def f(x: str) -> int32: x.m()\n", {short_of + "`str` does not"}},
           {"def f(x: &g) -> int32: tr.m(x)\n",
            {"`g` does not implement `tr`", short_of + "`g`"}},
           {"def f[U](x: &U) -> int32: x.m()\n",
            {short_of + "nothing says `U` has. Add the bound `U: base`."}},
           {"impl[T] show for T: \n    def show(self) -> str: \"\"\n",
            {"`show` cannot be implemented for every type here",
             "Declare a trait of your own"}},
           {"extend[T] T:\n    def h(self) -> int32: 1\n",
            {"an `extend` block cannot add methods to every type",
             "`impl[...] my_methods for T:`"}},
       }) {
    expect_one_error(std::format("{}{}", declared, use), 9, parts);
  }
  expect_one_error(std::format("{}def h[U: tr](x: &U) -> int32: 1\n"
                               "def f(x: &g) -> int32: h(x)\n",
                               declared),
                   10, {"`h` needs `U: tr`", short_of + "`g`"});
  // Two impls that each need the other give neither to a type.
  expect_one_error("trait p:\n    def m(self) -> int32\n"
                   "trait q:\n    def h(self) -> int32\n"
                   "impl[T: q] p for T:\n    def m(self) -> int32: self.h()\n"
                   "impl[T: p] q for T:\n    def h(self) -> int32: self.m()\n"
                   "def f(x: str) -> int32: x.m()\n",
                   10, {"no method `m` on type `str`"});
  // Nor does one that needs itself for a larger type each time.
  expect_one_error("trait p:\n    def m(self) -> int32\n"
                   "impl[T] p for T where list[T]: p:\n"
                   "    def m(self) -> int32: 1\n"
                   "def f(x: str) -> int32: x.m()\n",
                   6, {"no method `m` on type `str`"});
  // What the trait requires is asked of every type the impl is for.
  constexpr auto required = std::string_view{
      "trait a:\n    def x(self) -> int32\n"
      "trait b requires a:\n    def y(self) -> int32\n"};
  expect_one_error(
      std::format("{}impl[T] b for T:\n    def y(self) -> int32: 1\n",
                  required),
      6, {"trait `b` requires `a`", "Add the bound, as in `impl[T: a]`"});
  expect_one_error(
      std::format("{}impl b for list[int32]:\n    def y(self) -> int32: 1\n",
                  required),
      6, {"trait `b` requires `a`"});
  // Two blanket traits with one name leave a call open; a bound decides.
  constexpr auto twice = std::string_view{
      "trait a:\n    def x(self) -> int32\n"
      "trait b:\n    def x(self) -> int32\n"
      "impl[T] a for T:\n    def x(self) -> int32: 1\n"
      "impl[T] b for T:\n    def x(self) -> int32: 2\n"
      "def g[T: a](x: &T) -> int32: x.x()\n"};
  expect_one_error(
      std::format("{}def f[T](x: &T) -> int32: x.x()\n", twice), 11,
      {"`x` is ambiguous on `T`", "`T` implements `a` and `b`"});
  expect_one_error("trait m[F[_]]:\n    def p[A](a: A) -> F[A]\n"
                   "impl[M[_]] m for M:\n"
                   "    def p[A](a: A) -> M[A]: panic(\"\")\n",
                   4, {"an impl of `m` for every constructor is not supported"});
}

/// A method of the program can take the place of what a library call by name
/// means (chapter 21). A library that then has an error is reported once, at
/// the program's block, with the call and what is wrong there.
auto test_reports_a_program_override_in_the_library() -> void {
  constexpr auto twice = std::string_view{
      "def twice(x: &int32) -> int32: *x * 2\n"
      "pub def run(x: &int32) -> int32: x.twice()\n"};
  constexpr auto greedy = std::string_view{
      "trait greedy:\n    def twice(self) -> str\n"};
  const auto analyze = [](std::string_view library, std::string_view program) {
    return analyze_sources(
        {{.path = "probe.cn", .text = std::format("module std.probe\n{}", library)},
         {.path = "inside.cn", .text = std::format("module inside\n{}", program)}});
  };
  struct row {
    std::string_view library;
    std::string program;
    int line; ///< Of the program's block, in its file.
    std::vector<std::string> parts;
  };
  for (const auto &[library, program, line, parts] : std::vector<row>{
           {twice,
            std::format("{}impl[T] greedy for T:\n"
                        "    def twice(self) -> str: \"\"\n",
                        greedy),
            4,
            {"`impl greedy for T` changes what `twice` means in the standard "
             "library",
             "this gives `int32` a method `twice`",
             "that leads to this error: type mismatch: expected `int32`, "
             "found `str`"}},
           {twice,
            std::format("{}impl greedy for int32:\n"
                        "    def twice(self) -> str: \"\"\n",
                        greedy),
            4,
            {"`impl greedy for int32` changes what `twice` means"}},
           // Two calls in the library: one report.
           {"def twice(x: &int32) -> int32: *x * 2\n"
            "pub def one(x: &int32) -> int32: x.twice()\n"
            "pub def two(x: &int32) -> int32: x.twice()\n",
            std::format("{}impl[T] greedy for T:\n"
                        "    def twice(self) -> str: \"\"\n",
                        greedy),
            4,
            {"probe.cn:3:34"}},
           // The error is in the caller of the function that changed.
           {"def twice(x: &int32) -> int32: *x * 2\n"
            "def inner(x: &int32): x.twice()\n"
            "pub def run(x: &int32) -> int32: inner(x)\n",
            std::format("{}impl[T] greedy for T:\n"
                        "    def twice(self) -> str: \"\"\n",
                        greedy),
            4,
            {"probe.cn:3:23", "probe.cn:4:34"}},
           // The library's own trait has a method of the name.
           {"pub trait own:\n    def twice(self) -> int32\n"
            "impl own for int32:\n    def twice(self) -> int32: 1\n"
            "pub def run(x: &int32) -> int32: x.twice()\n",
            std::format("{}impl greedy for int32:\n"
                        "    def twice(self) -> str: \"\"\n",
                        greedy),
            4,
            {"that leads to this error: `twice` is ambiguous on `int32`"}},
       }) {
    const auto analyzed = analyze(library, program);
    if (analyzed.error_count != 1) {
      fail(std::format("expected exactly one error for\n{}\ngot:\n{}", program,
                       analyzed.diagnostics));
    }
    expect_diagnostic(analyzed, std::format("--> inside.cn:{}:", line),
                      "expected the error at the program's block");
    for (const auto &part : parts) {
      expect_diagnostic(analyzed, part, "expected the error to say this");
    }
  }

  // A method that fits is used without a word, one of a name the library
  // does not call changes nothing, and the library does not see an `extend`.
  for (const auto &program :
       {std::string("extend int32:\n    pub def twice(self) -> str: \"\"\n"),
        std::string("trait greedy:\n    def twice(self) -> int32\n"
                    "impl[T] greedy for T:\n"
                    "    def twice(self) -> int32: 7\n"),
        std::string("trait greedy:\n    def thrice(self) -> str\n"
                    "impl[T] greedy for T:\n"
                    "    def thrice(self) -> str: \"\"\n")}) {
    const auto accepted = analyze(twice, program);
    expect_clean(accepted, "expected the program to be accepted: " +
                               accepted.diagnostics);
  }

  // An error the program's method has no part in is left where it is.
  const auto apart = analyze(
      "def twice(x: &int32) -> int32: *x * 2\n"
      "pub def run(x: &int32) -> int32: x.twice()\n",
      "trait greedy:\n    def twice(self) -> int32\n"
      "impl[T] greedy for T:\n    def twice(self) -> int32: 7\n"
      "def bad() -> int32: \"\"\n");
  expect(apart.error_count == 1, "expected one error: " + apart.diagnostics);
  expect_diagnostic(apart, "--> inside.cn:6:",
                    "expected the program's own error where it is");
}

/// An impl needs its trait or its type to be of the package it is in
/// (chapter 21).
auto test_reports_orphan_impls() -> void {
  constexpr auto declared = std::string_view{
      "type own = { n: int32 }\n"
      "type meters = int32\n"
      "trait mine:\n    def id(self) -> int32\n"};
  constexpr auto show =
      std::string_view{"    def show(self) -> string: panic(\"\")\n"};
  struct row {
    std::string_view header;
    std::string_view body;
    std::string_view type; ///< Empty when the impl is accepted.
  };
  for (const auto &[header, body, type] : std::vector<row>{
           {"impl show for list[int32]:", show, "list[int32]"},
           {"impl show for option[own]:", show, "option[own]"},
           {"impl show for (own, own):", show, "(own, own)"},
           {"impl show for meters:", show, "int32"},
           {"impl from[own] for str:",
            "    def from(x: own) -> str: \"\"\n", "str"},
           {"impl show for own:", show, {}},
           {"impl mine for list[int32]:", "    def id(self) -> int32: 1\n",
            {}},
           {"impl from[int32] for own:",
            "    def from(x: int32) -> own: own { n: x }\n", {}},
       }) {
    const auto text = std::format("{}{}\n{}", declared, header, body);
    if (type.empty()) {
      const auto accepted = analyze_sources(
          {{.path = "inside.cn", .text = "module inside\n" + text}});
      expect_clean(accepted, std::format("expected `{}` to be accepted: {}",
                                         header, accepted.diagnostics));
      continue;
    }
    expect_one_error(text, 6,
                     {std::format("cannot be implemented for `{}` here", type),
                      "a trait of the standard library",
                      "Wrap the type in one of your own"});
  }
}

/// The method of the standard `drop` is refused however a call reaches it
/// (chapter 17): the owner of the value drops it too.
auto test_reports_every_drop_call() -> void {
  constexpr auto declared = std::string_view{
      "type res = { n: int32 }\n"
      "impl drop for res:\n    def drop(mut self) -> unit: unit\n"};
  struct row {
    std::string_view body;
    int line; ///< Counted from the first line of `body`.
  };
  for (const auto &[body, line] : std::vector<row>{
           {"def f(mut x: res) -> unit:\n    x.drop()\n", 2},
           {"def f(x: &mut res) -> unit:\n    x.drop()\n", 2},
           {"def f(x: &mut list[res]) -> unit:\n    x.drop()\n", 2},
           {"def f(x: &mut (res, int32)) -> unit:\n    x.0.drop()\n", 2},
           {"extend res:\n    def end(mut self) -> unit: self.drop()\n", 2},
           // Through a bound, in each form a bound has.
           {"def f[T: drop](mut x: T) -> unit:\n    x.drop()\n", 2},
           {"def f[T: drop](x: &mut T) -> unit:\n    x.drop()\n", 2},
           {"def f[T](x: &mut T) -> unit where T: drop:\n    x.drop()\n", 2},
           {"use std.traits.drop as gone\n"
            "def f[T: gone](x: &mut T) -> unit:\n    x.drop()\n",
            3},
           {"trait src:\n    type item\n    def id(self) -> int32\n"
            "def f[S: src](x: &mut S.item) -> unit where S.item: drop:\n"
            "    x.drop()\n",
            5},
           {"def f[T](x: &mut T) -> unit:\n"
            "    static if implements[T, drop]():\n        x.drop()\n",
            3},
           {"def f[T: drop](x: &mut T) -> unit:\n"
            "    let g = (y: &mut T) => y.drop()\n    g(x)\n",
            2},
           {"async def f[T: drop](mut x: T) -> int32:\n    x.drop()\n"
            "    return 1\n",
            2},
           {"static def f[T: drop](mut x: T) -> int32:\n    x.drop()\n"
            "    return 1\n",
            2},
           // Through a trait or a concept that requires `drop`.
           {"trait ends requires drop:\n    def id(self) -> int32\n"
            "def f[T: ends](x: &mut T) -> unit:\n    x.drop()\n",
            4},
           {"trait ends requires drop:\n"
            "    def end(mut self) -> unit: self.drop()\n",
            2},
           {"concept ends[T]:\n    T: drop\n"
            "def f[T: ends](x: &mut T) -> unit:\n    x.drop()\n",
            4},
           // In the blocks of a generic type.
           {"type hold[T] = { v: T }\nextend[T: drop] hold[T]:\n"
            "    def end(mut self) -> unit: self.v.drop()\n",
            3},
           {"type hold[T] = { v: T }\ntrait ends:\n"
            "    def end(mut self) -> unit\n"
            "impl[T: drop] ends for hold[T]:\n"
            "    def end(mut self) -> unit: self.v.drop()\n",
            5},
           // Behind an existential, and behind a `deref`.
           {"def make() -> some drop: res { n: 1 }\n"
            "def f() -> unit:\n    var v = make()\n    v.drop()\n",
            4},
           {"type h = { r: res }\nimpl deref for h:\n"
            "    type target = res\n    def deref(self) -> &res: &self.r\n"
            "def f(mut x: h) -> unit:\n    x.drop()\n",
            6},
           // By the trait's name, whatever the value is.
           {"def f[T: drop](x: &mut T) -> unit:\n    drop.drop(x)\n", 2},
           {"def f(x: res) -> unit:\n    drop.drop(x)\n", 2},
           {"def f(x: option[res]) -> unit:\n    drop.drop(x)\n", 2},
       }) {
    expect_one_error(std::format("{}{}", declared, body), 4 + line,
                     {"`drop` may not be called directly", "run it twice",
                      "pass it to the function `drop`: `drop(x)`"});
  }

  // Other errors about the name do not lead to the refused call.
  expect_one_error("def f[T](x: T) -> unit: x.drop()\n", 2,
                   {"no method `drop` on `T`",
                    "pass it to the function `drop`"});
  for (const auto &[use, parts] :
       std::vector<std::pair<std::string_view, std::vector<std::string>>>{
           {"def f(x: res) -> unit: res.drop(x)\n",
            {"`drop` takes `self`", "pass it to the function `drop`"}},
           {"def f[T: drop + zap](x: &mut T) -> unit: x.drop()\n",
            {"`drop` is ambiguous on `T`", "`zap.drop(x)`"}},
           {"def f(x: &mut both) -> unit: x.drop()\n",
            {"`drop` is ambiguous on `both`", "`zap.drop(x)`"}},
       }) {
    expect_one_error(
        std::format("{}trait zap:\n    def drop(mut self) -> unit\n"
                    "type both = {{ n: int32 }}\n"
                    "impl drop for both:\n    def drop(mut self) -> unit: "
                    "unit\nimpl zap for both:\n    def drop(mut self) -> "
                    "unit: unit\n{}",
                    declared, use),
        12, parts);
  }

  expect_clean(
      analyze_sources(
          {{.path = "inside.cn",
            .text = std::format(
                "module inside\n{}"
                "trait zap:\n    def drop(mut self) -> int32\n"
                "extend option[res]:\n    def drop(self, k: int32) -> int32: "
                "k\n"
                "def by_bound[T: zap](x: &mut T) -> int32: x.drop()\n"
                "def by_name[T: zap + drop](x: &mut T) -> int32: "
                "zap.drop(x)\n"
                "def by_block(x: &option[res]) -> int32: x.drop(3)\n"
                "def early[T: drop](x: T) -> unit: drop(x)\n",
                declared)}}),
      "expected another `drop` method and the function `drop` to be callable");
}

/// A trait's name in front of a call is not guessed at when the name has
/// another meaning (chapter 12). A local name is nearer, and a declaration of
/// the file is nearer than a trait of the prelude.
auto test_reports_trait_prefix_with_two_meanings() -> void {
  constexpr auto declared = std::string_view{
      "trait shape:\n    def id(self) -> int32\n"
      "type g = { n: int32 }\n"
      "impl shape for g:\n    def id(self) -> int32: self.n\n"};
  expect_one_error(std::format("{}static let shape: g = g {{ n: 4 }}\n"
                               "def f(x: &g) -> int32: shape.id(x)\n",
                               declared),
                   8,
                   {"`shape` means more than one thing here",
                    "a trait that has `id`, and also a `static`"});
  expect_one_error(std::format("{}def shape() -> int32: 4\n"
                               "def f(x: &g) -> int32: shape.id(x)\n",
                               declared),
                   8, {"a trait that has `id`, and also a function"});
  expect_clean(
      analyze_sources(
          {{.path = "inside.cn",
            .text = std::format("module inside\n{}static let show: g = g {{ n: "
                                "4 }}\nextend g:\n    def show(self, k: int32) "
                                "-> int32: k\n"
                                "def f(shape: &g) -> int32: shape.id()\n"
                                "def h() -> int32: show.show(3)\n",
                                declared)}}),
      "expected the nearer meaning to be used");
}

/// `mut self: &t` promises a change that its type rules out (chapter 14).
auto test_reports_mut_on_a_shared_receiver() -> void {
  expect_one_error("type p = { x: int32 }\nextend p:\n"
                   "    def get(mut self: &p) -> int32: self.x\n",
                   4,
                   {"`self` of `get` is `mut`, but its type only lets the "
                    "method read it",
                    "def get(mut self: &mut p)", "or `mut self` for short"});
  expect_one_error("trait t:\n    def get(mut self: &self) -> int32\n", 3,
                   {"`self` of `get` is `mut`"});
  expect_clean(analyze_sources({{.path = "inside.cn", .text = R"(module inside
type p = { x: int32 }
extend p:
    def a(self: &p) -> int32: self.x
    def b(mut self: &mut p) -> unit:
        self.x = 1
    def c(self: &mut p) -> unit:
        self.x = 1
    def d(mut self: p) -> int32:
        self.x = 1
        return self.x
)"}}),
               "expected the other receivers to be accepted");
}

/// Two functions of a module, or of one block, with the same name are an
/// error (todo 217). A name may repeat between modules, and between blocks
/// that give different types a method.
auto test_reports_repeated_function_name() -> void {
  expect_one_error("def f() -> int32: 1\ndef f(x: int32) -> int32: x\n", 3,
                   {"duplicate declaration name `f` in module `inside`",
                    "`f` was first declared here as a function",
                    "A module has one function of each name"});
  expect_one_error("module near:\n    pub def f() -> int32: 1\n"
                   "    pub def f() -> int32: 2\n",
                   4,
                   {"duplicate declaration name `f` in module `inside.near`"});
  expect_one_error("signature s:\n    def m() -> int32\nmodule wrap[S: s]:\n"
                   "    pub def f() -> int32: 1\n    pub def f() -> int32: 2\n",
                   6,
                   {"duplicate declaration name `f` in module `inside.wrap`"});
  expect_one_error(
      "type pt = { x: int32 }\nextend pt:\n"
      "    def a(self) -> int32: 1\n    static def a() -> int32: 2\n",
      5, {"this `extend` block has two functions named `a`"});
  expect_one_error("type pt = { x: int32 }\ntrait size:\n"
                   "    def size(self) -> int32\nimpl size for pt:\n"
                   "    def size(self) -> int32: 1\n"
                   "    def size(self) -> int32: 2\n",
                   7, {"this `impl` block has two functions named `size`"});
  expect_one_error("trait size:\n    def size(self) -> int32\n"
                   "    def size(self) -> int32: 1\n",
                   4, {"this trait has two functions named `size`"});
  const auto split = analyze_sources(
      {{.path = "a.cn", .text = "module split\ndef f() -> int32: 1\n"},
       {.path = "b.cn", .text = "module split\ndef f() -> int32: 2\n"}});
  expect(split.error_count == 1, split.diagnostics);
  expect_diagnostic(split, "duplicate declaration name `f` in module `split`",
                    "expected a repeat in another file of the module found");
  expect_clean(analyze_sources({{.path = "inside.cn", .text = R"(module inside
def f() -> int32: 1
module near:
    pub def f() -> int32: 2
type a = { x: int32 }
type b = { x: int32 }
extend a:
    def f(self) -> int32: 3
extend b:
    def f(self) -> int32: 4
)"}}),
               "expected one name in different modules and types accepted");
}

/// Two declarations that one name could mean are an error (todo 255), also
/// when they are not functions: two values or two types of a module over all
/// its files, a method of two `extend` blocks of one module, and the names of
/// one list of type parameters or associated types.
auto test_reports_repeated_names() -> void {
  expect_one_error("static let k: int32 = 1\nstatic let k: int32 = 2\n", 3,
                   {"duplicate declaration name `k` in module `inside`",
                    "`k` was first declared here as a static binding"});
  expect_one_error("def k() -> int32: 1\nstatic let k: int32 = 2\n", 3,
                   {"duplicate declaration name `k` in module `inside`",
                    "`k` was first declared here as a function"});
  expect_one_error("def f[T, T](x: T) -> int32: 1\n", 2,
                   {"this list has two type parameters named `T`"});
  expect_one_error("type r = { a: int32 }\nextend r:\n"
                   "    def f[T, T](self, x: T) -> int32: 1\n",
                   4, {"this list has two type parameters named `T`"});
  expect_one_error("concept c[T, T]:\n    T: eq\n", 2,
                   {"this list has two type parameters named `T`"});
  expect_one_error("trait t:\n    type item\n    type item\n", 4,
                   {"this trait has two associated types named `item`",
                    "`item` was first declared here as an associated type"});
  expect_one_error(
      "type r = { a: int32 }\n"
      "extend r:\n    def f(self) -> int32: 1\n"
      "extend r:\n    def f(self) -> int32: 2\n",
      6, {"`r` has two functions named `f`", "`f` is first declared here"});
  const auto split = analyze_sources(
      {{.path = "a.cn", .text = "module split\ntype r = { a: int32 }\n"},
       {.path = "b.cn",
        .text = "module split\ntrait r:\n    def f(self) -> int32\n"}});
  expect(split.error_count == 1, split.diagnostics);
  expect_diagnostic(split, "duplicate declaration name `r` in module `split`",
                    "expected a repeat in another file of the module found");
  // Blocks for two instances of a type, and a value beside a type.
  expect_clean(analyze_sources({{.path = "inside.cn", .text = R"(module inside
type r[T] = { a: T }
extend r[int32]:
    def f(self) -> int32: 1
extend r[str]:
    def f(self) -> int32: 2
type k = { a: int32 }
def k() -> k: k { a: 1 }
)"}}),
               "expected these names not to repeat");
}

/// Every form of a `use` that names nothing is reported once, at the `use`
/// (todo 234), wherever it is written and whatever its path starts with.
auto test_reports_use_of_nothing() -> void {
  expect_one_error("use bogus.thing\n", 2,
                   {"there is no module named `bogus`"});
  expect_one_error("use bogus.*\n", 2, {"there is no module named `bogus`"});
  expect_one_error("use super.thing\n", 2,
                   {"`super` has no parent module in `inside`"});
  expect_one_error("module near:\n    use super.missing\n", 3,
                   {"module `inside` has no member named `missing`"});
  expect_one_error("module near:\n    use super.super.missing\n", 3,
                   {"`super` has no parent module in `inside.near`"});
  // A module's own name does not start the path of its submodule.
  expect_one_error(
      "module near:\n    pub def f() -> int32: 1\n"
      "use near.f\n",
      4, {"there is no module named `near`", "write `use inside.near...`"});
  // Two re-exports that lead to each other, beside a use of each module. Every
  // `use` that names nothing is reported.
  const auto cycle =
      analyze_sources({{.path = "inside.cn", .text = R"(module inside
module a:
    pub use inside.b.x
module b:
    pub def f() -> int32: 1
    pub use inside.a.x
use inside.a.x
use inside.b.f
use inside.b.gone
)"}});
  expect(cycle.error_count == 4, cycle.diagnostics);
  for (const auto *line : {"--> inside.cn:3:", "--> inside.cn:6:",
                           "--> inside.cn:7:", "--> inside.cn:9:"}) {
    expect_diagnostic(cycle, line, "expected each of these uses reported");
  }
  // In a parameterized module, also through its parameter.
  constexpr auto wrap = std::string_view{
      "signature s:\n    def m() -> int32\n"
      "module given:\n    pub def m() -> int32: 1\n"
      "module wrap[S: s]:\n    use {}.missing\n"
      "    pub def f() -> int32: S.m()\nuse inside.wrap[inside.given] as w\n"};
  const auto with = [&](std::string_view root) -> std::string {
    auto text = std::string(wrap);
    return text.replace(text.find("{}"), 2, root);
  };
  expect_one_error(with("super"), 7,
                   {"module `inside` has no member named `missing`"});
  expect_one_error(with("S"), 7,
                   {"module `inside.given` has no member named `missing`"});
}

/// An `impl` names a trait. A function of that name is not one, also when it is
/// imported and the name has type arguments (todo 254).
auto test_reports_impl_of_a_function() -> void {
  expect_one_error("module near:\n    pub def iter() -> int32: 1\n"
                   "use inside.near.iter\ntype bag = { n: int32 }\n"
                   "impl iter[int32] for bag:\n"
                   "    def next(mut self) -> int32: 1\n",
                   6, {"undefined type `iter`"});
}

/// A module may import a module declared in it: both names mean that module.
/// What a wildcard brings in never hides a submodule of the module's own.
auto test_import_beside_own_submodule() -> void {
  expect_clean(analyze_sources({{.path = "inside.cn", .text = R"(module inside
module lib:
    pub type t = { pub a: int32 }
    pub module near:
        pub type wrong = { a: int32 }
module near:
    pub type right = { a: int32 }
use inside.lib
use inside.lib.*
def f(x: lib.t, y: near.right) -> int32: x.a
)"}}),
               "expected the submodules to be found");
  expect_clean(analyze_sources({{.path = "inside.cn", .text = R"(module inside
module a:
    pub module near:
        pub def f() -> int32: 1
module b:
    pub module near:
        pub def g() -> int32: 2
    def f() -> int32: near.g()
module c:
    static let near: int32 = 5
    def f() -> int32: near
use inside.a.*
def f() -> int32: near.f()
)"}}),
               "expected the names of `b` and `c` to come first in them");
  expect_one_error("module a:\n    pub module near:\n"
                   "        pub def f() -> int32: 1\n"
                   "module b:\n    pub module near:\n"
                   "        pub def f() -> int32: 2\n"
                   "use inside.a.*\nuse inside.b.*\n",
                   9,
                   {"`near` names both the module `inside.b.near` and the "
                    "module `inside.a.near`"});
}

/// A parameter of a parameterized module is a module (todo 233): one with no
/// bound, or a bound that is not a signature, is reported at the declaration,
/// and an instantiation of the module is not reported again.
auto test_reports_module_parameter_that_is_not_a_module() -> void {
  const auto expect_rejected = [](std::string_view param,
                                  std::string_view arg) -> void {
    expect_one_error(std::format("use wrap[{}] as w\nmodule wrap[{}]:\n"
                                 "    pub def id() -> int32: 1\n"
                                 "def f() -> int32: w.id()\n",
                                 arg, param),
                     3,
                     {"of the module `wrap` is not a module",
                      "A parameterized module takes modules only"});
  };
  expect_rejected("T", "int32");
  expect_rejected("T: eq", "int32");
  expect_rejected("n: usize", "3");
}

/// An unsigned number has no negative, so `-` on one is an error (todo 115),
/// also where the type is known only from the use of the value.
auto test_reports_negated_unsigned() -> void {
  expect_one_error("def f(x: usize) -> usize: -x\n", 2,
                   {"`usize`", "has no negative"});
  expect_one_error("def f() -> uint8: -1\n", 2, {"`uint8`"});
  expect_one_error("def f() -> uint16:\n    let x = -4\n    return x\n", 3,
                   {"`uint16`"});
  expect_one_error("def f(x: uint8) -> int32:\n    return match x:\n"
                   "        -1 => 1\n        _ => 2\n",
                   4, {"`uint8`"});
  expect_one_error("def f(x: uint8) -> int32:\n    return match x:\n"
                   "        -1..3 => 1\n        _ => 2\n",
                   4, {"`uint8`"});
}

/// Raw pointers have `==` and `!=`, for one type of referent, and nothing
/// else.
auto test_reports_operator_on_raw_pointers() -> void {
  expect_one_error("def f(p: *int32, q: *int32) -> bool: p < q\n", 2,
                   {"raw pointers have no order"});
  expect_one_error("def f(p: *int32, q: *int64) -> bool: p == q\n", 2,
                   {"`*int64`"});
  // A raw pointer has `eq` (corpus `430_raw_pointer_satisfies_eq`), and no
  // `ord` or `hash`.
  expect_one_error("def g[T: ord](x: T) -> bool: x < x\n"
                   "def f(p: *int32) -> bool: g(p)\n",
                   3, {"`ord`"});
  expect_one_error("def f(p: *int32, q: *int64) -> bool: p.eq(&q)\n", 2,
                   {"expected `&*int32`, found `&*int64`"});
}

/// The end of a range pattern is a number, and a negative one is checked
/// against the type like any other literal.
auto test_reports_bad_negative_pattern() -> void {
  expect_one_error("def f(x: int8) -> int32:\n    return match x:\n"
                   "        -129 => 1\n        _ => 2\n",
                   4, {"`int8`"});
  expect_one_error("def f(x: int32) -> int32:\n    return match x:\n"
                   "        -1.5 => 1\n        _ => 2\n",
                   4, {"`int32`"});
  expect_one_error("def f(x: char) -> int32:\n    return match x:\n"
                   "        -5 => 1\n        _ => 2\n",
                   4, {"`char`"});
  expect_one_error("def f(x: int32) -> int32:\n    return match x:\n"
                   "        ..0 => 1\n        1.. => 2\n",
                   3, {"-"});
}

/// spec/todo.md item 7: `box[int32] { cur: @none }` — a struct literal whose
/// head carries explicit generic arguments. The parser fix alone (accepting
/// the syntax) would still leave the arguments unused if the checker fell
/// through to field-driven inference the way a bare `holder { ... }` does;
/// asserting a *rejection* here proves the explicit `str` argument, not the
/// field's own `int32` value, is what `cur`'s expected type came from — a
/// version that silently ignored the explicit argument and only inferred
/// from fields would accept this program instead.
auto test_generic_struct_literal_explicit_type_args_drive_field_types()
    -> void {
  const auto analyzed = analyze_sources({{
      .path = "explicit_struct_type_args.cn",
      .text = read_program(
          "generic_struct_literal_explicit_type_args_drive_field_types.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected the explicit `str` argument to make the `int32` field "
         "value a type error");
  expect_diagnostic(analyzed, "expected `str`, found `int32`",
                    "expected a field type mismatch against the explicit "
                    "type argument");
}

/// The companion acceptance case: the same explicit argument, but the field
/// value actually matches it.
auto test_generic_struct_literal_explicit_type_args_accepted() -> void {
  const auto analyzed = analyze_sources({{
      .path = "explicit_struct_type_args_ok.cn",
      .text =
          read_program("generic_struct_literal_explicit_type_args_accepted.cn"),
  }});
  expect_clean(analyzed, analyzed.diagnostics);
}

/// A wrong number of explicit type arguments on a struct-literal head must
/// be diagnosed exactly like the same mismatch in type position (`holder[
/// int32, int32]` as an annotation) rather than silently truncated or
/// padded.
auto test_generic_struct_literal_wrong_type_arg_count() -> void {
  const auto analyzed = analyze_sources({{
      .path = "explicit_struct_type_args_arity.cn",
      .text = read_program("generic_struct_literal_wrong_type_arg_count.cn"),
  }});
  expect(analyzed.error_count > 0,
         "expected a wrong-arity explicit struct-literal instantiation to "
         "be rejected");
  expect_diagnostic(analyzed, "expects 1 type argument, found 2",
                    "expected the arity-mismatch diagnostic");
}

} // namespace

auto test_reports_write_through_deref() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_assign_through_deref.cn");
  expect(analyzed.error_count == 3,
         "expected the assignment, the `&mut`, and the `mut self` call "
         "through `deref` each to be rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "cannot assign to a value reached through `handle`'s "
                    "`deref`",
                    "expected `h.x = 1` through `deref` to be rejected");
  expect_diagnostic(analyzed,
                    "cannot mutably borrow a value reached through "
                    "`handle`'s `deref`",
                    "expected `&mut h.y` through `deref` to be rejected");
  expect_diagnostic(analyzed, "cannot call `bump` through `handle`'s `deref`",
                    "expected a `mut self` method through `deref` to be "
                    "rejected");
  expect_diagnostic(analyzed, "share a `mutex[T]`",
                    "expected the help to point at `mutex[T]`");
}

auto test_reports_write_through_shared() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_mutate_through_shared.cn");
  expect(analyzed.error_count == 4,
         "expected each write through a `shared[T]` handle to be rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "cannot assign to a value reached through "
                    "`shared[point]`'s `deref`",
                    "expected `h.x = 1` through `shared` to be rejected");
  expect_diagnostic(analyzed,
                    "cannot mutably borrow a value reached through "
                    "`shared[point]`'s `deref`",
                    "expected `&mut h.y` through `shared` to be rejected");
  expect_diagnostic(analyzed,
                    "cannot call `bump` through `shared[point]`'s `deref`",
                    "expected a `mut self` method through `shared` to be "
                    "rejected");
  expect_diagnostic(analyzed,
                    "cannot assign to a value reached through "
                    "`shared[int32]`'s `deref`",
                    "expected `*h = 2` on a `shared` handle to be rejected");
}

auto test_reports_deref_operator_misuse() -> void {
  const auto analyzed = analyze_test_data_file("reject_deref_operator.cn");
  expect(analyzed.error_count == 3,
         "expected `*` on an `int32`, an assignment to `*h`, and `&mut *h` "
         "each to be rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "cannot dereference a value of type `int32`",
                    "expected `*x` on an `int32` to be rejected");
  expect_diagnostic(analyzed, "implement `deref`",
                    "expected the help to mention `deref`");
  expect_diagnostic(analyzed,
                    "cannot assign to a value reached through `handle`'s "
                    "`deref`",
                    "expected `*h = ...` through `deref` to be rejected");
  expect_diagnostic(analyzed,
                    "cannot mutably borrow a value reached through "
                    "`handle`'s `deref`",
                    "expected `&mut *h` through `deref` to be rejected");
}

auto test_reports_member_missing_through_deref() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_member_missing_through_deref.cn");
  expect(analyzed.error_count == 2,
         "expected one error per missing member:\n" + analyzed.diagnostics);
  expect_diagnostic(analyzed, "no field `z` on struct `handle`",
                    "expected the missing field to be reported on the handle");
  expect_diagnostic(analyzed, "no method `length` on type `handle`",
                    "expected the missing method to be reported on the "
                    "handle");
  expect_diagnostic(analyzed,
                    "`handle` implements `deref`, so its target `point` was "
                    "searched as well",
                    "expected the note to say the target was searched");
}

auto test_rejects_task_block_exits() -> void {
  const auto analyzed = analyze_test_data_file("reject_task_block_exits.cn");
  expect(analyzed.error_count == 2,
         "expected `?` and `return` in an `async:` block to be rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "`?` cannot leave an `async:` or `on(...)` block",
                    "expected `?` inside an `async:` block to be rejected");
  expect_diagnostic(analyzed,
                    "`return` cannot leave an `async:` or `on(...)` block",
                    "expected `return` inside an `async:` block to be "
                    "rejected");
}

auto test_rejects_on_sender_that_is_not_a_task() -> void {
  const auto analyzed = analyze_test_data_file("reject_on_sender_not_task.cn");
  expect(analyzed.error_count == 1,
         "expected `on(pool, 3)` to be rejected once:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "`on(ctx, ...)` runs a task, and this is not one",
                    "expected a non-task sender to be rejected");
  expect_diagnostic(analyzed, "this is a number",
                    "expected the label to describe the literal sender");
}

auto test_rejects_task_function_values() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_task_function_values.cn");
  expect(analyzed.error_count == 6,
         "expected six function-value and task crossings to be rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "this moves into the task, and it captures `h`",
                    "expected a lambda capturing a raw pointer to be "
                    "rejected, directly and through `let`");
  expect_diagnostic(analyzed,
                    "cannot tell what this `fn() -> int32` takes to another "
                    "task",
                    "expected a function-value parameter to be rejected");
  expect_diagnostic(analyzed,
                    "cannot tell what this `task[int32]` takes to another "
                    "task",
                    "expected a task parameter to be rejected");
  expect_diagnostic(analyzed,
                    "It contains `fn() -> int32`, and a function "
                    "type does not say what it carries",
                    "expected a function value inside a struct to be "
                    "rejected");
  expect_diagnostic(analyzed,
                    "`f` is captured by this task, and it captures `h`",
                    "expected a captured lambda to take its captures to the "
                    "pool");
}

auto test_accepts_task_function_values() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_task_function_values.cn");
  expect_clean(analyzed,
               std::string("expected visible lambdas, named functions and "
                           "`let` tasks to cross to another task:\n") +
                   analyzed.diagnostics);
}

auto test_accepts_sync_values_that_are_only_send() -> void {
  const auto analyzed = analyze_test_data_file("accept_sync_send_only.cn");
  expect_clean(analyzed,
               std::string("expected a shared mutex, channel ends and a watch "
                           "reader of a send-only `T` to cross to another "
                           "task:\n") +
                   analyzed.diagnostics);
}

auto test_rejects_sync_values_that_need_share() -> void {
  const auto analyzed = analyze_test_data_file("reject_sync_needs_share.cn");
  expect(analyzed.error_count == 2,
         "expected a shared rwlock of a send-only `T` and a channel of a "
         "non-send `T` to be rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "write `impl share for solo`",
                    "expected the rwlock's `T` to need `share`");
  expect_diagnostic(analyzed, "write `impl send for loose`",
                    "expected the channel's `T` to need `send`");
}

auto test_rejects_on_io_non_sendable() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_on_io_crosses_threads.cn");
  expect(analyzed.error_count == 3,
         "expected three non-sendable crossings into `on(io)` to be "
         "rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "`p` is captured by this task",
                    "expected a raw pointer captured by `on(io):` to be "
                    "rejected");
  expect_diagnostic(analyzed, "`handle` cannot be sent to another task",
                    "expected a raw-pointer argument to `on(io, task)` to be "
                    "rejected");
  expect_diagnostic(analyzed,
                    "`f` is captured by this task, and it captures `h`",
                    "expected a captured lambda to take its captures into "
                    "`on(io)`");
}

auto test_accepts_on_io_sendable() -> void {
  const auto analyzed = analyze_test_data_file("accept_on_io_sendable.cn");
  expect_clean(analyzed, std::string("expected owned values, shared borrows of "
                                     "immutable data and a mutex to cross into "
                                     "`on(io)`:\n") +
                             analyzed.diagnostics);
}

auto test_rejects_non_task_spawned() -> void {
  const auto analyzed = analyze_test_data_file("reject_non_task_spawned.cn");
  expect(analyzed.error_count == 3,
         "expected `c.spawn`, `par:` and `race:` of non-tasks to be "
         "rejected:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "`c.spawn(...)` runs a task, and this is not one",
                    "expected `c.spawn(t.spawn())` to be rejected");
  expect_diagnostic(analyzed, "`par:` runs tasks, and this is not one",
                    "expected a non-task `par:` branch to be rejected");
  expect_diagnostic(analyzed, "`race:` runs tasks, and this is not one",
                    "expected a non-task `race:` branch to be rejected");
}

// ==========================================================================
//  Checker records read directly
// ==========================================================================

namespace {

/// One session checked with the prelude, kept alive so a test can read the
/// checker's tables and find nodes in the ASTs they are keyed by.
struct checked_session {
  cinder::source_manager sources;
  std::vector<cinder::ast::ptr<cinder::ast::file>> ast_files;
  std::unique_ptr<checked_records> records;
  const checked_records &checked() const { return *records; }
  /// The last fixture's file: the test's own, after the prelude.
  cinder::file_id_type last_file{};
};

auto check_with_prelude(const std::vector<source_fixture> &extra)
    -> std::unique_ptr<checked_session> {
  auto session = std::make_unique<checked_session>();
  auto fixtures = prelude_fixtures();
  fixtures.insert(fixtures.end(), extra.begin(), extra.end());
  auto diag = cinder::diagnostic_bag{};
  auto file_has_errors = std::vector<bool>{};
  auto parsed_modules = std::vector<cinder::semantic::parsed_module>{};
  for (const auto &fixture : fixtures) {
    const auto file_id = session->sources.add_file(fixture.path, fixture.text);
    expect(file_id.has_value(), "expected fixture source to register");
    if (file_has_errors.size() <= static_cast<size_t>(*file_id)) {
      file_has_errors.resize(static_cast<size_t>(*file_id) + 1, false);
    }
    session->last_file = *file_id;
    const auto *file = session->sources.get(*file_id);
    auto lexer = cinder::lexer(file->source(), file->id(), diag);
    auto parser = cinder::parser(lexer.tokenize(), file->id(), diag);
    auto ast_file = parser.parse_file();
    parsed_modules.push_back(cinder::semantic::parsed_module{
        .file_id = *file_id, .ast_file = ast_file.get()});
    session->ast_files.push_back(std::move(ast_file));
  }
  session->records =
      check_keeping_records(parsed_modules, diag, file_has_errors);
  if (diag.error_count() != 0) {
    std::cerr << cinder::diagnostic_renderer(session->sources, false)
                     .render_all(diag);
    fail("expected the fixtures to check cleanly");
  }
  return session;
}

/// The `trait_method_signatures` entry for `trait.method`, or null.
auto trait_signature(const checked_records &checked,
                     std::string_view module, std::string_view trait,
                     std::string_view method)
    -> const cinder::semantic::trait_method_signature * {
  for (const auto &[decl, sig] : checked.output.trait_method_signatures) {
    if (decl != nullptr && decl->name == method && sig.trait_name == trait &&
        sig.owner_module == module) {
      return &sig;
    }
  }
  return nullptr;
}

} // namespace

auto test_trait_method_signatures() -> void {
  // A call through a bound is checked against the trait's own signature for
  // the method (`trait_method_signatures`), so the table must say exactly
  // what each trait declares, receiver first.
  const auto session =
      check_with_prelude({{.path = "trait_sigs.cn", .text = R"(module trait_sigs

trait holder:
    type item
    def get(self) -> self.item

trait sized_maker:
    def make[n: usize]() -> array[int32, n]

trait resettable:
    def reset(mut self)

# Named like std.iter's trait, but with a borrowed `self`.
trait into_iterator[T]:
    def into_iter(self) -> list[T]

def main() -> int32:
    return 0
)"}});
  const auto &checked = session->checked();
  const auto show = [&](cinder::semantic::type_id id) {
    return checked.types.spelling(id);
  };
  const auto names = [&](const cinder::semantic::trait_method_signature &sig) {
    auto out = std::string{};
    for (const auto param : sig.generic_params) {
      out += (out.empty() ? "" : ", ") + show(param);
    }
    return out;
  };
  using cinder::semantic::receiver_mode;

  const auto *next = trait_signature(checked, "std.iter", "iterator", "next");
  expect(next != nullptr, "expected `iterator.next` in the table");
  expect(show(next->signature) == "fn(&mut self) -> option[T]" &&
             names(*next) == "self, T" &&
             next->receiver == receiver_mode::exclusive &&
             next->owner_module == "std.iter",
         std::format("expected `iterator.next` to be `fn(&mut self) -> "
                     "option[T]` over `self, T` in std.iter, got `{}` over "
                     "`{}` in {}",
                     show(next->signature), names(*next), next->owner_module));

  const auto *into_iter =
      trait_signature(checked, "trait_sigs", "into_iterator", "into_iter");
  expect(
      into_iter != nullptr && into_iter->receiver == receiver_mode::shared &&
          show(checked.types.entry(into_iter->signature).args.at(0)) == "&self",
      "expected a module's own `into_iterator.into_iter` to borrow `self`");
  const auto *consuming =
      trait_signature(checked, "std.iter", "into_iterator", "into_iter");
  expect(consuming != nullptr &&
             consuming->receiver == receiver_mode::consuming,
         "expected std.iter's `into_iter` to consume a by-value `self`");

  const auto *zero = trait_signature(checked, "std.traits", "zero", "zero");
  expect(zero != nullptr && show(zero->signature) == "fn() -> self" &&
             zero->receiver == receiver_mode::none,
         std::format("expected `zero.zero` to be `fn() -> self`, got `{}`",
                     zero == nullptr ? "-" : show(zero->signature)));

  const auto *reset =
      trait_signature(checked, "trait_sigs", "resettable", "reset");
  expect(reset != nullptr && show(reset->signature) == "fn(&mut self) -> unit",
         "expected a method with no result type to return `unit`");

  const auto *make =
      trait_signature(checked, "trait_sigs", "sized_maker", "make");
  expect(make != nullptr && names(*make) == "self, n",
         "expected `sized_maker.make` to list `self` and its own `n`");

  // An associated type in a signature is the projection of `self`.
  const auto *iterate =
      trait_signature(checked, "std.iter", "into_iterator", "into_iter");
  expect(iterate != nullptr &&
             show(iterate->signature) == "fn(self) -> self.iter",
         std::format("expected std.iter's `into_iter` to be `fn(self) -> "
                     "self.iter`, got `{}`",
                     iterate == nullptr ? "-" : show(iterate->signature)));
  const auto *get = trait_signature(checked, "trait_sigs", "holder", "get");
  expect(get != nullptr && show(get->signature) == "fn(&self) -> self.item",
         std::format("expected `holder.get` to be `fn(&self) -> self.item`, "
                     "got `{}`",
                     get == nullptr ? "-" : show(get->signature)));
}

auto test_template_callee_arguments() -> void {
  // Inside a template, a call to a template records the callee's arguments
  // in the caller's parameters (`template_args`), the block's first and the
  // callee's own after, so the typed core can call the template itself.
  const auto session =
      check_with_prelude({{.path = "tmpl_args.cn", .text = R"(module tmpl_args

use std.mem.{drop_in_place}

type bag[T] = { pub items: list[T] }

extend[T] bag[T]:
    static def width[U]() -> usize:
        return 0

    def both(self) -> usize:
        return bag[T].width[int64]()

    def grow(mut self, n: usize):
        self.items.reserve(n)

machine def destroy[T](p: *mut T):
    drop_in_place[T](p)

def main() -> int32:
    let b = bag[int32] { items: [1, 2] }
    return b.both() as int32
)"}});
  const auto &checked = session->checked();
  const auto user_file = session->last_file;
  // Callee name to its recorded arguments, for the user file's calls.
  auto found = std::vector<std::pair<std::string, std::string>>{};
  for (const auto &[call, record] : checked.resolved_callees) {
    const auto where = checked.node_files.find(call);
    if (record.decl == nullptr || record.template_args.empty() ||
        where == checked.node_files.end() || where->second != user_file) {
      continue;
    }
    auto args = std::string{};
    for (const auto arg : record.template_args) {
      args += (args.empty() ? "" : ", ") + checked.types.spelling(arg);
    }
    found.emplace_back(record.decl->name, args);
  }
  const auto has = [&](std::string_view name, std::string_view args) -> bool {
    return std::ranges::any_of(found, [&](const auto &item) -> bool {
      return item.first == name && item.second == args;
    });
  };
  auto listed = std::string{};
  for (const auto &[name, args] : found) {
    listed += std::format(" {}[{}]", name, args);
  }
  expect(has("reserve", "T"),
         "expected `self.items.reserve(n)` in `extend[T] bag[T]` to record "
         "`[T]`; recorded:" +
             listed);
  expect(has("width", "T, int64"),
         "expected `bag[T].width[int64]()` to record the block's `T`, then "
         "its own `int64`; recorded:" +
             listed);
  expect(has("drop_in_place", "T"),
         "expected `drop_in_place[T](p)` in a generic free function to record "
         "`[T]`; recorded:" +
             listed);

  // The standard library's own template: `list[T].push` grows through
  // `self.reserve(grown)`.
  const auto std_reserve = std::ranges::any_of(
      checked.resolved_callees, [&](const auto &item) -> bool {
        const auto &record = item.second;
        return record.decl != nullptr && record.decl->name == "reserve" &&
               record.impl_target_type == "list" &&
               record.template_args.size() == 1 &&
               checked.types.spelling(record.template_args.front()) == "T";
      });
  expect(std_reserve, "expected std.list's `self.reserve(grown)` to record "
                      "`[T]`");
}

auto test_place_records_reach_through_references() -> void {
  // Each place read through references records how many layers its user
  // reads through (`place_reach::through`), from the place's own type: a
  // field's receiver, a `match` subject, a called function value and a
  // builtin method's receiver. A written place records the binding it is
  // rooted at (`place_origin`), which the mutability checks read.
  const auto session = check_with_prelude(
      {{.path = "place_reach.cn", .text = R"(module place_reach

type point = { x: int32, y: int32 }

def through_two(p: &&point) -> int32:
    return p.x + (p).y

def subject(o: &option[int32]) -> int32:
    return match o:
        @some(v) => v
        @none => 0

def call_it(f: &mut fn(int32) -> int32) -> int32:
    return f(1)

def length(s: &str) -> usize:
    return s.len()

def main() -> int32:
    var q = point{x: 1, y: 2}
    q.y = 3
    return q.y
)"}});
  const auto &checked = session->checked();
  const auto *file = session->sources.get(session->last_file);
  expect(file != nullptr, "expected the place_reach fixture's source");
  const auto text_of = [&](const cinder::ast::node &node) -> std::string {
    return std::string(file->source().substr(
        node.span.start, node.span.end - node.span.start));
  };
  auto through = std::vector<std::string>{};
  auto roots = std::vector<std::string>{};
  for (const auto &[node, place] : checked.places) {
    const auto where = checked.node_files.find(node);
    if (where == checked.node_files.end() ||
        where->second != session->last_file) {
      continue;
    }
    if (place.base.through.has_value() && !place.base.through->pending) {
      through.push_back(std::format("{}:{}", text_of(*node),
                                    place.base.through->derefs));
    }
    // A dotted path's segment `i` is read through what the path reached
    // before it.
    for (std::size_t i = 0; i < place.segments.size(); ++i) {
      const auto &segment = place.segments[i].through;
      if (segment.has_value() && !segment->pending) {
        through.push_back(
            std::format("{}#{}:{}", text_of(*node), i, segment->derefs));
      }
    }
    if (!place.origin.root.empty()) {
      roots.push_back(std::format("{}<-{}", text_of(*node), place.origin.root));
    }
  }
  const auto has = [](const std::vector<std::string> &all,
                      std::string_view want) -> bool {
    return std::ranges::find(all, want) != all.end();
  };
  auto shown = std::string{};
  for (const auto &each : through) {
    shown += " " + each;
  }
  for (const auto *want : {"p.x#1:2", "(p):2", "o:1", "f:1", "s:1",
                            "q.y#1:0"}) {
    expect(has(through, want),
           std::format("expected a place read through references to record "
                       "`{}`; got:{}",
                       want, shown));
  }
  expect(has(roots, "q.y<-q"),
         "expected the written place `q.y` to record its root `q`");
}

auto test_dispatch_and_bound_template_arguments() -> void {
  // Inside a template, the dispatch tables record a template callee's
  // arguments too (an index, a list literal, a `for` loop, a `deref`
  // step), and a call through a bound records the trait's method with the
  // bound's `Self` and trait arguments.
  const auto session = check_with_prelude(
      {{.path = "dispatch_args.cn", .text = R"(module dispatch_args

use std.sync.mutex

trait counter[T]:
    def bump(mut self) -> T

def first[T](xs: list[T]) -> T:
    return xs[0]

def pair[T](x: T) -> list[T]:
    return [x, x]

def count[T](xs: list[T]) -> usize:
    var n: usize = 0
    for x in xs:
        n = n + 1
    return n

def append[T](m: &mutex[list[T]], v: T) -> unit:
    var guard = m.lock()
    guard.push(v)

def bumped[C, T](c: C) -> T where C: counter[T]:
    var k = c
    return k.bump()

def main() -> int32:
    return 0
)"}});
  const auto &checked = session->checked();
  const auto user_file = session->last_file;
  const auto show_args =
      [&](const std::vector<cinder::semantic::type_id> &args) {
        auto out = std::string{};
        for (const auto arg : args) {
          out += (out.empty() ? "" : ", ") + checked.types.spelling(arg);
        }
        return out;
      };
  const auto in_user_file = [&](const void *node) -> bool {
    const auto where =
        checked.node_files.find(static_cast<const cinder::ast::node *>(node));
    return where != checked.node_files.end() && where->second == user_file;
  };

  auto index = std::string{};
  for (const auto &[node, place] : checked.places) {
    if (in_user_file(node) && place.index_at.has_value() &&
        place.index_at->decl != nullptr) {
      index += std::format(" {}[{}]", place.index_at->decl->name,
                           show_args(place.index_at->template_args));
    }
  }
  expect(index == " index_at[T]",
         "expected `xs[0]` on a `list[T]` to record `index_at` at `[T]`; got:" +
             index);

  auto literal = std::string{};
  for (const auto &[node, conversion] :
       checked.array_literal_conversions) {
    if (in_user_file(node) && conversion.callee.decl != nullptr) {
      literal += std::format(" {}[{}]", conversion.callee.decl->name,
                             show_args(conversion.callee.template_args));
    }
  }
  expect(literal == " from_array[T, 2]",
         "expected `[x, x]` as a `list[T]` to record `from_array` at "
         "`[T, 2]`; got:" +
             literal);

  auto loop = std::string{};
  for (const auto &[node, dispatch] : checked.for_iterator_dispatches) {
    if (in_user_file(node->iterable.get()) && dispatch.decl != nullptr &&
        dispatch.adapter_decl != nullptr) {
      loop +=
          std::format(" {}[{}] {}[{}]", dispatch.adapter_decl->name,
                      show_args(dispatch.adapter_template_args),
                      dispatch.decl->name, show_args(dispatch.template_args));
    }
  }
  expect(loop == " into_iter[T] next[T]",
         "expected `for x in xs` on a `list[T]` to record `into_iter` and "
         "`next` at `[T]`; got:" +
             loop);

  auto deref = std::string{};
  for (const auto &[node, place] : checked.places) {
    if (in_user_file(node)) {
      for (const auto &step : place.base.deref) {
        deref += std::format(
            " {}[{}]",
            step.callee.decl != nullptr ? step.callee.decl->name : "-",
            show_args(step.callee.template_args));
      }
    }
  }
  auto push = std::string{};
  auto bound = std::string{};
  for (const auto &[call, record] : checked.resolved_callees) {
    if (!in_user_file(call) || record.decl == nullptr) {
      continue;
    }
    if (record.decl->name == "push") {
      push += std::format(" [{}]", show_args(record.template_args));
    }
    if (record.bound.has_value()) {
      bound += std::format(" {} self={} trait=[{}] own=[{}]", record.decl->name,
                           checked.types.spelling(record.bound->self_type),
                           show_args(record.bound->trait_args),
                           show_args(record.template_args));
    }
  }
  expect(deref == " deref[list[T]]",
         "expected `guard.push(v)` to record the guard's `deref` at "
         "`[list[T]]`; got:" +
             deref);
  expect(push == " [T]",
         "expected `guard.push(v)` to record `push` at `[T]`; got:" + push);
  expect(bound == " bump self=C trait=[T] own=[]",
         "expected `k.bump()` to record the trait's `bump` with `C` and "
         "`[T]`; got:" +
             bound);
}

// ==========================================================================
//  Settled constructor types (todo 41)
// ==========================================================================

namespace {

/// Whether `id` still holds a type nothing settled: an `unknown` hole or an
/// inference variable, anywhere inside it.
auto holds_unsettled(const cinder::semantic::type_table &types,
                     cinder::semantic::type_id id) -> bool {
  const auto &entry = types.entry(id);
  if (entry.kind == cinder::semantic::type_kind::unknown_kind ||
      entry.kind == cinder::semantic::type_kind::type_var_kind) {
    return true;
  }
  for (const auto arg : entry.args) {
    if (arg != id && holds_unsettled(types, arg)) {
      return true;
    }
  }
  return entry.result != id &&
         entry.result != cinder::semantic::k_unknown_type &&
         holds_unsettled(types, entry.result);
}

/// Checks `filename` with the prelude and fails, naming each node, when an
/// expression of that file is recorded with an unsettled type.
auto expect_settled_expression_types(std::string_view filename) -> void {
  auto fixtures = prelude_fixtures();
  fixtures.push_back(source_fixture{.path = std::string(filename),
                                    .text = read_program(filename)});
  auto sources = cinder::source_manager{};
  auto diag = cinder::diagnostic_bag{};
  auto file_has_errors = std::vector<bool>{};
  auto ast_files = std::vector<cinder::ast::ptr<cinder::ast::file>>{};
  auto parsed_modules = std::vector<cinder::semantic::parsed_module>{};
  auto user_file = cinder::file_id_type{};
  for (const auto &fixture : fixtures) {
    const auto file_id = sources.add_file(fixture.path, fixture.text);
    expect(file_id.has_value(), "expected fixture source to register");
    user_file = *file_id;
    if (file_has_errors.size() <= static_cast<size_t>(*file_id)) {
      file_has_errors.resize(static_cast<size_t>(*file_id) + 1, false);
    }
    const auto *file = sources.get(*file_id);
    auto lexer = cinder::lexer(file->source(), file->id(), diag);
    auto parser = cinder::parser(lexer.tokenize(), file->id(), diag);
    auto ast_file = parser.parse_file();
    parsed_modules.push_back(cinder::semantic::parsed_module{
        .file_id = *file_id, .ast_file = ast_file.get()});
    ast_files.push_back(std::move(ast_file));
  }
  const auto checked_ptr =
      check_keeping_records(parsed_modules, diag, file_has_errors);
  const auto &checked = *checked_ptr;
  if (diag.error_count() != 0) {
    std::cerr << cinder::diagnostic_renderer(sources, false).render_all(diag);
    fail(std::format("expected {} to check cleanly", filename));
  }
  const auto *file = sources.get(user_file);
  auto unsettled = std::string{};
  for (const auto &[node, type] : checked.node_types) {
    const auto where = checked.node_files.find(node);
    // The placeholder condition an `if let` carries has no type of its own.
    if (where == checked.node_files.end() || where->second != user_file ||
        dynamic_cast<const cinder::ast::error_expr *>(node) != nullptr ||
        !holds_unsettled(checked.types, type)) {
      continue;
    }
    const auto start = static_cast<size_t>(node->span.start);
    const auto text = file->source().substr(
        start, std::min<size_t>(node->span.len(), 40));
    unsettled += std::format("  `{}` at offset {} is `{}`\n", text, start,
                             checked.types.spelling(type));
  }
  if (!unsettled.empty()) {
    std::cerr << "check_test: unsettled recorded types in " << filename
              << ":\n"
              << unsettled;
    fail(std::format("expected every expression of {} to have a settled "
                     "recorded type",
                     filename));
  }
}

/// A struct literal whose type parameters its fields do not fix takes them
/// from the type the context expects: the return type, here. Both a field
/// holding `@none` and a parameter no field mentions are covered.
auto test_struct_literal_settles_from_expected_type() -> void {
  expect_settled_expression_types("settled_constructor_from_return_type.cn");
}

/// An `@none` passed to a generic parameter takes its payload type from the
/// solution the call's other argument fixes.
auto test_none_argument_settles_from_solution() -> void {
  expect_settled_expression_types("settled_none_argument_from_sibling.cn");
}

} // namespace

struct test_case {
  const char *name;
  void (*run)();
};

/// A field without `pub` belongs to the module that declares its type
/// (ch. 12, Visibility). Reading, writing, initializing and matching one
/// from another module are each rejected; `string`'s length is the case
/// that matters for memory safety. The declaring module, its inline
/// submodules and a `pub` field are accepted.
auto test_rejects_private_field_from_another_module() -> void {
  const auto lib = source_fixture{
      .path = "lib.cn",
      .text = "module lib\n"
              "pub type holder = { pub shown: int32, hidden: int32 }\n"
              "pub def make() -> holder:\n"
              "    return holder { shown: 1, hidden: 2 }\n"
              "def own(h: holder) -> int32:\n"
              "    return h.hidden\n"
              "module inner:\n"
              "    def peek(h: super.holder) -> int32:\n"
              "        return h.hidden\n"};
  const auto expect_one = [&](std::string_view body, std::string_view needle,
                              std::string_view what) -> void {
    const auto analyzed = analyze_sources(
        {lib, source_fixture{.path = "main.cn",
                             .text = std::format("module app\nuse lib\n"
                                                 "def main() -> int32:\n{}",
                                                 body)}});
    expect_diagnostic(analyzed, needle,
                      std::format("expected {} to be rejected", what));
    expect(analyzed.error_count == 1,
           std::format("expected {} to be reported once, got:\n{}", what,
                       analyzed.diagnostics));
  };
  expect_one("    let h = lib.make()\n    return h.hidden\n",
             "the field `hidden` of `holder` is private to module `lib`",
             "a read of a private field");
  expect_one("    var h = lib.make()\n    h.hidden = 4\n    return h.shown\n",
             "the field `hidden` of `holder` is private to module `lib`",
             "a write of a private field");
  expect_one("    let h = lib.holder { shown: 1, hidden: 2 }\n"
             "    return h.shown\n",
             "the field `hidden` of `holder` is private to module `lib`",
             "a literal that sets a private field");
  expect_one("    let { shown: a, hidden: b } = lib.make()\n"
             "    return a + b\n",
             "the field `hidden` of `holder` is private to module `lib`",
             "a pattern that reads a private field");
  expect_one("    var s = \"abc\".to_string()\n    s.len = 1000\n"
             "    return 0\n",
             "the field `len` of `string` is private to module `std.string`",
             "a write of `string`'s length");
  expect_clean(
      analyze_sources(
          {lib, source_fixture{.path = "main.cn",
                               .text = "module app\nuse lib\n"
                                       "def main() -> int32:\n"
                                       "    var h = lib.make()\n"
                                       "    h.shown = 3\n"
                                       "    return h.shown\n"}}),
      "expected a `pub` field, and private fields read by their own module "
      "and its submodule, to be accepted");
}

/// A function or `extend` method without `pub` is callable only by its
/// module and that module's descendants, so a `machine` helper that trusts
/// its callers (a sort's unchecked swap) cannot be reached from elsewhere.
/// An `intrinsic def` is shared by its whole root module (`std`).
auto test_rejects_private_function_from_another_module() -> void {
  const auto lib = source_fixture{
      .path = "lib.cn",
      .text = "module lib\n"
              "pub type holder = { pub n: int32 }\n"
              "def hidden() -> int32:\n"
              "    return 1\n"
              "pub def shown() -> int32:\n"
              "    return hidden()\n"
              "extend holder:\n"
              "    def secret(self) -> int32:\n"
              "        return self.n\n"
              "    pub def open(self) -> int32:\n"
              "        return self.secret()\n"
              "module inner:\n"
              "    def peek() -> int32:\n"
              "        return super.hidden()\n"};
  const auto expect_one = [&](std::string_view body, std::string_view needle,
                              std::string_view what) -> void {
    const auto analyzed = analyze_sources(
        {lib, source_fixture{.path = "main.cn",
                             .text = std::format("module app\nuse lib\n"
                                                 "def main() -> int32:\n{}",
                                                 body)}});
    expect_diagnostic(analyzed, needle,
                      std::format("expected {} to be rejected", what));
    expect(analyzed.error_count == 1,
           std::format("expected {} to be reported once, got:\n{}", what,
                       analyzed.diagnostics));
  };
  expect_one("    return lib.hidden()\n", "`hidden` is private to module `lib`",
             "a call of a private function");
  expect_one("    let h = lib.holder { n: 2 }\n    return h.secret()\n",
             "`secret` is private to module `lib`",
             "a call of a private `extend` method");
  expect_one("    let p = std.intrinsics.rt_str_len_scalars(\"ab\")\n    return 0\n",
             "`rt_str_len_scalars` is private to module `std`",
             "a call of a standard-library intrinsic");
  expect_clean(
      analyze_sources(
          {lib, source_fixture{.path = "main.cn",
                               .text = "module app\nuse lib\n"
                                       "def main() -> int32:\n"
                                       "    let h = lib.holder { n: 2 }\n"
                                       "    return lib.shown() + h.open()\n"}}),
      "expected `pub` functions and methods, and private ones called by "
      "their own module and its submodule, to be accepted");
}

auto main() -> int {
  try {
    // New cases must be added to this list; a case that is only defined
    // above is never run.
    const std::vector<test_case> cases = {
        {"test_accepts_typed_core_program", test_accepts_typed_core_program},
        {"test_accepts_types_that_name_themselves",
         test_accepts_types_that_name_themselves},
        {"test_reports_types_without_end", test_reports_types_without_end},
        {"test_reports_function_without_end",
         test_reports_function_without_end},
        {"test_reports_structural_equality_refusals",
         test_reports_structural_equality_refusals},
        {"test_accepts_async_task_types", test_accepts_async_task_types},
        {"test_reports_async_call_used_as_value",
         test_reports_async_call_used_as_value},
        {"test_reports_await_outside_async", test_reports_await_outside_async},
        {"test_reports_crew_errors_without_collect",
         test_reports_crew_errors_without_collect},
        {"test_reports_crew_collect_mixed_tasks",
         test_reports_crew_collect_mixed_tasks},
        {"test_reports_spawn_raw_pointer", test_reports_spawn_raw_pointer},
        {"test_reports_task_captures_raw_pointer",
         test_reports_task_captures_raw_pointer},
        {"test_accepts_spawn_vouched_pointer",
         test_accepts_spawn_vouched_pointer},
        {"test_reports_await_wrong_context", test_reports_await_wrong_context},
        {"test_reports_arithmetic_on_task", test_reports_arithmetic_on_task},
        {"test_types_on_block_as_task", test_types_on_block_as_task},
        {"test_reports_write_through_deref", test_reports_write_through_deref},
        {"test_reports_write_through_shared",
         test_reports_write_through_shared},
        {"test_reports_deref_operator_misuse",
         test_reports_deref_operator_misuse},
        {"test_reports_member_missing_through_deref",
         test_reports_member_missing_through_deref},
        {"test_rejects_task_block_exits", test_rejects_task_block_exits},
        {"test_rejects_non_task_spawned", test_rejects_non_task_spawned},
        {"test_rejects_on_sender_that_is_not_a_task",
         test_rejects_on_sender_that_is_not_a_task},
        {"test_rejects_task_function_values",
         test_rejects_task_function_values},
        {"test_accepts_task_function_values",
         test_accepts_task_function_values},
        {"test_accepts_sync_values_that_are_only_send",
         test_accepts_sync_values_that_are_only_send},
        {"test_rejects_sync_values_that_need_share",
         test_rejects_sync_values_that_need_share},
        {"test_rejects_on_io_non_sendable", test_rejects_on_io_non_sendable},
        {"test_accepts_on_io_sendable", test_accepts_on_io_sendable},
        {"test_reports_copy_bound_unsatisfied",
         test_reports_copy_bound_unsatisfied},
        {"test_reports_trait_requires_copy",
         test_reports_trait_requires_copy},
        {"test_reports_copy_bound_never_met",
         test_reports_copy_bound_never_met},
        {"test_reports_bounds_kept_to_their_method",
         test_reports_bounds_kept_to_their_method},
        {"test_reports_reference_to_category_bound",
         test_reports_reference_to_category_bound},
        {"test_reports_fn_value_reference_mismatch",
         test_reports_fn_value_reference_mismatch},
        {"test_accepts_try_from_conversion", test_accepts_try_from_conversion},
        {"test_accepts_structs_and_methods", test_accepts_structs_and_methods},
        {"test_accepts_packed_struct", test_accepts_packed_struct},
        {"test_accepts_collections_and_lambdas",
         test_accepts_collections_and_lambdas},
        {"test_accepts_capture_lists", test_accepts_capture_lists},
        {"test_reports_capture_list_omits_name",
         test_reports_capture_list_omits_name},
        {"test_reports_empty_capture_list_blocks_everything",
         test_reports_empty_capture_list_blocks_everything},
        {"test_reports_capture_list_unknown_name",
         test_reports_capture_list_unknown_name},
        {"test_reports_capture_list_module_level_name",
         test_reports_capture_list_module_level_name},
        {"test_reports_duplicate_capture", test_reports_duplicate_capture},
        {"test_reports_mut_ref_capture_of_immutable",
         test_reports_mut_ref_capture_of_immutable},
        {"test_reports_ref_capture_through_by_value_capture",
         test_reports_ref_capture_through_by_value_capture},
        {"test_accepts_option_result_flow", test_accepts_option_result_flow},
        {"test_accepts_cross_module_qualified_types",
         test_accepts_cross_module_qualified_types},
        {"test_accepts_module_qualified_call",
         test_accepts_module_qualified_call},
        {"test_accepts_member_import_call", test_accepts_member_import_call},
        {"test_accepts_wildcard_import", test_accepts_wildcard_import},
        {"test_accepts_fully_qualified_call",
         test_accepts_fully_qualified_call},
        {"test_rejects_unimported_root_module_path",
         test_rejects_unimported_root_module_path},
        {"test_value_module_name_conflicts", test_value_module_name_conflicts},
        {"test_module_name_conflicts_are_general",
         test_module_name_conflicts_are_general},
        {"test_root_module_alias", test_root_module_alias},
        {"test_dotted_name_rooted_at_module_value",
         test_dotted_name_rooted_at_module_value},
        {"test_accepts_aliased_module_without_parent",
         test_accepts_aliased_module_without_parent},
        {"test_accepts_local_shadowing_visible_module",
         test_accepts_local_shadowing_visible_module},
        {"test_accepts_type_qualified_associated_call",
         test_accepts_type_qualified_associated_call},
        {"test_accepts_indexing_local_bindings",
         test_accepts_indexing_local_bindings},
        {"test_accepts_str_byte_index", test_accepts_str_byte_index},
        {"test_accepts_for_over_user_iterator",
         test_accepts_for_over_user_iterator},
        {"test_accepts_type_generic_free_function",
         test_accepts_type_generic_free_function},
        {"test_reports_type_generic_unsolved",
         test_reports_type_generic_unsolved},
        {"test_accepts_implicit_generic_bounds",
         test_accepts_implicit_generic_bounds},
        {"test_accepts_implicit_generic_bool_conversion",
         test_accepts_implicit_generic_bool_conversion},
        {"test_accepts_implicit_generic_inherent_method",
         test_accepts_implicit_generic_inherent_method},
        {"test_reports_implicit_generic_bound_at_call",
         test_reports_implicit_generic_bound_at_call},
        {"test_accepts_implicit_generic_standard_traits",
         test_accepts_implicit_generic_standard_traits},
        {"test_reports_implicit_generic_module_show_at_call",
         test_reports_implicit_generic_module_show_at_call},
        {"test_reports_interpolation_with_module_show",
         test_reports_interpolation_with_module_show},
        {"test_reports_operator_with_module_trait",
         test_reports_operator_with_module_trait},
        {"test_accepts_impl_of_imported_trait_named_like_standard",
         test_accepts_impl_of_imported_trait_named_like_standard},
        {"test_reports_implicit_generic_bound_through_call",
         test_reports_implicit_generic_bound_through_call},
        {"test_reports_implicit_generic_uncalled_body",
         test_reports_implicit_generic_uncalled_body},
        {"test_accepts_implicit_generic_per_instance",
         test_accepts_implicit_generic_per_instance},
        {"test_accepts_implicit_generic_unary",
         test_accepts_implicit_generic_unary},
        {"test_reports_implicit_generic_unary_at_call",
         test_reports_implicit_generic_unary_at_call},
        {"test_reports_implicit_bound_of_trait_default",
         test_reports_implicit_bound_of_trait_default},
        {"test_reports_bound_assoc_output_override",
         test_reports_bound_assoc_output_override},
        {"test_accepts_bound_assoc_output_self",
         test_accepts_bound_assoc_output_self},
        {"test_reports_bound_loop_element_mismatch",
         test_reports_bound_loop_element_mismatch},
        {"test_reports_generic_lambda_as_value",
         test_reports_generic_lambda_as_value},
        {"test_reports_mutable_generic_lambda",
         test_reports_mutable_generic_lambda},
        {"test_reports_generic_lambda_member",
         test_reports_generic_lambda_member},
        {"test_reports_generic_lambda_shorthand",
         test_reports_generic_lambda_shorthand},
        {"test_generic_lambda_copy_error_names_use",
         test_generic_lambda_copy_error_names_use},
        {"test_reports_str_index_non_integer",
         test_reports_str_index_non_integer},
        {"test_accepts_associated_type_self_output",
         test_accepts_associated_type_self_output},
        {"test_accepts_extend_on_builtin_type",
         test_accepts_extend_on_builtin_type},
        {"test_accepts_extend_on_user_type", test_accepts_extend_on_user_type},
        {"test_accepts_parameterized_extend",
         test_accepts_parameterized_extend},
        {"test_generic_method_body_sees_its_own_imports",
         test_generic_method_body_sees_its_own_imports},
        {"test_qualified_type_path_through_import",
         test_qualified_type_path_through_import},
        {"test_finds_static_on_primitive_through_impl",
         test_finds_static_on_primitive_through_impl},
        {"test_finds_static_on_primitive_through_extend",
         test_finds_static_on_primitive_through_extend},
        {"test_derived_cmp_returns_the_ordering_sum_type",
         test_derived_cmp_returns_the_ordering_sum_type},
        {"test_ordering_variants_are_prelude_reachable",
         test_ordering_variants_are_prelude_reachable},
        {"test_reports_extend_on_unapplied_generic",
         test_reports_extend_on_unapplied_generic},
        {"test_reports_impl_method_stricter_than_its_trait",
         test_reports_impl_method_stricter_than_its_trait},
        {"test_reports_private_types_and_traits_from_outside",
         test_reports_private_types_and_traits_from_outside},
        {"test_impl_method_takes_priority_over_extend",
         test_impl_method_takes_priority_over_extend},
        {"test_reports_raw_pointer_outside_machine",
         test_reports_raw_pointer_outside_machine},
        {"test_accepts_machine_pointer_ops", test_accepts_machine_pointer_ops},
        {"test_reports_field_of_raw_pointer",
         test_reports_field_of_raw_pointer},
        {"test_reports_index_without_impl", test_reports_index_without_impl},
        {"test_reports_index_wrong_key_type",
         test_reports_index_wrong_key_type},
        {"test_dispatches_index_by_key_type",
         test_dispatches_index_by_key_type},
        {"test_scope_and_where_bindings_end_with_their_scope",
         test_scope_and_where_bindings_end_with_their_scope},
        {"test_reports_direct_drop_call", test_reports_direct_drop_call},
        {"test_reports_every_drop_call", test_reports_every_drop_call},
        {"test_accepts_bare_drop_call", test_accepts_bare_drop_call},
        {"test_accepts_needs_drop_query", test_accepts_needs_drop_query},
        {"test_user_needs_drop_shadows_the_query",
         test_user_needs_drop_shadows_the_query},
        {"test_reports_needs_drop_arguments",
         test_reports_needs_drop_arguments},
        {"test_reports_needs_drop_without_type",
         test_reports_needs_drop_without_type},
        {"test_reports_interpolated_reference",
         test_reports_interpolated_reference},
        {"test_reports_generic_call_conflicting_args",
         test_reports_generic_call_conflicting_args},
        {"test_reports_bare_generic_static_call_unsolved",
         test_reports_bare_generic_static_call_unsolved},
        {"test_reports_borrowed_number_used_as_a_number",
         test_reports_borrowed_number_used_as_a_number},
        {"test_reports_reference_key_for_ord_bound",
         test_reports_reference_key_for_ord_bound},
        {"test_reports_method_where_bound_at_call",
         test_reports_method_where_bound_at_call},
        {"test_reports_index_write_without_index_set",
         test_reports_index_write_without_index_set},
        {"test_rejects_index_mut_output_an_impl_chooses",
         test_rejects_index_mut_output_an_impl_chooses},
        {"test_reports_index_mut_borrow_without_impl",
         test_reports_index_mut_borrow_without_impl},
        {"test_rejects_write_to_binding_through_shared_ref",
         test_rejects_write_to_binding_through_shared_ref},
        {"test_rejects_weakened_type_argument",
         test_rejects_weakened_type_argument},
        {"test_compound_assign_needs_operator_impl",
         test_compound_assign_needs_operator_impl},
        {"test_compound_assign_checks_result_and_bounds",
         test_compound_assign_checks_result_and_bounds},
        {"test_rejects_writes_through_deref_handles",
         test_rejects_writes_through_deref_handles},
        {"test_rejects_mut_methods_through_deref_handles",
         test_rejects_mut_methods_through_deref_handles},
        {"test_call_forms_share_checks", test_call_forms_share_checks},
        {"test_call_forms_too_few_arguments",
         test_call_forms_too_few_arguments},
        {"test_call_forms_too_many_arguments",
         test_call_forms_too_many_arguments},
        {"test_call_forms_wrong_argument_type",
         test_call_forms_wrong_argument_type},
        {"test_call_forms_unmet_where_bound",
         test_call_forms_unmet_where_bound},
        {"test_call_forms_explicit_type_argument_binding",
         test_call_forms_explicit_type_argument_binding},
        {"test_call_forms_through_a_bound", test_call_forms_through_a_bound},
        {"test_call_forms_missing_callee", test_call_forms_missing_callee},
        {"test_applied_static_checks_block_parameter",
         test_applied_static_checks_block_parameter},
        {"test_applied_type_value_call_is_reported",
         test_applied_type_value_call_is_reported},
        {"test_unresolved_bracket_type_reported_once",
         test_unresolved_bracket_type_reported_once},
        {"test_binds_ufcs_explicit_type_argument",
         test_binds_ufcs_explicit_type_argument},
        {"test_rejects_ufcs_brackets_on_non_generic_function",
         test_rejects_ufcs_brackets_on_non_generic_function},
        {"test_missing_argument_note_points_into_callee_file",
         test_missing_argument_note_points_into_callee_file},
        {"test_receiver_style_method_checks",
         test_receiver_style_method_checks},
        {"test_function_value_call_messages",
         test_function_value_call_messages},
        {"test_borrowed_number_argument_hint_every_call_form",
         test_borrowed_number_argument_hint_every_call_form},
        {"test_ufcs_async_call_carries_its_arguments",
         test_ufcs_async_call_carries_its_arguments},
        {"test_trait_method_signatures", test_trait_method_signatures},
        {"test_template_callee_arguments", test_template_callee_arguments},
        {"test_async_receiver_carried_by_how_it_is_passed",
         test_async_receiver_carried_by_how_it_is_passed},
        {"test_dispatch_and_bound_template_arguments",
         test_dispatch_and_bound_template_arguments},
        {"test_place_records_reach_through_references",
         test_place_records_reach_through_references},
        {"test_async_bound_receiver_carried_by_trait_mode",
         test_async_bound_receiver_carried_by_trait_mode},
        {"test_rejects_static_def_call_with_run_time_argument",
         test_rejects_static_def_call_with_run_time_argument},
        {"test_dispatches_index_mut_borrow", test_dispatches_index_mut_borrow},
        {"test_accepts_intrinsic_decl", test_accepts_intrinsic_decl},
        {"test_accepts_string_interpolation",
         test_accepts_string_interpolation},
        {"test_accepts_static_let_evaluates",
         test_accepts_static_let_evaluates},
        {"test_accepts_static_if_selects_taken_branch",
         test_accepts_static_if_selects_taken_branch},
        {"test_accepts_static_if_selects_branch_by_sum_type_equality",
         test_accepts_static_if_selects_branch_by_sum_type_equality},
        {"test_accepts_static_if_variant_equality_selects_else_branch",
         test_accepts_static_if_variant_equality_selects_else_branch},
        {"test_accepts_static_if_statement_body_in_generic_static_def",
         test_accepts_static_if_statement_body_in_generic_static_def},
        {"test_accepts_static_if_narrows_in_bound_generic_instance",
         test_accepts_static_if_narrows_in_bound_generic_instance},
        {"test_accepts_static_if_narrows_through_let_bound_name",
         test_accepts_static_if_narrows_through_let_bound_name},
        {"test_accepts_static_if_chain_with_trailing_static_assert",
         test_accepts_static_if_chain_with_trailing_static_assert},
        {"test_accepts_static_assert_compares_variant_payloads",
         test_accepts_static_assert_compares_variant_payloads},
        {"test_accepts_quote_expr_typed_by_fragment_kind",
         test_accepts_quote_expr_typed_by_fragment_kind},
        {"test_accepts_static_def_call_evaluates",
         test_accepts_static_def_call_evaluates},
        {"test_accepts_static_generic_call_casts_to_bound_type_param",
         test_accepts_static_generic_call_casts_to_bound_type_param},
        {"test_accepts_static_struct_value_evaluates",
         test_accepts_static_struct_value_evaluates},
        {"test_accepts_static_let_forward_reference",
         test_accepts_static_let_forward_reference},
        {"test_accepts_splice_expr_reifies_quoted_value",
         test_accepts_splice_expr_reifies_quoted_value},
        {"test_accepts_splice_stmt_reifies_quoted_statement",
         test_accepts_splice_stmt_reifies_quoted_statement},
        {"test_accepts_splice_type_reifies_quoted_type",
         test_accepts_splice_type_reifies_quoted_type},
        {"test_accepts_expr_keyword_usable_as_identifier",
         test_accepts_expr_keyword_usable_as_identifier},
        {"test_accepts_expr_builder_constructs_fragment",
         test_accepts_expr_builder_constructs_fragment},
        {"test_accepts_item_splice_injects_impl",
         test_accepts_item_splice_injects_impl},
        {"test_accepts_type_reflection_primitives",
         test_accepts_type_reflection_primitives},
        {"test_accepts_module_reflection", test_accepts_module_reflection},
        {"test_accepts_generator_yields_typed_values",
         test_accepts_generator_yields_typed_values},
        {"test_accepts_for_loop_over_generator",
         test_accepts_for_loop_over_generator},
        {"test_reports_concept_after_some", test_reports_concept_after_some},
        {"test_accepts_existential_return_type",
         test_accepts_existential_return_type},
        {"test_accepts_existential_return_type_combined_bounds",
         test_accepts_existential_return_type_combined_bounds},

        {"test_reports_undefined_name_with_suggestion",
         test_reports_undefined_name_with_suggestion},
        {"test_reports_undefined_type", test_reports_undefined_type},
        {"test_undefined_explicit_type_argument_reported_once",
         test_undefined_explicit_type_argument_reported_once},
        {"test_static_def_bracket_rejects_non_type",
         test_static_def_bracket_rejects_non_type},
        {"test_reports_packed_on_sum_type", test_reports_packed_on_sum_type},
        {"test_reports_annotation_mismatch", test_reports_annotation_mismatch},
        {"test_reports_quote_type_annotation_mismatch",
         test_reports_quote_type_annotation_mismatch},
        {"test_reports_static_assert_evaluates_false",
         test_reports_static_assert_evaluates_false},
        {"test_reports_static_for_evaluates_each_iteration",
         test_reports_static_for_evaluates_each_iteration},
        {"test_accepts_static_for_inline_as_function_tail",
         test_accepts_static_for_inline_as_function_tail},
        {"test_reports_static_for_inline_unbuildable_value",
         test_reports_static_for_inline_unbuildable_value},
        {"test_accepts_static_for_inline_runtime_yield",
         test_accepts_static_for_inline_runtime_yield},
        {"test_reports_static_for_field_info_unknown_field",
         test_reports_static_for_field_info_unknown_field},
        {"test_reports_bool_value_index_mismatch",
         test_reports_bool_value_index_mismatch},
        {"test_reports_bool_value_index_wrong_kind",
         test_reports_bool_value_index_wrong_kind},
        {"test_reports_rigid_value_index_not_chosen",
         test_reports_rigid_value_index_not_chosen},
        {"test_rigid_value_renamed_apart_for_recursive_call",
         test_rigid_value_renamed_apart_for_recursive_call},
        {"test_reports_implements_unknown_name",
         test_reports_implements_unknown_name},
        {"test_reports_splice_expr_wrong_fragment_kind",
         test_reports_splice_expr_wrong_fragment_kind},
        {"test_reports_hygiene_prevents_spliced_binding_leak",
         test_reports_hygiene_prevents_spliced_binding_leak},
        {"test_reports_splice_requires_quote_value",
         test_reports_splice_requires_quote_value},
        {"test_reports_integer_literal_overflow",
         test_reports_integer_literal_overflow},
        {"test_reports_conversion_literal_overflow",
         test_reports_conversion_literal_overflow},
        {"test_accepts_negative_min_integer_literals",
         test_accepts_negative_min_integer_literals},
        {"test_reports_negated_integer_literal_still_too_large",
         test_reports_negated_integer_literal_still_too_large},
        {"test_reports_int64_positive_literal_still_too_large",
         test_reports_int64_positive_literal_still_too_large},
        {"test_reports_128_bit_literals_too_large",
         test_reports_128_bit_literals_too_large},
        {"test_accepts_negative_min_literal_through_cast",
         test_accepts_negative_min_literal_through_cast},
        {"test_accepts_wide_literal_in_generic_return",
         test_accepts_wide_literal_in_generic_return},
        {"test_reports_generic_return_literal_overflow",
         test_reports_generic_return_literal_overflow},
        {"test_reports_mixed_numeric_types", test_reports_mixed_numeric_types},
        {"test_reports_compound_assign_mixed_numeric_types",
         test_reports_compound_assign_mixed_numeric_types},
        {"test_reports_non_numeric_builtin_arithmetic",
         test_reports_non_numeric_builtin_arithmetic},
        {"test_reports_non_bool_condition", test_reports_non_bool_condition},
        {"test_reports_assignment_to_immutable",
         test_reports_assignment_to_immutable},
        {"test_reports_let_element_write", test_reports_let_element_write},
        {"test_accepts_let_mut_reassignment",
         test_accepts_let_mut_reassignment},
        {"test_reports_return_type_mismatch",
         test_reports_return_type_mismatch},
        {"test_reports_call_argument_problems",
         test_reports_call_argument_problems},
        {"test_reports_struct_literal_problems",
         test_reports_struct_literal_problems},
        {"test_reports_unknown_field_and_method",
         test_reports_unknown_field_and_method},
        {"test_reports_unknown_field_on_builtin_generic",
         test_reports_unknown_field_on_builtin_generic},
        {"test_reports_non_exhaustive_match",
         test_reports_non_exhaustive_match},
        {"test_reports_nested_match_not_covered",
         test_reports_nested_match_not_covered},
        {"test_reports_reference_pattern_problems",
         test_reports_reference_pattern_problems},
        {"test_reports_refutable_patterns", test_reports_refutable_patterns},
        {"test_reports_wrong_pattern_shapes",
         test_reports_wrong_pattern_shapes},
        {"test_reports_open_type_mistakes", test_reports_open_type_mistakes},
        {"test_reports_illegal_programs", test_reports_illegal_programs},
        {"test_reports_calls_of_stored_values",
         test_reports_calls_of_stored_values},
        {"test_accepts_irrefutable_patterns",
         test_accepts_irrefutable_patterns},
        {"test_accepts_alternatives_outside_match",
         test_accepts_alternatives_outside_match},
        {"test_reports_untyped_pattern_parameters",
         test_reports_untyped_pattern_parameters},
        {"test_reports_untyped_lambda_parameters",
         test_reports_untyped_lambda_parameters},
        {"test_accepts_nested_match_covered",
         test_accepts_nested_match_covered},
        {"test_reports_block_bound_at_call", test_reports_block_bound_at_call},
        {"test_accepts_block_bound_at_call", test_accepts_block_bound_at_call},
        {"test_reports_unknown_variant_in_pattern",
         test_reports_unknown_variant_in_pattern},
        {"test_reports_bare_variant_spelling",
         test_reports_bare_variant_spelling},
        {"test_reports_try_in_plain_function",
         test_reports_try_in_plain_function},
        {"test_reports_try_with_no_from_conversion",
         test_reports_try_with_no_from_conversion},
        {"test_reports_unknown_intrinsic", test_reports_unknown_intrinsic},
        {"test_reports_unannotated_intrinsic",
         test_reports_unannotated_intrinsic},
        {"test_reports_yield_outside_generator",
         test_reports_yield_outside_generator},
        {"test_reports_generator_missing_return_type",
         test_reports_generator_missing_return_type},
        {"test_reports_generator_yield_type_mismatch",
         test_reports_generator_yield_type_mismatch},
        {"test_reports_generator_return_with_value",
         test_reports_generator_return_with_value},
        {"test_reports_generator_postcondition",
         test_reports_generator_postcondition},
        {"test_reports_existential_type_outside_generator",
         test_reports_existential_type_outside_generator},
        {"test_reports_existential_return_type_in_parameter",
         test_reports_existential_return_type_in_parameter},
        {"test_reports_borrow_where_ownership_is_taken",
         test_reports_borrow_where_ownership_is_taken},
        {"test_reports_block_for_reference", test_reports_block_for_reference},
        {"test_reports_into_iter_of_a_borrow",
         test_reports_into_iter_of_a_borrow},
        {"test_reports_result_of_function_checked_per_instance",
         test_reports_result_of_function_checked_per_instance},
        {"test_accepts_function_that_fails_for_type_parameter",
         test_accepts_function_that_fails_for_type_parameter},
        {"test_reports_existential_bound_not_satisfied",
         test_reports_existential_bound_not_satisfied},
        {"test_reports_existential_return_type_mismatch",
         test_reports_existential_return_type_mismatch},
        {"test_reports_existential_method_not_in_bound",
         test_reports_existential_method_not_in_bound},
        {"test_accepts_higher_kinded_functor_monad",
         test_accepts_higher_kinded_functor_monad},
        {"test_reports_hk_impl_target_wrong_kind",
         test_reports_hk_impl_target_wrong_kind},
        {"test_reports_hk_ctor_arity_mismatch",
         test_reports_hk_ctor_arity_mismatch},
        {"test_reports_hk_param_wrong_arity",
         test_reports_hk_param_wrong_arity},
        {"test_reports_hk_plain_param_applied",
         test_reports_hk_plain_param_applied},
        {"test_reports_hk_param_used_as_type",
         test_reports_hk_param_used_as_type},
        {"test_reports_unannotated_pub_function",
         test_reports_unannotated_pub_function},
        {"test_reports_duplicate_trait_impl",
         test_reports_duplicate_trait_impl},
        {"test_reports_incomplete_trait_impl",
         test_reports_incomplete_trait_impl},
        {"test_reports_impl_signature_mismatch",
         test_reports_impl_signature_mismatch},
        {"test_accepts_impl_signature_match",
         test_accepts_impl_signature_match},
        {"test_accepts_drop_impl", test_accepts_drop_impl},
        {"test_reports_duplicate_drop_impl", test_reports_duplicate_drop_impl},
        {"test_reports_incomplete_drop_impl",
         test_reports_incomplete_drop_impl},
        {"test_reports_unsatisfied_trait_requirement",
         test_reports_unsatisfied_trait_requirement},
        {"test_reports_unknown_deriving", test_reports_unknown_deriving},
        {"test_reports_impure_contract_call",
         test_reports_impure_contract_call},
        {"test_reports_string_interpolation_unsupported_style",
         test_reports_string_interpolation_unsupported_style},
        {"test_reports_string_interpolation_precision_on_integer_style",
         test_reports_string_interpolation_precision_on_integer_style},
        {"test_reports_string_interpolation_bad_dynamic_width",
         test_reports_string_interpolation_bad_dynamic_width},
        {"test_reports_associated_type_output_mismatch",
         test_reports_associated_type_output_mismatch},
        {"test_reports_extend_method_arity_mismatch",
         test_reports_extend_method_arity_mismatch},
        {"test_reports_missing_return_value",
         test_reports_missing_return_value},
        {"test_reports_missing_return_on_if_without_else",
         test_reports_missing_return_on_if_without_else},
        {"test_accepts_all_paths_returning", test_accepts_all_paths_returning},
        {"test_reports_const_generic_value_mismatch",
         test_reports_const_generic_value_mismatch},
        {"test_accepts_const_generic_value_match",
         test_accepts_const_generic_value_match},
        {"test_accepts_const_generic_try_from",
         test_accepts_const_generic_try_from},
        {"test_reports_unsolved_const_generic_value_param",
         test_reports_unsolved_const_generic_value_param},
        {"test_reports_underdetermined_value_params",
         test_reports_underdetermined_value_params},
        {"test_reports_unsolved_impl_const_generic_value_param",
         test_reports_unsolved_impl_const_generic_value_param},
        {"test_reports_deref_impl_param_off_the_handle",
         test_reports_deref_impl_param_off_the_handle},
        {"test_accepts_explicit_generic_args",
         test_accepts_explicit_generic_args},
        {"test_accepts_generic_methods", test_accepts_generic_methods},
        {"test_reports_bad_explicit_generic_args",
         test_reports_bad_explicit_generic_args},
        {"test_accepts_return_position_inference",
         test_accepts_return_position_inference},
        {"test_reports_unsolved_return_position_type_param",
         test_reports_unsolved_return_position_type_param},
        {"test_accepts_method_explicit_generic_args",
         test_accepts_method_explicit_generic_args},
        {"test_reports_bad_method_explicit_generic_args",
         test_reports_bad_method_explicit_generic_args},
        {"test_accepts_qualified_generic_call",
         test_accepts_qualified_generic_call},
        {"test_accepts_type_param_static_dispatch",
         test_accepts_type_param_static_dispatch},
        {"test_reports_type_param_static_not_found",
         test_reports_type_param_static_not_found},
        {"test_reports_refinement_predicate_not_bool",
         test_reports_refinement_predicate_not_bool},
        {"test_accepts_refinement_predicate",
         test_accepts_refinement_predicate},
        {"test_accepts_concept_bound", test_accepts_concept_bound},
        {"test_reports_state_machine_mismatch",
         test_reports_state_machine_mismatch},
        {"test_accepts_state_machine_match", test_accepts_state_machine_match},

        {"test_accepts_dependent_length_arithmetic",
         test_accepts_dependent_length_arithmetic},
        {"test_reports_dependent_length_refuted",
         test_reports_dependent_length_refuted},
        {"test_accepts_proved_refinements", test_accepts_proved_refinements},
        {"test_reports_unproven_refinement", test_reports_unproven_refinement},
        {"test_reports_refuted_refinement", test_reports_refuted_refinement},
        {"test_accepts_flow_narrowed_refinement",
         test_accepts_flow_narrowed_refinement},
        {"test_reports_refinement_outside_narrowed_path",
         test_reports_refinement_outside_narrowed_path},
        {"test_reports_refinement_after_dotted_path_write",
         test_reports_refinement_after_dotted_path_write},
        {"test_accepts_proved_contracts", test_accepts_proved_contracts},
        {"test_reports_return_outside_a_postcondition",
         test_reports_return_outside_a_postcondition},
        {"test_reports_refuted_precondition",
         test_reports_refuted_precondition},

        {"test_reports_unbuilt_feature_at_the_construct",
         test_reports_unbuilt_feature_at_the_construct},
        {"test_check_program_persists_expression_types",
         test_check_program_persists_expression_types},

        {"test_bare_literal_never_forces_a_concrete_param_type",
         test_bare_literal_never_forces_a_concrete_param_type},
        {"test_infers_param_type_from_annotated_sibling",
         test_infers_param_type_from_annotated_sibling},
        {"test_infers_param_type_from_call_to_annotated_function",
         test_infers_param_type_from_call_to_annotated_function},
        {"test_infers_param_type_from_struct_field_type",
         test_infers_param_type_from_struct_field_type},
        {"test_infers_param_type_from_struct_field_shorthand",
         test_infers_param_type_from_struct_field_shorthand},
        {"test_infers_param_type_from_annotated_let_binding",
         test_infers_param_type_from_annotated_let_binding},
        {"test_infers_param_type_from_annotated_var_binding",
         test_infers_param_type_from_annotated_var_binding},
        {"test_infers_param_type_from_declared_return_type",
         test_infers_param_type_from_declared_return_type},
        {"test_infers_param_type_from_declared_return_type_on_expr_body",
         test_infers_param_type_from_declared_return_type_on_expr_body},
        {"test_method_call_receiver_subexpr_still_inferred",
         test_method_call_receiver_subexpr_still_inferred},
        {"test_pinned_param_rejects_wrong_argument",
         test_pinned_param_rejects_wrong_argument},
        {"test_inferred_return_type_is_held_against_the_caller",
         test_inferred_return_type_is_held_against_the_caller},
        {"test_pass_through_param_stays_unannotated",
         test_pass_through_param_stays_unannotated},
        {"test_recursive_function_param_inference_terminates",
         test_recursive_function_param_inference_terminates},

        {"test_accepts_wellformed_signature_and_functor",
         test_accepts_wellformed_signature_and_functor},
        {"test_reports_module_missing_signature_member",
         test_reports_module_missing_signature_member},
        {"test_reports_signature_member_not_pub",
         test_reports_signature_member_not_pub},
        {"test_reports_signature_member_type_mismatch",
         test_reports_signature_member_type_mismatch},
        {"test_reports_signature_return_type_mismatch",
         test_reports_signature_return_type_mismatch},
        {"test_reports_unknown_functor_instantiation",
         test_reports_unknown_functor_instantiation},
        {"test_materializes_functor_and_resolves_alias",
         test_materializes_functor_and_resolves_alias},
        {"test_functor_type_projection_resolves_concretely",
         test_functor_type_projection_resolves_concretely},
        {"test_functor_body_type_and_static_members_check",
         test_functor_body_type_and_static_members_check},
        {"test_functor_body_impl_and_extend_members_check",
         test_functor_body_impl_and_extend_members_check},
        {"test_functor_body_impl_coherence_across_instantiations",
         test_functor_body_impl_coherence_across_instantiations},
        {"test_functor_instantiation_arity_mismatch",
         test_functor_instantiation_arity_mismatch},
        {"test_bare_for_names_bind_tuple_components",
         test_bare_for_names_bind_tuple_components},
        {"test_for_head_arity_must_match_element",
         test_for_head_arity_must_match_element},
        {"test_for_head_cannot_split_a_non_tuple",
         test_for_head_cannot_split_a_non_tuple},
        {"test_free_function_callable_as_method",
         test_free_function_callable_as_method},
        {"test_method_wins_over_ufcs", test_method_wins_over_ufcs},
        {"test_ufcs_ambiguity_is_an_error", test_ufcs_ambiguity_is_an_error},
        {"test_self_of_the_wrong_type_is_an_error",
         test_self_of_the_wrong_type_is_an_error},
        {"test_self_mode_differs_from_trait_is_an_error",
         test_self_mode_differs_from_trait_is_an_error},
        {"test_ufcs_mut_receiver_must_be_mutable",
         test_ufcs_mut_receiver_must_be_mutable},
        {"test_unknown_method_on_builtin_receiver_is_reported",
         test_unknown_method_on_builtin_receiver_is_reported},
        {"test_builtin_method_suggestion_includes_extend_methods",
         test_builtin_method_suggestion_includes_extend_methods},
        {"test_unknown_method_on_generic_receiver_reports_once",
         test_unknown_method_on_generic_receiver_reports_once},
        {"test_method_on_type_param_needs_its_bound",
         test_method_on_type_param_needs_its_bound},
        {"test_bound_includes_required_traits",
         test_bound_includes_required_traits},
        {"test_string_and_str_branches_do_not_join",
         test_string_and_str_branches_do_not_join},
        {"test_string_branches_join_against_expected_str",
         test_string_branches_join_against_expected_str},
        {"test_string_does_not_lend_inside_a_type",
         test_string_does_not_lend_inside_a_type},
        {"test_method_ambiguous_between_bounds",
         test_method_ambiguous_between_bounds},
        {"test_operator_on_type_param_needs_a_bound",
         test_operator_on_type_param_needs_a_bound},
        {"test_literal_as_type_param_follows_its_domain",
         test_literal_as_type_param_follows_its_domain},
        {"test_cast_with_type_param_needs_numeric",
         test_cast_with_type_param_needs_numeric},
        {"test_bounds_are_checked_at_the_call",
         test_bounds_are_checked_at_the_call},
        {"test_type_param_is_rigid_in_its_body",
         test_type_param_is_rigid_in_its_body},
        {"test_ufcs_reports_receiver_mismatch",
         test_ufcs_reports_receiver_mismatch},
        {"test_ufcs_literal_receiver_takes_param_type",
         test_ufcs_literal_receiver_takes_param_type},
        {"test_ufcs_skips_private_functions_in_other_modules",
         test_ufcs_skips_private_functions_in_other_modules},
        {"test_rejects_private_field_from_another_module",
         test_rejects_private_field_from_another_module},
        {"test_rejects_private_function_from_another_module",
         test_rejects_private_function_from_another_module},
        {"test_type_parameter_crosses_a_task_only_when_send",
         test_type_parameter_crosses_a_task_only_when_send},
        {"test_reports_declaration_inside_a_function",
         test_reports_declaration_inside_a_function},
        {"test_reports_bad_use_inside_a_function",
         test_reports_bad_use_inside_a_function},
        {"test_accepts_use_inside_a_function",
         test_accepts_use_inside_a_function},
        {"test_import_stays_in_its_submodule",
         test_import_stays_in_its_submodule},
        {"test_reports_import_beside_a_declaration",
         test_reports_import_beside_a_declaration},
        {"test_reports_two_imports_of_one_name",
         test_reports_two_imports_of_one_name},
        {"test_reports_import_conflicts_of_parameterized_modules",
         test_reports_import_conflicts_of_parameterized_modules},
        {"test_file_functions_of_one_name", test_file_functions_of_one_name},
        {"test_reports_method_of_two_traits",
         test_reports_method_of_two_traits},
        {"test_reports_wrong_trait_prefix", test_reports_wrong_trait_prefix},
        {"test_reports_ambiguous_required_method",
         test_reports_ambiguous_required_method},
        {"test_reports_overlapping_impls", test_reports_overlapping_impls},
        {"test_reports_impl_headers_without_effect",
         test_reports_impl_headers_without_effect},
        {"test_extensions_are_visible_where_imported",
         test_extensions_are_visible_where_imported},
        {"test_reports_range_and_yield_mistakes",
         test_reports_range_and_yield_mistakes},
        {"test_reports_wrong_operands_of_in_and_or",
         test_reports_wrong_operands_of_in_and_or},
        {"test_reports_a_program_override_in_the_library",
         test_reports_a_program_override_in_the_library},
        {"test_reports_orphan_impls", test_reports_orphan_impls},
        {"test_reports_blanket_impl_mistakes",
         test_reports_blanket_impl_mistakes},
        {"test_reports_trait_prefix_with_two_meanings",
         test_reports_trait_prefix_with_two_meanings},
        {"test_reports_mut_on_a_shared_receiver",
         test_reports_mut_on_a_shared_receiver},
        {"test_reports_repeated_names", test_reports_repeated_names},
        {"test_reports_use_of_nothing", test_reports_use_of_nothing},
        {"test_reports_impl_of_a_function", test_reports_impl_of_a_function},
        {"test_import_beside_own_submodule", test_import_beside_own_submodule},
        {"test_reports_repeated_function_name",
         test_reports_repeated_function_name},
        {"test_reports_module_parameter_that_is_not_a_module",
         test_reports_module_parameter_that_is_not_a_module},
        {"test_reports_negated_unsigned", test_reports_negated_unsigned},
        {"test_reports_operator_on_raw_pointers",
         test_reports_operator_on_raw_pointers},
        {"test_reports_bad_negative_pattern",
         test_reports_bad_negative_pattern},
        {"test_generic_struct_literal_explicit_type_args_drive_field_types",
         test_generic_struct_literal_explicit_type_args_drive_field_types},
        {"test_generic_struct_literal_explicit_type_args_accepted",
         test_generic_struct_literal_explicit_type_args_accepted},
        {"test_generic_struct_literal_wrong_type_arg_count",
         test_generic_struct_literal_wrong_type_arg_count},
        {"test_impl_type_param_substituted_at_call_site",
         test_impl_type_param_substituted_at_call_site},
        {"test_inline_submodule_paths_resolve",
         test_inline_submodule_paths_resolve},
        {"test_import_conflicts_with_inline_submodule",
         test_import_conflicts_with_inline_submodule},
        {"test_impls_on_distinct_instantiations_are_coherent",
         test_impls_on_distinct_instantiations_are_coherent},
        {"test_overlapping_generic_impl_still_conflicts",
         test_overlapping_generic_impl_still_conflicts},
        {"test_struct_literal_settles_from_expected_type",
         test_struct_literal_settles_from_expected_type},
        {"test_none_argument_settles_from_solution",
         test_none_argument_settles_from_solution},
        {"test_work_of_other_functions_in_any_order",
         test_work_of_other_functions_in_any_order},
        {"test_call_results_in_any_order", test_call_results_in_any_order},
        {"test_hidden_types_in_any_order", test_hidden_types_in_any_order},
        {"test_compile_time_calls_in_any_order",
         test_compile_time_calls_in_any_order},
        {"test_written_and_unwritten_types_in_any_order",
         test_written_and_unwritten_types_in_any_order},
    };

    const auto shard = cinder::testing::current_shard();

    // `CHECK_TEST_ONLY=<name>` runs one case, for working on it.
    const char *only = std::getenv("CHECK_TEST_ONLY");
    std::size_t ran = 0;
    for (std::size_t n = 0; n < cases.size(); ++n) {
      if (only != nullptr && *only != '\0' && std::string_view(cases[n].name) != only) {
        continue;
      }
      if (shard.owns(n)) {
        cases[n].run();
        ++ran;
      }
    }
    std::cout << "check_test: shard " << shard.index << " of "
              << shard.total << " ran " << ran << " of " << cases.size() << " cases\n";
  } catch (const std::exception &ex) {
    std::cerr << "check_test failed: unhandled exception: " << ex.what()
              << '\n';
    std::exit(1);
  }
  return 0;
}
