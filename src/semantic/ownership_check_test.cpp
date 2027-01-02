#include <cstdlib>
#include <exception>
#include <format>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis.h"
#include "src/semantic/emit.h"
#include "src/core/ownership.h"
#include "src/comptime_vm/backend.h"
#include "src/parser/parser.h"
#include "src/testing/test_assert.h"
#include "src/testing/test_data.h"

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

auto expect_diagnostic(
    const analyzed_session &analyzed,
    std::string_view needle, // NOLINT(bugprone-easily-swappable-parameters)
    std::string_view message) -> void {
  if (analyzed.diagnostics.find(needle) == std::string::npos) {
    std::cerr << "ownership_check_test: missing diagnostic `" << needle << "`\n"
              << "rendered diagnostics were:\n"
              << analyzed.diagnostics << '\n';
    fail(message);
  }
}

/// Locates the real `src/std` package under whichever invocation shape the
/// test binary is running — mirrors `find_test_data_dir`.
auto find_std_dir() -> cinder::testing::fs::path {
  namespace fs = cinder::testing::fs;
  auto candidates = std::vector<fs::path>{};
  if (const auto *srcdir = std::getenv("TEST_SRCDIR"); srcdir != nullptr) {
    if (const auto *workspace = std::getenv("TEST_WORKSPACE");
        workspace != nullptr && *workspace != '\0') {
      candidates.emplace_back(fs::path(srcdir) / workspace / "src/std");
    }
    candidates.emplace_back(fs::path(srcdir) / "_main" / "src/std");
  }
  candidates.emplace_back("src/std");

  for (const auto &candidate : candidates) {
    auto ec = std::error_code{};
    if (fs::is_directory(candidate, ec)) {
      return candidate;
    }
  }

  fail("could not locate src/std directory");
  std::abort();
}

/// The real auto-injected prelude, in the order `inject_stdlib_prelude`
/// (`src/driver/driver.cpp`) lists them — the set the driver injects.
auto prelude_fixtures() -> std::vector<source_fixture> {
  const auto std_dir = find_std_dir();
  auto fixtures = std::vector<source_fixture>{};
  for (const auto *filename : {"intrinsics.cn",
                               "traits.cn",
                               "traits.ord.cn",
                               "traits.show.cn",
                               "traits.numeric.cn",
                               "traits.conversion.cn",
                               "traits.category.cn",
                               "traits.index.cn",
                               "traits.contains.cn",
                               "traits.sequence.cn",
                               "traits.hash.cn",
                               "traits.scalar.cn",
                               "membership.cn",
                               "limits.cn",
                               "iter.cn",
                               "prelude.cn",
                               "panic.cn",
                               "option.cn",
                               "result.cn",
                               "mem.cn",
                               "list.cn",
                               "shared.cn",
                               "sync.cn",
                               "io.cn",
                               "console.cn",
                               "algo.cn",
                               "fmt.cn",
                               "unicode_tables.cn",
                               "unicode.cn",
                               "string.cn",
                               "deriving.cn"}) {
    fixtures.push_back(source_fixture{
        .path = std::string("std/") + filename,
        .text =
            cinder::testing::load_test_data_file(std_dir.string(), filename),
    });
  }
  return fixtures;
}

auto analyze_sources(const std::vector<source_fixture> &extra_fixtures)
    -> analyzed_session {
  // The user's own fixtures must come *first* in file-id order: the checks
  // (mirroring the driver's `stdlib_start`/`skip_from_fileid` pairing) only
  // run over files whose id is below the boundary the driver builds from the
  // user sources before appending the injected prelude.
  const auto stdlib_boundary = extra_fixtures.size();
  auto fixtures = extra_fixtures;
  const auto prelude = prelude_fixtures();
  fixtures.insert(fixtures.end(), prelude.begin(), prelude.end());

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
    fail("expected ownership check test fixtures to parse");
  }

  auto comptime = cinder::comptime_vm::vm_backend{};

  auto checked = cinder::core::validate_program(
      parsed_modules, diag, file_has_errors,
      cinder::semantic::semantic_options{.comptime = &comptime});

  // Mirror the driver: one ownership pass runs over the core the checker
  // emitted, only over the user's own files (`stdlib_boundary` skips the
  // injected prelude).
  cinder::core::check_ownership(checked.core(), checked.facts(), diag,
                                file_has_errors,
                                static_cast<unsigned>(stdlib_boundary));

  return analyzed_session{
      .diagnostics =
          cinder::diagnostic_renderer(sources, false).render_all(diag),
      .error_count = diag.error_count(),
  };
}

auto analyze_test_data_file(std::string_view filename) -> analyzed_session {
  const auto test_data_dir =
      cinder::testing::find_test_data_dir("semantic_ownership_check_test");
  const auto text =
      cinder::testing::load_test_data_file(test_data_dir.string(), filename);
  return analyze_sources({{.path = std::string(filename), .text = text}});
}

/// A move error a program's method causes in the library is laid at the
/// program's impl (chapter 21).
auto test_program_override_moves_in_the_library() -> void {
  const auto analyzed = analyze_sources(
      {{.path = "probe.cn",
        .text = "module std.probe\n"
                "pub type bx = { v: list[int32] }\n"
                "def size(x: &bx) -> int32: 1\n"
                "pub def run() -> int32:\n"
                "    let b = bx { v: [1] }\n"
                "    let n = b.size()\n"
                "    n + b.size()\n"},
       {.path = "inside.cn",
        .text = "module inside\n"
                "trait greedy:\n    def size(self: self) -> int32\n"
                "impl greedy for std.probe.bx:\n"
                "    def size(self: self) -> int32: 5\n"}});
  expect(analyzed.error_count == 1,
         "expected one error:\n" + analyzed.diagnostics);
  expect_diagnostic(analyzed, "--> inside.cn:4:6",
                    "expected the error at the program's impl");
  expect_diagnostic(analyzed, "that leads to this error: use of moved value `b`",
                    "expected the library's error as a note");
}

// ==========================================================================
//  Stored borrows: a `&`/`&mut` may be bound, stored, and returned like a
//  view — tracked for as long as the value holding it lives, and never
//  allowed to outlive what it borrows.
// ==========================================================================

auto test_stored_borrow_is_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_store_borrow_in_let.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a bound borrow with no conflict to check "
                     "cleanly:\n") +
             analyzed.diagnostics);
}

auto test_borrow_stored_through_parameter() -> void {
  const auto rejected =
      analyze_test_data_file("reject_local_borrow_through_parameter.cn");
  expect_diagnostic(rejected, "cannot store a borrow of the local `n` through parameter `out`",
                    "expected the caller's slot to outlive the callee's local");
  const auto alias = analyze_test_data_file("reject_local_borrow_through_alias.cn");
  expect_diagnostic(alias, "cannot store a borrow of the local `n` through parameter `out`",
                    "expected a store through a local alias to reach the caller's slot");
  expect_diagnostic(alias, "cannot store a borrow of the local `inner` through parameter",
                    "expected a reborrow selected across branches to reach caller storage");
  const auto accepted = analyze_test_data_file("accept_borrow_through_parameter.cn");
  expect(accepted.error_count == 0,
         "expected caller data and stores through a rebound parameter to pass:\n" +
             accepted.diagnostics);
}

// Phase 8: function summaries, stores performed by callees, and escape.

auto test_callee_stores_are_checked() -> void {
  expect_diagnostic(
      analyze_test_data_file("reject_callee_stores_local_borrow.cn"),
      "cannot store a borrow of the local `n` through parameter `out`",
      "expected `out.push(&n)` of a callee local to be rejected");
  expect_diagnostic(
      analyze_test_data_file("reject_block_local_pushed_into_list.cn"),
      "`n` does not live long enough",
      "expected a block local pushed into an outer list to be rejected");
  expect_diagnostic(
      analyze_test_data_file("reject_caller_mutates_after_callee_store.cn"),
      "cannot borrow `src` while `r`, which borrows `src`, is still in use",
      "expected `register` to make `r` carry the view of `src`");
  expect_diagnostic(
      analyze_test_data_file(
          "reject_caller_mutates_after_store_on_success.cn"),
      "cannot borrow `src` while `r`, which borrows `src`, is still in use",
      "expected a store on one path of the callee to reach `r`");
  expect_diagnostic(
      analyze_test_data_file("reject_store_through_alias_in_block.cn"),
      "`n` does not live long enough",
      "expected a store through `&mut local` to reach `local`");
  expect_diagnostic(
      analyze_test_data_file("reject_store_through_by_value_holder.cn"),
      "cannot store a borrow of the local `n` through parameter `h`",
      "expected a store through a by-value holder's `&mut` field to reach "
      "the caller");
  expect_diagnostic(
      analyze_test_data_file("reject_closure_stores_local_into_capture.cn"),
      "cannot store a borrow of the local `n` through the captured `out`",
      "expected a closure's push of its own local into a capture to be "
      "rejected");
  expect_diagnostic(
      analyze_test_data_file("reject_closure_stores_argument_in_capture.cn"),
      "the closure stores a borrow from its parameter `r` in the captured "
      "`kept`",
      "expected a closure's push of its argument into a capture to be "
      "rejected");  expect_diagnostic(
      analyze_test_data_file("reject_machine_raw_write_stores_borrow.cn"),
      "cannot store a borrow of the local `n` through parameter `s`",
      "expected a raw-pointer write in `machine` code to store what it "
      "writes where the body can write");
}

/// A write whose invariant check cannot read the whole value says so, and
/// names the type with the invariant (chapter 34).
auto test_unchecked_invariant_is_named() -> void {
  const auto analyzed = analyze_sources(
      {{.path = "probe.cn",
        .text = "module main\n"
                "type part = { v: int32, tag: list[int32] }\n"
                "type outer = { a: part, n: int32 }\n"
                "    invariant self.a.v < 10\n"
                "def whole() -> outer:\n"
                "    outer { a: part { v: 1, tag: [1] }, n: 1 }\n"
                "def f() -> unit:\n"
                "    var o = whole()\n"
                "    let q = &mut o.n\n"
                "    o.a.v = 3\n"
                "    *q = 4\n"
                "def g() -> unit:\n"
                "    var o = whole()\n"
                "    let t = o.a.tag\n"
                "    o.a.v = 3\n"}});
  expect_diagnostic(analyzed,
                    "cannot check the invariant of `outer` after this write: "
                    "the reference `q` to `o` is still in use",
                    "expected a write beside a live `&mut` to name the "
                    "invariant it cannot check");
  expect_diagnostic(analyzed,
                    "cannot check the invariant of `outer` after this write: "
                    "`o.a.tag` was moved out",
                    "expected a write to a partly moved value to name the "
                    "invariant it cannot check");
}

auto test_call_results_follow_summaries() -> void {
  const auto accepted =
      analyze_test_data_file("accept_result_borrows_one_argument.cn");
  expect(accepted.error_count == 0,
         "expected `pick`'s result to borrow only `a`, so `b.push` is "
         "fine:\n" + accepted.diagnostics);
  expect_diagnostic(
      analyze_test_data_file("reject_result_borrows_summarized_argument.cn"),
      "cannot borrow `a` while the reference `r` to `a` is still in use",
      "expected `pick`'s result to keep `a` borrowed");
  expect_diagnostic(
      analyze_test_data_file("reject_bound_result_borrows_argument.cn"),
      "cannot borrow `xs` while the reference `a` to `xs` is still in use",
      "expected a result typed by a bound's parameter to borrow the "
      "iterator's source");
  expect_diagnostic(
      analyze_test_data_file("reject_impl_result_outside_trait_signature.cn"),
      "`get` returns a borrow of what `self` points at, but the signature in "
      "trait `getter` lets the result borrow only what `self` holds",
      "expected an impl method to stay within its trait's signature");
}

auto test_yields_and_spawns_are_checked() -> void {
  expect_diagnostic(analyze_test_data_file("reject_yield_borrow_of_local.cn"),
                    "cannot yield a borrow of the local `n`",
                    "expected yielding `&n` of a local to be rejected");
  expect_diagnostic(
      analyze_test_data_file("reject_spawned_task_borrows_argument.cn"),
      "a task started with `spawn()` borrows `xs`, which is dropped while "
      "the task may still run",
      "expected a callee's spawned task to keep the caller's `xs` borrowed");
  expect_diagnostic(
      analyze_test_data_file("reject_closure_spawns_borrow.cn"),
      "a task started with `spawn()` in a closure borrows `ys`",
      "expected a closure's spawned task borrowing its parameter to be "
      "rejected");
}

/// A mistake in an instance names the calls that asked for it, as an error in
/// its types does.
auto test_error_in_an_instance_names_its_calls() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_move_twice_in_instance.cn");
  for (const auto *needle :
       {"use of moved value `x`", "instantiated from here, as `inner` with `x: string`",
        "instantiated from here, as `outer` with `x: string`"}) {
    expect_diagnostic(analyzed, needle,
                      "expected the error in `inner` to name both calls");
  }
}

/// Compile-time code runs before the ownership check, which still says why a
/// lambda in it could not run.
auto test_moves_in_compile_time_lambdas_are_checked() -> void {
  const auto analyzed = analyze_test_data_file(
      "reject_use_after_move_in_compile_time_lambda.cn");
  for (const auto *needle :
       {"use of moved value `a`", "use of moved value `b`",
        "use of moved value `c`"}) {
    expect_diagnostic(analyzed, needle,
                      "expected the second use in the lambda to be reported");
  }
  expect(analyzed.diagnostics.find("internal compiler error") ==
             std::string::npos,
         "expected no internal compiler error:\n" + analyzed.diagnostics);
}

auto test_escaping_closure_moves_its_captures() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_use_after_escaping_closure.cn");
  expect_diagnostic(analyzed, "use of moved value `xs`",
                    "expected the returned closure to move `xs`");
  expect(analyzed.diagnostics.find("so it takes `xs` instead of borrowing "
                                   "it") != std::string::npos,
         "expected a note naming the escaping closure:\n" +
             analyzed.diagnostics);
}

auto test_names_of_borrowed_parts() -> void {
  expect_diagnostic(
      analyze_test_data_file("reject_write_under_pattern_name.cn"),
      "cannot assign to `r` while `xs`, a pattern's name for part of it, is "
      "still in use",
      "expected a part behind a reference to be borrowed by its name");
  expect_diagnostic(
      analyze_test_data_file("reject_change_in_guard.cn"),
      "cannot mutably borrow `r` inside a guard of a `match` on it",
      "expected a guard not to change the value being matched");
  expect_diagnostic(analyze_test_data_file("reject_assign_copied_part.cn"),
                    "cannot assign to `n` \xE2\x80\x94 it is a copy",
                    "expected a write to a copied part to be rejected");
  expect_diagnostic(
      analyze_test_data_file("reject_assign_copied_part_of_local.cn"),
      "cannot assign to `n` \xE2\x80\x94 it is a copy",
      "expected the same where the match borrows a local itself");
  const auto temporary =
      analyze_test_data_file("reject_pattern_name_of_temporary.cn");
  expect(temporary.error_count == 2,
         "expected only the borrows that leave the block to be rejected:\n" +
             temporary.diagnostics);
  expect_diagnostic(temporary, "cannot return a borrow of a temporary value",
                    "expected a name for part of a temporary to end with it");
  expect_diagnostic(
      temporary, "`keep` still borrows the temporary after the block ends",
      "expected a borrowed temporary to end with the block of its `let`");
  expect_diagnostic(
      analyze_test_data_file("reject_change_under_taken_reference.cn"),
      "cannot assign to `p` while it is borrowed",
      "expected a name behind a taken reference to keep its borrow");
  expect_diagnostic(
      analyze_test_data_file("reject_move_out_of_pattern_name.cn"),
      "a pattern gave the name `xs` to a value it reached through a reference",
      "expected an escaping closure not to move a borrowed part");
  const auto whole =
      analyze_test_data_file("reject_move_out_of_whole_pattern_name.cn");
  expect(whole.error_count == 2,
         "expected a call and a closure not to move a borrowed whole:\n" +
             whole.diagnostics);
  expect_diagnostic(
      whole,
      "a pattern gave the name `k` to a value it reached through a reference",
      "expected the message to say where the name came from");
}

auto test_at_does_not_copy_an_owned_element() -> void {
  const auto rejected =
      analyze_test_data_file("reject_at_of_owned_element.cn");
  expect(rejected.error_count == 2,
         "expected `index_at` on a list and through a bound to be rejected:\n" +
             rejected.diagnostics);
  expect_diagnostic(rejected,
                    "cannot take an element out of `xs` with `index_at`",
                    "expected the message to name the collection");
  expect_diagnostic(rejected, "borrow the element with `&xs[i]`",
                    "expected the help to suggest a borrow");
  const auto accepted =
      analyze_test_data_file("accept_at_that_makes_its_value.cn");
  expect(accepted.error_count == 0, "expected an `index_at` that makes its "
                                    "value, and one of a `copy` element, "
                                    "to be accepted:\n" +
                                        accepted.diagnostics);
}

auto test_assign_while_reference_live_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_assign_while_reference_live.cn");
  expect_diagnostic(analyzed,
                    "cannot assign to `n` while the reference `r` to `n` is "
                    "still in use",
                    "expected a bound `&n` to keep `n` borrowed");
}

auto test_assign_while_aggregate_holds_reference_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file(
      "reject_assign_while_aggregate_holds_reference.cn");
  expect_diagnostic(analyzed,
                    "cannot assign to `n` while `t`, which borrows `n`, is "
                    "still in use",
                    "expected a tuple storing `&n` to keep `n` borrowed");
}

auto test_returning_a_borrow_of_a_local_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_return_borrow.cn");
  expect_diagnostic(analyzed, "cannot return a borrow of the local `n`",
                    "expected `return &n` of a local to be rejected");
}

auto test_returning_a_laundered_borrow_of_a_local_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_return_reference_to_local_via_call.cn");
  expect_diagnostic(analyzed, "cannot return a borrow of the local `n`",
                    "expected `return pass(&n)` of a local to be rejected");
}

auto test_generic_method_result_not_tied_to_receiver_is_accepted() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_generic_method_result_not_tied_to_receiver.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a `U`-typed method result not to borrow its "
                     "`point` receiver:\n") +
             analyzed.diagnostics);
}

// Calls through a bound (`x.next()` with `I: iterator[T]`) lend their
// receiver as the trait declares (phase 5 slice 8, step 4).

auto test_bound_consuming_call_twice_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_bound_consuming_call_twice.cn");
  expect_diagnostic(analyzed, "use of moved value `c`",
                    "expected a second consuming call through a bound to use "
                    "a moved receiver");
}

auto test_bound_consuming_call_then_use_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_bound_consuming_call_then_use.cn");
  expect_diagnostic(analyzed, "use of moved value `c`",
                    "expected a use after a consuming call through a bound "
                    "to be rejected");
}

auto test_own_into_iterator_borrows_its_receiver() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_own_into_iterator_twice.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a module's own `into_iterator` to borrow its "
                     "receiver:\n") +
             analyzed.diagnostics);
}

auto test_bound_mut_call_while_shared_borrow_live_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file(
      "reject_bound_mut_call_while_shared_borrow_live.cn");
  expect_diagnostic(analyzed,
                    "cannot borrow `k` while the reference `r` to `k` is "
                    "still in use",
                    "expected a `mut self` call through a bound to conflict "
                    "with a live `&`");
}

auto test_bound_shared_call_while_mut_borrow_live_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file(
      "reject_bound_shared_call_while_mut_borrow_live.cn");
  expect_diagnostic(analyzed,
                    "cannot borrow `k` while the reference `m` to `k` is "
                    "still in use",
                    "expected a `self` call through a bound to borrow its "
                    "receiver while a `&mut` is live");
}

auto test_bound_mut_call_on_let_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_bound_mut_call_on_let.cn");
  expect_diagnostic(analyzed,
                    "cannot call `bump` on `k` — it is bound with `let`",
                    "expected a `mut self` call through a bound on a `let` "
                    "to be rejected");
  const auto scalar =
      analyze_test_data_file("reject_scalar_mut_call_on_let.cn");
  expect(scalar.error_count == 3,
         "expected no change of a scalar that may not change:\n" +
             scalar.diagnostics);
  expect_diagnostic(scalar, "cannot call `up` on `n` — it is bound with `let`",
                    "expected a `mut self` call on a `let` scalar to be "
                    "rejected");
  expect_diagnostic(scalar, "cannot call `up` on `r` — it is behind a `&int32`",
                    "expected a `mut self` call through a `&int32` to be "
                    "rejected");
}

auto test_bound_receiver_calls_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_bound_receiver_calls.cn");
  expect(analyzed.error_count == 0,
         std::string("expected `mut self` calls through a bound on a field, a "
                     "by-value parameter and a `var` to check cleanly:\n") +
             analyzed.diagnostics);
}

auto test_category_bound_result_carries_no_borrow() -> void {
  const auto analyzed = analyze_test_data_file(
      "accept_category_bound_result_carries_no_borrow.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a `T: numeric` result not to keep a borrow of "
                     "a loop local:\n") +
             analyzed.diagnostics);
}

auto test_returning_a_borrow_through_an_implicit_generic_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file(
      "reject_return_borrow_through_implicit_generic.cn");
  expect_diagnostic(analyzed, "cannot return a borrow of the local `n`",
                    "expected `first(&n, r)` to carry the borrow of `n`");
}

auto test_returning_a_receiver_borrow_through_a_type_param_is_rejected()
    -> void {
  const auto analyzed = analyze_test_data_file(
      "reject_return_borrow_of_receiver_through_type_param.cn");
  expect_diagnostic(analyzed, "cannot return a borrow of the local `n`",
                    "expected a `T` result to carry the borrow a "
                    "`holder[T]` receiver holds");
}

auto test_returning_a_reference_to_a_member_is_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_return_reference_to_member.cn");
  expect(analyzed.error_count == 0,
         std::string("expected `&q.b` of a borrowed parameter to be "
                     "returnable:\n") +
             analyzed.diagnostics);
}

auto test_mutating_while_member_reference_live_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_mutate_while_member_reference_live.cn");
  expect_diagnostic(analyzed,
                    "cannot assign to `p` while the reference `s` to `p` is "
                    "still in use",
                    "expected a returned member reference to keep `p` "
                    "borrowed");
}

auto test_copying_a_mut_reference_moves_it() -> void {
  const auto analyzed = analyze_test_data_file("reject_copy_mut_reference.cn");
  expect_diagnostic(analyzed, "use of moved value `p`",
                    "expected binding a `&mut` to a second name to move it");
}

auto test_operator_borrows_both_operands() -> void {
  const auto accepted =
      analyze_test_data_file("accept_operator_operands_reused.cn");
  expect(accepted.error_count == 0,
         "expected both operands of an overloaded operator to stay usable:\n" +
             accepted.diagnostics);
  const auto rejected =
      analyze_test_data_file("reject_operator_operand_moved_while_lent.cn");
  expect_diagnostic(rejected, "cannot move `a` while it is borrowed",
                    "expected the left operand to stay borrowed while the "
                    "right one is evaluated");
}

// ==========================================================================
//  Exclusivity within a single call: at most one `&mut`, and a `&mut` cannot
//  coexist with any `&` of the same value.
// ==========================================================================

auto test_two_mutable_borrows_in_one_call_are_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_two_mut_borrows_one_call.cn");
  expect(analyzed.error_count > 0,
         "expected two `&mut` borrows of the same value in one call to be "
         "rejected");
  expect_diagnostic(analyzed,
                    "cannot borrow `x` as mutable more than once in the same "
                    "call",
                    "expected a two-mutable-borrows diagnostic naming `x`");
}

auto test_mutable_and_shared_borrow_in_one_call_are_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_mut_and_shared_one_call.cn");
  expect(analyzed.error_count > 0,
         "expected a `&mut` and a `&` borrow of the same value in one call to "
         "be rejected");
  expect_diagnostic(
      analyzed, "cannot borrow `x` as mutable and immutable at the same time",
      "expected a mutable-and-immutable-borrow diagnostic naming `x`");
}

// ==========================================================================
//  Tasks spawned into a `crew` hold their borrows until the crew ends.
// ==========================================================================

auto test_two_mut_borrows_in_crew_tasks_are_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_crew_two_mut_tasks.cn");
  expect(analyzed.error_count > 0,
         "expected two tasks of one crew borrowing the same value mutably to "
         "be rejected");
  expect_diagnostic(
      analyzed,
      "cannot borrow `x` while a task spawned into this crew is still running",
      "expected a crew-task borrow diagnostic naming `x`");
}

auto test_named_tasks_keep_their_borrows_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_crew_named_tasks_mut.cn");
  expect(analyzed.error_count > 0,
         "expected two named tasks borrowing the same value mutably to be "
         "rejected");
}

auto test_suspended_frames_keep_argument_borrows() -> void {
  for (const auto *file : {"reject_generator_borrow.cn",
                           "reject_wrapped_generator_borrow.cn",
                           "reject_aggregate_generator_borrow.cn",
                           "reject_task_argument_borrow.cn"}) {
    const auto analyzed = analyze_test_data_file(file);
    expect_diagnostic(analyzed, "cannot borrow `xs`",
                      std::string(file) + ": expected the frame to retain its argument borrow");
  }
  const auto returned = analyze_test_data_file("reject_return_generator_borrow.cn");
  expect_diagnostic(returned, "cannot return a borrow of the local `xs`",
                    "expected a returned generator to retain its local argument borrow");
  const auto accepted = analyze_test_data_file("accept_generator_borrow.cn");
  expect(accepted.error_count == 0,
         "expected disjoint mutation and mutation after the frame's scope to pass:\n" +
             accepted.diagnostics);
}

auto test_reading_while_crew_task_holds_mut_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_crew_read_while_task_mut.cn");
  expect(analyzed.error_count > 0,
         "expected reading a value a running crew task borrows mutably to be "
         "rejected");
  expect_diagnostic(
      analyzed,
      "cannot use `x` while a task spawned into this crew is still running",
      "expected a crew-task use diagnostic naming `x`");
}

auto test_crew_shared_reads_and_disjoint_mut_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_crew_shared_reads.cn");
  expect(analyzed.error_count == 0,
         "expected shared reads, disjoint `&mut`s and use after the crew to "
         "check cleanly");
}

// ==========================================================================
//  Acceptance: borrows used as intended must check cleanly.
// ==========================================================================

auto test_borrowing_as_a_call_argument_is_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_borrow_as_arg.cn");
  expect(analyzed.error_count == 0,
         "expected lending values to calls with `&`/`&mut` to check cleanly");
}

auto test_many_shared_borrows_in_one_call_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_many_shared_borrows.cn");
  expect(analyzed.error_count == 0,
         "expected any number of `&` borrows in one call to check cleanly");
}

auto test_sequential_borrows_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_sequential_borrows.cn");
  expect(analyzed.error_count == 0,
         "expected a `&mut` and a later `&` borrow in separate statements to "
         "check cleanly");
}

auto test_borrows_in_different_nested_calls_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_nested_call_borrows.cn");
  expect(analyzed.error_count == 0,
         "expected borrows in two different nested calls, not simultaneously "
         "live, to check cleanly");
}

auto test_mutable_slice_view_is_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_mut_slice_view.cn");
  expect(analyzed.error_count == 0,
         "expected storing a `&mut xs[a..b]` view in a binding to check "
         "cleanly — a view is not a plain borrow");
}

// ==========================================================================
//  Exclusivity across nesting: a borrow made as a direct argument of a call
//  stays live while that call's *other* (nested) arguments are evaluated, so
//  a conflicting borrow made inside one of them must be caught. A per-call
//  local check that never looks past one argument list would miss these.
// ==========================================================================

auto test_mut_borrow_across_nested_call_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_mut_borrow_across_nested_call.cn");
  expect(analyzed.error_count > 0,
         "expected a `&mut` direct argument aliasing a nested `&` argument to "
         "be rejected");
  expect_diagnostic(
      analyzed, "cannot borrow `n` as mutable and immutable at the same time",
      "expected a mutable-and-immutable diagnostic across the nested call");
}

auto test_two_mut_borrows_across_nested_call_are_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_two_mut_across_nested_call.cn");
  expect(analyzed.error_count > 0,
         "expected two `&mut` borrows live across a nested call to be "
         "rejected");
  expect_diagnostic(
      analyzed, "cannot borrow `n` as mutable more than once in the same call",
      "expected a two-mutable-borrows diagnostic across the nested call");
}

auto test_shared_borrows_across_nested_call_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_shared_across_nested_call.cn");
  expect(analyzed.error_count == 0,
         "expected a direct `&` and a nested `&` of the same value to check "
         "cleanly — two shared borrows never conflict");
}

// ==========================================================================
//  Method-receiver borrows: an autoref receiver participates in exclusivity.
//  A `mut self` receiver conflicts with a same-value `&` argument (it is
//  active at the call), but is only *reserved* while its own arguments are
//  evaluated, so a nested shared borrow of the same value is fine (two-phase).
// ==========================================================================

auto test_receiver_mut_with_shared_arg_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_receiver_mut_with_shared_arg.cn");
  expect(analyzed.error_count > 0,
         "expected a `mut self` receiver aliasing an explicit `&` argument of "
         "the same call to be rejected");
  expect_diagnostic(
      analyzed, "cannot borrow `b` as mutable and immutable at the same time",
      "expected a mutable-and-immutable diagnostic for the receiver");
}

// ==========================================================================
//  Statics: frozen data shared by every function and task. A write, `&mut`,
//  `mut self` call, or move through one is rejected; reads and copies are not.
// ==========================================================================

auto test_static_writes_are_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_static_write.cn");
  expect(
      analyzed.error_count == 8,
      std::format("expected 8 errors for writes through statics, got {}:\n{}",
                  analyzed.error_count, analyzed.diagnostics));
  expect_diagnostic(analyzed, "cannot assign to `xs` — it is a `static`",
                    "expected an element write in a task to be rejected");
  expect_diagnostic(analyzed, "cannot assign to `n` — it is a `static`",
                    "expected a scalar static assignment to be rejected");
  expect_diagnostic(analyzed, "cannot assign to `origin` — it is a `static`",
                    "expected a compound field assignment to be rejected");
  expect_diagnostic(analyzed, "cannot borrow `xs` mutably — it is a `static`",
                    "expected `&mut xs` to be rejected");
  expect_diagnostic(analyzed, "cannot call `push` on `xs` — it is a `static`",
                    "expected a `mut self` call on a static to be rejected");
  expect_diagnostic(analyzed,
                    "cannot move a value out of `nested` — it is a `static`",
                    "expected a move out of a static to be rejected");
}

auto test_static_reads_and_copies_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_static_reads.cn");
  expect(analyzed.error_count == 0,
         std::format("expected reads, `&` borrows and copies of statics to "
                     "check cleanly:\n{}",
                     analyzed.diagnostics));
}

auto test_let_writes_are_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_let_write.cn");
  expect(analyzed.error_count == 7,
         std::format("expected 7 errors for changes to `let` bindings, got "
                     "{}:\n{}",
                     analyzed.error_count, analyzed.diagnostics));
  expect_diagnostic(analyzed,
                    "cannot borrow `xs` mutably — it is bound with "
                    "`let`",
                    "expected `&mut xs` on a `let` to be rejected");
  expect_diagnostic(analyzed,
                    "cannot call `push` on `xs` — it is bound with "
                    "`let`",
                    "expected a `mut self` call on a `let` to be rejected");
  expect_diagnostic(analyzed,
                    "cannot call `push` on `ys` — it is bound with "
                    "`let`",
                    "expected a `mut self` call on an element of a `let` to "
                    "be rejected");
  expect_diagnostic(analyzed,
                    "cannot call `next` on `it` — it is bound with "
                    "`let`",
                    "expected `next` on a `let` iterator to be rejected");
  expect_diagnostic(analyzed,
                    "cannot call `push` on `a` — it is bound with "
                    "`let`",
                    "expected a `mut self` call on a destructured `let` to be "
                    "rejected");
}

auto test_let_writes_through_references_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_let_through_reference.cn");
  expect(analyzed.error_count == 0,
         std::format("expected writes through a `&mut` held by a `let`, and "
                     "changes to a `var`, to check cleanly:\n{}",
                     analyzed.diagnostics));
}

auto test_shared_reference_writes_are_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_shared_reference_write.cn");
  expect(analyzed.error_count == 5,
         std::format("expected 5 errors for changes behind a `&`, got {}:\n{}",
                     analyzed.error_count, analyzed.diagnostics));
  expect_diagnostic(analyzed,
                    "cannot call `push` on `self.items` — it is behind a "
                    "`&bag`",
                    "expected a change through a non-`mut` `self` to be "
                    "rejected");
  expect_diagnostic(analyzed,
                    "cannot call `push` on `v` — it is behind a "
                    "`&list[int64]`",
                    "expected a `mut self` call through a `&` parameter to be "
                    "rejected");
  expect_diagnostic(analyzed,
                    "cannot assign to `v[…]` — it is behind a `&list[int64]`",
                    "expected an element write through a `&` to be rejected");
  expect_diagnostic(analyzed,
                    "cannot borrow `*v` mutably — it is behind a "
                    "`&list[int64]`",
                    "expected `&mut *v` through a `&` to be rejected");
}

auto test_raw_pointer_writes_are_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_raw_pointer_write.cn");
  // One for each function of the program that writes.
  expect(analyzed.error_count == 47,
         std::format("expected 47 errors for writes through a `*T`, got "
                     "{}:\n{}",
                     analyzed.error_count, analyzed.diagnostics));
  for (const auto *message :
       {"cannot assign to `*p` — it is behind a `*int32`",
        "cannot assign to `p[…]` — it is behind a `*int32`",
        "cannot assign to `p.x` — it is behind a `*point`",
        "cannot call `bump` on `p` — it is behind a `*point`",
        "cannot borrow `*p` mutably — it is behind a `*int32`",
        "cannot assign to `*h.p` — it is behind a `*int32`",
        "cannot assign to `**p` — it is behind a `*&mut int32`",
        "cannot assign to `*p` — it is behind a `*T`",
        "cannot assign to this place — it is behind a `*int32`",
        "this writes through a read-only pointer",
        "use a `*mut` pointer instead"}) {
    expect_diagnostic(analyzed, message,
                      "expected the write through a `*T` to be rejected");
  }
  expect(analyzed.diagnostics.find("Declare `") == std::string::npos,
         "expected the pointer's type to be blamed, not its binding");
}

auto test_parameter_changes_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_parameter_changes.cn");
  expect(analyzed.error_count == 0,
         std::format("expected by-value and `&mut` parameters to change "
                     "cleanly:\n{}",
                     analyzed.diagnostics));
}

auto test_pattern_binding_writes_are_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_pattern_binding_write.cn");
  expect(analyzed.error_count == 5,
         std::format("expected 5 errors for changes to pattern bindings, got "
                     "{}:\n{}",
                     analyzed.error_count, analyzed.diagnostics));
  expect_diagnostic(analyzed,
                    "cannot call `push` on `xs` — it is bound by a pattern",
                    "expected a `mut self` call on a pattern binding to be "
                    "rejected");
  expect_diagnostic(analyzed,
                    "cannot call `pop` on `xs` — it is bound by a pattern",
                    "expected a `mut self` call on an `if let` binding to be "
                    "rejected");
  expect_diagnostic(analyzed,
                    "cannot borrow `x` mutably — it is bound by a pattern",
                    "expected `&mut` of a `for` binding to be rejected");
}

auto test_pattern_binding_changes_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_pattern_binding_changes.cn");
  expect(analyzed.error_count == 0,
         std::format("expected `mut` pattern bindings and bindings through a "
                     "`&mut` to change cleanly:\n{}",
                     analyzed.diagnostics));
}

auto test_two_phase_receiver_is_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_two_phase_receiver.cn");
  expect(analyzed.error_count == 0,
         "expected `b.scale(b.val())` to check cleanly — the `mut self` "
         "reservation is compatible with a nested shared borrow");
}

auto test_two_phase_receiver_with_nested_mut_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_two_phase_receiver_nested_mut.cn");
  expect(analyzed.error_count > 0,
         "expected a nested `&mut` of the receiver to conflict with the "
         "`mut self` reservation");
  expect_diagnostic(
      analyzed, "cannot borrow `b` as mutable more than once in the same call",
      "expected a two-mutable-borrows diagnostic for the reserved receiver");
}

// ==========================================================================
//  View-borrow exclusivity: a view (`slice`/`mut slice`) is the one borrowing
//  value allowed to outlive a call, so it keeps its source collection borrowed
//  across statements — from its binding through its last use. A conflicting
//  borrow of that collection while the view is live must be rejected, whether
//  the view came from a direct slice, a slice-returning call, or a struct that
//  stores one.
// ==========================================================================

auto test_mut_view_across_mutation_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_mut_view_across_mutation.cn");
  expect(analyzed.error_count > 0,
         "expected mutating `xs` while a `mut slice` view of it is live to be "
         "rejected");
  expect_diagnostic(analyzed,
                    "cannot borrow `xs` while the view `s` of `xs` is still in "
                    "use",
                    "expected a live-view conflict diagnostic naming `xs`/`s`");
}

auto test_two_mut_views_are_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_two_mut_views.cn");
  expect(analyzed.error_count > 0,
         "expected two simultaneously live `mut slice` views of `xs` to be "
         "rejected");
  expect_diagnostic(analyzed, "cannot borrow `xs` while the view `a` of `xs`",
                    "expected a conflict between the two mutable views");
}

auto test_mut_view_with_shared_borrow_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_mut_view_with_shared_borrow.cn");
  expect(analyzed.error_count > 0,
         "expected a shared `&xs` borrow taken while a `mut slice` view of "
         "`xs` is live to be rejected");
  expect_diagnostic(analyzed, "cannot borrow `xs` while the view `s` of `xs`",
                    "expected a mutable-view-vs-shared-borrow conflict");
}

auto test_returned_view_is_tracked() -> void {
  const auto analyzed = analyze_test_data_file("reject_returned_view.cn");
  expect(analyzed.error_count > 0,
         "expected a view returned from a call to keep its source collection "
         "borrowed, so a later mutation of that collection is rejected");
  expect_diagnostic(analyzed, "cannot borrow `xs` while the view `s` of `xs`",
                    "expected the returned view to conflict with `&mut xs`");
}

auto test_view_stored_in_struct_is_tracked() -> void {
  const auto analyzed = analyze_test_data_file("reject_view_in_struct.cn");
  expect(analyzed.error_count > 0,
         "expected a struct that stores a view to keep the sliced collection "
         "borrowed, so a later mutation of it is rejected");
  expect_diagnostic(
      analyzed, "cannot borrow `xs` while `w`, which borrows `xs`,",
      "expected the struct-stored view to conflict with `&mut xs`");
}

auto test_two_shared_views_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_two_shared_views.cn");
  expect(analyzed.error_count == 0,
         "expected any number of shared `slice` views of `xs` to check "
         "cleanly — two shared borrows never conflict");
}

auto test_view_dead_at_last_use_is_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_view_last_use_ends.cn");
  expect(analyzed.error_count == 0,
         "expected re-borrowing `xs` after a view's last use to check cleanly "
         "— liveness ends at the last use, not the end of scope");
}

auto test_slice_arg_with_live_view_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_slice_arg_with_live_view.cn");
  expect(analyzed.error_count > 0,
         "expected `poke(&mut xs[0..xs.len()])` to be rejected while the view "
         "`middle` of `xs` is still live");
  expect_diagnostic(analyzed,
                    "cannot borrow `xs` while the view `middle` of `xs`",
                    "expected the slice argument to conflict with `middle`");
}

auto test_slice_args_in_interpolation_are_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_slice_args_in_interpolation.cn");
  expect(analyzed.error_count > 0,
         "expected conflicting slice arguments inside an interpolation to be "
         "rejected");
  expect_diagnostic(analyzed,
                    "cannot borrow `xs` as mutable and immutable at the same "
                    "time",
                    "expected a mut/shared conflict between the two slices");
}

auto test_slice_arg_after_view_use_is_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_slice_arg_after_view_use.cn");
  expect(analyzed.error_count == 0,
         "expected slice arguments to check cleanly once earlier views are "
         "dead, with bounds reading the source, and with shared siblings");
}

auto test_view_of_other_variable_is_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_view_of_other_variable.cn");
  expect(analyzed.error_count == 0,
         "expected a live view of `xs` to place no constraint on a borrow of a "
         "different collection `ys`");
}

auto test_two_mut_capture_closures_are_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_two_mut_capture_closures.cn");
  expect(analyzed.error_count != 0,
         "expected two closures holding `&mut total` at once to be rejected");
  expect_diagnostic(analyzed,
                    "cannot borrow `total` while the closure `a` is still in "
                    "use",
                    "expected the closure to be named as the live borrower");
  expect_diagnostic(analyzed, "entry in a capture list borrows that variable",
                    "expected the capture-list rule to be explained, not the "
                    "`slice`/`cell` view rule");
}

auto test_by_value_capture_is_not_a_borrow() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_by_value_capture_is_not_a_borrow.cn");
  expect(analyzed.error_count == 0,
         std::string("expected `move [...]` captures of a `copy` value to "
                     "borrow nothing:\n") +
             analyzed.diagnostics);
}

auto test_shared_capture_closures_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_shared_capture_closures.cn");
  expect(analyzed.error_count == 0,
         std::string("expected any number of `&` captures to coexist:\n") +
             analyzed.diagnostics);
}

auto test_owned_return_keeps_args_free_is_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_owned_return_keeps_args_free.cn");
  expect(analyzed.error_count == 0,
         "expected a call returning an owned (non-view) value to keep none of "
         "its reference arguments borrowed past the call");
}

// ==========================================================================
//  `for x in &v` (spec/todo.md #20): the loop holds its iterable's borrow for
//  the whole body.
// ==========================================================================

auto test_for_over_ref_borrow_is_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_for_over_ref_borrow.cn");
  expect(analyzed.error_count == 0,
         std::string("expected `for x in &xs` to check cleanly:\n") +
             analyzed.diagnostics);
}

auto test_mutation_during_ref_for_loop_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_mutation_during_ref_for_loop.cn");
  expect(analyzed.error_count > 0,
         "expected freeing `xs` while `for x in &xs` is still iterating it "
         "to be rejected");
  expect_diagnostic(analyzed,
                    "cannot borrow `xs` while the `for` loop over `xs` is "
                    "still running",
                    "expected the loop's borrow of `xs` to be live for the "
                    "whole body");
}

// ==========================================================================
//  Moves: a by-value use transfers ownership; any later use on some path is
//  rejected. Receivers, captures, and loops follow the same rule.
// ==========================================================================

auto test_reuse_after_by_value_ufcs_call_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_reuse_after_for_each.cn");
  expect(analyzed.error_count > 0,
         "expected reusing an iterator after `for_each` moved it to be "
         "rejected");
  expect_diagnostic(analyzed, "use of moved value `nv`",
                    "expected a use-after-move diagnostic naming `nv`");
}

auto test_reuse_after_into_iter_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_reuse_after_into_iter.cn");
  expect(analyzed.error_count > 0,
         "expected reusing a list after `into_iter` moved it to be rejected");
  expect_diagnostic(analyzed, "use of moved value `xs`",
                    "expected a use-after-move diagnostic naming `xs`");
}

auto test_mut_self_call_on_consuming_call_is_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_mut_self_call_on_consuming_call.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a `mut self` call on `d.into_iter()` to move "
                     "`d` once and check cleanly:\n") +
             analyzed.diagnostics);
}

auto test_repeated_self_method_calls_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_repeated_self_method_calls.cn");
  expect(analyzed.error_count == 0,
         std::string("expected repeated `self`-receiver method calls on the "
                     "same binding to check cleanly:\n") +
             analyzed.diagnostics);
}

auto test_repeated_borrowing_ufcs_calls_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_repeated_borrowing_ufcs_calls.cn");
  expect(analyzed.error_count == 0,
         std::string("expected repeated UFCS calls through a `&`-typed first "
                     "parameter to check cleanly:\n") +
             analyzed.diagnostics);
}

auto test_repeated_iter_values_chains_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_repeated_iter_values_chains.cn");
  expect(analyzed.error_count == 0,
         std::string("expected rebuilding a fresh `iter().values()` chain per "
                     "use to check cleanly:\n") +
             analyzed.diagnostics);
}

auto test_copy_values_reused_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_copy_values_reused.cn");
  expect(analyzed.error_count == 0,
         std::string("expected `str`, `char`, `&T` and `T: copy` values to "
                     "stay usable after a by-value use:\n") +
             analyzed.diagnostics);
}

auto test_some_value_reused_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_some_value_reused.cn");
  for (const auto *needle :
       {"use of moved value `a`", "use of moved value `b.v`",
        "cannot move `c` out of the closure", "use of moved value `d`",
        "use of moved value `e`",
        "`[v; n]` needs a `copy` value, and `some named` is not one",
        "cannot move out of an element of `hs`", "cannot move out of `*k`",
        "use of moved value `m`", "add `+ copy` to the `some`"}) {
    expect_diagnostic(analyzed, needle,
                      "expected a `some named` that hides an `int32` to move");
  }
  expect(analyzed.error_count == 9,
         std::string("expected one error in each function but `fine`:\n") +
             analyzed.diagnostics);
}

auto test_copy_bound_of_other_method_is_not_used() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_copy_bound_of_other_method.cn");
  for (const auto *needle : {"cannot move out of `self.v`",
                             "use of moved value `x`",
                             "cannot move out of `*r`"}) {
    expect_diagnostic(analyzed, needle,
                      "expected a `copy` bound to hold only where it is written");
  }
  expect(analyzed.error_count == 3,
         std::string("expected the bounded methods to be accepted:\n") +
             analyzed.diagnostics);
}

auto test_type_param_reused_after_move_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_type_param_reused_after_move.cn");
  expect(analyzed.error_count > 0,
         "expected a `T` without a `copy` bound to move, so reusing it after "
         "passing it by value is rejected");
  expect(analyzed.diagnostics.find("use of moved value `x`") !=
             std::string::npos,
         std::string("expected a use-after-move of `x`:\n") +
             analyzed.diagnostics);
  expect(analyzed.diagnostics.find("where T: copy") != std::string::npos,
         std::string("expected the help to offer a `copy` bound:\n") +
             analyzed.diagnostics);
  expect(analyzed.diagnostics.find("use of moved value `r`") !=
             std::string::npos,
         std::string("expected a `range[T]` to move when `T` does:\n") +
             analyzed.diagnostics);
}

auto test_partial_moves_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_partial_moves.cn");
  expect(analyzed.error_count == 0,
         std::string("expected partial moves, field refills, matching a "
                     "field, and raw-pointer reads to check cleanly:\n") +
             analyzed.diagnostics);
}

auto test_moves_out_of_written_borrows_are_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_moves_out_of_written_borrows.cn");
  for (const auto *needle :
       {"cannot move out of `*(&mut xs[…])`", "cannot move out of `*(&made(…))`",
        "cannot move out of `*(&mut s)`", "cannot move out of `*(&both(…))`"}) {
    expect(analyzed.diagnostics.find(needle) != std::string::npos,
           std::string("expected `") + needle + "`:\n" + analyzed.diagnostics);
  }
  expect(analyzed.error_count == 7,
         std::string("expected exactly the seven rejected moves:\n") +
             analyzed.diagnostics);
}

auto test_generic_iterators_keep_their_source_borrowed() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_use_while_generic_iterator_lives.cn");
  for (const auto *needle :
       {"cannot move `c` while `i`, which borrows `c`, is still in use",
        "cannot move `c` before `i` is dropped",
        "`d` borrowed as mutable here", "`d` borrowed as immutable here",
        "cannot return a borrow of the local `c`",
        "cannot store a borrow of the local `n` through parameter `p`",
        "cannot store a borrow of the local `m` through parameter `q`",
        "cannot return a borrow of the local `k`"}) {
    expect_diagnostic(analyzed, needle,
                      "expected a borrow in generic code to last");
  }
  expect(analyzed.error_count == 8,
         "expected one error in each function:\n" + analyzed.diagnostics);
}

auto test_loops_over_a_bound_borrow_keep_it_borrowed() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_change_in_loop_over_bound_borrow.cn");
  for (const auto *needle :
       {"cannot move `a` before a value that borrows it is dropped",
        "cannot assign to `b` before a value that borrows it is dropped",
        "cannot borrow `d` while the `for` loop over `d` is still running",
        "cannot move `e` while `i`, which borrows `e`, is still in use",
        "cannot move out of `*f`", "cannot move out of `*g`"}) {
    expect_diagnostic(analyzed, needle,
                      "expected a loop over a `&C` to keep `C` borrowed");
  }
  expect(analyzed.error_count == 6,
         "expected one error in each function:\n" + analyzed.diagnostics);
}

auto test_views_of_mutable_views_keep_them_borrowed() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_use_behind_view_of_mutable_view.cn");
  for (auto i = 1; i <= 14; ++i) {
    // `r8.s` names the field, and every other one the variable.
    const auto needle = std::format("`r{}{}` while ", i, i == 8 ? ".s" : "");
    expect(analyzed.diagnostics.find(needle) != std::string::npos,
           "expected a conflict on " + needle + ":\n" + analyzed.diagnostics);
  }
  expect(analyzed.error_count == 14,
         "expected one conflict in each function:\n" + analyzed.diagnostics);
  const auto outlives =
      analyze_test_data_file("reject_mutable_view_outlives_variable.cn");
  expect_diagnostic(outlives, "cannot return a borrow of the local `gone`",
                    "expected a `&mut` of the view's variable to be rejected");
  expect(outlives.error_count == 1,
         "expected a range of the view to outlive its variable:\n" +
             outlives.diagnostics);
}

auto test_moves_out_of_places_are_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_moves_out_of_places.cn");
  for (const auto *needle :
       {"cannot move out of `self.items`",
        "cannot move out of an element of `xs`", "cannot move out of `*r`",
        "cannot move out of `g.inner`", "use of partly moved value `j`",
        "`[v; n]` needs a `copy` value"}) {
    expect(analyzed.diagnostics.find(needle) != std::string::npos,
           std::string("expected `") + needle + "`:\n" + analyzed.diagnostics);
  }
  expect(analyzed.error_count == 6,
         std::string("expected exactly the six rejected moves:\n") +
             analyzed.diagnostics);
}

auto test_outlived_temporaries_are_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_temporary_outlived.cn");
  for (const auto *needle :
       {"`it` still borrows the temporary after the statement ends",
        "`r` still borrows the temporary after the statement ends",
        "cannot move out of `make_guarded().inner`"}) {
    expect(analyzed.diagnostics.find(needle) != std::string::npos,
           std::string("expected `") + needle + "`:\n" + analyzed.diagnostics);
  }
  expect(analyzed.error_count == 3,
         std::string("expected exactly the three rejected temporaries:\n") +
             analyzed.diagnostics);
}

/// A value whose own `drop` may read what it borrows keeps the borrow until
/// it drops, however it came to hold it.
auto test_drops_that_read_a_borrow_are_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_drop_reads_borrow.cn");
  for (const auto *needle :
       {"`t1` is dropped before `first`", "`t2` is dropped before `second`",
        "`t3` is dropped before `third`", "`t4` is dropped before `fourth`",
        "`t5` is dropped before `fifth`", "`t6` is dropped before `sixth`",
        "`t7` is dropped before `seventh`", "`t8` is dropped before `eighth`",
        "`t9` is dropped before `ninth`", "`t10` is dropped before `tenth`",
        "`t11` is dropped before `eleventh`",
        "`t12` is dropped before `twelfth`",
        "`t13` is dropped before `thirteenth`",
        "a temporary value is dropped before `fourteenth`",
        "a temporary value is dropped before a value that borrows it",
        "cannot assign to `u1` before `sixteenth` is dropped",
        "cannot move `u2` before `seventeenth` is dropped",
        "cannot assign to `u3` before `eighteenth` is dropped",
        "cannot assign to `u5` before `nineteenth` is dropped",
        "cannot assign to `u6` before `twentieth` is dropped",
        "`m1` is dropped before `g1`", "`m2` is dropped before `g2`",
        "cannot move `m3` before `g3` is dropped",
        "`t24` is dropped before `last`",
        "help: declare `t1` before `first`, so that it drops after it"}) {
    expect(analyzed.diagnostics.find(needle) != std::string::npos,
           std::string("expected `") + needle + "`:\n" + analyzed.diagnostics);
  }
  expect(analyzed.error_count == 24,
         std::string("expected exactly one error in each function:\n") +
             analyzed.diagnostics);
}

auto test_drops_after_a_borrow_ends_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_drop_after_borrow_ends.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a value that is gone, or whose drop reads "
                     "nothing, to keep no borrow:\n") +
             analyzed.diagnostics);
}

auto test_lent_string_outliving_statement_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_lent_string_outlived.cn");
  for (const auto *needle :
       {"8:12", "11:18",
        "`s` still borrows the temporary after the statement ends",
        "lent here as a `str` until the end of the statement. Keep the "
        "`string` itself: declare it `string` instead of `str`"}) {
    expect(analyzed.diagnostics.find(needle) != std::string::npos,
           std::string("expected `") + needle + "`:\n" + analyzed.diagnostics);
  }
  expect(analyzed.error_count == 2,
         std::string("expected exactly the two lent strings:\n") +
             analyzed.diagnostics);
}

auto test_static_def_lent_string_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_static_def_lent_string.cn");
  for (const auto *needle :
       {"9:12", "lent here as a `str` until the end of the statement",
        "cannot return a borrow of the local `s`"}) {
    expect(analyzed.diagnostics.find(needle) != std::string::npos,
           std::string("expected `") + needle + "`:\n" + analyzed.diagnostics);
  }
  expect(analyzed.error_count == 2,
         std::string("expected exactly the two `static def`s that return a "
                     "lent `str`:\n") +
             analyzed.diagnostics);
}

/// A `move` closure owns what it captures and drops it with itself, so its
/// result may not borrow it; a captured reference or view may be lent on.
auto test_closure_returning_borrow_of_owned_capture_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file(
      "reject_closure_returns_borrow_of_owned_capture.cn");
  for (const auto *needle :
       {"9:23", "cannot return a borrow of `s`, which the closure owns",
        "13:23", "cannot return a borrow of `xs`, which the closure owns"}) {
    expect(analyzed.diagnostics.find(needle) != std::string::npos,
           std::string("expected `") + needle + "`:\n" + analyzed.diagnostics);
  }
  expect(analyzed.error_count == 2,
         std::string("expected only the two closures returning a borrow of "
                     "what they own to be rejected:\n") +
             analyzed.diagnostics);
}

/// A task block's copy of a captured `copy` value ends with the task, so a
/// borrow of it may not be the task's result or be stored or sent (todo 304).
auto test_task_keeping_borrow_of_copy_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_task_keeps_borrow_of_copy.cn");
  for (const auto *name : {"result", "stored", "sent", "pooled"}) {
    expect_diagnostic(analyzed,
                      std::format("a borrow of `{}` outlives the task that "
                                  "copied it",
                                  name),
                      std::format("expected the borrow of `{}` to be rejected",
                                  name));
  }
  expect(analyzed.error_count == 4,
         std::string("expected only the four borrows that outlive the task's "
                     "copy to be rejected:\n") +
             analyzed.diagnostics);
}

auto test_consuming_loop_over_borrow_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_consuming_loop_over_borrow.cn");
  expect_diagnostic(analyzed, "cannot iterate over `xs` by value",
                    "expected a loop over a borrowed list of non-`copy` "
                    "elements to be rejected");
  expect(analyzed.error_count == 1,
         std::string("expected only the non-`copy` loop to be rejected:\n") +
             analyzed.diagnostics);
}

/// A lent `self` is a reference, so a method may not move a non-`copy` part out
/// of it, in an ordinary body and in a generic one (todo 16).
auto test_method_moving_out_of_self_is_rejected() -> void {
  for (const auto *file : {"reject_method_moves_out_of_self.cn",
                           "reject_generic_method_moves_out_of_self.cn"}) {
    const auto analyzed = analyze_test_data_file(file);
    expect_diagnostic(analyzed, "cannot move out of `v`",
                      std::string("expected the move out of `self` in ") +
                          file + " to be rejected");
    expect_diagnostic(analyzed, "`self` is only borrowed by this method",
                      "expected the label to say `self` is only borrowed");
    expect(analyzed.error_count == 1,
           std::string("expected only the move out of `self`:\n") +
               analyzed.diagnostics);
  }
}

/// A `self` taken by value is an owned parameter: the caller gives the value
/// up and the method cannot return a borrow of it (todo 83, 94, 219).
auto test_self_by_value_is_owned() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_self_by_value_misuse.cn");
  for (const auto *needle :
       {"10:30", "11:43", "14:31", "20:16", "23:12",
        "`close` takes ownership of `b` here",
        "`close` takes `self` by value, so calling it moves its receiver",
        "write `self: &bag`", "write `self: &int32`"}) {
    expect(analyzed.diagnostics.find(needle) != std::string::npos,
           std::string("expected `") + needle + "`:\n" + analyzed.diagnostics);
  }
  expect(analyzed.error_count == 5,
         std::string("expected exactly five misuses of a `self` taken by "
                     "value:\n") +
             analyzed.diagnostics);

  const auto accepted = analyze_test_data_file("accept_self_by_value.cn");
  expect(accepted.error_count == 0,
         std::string("expected a method to use the `self` it owns:\n") +
             accepted.diagnostics);
}

/// An impl made by an item splice is ownership-checked like written code
/// (todo 23).
auto test_spliced_impl_moving_out_of_self_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_spliced_impl_moves_out_of_self.cn");
  expect_diagnostic(analyzed, "cannot move out of `self.inner`",
                    "expected the spliced impl's move out of `self` to be "
                    "rejected");
  expect(analyzed.error_count == 1,
         std::string("expected only the spliced move:\n") +
             analyzed.diagnostics);
}

/// A closure's borrow kept alive by a call result names the closure that
/// made it, and the value that keeps it (todo 34).
auto test_callback_capture_names_the_closure() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_callback_capture_origin.cn");
  expect_diagnostic(analyzed,
                    "cannot borrow `other` while the closure `f` is still in "
                    "use",
                    "expected the conflict to name the closure `f`");
  expect_diagnostic(analyzed, "and `r` keeps that borrow",
                    "expected the label to name `r` as what keeps the borrow");
  expect(analyzed.error_count == 1,
         std::string("expected only the closure conflict:\n") +
             analyzed.diagnostics);
}

auto test_overlapping_owned_binding_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_overlapping_owned_binding.cn");
  expect_diagnostic(analyzed, "cannot move `r` out of the matched value",
                    "expected a non-`copy` binding under an alias to be "
                    "rejected");
  expect(analyzed.error_count == 1,
         std::string("expected an alias of the whole value to own it, and "
                     "only `r` to be rejected:\n") +
             analyzed.diagnostics);
}

// The names below a `&` pattern do not own what the reference points at, so
// they cannot be moved or changed; an owned part beside one moves as usual.
auto test_reference_pattern_names_only_read() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_reference_pattern_move_or_change.cn");
  expect_diagnostic(analyzed, "cannot move out of `xs`",
                    "expected a move of a name below `&` to be rejected");
  expect_diagnostic(analyzed,
                    "this value is behind a reference, which does not own it",
                    "expected the label not to name a compiler-made local");
  expect_diagnostic(analyzed,
                    "cannot call `push` on `ys` — it is bound by a `&` pattern",
                    "expected a change to a name below `&` to be rejected");
  expect(analyzed.error_count == 2,
         std::string("expected only the move and the change to be rejected:\n") +
             analyzed.diagnostics);
}

auto test_reuse_after_move_capture_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_reuse_after_move_capture.cn");
  expect(analyzed.error_count > 0,
         "expected reusing a name after `move [...]` captured it to be "
         "rejected");
  expect_diagnostic(analyzed, "use of moved value `name`",
                    "expected a use-after-move diagnostic naming `name`");
}

auto test_reuse_after_plain_value_capture_is_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_reuse_after_plain_value_capture.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a bare capture-list entry without `move` to "
                     "leave the binding usable:\n") +
             analyzed.diagnostics);
}

auto test_reuse_after_for_x_in_ref_is_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_reuse_after_for_x_in_ref.cn");
  expect(analyzed.error_count == 0,
         std::string("expected `for x in &xs` not to move `xs`:\n") +
             analyzed.diagnostics);
}

auto test_generic_lambda_moving_capture_twice_is_explained() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_generic_lambda_moves_capture_twice.cn");
  expect_diagnostic(analyzed, "each use of `f` makes a closure that moves `s`",
                    "expected two copies of a generic lambda that each move "
                    "a capture to be explained in terms of the copies");
  expect(analyzed.diagnostics.find("use of moved value") == std::string::npos,
         std::string("expected no plain use-after-move report as well:\n") +
             analyzed.diagnostics);
  // The labels point at both uses of `f`: the copy that took `s` first and
  // the one that needs it again.
  expect_diagnostic(analyzed,
                    "this use of `f` makes one closure, which takes `s`",
                    "expected a label at the use whose copy took `s` first");
  expect_diagnostic(analyzed, "this use makes another, which needs `s` too",
                    "expected a label at the use whose copy needs `s` again");
}

auto test_generic_lambda_copies_share_capture_borrows() -> void {
  const auto accepted =
      analyze_test_data_file("accept_generic_lambda_mut_capture_used_twice.cn");
  expect(accepted.error_count == 0,
         std::string("expected the copies of a generic lambda to hold one "
                     "`&mut` capture between them:\n") +
             accepted.diagnostics);
  const auto rejected = analyze_test_data_file(
      "reject_generic_lambda_mut_capture_read_between_uses.cn");
  expect_diagnostic(rejected, "cannot use `total` while",
                    "expected a later copy of a generic lambda to keep its "
                    "`&mut` capture borrowed");
}

auto test_implicit_capture_borrows() -> void {
  const auto rejected =
      analyze_test_data_file("reject_implicit_capture_borrows.cn");
  expect_diagnostic(rejected,
                    "cannot move `ys` while the closure `f` is still in use",
                    "expected moving a value a live closure borrows to be "
                    "rejected");
  expect_diagnostic(rejected,
                    "a closure that is not `move` borrows each value it "
                    "uses",
                    "expected the note to explain the implicit borrow");
  expect_diagnostic(rejected, "`ws` borrowed as mutable here",
                    "expected pushing onto a value a live closure reads to be "
                    "rejected");
  for (const auto *line :
       {"cannot assign to `n` while the closure `f` is still in use",
        "cannot assign to `i` while the closure `fs` is still in use",
        "cannot borrow `t` while the closure `f` is still in use",
        "cannot move `words` out of the closure"}) {
    expect_diagnostic(rejected, line,
                      "expected a value of any type a closure uses to be "
                      "borrowed, and one a nested closure takes to stay");
  }
  expect(rejected.error_count == 6,
         std::string("expected one error per function:\n") +
             rejected.diagnostics);
  const auto accepted =
      analyze_test_data_file("accept_implicit_capture_borrows.cn");
  expect(accepted.error_count == 0,
         std::string("expected `move`, a finished borrow, and a mutable "
                     "borrow to be accepted:\n") +
             accepted.diagnostics);
}

auto test_move_out_of_capture_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_move_out_of_capture.cn");
  for (const auto *place :
       {"bare", "implicit", "moved", "generic", "h.items"}) {
    expect_diagnostic(analyzed,
                      std::format("cannot move `{}` out of the closure", place),
                      std::format("expected moving the capture `{}` out of "
                                  "a closure body to be rejected",
                                  place));
  }
  expect(analyzed.error_count == 5,
         std::string("expected one error per moved capture, and one for both "
                     "copies of the generic lambda:\n") +
             analyzed.diagnostics);
}

auto test_reads_of_captures_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_reads_of_captures.cn");
  expect(analyzed.error_count == 0,
         std::string("expected reading or borrowing a capture to be "
                     "accepted:\n") +
             analyzed.diagnostics);
}

auto test_move_in_loop_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_move_in_loop.cn");
  expect_diagnostic(analyzed, "use of moved value `xs`",
                    "expected the second iteration's move of `xs` to be a "
                    "use after move");
}

auto test_move_in_one_branch_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_move_in_one_branch.cn");
  expect_diagnostic(analyzed, "use of moved value `xs`",
                    "expected a use after a move on one path to be rejected");
}

auto test_repeated_autoref_calls_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_repeated_autoref_calls.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a bare argument to a `&` parameter to be lent, "
                     "not moved:\n") +
             analyzed.diagnostics);
}

auto test_repeated_autoref_function_value_calls_are_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_repeated_autoref_function_value_calls.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a bare argument to a `&` parameter of a "
                     "function value to be lent, not moved:\n") +
             analyzed.diagnostics);
}

auto test_autoref_aliasing_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_autoref_aliasing.cn");
  expect_diagnostic(
      analyzed, "cannot borrow `xs` as mutable and immutable at the same time",
      "expected two implicit borrows of `xs` in one call to conflict");
}

// ==========================================================================
//  Every access to a borrowed value is checked, not just new borrows: a
//  write, a replacement, a move, or (under a `mut` view) a read.
// ==========================================================================

auto test_assign_while_view_live_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_assign_while_view_live.cn");
  expect_diagnostic(analyzed,
                    "cannot assign to `xs` while the view `s` of `xs` is "
                    "still in use",
                    "expected an element write under a live view to conflict");
}

auto test_replace_while_view_live_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_replace_while_view_live.cn");
  expect_diagnostic(analyzed,
                    "cannot assign to `xs` while the view `s` of `xs` is "
                    "still in use",
                    "expected replacing a viewed collection to conflict");
}

auto test_move_while_view_live_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_move_while_view_live.cn");
  expect_diagnostic(analyzed,
                    "cannot move `xs` while the view `s` of `xs` is still in "
                    "use",
                    "expected moving a viewed collection to conflict");
}

auto test_read_under_mut_view_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_read_under_mut_view.cn");
  expect_diagnostic(analyzed,
                    "cannot use `xs` while the view `m` of `xs` is still in "
                    "use",
                    "expected a direct read under a live `mut` view to "
                    "conflict");
}

auto test_assign_while_capture_live_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_assign_while_capture_live.cn");
  expect_diagnostic(analyzed,
                    "cannot assign to `n` while the closure `c` is still in "
                    "use",
                    "expected assigning a variable a live closure borrows to "
                    "conflict");
}

auto test_assign_while_bare_capture_live_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_assign_while_bare_capture_live.cn");
  expect_diagnostic(analyzed,
                    "cannot assign to `n` while the closure `c` is still in "
                    "use",
                    "expected a bare name in a capture list to borrow a "
                    "`copy` value");
  expect(analyzed.error_count == 1,
         std::string("expected the `move` capture to borrow nothing:\n") +
             analyzed.diagnostics);
}

// ==========================================================================
//  Loan lifetimes follow control flow: loops, branches, expression-valued
//  `if`/`match`, destructuring, `if let`, and returned references.
// ==========================================================================

auto test_view_assigned_in_branch_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_view_assigned_in_branch.cn");
  expect_diagnostic(analyzed, "cannot borrow `xs` while the view `s` of `xs`",
                    "expected a view re-pointed inside an `if` to stay live "
                    "after it");
}

auto test_loop_carried_view_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_loop_carried_view.cn");
  expect_diagnostic(analyzed, "cannot borrow `xs` while the view `s` of `xs`",
                    "expected a view read on the next iteration to be live "
                    "across the loop's back edge");
}

auto test_view_dead_before_reassign_in_loop_is_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_view_dead_before_reassign_in_loop.cn");
  expect(analyzed.error_count == 0,
         std::string("expected a view overwritten before its next read to be "
                     "dead:\n") +
             analyzed.diagnostics);
}

auto test_view_from_if_expr_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_view_from_if_expr.cn");
  expect_diagnostic(analyzed, "cannot borrow `xs` while the view `s` of `xs`",
                    "expected an `if` expression's view to borrow `xs`");
}

auto test_view_from_match_expr_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_view_from_match_expr.cn");
  expect_diagnostic(analyzed, "cannot borrow `xs` while the view `s` of `xs`",
                    "expected a `match` expression's view to borrow `xs`");
}

auto test_view_in_tuple_pattern_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_view_in_tuple_pattern.cn");
  expect_diagnostic(analyzed, "cannot borrow `xs` while the view `a` of `xs`",
                    "expected a destructured view to borrow `xs`");
}

auto test_view_in_if_let_is_rejected() -> void {
  const auto analyzed = analyze_test_data_file("reject_view_in_if_let.cn");
  expect_diagnostic(analyzed,
                    "cannot borrow `xs` while `o`, which borrows `xs`,",
                    "expected an option holding a view to borrow `xs`");
}

auto test_returned_reference_is_tracked() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_returned_reference_kept_live.cn");
  expect_diagnostic(analyzed,
                    "cannot borrow `x` while the reference `r` to `x` is still "
                    "in use",
                    "expected a returned `&int32` to keep `x` borrowed");
}

// ==========================================================================
//  Dangling borrows: a borrow outliving the local it borrows.
// ==========================================================================

auto test_return_view_of_local_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_return_view_of_local.cn");
  expect_diagnostic(analyzed, "cannot return a borrow of the local `xs`",
                    "expected returning a view of a local to be rejected");
}

auto test_return_borrowing_closure_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_return_borrowing_closure.cn");
  expect_diagnostic(analyzed, "cannot return a closure that borrows `total`",
                    "expected returning a closure over a local to be "
                    "rejected");
}

auto test_view_outliving_source_scope_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_view_outlives_source_scope.cn");
  expect_diagnostic(analyzed, "`xs` does not live long enough",
                    "expected a view outliving its source's block to be "
                    "rejected");
}

auto test_return_view_of_parameter_is_accepted() -> void {
  const auto analyzed =
      analyze_test_data_file("accept_return_view_of_parameter.cn");
  expect(analyzed.error_count == 0,
         std::string("expected views of borrowed parameters and of `self` to "
                     "be returnable:\n") +
             analyzed.diagnostics);
}

} // namespace

auto test_deref_borrow_outliving_handle_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_deref_borrow_outlived.cn");
  expect_diagnostic(analyzed, "cannot return a borrow of the local `h`",
                    "expected `return &h.x` through `deref` to be rejected");
  expect_diagnostic(analyzed,
                    "cannot move `h` while the reference `r` to `h` is still "
                    "in use",
                    "expected a method result reached through `deref` to "
                    "keep the handle borrowed");
}

auto test_shared_borrow_outliving_handle_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_shared_borrow_outlived.cn");
  expect_diagnostic(analyzed, "cannot return a borrow of the local `h`",
                    "expected `return &h.x` through a `shared` handle to be "
                    "rejected");
  expect_diagnostic(analyzed,
                    "cannot move `h` while the reference `r` to `h` is still "
                    "in use",
                    "expected a borrow through a `shared` handle to keep the "
                    "handle borrowed");
  expect_diagnostic(analyzed, "cannot move out of `h.items`",
                    "expected a move out of a `shared` value to be rejected");
}

auto test_move_out_through_deref_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_move_out_through_deref.cn");
  expect_diagnostic(analyzed, "cannot move out of `h.items`",
                    "expected a move out of a field reached through `deref` "
                    "to be rejected");
  expect_diagnostic(analyzed, "reached through `handle`'s `deref()`",
                    "expected the label to name the `deref` it went through");
}

auto test_move_out_of_deref_operator_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_move_out_of_deref_operator.cn");
  expect_diagnostic(analyzed, "cannot move out of `*h`",
                    "expected a move out of `*h` on a `deref` handle to be "
                    "rejected");
  expect_diagnostic(analyzed, "reached through `handle`'s `deref()`",
                    "expected the label to name the `deref` it went through");
}

auto test_borrow_stored_through_shared_handle_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_borrow_stored_through_shared_handle.cn");
  expect(analyzed.error_count == 1,
         "expected one error for the borrow stored in the mutex:\n" +
             analyzed.diagnostics);
  for (const auto *part :
       {"cannot store a borrow of `t` in a mutex made before it",
        "`t` is borrowed here", "the mutex is made here",
        "`t` is declared here, after it",
        "it may hold borrows only of values declared before it is made",
        "declare `t` before the mutex, or store an owned value instead"}) {
    expect_diagnostic(analyzed, part,
                      "expected the error to say what a mutex may hold");
  }
}

/// Every way to store a borrow of a later value in a lock, channel or watch.
auto test_late_borrows_in_shared_cells_are_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_late_borrow_in_shared_cell.cn");
  expect(analyzed.error_count == 30,
         "expected one error for each function:\n" + analyzed.diagnostics);
  for (const auto *error : {
           "cannot store a borrow of `guard_assign` in a mutex made before it",
           "cannot store a borrow of `guard_field` in a mutex made before it",
           "cannot store a borrow of `guard_push` in a mutex made before it",
           "cannot store a borrow of `try_lock` in a mutex made before it",
           "cannot store a borrow of `rwlock_set` in an rwlock made before it",
           "cannot store a borrow of `rwlock_assign` in an rwlock made before it",
           "cannot store a borrow of `shared_mutex` in a mutex made before it",
           "cannot store a borrow of `watch_set` in a watch made before it",
           "cannot store a borrow of `channel_send` in a channel made before it",
           "cannot store a borrow of `cloned_sender` in a channel made before it",
           "cannot store a borrow of `spawned_task` in a channel made before it",
           "cannot store a borrow of `spawned_call` in a channel made before it",
           "cannot store a borrow of `in_generator` in a watch made before it",
           "cannot store a borrow of `in_function` in a mutex made before it",
           "cannot store a borrow of `in_generic` in a watch made before it",
           "cannot store a borrow of `in_unannotated` in a watch made before it",
           "cannot store a borrow of `in_impl` in a watch made before it",
           "cannot store a borrow of `in_bound` in a watch made before it",
           "cannot store a borrow of `in_bound_clone` in a mutex made before it",
           "cannot store a borrow of `in_some` in a watch made before it",
           "cannot store a borrow of `in_closure` in a watch made before it",
           "cannot store a borrow of `in_function_value` in a watch made before it",
           "cannot store a borrow of `returned_guard` in a mutex made before it",
           "cannot store a borrow of `made_by_function` in a watch made before it",
           "cannot store a borrow of `in_field` in a watch made before it",
           "cannot store a borrow of `one_argument` in a watch made before it",
           "cannot store a borrow of `in_element` in a mutex made before it",
           "cannot store a borrow of `in_nested` in a mutex made before it",
           "cannot store a borrow of `in_text` in a watch made before it",
           "cannot store a borrow of a temporary value in a watch made before it",
       }) {
    expect_diagnostic(analyzed, error,
                      "expected the borrow of a later value to be rejected");
  }
}

/// What one handle stores is held by every other, so the borrowed value may
/// not change, move or end while any of them is used.
auto test_borrows_kept_by_shared_cells_are_tracked() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_borrow_kept_by_shared_cell.cn");
  expect(analyzed.error_count == 9,
         "expected one error for each function:\n" + analyzed.diagnostics);
  for (const auto *error : {
           "cannot assign to `changed` while `r`, which borrows `changed`, is still in use",
           "cannot move `moved` while `r`, which borrows `moved`, is still in use",
           "cannot assign to `read_out` while `h`, which borrows `read_out`, is still in use",
           "cannot move `returned` while `r`, which borrows `returned`, is still in use",
           "`turn` does not live long enough",
           "cannot store a borrow of the local `of_parameter` through parameter `m`",
           "the closure stores a borrow from its parameter `given` in the captured `w`",
           "`same_argument` does not live long enough",
           "cannot store a borrow of the local `of_bound` through parameter `s`",
       }) {
    expect_diagnostic(analyzed, error,
                      "expected the stored borrow to be followed");
  }
}

auto test_task_block_write_to_capture_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_task_block_writes_capture.cn");
  expect(analyzed.error_count == 1,
         "expected one error for the write to a lent capture:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "cannot assign to `n` inside a task block",
                    "expected an `async:` block's write to a lent capture to "
                    "be rejected");
}

auto test_task_block_moved_capture_use_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_task_block_moved_capture_used.cn");
  expect(analyzed.error_count == 1,
         "expected one error for the use after the move into the task:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "use of moved value `xs`",
                    "expected a capture the task consumed to count as moved");
}

auto test_crew_task_block_borrow_then_mut_is_rejected() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_crew_task_block_borrow_then_mut.cn");
  expect(analyzed.error_count == 1,
         "expected one error for the conflicting borrow:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed,
                    "cannot borrow `xs` while a task spawned into this crew "
                    "is still running",
                    "expected a crew task block's loan of `xs` to last until "
                    "the crew closes");
}

auto test_task_block_borrows_are_accepted() -> void {
  const auto analyzed = analyze_test_data_file("accept_task_block_borrows.cn");
  expect(analyzed.error_count == 0,
         "expected task blocks that read, move and write through `&mut` "
         "captures to be accepted:\n" +
             analyzed.diagnostics);
}

// ==========================================================================
//  `t.get()` and `c.errors()` borrow the results the tasks keep (ch. 28).
// ==========================================================================

auto test_task_result_borrows_are_checked() -> void {
  const auto escaped = analyze_test_data_file("reject_crew_errors_escape.cn");
  expect(escaped.error_count == 1,
         "expected one error for errors used after the crew:\n" +
             escaped.diagnostics);
  expect_diagnostic(escaped,
                    "the errors `c.errors()` gives are used after the crew `c` "
                    "ends",
                    "expected the list from `errors()` to borrow the crew");
  const auto moved = analyze_test_data_file("reject_task_get_outlives_task.cn");
  expect_diagnostic(moved,
                    "cannot move `t` while the reference `xs` to `t` is still "
                    "in use",
                    "expected `get()` to borrow its task");
  const auto awaited = analyze_test_data_file("reject_task_get_then_await.cn");
  expect_diagnostic(awaited,
                    "cannot move `t` while the reference `xs` to `t` is still "
                    "in use",
                    "expected `await` to conflict with a live `get()` borrow");
  const auto returned = analyze_test_data_file("reject_task_get_returned.cn");
  expect_diagnostic(returned, "cannot return a borrow of the local `t`",
                    "expected a `get()` borrow of a local task not to escape");
  const auto handle =
      analyze_test_data_file("reject_crew_handle_result_borrow.cn");
  expect_diagnostic(handle,
                    "cannot borrow `xs` while `t`, which borrows `xs`, is "
                    "still in use",
                    "expected a crew's handle to hold what its result borrows");
  const auto twice = analyze_test_data_file("accept_task_get_twice.cn");
  expect(twice.error_count == 0,
         "expected two live `get()` borrows, then a move, to be accepted:\n" +
             twice.diagnostics);
}

// ==========================================================================
//  A return point of an existential result converts to the joined type.
// ==========================================================================

auto test_existential_return_read_through_is_checked() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_existential_return_moves_out_of_borrow.cn");
  expect(analyzed.error_count == 1,
         "expected one error for the move out of `*p`:\n" +
             analyzed.diagnostics);
  expect_diagnostic(analyzed, "cannot move out of `*p`",
                    "expected the read through `p` at the existential "
                    "`return` to be recorded and checked as a move");
}

// ==========================================================================
//  Templates are checked once (adapter-removal stage S7): each construct a
//  template builds through reports its ownership error at the template,
//  once, although the program has two instances that are `copy`.
// ==========================================================================

auto occurrences(std::string_view text, std::string_view needle)
    -> std::size_t {
  auto count = std::size_t{0};
  for (auto at = text.find(needle); at != std::string_view::npos;
       at = text.find(needle, at + needle.size())) {
    ++count;
  }
  return count;
}

auto expect_once_at_template(std::string_view file, std::string_view needle,
                             std::string_view what) -> void {
  const auto analyzed = analyze_test_data_file(file);
  expect_diagnostic(analyzed, needle,
                    std::format("expected {} to be rejected at the template",
                                what));
  expect(analyzed.error_count == 1 && occurrences(analyzed.diagnostics,
                                                  needle) == 1,
         std::format("expected {} to be reported once:\n{}", what,
                     analyzed.diagnostics));
}

auto test_template_moves_lent_value() -> void {
  constexpr auto k_file = "reject_template_moves_lent_value.cn";
  expect_once_at_template(k_file, "cannot move `x` while it is borrowed",
                          "`sum(&x, x)` moving the lent `x`");
  // The help names the missing `copy` bound, not a local, which would move
  // `x` just the same.
  const auto analyzed = analyze_test_data_file(k_file);
  expect_diagnostic(analyzed, "add `copy` to the bounds of `T`",
                    "expected the help to name the missing `copy` bound");
}

// A generic function's result of type `C.output` may be a view of its `&C`.
// What a caller may do afterwards depends on the type the call solves it to.
auto test_projection_result_judged_by_solved_type() -> void {
  const auto accepted =
      analyze_test_data_file("accept_projection_result_holds_no_borrow.cn");
  expect(accepted.error_count == 0,
         "expected a result solved to a type that holds no borrow of the "
         "argument to leave the argument free:\n" +
             accepted.diagnostics);
  const auto rejected =
      analyze_test_data_file("reject_projection_result_keeps_borrow.cn");
  expect(rejected.error_count == 4,
         "expected each result that may be a view of the argument, or be made "
         "from a borrow of it, to keep it borrowed:\n" +
             rejected.diagnostics);
  for (const auto *moved : {"`w`", "`v`", "`xs`", "`ys`"}) {
    expect_diagnostic(rejected, std::format("cannot move {}", moved),
                      std::format("expected {} to stay borrowed", moved));
  }
}

// A function checked per instance is also checked at a generic caller's own
// type parameters, so the caller's ownership is checked once, called or not.
auto test_generic_caller_of_function_checked_per_instance() -> void {
  const auto accepted = analyze_test_data_file(
      "accept_calls_of_functions_checked_per_instance.cn");
  expect(accepted.error_count == 0,
         "expected calls that lend, or give once, to be accepted:\n" +
             accepted.diagnostics);
  const auto rejected = analyze_test_data_file(
      "reject_calls_of_functions_checked_per_instance.cn");
  expect(rejected.error_count == 3,
         "expected each mistake in an uncalled generic function to be "
         "reported:\n" +
             rejected.diagnostics);
  for (const auto *wrong : {"use of moved value `s`", "use of moved value `t`",
                            "cannot move `xs`"}) {
    expect_diagnostic(rejected, wrong, wrong);
  }
}

auto test_store_of_local_through_reference() -> void {
  const auto analyzed =
      analyze_test_data_file("reject_store_of_local_through_reference.cn");
  for (const auto *local : {"n", "m", "k"}) {
    expect_diagnostic(
        analyzed,
        std::format("cannot store a borrow of the local `{}` through parameter "
                    "`out`",
                    local),
        "expected what a local reference points at to keep its borrows");
  }
  expect(analyzed.error_count == 3,
         "expected one error for each function:\n" + analyzed.diagnostics);
}

auto test_template_guard_deref_moves_value() -> void {
  expect_once_at_template("reject_template_guard_deref_moves_value.cn",
                          "use of moved value `v`",
                          "`*guard = v` moving `v` twice");
}

auto test_template_interpolation_while_mut_borrowed() -> void {
  expect_once_at_template(
      "reject_template_interpolation_while_mut_borrowed.cn",
      "cannot borrow `y`",
      "`\"{y}\"` with `T: show` lending `y` while `&mut y` is live");
}

auto test_template_static_if_copy_narrowing() -> void {
  expect_once_at_template("reject_template_static_if_copy_narrowing.cn",
                          "use of moved value `x`",
                          "the `else` arm of `static if implements[T, "
                          "copy]()` reading `x` after a move");
  const auto accepted =
      analyze_test_data_file("accept_template_static_if_copy_narrowing.cn");
  expect(accepted.error_count == 0,
         "expected `static if implements[T, copy]()` to let its arm read "
         "`x` twice:\n" +
             accepted.diagnostics);
}

// A `T` bounded by `copy` holds no `&mut`, so a call through a bound that
// takes one cannot store a borrow in it (`*held += step` through `deref_mut`).
auto test_template_copy_param_holds_no_mut_borrow() -> void {
  const auto accepted = analyze_test_data_file(
      "accept_template_copy_param_holds_no_mut_borrow.cn");
  expect(accepted.error_count == 0,
         "expected a `copy` type parameter to hold no borrow after `*held += "
         "step`:\n" +
             accepted.diagnostics);
}

// An implicit generic's ownership is checked per instance: no `copy` bound
// is inferred (chapter 4), so its template builds but only its instances are
// reported (`function::ownership_per_instance`).
auto test_implicit_generic_checked_per_instance() -> void {
  const auto accepted = analyze_test_data_file(
      "accept_implicit_generic_checked_per_instance.cn");
  expect(accepted.error_count == 0,
         "expected an implicit generic to be checked per instance, not as "
         "its template:\n" +
             accepted.diagnostics);
  expect_once_at_template("reject_implicit_generic_instance_moves_twice.cn",
                          "use of moved value `x`",
                          "the `list[int32]` instance of `dup` moving `x`");
}

auto main() -> int {
  try {
    test_stored_borrow_is_accepted();
    test_program_override_moves_in_the_library();
    test_borrow_stored_through_parameter();
    test_callee_stores_are_checked();
    test_unchecked_invariant_is_named();
  test_call_results_follow_summaries();
    test_yields_and_spawns_are_checked();
    test_escaping_closure_moves_its_captures();
    test_error_in_an_instance_names_its_calls();
    test_assign_while_reference_live_is_rejected();
    test_assign_while_aggregate_holds_reference_is_rejected();
    test_returning_a_borrow_of_a_local_is_rejected();
    test_returning_a_laundered_borrow_of_a_local_is_rejected();
    test_generic_method_result_not_tied_to_receiver_is_accepted();
    test_bound_consuming_call_twice_is_rejected();
    test_bound_consuming_call_then_use_is_rejected();
    test_own_into_iterator_borrows_its_receiver();
    test_bound_mut_call_while_shared_borrow_live_is_rejected();
    test_bound_shared_call_while_mut_borrow_live_is_rejected();
    test_bound_mut_call_on_let_is_rejected();
    test_bound_receiver_calls_are_accepted();
    test_category_bound_result_carries_no_borrow();
    test_returning_a_borrow_through_an_implicit_generic_is_rejected();
    test_returning_a_receiver_borrow_through_a_type_param_is_rejected();
    test_returning_a_reference_to_a_member_is_accepted();
    test_mutating_while_member_reference_live_is_rejected();
    test_copying_a_mut_reference_moves_it();
    test_operator_borrows_both_operands();
    test_two_mutable_borrows_in_one_call_are_rejected();
    test_mutable_and_shared_borrow_in_one_call_are_rejected();
    test_borrowing_as_a_call_argument_is_accepted();
    test_many_shared_borrows_in_one_call_are_accepted();
    test_sequential_borrows_are_accepted();
    test_borrows_in_different_nested_calls_are_accepted();
    test_mutable_slice_view_is_accepted();
    test_mut_borrow_across_nested_call_is_rejected();
    test_two_mut_borrows_across_nested_call_are_rejected();
    test_two_mut_borrows_in_crew_tasks_are_rejected();
    test_named_tasks_keep_their_borrows_is_rejected();
    test_suspended_frames_keep_argument_borrows();
    test_reading_while_crew_task_holds_mut_is_rejected();
    test_crew_shared_reads_and_disjoint_mut_are_accepted();
    test_shared_borrows_across_nested_call_are_accepted();
    test_receiver_mut_with_shared_arg_is_rejected();
    test_two_phase_receiver_is_accepted();
    test_static_writes_are_rejected();
    test_static_reads_and_copies_are_accepted();
    test_let_writes_are_rejected();
    test_let_writes_through_references_are_accepted();
    test_shared_reference_writes_are_rejected();
    test_raw_pointer_writes_are_rejected();
    test_parameter_changes_are_accepted();
    test_pattern_binding_writes_are_rejected();
    test_existential_return_read_through_is_checked();
    test_template_moves_lent_value();
    test_projection_result_judged_by_solved_type();
    test_generic_caller_of_function_checked_per_instance();
    test_store_of_local_through_reference();
    test_template_guard_deref_moves_value();
    test_template_interpolation_while_mut_borrowed();
    test_template_static_if_copy_narrowing();
    test_implicit_generic_checked_per_instance();
  test_template_copy_param_holds_no_mut_borrow();
    test_pattern_binding_changes_are_accepted();
    test_two_phase_receiver_with_nested_mut_is_rejected();
    test_mut_view_across_mutation_is_rejected();
    test_two_mut_views_are_rejected();
    test_mut_view_with_shared_borrow_is_rejected();
    test_returned_view_is_tracked();
    test_view_stored_in_struct_is_tracked();
    test_two_shared_views_are_accepted();
    test_view_dead_at_last_use_is_accepted();
    test_view_of_other_variable_is_accepted();
    test_slice_arg_with_live_view_is_rejected();
    test_slice_args_in_interpolation_are_rejected();
    test_slice_arg_after_view_use_is_accepted();
    test_two_mut_capture_closures_are_rejected();
    test_by_value_capture_is_not_a_borrow();
    test_shared_capture_closures_are_accepted();
    test_owned_return_keeps_args_free_is_accepted();
    test_for_over_ref_borrow_is_accepted();
    test_mutation_during_ref_for_loop_is_rejected();
    test_reuse_after_by_value_ufcs_call_is_rejected();
    test_reuse_after_into_iter_is_rejected();
    test_mut_self_call_on_consuming_call_is_accepted();
    test_repeated_self_method_calls_are_accepted();
    test_repeated_borrowing_ufcs_calls_are_accepted();
    test_repeated_iter_values_chains_are_accepted();
    test_copy_values_reused_are_accepted();
    test_type_param_reused_after_move_is_rejected();
    test_some_value_reused_is_rejected();
    test_copy_bound_of_other_method_is_not_used();
    test_partial_moves_are_accepted();
    test_moves_out_of_places_are_rejected();
    test_moves_out_of_written_borrows_are_rejected();
    test_views_of_mutable_views_keep_them_borrowed();
    test_generic_iterators_keep_their_source_borrowed();
    test_loops_over_a_bound_borrow_keep_it_borrowed();
    test_outlived_temporaries_are_rejected();
    test_drops_that_read_a_borrow_are_rejected();
    test_drops_after_a_borrow_ends_are_accepted();
    test_lent_string_outliving_statement_is_rejected();
    test_static_def_lent_string_is_rejected();
    test_closure_returning_borrow_of_owned_capture_is_rejected();
    test_task_keeping_borrow_of_copy_is_rejected();
    test_consuming_loop_over_borrow_is_rejected();
    test_method_moving_out_of_self_is_rejected();
    test_self_by_value_is_owned();
    test_spliced_impl_moving_out_of_self_is_rejected();
    test_callback_capture_names_the_closure();
    test_overlapping_owned_binding_is_rejected();
    test_reference_pattern_names_only_read();
    test_reuse_after_move_capture_is_rejected();
    test_reuse_after_plain_value_capture_is_accepted();
    test_reuse_after_for_x_in_ref_is_accepted();
    test_move_in_loop_is_rejected();
    test_move_in_one_branch_is_rejected();
    test_repeated_autoref_calls_are_accepted();
    test_repeated_autoref_function_value_calls_are_accepted();
    test_autoref_aliasing_is_rejected();
    test_moves_in_compile_time_lambdas_are_checked();
    test_names_of_borrowed_parts();
    test_at_does_not_copy_an_owned_element();
    test_assign_while_view_live_is_rejected();
    test_replace_while_view_live_is_rejected();
    test_move_while_view_live_is_rejected();
    test_read_under_mut_view_is_rejected();
    test_assign_while_capture_live_is_rejected();
    test_assign_while_bare_capture_live_is_rejected();
    test_view_assigned_in_branch_is_rejected();
    test_loop_carried_view_is_rejected();
    test_view_dead_before_reassign_in_loop_is_accepted();
    test_view_from_if_expr_is_rejected();
    test_view_from_match_expr_is_rejected();
    test_view_in_tuple_pattern_is_rejected();
    test_view_in_if_let_is_rejected();
    test_returned_reference_is_tracked();
    test_return_view_of_local_is_rejected();
    test_return_borrowing_closure_is_rejected();
    test_view_outliving_source_scope_is_rejected();
    test_return_view_of_parameter_is_accepted();
    test_generic_lambda_moving_capture_twice_is_explained();
    test_generic_lambda_copies_share_capture_borrows();
    test_implicit_capture_borrows();
    test_move_out_of_capture_is_rejected();
    test_reads_of_captures_are_accepted();
    test_deref_borrow_outliving_handle_is_rejected();
    test_move_out_through_deref_is_rejected();
    test_shared_borrow_outliving_handle_is_rejected();
    test_move_out_of_deref_operator_is_rejected();
    test_borrow_stored_through_shared_handle_is_rejected();
    test_late_borrows_in_shared_cells_are_rejected();
    test_borrows_kept_by_shared_cells_are_tracked();
    test_task_block_write_to_capture_is_rejected();
    test_task_block_moved_capture_use_is_rejected();
    test_crew_task_block_borrow_then_mut_is_rejected();
    test_task_block_borrows_are_accepted();
    test_task_result_borrows_are_checked();
  } catch (const std::exception &ex) {
    std::cerr << "ownership_check_test failed: unhandled exception: "
              << ex.what() << '\n';
    std::exit(1);
  }
  return 0;
}
