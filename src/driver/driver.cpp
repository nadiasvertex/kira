#include "driver.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <string_view>
#include <system_error>
#include <unordered_map>

#include "lowering_stage.h"
#include "parse_stage.h"
#include "run_build_stage.h"
#include "src/comptime_vm/backend.h"
#include "src/core/ownership.h"
#include "src/core/print.h"
#include "src/hir/inline.h"
#include "src/hir/reference_check.h"
#include "src/semantic/analysis.h"
#include "src/semantic/emit.h"
#include "src/util/path.h"
#include "src/util/str.h"
#include "src/version.h"
#include "static_if_stage.h"
#include "test_discovery.h"

using cinder::source_manager;
using cinder::util::append_text;
using cinder::util::normalize_path;

namespace cinder::driver {

namespace {

/// The `@architecture` variant constant matching this compiler binary's own
/// build host CPU. Cinder has no `--target` flag yet (no cross-compilation),
/// so "target" and "build host" are the same thing for now — `TARGET_ARCH`
/// et al. (spec/std-reference.md) describe whatever this binary was itself
/// compiled for.
[[nodiscard]] constexpr auto detect_target_arch() -> std::string_view {
#if defined(__x86_64__) || defined(_M_X64)
  return "@x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "@aarch64";
#elif defined(__arm__) || defined(_M_ARM)
  return "@arm";
#elif defined(__riscv) && __riscv_xlen == 64
  return "@riscv64";
#elif defined(__riscv) && __riscv_xlen == 32
  return "@riscv32";
#elif defined(__wasm64__)
  return "@wasm64";
#elif defined(__wasm32__)
  return "@wasm32";
#else
  return "@other(\"unknown\")";
#endif
}

struct target_os_info {
  std::string_view os;
  std::string_view family;
  std::string_view vendor;
  std::string_view env;
};

[[nodiscard]] constexpr auto detect_target_os() -> target_os_info {
#if defined(_WIN32)
  return {"windows", "windows", "pc", "msvc"};
#elif defined(__APPLE__)
  return {.os = "macos", .family = "macos", .vendor = "apple", .env = "none"};
#elif defined(__linux__)
#if defined(__GLIBC__)
  return {"linux", "unix", "unknown", "gnu"};
#else
  return {"linux", "unix", "unknown", "musl"};
#endif
#elif defined(__FreeBSD__)
  return {"freebsd", "unix", "unknown", "none"};
#elif defined(__OpenBSD__)
  return {"openbsd", "unix", "unknown", "none"};
#elif defined(__NetBSD__)
  return {"netbsd", "unix", "unknown", "none"};
#else
  return {"unknown", "unknown", "unknown", "none"};
#endif
}

[[nodiscard]] constexpr auto detect_target_endian() -> std::string_view {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  return "@big";
#else
  return "@little";
#endif
}

/// Generates `module std.platform`'s target/build-info accessor functions
/// (spec/std-reference.md "Compile-Time Target Constants") as Cinder source
/// text, with no `module` line of its own. This is the one piece of
/// `std.platform` that cannot be a checked-in `.cn` file: the values
/// describe the compiler binary's own build host, so they are computed here
/// from C++ preprocessor macros each time the driver runs and spliced into
/// the checked-in `platform.cn` body (see `assemble_platform_module_source`).
///
/// Each value is embedded directly as the accessor function's own return
/// literal (`pub pure def target_os() -> str: "macos"`) rather than routed
/// through a `pub static` the function body then reads by name — a bare
/// reference to a non-scalar (`str`, sum-type, struct, ...) top-level
/// `static` lowers to an `hir_local_ref` the bytecode compiler can't
/// resolve ("reference to `X` is not a local binding"), a pre-existing gap
/// confirmed with a two-line repro (`type t = @a | @b`, `static X: t = @a`,
/// `def f() -> t: X`, called from `main`) — only genuinely scalar statics
/// (e.g. plain `int32`) survive that path. Embedding the literal in the
/// function body itself sidesteps the bug entirely, since it never becomes
/// a reference to a binding at all.
///
/// `target_os_family()` in particular is generated here rather than
/// classified from `target_os()`'s string at runtime. The classification is
/// computed in C++ from the same `target_os_info` used for `target_os()`
/// itself, so the two can't disagree.
[[nodiscard]] auto generate_platform_target_accessors() -> std::string {
  const auto os = detect_target_os();
  const auto os_family_variant =
      os.family == "unix"      ? std::string("@unix")
      : os.family == "windows" ? std::string("@windows")
      : os.family == "macos"   ? std::string("@macos")
                               : std::format("@other(\"{}\")", os.family);
  return std::format("pub pure def target_arch() -> architecture: {}\n"
                     "pub pure def target_os() -> str: \"{}\"\n"
                     "pub pure def target_os_family() -> os_family: {}\n"
                     "pub pure def target_vendor() -> str: \"{}\"\n"
                     "pub pure def target_env() -> str: \"{}\"\n"
                     "pub pure def target_endianness() -> endianness: {}\n"
                     "pub pure def target_pointer_width() -> usize: {}\n"
                     "\n"
                     "pub pure def cinder_version() -> str: \"{}\"\n"
                     "pub pure def cinder_implementation() -> str: \"cinder\"\n"
                     "pub pure def cinder_compiler() -> str: \"llvm\"\n"
                     "pub pure def cinder_build_date() -> str: \"{}\"\n"
                     "\n",
                     detect_target_arch(), os.os, os_family_variant, os.vendor,
                     os.env, detect_target_endian(), sizeof(void *),
                     k_version_string, k_release_date);
}

/// Reads the checked-in `platform_source_path` (`src/std/platform.cn`),
/// strips its leading `module std.platform` line, and splices the
/// driver-generated target/build-info accessors (see
/// `generate_platform_target_accessors`'s doc comment for why they can't be
/// a separate module or a `static` the rest of the file reads by name) in
/// right after a single `module std.platform` line. Returns `nullopt` if
/// the file can't be read or doesn't start with the expected module
/// declaration.
[[nodiscard]] auto assemble_platform_module_source(
    const std::filesystem::path &platform_source_path)
    -> std::optional<std::string> {
  auto file = std::ifstream(platform_source_path);
  if (!file) {
    return std::nullopt;
  }
  auto body = std::string(std::istreambuf_iterator<char>(file),
                          std::istreambuf_iterator<char>());
  constexpr std::string_view k_expected_first_line = "module std.platform";
  if (!body.starts_with(k_expected_first_line)) {
    return std::nullopt;
  }
  const auto first_newline = body.find('\n');
  const auto rest = first_newline == std::string::npos
                        ? std::string_view{}
                        : std::string_view(body).substr(first_newline + 1);
  return std::format("module std.platform\n\n{}{}",
                     generate_platform_target_accessors(), rest);
}

/// `assemble_platform_module_source`, memoized per `platform_source_path`
/// for the life of the process (test binaries compile many sessions).
/// Returns `nullptr` when assembly fails; a failure is not cached.
[[nodiscard]] auto
cached_platform_module_source(const std::filesystem::path &platform_source_path)
    -> const std::string * {
  static auto mutex = std::mutex{};
  static auto cache = std::map<std::string, std::string>{};
  const auto lock = std::scoped_lock(mutex);
  const auto key = normalize_path(platform_source_path);
  if (const auto found = cache.find(key); found != cache.end()) {
    return &found->second;
  }
  auto assembled = assemble_platform_module_source(platform_source_path);
  if (!assembled) {
    return nullptr;
  }
  return &cache.emplace(key, std::move(*assembled)).first->second;
}

/// The name the assembled `std.platform` source is compiled under — shown in
/// diagnostics, and never a path that exists on disk.
constexpr std::string_view k_generated_platform_source_name =
    "<generated>/std/platform.cn";

} // namespace

/// Locates `filename` under the `src/std` Bazel package, trying every
/// invocation shape the binary might run under (`bazelisk run`'s runfiles
/// tree, `bazel test`'s `TEST_SRCDIR`, a plain `bazel-bin` invocation from
/// the workspace root, or — for a binary installed from a `just package`
/// archive/`.deb`, run from any working directory — `share/cinder/std` next
/// to the running executable's own resolved install prefix) — the same set
/// of candidates `find_bazel_archive` (`src/driver/aot.cpp`) tries for the
/// AOT runtime archives.
[[nodiscard]] static auto find_stdlib_source_file(std::string_view program_name,
                                                  std::string_view filename)
    -> std::optional<std::filesystem::path> {
  auto candidates = std::vector<std::filesystem::path>{};
  if (!program_name.empty()) {
    candidates.emplace_back(
        std::filesystem::path(std::format("{}.runfiles", program_name)) /
        "_main" / "src" / "std" / filename);
  }
  if (const auto *srcdir = std::getenv("TEST_SRCDIR"); srcdir != nullptr) {
    if (const auto *workspace = std::getenv("TEST_WORKSPACE");
        workspace != nullptr && *workspace != '\0') {
      candidates.emplace_back(std::filesystem::path(srcdir) / workspace /
                              "src" / "std" / filename);
    }
    candidates.emplace_back(std::filesystem::path(srcdir) / "_main" / "src" /
                            "std" / filename);
  }
  candidates.emplace_back(std::filesystem::path("src") / "std" / filename);
  if (const auto exe_path = util::resolve_self_executable()) {
    // Installed layout: `<prefix>/bin/cinder`, stdlib sources under
    // `<prefix>/share/cinder/std/`.
    candidates.emplace_back(exe_path->parent_path().parent_path() / "share" /
                            "cinder" / "std" / filename);
  }

  for (const auto &candidate : candidates) {
    auto ec = std::error_code{};
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
  }
  return std::nullopt;
}

auto inject_stdlib_prelude(cli_config &cfg) -> void {
  if (!cfg.stdlib_boundary) {
    cfg.stdlib_boundary = static_cast<unsigned>(cfg.sources.size());
  }

  auto already_present =
      [&cfg](const std::filesystem::path &candidate) -> bool {
    const auto normalized = normalize_path(candidate);
    return std::ranges::any_of(cfg.sources, [&](const auto &source) -> bool {
      return normalize_path(std::filesystem::path(source)) == normalized;
    });
  };

  // `traits.cn` first: it declares the traits `prelude.cn` depends on;
  // `io.cn` before `console.cn`, matching `console.cn`'s own
  // `use std.io` — though declaration order across session files has no
  // effect on resolution — the whole session's module index is built
  // before any file is checked. `fmt.cn` backs string-interpolation
  // formatting (`spec/string-formatting-design.md`) and is always needed
  // once any source file contains a `"{expr}"` interpolation. `deriving.cn`
  // provides the real `static def derive_show[T]()` that `deriving show`
  // sugar splices in (`semantic::checker::resolve_deriving_show`) — always
  // injected, exactly like the others, so it's available to every session
  // even though most sessions never actually reference it by name.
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
                               "traits.structural.cn",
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
                               "time.cn",
                               "console.cn",
                               "algo.cn",
                               "fmt.cn",
                               "unicode_tables.cn",
                               "unicode.cn",
                               "string.cn",
                               "deriving.cn",
                               "fs/path.cn",
                               "test.cn"}) {
    const auto found = find_stdlib_source_file(cfg.program_name, filename);
    if (found && !already_present(*found)) {
      cfg.sources.push_back(found->string());
    }
  }

  // `std.platform` is assembled rather than injected verbatim: its checked-in
  // `platform.cn` body is spliced together with the driver-generated
  // `TARGET_*`/`CINDER_*` constants block (`assemble_platform_module_source`'s
  // doc comment explains why the two can't be separate modules). The result
  // lives only in memory, under a name no real file can have; it is a pure
  // function of this binary's build host and the checked-in file, so it is
  // assembled once per process and reused by every later compile.
  if (const auto platform_source =
          find_stdlib_source_file(cfg.program_name, "platform.cn")) {
    const auto name = std::string(k_generated_platform_source_name);
    if (!already_present(name)) {
      if (const auto *assembled =
              cached_platform_module_source(*platform_source)) {
        cfg.generated_sources.insert_or_assign(name, *assembled);
        cfg.sources.push_back(name);
      }
    }
  }
}

auto compile_sources(const cli_config &cfg, bool use_color)
    -> std::expected<compile_report, std::string> {
  if (cfg.sources.empty()) {
    return std::unexpected{"no source files provided"};
  }

  auto effective_cfg = cfg;
  if (effective_cfg.test_mode) {
    auto discovery = discover_and_inject_test_runner(effective_cfg);
    if (!discovery.has_value()) {
      return std::unexpected{discovery.error()};
    }
  }

  auto report = compile_report{};
  const auto metadata_root = std::filesystem::path(effective_cfg.metadata_dir);
  const auto stdlib_start = effective_cfg.stdlib_boundary.value_or(
      static_cast<unsigned>(effective_cfg.sources.size()));
  auto sources = source_manager{};
  auto session_diagnostics = diagnostic_bag{};
  auto file_has_errors = std::vector<bool>{};

  auto parsed_inputs =
      parse_sources(effective_cfg, sources, session_diagnostics,
                    file_has_errors, report.diagnostics);

  // Fold import-gating `static if` blocks before the module graph is built, so
  // the selected `use`s (and any other items in the taken branch) become real
  // top-level items every later phase sees. See `fold_static_if_imports`.
  fold_static_if_imports(parsed_inputs, session_diagnostics);

  auto semantic_inputs = std::vector<semantic::parsed_module>{};
  semantic_inputs.reserve(parsed_inputs.size());
  for (const auto &input : parsed_inputs) {
    semantic_inputs.push_back(semantic::parsed_module{
        .file_id = input.file_id,
        .ast_file = input.ast_file.get(),
    });
  }

  // Compile-time code runs on the VM.
  auto comptime_backend = comptime_vm::vm_backend{};
  comptime_backend.set_lowering(comptime_vm::comptime_lowering{
      .verify_core = std::getenv("CINDER_CORE_VERIFY") != nullptr});
  auto checked = core::validate_program(
      semantic_inputs, session_diagnostics, file_has_errors,
      semantic::semantic_options{
          .check_names_and_types = !effective_cfg.parse_only,
          .comptime = &comptime_backend,
          .contract_checks = effective_cfg.contract_checks,
          .report_unsettled_types = effective_cfg.stdlib_boundary.has_value() ||
                                    effective_cfg.run || effective_cfg.build});
  const auto facts = checked.facts();

  // Lowering: the checker emitted the typed core, the ownership check runs
  // over it, and HIR is lowered from it. Only for a program with no errors.
  auto lowered = std::optional<hir::lowered_program>{};
  auto summaries = std::optional<semantic::ownership::summary_table>{};
  if (!effective_cfg.parse_only && session_diagnostics.error_count() == 0) {
    auto &emitted = checked.core();
    // The standard library is held to the same ownership rules as user code
    // (ch. 14): drops rely on no value having two owners.
    static_cast<void>(stdlib_start);
    summaries = core::check_ownership(emitted, facts, session_diagnostics,
                                      file_has_errors,
                                      std::numeric_limits<unsigned>::max());
    if (session_diagnostics.error_count() == 0) {
      auto file_module_names = std::unordered_map<file_id_type, std::string>{};
      for (const auto &parsed : parsed_inputs) {
        file_module_names.try_emplace(parsed.file_id, hir_module_name(parsed));
      }
      lowered = hir::lower_emitted_program(
          emitted, facts, std::move(file_module_names),
          hir::lowering_options{.contract_checks =
                                    effective_cfg.contract_checks});
    }
  }
  // The core verified, when asked for (`cli_config::core_check`). Its
  // findings go to the report only.
  if (lowered.has_value() && (effective_cfg.core_check ||
                              std::getenv("CINDER_CORE_VERIFY") != nullptr)) {
    auto program = std::vector<const core::module *>{};
    auto core_result = core_report{};
    for (const auto &built : lowered->core->modules) {
      program.push_back(built.get());
      for (const auto &function : built->functions) {
        core_result.built.emplace_back(built->name, function->name);
        if (!function->generic_params.empty()) {
          core_result.templates.emplace_back(built->name, function->name);
          if (!function->bounds.empty()) {
            core_result.bounded_templates.emplace_back(built->name,
                                                       function->name);
          }
        }
      }
    }
    core_result.violations = core::verify(program, facts);
    core_result.gaps = lowered->core->gaps;
    core_result.compile_time_gaps = lowered->core->compile_time_gaps;
    core_result.signature_summaries = lowered->core->signature_summaries;
    // `CINDER_CORE_DUMP=<text>` prints, to standard error, the core of every
    // built function whose name contains the text: a debugging aid.
    if (const auto *dump = std::getenv("CINDER_CORE_DUMP"); dump != nullptr) {
      for (const auto *built : program) {
        for (const auto &function : built->functions) {
          if (function->name.find(dump) != std::string::npos) {
            std::fputs(core::print_function(*function, facts.types()).c_str(),
                       stderr);
          }
        }
      }
    }
    report.core = std::move(core_result);
  }

  report.error_count += session_diagnostics.error_count();
  append_text(
      report.diagnostics,
      diagnostic_renderer(sources, use_color).render_all(session_diagnostics));

  const auto lowering_renderer = diagnostic_renderer(sources, use_color);
  auto lowered_modules = lower_and_emit_modules(
      effective_cfg, parsed_inputs, file_has_errors, facts, metadata_root,
      lowering_renderer, report, lowered.has_value() ? &lowered->hir : nullptr,
      summaries.has_value() ? &*summaries : nullptr);
  // Every borrow and deref must be explicit before a backend sees the code:
  // a reference is the address of its place, so an implicit one would be
  // compiled as the wrong operation (`hir::make_references_explicit`). A
  // leftover is an internal compiler error, reported rather than run.
  if (effective_cfg.run || effective_cfg.build) {
    for (const auto &violation :
         hir::find_implicit_references(lowered_modules, facts.types())) {
      auto diag = diagnostic(
          diagnostic_level::error,
          std::format("internal compiler error: could not lower `{}` in "
                      "module `{}`: {}",
                      violation.function, violation.module, violation.what),
          violation.file_id.value_or(0));
      if (violation.file_id.has_value() && !violation.span.empty()) {
        diag.with_label(violation.span, "this is where lowering stopped");
      }
      diag.with_note("this is a bug in the compiler, not in your program; "
                     "please report it with this program");
      append_text(report.diagnostics, lowering_renderer.render(diag));
      ++report.error_count;
    }
  }
  if (effective_cfg.inline_calls) {
    hir::inline_small_calls(lowered_modules, facts);
  }

  // A program with an error is never executed or linked: running it would
  // show output from code the compiler has already rejected.
  if (report.error_count == 0) {
    run_requested_function(effective_cfg, lowered_modules, facts,
                           lowering_renderer, report);
    build_requested_function(effective_cfg, lowered_modules, facts,
                             lowering_renderer, report);
  }

  return report;
}

auto render_compile_summary(const compile_report &report,
                            bool show_compile_details) -> std::string {
  if (report.modules.empty()) {
    return std::format("Compilation failed with {} error(s).",
                       report.error_count);
  }

  std::string out;
  auto append_line = [&out](std::string_view line) -> void {
    if (!out.empty()) {
      out += '\n';
    }
    out += line;
  };

  if (show_compile_details) {
    std::string modules_section =
        std::format("Compiled {} module(s):", report.modules.size());
    for (size_t i = 0; i < report.modules.size(); ++i) {
      modules_section += std::format("\n  [{}] {} -> {}", i,
                                     module_display_name(report.modules[i]),
                                     report.modules[i].metadata_path);
    }
    append_line(modules_section);

    if (!report.hir_modules.empty()) {
      const auto lowered_count = static_cast<size_t>(std::count_if(
          report.hir_modules.begin(), report.hir_modules.end(),
          [](const auto &result) -> auto { return result.lowered; }));
      std::string hir_section =
          std::format("Lowered {}/{} module(s) to HIR.", lowered_count,
                      report.hir_modules.size());
      for (const auto &result : report.hir_modules) {
        if (!result.lowered) {
          hir_section +=
              std::format("\n  [{}] {}", result.module_path, result.error);
        }
      }
      append_line(hir_section);
    }
  }

  if (report.run.has_value()) {
    if (report.run->succeeded) {
      if (show_compile_details) {
        append_line(report.run->message);
      }
    } else {
      append_line(std::format("run failed: {}", report.run->message));
    }
  }
  if (report.build.has_value()) {
    append_line(report.build->succeeded
                    ? std::format("Built executable: {}", report.build->message)
                    : std::format("build failed: {}", report.build->message));
  }
  if (report.error_count > 0) {
    append_line(std::format("Encountered {} error(s).", report.error_count));
  }
  return out;
}

} // namespace cinder::driver
