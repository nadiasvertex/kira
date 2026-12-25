#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <string_view>
#include <utility>

#include <llvm/IR/Attributes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/Casting.h>

#include "src/bytecode/panic.h"
#include "src/bytecode/value.h"
#include "src/comptime_vm/backend.h"
#include "src/semantic/emit.h"
#include "src/hir/link.h"
#include "src/hir/lower_core.h"
#include "src/hir/nodes.h"
#include "src/hir/storage_program.h"
#include "src/llvm_codegen/codegen.h"
#include "src/llvm_codegen/jit_support.h"
#include "src/llvm_codegen/storage_codegen.h"
#include "src/parser/diagnostic.h"
#include "src/parser/lexer.h"
#include "src/parser/parser.h"
#include "src/parser/source_location.h"
#include "src/semantic/analysis.h"
#include "src/testing/stdlib_fixtures.h"
#include "src/testing/test_assert.h"
#include "src/testing/test_data.h"

namespace {

// Cinder programs used by this file are stored in
// src/testdata/llvm_codegen_codegen_test/.
auto read_program(std::string_view name) -> std::string {
  static const auto dir =
      cinder::testing::find_test_data_dir("llvm_codegen_codegen_test");
  return cinder::testing::load_test_data_file(dir.string(), name);
}

} // namespace

namespace {

using cinder::testing::expect;
using cinder::testing::fail;
namespace hir = cinder::hir;
namespace bc = cinder::bytecode;
namespace lc = cinder::llvm_codegen;

auto test_data_dir = cinder::testing::find_test_data_dir("codegen_test");

auto load_fixture(std::string_view filename) -> std::string {
  return cinder::testing::load_test_data_file(test_data_dir.string(), filename);
}

// Mirrors src/bytecode_compiler/compile_test.cpp's own fixture helper: these
// tests exercise the real lex -> parse -> check -> lower -> codegen -> JIT
// pipeline end to end, since that's what actually proves the lowering
// produces IR the JIT agrees with for real surface syntax.
struct checked_fixture {
  cinder::source_manager sources;
  cinder::diagnostic_bag diag{};
  cinder::testing::parsed_stdlib stdlib;
  cinder::ast::ptr<cinder::ast::file> ast_file;
  /// What was checked: the stdlib's files and the fixture's, `file_id`.
  std::vector<cinder::semantic::parsed_module> parsed;
  cinder::file_id_type file_id = 0;
  cinder::core::checked_program checked;
};

/// Fails with the rendered diagnostics when a fixture did not check cleanly,
/// rather than with a bare "expected fixture to check cleanly" that says
/// nothing about what went wrong.
auto expect_checked_cleanly(const cinder::source_manager &sources,
                            const cinder::diagnostic_bag &diag) -> void {
  if (diag.error_count() != 0) {
    std::cerr << cinder::diagnostic_renderer(sources, false).render_all(diag);
    fail("expected fixture to check cleanly");
  }
}

// The stdlib is injected alongside the fixture, exactly as the driver
// injects it: `list`, `option` and friends are ordinary Cinder types declared
// in `src/std/*.cn`, so a fixture as plain as `-> list[int32]` does not
// resolve without them. `stdlib` is held in the fixture because
// `parsed_module` borrows the ASTs it points at.
auto check_fixture(const std::string &text) -> checked_fixture {
  auto fixture = checked_fixture{};
  fixture.stdlib = cinder::testing::parse_stdlib(fixture.sources, fixture.diag);
  const auto file_id = fixture.sources.add_file("sample.cn", text);
  expect(file_id.has_value(), "expected fixture source to register");

  const auto *file = fixture.sources.get(*file_id);
  expect(file != nullptr, "expected registered fixture source");

  auto lexer = cinder::lexer(file->source(), file->id(), fixture.diag);
  auto tokens = lexer.tokenize();
  auto parser = cinder::parser(std::move(tokens), file->id(), fixture.diag);
  fixture.ast_file = parser.parse_file();
  expect(fixture.diag.error_count() == 0, "expected fixture to parse cleanly");

  auto file_has_errors =
      std::vector<bool>(static_cast<size_t>(*file_id) + 1, false);
  auto parsed_modules = fixture.stdlib.modules;
  parsed_modules.push_back(cinder::semantic::parsed_module{
      .file_id = *file_id, .ast_file = fixture.ast_file.get()});
  fixture.parsed = parsed_modules;
  fixture.file_id = *file_id;
  auto comptime = cinder::comptime_vm::vm_backend{};
  fixture.checked = cinder::core::check_program(
      parsed_modules, fixture.diag, file_has_errors, &comptime);
  expect_checked_cleanly(fixture.sources, fixture.diag);
  return fixture;
}

struct jit_fixture {
  lc::jit_module jit;
};

// Compiles the fixture together with every stdlib module it actually
// reaches: `xs.push(x)` on a `list[T]` is a real call into
// `src/std/list.cn`, so the callee has to be in the compiled set for the
// JIT to have anything to call.
/// Lowers `reachable` to the storage form and compiles it to LLVM with an
/// entry thunk per function, as the driver does. The storage program and the
/// HIR modules are kept until the test exits.
auto compile_storage(std::span<const hir::hir_module *const> reachable,
                     const cinder::core::program_facts &facts)
    -> lc::compiled_module {
  static auto keep = std::vector<std::unique_ptr<hir::storage_program>>{};
  auto program = hir::prepare_storage_program(reachable, facts);
  expect(program.has_value(),
         program.has_value()
             ? std::string{}
             : "expected fixture to lower to the storage form: " +
                   program.error().message);
  auto compiled = lc::compile_storage_module(
      std::span<const hir::storage_module *const>((*program)->modules),
      *(*program)->env, lc::storage_codegen_options{.entry_thunks = true});
  expect(compiled.has_value(),
         compiled.has_value()
             ? std::string{}
             : "expected fixture to compile to an llvm::Module: " +
                   compiled.error().message);
  keep.push_back(std::move(*program));
  return std::move(*compiled);
}

/// Compiles a checked single-file fixture, module `sample`, with every stdlib
/// module it reaches: `xs.push(x)` on a `list[T]` is a real call into
/// `src/std/list.cn`. The fixture must outlive the result.
auto compile_checked(checked_fixture &fixture) -> lc::compiled_module {
  static auto keep = std::vector<hir::ptr_vec<hir::hir_module>>{};
  auto lowered = cinder::testing::lower_test_program(
      fixture.parsed, fixture.checked, fixture.file_id,
      {{fixture.file_id, "sample"}});
  auto &modules = keep.emplace_back(std::move(lowered));
  const auto *entry_module = modules.front().get();
  const auto reachable = hir::find_reachable_modules(*entry_module, modules);
  return compile_storage(reachable, fixture.checked.facts());
}

/// A fixture checked and kept until the test exits.
auto kept_fixture(const std::string &text) -> checked_fixture & {
  static auto keep = std::vector<std::unique_ptr<checked_fixture>>{};
  keep.push_back(std::make_unique<checked_fixture>(check_fixture(text)));
  return *keep.back();
}

auto jit_fixture_for(const std::string &text) -> jit_fixture {
  auto &fixture = kept_fixture(text);
  auto jit = lc::jit_module::create(compile_checked(fixture));
  expect(jit.has_value(), "expected the compiled module to JIT successfully");
  return jit_fixture{.jit = std::move(*jit)};
}

/// Runs the zero-argument function `name` through its entry thunk and reads a
/// scalar result of `kind` (`nullopt` for `unit`) from the bytes it wrote.
auto run_jit(const lc::jit_module &jit, std::string_view name,
             std::optional<bc::numeric_kind> kind)
    -> std::expected<lc::jit_result, bc::panic_reason> {
  alignas(16) auto bytes = std::array<std::byte, 16>{};
  const auto ran =
      jit.run_storage(name, std::span<const uint64_t>{}, bytes.data());
  if (!ran.has_value()) {
    return std::unexpected(ran.error());
  }
  auto out = lc::jit_result{.has_value = kind.has_value()};
  if (!kind.has_value()) {
    return out;
  }
  const auto read = [&]<typename T>(T) {
    auto value = T{};
    std::memcpy(&value, bytes.data(), sizeof(T));
    return value;
  };
  switch (*kind) {
  case bc::numeric_kind::i8:
    out.value = bc::slot_value{int64_t{read(int8_t{})}};
    break;
  case bc::numeric_kind::i16:
    out.value = bc::slot_value{int64_t{read(int16_t{})}};
    break;
  case bc::numeric_kind::i32:
    out.value = bc::slot_value{int64_t{read(int32_t{})}};
    break;
  case bc::numeric_kind::u8:
  case bc::numeric_kind::boolean:
    out.value = bc::slot_value{uint64_t{read(uint8_t{})}};
    break;
  case bc::numeric_kind::u16:
    out.value = bc::slot_value{uint64_t{read(uint16_t{})}};
    break;
  case bc::numeric_kind::u32:
  case bc::numeric_kind::character:
    out.value = bc::slot_value{uint64_t{read(uint32_t{})}};
    break;
  case bc::numeric_kind::f32:
    out.value = bc::slot_value{static_cast<double>(read(float{}))};
    break;
  case bc::numeric_kind::f64:
    out.value = bc::slot_value{read(double{})};
    break;
  case bc::numeric_kind::i128:
  case bc::numeric_kind::u128:
    out.value = bc::slot_value{read(static_cast<unsigned __int128>(0))};
    break;
  default:
    out.value = bc::slot_value{read(uint64_t{})};
    break;
  }
  return out;
}

/// Runs the zero-argument function `name` and returns the `size` bytes of its
/// result, built at an address the test owns, which starts zeroed.
auto run_jit_bytes(const lc::jit_module &jit, std::string_view name,
                   size_t size) -> std::vector<std::byte> {
  auto bytes = std::vector<std::byte>(std::max<size_t>(size, 16));
  const auto ran =
      jit.run_storage(name, std::span<const uint64_t>{}, bytes.data());
  expect(ran.has_value(), std::format("expected {}() to succeed", name));
  return bytes;
}

/// The `T` stored at `offset` in `bytes`.
template <typename T>
auto read_at(const std::vector<std::byte> &bytes, size_t offset) -> T {
  expect(offset + sizeof(T) <= bytes.size(),
         "expected a read inside the value");
  auto out = T{};
  std::memcpy(&out, bytes.data() + offset, sizeof(T));
  return out;
}

// Mirrors src/bytecode_compiler/compile_test.cpp's own
// `compile_fixture_multi`: parses/checks/lowers several files as one
// session, then compiles the entry module (named `entry_module_name`) plus
// every module `hir::find_reachable_modules` discovers it needs.
auto jit_fixture_for_multi(
    const std::vector<std::pair<std::string, std::string>> &files,
    std::string_view entry_module_name) -> jit_fixture {
  // Kept until the test exits, with the program compiled from it.
  struct session {
    checked_fixture fixture;
    std::vector<cinder::ast::ptr<cinder::ast::file>> ast_files;
    hir::ptr_vec<hir::hir_module> modules;
  };
  static auto keep = std::vector<std::unique_ptr<session>>{};
  auto &kept = *keep.emplace_back(std::make_unique<session>());
  auto &fixture = kept.fixture;
  fixture.stdlib = cinder::testing::parse_stdlib(fixture.sources, fixture.diag);
  auto &ast_files = kept.ast_files;
  auto parsed_modules = fixture.stdlib.modules;
  auto file_ids = std::vector<cinder::file_id_type>{};

  for (const auto &[path, text] : files) {
    const auto file_id = fixture.sources.add_file(path, text);
    expect(file_id.has_value(), "expected fixture source to register");
    const auto *file = fixture.sources.get(*file_id);
    expect(file != nullptr, "expected registered fixture source");

    auto lexer = cinder::lexer(file->source(), file->id(), fixture.diag);
    auto tokens = lexer.tokenize();
    auto parser = cinder::parser(std::move(tokens), file->id(), fixture.diag);
    auto ast_file = parser.parse_file();
    expect(fixture.diag.error_count() == 0,
           "expected fixture to parse cleanly");

    file_ids.push_back(*file_id);
    ast_files.push_back(std::move(ast_file));
  }
  for (size_t i = 0; i < ast_files.size(); ++i) {
    parsed_modules.push_back(cinder::semantic::parsed_module{
        .file_id = file_ids[i], .ast_file = ast_files[i].get()});
  }

  auto file_has_errors =
      std::vector<bool>(static_cast<size_t>(file_ids.back()) + 1, false);
  auto comptime = cinder::comptime_vm::vm_backend{};
  fixture.checked = cinder::core::check_program(
      parsed_modules, fixture.diag, file_has_errors, &comptime);
  expect_checked_cleanly(fixture.sources, fixture.diag);

  // The whole program, as the driver lowers it: a file with no `module`
  // declaration is named by its path, and functor instantiations are
  // modules of their own, so a `use m[args] as db` fixture's `db.f(...)`
  // calls resolve.
  auto names = std::unordered_map<cinder::file_id_type, std::string>{};
  for (size_t i = 0; i < files.size(); ++i) {
    names.emplace(file_ids[i], files[i].first);
  }
  auto &modules = kept.modules;
  modules = cinder::testing::lower_test_program(
      parsed_modules, fixture.checked, file_ids.front(), std::move(names));

  const hir::hir_module *entry = nullptr;
  for (const auto &module : modules) {
    if (module->module_name == entry_module_name) {
      entry = module.get();
    }
  }
  expect(entry != nullptr, "expected to find the entry module by name");

  const auto reachable = hir::find_reachable_modules(*entry, modules);
  auto jit =
      lc::jit_module::create(compile_storage(reachable, fixture.checked.facts()));
  expect(jit.has_value(), "expected the compiled module to JIT successfully");
  return jit_fixture{.jit = std::move(*jit)};
}

// Counts every `llvm::CallInst` in `module` marked `musttail`
// (`llvm::CallInst::TCK_MustTail`) whose callee is named `callee_name` — the
// direct, observable signal that `function_compiler::compile_tail_call`
// (src/llvm_codegen/codegen.cpp) actually emitted the guaranteed-tail-call
// form rather than an ordinary call, per spec/specification/03-advanced/
// 39-tail-call-optimization.md's "LLVM `musttail`" section.
auto count_musttail_calls_to(llvm::Module &module, std::string_view callee_name)
    -> size_t {
  auto count = size_t{0};
  for (auto &fn : module) {
    for (auto &bb : fn) {
      for (auto &inst : bb) {
        const auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call == nullptr ||
            call->getTailCallKind() != llvm::CallInst::TCK_MustTail) {
          continue;
        }
        const auto *callee = call->getCalledFunction();
        if (callee != nullptr &&
            callee->getName() == llvm::StringRef(callee_name)) {
          ++count;
        }
      }
    }
  }
  return count;
}

auto test_self_recursive_tail_call_gets_musttail() -> void {
  auto &fixture =
      kept_fixture(read_program("self_recursive_tail_call_gets_musttail.cn"));
  auto compiled = std::optional<lc::compiled_module>{compile_checked(fixture)};

  expect(count_musttail_calls_to(*compiled->module, "count_down") == 1,
         "expected the self-recursive `return count_down(...)` to compile "
         "to exactly one `musttail` call");

  // Confirm it isn't merely present in the IR but actually correct at
  // runtime, at real depth — the same proof the VM-side test gives, for
  // the LLVM tier.
  auto jit = lc::jit_module::create(std::move(*compiled));
  expect(jit.has_value(), "expected the compiled module to JIT successfully");
  auto result = run_jit(*jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected a million-deep musttail chain not to "
                             "overflow the native stack");
  expect(result->value.i == 1'000'000,
         "expected count_down(1000000, 0) == 1000000");
}

auto test_small_integer_returns_carry_extension_attributes() -> void {
  // Apple arm64 makes the callee extend a sub-32-bit return, so a native
  // caller (the JIT harness, or C) may read the whole register. Without
  // `signext`/`zeroext`, an optimized caller saw garbage above bit 8 of an
  // `int8` result (todo item 19). The musttail self-call checks that call
  // sites carry the callee's return attributes, which LLVM requires.
  auto &fixture = kept_fixture(R"(module sample

def narrow(n: int32, acc: int8) -> int8:
    if n == 0:
        return acc
    return narrow(n - 1, acc +% 1)

def unsigned_narrow() -> uint8:
    return 200

def flag() -> bool:
    return true

def wide() -> int32:
    return 1

def main() -> int8:
    if flag():
        return narrow(200, 0) +% (unsigned_narrow() as int8) +% (wide() as int8)
    return 0
)");
  auto compiled = std::optional<lc::compiled_module>{compile_checked(fixture)};

  const auto ret_has = [&](std::string_view name,
                           llvm::Attribute::AttrKind kind) {
    const auto *fn = compiled->module->getFunction(llvm::StringRef(name));
    expect(fn != nullptr, std::format("expected function `{}`", name));
    return fn->getAttributes().hasRetAttr(kind);
  };
  expect(ret_has("narrow", llvm::Attribute::SExt),
         "expected an `int8` return to be `signext`");
  expect(ret_has("main", llvm::Attribute::SExt),
         "expected `main -> int8` to be `signext`");
  expect(ret_has("unsigned_narrow", llvm::Attribute::ZExt),
         "expected a `uint8` return to be `zeroext`");
  expect(ret_has("flag", llvm::Attribute::ZExt),
         "expected a `bool` return to be `zeroext`");
  expect(!ret_has("wide", llvm::Attribute::SExt) &&
             !ret_has("wide", llvm::Attribute::ZExt),
         "expected an `int32` return to carry no extension attribute");
  expect(count_musttail_calls_to(*compiled->module, "narrow") == 1,
         "expected `narrow`'s self-call to stay `musttail`");

  auto jit = lc::jit_module::create(std::move(*compiled));
  expect(jit.has_value(), "expected the compiled module to JIT successfully");
  auto result = run_jit(*jit, "main", bc::numeric_kind::i8);
  expect(result.has_value(), "expected `main` to run");
  // 200 +% 200 +% 1 in int8: -56 + -56 + 1 = -111.
  expect(result->value.i == -111,
         std::format("expected main() == -111, got {}", result->value.i));
}

auto test_indirect_call_through_closure_never_gets_musttail() -> void {
  // `f` is a `fn(int32) -> int32`-typed parameter — Decision 2 excludes
  // every indirect/closure call, even one in tail position, from
  // `is_tail_call` (see hir::mark_tail_calls), so codegen has no marked
  // call here to ever emit `musttail` for.
  auto &fixture = kept_fixture(
      read_program("indirect_call_through_closure_never_gets_musttail.cn"));
  auto compiled = std::optional<lc::compiled_module>{compile_checked(fixture)};

  auto musttail_count = size_t{0};
  for (auto &fn : *compiled->module) {
    for (auto &bb : fn) {
      for (auto &inst : bb) {
        const auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call != nullptr &&
            call->getTailCallKind() == llvm::CallInst::TCK_MustTail) {
          ++musttail_count;
        }
      }
    }
  }
  expect(musttail_count == 0,
         "expected a closure call through a parameter to never compile to "
         "`musttail`, even in tail position");
}

auto test_intrinsic_call_never_gets_musttail() -> void {
  auto &fixture =
      kept_fixture(read_program("intrinsic_call_never_gets_musttail.cn"));
  auto compiled = std::optional<lc::compiled_module>{compile_checked(fixture)};

  expect(count_musttail_calls_to(*compiled->module, "cinder_rt_panic") == 0,
         "expected a call to an `intrinsic def` to never compile to "
         "`musttail`, even in tail position");
}

auto test_add_compiles_and_runs() -> void {
  auto jf = jit_fixture_for(load_fixture("add.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 42, "expected 10 + 32 == 42");
}

auto test_implicit_tail_expression_is_the_return_value() -> void {
  auto jf = jit_fixture_for(load_fixture("implicit_tail_expression.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 42, "expected 21 * 2 == 42");
}

auto test_if_expression_selects_branch_value() -> void {
  auto jf = jit_fixture_for(load_fixture("if_expression.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 14, "expected abs(-7) + abs(7) == 14");
}

auto test_intrinsic_call_resolves_to_native_symbol() -> void {
  // `intrinsic def rt_stdout() -> raw_fd` has no body — the storage codegen
  // recognizes the call by name (src/intrinsics.h) and emits a call to the
  // `cinder_rt_stdout_into` C-ABI symbol (implemented in
  // `src/runtime/io.cpp`), which builds the `raw_fd` in the caller's
  // storage. JIT-resolved here via `//src/runtime:runtime`
  // (`:jit_support`'s real `deps`, not just `data`) linking `io.cpp`'s
  // `alwayslink`'d object into this test binary's own process.
  auto jf = jit_fixture_for(load_fixture("intrinsic_call.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i64);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 1, "expected main()'s rt_stdout().value to be 1");
}

auto test_int128_main_returns_both_halves() -> void {
  // A 128-bit `main` result comes back through `jit_module::run` whole: the
  // native function returns it in a register pair, and the result keeps both
  // halves rather than only the low 64 bits.
  auto jf = jit_fixture_for("module sample\n"
                            "def main() -> int128:\n"
                            "    return -18446744073709551621\n");
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i128);
  expect(result.has_value(), "expected an int128 main() to succeed");
  const auto expected = -((static_cast<__int128>(1) << 64) + 5);
  expect(static_cast<__int128>(result->value.w) == expected,
         "expected main() to return -(2^64 + 5) in both halves");
}

auto test_intrinsic_result_constructs_and_matches_through_real_syntax()
    -> void {
  // The LLVM-tier counterpart of
  // src/bytecode_compiler/compile_test.cpp's identically-named test: opens
  // a guaranteed-missing file through the real `intrinsic def rt_open` and
  // real `match @ok(fd)/@err(e)` syntax, proving the `result[raw_fd,
  // io_errno]` that `cinder_rt_open_into` builds in caller storage matches
  // through this backend's own sum-type codegen.
  auto jf = jit_fixture_for(load_fixture("intrinsic_result.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() not to panic");
  expect(result->value.i == 2,
         "expected main() to match the `@err(e)` arm for a missing file");
}

auto test_implicit_tail_match_and_if_are_the_return_value() -> void {
  // `match`/`if` used as a bare *statement*-shaped tail (no explicit
  // `return`, no assignment — as opposed to `if_expression.cn`'s `return
  // if ...`) previously lowered with `k_unknown_type` and was never
  // wrapped as a value-producing tail, so it silently returned 0/unit
  // instead of the matched/branch value (the lowering of a block's tail
  // control flow, and — for `if` only —
  // src/semantic/check.cpp's `if_stmt` case, which previously always typed
  // `unit` unlike `match_stmt`). Also exercises the case where every
  // branch diverges via `return` (`grade_returns`), which separately
  // exposed a `llvm_codegen` bug: it unconditionally loaded/stored/
  // returned a value after `compile_if`/`compile_match` already closed the
  // block with `unreachable`, tripping LLVM's verifier
  // ("Terminator found in the middle of a basic block").
  auto jf = jit_fixture_for(load_fixture("implicit_tail_match_and_if.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 111222402,
         "expected classify(true)*1e6 + classify(false)*1e3 + grade(95)*1e2 "
         "+ grade_returns(72) == 111222402");
}

auto test_unit_match_tail_call_stores_a_placeholder() -> void {
  // A `unit`-returning call in the tail position of a `match` arm compiles
  // to a `void`-returning `CreateCall`. `compile_block_as_value` used to
  // store that `void` value straight into the match's `unit` result slot,
  // which sent LLVM spinning in `getABITypeAlign` (a `void` type has no ABI
  // size) — the AOT/JIT "void-store hang". It now writes the `unit` zero
  // placeholder instead. Reaching `main`'s `return 7` at all proves the
  // module compiled without hanging.
  auto jf = jit_fixture_for(load_fixture("unit_match_tail_call.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 7,
         "expected main() to return 7 after two unit-typed match dispatches");
}

auto test_while_loop_sums_one_to_n() -> void {
  auto jf = jit_fixture_for(load_fixture("while_loop.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 55, "expected sum(1..=10) == 55");
}

auto test_recursive_call_computes_factorial() -> void {
  auto jf = jit_fixture_for(load_fixture("recursive_factorial.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 120, "expected factorial(5) == 120");
}

auto test_and_or_short_circuit_to_correct_value() -> void {
  auto jf = jit_fixture_for(load_fixture("and_or_short_circuit.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::boolean);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 1,
         "expected the combined classification to be true");
}

auto test_cast_widens_int_to_float() -> void {
  auto jf = jit_fixture_for(load_fixture("cast_int_to_float.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::f64);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.f == 21.0, "expected int32(21) as float64 == 21.0");
}

auto test_checked_add_panics_on_overflow_end_to_end() -> void {
  auto jf = jit_fixture_for(load_fixture("checked_add_overflow.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i8);
  expect(!result.has_value(), "expected int8 100+100 to overflow and panic");
  expect(result.error() == bc::panic_reason::integer_overflow,
         "expected the panic reason to be integer_overflow");
}

auto test_checked_div_panics_on_divide_by_zero() -> void {
  auto jf = jit_fixture_for(load_fixture("checked_div_by_zero.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(!result.has_value(), "expected division by zero to panic");
  expect(result.error() == bc::panic_reason::integer_divide_by_zero,
         "expected the panic reason to be integer_divide_by_zero");
}

auto test_string_literal_round_trips_through_the_heap() -> void {
  // Mirrors src/bytecode_compiler/compile_test.cpp's own str test: a `str` is
  // an inline `{len, data}` descriptor whose data points at the literal's
  // constant bytes.
  auto jf = jit_fixture_for(load_fixture("string_literal.cn"));
  const auto bytes = run_jit_bytes(jf.jit, "main", 16);
  expect(read_at<uint64_t>(bytes, 0) == 5,
         "expected \"hello\" to report length 5");
  const auto *data = reinterpret_cast<const char *>(
      static_cast<uintptr_t>(read_at<uint64_t>(bytes, 8)));
  expect(std::string_view(data, 5) == "hello",
         "expected the str's data to point at \"hello\"'s bytes");
}

auto test_sum_type_variant_with_payload_encodes_tag_and_slot() -> void {
  // Mirrors src/bytecode_compiler/compile_test.cpp's own sum type test: a
  // `u64` tag at offset 0, then the `float64` payload at offset 8.
  auto jf = jit_fixture_for(load_fixture("sum_type_variant.cn"));
  const auto bytes = run_jit_bytes(jf.jit, "main", 16);
  expect(read_at<int64_t>(bytes, 0) == 0,
         "expected @circle to encode as tag 0");
  expect(read_at<double>(bytes, 8) == 3.5,
         "expected the payload to hold 3.5 at offset 8");
}

auto test_sum_type_unit_variant_encodes_its_tag() -> void {
  auto jf = jit_fixture_for(load_fixture("sum_type_unit_variant.cn"));
  const auto bytes = run_jit_bytes(jf.jit, "main", 16);
  expect(read_at<int64_t>(bytes, 0) == 1, "expected @empty to encode as tag 1");
}

auto test_calls_another_function_in_the_same_module() -> void {
  auto jf = jit_fixture_for(load_fixture("function_calls.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 25, "expected sum_of_squares(3, 4) == 25");
}

auto test_calls_a_function_in_another_module() -> void {
  auto jf = jit_fixture_for_multi(
      {
          {"tools", read_program("calls_a_function_in_another_module_1.cn")},
          {"app", read_program("calls_a_function_in_another_module_2.cn")},
      },
      "app");
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected a call across module boundaries to run");
  expect(result->value.i == 42,
         "expected main() to return tools.double(21) == 42");
}

auto test_calls_into_a_materialized_functor_instantiation() -> void {
  // A parameterized `module audited[DB: backend]` has no runtime form of its
  // own; `use audited[postgres] as db` materializes it (clones its `def`s,
  // checks them with `DB` bound to `postgres`). `semantic::checker::
  // materialize_functor` records those clones as `functor_instance`s, and
  // lowering (exercised by `jit_fixture_for_multi`) turns
  // them into a standalone `hir_module` the cross-module dispatch here can
  // find — proving an instantiated functor doesn't just type-check but runs.
  auto jf = jit_fixture_for_multi(
      {
          {"postgres",
           read_program(
               "calls_into_a_materialized_functor_instantiation_1.cn")},
          {"app", read_program(
                      "calls_into_a_materialized_functor_instantiation_2.cn")},
      },
      "app");
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(),
         "expected a call into an instantiated functor to run");
  expect(result->value.i == 42,
         "expected db.open_and_ping to return ping(connect(...)) == 42");
}

auto test_functor_body_with_type_and_static_members() -> void {
  // Beyond `def`s, a functor body may declare `type` and `static` members.
  // `type row = DB.conn` is a projection through the module parameter (it
  // resolves to `postgres.conn` == int32 via the instantiation's import
  // alias); `static bump` is a compile-time constant inlined at its use site.
  // Both are cloned and checked per instantiation by `materialize_functor`;
  // neither lowers to its own runtime code, so the instantiated `def` that
  // uses them runs unchanged.
  auto jf = jit_fixture_for_multi(
      {
          {"postgres",
           read_program(
               "calls_into_a_materialized_functor_instantiation_1.cn")},
          {"app",
           read_program("functor_body_with_type_and_static_members_2.cn")},
      },
      "app");
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(),
         "expected a functor with type/static members to run");
  expect(result->value.i == 47,
         "expected ping(connect(...)) + bump == 40 + 2 + 5 == 47");
}

auto test_functor_body_with_impl_and_extend_members() -> void {
  // A functor body may declare a local `type` plus an `impl` of a trait and an
  // `extend` block on it. Each instantiation clones and registers those into
  // its synthetic module so they join the method table; the methods lower under
  // `widget::method` within the synthetic module (whose unique name keeps two
  // instantiations' methods distinct). A `def` calling both through a value of
  // the local type runs end-to-end.
  auto jf = jit_fixture_for_multi(
      {
          {"postgres",
           read_program("functor_body_with_impl_and_extend_members_1.cn")},
          {"app",
           read_program("functor_body_with_impl_and_extend_members_2.cn")},
      },
      "app");
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(),
         "expected a functor with impl/extend members to run");
  expect(result->value.i == 63,
         "expected hello() + doubled() == 21 + 42 == 63");
}

auto test_calls_an_associated_function_via_a_type_qualified_path() -> void {
  auto jf = jit_fixture_for_multi(
      {
          {"app",
           read_program(
               "calls_an_associated_function_via_a_type_qualified_path.cn")},
      },
      "app");
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(),
         "expected a type-qualified associated-function call to run");
  expect(result->value.i == 21,
         "expected main() to return wrapped.from(7).value == 21");
}

// Mirrors src/bytecode_compiler/compile_test.cpp's
// `test_calls_a_self_receiver_trait_default_method_across_modules` exactly,
// on the LLVM/AOT side: proves trait-default-method monomorphization
// (`semantic::check.cpp`'s `register_trait_default`) and its
// cross-module lowering (`synthesized_trait_defaults`)
// produce IR the JIT can actually run, not just bytecode the VM can — no
// existing test compiled a `self`-receiver method call through this
// backend before.
auto test_calls_a_self_receiver_trait_default_method_across_modules() -> void {
  auto jf = jit_fixture_for_multi(
      {
          {"lib", read_program("calls_a_self_receiver_trait_default_method_"
                               "across_modules_1.cn")},
          {"app", read_program("calls_a_self_receiver_trait_default_method_"
                               "across_modules_2.cn")},
      },
      "app");
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(),
         "expected a cross-module trait-default method call to run");
  expect(result->value.i == 42,
         "expected main() to return lib.make(41).bump() == 42");
}

auto test_tuple_construction_and_projection() -> void {
  auto jf = jit_fixture_for(load_fixture("tuple_construction.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 42,
         "expected the tuple's three elements to sum to 42");
}

auto test_struct_literal_and_field_access() -> void {
  auto jf = jit_fixture_for(load_fixture("struct_field_access.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 42, "expected 18 + 24 == 42 via field access");
}

auto test_fixed_array_construction_and_indexing() -> void {
  auto jf = jit_fixture_for(load_fixture("fixed_array_indexing.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 30, "expected a[2] == 30");
}

auto test_packed_struct_field_access() -> void {
  auto jf = jit_fixture_for(load_fixture("packed_struct_layout.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i64);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 7'003'042,
         "expected combine(7, 3, 42) == 7003042 via a packed struct");
}

auto test_padded_struct_field_access() -> void {
  auto jf = jit_fixture_for(load_fixture("padded_struct_layout.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i64);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 7'003'042,
         "expected combine(7, 3, 42) == 7003042 via a default-padded struct");
}

auto test_packed_struct_has_no_padding_in_memory() -> void {
  // Mirrors src/bytecode_compiler/compile_test.cpp's own test exactly —
  // `combine()` above only proves field *values* round-trip correctly,
  // which a padded layout would do identically. This reads the JIT's own
  // constructed struct's raw bytes directly, proving `packed`
  // actually removes alignment padding in the LLVM-compiled tier too, not
  // just the bytecode VM.
  auto jf = jit_fixture_for(load_fixture("packed_struct_layout.cn"));
  const auto raw = run_jit_bytes(jf.jit, "make_fixed", 16);
  const auto *bytes = reinterpret_cast<const uint8_t *>(raw.data());
  // packed: magic@0 (2 bytes, LE), flags@2 (1 byte), len@3 (4 bytes, LE) —
  // back to back, no padding, 7 bytes total.
  expect(bytes[0] == 0x34 && bytes[1] == 0x12,
         "expected magic at offset 0, little-endian");
  expect(bytes[2] == 0xAB,
         "expected flags immediately after magic at offset 2");
  expect(bytes[3] == 0xEF && bytes[4] == 0xBE && bytes[5] == 0xAD &&
             bytes[6] == 0xDE,
         "expected len packed immediately after flags at offset 3, with no "
         "padding inserted for its own 4-byte alignment");
}

auto test_padded_struct_has_alignment_padding_in_memory() -> void {
  auto jf = jit_fixture_for(load_fixture("padded_struct_layout.cn"));
  const auto raw = run_jit_bytes(jf.jit, "make_fixed", 16);
  const auto *bytes = reinterpret_cast<const uint8_t *>(raw.data());
  // default (padded) layout: magic@0 (2 bytes), flags@2 (1 byte), one
  // padding byte at offset 3 so len lands on its own 4-byte alignment
  // boundary at offset 4 — 8 bytes total, unlike the packed layout's 7.
  expect(bytes[0] == 0x34 && bytes[1] == 0x12, "expected magic at offset 0");
  expect(bytes[2] == 0xAB, "expected flags at offset 2");
  expect(bytes[3] == 0x00,
         "expected a zero padding byte at offset 3 ahead of len's own "
         "4-byte alignment — the result buffer starts zeroed and no field "
         "is written there");
  expect(bytes[4] == 0xEF && bytes[5] == 0xBE && bytes[6] == 0xAD &&
             bytes[7] == 0xDE,
         "expected len at offset 4, after the alignment padding");
}

auto test_narrow_element_array_construction_and_indexing() -> void {
  auto jf = jit_fixture_for(load_fixture("narrow_element_array.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 60,
         "expected the first and last array[int16,5] elements (10 + 50) to "
         "round-trip");
}

auto test_narrow_element_array_has_no_padding_in_memory() -> void {
  // Value-only assertions (like `test_narrow_element_array_construction_and_
  // indexing` above) can't tell a natural-stride `array[int16,5]` apart from
  // one that wastes 8 bytes/element the way `slot_address`-based storage
  // used to — this reads the JIT's own constructed array's raw bytes
  // directly to prove each `int16` element is packed at exactly a 2-byte
  // stride with no gap, mirroring the packed-struct memory-layout tests
  // above.
  auto jf = jit_fixture_for(load_fixture("narrow_element_array.cn"));
  const auto raw = run_jit_bytes(jf.jit, "make_fixed", 16);
  const auto *bytes = reinterpret_cast<const uint8_t *>(raw.data());
  expect(bytes[0] == 0x11 && bytes[1] == 0x11, "expected element 0 (0x1111) "
                                               "at byte offset 0, little-"
                                               "endian");
  expect(bytes[2] == 0x22 && bytes[3] == 0x22,
         "expected element 1 (0x2222) immediately after at offset 2, no "
         "padding to an 8-byte slot");
  expect(bytes[4] == 0x33 && bytes[5] == 0x33,
         "expected element 2 (0x3333) at offset 4");
  expect(bytes[6] == 0x44 && bytes[7] == 0x44,
         "expected element 3 (0x4444) at offset 6");
  expect(bytes[8] == 0x55 && bytes[9] == 0x55,
         "expected element 4 (0x5555) at offset 8 — 10 bytes total for 5 "
         "`int16` elements, not 40");
}

auto test_violated_precondition_panics() -> void {
  auto jf = jit_fixture_for(load_fixture("contract_violation.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(!result.has_value(),
         "expected main()'s half(-8) to violate half's precondition");
  expect(result.error() == bc::panic_reason::precondition_violated,
         "expected the compiled check to panic exactly as the VM's does");
}

// The same two programs the VM runs, on this tier for the reason all of these
// exist twice: a generator's `pre` lands in the body prelude, which this
// backend compiles into the *step* function rather than the constructor, so
// "checked once, before the first step" has to be proved here separately.
auto test_violated_generator_precondition_panics() -> void {
  auto jf = jit_fixture_for(load_fixture("generator_precondition.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(!result.has_value(),
         "expected counter(-1) to violate counter's precondition");
  expect(result.error() == bc::panic_reason::precondition_violated,
         "expected the compiled check to panic exactly as the VM's does");
}

auto test_satisfied_generator_precondition_yields_normally() -> void {
  auto jf = jit_fixture_for(load_fixture("generator_precondition_holds.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(),
         "expected counter(3) to satisfy its own precondition");
  expect(result->value.i == 3,
         "expected the generator to yield 0, 1, 2 — summing to 3 — with the "
         "precondition checked once and passed");
}

// The same program the VM runs — and the reason this test exists on this tier
// too: a check appended after the diverging `if` would be an instruction after
// a terminator, so `compile_module` itself would fail verification here long
// before the panic could be observed.
auto test_violated_postcondition_in_diverging_tail_panics() -> void {
  auto jf = jit_fixture_for(load_fixture("contract_diverging_tail.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(!result.has_value(),
         "expected broken_abs(-7) to violate its postcondition");
  expect(result.error() == bc::panic_reason::postcondition_violated,
         "expected the panic reason to name the broken postcondition");
}

auto test_array_fill_form_repeats_the_same_value() -> void {
  auto jf = jit_fixture_for(load_fixture("array_fill.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 20, "expected four 5s to sum to 20");
}

auto test_match_dispatches_on_literal_and_wildcard_patterns() -> void {
  auto jf = jit_fixture_for(load_fixture("match_literal_wildcard.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 200, "expected classify(1) == 200");
}

auto test_match_or_pattern_matches_any_alternative() -> void {
  auto jf = jit_fixture_for(load_fixture("match_or_pattern.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::boolean);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 1, "expected is_small(2) && !is_small(5)");
}

// A string literal pattern compares text via `rt_str_eq`, not the header
// pointer — `kind("yes")` must hit the `"yes"` arm even though its argument
// is a different `{ len; data }` block than the pattern's own literal.
auto test_match_string_literal_pattern() -> void {
  auto jf = jit_fixture_for(load_fixture("match_string_pattern.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 102,
         R"(expected kind("yes")*100 + kind("")*10 + kind("no") == 102)");
}

auto test_match_range_pattern() -> void {
  auto jf = jit_fixture_for(load_fixture("match_range_pattern.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 2, "expected bucket(20) == 2");
}

auto test_match_guard_refines_a_pattern() -> void {
  // See bytecode_compiler/compile_test.cpp's own version of this test for
  // why the guard reads the enclosing parameter `x` rather than a
  // pattern-bound name (a known pre-existing lowering gap, out of scope
  // here).
  auto jf = jit_fixture_for(load_fixture("match_guard.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == -1, "expected sign(-7) == -1");
}

auto test_match_tuple_pattern_with_literal_and_binding() -> void {
  auto jf = jit_fixture_for(load_fixture("match_tuple_pattern.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 84,
         "expected describe(0, 42) + describe(18, 24) == 84");
}

auto test_match_constructor_pattern_over_a_sum_type() -> void {
  auto jf = jit_fixture_for(load_fixture("match_constructor_pattern.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::f64);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.f == 16.0,
         "expected area(@circle(4.0)) + area(@empty) == 16.0");
}

auto test_match_struct_pattern_destructures_named_fields() -> void {
  auto jf = jit_fixture_for(load_fixture("match_struct_pattern.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 42, "expected 18 + 24 == 42 via struct pattern");
}

auto test_list_literal_construction_and_indexing() -> void {
  auto jf = jit_fixture_for(load_fixture("list_literal_indexing.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 30, "expected xs[2] == 30");
}

/// A `list` index out of range is refused, not read past the end.
///
/// Asserts the bounds *decision* rather than the panic: `list` is an
/// ordinary stdlib type now, so `xs[i]` out of range reaches
/// `src/std/list.cn`'s `panic("index out of range")`, which aborts the
/// process instead of raising a catchable `panic_reason` the way the
/// bounds-checked VM/IR opcode behind `array[T, N]` still does. An aborting
/// panic cannot be observed by a harness running either tier in-process;
/// it is covered by running a built binary, in `src/cli_test.cpp`'s
/// `test_built_program_panics_on_list_index_out_of_bounds`.
///
/// `get_mut` reports the same decision without taking it — `@none` for
/// exactly the indices `xs[i]` would refuse — so the comparison itself is
/// still checked here, in both tiers, against a computed value.
auto test_list_index_out_of_bounds_is_refused() -> void {
  auto jf = jit_fixture_for(load_fixture("list_out_of_bounds.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 28,
         "expected xs[2] plus two out-of-range sentinels: 30 - 1 - 1 == 28");
}

auto test_list_fill_form_grows_to_a_runtime_count() -> void {
  auto jf = jit_fixture_for(load_fixture("list_fill.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 20,
         "expected four 5s (a runtime fill count) to sum to 20");
}

auto test_list_for_loop_sums_every_element() -> void {
  auto jf = jit_fixture_for(load_fixture("list_for_loop.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 15, "expected 1+2+3+4+5 == 15");
}

auto test_while_let_loops_until_the_pattern_stops_matching() -> void {
  auto jf = jit_fixture_for(load_fixture("while_let_pattern.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 10, "expected 0+1+2+3+4 == 10");
}

auto test_let_else_diverges_on_a_failed_pattern() -> void {
  auto jf = jit_fixture_for(load_fixture("let_else_pattern.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 6,
         "expected unwrap_or(@present(7)) + unwrap_or(@absent) == 7 + -1");
}

auto test_list_comprehension_builds_and_reads_back_a_list() -> void {
  auto jf = jit_fixture_for(load_fixture("list_comprehension.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 14, "expected 0^2+1^2+2^2+3^2 == 14");
}

auto test_closure_captures_an_outer_parameter_and_is_called_indirectly()
    -> void {
  auto jf = jit_fixture_for(load_fixture("closure_capture.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 8, "expected make_adder(5)(3) == 8");
}

auto test_non_capturing_closure_is_called_indirectly() -> void {
  auto jf = jit_fixture_for(load_fixture("closure_noncapture.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 42, "expected (x => x * 2)(21) == 42");
}

// ==========================================================================
//  Generators — `generator def`/`yield`/`.next()` end to end. Mirrors
//  src/bytecode_compiler/compile_test.cpp's identically-named generator
//  tests, driving the exact same source through this backend instead — a
//  generator's declared name compiles to a constructor `llvm::Function`
//  under that name (calling it is an ordinary `run(...)`), with the actual
//  body compiled separately into an internal-linkage step function reached
//  only through the generator object's own slot.
// ==========================================================================

auto test_generator_loop_with_yield_sums_values() -> void {
  auto jf =
      jit_fixture_for(read_program("generator_loop_with_yield_sums_values.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 10, "expected 0+1+2+3+4 == 10, the loop-"
                                "condition local surviving every yield");
}

auto test_generator_branch_yields_only_matching_values() -> void {
  auto jf = jit_fixture_for(
      read_program("generator_branch_yields_only_matching_values.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 20, "expected 0+2+4+6+8 == 20");
}

auto test_generator_bare_return_exhausts_early() -> void {
  auto jf =
      jit_fixture_for(read_program("generator_bare_return_exhausts_early.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 2,
         "expected a bare `return` to exhaust the generator before the "
         "unreachable third yield");
}

auto test_generator_next_after_exhaustion_stays_none() -> void {
  auto jf = jit_fixture_for(
      read_program("generator_next_after_exhaustion_stays_none.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 1,
         "expected the generator to stay exhausted on further next() calls "
         "after the first loop drained it");
}

auto test_generator_nonzero_initial_locals_survive_resume() -> void {
  // LLVM-tier counterpart of
  // src/bytecode_compiler/compile_test.cpp's identically-named regression
  // test — see its doc comment for the bug this guards against.
  auto jf = jit_fixture_for(
      read_program("generator_nonzero_initial_locals_survive_resume.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 309,
         "expected both generator-state locals to keep their real, "
         "nonzero initial values across every resume");
}

auto test_for_loop_over_generator_sums_values() -> void {
  auto jf =
      jit_fixture_for(read_program("for_loop_over_generator_sums_values.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 10, "expected 0+1+2+3+4 == 10");
}

// ==========================================================================
//  Optimization (`llvm_codegen::optimization_level`/`optimize_module`) —
//  these build the same fixture at `-O2` (via `jit_module::create`'s
//  optional `level` parameter) as an already-passing `-O0` test above, and
//  assert the exact same result, proving `llvm::PassBuilder`'s default
//  pipeline doesn't change program semantics for constructs this backend
//  actually emits: recursion/control flow, and a real runtime panic still
//  firing (not folded away) through checked-arithmetic overflow.
// ==========================================================================

auto test_recursive_call_computes_factorial_at_o2() -> void {
  auto &fixture = kept_fixture(load_fixture("recursive_factorial.cn"));
  auto compiled = std::optional<lc::compiled_module>{compile_checked(fixture)};
  auto jit =
      lc::jit_module::create(std::move(*compiled), lc::optimization_level::o2);
  expect(jit.has_value(),
         "expected the -O2 compiled module to JIT successfully");

  auto result = run_jit(*jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected -O2's main() to succeed");
  expect(result->value.i == 120, "expected -O2's factorial(5) == 120, matching "
                                 "the -O0 result exactly");
}

auto test_checked_add_still_panics_on_overflow_at_o2() -> void {
  auto &fixture = kept_fixture(load_fixture("checked_add_overflow.cn"));
  auto compiled = std::optional<lc::compiled_module>{compile_checked(fixture)};
  auto jit =
      lc::jit_module::create(std::move(*compiled), lc::optimization_level::o2);
  expect(jit.has_value(),
         "expected the -O2 compiled module to JIT successfully");

  auto result = run_jit(*jit, "main", bc::numeric_kind::i32);
  expect(!result.has_value(),
         "expected -O2's overflow panic to still fire, not be optimized away");
  expect(result.error() == bc::panic_reason::integer_overflow,
         "expected -O2's panic reason to still be integer_overflow");
}

/// The level reaches the code generator, not only the optimizer passes.
auto test_jit_target_generates_code_at_the_requested_level() -> void {
  using generator = llvm::CodeGenOptLevel;
  using requested = lc::optimization_level;
  for (const auto &[level, want] :
       {std::pair{requested::o0, generator::None},
        std::pair{requested::o1, generator::Less},
        std::pair{requested::o2, generator::Default},
        std::pair{requested::o3, generator::Aggressive}}) {
    auto target = lc::jit_target(level);
    expect(target.has_value(), "expected this machine to be a JIT target");
    auto machine = target->createTargetMachine();
    if (!machine) {
      cinder::testing::fail("expected a target machine: " +
                            llvm::toString(machine.takeError()));
    }
    expect((*machine)->getOptLevel() == want,
           std::format("expected -O{} to generate code at LLVM's level {}, "
                       "got {}",
                       static_cast<int>(level), static_cast<int>(want),
                       static_cast<int>((*machine)->getOptLevel())));
  }
}

auto test_parse_optimization_level_accepts_0_through_3_only() -> void {
  expect(lc::parse_optimization_level("0") == lc::optimization_level::o0,
         "expected \"0\" to parse as o0");
  expect(lc::parse_optimization_level("1") == lc::optimization_level::o1,
         "expected \"1\" to parse as o1");
  expect(lc::parse_optimization_level("2") == lc::optimization_level::o2,
         "expected \"2\" to parse as o2");
  expect(lc::parse_optimization_level("3") == lc::optimization_level::o3,
         "expected \"3\" to parse as o3");
  expect(!lc::parse_optimization_level("4").has_value(),
         "expected an out-of-range level to fail to parse");
  expect(!lc::parse_optimization_level("s").has_value(),
         "expected a non-numeric level to fail to parse");
}

auto test_static_array_global_backs_two_independent_reads() -> void {
  // LLVM-tier counterpart of
  // src/bytecode_compiler/compile_test.cpp's identically-named test: proves
  // `hir_static_global`/`hir_global_ref` round-trip through real Cinder source
  // on this backend too. `TABLE` is constant, so it is a global's initializer
  // and nothing has to run before a call site reads it.
  auto &fixture = kept_fixture(
      read_program("static_array_global_backs_two_independent_reads.cn"));
  const auto compiled = compile_checked(fixture);
  expect(compiled.module->getNamedGlobal("llvm.global_ctors") == nullptr,
         "expected no load-time constructor for a constant array");

  auto jf = jit_fixture_for(
      read_program("static_array_global_backs_two_independent_reads.cn"));
  auto result = run_jit(jf.jit, "main", bc::numeric_kind::i32);
  expect(result.has_value(), "expected main() to succeed");
  expect(result->value.i == 70,
         "expected main()'s TABLE[3] + third(2) == 40 + 30 == 70 — both call "
         "sites must see the same backing data");
}

} // namespace

auto main() -> int {
  try {
    test_add_compiles_and_runs();
    test_int128_main_returns_both_halves();
    test_implicit_tail_expression_is_the_return_value();
    test_if_expression_selects_branch_value();
    test_intrinsic_call_resolves_to_native_symbol();
    test_intrinsic_result_constructs_and_matches_through_real_syntax();
    test_implicit_tail_match_and_if_are_the_return_value();
    test_unit_match_tail_call_stores_a_placeholder();
    test_while_loop_sums_one_to_n();
    test_recursive_call_computes_factorial();
    test_self_recursive_tail_call_gets_musttail();
    test_small_integer_returns_carry_extension_attributes();
    test_indirect_call_through_closure_never_gets_musttail();
    test_intrinsic_call_never_gets_musttail();
    test_and_or_short_circuit_to_correct_value();
    test_cast_widens_int_to_float();
    test_checked_add_panics_on_overflow_end_to_end();
    test_checked_div_panics_on_divide_by_zero();
    test_string_literal_round_trips_through_the_heap();
    test_sum_type_variant_with_payload_encodes_tag_and_slot();
    test_sum_type_unit_variant_encodes_its_tag();
    test_calls_another_function_in_the_same_module();
    test_calls_a_function_in_another_module();
    test_calls_into_a_materialized_functor_instantiation();
    test_functor_body_with_type_and_static_members();
    test_functor_body_with_impl_and_extend_members();
    test_calls_an_associated_function_via_a_type_qualified_path();
    test_calls_a_self_receiver_trait_default_method_across_modules();
    test_tuple_construction_and_projection();
    test_struct_literal_and_field_access();
    test_fixed_array_construction_and_indexing();
    test_packed_struct_field_access();
    test_padded_struct_field_access();
    test_packed_struct_has_no_padding_in_memory();
    test_padded_struct_has_alignment_padding_in_memory();
    test_narrow_element_array_construction_and_indexing();
    test_narrow_element_array_has_no_padding_in_memory();
    test_violated_precondition_panics();
    test_violated_generator_precondition_panics();
    test_satisfied_generator_precondition_yields_normally();
    test_violated_postcondition_in_diverging_tail_panics();
    test_array_fill_form_repeats_the_same_value();
    test_match_dispatches_on_literal_and_wildcard_patterns();
    test_match_or_pattern_matches_any_alternative();
    test_match_string_literal_pattern();
    test_match_range_pattern();
    test_match_guard_refines_a_pattern();
    test_match_tuple_pattern_with_literal_and_binding();
    test_match_constructor_pattern_over_a_sum_type();
    test_match_struct_pattern_destructures_named_fields();
    test_list_literal_construction_and_indexing();
    test_list_index_out_of_bounds_is_refused();
    test_list_fill_form_grows_to_a_runtime_count();
    test_list_for_loop_sums_every_element();
    test_while_let_loops_until_the_pattern_stops_matching();
    test_let_else_diverges_on_a_failed_pattern();
    test_list_comprehension_builds_and_reads_back_a_list();
    test_closure_captures_an_outer_parameter_and_is_called_indirectly();
    test_non_capturing_closure_is_called_indirectly();
    test_generator_loop_with_yield_sums_values();
    test_generator_branch_yields_only_matching_values();
    test_generator_bare_return_exhausts_early();
    test_generator_next_after_exhaustion_stays_none();
    test_generator_nonzero_initial_locals_survive_resume();
    test_static_array_global_backs_two_independent_reads();
    test_for_loop_over_generator_sums_values();
    test_recursive_call_computes_factorial_at_o2();
    test_checked_add_still_panics_on_overflow_at_o2();
    test_jit_target_generates_code_at_the_requested_level();
    test_parse_optimization_level_accepts_0_through_3_only();
  } catch (const std::exception &ex) {
    std::cerr << "codegen_test failed: unhandled exception: " << ex.what()
              << '\n';
    std::exit(1);
  }
  return 0;
}
