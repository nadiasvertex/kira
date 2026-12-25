// Exercises `emit_object_file` end to end: compile a small program, emit a
// native object file, link it against a minimal hand-written C stub for
// `cinder_codegen_panic` (standing in for `:aot_runtime.cpp`'s real
// implementation -- this test is about `emit_object_file` producing a
// linkable, runnable object, not about `aot_runtime.cpp`'s message text),
// run the resulting standalone binary as a real child process, and check
// its exit code. Same "prove it by actually running the output" spirit as
// codegen_test.cpp, one tier further down the pipeline (AOT instead of
// JIT).
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "src/comptime_vm/backend.h"
#include "src/semantic/emit.h"
#include "src/hir/link.h"
#include "src/hir/lower_core.h"
#include "src/hir/nodes.h"
#include "src/hir/storage_program.h"
#include "src/llvm_codegen/aot.h"
#include "src/llvm_codegen/codegen.h"
#include "src/llvm_codegen/storage_codegen.h"
#include "src/parser/diagnostic.h"
#include "src/parser/lexer.h"
#include "src/parser/parser.h"
#include "src/parser/source_location.h"
#include "src/semantic/analysis.h"
#include "src/semantic/type_table.h"
#include "src/testing/stdlib_fixtures.h"
#include "src/testing/test_assert.h"
#include "src/testing/test_data.h"

namespace {

// Cinder programs used by this file are stored in
// src/testdata/llvm_codegen_aot_test/.
auto read_program(std::string_view name) -> std::string {
  static const auto dir =
      cinder::testing::find_test_data_dir("llvm_codegen_aot_test");
  return cinder::testing::load_test_data_file(dir.string(), name);
}

} // namespace

namespace {

namespace fs = std::filesystem;
using cinder::testing::expect;
namespace hir = cinder::hir;
namespace lc = cinder::llvm_codegen;

auto make_temp_dir() -> fs::path {
  auto base =
      fs::temp_directory_path() /
      std::format("cinder_aot_test_{}", static_cast<unsigned>(::getpid()));
  auto ec = std::error_code{};
  fs::create_directories(base, ec);
  expect(!ec, "expected to create a temporary directory");
  return base;
}

auto write_file(const fs::path &path, std::string_view contents) -> void {
  auto out = std::ofstream(path, std::ios::binary);
  expect(static_cast<bool>(out),
         std::format("expected to open `{}` for writing", path.string()));
  out << contents;
}

auto compile_to_object(const std::string &text, const fs::path &object_path)
    -> void {
  auto sources = cinder::source_manager{};
  auto diag = cinder::diagnostic_bag{};
  const auto file_id = sources.add_file("sample.cn", text);
  expect(file_id.has_value(), "expected fixture source to register");
  const auto *file = sources.get(*file_id);

  auto lexer = cinder::lexer(file->source(), file->id(), diag);
  auto tokens = lexer.tokenize();
  auto parser = cinder::parser(std::move(tokens), file->id(), diag);
  auto ast_file = parser.parse_file();
  expect(diag.error_count() == 0, "expected fixture to parse cleanly");

  auto file_has_errors =
      std::vector<bool>(static_cast<size_t>(*file_id) + 1, false);
  const auto parsed_modules = std::vector<cinder::semantic::parsed_module>{
      cinder::semantic::parsed_module{.file_id = *file_id,
                                      .ast_file = ast_file.get()},
  };
  auto comptime = cinder::comptime_vm::vm_backend{};
  auto checked = cinder::core::check_program(parsed_modules, diag,
                                                 file_has_errors, &comptime);
  expect(diag.error_count() == 0, "expected fixture to check cleanly");

  auto lowered = cinder::testing::lower_test_program(
      parsed_modules, checked, *file_id, {{*file_id, "sample"}});
  const auto reached = hir::find_reachable_modules(*lowered.front(), lowered);
  const auto modules = std::span<const hir::hir_module *const>(reached);
  auto program = hir::prepare_storage_program(modules, checked.facts());
  expect(program.has_value(),
         program.has_value()
             ? std::string{}
             : "expected fixture to lower to the storage form: " +
                   program.error().message);
  auto compiled = lc::compile_storage_module(
      std::span<const hir::storage_module *const>((*program)->modules),
      *(*program)->env);
  expect(compiled.has_value(),
         compiled.has_value()
             ? std::string{}
             : "expected fixture to compile to an llvm::Module: " +
                   compiled.error().message);

  auto emitted =
      lc::emit_object_file(std::move(*compiled), "main", object_path.string());
  expect(emitted.has_value(), emitted.has_value()
                                  ? std::string{}
                                  : std::format("expected emit_object_file to "
                                                "succeed: {}",
                                                emitted.error().message));
}

auto build_and_run(const fs::path &dir, const std::string &cinder_source)
    -> int {
  const auto object_path = dir / "program.o";
  const auto stub_path = dir / "panic_stub.c";
  const auto output_path = dir / "program";

  compile_to_object(cinder_source, object_path);
  // `cinder_rt_alloc`/`cinder_rt_free` (`src/runtime/allocator.h`'s real
  // implementation, not linked into this hand-built test binary) back every
  // heap block a compiled program allocates (a generator's coroutine, a
  // list's elements) — `calloc`/`free` stand in here, matching this stub's
  // own "not about the real runtime's behavior, just about producing a
  // linkable, runnable object" scope.
  write_file(stub_path, "#include <stdint.h>\n"
                        "#include <stdlib.h>\n"
                        "void cinder_codegen_panic(unsigned char reason) {\n"
                        "  exit(100 + reason);\n"
                        "}\n"
                        "uint64_t *cinder_rt_alloc(uint64_t bytes) {\n"
                        "  return calloc(1, bytes);\n"
                        "}\n"
                        "uint64_t *cinder_rt_free(uint64_t *ptr, uint64_t "
                        "bytes) {\n"
                        "  (void)bytes;\n"
                        "  free(ptr);\n"
                        "  return 0;\n"
                        "}\n"
                        // Dropping a generator asks the task scheduler
                        // whether it owns the coroutine first. This stub
                        // has no scheduler, so nothing is ever scheduled.
                        "uint32_t cinder_rt_task_drop(uint64_t *task) {\n"
                        "  (void)task;\n"
                        "  return 0;\n"
                        "}\n"
                        // Then it hands the coroutine back to be freed.
                        "uint64_t *cinder_rt_task_release(uint64_t *task) {\n"
                        "  free(task);\n"
                        "  return 0;\n"
                        "}\n");

  const auto link_command =
      std::format(R"(cc "{}" "{}" -o "{}")", object_path.string(),
                  stub_path.string(), output_path.string());
  expect(std::system(link_command.c_str()) == 0,
         std::format("expected linking to succeed: `{}`", link_command));

  return std::system(output_path.string().c_str());
}

auto test_emits_links_and_runs_to_the_right_exit_code() -> void {
  auto dir = make_temp_dir();
  const auto status = build_and_run(
      dir, read_program("emits_links_and_runs_to_the_right_exit_code.cn"));
  expect(WIFEXITED(status) != 0, "expected the program to exit normally");
  expect(WEXITSTATUS(status) == 42,
         std::format("expected exit code 42, got {}", WEXITSTATUS(status)));
}

auto test_unit_returning_main_exits_zero() -> void {
  auto dir = make_temp_dir();
  const auto status =
      build_and_run(dir, read_program("unit_returning_main_exits_zero.cn"));
  expect(WIFEXITED(status) != 0, "expected the program to exit normally");
  expect(WEXITSTATUS(status) == 0,
         std::format("expected exit code 0, got {}", WEXITSTATUS(status)));
}

auto test_panic_reaches_the_process_exit_code() -> void {
  auto dir = make_temp_dir();
  const auto status = build_and_run(
      dir, read_program("panic_reaches_the_process_exit_code.cn"));
  expect(WIFEXITED(status) != 0, "expected the program to exit normally");
  // The stub maps `panic_reason` to `100 + reason`; `integer_overflow` is
  // reason 0 (src/bytecode/panic.h), so this is exit code 100.
  expect(WEXITSTATUS(status) == 100,
         std::format("expected the panic to reach the process exit code as "
                     "100, got {}",
                     WEXITSTATUS(status)));
}

auto test_packed_struct_and_narrow_array_exit_codes() -> void {
  // Closes the gap the byte-precise layout work (`runtime::layout.h`'s
  // `struct_field_offset`/`struct_layout`, the `packed` modifier) left in
  // AOT-specific coverage: everything else exercising it runs through the
  // bytecode VM or the JIT, never a real linked `cinder build` binary.
  auto dir = make_temp_dir();
  const auto status = build_and_run(
      dir, read_program("packed_struct_and_narrow_array_exit_codes.cn"));
  expect(WIFEXITED(status) != 0, "expected the program to exit normally");
  expect(WEXITSTATUS(status) == 63,
         std::format("expected 3 (packed struct field) + 10 + 50 (narrow "
                     "array elements) == 63, got {}",
                     WEXITSTATUS(status)));
}

auto test_generator_drives_a_loop_to_the_right_exit_code() -> void {
  // Closes the gap generator support leaves in AOT-specific coverage:
  // src/bytecode_compiler/compile_test.cpp and this file's own
  // codegen_test.cpp sibling exercise `generator def`/`yield`/`.next()`
  // through the bytecode VM and the in-process JIT respectively, but
  // neither runs through a real linked `cinder build` binary — a generator's
  // constructor/step-function split is a codegen-shape change AOT-specific
  // linking could plausibly break even when the JIT agrees.
  auto dir = make_temp_dir();
  const auto status = build_and_run(
      dir, read_program("generator_drives_a_loop_to_the_right_exit_code.cn"));
  expect(WIFEXITED(status) != 0, "expected the program to exit normally");
  expect(WEXITSTATUS(status) == 10,
         std::format("expected 0+1+2+3+4 == 10, got {}", WEXITSTATUS(status)));
}

auto test_for_loop_over_generator_drives_a_loop_to_the_right_exit_code()
    -> void {
  auto dir = make_temp_dir();
  const auto status = build_and_run(
      dir,
      read_program(
          "for_loop_over_generator_drives_a_loop_to_the_right_exit_code.cn"));
  expect(WIFEXITED(status) != 0, "expected the program to exit normally");
  expect(WEXITSTATUS(status) == 10,
         std::format("expected 0+1+2+3+4 == 10, got {}", WEXITSTATUS(status)));
}

// Regression for a bug found while implementing `std.fs.path`
// (`spec/std-reference.md`'s `last_sep_index`-style reverse scan): a `while`
// loop whose body's *last* statement is an `if` with no `else` that returns
// early used to crash `--compile` with "type `_` has no scalar or
// heap-value llvm_codegen representation yet". Root cause was in
// `hir::lowerer::lower_block`: a trailing `if`/`match` statement is always
// wrapped in `hir_expr_stmt` so it's treated as the block's tail value, but
// a loop body's value is never actually read, so that wrapper's type stays
// `k_unknown_type` — and `codegen::compile_stmt`'s `hir_expr_stmt` case
// used to route unconditionally through `compile_expr`, which allocates
// result storage for the wrapped expression's type unconditionally. Fixed
// by having `hir_expr_stmt` recognize an unknown-typed wrapped `if`/`match`
// and compile it through the same no-result path an ordinary
// statement-position `if`/`match` already uses. The bytecode VM never had
// this bug (it doesn't pre-allocate typed storage), so only an AOT test
// catches it.
auto test_trailing_if_without_else_in_loop_body_compiles_and_runs() -> void {
  auto dir = make_temp_dir();
  const auto status = build_and_run(
      dir, read_program(
               "trailing_if_without_else_in_loop_body_compiles_and_runs.cn"));
  expect(WIFEXITED(status) != 0, "expected the program to exit normally");
  expect(WEXITSTATUS(status) == 2,
         std::format("expected the first even number after 0 to be 2, got {}",
                     WEXITSTATUS(status)));
}

} // namespace

auto main() -> int {
  try {
    test_emits_links_and_runs_to_the_right_exit_code();
    test_unit_returning_main_exits_zero();
    test_panic_reaches_the_process_exit_code();
    test_packed_struct_and_narrow_array_exit_codes();
    test_generator_drives_a_loop_to_the_right_exit_code();
    test_for_loop_over_generator_drives_a_loop_to_the_right_exit_code();
    test_trailing_if_without_else_in_loop_body_compiles_and_runs();
  } catch (const std::exception &ex) {
    std::cerr << "aot_test failed: unhandled exception: " << ex.what() << '\n';
    std::exit(1);
  }
  return 0;
}
