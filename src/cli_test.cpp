#include "driver/cli.h"

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "src/bytecode/panic.h"
#include "src/runtime/allocator.h"
#include "src/module_metadata.pb.h"
#include "src/parser/token.h"
#include "src/testing/shard.h"
#include "src/testing/test_data.h"

namespace {

// Cinder programs used by this file are stored in src/testdata/cli_test/.
auto read_program(std::string_view name) -> std::string {
  static const auto dir = cinder::testing::find_test_data_dir("cli_test");
  return cinder::testing::load_test_data_file(dir.string(), name);
}

} // namespace

namespace {

namespace fs = std::filesystem;

/// Abort the test binary immediately when an assertion fails.
///
/// @param condition Condition that must hold.
/// @param message Failure message printed before exiting.
auto expect(bool condition, std::string_view message) -> void {
  if (!condition) {
    std::cerr << "cli_test failed: " << message << '\n';
    std::exit(1);
  }
}

/// Build an argv-style vector of mutable C strings from string arguments.
auto make_argv(std::vector<std::string> &args) -> std::vector<char *> {
  std::vector<char *> argv;
  argv.reserve(args.size());
  for (auto &arg : args) {
    argv.push_back(arg.data());
  }
  return argv;
}

/// Verify that plain source paths are accepted as positional arguments.
auto test_parse_args_accepts_sources() -> void {
  std::vector<std::string> args = {"cinder", "main.cn", "lib.cn"};
  auto argv = make_argv(args);

  auto result = cinder::driver::parse_args(argv);
  expect(result.has_value(), "expected sources to parse successfully");
  expect(!result->show_help, "plain sources should not request help");
  expect(result->sources.size() == 2, "expected two source arguments");
  expect(result->sources[0] == "main.cn", "expected first source path");
  expect(result->sources[1] == "lib.cn", "expected second source path");
  expect(result->metadata_dir == cinder::driver::k_default_metadata_dir,
         "expected default metadata directory");
}

/// Verify help handling and `--` option termination.
auto test_parse_args_supports_help_and_double_dash() -> void {
  std::vector<std::string> help_args = {"cinder", "--help"};
  auto help_argv = make_argv(help_args);

  auto help_result = cinder::driver::parse_args(help_argv);
  expect(help_result.has_value(), "help should parse successfully");
  expect(help_result->show_help, "--help should set show_help");

  std::vector<std::string> dash_args = {"cinder", "--", "-literal.cn"};
  auto dash_argv = make_argv(dash_args);

  auto dash_result = cinder::driver::parse_args(dash_argv);
  expect(dash_result.has_value(), "-- should stop option parsing");
  expect(dash_result->sources.size() == 1, "expected one source after --");
  expect(dash_result->sources[0] == "-literal.cn",
         "expected source after -- to be preserved");
}

/// Verify `--version` sets `show_version` without requiring a source file.
auto test_parse_args_supports_version() -> void {
  std::vector<std::string> args = {"cinder", "--version"};
  auto argv = make_argv(args);

  auto result = cinder::driver::parse_args(argv);
  expect(result.has_value(), "--version should parse successfully");
  expect(result->show_version, "--version should set show_version");
  expect(result->sources.empty(), "--version should not require sources");
}

/// Verify that the metadata output directory can be overridden.
auto test_parse_args_accepts_metadata_dir() -> void {
  std::vector<std::string> args = {"cinder", "--metadata-dir", "build/meta",
                                   "main.cn"};
  auto argv = make_argv(args);

  auto result = cinder::driver::parse_args(argv);
  expect(result.has_value(), "metadata dir option should parse successfully");
  expect(result->metadata_dir == "build/meta",
         "expected metadata directory override");
}

/// Verify that unknown command-line options are rejected.
auto test_parse_args_rejects_unknown_options() -> void {
  std::vector<std::string> args = {"cinder", "--bogus"};
  auto argv = make_argv(args);

  auto result = cinder::driver::parse_args(argv);
  expect(!result.has_value(), "unknown options should fail");
  expect(result.error() == "unknown option: --bogus",
         "expected unknown option error message");
}

/// Verify that `--show-compile-details` is off by default and settable.
auto test_parse_args_accepts_show_compile_details() -> void {
  std::vector<std::string> default_args = {"cinder", "main.cn"};
  auto default_argv = make_argv(default_args);

  auto default_result = cinder::driver::parse_args(default_argv);
  expect(default_result.has_value(), "expected sources to parse successfully");
  expect(!default_result->show_compile_details,
         "expected show_compile_details to default to false");

  std::vector<std::string> args = {"cinder", "--show-compile-details",
                                   "main.cn"};
  auto argv = make_argv(args);

  auto result = cinder::driver::parse_args(argv);
  expect(result.has_value(),
         "--show-compile-details should parse successfully");
  expect(result->show_compile_details,
         "--show-compile-details should set show_compile_details");
}

/// Verify `-O0`/`-O1`/`-O2`/`-O3`/bare `-O` parse into `cli_config::opt_level`,
/// and that the default (no flag at all) stays `o0`.
auto test_parse_args_accepts_optimization_level() -> void {
  std::vector<std::string> default_args = {"cinder", "main.cn"};
  auto default_argv = make_argv(default_args);
  auto default_result = cinder::driver::parse_args(default_argv);
  expect(default_result.has_value(), "expected sources to parse successfully");
  expect(default_result->opt_level == cinder::driver::optimization_level::o0,
         "expected opt_level to default to o0 with no -O flag");

  std::vector<std::string> bare_args = {"cinder", "-O", "main.cn"};
  auto bare_argv = make_argv(bare_args);
  auto bare_result = cinder::driver::parse_args(bare_argv);
  expect(bare_result.has_value(), "-O should parse successfully");
  expect(bare_result->opt_level == cinder::driver::optimization_level::o1,
         "expected bare -O to mean -O1");

  const auto levels =
      std::array<std::pair<std::string, cinder::driver::optimization_level>, 4>{
          {
              {"-O0", cinder::driver::optimization_level::o0},
              {"-O1", cinder::driver::optimization_level::o1},
              {"-O2", cinder::driver::optimization_level::o2},
              {"-O3", cinder::driver::optimization_level::o3},
          }};
  for (const auto &[flag, expected] : levels) {
    std::vector<std::string> args = {"cinder", flag, "main.cn"};
    auto argv = make_argv(args);
    auto result = cinder::driver::parse_args(argv);
    expect(result.has_value(),
           std::format("{} should parse successfully", flag));
    expect(result->opt_level == expected,
           std::format("expected {} to set the matching opt_level", flag));
  }
}

/// Verify help and compile-summary rendering helpers.
auto test_rendering_helpers() -> void {
  auto help = cinder::driver::render_help("cinder");
  expect(help.find("Usage: cinder [OPTIONS] SOURCES...") != std::string::npos,
         "help should contain usage line");
  expect(help.find(" Cinder - Parse source files and emit module metadata") !=
             std::string::npos,
         "help should contain description");
  expect(help.find("--metadata-dir PATH") != std::string::npos,
         "help should document metadata dir option");

  cinder::driver::compile_report report{
      .modules = {{
          .source_path = "main.cn",
          .module_path = {"sample", "tools"},
          .metadata_path = "build/meta/sample/tools.kmeta.pb",
      }},
      .diagnostics = {},
      .error_count = 0,
  };
  auto quiet_summary = cinder::driver::render_compile_summary(report);
  expect(quiet_summary.empty(),
         "summary should be silent by default for a clean compile");

  auto summary = cinder::driver::render_compile_summary(report, true);
  expect(summary.find("Compiled 1 module(s):") != std::string::npos,
         "summary should report compiled module count with "
         "--show-compile-details");
  expect(summary.find("sample.tools -> build/meta/sample/tools.kmeta.pb") !=
             std::string::npos,
         "summary should include metadata output path");
}

/// Temporary directory that cleans itself up when the test ends.
struct temp_dir {
  fs::path path; ///< Root directory allocated for one test case.

  /// Remove the temporary directory tree created for the test.
  ~temp_dir() {
    auto ec = std::error_code{};
    fs::remove_all(path, ec);
  }
};

/// Create a fresh temporary directory for one test case.
auto make_temp_dir() -> temp_dir {
  auto base =
      fs::temp_directory_path() /
      std::format("cinder_cli_test_{}_{}", ::getpid(),
                  std::chrono::steady_clock::now().time_since_epoch().count());
  auto ec = std::error_code{};
  fs::create_directories(base, ec);
  expect(!ec, "expected to create temporary test directory");
  return temp_dir{.path = std::move(base)};
}

/// Write one test fixture file, creating parent directories as needed.
///
/// @param path Destination file path.
/// @param contents File contents to write.
auto write_file(const fs::path &path, std::string_view contents) -> void {
  auto ec = std::error_code{};
  fs::create_directories(path.parent_path(), ec);
  expect(!ec, "expected to create parent directory for test file");

  auto out = std::ofstream(path, std::ios::binary | std::ios::trunc);
  expect(static_cast<bool>(out), "expected to open test file for writing");
  out << contents;
  expect(out.good(), "expected to write test file contents");
}

/// The metadata records each function's inferred ownership summary: `pick`'s
/// result borrows the place `a` points at (`list` indexing also reports what
/// `a` holds, which for a `list[int32]` is nothing) and nothing of `b`, and
/// `fill`
/// stores `x`'s borrows where `out` points.
auto test_metadata_records_function_summaries() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "summaries.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(source_path, read_program("metadata_function_summaries.cn"));
  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };
  cinder::driver::inject_stdlib_prelude(cfg);
  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value() && report->error_count == 0,
         "expected the summaries program to compile cleanly: " +
             (report.has_value() ? report->diagnostics : std::string{}));
  const auto written = std::ranges::find_if(report->modules, [](const auto &m) {
    return m.module_path == std::vector<std::string>{"sample", "summaries"};
  });
  expect(written != report->modules.end(),
         "expected metadata for the summaries module");
  auto in = std::ifstream(written->metadata_path, std::ios::binary);
  auto metadata = cinder::metadata::v1::ModuleMetadata{};
  expect(metadata.ParseFromIstream(&in), "expected metadata protobuf to parse");
  const auto find = [&](std::string_view name)
      -> const cinder::metadata::v1::FunctionSummary * {
    for (const auto &summary : metadata.function_summaries()) {
      if (summary.name() == name) {
        return &summary;
      }
    }
    return nullptr;
  };
  const auto *pick = find("pick");
  expect(pick != nullptr && pick->parameters_size() == 2,
         "expected a summary of `pick` with two parameters");
  expect(pick->parameters(0).name() == "a" &&
             pick->parameters(0).by_reference(),
         "expected `pick`'s first parameter to be the reference `a`");
  expect((pick->parameters(0).result() & 2U) != 0,
         std::format("expected `pick`'s result to borrow the place `a` "
                     "points at, got parts {}",
                     pick->parameters(0).result()));
  expect(pick->parameters(1).result() == 0,
         "expected `pick`'s result to borrow nothing of `b`");
  expect(pick->stores_size() == 0, "expected `pick` to store nothing");
  const auto *fill = find("fill");
  expect(fill != nullptr && fill->stores_size() == 1,
         "expected `fill` to record one store");
  expect(fill->stores(0).into() == 0 && fill->stores(0).from() == 1 &&
             (fill->stores(0).parts() & 2U) != 0,
         "expected `fill` to store the place `x` points at into `out`");
}

/// Verify that successful compilation writes parse metadata for one file.
auto test_compile_sources_writes_module_metadata() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_tools.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("compile_sources_writes_module_metadata.cn"));
  const auto imported_path = temp.path / "sample_lines.cn";
  write_file(imported_path, "module sample.lines\n");

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string(), imported_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0, "expected valid source to compile cleanly");
  expect(report->modules.size() == 2, "expected two metadata artifacts");
  expect(report->diagnostics.empty(),
         "expected no diagnostics for valid source");

  auto metadata_path = fs::path(report->modules[0].metadata_path);
  expect(fs::exists(metadata_path), "expected metadata file to be written");

  auto in = std::ifstream(metadata_path, std::ios::binary);
  expect(static_cast<bool>(in), "expected metadata file to open");

  auto metadata = cinder::metadata::v1::ModuleMetadata{};
  expect(metadata.ParseFromIstream(&in), "expected metadata protobuf to parse");
  expect(metadata.schema_version() == 5, "expected metadata schema version");
  expect(metadata.module_path_size() == 2, "expected module path components");
  expect(metadata.module_path(0) == "sample",
         "expected first module path part");
  expect(metadata.module_path(1) == "tools",
         "expected second module path part");
  expect(metadata.no_prelude(), "expected no_prelude flag to be preserved");
  expect(metadata.imports_size() == 1, "expected one import in metadata");
  expect(metadata.dependencies_size() == 1,
         "expected one dependency declaration in metadata");
  expect(metadata.top_level_symbols_size() == 4,
         "expected top-level declarations to be recorded");
  expect(metadata.top_level_symbols(2).kind() ==
             cinder::metadata::v1::TOP_LEVEL_SYMBOL_KIND_FUNCTION,
         "expected function symbol kind");
  expect(metadata.top_level_symbols(2).name() == "run",
         "expected function name in metadata");
  expect(metadata.top_level_symbols(2).visibility() ==
             cinder::metadata::v1::MODULE_VISIBILITY_PUBLIC,
         "expected function visibility in metadata");
  expect(metadata.top_level_symbols(2).documentation() ==
             "Runs the tool.\nReturns an exit code.",
         "expected joined docstring to be recorded in metadata");
  expect(metadata.top_level_symbols(3).documentation().empty(),
         "expected undocumented `person` type to have empty documentation");
  expect(metadata.dependencies(0).fields().at("version") == "3.45",
         "expected dependency field value to be unquoted");
}

/// Verify that a functor instantiation (`use m[args] as alias`) is recorded in
/// the emitting file's metadata with its functor path, arguments, alias, and a
/// canonical-ish instantiation key.
auto test_compile_sources_writes_functor_instantiation_metadata() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "app.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      source_path,
      read_program("compile_sources_writes_functor_instantiation_metadata.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0, "expected valid functor source to compile");
  expect(report->modules.size() == 1, "expected one metadata artifact");

  auto in = std::ifstream(fs::path(report->modules[0].metadata_path),
                          std::ios::binary);
  auto metadata = cinder::metadata::v1::ModuleMetadata{};
  expect(metadata.ParseFromIstream(&in), "expected metadata protobuf to parse");
  expect(metadata.functor_instantiations_size() == 1,
         "expected one functor instantiation in metadata");
  const auto &inst = metadata.functor_instantiations(0);
  expect(inst.functor_path_size() == 2 && inst.functor_path(0) == "app" &&
             inst.functor_path(1) == "audited",
         "expected the functor path `app.audited`");
  expect(inst.argument_size() == 1 && inst.argument(0) == "app.postgres",
         "expected the argument spelling `app.postgres`");
  expect(inst.alias() == "db", "expected the `as db` alias");
  expect(inst.instantiation_key() == "app.audited[app.postgres]",
         "expected the canonical instantiation key");
}

/// Verify that an import-gating `static if` with a literal condition folds to
/// its taken branch before the module graph is built: the taken branch's `use`
/// is active (its API resolves) and the untaken branch's is not.
auto test_compile_sources_folds_static_if_import_selection() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "app.cn";
  auto metadata_dir = temp.path / "meta";

  // `real_io` exposes `alpha`, `fake_io` exposes `beta`. The `static if true`
  // branch imports `real_io as io`, so `io.alpha()` must resolve; had the fold
  // wrongly selected the `else` branch, `io.alpha()` would be undefined.
  write_file(
      source_path,
      read_program("compile_sources_folds_static_if_import_selection.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         std::string("expected the `static if true` branch's `use real_io as "
                     "io` to be selected so `io.alpha()` resolves:\n") +
             report->diagnostics);
}

/// Verify that a `use`-gating `static if` whose condition is not early-
/// evaluable (it references a `static let`, which needs name resolution) is
/// rejected with the restriction diagnostic rather than silently dropping the
/// import from the module graph.
auto test_compile_sources_rejects_use_gated_by_nonliteral_static_if() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "app.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      source_path,
      read_program(
          "compile_sources_rejects_use_gated_by_nonliteral_static_if.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(
      report->error_count > 0,
      "expected a non-early-evaluable `use`-gating condition to be rejected");
  expect(report->diagnostics.find("early-evaluable") != std::string::npos,
         std::string("expected the restriction diagnostic:\n") +
             report->diagnostics);
}

/// Verify that a module-scope `static if` selecting between two competing
/// top-level declarations of the same name (not gating a `use`) registers the
/// taken branch's name — spec/todo.md item 7. Both branches declare a `type
/// word` with a different width; using a literal that only fits in `int64`
/// checks that the `true` branch's `int64` was genuinely selected (not just
/// that name resolution stopped failing).
auto test_compile_sources_folds_static_if_top_level_type_selection() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "app.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      source_path,
      read_program(
          "compile_sources_folds_static_if_top_level_type_selection.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         std::string("expected `word` to resolve to the `static if true` "
                     "branch's `int64` so the literal fits:\n") +
             report->diagnostics);
}

/// Mirror of the above with the condition flipped to `false`: the `else`
/// branch's `type word = int32` must be the one registered. Reusing the same
/// `int64`-only literal here must now fail with an overflow diagnostic,
/// confirming the `int32` branch — not the `int64` one — was actually picked.
auto test_compile_sources_folds_static_if_top_level_type_selection_else()
    -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "app.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      source_path,
      read_program(
          "compile_sources_folds_static_if_top_level_type_selection_else.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count > 0,
         "expected `word` to resolve to the `else` branch's `int32`, "
         "rejecting a literal that only fits in `int64`");
  expect(report->diagnostics.find("does not fit in") != std::string::npos,
         std::string("expected an integer-literal-range diagnostic:\n") +
             report->diagnostics);
}

/// Verify that a fully-annotated module also lowers to HIR alongside its
/// metadata, and that the outcome is recorded on the report.
auto test_compile_sources_lowers_module_to_hir() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_math.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("compile_sources_lowers_module_to_hir.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0, "expected valid source to compile cleanly");
  expect(report->hir_modules.size() == 1, "expected one HIR lowering outcome");
  expect(report->hir_modules[0].lowered,
         "expected a fully-annotated module to lower successfully");
  expect(report->hir_modules[0].module_path == "sample.math",
         "expected the lowering outcome to name the module");
  expect(report->hir_modules[0].error.empty(),
         "expected no error message for a successful lowering");

  auto summary = cinder::driver::render_compile_summary(*report, true);
  expect(summary.find("Lowered 1/1 module(s) to HIR.") != std::string::npos,
         "expected the summary to report the lowering outcome");
}

/// Verify that a feature the compiler does not build yet (here,
/// `float128`) is an error of an ordinary compile, with no metadata and
/// nothing lowered, and not only of a run.
auto test_compile_sources_reports_unbuilt_feature() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_loop.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("compile_sources_reports_unbuilt_feature.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 1, "expected the type to be an error");
  expect(report->diagnostics.contains("`float128` is not supported yet"),
         "expected the unbuilt feature named");
  expect(report->modules.empty(), "expected no metadata artifacts on failure");
}

/// Verify that `--parse-only`-equivalent sessions (checking skipped) also
/// skip HIR lowering rather than lowering against an empty checked-types
/// result.
auto test_compile_sources_skips_lowering_when_parse_only() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_parse_only.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("compile_sources_skips_lowering_when_parse_only.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .parse_only = true,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->hir_modules.empty(),
         "expected no HIR lowering outcomes when parse_only skips checking");
}

/// Verify that parser failures are reported and block metadata output.
auto test_compile_sources_reports_parser_errors() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "broken.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("compile_sources_reports_parser_errors.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected compile driver to report parser failures");
  expect(report->error_count > 0, "expected parser errors for invalid source");
  expect(report->modules.empty(), "expected no metadata artifacts on failure");
  expect(
      report->diagnostics.find(
          "every Cinder source file must start with a `module` declaration") !=
          std::string::npos,
      "expected missing-module diagnostic");
  expect(!fs::exists(metadata_dir),
         "expected no metadata directory on failure");
}

/// Verify that malformed nested blocks still terminate instead of looping.
auto test_compile_sources_reports_nested_parser_errors() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "nested_broken.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("compile_sources_reports_nested_parser_errors.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected nested parser failure to return a report");
  expect(report->error_count > 0,
         "expected nested parser failure to report errors");
  expect(report->modules.empty(),
         "expected nested parser failure to block metadata output");
  expect(!fs::exists(metadata_dir),
         "expected nested parser failure to skip metadata output");
}

/// Verify that multiple valid source files compile in one session.
auto test_compile_sources_handles_multiple_files() -> void {
  auto temp = make_temp_dir();
  auto source_a = temp.path / "sample_tools.cn";
  auto source_b = temp.path / "sample_math.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_a,
             read_program("compile_sources_handles_multiple_files_1.cn"));
  write_file(source_b,
             read_program("compile_sources_handles_multiple_files_2.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_a.string(), source_b.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected multi-file compile to return a report");
  expect(report->error_count == 0, "expected multi-file compile to succeed");
  expect(report->modules.size() == 2, "expected two metadata artifacts");
  expect(report->diagnostics.empty(),
         "expected no diagnostics for valid inputs");
  expect(fs::exists(fs::path(report->modules[0].metadata_path)),
         "expected first metadata file to exist");
  expect(fs::exists(fs::path(report->modules[1].metadata_path)),
         "expected second metadata file to exist");
}

/// Verify that several files declaring the same `module` path merge into one
/// module: each file's `pub` declarations are visible to the others (and to
/// a separate importer) as if they'd been written in a single file, the way
/// several C++ translation units may reopen the same namespace.
auto test_compile_sources_merges_multi_file_module_declarations() -> void {
  auto temp = make_temp_dir();
  auto source_a = temp.path / "first.cn";
  auto source_b = temp.path / "second.cn";
  auto consumer_source = temp.path / "consumer.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_a,
             read_program(
                 "compile_sources_merges_multi_file_module_declarations_1.cn"));
  write_file(source_b,
             read_program(
                 "compile_sources_merges_multi_file_module_declarations_2.cn"));
  write_file(consumer_source,
             read_program(
                 "compile_sources_merges_multi_file_module_declarations_3.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_a.string(), source_b.string(),
                  consumer_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected multi-file-module compile to return a "
                             "report");
  expect(report->error_count == 0,
         "expected declarations across files sharing a module path to "
         "resolve against each other cleanly: " +
             report->diagnostics);
  expect(report->modules.size() == 3,
         "expected one metadata artifact per source file, even though "
         "`first.cn`/`second.cn` share one module scope");
}

/// Verify that declared child modules may be compiled in separate files.
auto test_compile_sources_accepts_declared_external_submodule() -> void {
  auto temp = make_temp_dir();
  auto parent_source = temp.path / "geometry.cn";
  auto child_source = temp.path / "geometry_transform.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      parent_source,
      read_program("compile_sources_accepts_declared_external_submodule_1.cn"));
  write_file(
      child_source,
      read_program("compile_sources_accepts_declared_external_submodule_2.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {parent_source.string(), child_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected declared submodule compile to return a report");
  expect(report->error_count == 0,
         "expected declared external submodule to compile cleanly");
  expect(report->modules.size() == 2,
         "expected parent and child metadata artifacts");
  expect(report->diagnostics.empty(),
         "expected no diagnostics for declared external submodule");
}

/// Verify that child modules need a matching declaration in their parent
/// module.
auto test_compile_sources_reports_missing_parent_submodule_declaration()
    -> void {
  auto temp = make_temp_dir();
  auto parent_source = temp.path / "geometry.cn";
  auto child_source = temp.path / "geometry_transform.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      parent_source,
      read_program(
          "compile_sources_reports_missing_parent_submodule_declaration_1.cn"));
  write_file(
      child_source,
      read_program("compile_sources_accepts_declared_external_submodule_2.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {parent_source.string(), child_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected missing-parent compile to return a report");
  expect(report->error_count > 0,
         "expected undeclared external submodule to fail");
  expect(report->modules.empty(),
         "expected undeclared external submodule to block metadata output");
  expect(report->diagnostics.find("module `geometry.transform` is not declared "
                                  "by parent module `geometry`") !=
             std::string::npos,
         "expected missing parent declaration diagnostic");
  expect(report->diagnostics.find("module transform") != std::string::npos,
         "expected help text to mention missing submodule declaration");
}

/// Verify that inline and separate-file definitions of the same child module
/// conflict.
auto test_compile_sources_reports_inline_external_submodule_conflict() -> void {
  auto temp = make_temp_dir();
  auto parent_source = temp.path / "geometry.cn";
  auto child_source = temp.path / "geometry_shapes.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      parent_source,
      read_program(
          "compile_sources_reports_inline_external_submodule_conflict_1.cn"));
  write_file(
      child_source,
      read_program(
          "compile_sources_reports_inline_external_submodule_conflict_2.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {parent_source.string(), child_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected inline-conflict compile to return a report");
  expect(report->error_count > 0,
         "expected inline and external submodule conflict to fail");
  expect(report->modules.empty(), "expected inline and external submodule "
                                  "conflict to block metadata output");
  expect(report->diagnostics.find(
             "module `geometry.shapes` is declared inline and cannot also be "
             "defined in a separate file") != std::string::npos,
         "expected inline/external conflict diagnostic");
  expect(report->diagnostics.find("inline submodule declaration") !=
             std::string::npos,
         "expected related inline declaration note");
}

/// Verify in-session import resolution across plain, alias, group, wildcard,
/// and child imports.
auto test_compile_sources_resolves_session_imports() -> void {
  auto temp = make_temp_dir();
  auto package_source = temp.path / "package.cn";
  auto tools_source = temp.path / "package_tools.cn";
  auto util_source = temp.path / "package_tools_util.cn";
  auto parse_source = temp.path / "package_tools_parse.cn";
  auto app_source = temp.path / "package_tools_app.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(package_source,
             read_program("compile_sources_resolves_session_imports_1.cn"));
  write_file(tools_source,
             read_program("compile_sources_resolves_session_imports_2.cn"));
  write_file(util_source,
             read_program("compile_sources_resolves_session_imports_3.cn"));
  write_file(parse_source,
             read_program("compile_sources_resolves_session_imports_4.cn"));
  write_file(app_source,
             read_program("compile_sources_resolves_session_imports_5.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {package_source.string(), tools_source.string(),
                  util_source.string(), parse_source.string(),
                  app_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected in-session imports to return a report");
  expect(report->error_count == 0,
         "expected in-session imports to resolve cleanly");
  expect(report->modules.size() == 5, "expected all modules to emit metadata");
  expect(report->diagnostics.empty(),
         "expected no diagnostics for valid session imports");
}

/// Verify that the real `std.io`/`std.console` source under `src/std/`
/// parses and typechecks cleanly through the real compile pipeline —
/// guards against regressing spec/stdlib.md's stdlib-source checklist item.
auto test_compile_sources_typechecks_stdlib_io_and_console() -> void {
  auto metadata_dir = make_temp_dir().path / "meta";

  auto cfg = cinder::driver::cli_config{
      .program_name = "cinder",
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };
  // `io.cn`'s `impl from[...]`/`impl drop for file` rely on the real
  // `from`/`drop` traits the auto-injected prelude provides, and
  // `prelude.cn` itself now `use`s `std.console`/`std.iter` — mirror what
  // `main.cpp` does for every real invocation (this alone now pulls in
  // `intrinsics.cn`, `traits.cn`, `traits.ord.cn`, `traits.show.cn`,
  // `traits.numeric.cn`, `traits.conversion.cn`, `traits.category.cn`,
  // `traits.contains.cn`, `traits.sequence.cn`, `traits.hash.cn`,
  // `traits.scalar.cn`,
  // `traits.structural.cn`, `membership.cn`,
  // `limits.cn`, `iter.cn`,
  // `prelude.cn`,
  // `io.cn`, `console.cn`, `fmt.cn`, `algo.cn`, `unicode_tables.cn`,
  // `unicode.cn`, `derive.cn`, `fs/path.cn`, `test.cn`, and the
  // assembled `std.platform`) rather than
  // hand-listing sources, which would double-add `io.cn`/`console.cn`
  // under a different path string and trip a duplicate-symbol diagnostic —
  // metadata is emitted per source *file*, so a module split across several
  // files (like `std.traits`) legitimately emits one metadata artifact per
  // file even though they all merge into one module scope
  // (`find_stdlib_source_file`'s resolved path doesn't lexically match a
  // literal `"src/std/io.cn"` under `bazel test`'s runfiles tree).
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected stdlib source to return a report");
  expect(report->error_count == 0, "expected stdlib source to typecheck "
                                   "cleanly: " +
                                       report->diagnostics);
  expect(report->modules.size() == 36,
         "expected std.io, std.console, std.traits (across its 12 files), "
         "std.membership, std.limits, std.iter, std.algo, std.fmt, std.string, "
         "std.unicode_tables, std.unicode, std.derive, std.fs.path, "
         "std.test, std.platform, std.panic, std.option, std.result, "
         "std.mem, std.list, std.shared, std.sync, std.time, and prelude to "
         "all emit "
         "metadata");
}

/// Verify that module-local semantic scopes reject duplicate declaration names.
auto test_compile_sources_reports_duplicate_module_scope_symbol() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "duplicate_scope.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      source_path,
      read_program("compile_sources_reports_duplicate_module_scope_symbol.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected duplicate declaration scope compile to return a report");
  expect(
      report->error_count > 0,
      "expected duplicate declaration names to fail semantic scope validation");
  expect(report->modules.empty(),
         "expected duplicate declaration names to block metadata output");
  expect(report->diagnostics.find(
             "duplicate declaration name `point` in module `sample.tools`") !=
             std::string::npos,
         "expected duplicate module-scope declaration diagnostic");
  expect(report->diagnostics.find("previous type declaration") !=
             std::string::npos,
         "expected note for the original declaration");
}

/// Verify that inline submodules get their own semantic declaration scopes.
auto test_compile_sources_reports_duplicate_inline_submodule_scope_symbol()
    -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "inline_duplicate_scope.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path, read_program("compile_sources_reports_duplicate_"
                                       "inline_submodule_scope_symbol.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected duplicate inline scope compile to return a report");
  expect(report->error_count > 0,
         "expected duplicate inline submodule declaration names to fail");
  expect(report->modules.empty(),
         "expected duplicate inline submodule names to block metadata output");
  expect(report->diagnostics.find(
             "duplicate declaration name `circle` in module `sample.shapes`") !=
             std::string::npos,
         "expected duplicate inline submodule declaration diagnostic");
}

/// Verify that child modules may use `super` to name parent-owned types.
auto test_compile_sources_resolves_super_qualified_type_paths() -> void {
  auto temp = make_temp_dir();
  auto geometry_source = temp.path / "geometry.cn";
  auto transform_source = temp.path / "geometry_transform.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      geometry_source,
      read_program("compile_sources_resolves_super_qualified_type_paths_1.cn"));
  write_file(
      transform_source,
      read_program("compile_sources_resolves_super_qualified_type_paths_2.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {geometry_source.string(), transform_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected super-qualified type paths to return a report");
  expect(report->error_count == 0,
         "expected legal super-qualified type paths to resolve cleanly");
  expect(report->modules.size() == 2,
         "expected both geometry modules to emit metadata");
  expect(report->diagnostics.empty(),
         "expected no diagnostics for legal super-qualified type paths");
}

/// Verify that unresolved qualified type paths fail semantic resolution.
auto test_compile_sources_reports_unresolved_qualified_type_path() -> void {
  auto temp = make_temp_dir();
  auto package_source = temp.path / "package.cn";
  auto tools_source = temp.path / "package_tools.cn";
  auto app_source = temp.path / "package_tools_app.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(package_source,
             read_program("compile_sources_resolves_session_imports_1.cn"));
  write_file(
      tools_source,
      read_program(
          "compile_sources_reports_unresolved_qualified_type_path_2.cn"));
  write_file(
      app_source,
      read_program(
          "compile_sources_reports_unresolved_qualified_type_path_3.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {package_source.string(), tools_source.string(),
                  app_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected unresolved qualified type path compile to return a report");
  expect(report->error_count > 0,
         "expected unresolved qualified type path to fail semantic resolution");
  expect(report->modules.size() == 2,
         "expected unaffected modules to still emit metadata");
  expect(report->diagnostics.find(
             "qualified type path `package.tools.missing` does not resolve "
             "from module `package.tools.app`") != std::string::npos,
         "expected unresolved qualified type path diagnostic");
}

/// Todo item 30: a program with a borrow or move error once ran on the VM
/// (printing its output) before the error was reported, because those checks
/// neither marked the file failing nor stopped `--run`/`--build`. Neither
/// may execute or link now.
auto test_ownership_error_blocks_run_and_build() -> void {
  auto temp = make_temp_dir();
  const auto programs = std::vector<std::pair<std::string, std::string>>{
      {"borrow", read_program("ownership_error_blocks_run_and_build_1.cn")},
      {"move", read_program("ownership_error_blocks_run_and_build_2.cn")},
  };
  for (const auto &[name, text] : programs) {
    auto source = temp.path / (name + ".cn");
    write_file(source, text);

    cinder::driver::cli_config run_cfg{
        .program_name = "cinder",
        .sources = {source.string()},
        .metadata_dir = (temp.path / "meta").string(),
        .show_help = false,
        .run = true,
        .run_function = "main",
    };
    cinder::driver::inject_stdlib_prelude(run_cfg);
    auto run_report = cinder::driver::compile_sources(run_cfg, false);
    expect(run_report.has_value(),
           "expected compile driver to return a report");
    expect(run_report->error_count > 0,
           std::format("expected the {} error to be reported", name));
    expect(!run_report->run.has_value(),
           std::format("expected a program with a {} error not to run", name));

    cinder::driver::cli_config build_cfg{
        .program_name = "cinder",
        .sources = {source.string()},
        .metadata_dir = (temp.path / "meta").string(),
        .show_help = false,
        .build = true,
        .build_function = "main",
        .build_output = (temp.path / (name + "_bin")).string(),
    };
    cinder::driver::inject_stdlib_prelude(build_cfg);
    auto build_report = cinder::driver::compile_sources(build_cfg, false);
    expect(build_report.has_value(),
           "expected compile driver to return a report");
    expect(!build_report->build.has_value(),
           std::format("expected a program with a {} error not to be built",
                       name));
  }
}

/// `shared[T]` is read-only through a handle, and a borrow made through its
/// `deref` cannot outlive the handle. Both need the real `std.shared`, so the
/// programs run with the stdlib injected.
auto test_shared_handle_misuse_is_rejected() -> void {
  auto temp = make_temp_dir();
  const auto prologue =
      std::string(read_program("shared_handle_misuse_is_rejected_1.cn"));
  struct reject_case {
    std::string name;
    std::string body;
    std::string message;
  };
  const auto cases = std::vector<reject_case>{
      {"assign_field", read_program("shared_handle_misuse_is_rejected_2.cn"),
       "cannot assign to a value reached through `shared[point]`'s `deref`"},
      {"return_borrow", read_program("shared_handle_misuse_is_rejected_3.cn"),
       "cannot return a borrow of the local `p`"},
      {"move_while_borrowed",
       read_program("shared_handle_misuse_is_rejected_4.cn"),
       "cannot move `p` while the reference `r` to `p` is still in use"},
  };
  for (const auto &c : cases) {
    auto source = temp.path / (c.name + ".cn");
    write_file(source, prologue + c.body);
    cinder::driver::cli_config cfg{
        .program_name = "cinder",
        .sources = {source.string()},
        .metadata_dir = (temp.path / "meta").string(),
        .show_help = false,
        .run = true,
        .run_function = "main",
    };
    cinder::driver::inject_stdlib_prelude(cfg);
    auto report = cinder::driver::compile_sources(cfg, false);
    expect(report.has_value(), "expected compile driver to return a report");
    expect(report->error_count > 0,
           std::format("expected the {} misuse to be rejected", c.name));
    expect(report->diagnostics.find(c.message) != std::string::npos,
           std::format("expected `{}` for {}, got:\n{}", c.message, c.name,
                       report->diagnostics));
    expect(!report->run.has_value(),
           std::format("expected the {} program not to run", c.name));
  }
}

/// The strings the platform intrinsics return (`rt_uname` and the others)
/// are owned and dropped like any other `string`. `std.platform` is
/// assembled only by the driver, so the program runs through it here, on the
/// VM in this process, and every block the run allocates must be freed. The
/// compile alone is measured first, since compile-time code may keep blocks.
auto test_platform_strings_are_dropped() -> void {
  auto temp = make_temp_dir();
  auto source = temp.path / "platform_strings.cn";
  write_file(source, read_program("platform_strings_are_dropped.cn"));
  const auto compile = [&](bool run) -> cinder::driver::compile_report {
    cinder::driver::cli_config cfg{
        .program_name = "cinder",
        .sources = {source.string()},
        .metadata_dir = (temp.path / "meta").string(),
        .show_help = false,
        .run = run,
        .run_function = "main",
    };
    cinder::driver::inject_stdlib_prelude(cfg);
    auto report = cinder::driver::compile_sources(cfg, false);
    expect(report.has_value() && report->error_count == 0,
           "expected the platform-strings program to compile: " +
               (report.has_value() ? report->diagnostics : std::string{}));
    return std::move(*report);
  };
  const auto start = cinder::runtime::heap_live_block_count();
  static_cast<void>(compile(false));
  const auto compiled = cinder::runtime::heap_live_block_count();
  const auto report = compile(true);
  const auto ran = cinder::runtime::heap_live_block_count();
  expect(report.run.has_value() && report.run->succeeded &&
             report.run->exit_code == 3,
         "expected the platform-strings program to run and return 3");
  expect(ran - compiled == compiled - start,
         std::format("expected the run to free every block it allocated; "
                     "{} more are live after it",
                     (ran - compiled) - (compiled - start)));
}

/// Todo item 10: a user root module whose name matches a local binding in
/// a library body (`for s in suites: s.cases` in `std.test`, `static for v
/// in T.variants(): v.name` in `std.derive`) once turned every such field
/// access into an unresolved "module-qualified reference `s.cases`". A local
/// shadows a module — spec "Dotted Names" — so both must compile, and the
/// program's own local `s` inside module `s` must be field access too,
/// through a three-segment chain that lowering used to refuse outright.
/// Checked by computed value on both backends, not by the absence of
/// diagnostics.
auto test_local_binding_shadows_same_named_module() -> void {
  auto temp = make_temp_dir();
  auto s_source = temp.path / "s.cn";
  auto v_source = temp.path / "v.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "shadow_bin";

  write_file(s_source,
             read_program("local_binding_shadows_same_named_module_1.cn"));
  write_file(v_source,
             read_program("local_binding_shadows_same_named_module_2.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {s_source.string(), v_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected user modules `s` and `v` not to break the standard "
         "library's `s`/`v` locals: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == 42,
         std::format("expected `s.a.value + s.b.value` == 42 on the VM, got {}",
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = {s_source.string(), v_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value(),
         "expected a build outcome to be recorded");
  expect(build_report->build->succeeded,
         std::format("expected `--build` of the shadowing program to link "
                     "successfully: {}{}",
                     build_report->build->message, build_report->diagnostics));

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(close_status) == 42,
         "expected `s.a.value + s.b.value` == 42 from the linked executable");
#endif
  expect(
      output == "green\n",
      std::format("unexpected stdout from the derived `show()`: `{}`", output));
}

/// A template's unary `-` on an operand written in its parameters (`-w` on
/// a `wrap[T]`) names a generic impl's `neg` in each instance (todo 109).
/// Without the instance's own record, the instance called the uncompiled
/// impl template and did not build. The template itself is corpus
/// `393_operator_of_generic_impl_in_template`.
auto test_unary_minus_through_generic_impl_in_template() -> void {
  auto temp = make_temp_dir();
  auto source = temp.path / "main.cn";
  write_file(source,
             read_program("unary_minus_through_generic_impl_in_template.cn"));
  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {source.string()},
      .metadata_dir = (temp.path / "meta").string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected each instance of `neg_wrap` to build: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == 81,
         std::format("expected 81 on the VM, got {}",
                     run_report->run->exit_code));
}

/// Dotted names rooted at module-level values, on both backends, with the
/// answer asserted through the computed value (every term below is one a
/// misread path can't produce):
/// - `use geo as g` renames a *root* module;
/// - `origin.x` (an imported `static`), `local_box.w` (this module's
///   `static`), and `g.origin.y`/`g.unit_seg.b.y` (a module path running
///   into a `static`'s fields) are field access folded to constants;
/// - the compile-time evaluator reads dotted names by the checker's rule:
///   `g.far`'s initializer (`hidden.x + 53`) is evaluated in `geo`, the
///   only place `hidden` is visible, and `pick`'s parameter `g` shadows the
///   module alias `g` inside the `static def`.
auto test_dotted_names_through_module_values_and_root_alias() -> void {
  auto temp = make_temp_dir();
  auto geo_source = temp.path / "geo.cn";
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "dotted_bin";

  write_file(
      geo_source,
      read_program("dotted_names_through_module_values_and_root_alias_1.cn"));
  write_file(
      main_source,
      read_program("dotted_names_through_module_values_and_root_alias_2.cn"));

  // 103 (g.far) + 4 (g.origin.y) + 20 (pick) + 3 (origin.x) + 9
  // (g.unit_seg.b.y) + 0 (local_box.w - 7000).
  constexpr auto expected = 139;
  const auto sources =
      std::vector<std::string>{main_source.string(), geo_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected module-value dotted names to compile: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the module-value program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// Bare names in compile-time code resolve by the checker's per-module
/// lookup, not a session-wide table keyed by the bare name (spec/todo.md
/// item 10):
/// - `main` and its inline submodule `inner` each declare `static limit`
///   and `static def scale`; each module's initializers see their own;
/// - `inner.boxed(2)` — a module-qualified compile-time call — runs `boxed`
///   in `inner`, so its bare `scale` is `inner.scale`;
/// - a `static def` body never sees its caller's locals: `peek` reads the
///   module's `shadow`, not `caller`'s `let shadow`.
/// Checked by value on both backends: the flat table gave 229, not 140.
auto test_comptime_bare_names_resolve_per_module() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "bare_names_bin";

  write_file(main_source,
             read_program("comptime_bare_names_resolve_per_module.cn"));

  // 9 (3 * 3) + 17 (4 * 4 + 1) + 9 (2 * 4 + 1) + 105 (5 + 100).
  constexpr auto expected = 140;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected per-module compile-time names to compile: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the per-module names program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// Compile-time evaluation runs `while` and `for` loops, including `break`,
/// `continue`, compound assignment, nested loops, and a `return` from inside
/// a loop. Asserted by the computed value on both backends.
auto test_comptime_loops_compute_static_values() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "comptime_loops_bin";

  write_file(main_source,
             read_program("comptime_loops_compute_static_values.cn"));

  // 55 (fib 10) + 98 (0..14 without 7) + 10 (0+1+2+3+4) + 8 (8 * 8 > 50).
  constexpr auto expected = 171;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected compile-time loops to evaluate: " + run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the compile-time loops program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// Compile-time code calls `str` methods: a `static for` guard on a
/// reflected field name, and `std.string`'s methods (trim, find, split, ...)
/// run with their real bodies. Asserted by the computed value on both
/// backends.
auto test_comptime_str_methods() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "comptime_str_methods_bin";

  write_file(main_source, read_program("comptime_str_methods.cn"));

  // (127 + 259 + 42103 + 65 + 7) % 256.
  constexpr auto expected = 65;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected compile-time str methods to evaluate: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(
      build_report.has_value() && build_report->build.has_value() &&
          build_report->build->succeeded,
      "expected `--build` of the compile-time str methods program to link: " +
          (build_report.has_value() ? build_report->diagnostics
                                    : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// Compile-time code calls `std.unicode`'s casing (`to_uppercase`,
/// `to_lowercase`, `fold_case`, `eq_ignore_case`) and its own lambdas, which
/// needs `&`/`*`, prelude functions, and lambdas in the evaluator. Asserted
/// by the computed value on both backends.
auto test_comptime_str_casing() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "comptime_str_casing_bin";

  write_file(main_source, read_program("comptime_str_casing.cn"));

  // (31 + 420) % 256.
  constexpr auto expected = 195;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected compile-time casing to evaluate: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the compile-time casing program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// Run-time code reads `static let`s of type `str` (todo item 8): plain,
/// escaped, computed by a `static def`, and a struct field. Asserted by the
/// computed value on both backends.
auto test_static_str_read_at_run_time() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "static_str_bin";

  write_file(main_source, read_program("static_str_read_at_run_time.cn"));

  constexpr auto expected = 55;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected `str` statics to be readable: " + run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the `str` statics program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// Run-time code reads `static let`s of type `list[T]`, unannotated and
/// annotated (todo item 9). Asserted by the computed value on both backends.
auto test_static_list_read_at_run_time() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "static_list_bin";

  write_file(main_source, read_program("static_list_read_at_run_time.cn"));

  constexpr auto expected = 221;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected `list` statics to be readable: " + run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the `list` statics program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// A run-time read of a static with no run-time representation names the
/// Run-time code reads `static let`s holding strings, nested collections,
/// variants, tuples, and structs with list fields (todo item 8). Asserted by
/// the computed value on both backends.
auto test_static_aggregate_read_at_run_time() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "static_aggregate_bin";

  write_file(main_source, read_program("static_aggregate_read_at_run_time.cn"));

  constexpr auto expected = 88;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected aggregate statics to be readable: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the aggregate statics program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// A run-time read of a static with no run-time representation is reported
/// where it is read, not as a bare function value.
auto test_static_unreadable_at_run_time_is_reported() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(main_source, read_program("static_unreadable_at_run_time.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->diagnostics.contains(
             "reading this `static let` while the program runs is not "
             "supported yet"),
         "expected the read to be reported: " + report->diagnostics);
  expect(!report->diagnostics.contains("bare function value"),
         "expected no function-value wording: " + report->diagnostics);
}

/// A compile-time error inside the standard library is reported at the
/// user's own call, with notes at the library lines it passed through.
auto test_comptime_error_names_call_site() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(main_source, read_program("comptime_error_names_call_site.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 1,
         std::format("expected exactly one error, got {}: {}",
                     report->error_count, report->diagnostics));
  // The VM reports at the outermost compile-time call (`shout()`), with a
  // note at each line it passed through.
  expect(report->diagnostics.contains("compile-time call to `shout` failed"),
         "expected the error to name the call: " + report->diagnostics);
  expect(report->diagnostics.contains("main.cn:7:5"),
         "expected the error to point at the user's call: " +
             report->diagnostics);
  expect(report->diagnostics.contains("io.cn"),
         "expected the library line that failed to be shown: " +
             report->diagnostics);
}

/// Compile-time code calls methods on struct, sum-type, integer, generic
/// instance, and trait-impl values (todo item 10): the method is found from
/// the receiver expression's checked type. Asserted by the computed value on
/// both backends.
auto test_comptime_typed_methods() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "comptime_typed_methods_bin";

  write_file(main_source, read_program("comptime_typed_methods.cn"));

  // 10 + 16 - 14 + 5 + 27.
  constexpr auto expected = 44;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected compile-time methods to evaluate: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the compile-time methods program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// A compile-time call to a generic `static def` binds its type parameters to
/// the types the checker solved, so a method on a `T` value dispatches on the
/// exact type (`pair[int32]` vs `pair[int64]`) and `T.name()` answers.
auto test_comptime_generic_receiver_method() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "comptime_generic_receiver_method_bin";

  write_file(main_source, read_program("comptime_generic_receiver_method.cn"));

  // 6 + 7 + 30 + 3 + 4 + 100 + 30.
  constexpr auto expected = 180;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected generic compile-time calls to evaluate: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the generic compile-time program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// A value built by compile-time code on the VM — a struct holding a string,
/// a list and an option — comes back to the compiler and goes to the VM again
/// as an argument. Asserted by the value the second call computes from every
/// part.
auto test_comptime_vm_values_round_trip() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source, read_program("comptime_vm_values.cn"));
  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected the compile-time calls to run: " + report->diagnostics);
  expect(report->run.has_value() && report->run->exit_code == 60,
         std::format("expected `score(build(4))` == 60, got {}",
                     report->run.has_value() ? report->run->exit_code : -1));
}

/// A struct value (string, nested struct, fields at distinct offsets) is
/// written into a compile-time run as inline bytes: each `static for`
/// element is passed to the `static if` condition that reads it.
auto test_comptime_vm_aggregate_arguments() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source, read_program("comptime_vm_aggregate_arguments.cn"));
  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected the compile-time calls to run: " + report->diagnostics);
  expect(report->run.has_value() && report->run->exit_code == 111,
         std::format("expected each item to match its own score (111), got {}",
                     report->run.has_value() ? report->run->exit_code : -1));
}

/// A quote whose splice reads a value computed on the VM is built there, and
/// the syntax it builds is spliced into run-time code.
auto test_comptime_vm_quote() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source, read_program("comptime_vm_quote.cn"));
  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected the quote to be built: " + report->diagnostics);
  expect(report->run.has_value() && report->run->exit_code == 42,
         std::format("expected `apply(37)` == 42, got {}",
                     report->run.has_value() ? report->run->exit_code : -1));
}

/// An item-level splice runs on the VM, after the method table is built, and
/// the `impl` it produces is callable at run time.
auto test_comptime_vm_item_splice() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source, read_program("comptime_vm_item_splice.cn"));
  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected the spliced impl to be built: " + report->diagnostics);
  expect(report->run.has_value() && report->run->exit_code == 42,
         std::format("expected `b.answer()` == 42, got {}",
                     report->run.has_value() ? report->run->exit_code : -1));
}

/// An ordinary `let` a `static if` reads is evaluated at that read, on the
/// VM, against the bindings it was written against.
auto test_comptime_vm_lazy_let() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source, read_program("comptime_vm_lazy_let.cn"));
  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected the lazy lets to compile: " + report->diagnostics);
  expect(report->run.has_value() && report->run->exit_code == 39,
         std::format("expected `pick(5)` == 39, got {}",
                     report->run.has_value() ? report->run->exit_code : -1));
}

/// In a `static def`, a `static for` or `static if` reading the call's
/// parameters runs with the call, on the VM; one over `T.fields()` still
/// unrolls.
auto test_comptime_vm_call_time_static() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source, read_program("comptime_vm_call_time_static.cn"));
  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected the call-time static forms to compile: " +
             report->diagnostics);
  expect(report->run.has_value() && report->run->exit_code == 33,
         std::format("expected 5 + 2 + 6 + 20 == 33, got {}",
                     report->run.has_value() ? report->run->exit_code : -1));
}

/// Compile-time code overflows exactly as run-time code does — `int8`
/// arithmetic in a `static def` does not quietly widen — and the error points
/// at the call and, in a note, at the operation that overflowed.
auto test_comptime_vm_overflow_points_into_callee() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source, read_program("comptime_vm_overflow.cn"));
  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 1,
         std::format("expected one error, got {}: {}", report->error_count,
                     report->diagnostics));
  expect(report->diagnostics.contains("compile-time call to `doubled`") &&
             report->diagnostics.contains("overflowed"),
         "expected the overflow to be named: " + report->diagnostics);
  expect(report->diagnostics.contains("main.cn:9:16"),
         "expected the error at the call: " + report->diagnostics);
}

/// A whole compile-time expression, not just a call, runs on the VM:
/// arithmetic in a `static assert` overflows at the declared width.
auto test_comptime_vm_expression_overflow() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source, read_program("comptime_vm_expression_overflow.cn"));
  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 1,
         std::format("expected one error, got {}: {}", report->error_count,
                     report->diagnostics));
  expect(report->diagnostics.contains("compile-time evaluation failed") &&
             report->diagnostics.contains("overflowed"),
         "expected the overflow to be named: " + report->diagnostics);
  expect(report->diagnostics.contains("main.cn:8:15"),
         "expected the error at the assertion: " + report->diagnostics);
}

/// A list method called at compile time runs on the VM. Asserted by the
/// value the compile-time call produced.
auto test_comptime_list_method_runs() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(main_source, read_program("comptime_list_method.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `xs.is_empty()` to run at compile time: " +
             report->diagnostics);
  expect(report->run.has_value() && report->run->succeeded,
         "expected `main` to run");
  expect(report->run->exit_code == 1,
         std::format("expected `check()` to be 1, got {}",
                     report->run->exit_code));
}

/// Compile-time code reads unannotated `static let` bindings whose own
/// declarations are checked later, one in another module and one later in
/// the same file (todo item 11): each takes its initializer's type, so
/// methods can be called on it. Asserted by the computed value on both
/// backends.
auto test_comptime_unannotated_static_read_early() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto lib_source = temp.path / "lib.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "comptime_unannotated_static_bin";

  write_file(lib_source, read_program("comptime_unannotated_static_1.cn"));
  write_file(main_source, read_program("comptime_unannotated_static_2.cn"));

  // 31 + 11.
  constexpr auto expected = 42;
  // `main` first, so it is checked before `lib` declares `start`.
  const auto sources =
      std::vector<std::string>{main_source.string(), lib_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected unannotated statics to be typed from their initializers: " +
             run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the unannotated-static program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// A `static` whose initializer fails reports that failure once. A module
/// that refers to the binding is not lowered: lowering used to see a
/// reference with no value and blame a "gap in the compiler". The failure
/// here is a loop that never ends, which exhausts the step budget.
auto test_failed_static_initializer_blocks_lowering() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto lib_source = temp.path / "lib.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(lib_source,
             read_program("failed_static_initializer_blocks_lowering_1.cn"));
  write_file(main_source,
             read_program("failed_static_initializer_blocks_lowering_2.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_source.string(), lib_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto report = cinder::driver::compile_sources(run_cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 1,
         std::format("expected exactly the initializer's error, got {}: {}",
                     report->error_count, report->diagnostics));
  expect(report->diagnostics.contains("compile-time step budget"),
         "expected the budget error: " + report->diagnostics);
  expect(!report->diagnostics.contains("could not lower"),
         "expected no lowering error for a failed initializer: " +
             report->diagnostics);
}

/// A literal compared with an operand whose type is still open takes the type
/// that operand later solves to. `i == 7` used to leave `7` as `int32` after
/// `total + i` solved `i` to `int64`, and LLVM rejected the mismatched
/// compare. Asserted by the computed value on both backends.
auto test_comparison_literal_follows_later_solved_operand() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "comparison_literal_bin";

  write_file(
      main_source,
      read_program("comparison_literal_follows_later_solved_operand.cn"));

  // 9 + 168 (6..19 without 7).
  constexpr auto expected = 177;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected the comparisons to type-check: " + run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the comparison program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// A literal reached through a `match`/`if` join or a method on a builtin
/// receiver (`option`'s `unwrap`, a `list`'s iterator) takes the type a later
/// use gives it. The join dropped an open branch type for the other branch's,
/// and a builtin receiver's `extend` methods were not seen before the
/// receiver was defaulted, so each literal here was reported as not fitting
/// in `int32` (spec/todo.md item 7). Asserted by the computed value on both
/// backends.
auto test_literal_follows_later_use_through_join_and_method() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "literal_later_use_bin";

  write_file(
      main_source,
      read_program("literal_follows_later_use_through_join_and_method.cn"));

  // 1 + 2 + 4 + 8 + 16, one bit per path.
  constexpr auto expected = 31;
  const auto sources = std::vector<std::string>{main_source.string()};

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected every literal to take `int64`: " + run_report->diagnostics);
  expect(run_report->run.has_value() && run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == expected,
         std::format("expected {} on the VM, got {}", expected,
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = sources,
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value() && build_report->build.has_value() &&
             build_report->build->succeeded,
         "expected `--build` of the literal program to link: " +
             (build_report.has_value() ? build_report->diagnostics
                                       : std::string{}));
  const auto status = std::system(output_path.string().c_str()); // NOLINT
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(status) == expected,
         std::format("expected {} from the linked executable, got {}", expected,
                     WEXITSTATUS(status)));
#endif
}

/// `use a.b as c` imports the *module* `a.b` under the name `c`, even when
/// no file declares `a` — the form `--test`'s synthesized runner reaches
/// every suite through. It used to be read as a member selection on `a`
/// (rejected at the import), and the checker then bound `c` as a member
/// import, so `c.seven()` typed as unknown and failed only in lowering.
/// Asserted by the value computed through the alias.
auto test_aliased_import_of_parentless_module_runs() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto inner_source = temp.path / "outer_inner.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source,
             read_program("aliased_import_of_parentless_module_runs_1.cn"));
  write_file(inner_source,
             read_program("aliased_import_of_parentless_module_runs_2.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {main_source.string(), inner_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);
  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `use outer.inner as renamed` to compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value() && report->run->succeeded,
         "expected `main` to run without panicking");
  expect(report->run->exit_code == 42,
         std::format("expected `renamed.seven() * 6` == 42, got {}",
                     report->run->exit_code));
}

/// The general form of todo item 10: no standard-library body may depend on
/// which root modules a user program declares. Every identifier the stdlib
/// ever writes as the root of a dotted name (`s` in `s.cases`, `v` in
/// `v.name`, `T` in `T.kind()`, ...) becomes a user root module here, all at
/// once, and the whole program must still compile with no diagnostics. A
/// text scan over-approximates the roots — comments and strings contribute
/// too — which only adds harmless extra modules.
auto test_stdlib_immune_to_user_root_module_names() -> void {
  auto temp = make_temp_dir();
  auto main_source = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(main_source,
             read_program("stdlib_immune_to_user_root_module_names.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  const auto is_ident_char = [](char c) -> bool {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
  };
  const auto is_ident_start = [](char c) -> bool {
    return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
  };
  auto roots = std::set<std::string>{};
  auto stdlib_files = size_t{0};
  for (const auto &source : cfg.sources) {
    if (source == main_source.string()) {
      continue;
    }
    ++stdlib_files;
    std::ifstream in(source);
    const auto text = std::string(std::istreambuf_iterator<char>(in), {});
    for (size_t i = 0; i < text.size();) {
      if (!is_ident_start(text[i]) ||
          (i > 0 && (is_ident_char(text[i - 1]) || text[i - 1] == '.'))) {
        ++i;
        continue;
      }
      auto end = i;
      while (end < text.size() && is_ident_char(text[end])) {
        ++end;
      }
      if (end + 1 < text.size() && text[end] == '.' &&
          is_ident_start(text[end + 1])) {
        roots.insert(text.substr(i, end - i));
      }
      i = end;
    }
  }
  expect(stdlib_files > 0, "expected the stdlib sources to be injected");
  // Not module names a user could declare as a root: the stdlib's own root,
  // this program's root, path keywords, and keywords generally (a comment
  // mentioning `deriving.cn` is not a module a user could declare).
  for (const auto *excluded : {"std", "main", "self", "super"}) {
    roots.erase(excluded);
  }
  std::erase_if(roots, [](const std::string &root) -> bool {
    return cinder::classify_ident(root) != cinder::token_kind::ident;
  });
  expect(roots.contains("s") && roots.contains("v"),
         "expected the scan to find the `s`/`v` roots todo item 10 was "
         "reported against");

  for (const auto &root : roots) {
    const auto path = temp.path / std::format("user_root_{}.cn", root);
    write_file(path, std::format("module {}\n", root));
    cfg.sources.push_back(path.string());
  }

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         std::format("expected {} user root modules named after stdlib "
                     "dotted-name roots to leave the stdlib unaffected:\n{}",
                     roots.size(), report->diagnostics));
}

/// Verify that unresolved module-qualified references fail semantic resolution.
auto test_compile_sources_reports_unresolved_module_qualified_reference()
    -> void {
  auto temp = make_temp_dir();
  auto package_source = temp.path / "package.cn";
  auto tools_source = temp.path / "package_tools.cn";
  auto app_source = temp.path / "package_tools_app.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(package_source,
             read_program("compile_sources_resolves_session_imports_1.cn"));
  write_file(
      tools_source,
      read_program(
          "compile_sources_reports_unresolved_qualified_type_path_2.cn"));
  write_file(app_source, read_program("compile_sources_reports_unresolved_"
                                      "module_qualified_reference_3.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {package_source.string(), tools_source.string(),
                  app_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected unresolved module-qualified reference "
                             "compile to return a report");
  expect(report->error_count > 0, "expected unresolved module-qualified "
                                  "reference to fail semantic resolution");
  expect(report->modules.size() == 2,
         "expected unaffected modules to still emit metadata");
  expect(report->diagnostics.find(
             "module-qualified reference `package.tools.missing` does not "
             "resolve from module `package.tools.app`") != std::string::npos,
         "expected unresolved module-qualified reference diagnostic");
}

/// Verify that every import that names nothing fails, whether or not its root
/// module belongs to the session. This one has no standard library.
auto test_compile_sources_reports_unresolved_session_import() -> void {
  auto temp = make_temp_dir();
  auto package_source = temp.path / "package.cn";
  auto tools_source = temp.path / "package_tools.cn";
  auto app_source = temp.path / "package_tools_app.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(package_source,
             read_program("compile_sources_resolves_session_imports_1.cn"));
  write_file(
      tools_source,
      read_program(
          "compile_sources_reports_unresolved_qualified_type_path_2.cn"));
  write_file(
      app_source,
      read_program("compile_sources_reports_unresolved_session_import_3.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {package_source.string(), tools_source.string(),
                  app_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected unresolved in-session import to return a report");
  expect(report->error_count == 2,
         "expected both imports that name nothing to fail");
  expect(report->modules.size() == 2,
         "expected unaffected session modules to still emit metadata");
  expect(report->diagnostics.find(
             "module `package.tools` has no member named `missing`") !=
             std::string::npos,
         "expected missing-import-member diagnostic");
  expect(report->diagnostics.find("there is no module named `std`") !=
             std::string::npos,
         "expected the import of an unknown root module to be reported");
}

/// Verify that in-session imports honor child-module visibility across files.
auto test_compile_sources_reports_inaccessible_session_import() -> void {
  auto temp = make_temp_dir();
  auto package_source = temp.path / "package.cn";
  auto tools_source = temp.path / "package_tools.cn";
  auto secret_source = temp.path / "package_secret.cn";
  auto other_source = temp.path / "package_other.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      package_source,
      read_program("compile_sources_reports_inaccessible_session_import_1.cn"));
  write_file(
      tools_source,
      read_program("compile_sources_reports_inaccessible_session_import_2.cn"));
  write_file(
      secret_source,
      read_program("compile_sources_reports_inaccessible_session_import_3.cn"));
  write_file(
      other_source,
      read_program("compile_sources_reports_inaccessible_session_import_4.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {package_source.string(), tools_source.string(),
                  secret_source.string(), other_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(),
         "expected inaccessible in-session import to return a report");
  expect(report->error_count > 0,
         "expected inaccessible in-session import to fail");
  expect(report->modules.size() == 3,
         "expected unaffected session modules to still emit metadata");
  expect(report->diagnostics.find("module `package.tools.secret` is not "
                                  "visible from module `package.other`") !=
             std::string::npos,
         "expected inaccessible-import diagnostic");
  expect(report->diagnostics.find("restricted module declaration") !=
             std::string::npos,
         "expected related declaration label");
}

/// `--build` links its object file against the AOT panic/heap runtime
/// archives (`find_bazel_archive`, `cli.cpp`) with a plain `cc "<obj>"
/// "<panic_archive>" "<heap_archive>" -o "<out>"` invocation — `cc` alone
/// doesn't pull in libc++, so any program whose object file actually
/// references a symbol from either archive (any heap type, checked-
/// arithmetic panic, or intrinsic call) used to fail to link with pages of
/// undefined `std::__1::*`/`operator new`/`__cxa_*` symbols. Regression
/// test for switching that invocation to `c++`: builds a struct-returning
/// program (forces a real `cinder_heap_alloc` reference, so this is a
/// meaningful link, not one the linker trivially no-ops because nothing in
/// the object file needs either archive), then actually runs the produced
/// executable as a real child process and checks its exit code — proving
/// this is a real, linkable, runnable native binary, not just that
/// `--build` reported success.
auto test_build_links_and_runs_a_heap_using_program() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_struct.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_struct_bin";

  write_file(source_path,
             read_program("build_links_and_runs_a_heap_using_program.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0, "expected valid source to compile cleanly");
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  const auto exit_status = std::system(output_path.string().c_str());
  expect(exit_status != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(exit_status) == 42,
         "expected main()'s point{x:1,y:41}.x + .y == 42");
#endif
}

/// An out-of-range index terminates the built program the same way for
/// every container, with the same message and the same exit status.
///
/// This is the only level at which a bounds violation is observable at all.
/// It is fatal by design (`bytecode::is_fatal`, `src/bytecode/panic.h`):
/// there is nothing a program can do about having been wrong about a
/// container's extent, so neither tier unwinds to its host for one — the
/// bytecode VM and the JIT terminate through `raise_panic`, an AOT binary
/// through `cinder_codegen_panic`/`cinder_rt_panic`. A harness embedding either
/// tier therefore cannot catch it, which is why
/// `bytecode_compiler/compile_test.cpp` and `llvm_codegen/codegen_test.cpp`
/// assert the bounds *decision* through `get_mut` instead, and the
/// termination itself is checked here by running a real child process.
///
/// Both containers are covered because they reach it by different routes:
/// `array[T, N]` through a compiler-emitted bounds check, `list[T]` through
/// ordinary Cinder calling `std.panic.panic` (`src/std/list.cn`). They used
/// to disagree — the array unwound with a catchable
/// `panic_reason::index_out_of_bounds` while the list aborted — so asserting
/// them together is the point, not duplication.
auto check_out_of_bounds_index_terminates(std::string_view label,
                                          const std::string &program) -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "oob.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "oob_bin";

  write_file(source_path, program);

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  // `xs[i]` on a `list` dispatches into `src/std/list.cn`, so the session
  // needs the stdlib the real driver (`main.cpp`) always injects.
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         std::format("[{}] expected an out-of-range index to be a runtime "
                     "error, not a compile-time one: {}",
                     label, report->diagnostics));
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("[{}] expected `--build` to link successfully: {}", label,
                     report->build->message));

  // stderr is where the panic message goes; fold it into the pipe so it can
  // be read, and so the test's own output stays clean.
  const auto command = std::format("{} 2>&1", output_path.string());
  auto *pipe = popen(command.c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);

  expect(output.find("index out of bounds") != std::string::npos,
         std::format("[{}] expected the panic message on stderr, got: `{}`",
                     label, output));
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(close_status) == cinder::bytecode::k_panic_exit_code,
         std::format("[{}] expected a panic to leave exit status {}, got {}",
                     label, cinder::bytecode::k_panic_exit_code,
                     WEXITSTATUS(close_status)));
#else
  expect(close_status != 0,
         std::format("[{}] expected an out-of-range index to terminate the "
                     "program, not to return normally",
                     label));
#endif
}

/// Runs `program` through the bytecode VM in a forked child and returns its
/// exit status.
///
/// Forked because the thing being checked is that the VM *does not* hand a
/// bounds violation back to its host: `raise_panic` terminates the process
/// for a fatal reason, so a harness calling `compile_sources` directly would
/// die with it. The child absorbs that, and the parent reads the status.
/// The AOT half above cannot substitute for this — `cinder_codegen_panic`'s
/// AOT copy terminates for every reason, so a built binary would keep
/// passing even if the in-process tiers went back to unwinding.
auto run_in_forked_child(const std::string &program) -> int {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "oob_run.cn";
  auto metadata_dir = temp.path / "meta";
  write_file(source_path, program);

  std::fflush(nullptr); // Don't let the child re-flush the parent's buffers.
  const auto child = fork();
  expect(child != -1, "expected to fork a child to run the VM in");
  if (child == 0) {
    cinder::driver::cli_config cfg{
        .program_name = "cinder",
        .sources = {source_path.string()},
        .metadata_dir = metadata_dir.string(),
        .show_help = false,
        .run = true,
    };
    cinder::driver::inject_stdlib_prelude(cfg);
    (void)freopen("/dev/null", "w", stderr);
    (void)cinder::driver::compile_sources(cfg, false);
    // Reached only if the VM handed the panic back instead of terminating.
    _exit(0);
  }
  auto status = 0;
  expect(waitpid(child, &status, 0) == child, "expected to reap the child");
  return status;
}

/// A panic in a task unwinds to the scheduler on both tiers: the sibling that
/// is cancelled runs its drops, and the process ends with the panic status and
/// one report only once it has stopped.
auto test_panic_in_task_stops_siblings_then_exits() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "panic_in_task.cn";
  auto output_path = temp.path / "panic_in_task_bin";
  write_file(source_path, read_program("panic_in_task_stops_siblings.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = (temp.path / "meta").string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);
  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value() && report->build.has_value() &&
             report->build->succeeded,
         "expected the panicking task program to build");

  auto *pipe = popen(std::format("{} 2>&1", output_path.string()).c_str(),
                     "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  expect(WEXITSTATUS(close_status) == cinder::bytecode::k_panic_exit_code,
         std::format("expected status {}, got {}: `{}`",
                     cinder::bytecode::k_panic_exit_code,
                     WEXITSTATUS(close_status), output));
  const auto first = output.find("panic: boom");
  expect(first != std::string::npos,
         std::format("expected the panic message, got: `{}`", output));
  expect(output.find("panic: boom", first + 1) == std::string::npos,
         std::format("expected one panic report, got: `{}`", output));
  expect(
      output.find("sibling unwound") != std::string::npos,
      std::format("expected the sibling to run its drops, got: `{}`", output));
  expect(output.find("main ran on") == std::string::npos,
         std::format("expected the panic to reach `main`, got: `{}`", output));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = (temp.path / "meta").string(),
      .show_help = false,
      .run = true,
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value() && run_report->run.has_value() &&
             run_report->run->panicked,
         "expected the VM to report the panic to its host");
}

// Native only: the VM keeps its frames on the heap and stops at its own depth
// limit, so it never meets the worker's stack.
auto test_build_task_has_the_stack_of_the_main_thread() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "deep_stack_in_task.cn";
  auto output_path = temp.path / "deep_stack_in_task_bin";
  write_file(source_path, read_program("deep_stack_in_task.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = (temp.path / "meta").string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);
  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value() && report->build.has_value() &&
             report->build->succeeded,
         "expected the deep stack program to build");

  auto *pipe = popen(std::format("{} 2>&1", output_path.string()).c_str(),
                     "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  pclose(pipe);
  expect(output.find("total 100001") != std::string::npos,
         std::format("expected `total 100001`, got: `{}`", output));
}

auto test_blocking_wait_in_a_task_finishes_on_both_tiers() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "blocking_wait_in_task.cn";
  auto output_path = temp.path / "blocking_wait_in_task_bin";
  write_file(source_path, read_program("blocking_wait_in_task.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = (temp.path / "meta").string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);
  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value() && report->build.has_value() &&
             report->build->succeeded,
         "expected the blocking wait program to build");

  auto *pipe = popen(std::format("{} 2>&1", output_path.string()).c_str(),
                     "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  pclose(pipe);
  expect(output.find("total 41") != std::string::npos,
         std::format("expected `total 41`, got: `{}`", output));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = (temp.path / "meta").string(),
      .show_help = false,
      .run = true,
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value() && run_report->run.has_value() &&
             !run_report->run->panicked,
         "expected the VM to finish the blocking wait program");
}

auto test_out_of_bounds_index_terminates_for_every_container() -> void {
  check_out_of_bounds_index_terminates(
      "array",
      read_program("out_of_bounds_index_terminates_for_every_container_1.cn"));
  check_out_of_bounds_index_terminates(
      "list",
      read_program("out_of_bounds_index_terminates_for_every_container_2.cn"));

  // The same two programs through the bytecode VM, which is where the
  // fatal-vs-catchable decision actually lives (`bytecode::raise_panic`).
  for (const auto &[label, program] :
       std::vector<std::pair<std::string_view, std::string>>{
           {"array (vm)",
            read_program(
                "out_of_bounds_index_terminates_for_every_container_1.cn")},
           {"list (vm)",
            read_program(
                "out_of_bounds_index_terminates_for_every_container_2.cn")}}) {
    const auto status = run_in_forked_child(program);
#ifdef WEXITSTATUS
    expect(WIFEXITED(status) != 0,
           std::format("[{}] expected the VM to exit, not to be signalled",
                       label));
    expect(WEXITSTATUS(status) == cinder::bytecode::k_panic_exit_code,
           std::format("[{}] expected the VM to terminate with status {} "
                       "rather than hand the panic back to its host; got {}",
                       label, cinder::bytecode::k_panic_exit_code,
                       WEXITSTATUS(status)));
#else
    expect(status != 0,
           std::format("[{}] expected the VM to terminate", label));
#endif
  }
}

/// `&mut v[i]` on a user type implementing `std.traits.index_mut`
/// dispatches to `at_mut`, whose `&mut T` result is written through on both
/// tiers. This needs the full driver rather than `codegen_stress_test`'s
/// corpus, which checks a single file with no stdlib injected and so has no
/// `index`/`index_mut` traits to dispatch against (see
/// `test_run_ord_dispatch_translates_ordering_to_bool` for the same
/// constraint on a different trait).
auto test_run_index_mut_dispatches_to_at_mut() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_index_mut.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_index_mut_bin";

  write_file(source_path,
             read_program("run_index_mut_dispatches_to_at_mut.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected the index_mut program to compile cleanly");
  expect(run_report->run.has_value(), "expected a run outcome to be recorded");
  expect(run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == 50,
         "expected the bytecode VM's exit code to be 10 * 5 == 50");

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value(),
         "expected compile driver to return a report");
  expect(build_report->build.has_value(),
         "expected a build outcome to be recorded");
  expect(build_report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     build_report->build->message));

  const auto exit_status = std::system(output_path.string().c_str());
  expect(exit_status != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(exit_status) == 50,
         "expected the linked executable's exit code to be 10 * 5 == 50");
#endif
}

/// `&v[i]` on a user type implementing `std.traits.index_ref` — the
/// read-only mirror of `test_run_index_mut_dispatches_to_at_mut` above.
/// Dispatches to `at_ref`, whose `&T` result is read through on both tiers.
/// Needs the full driver for the same reason as the `index_mut` test: `codegen_stress_test`'s corpus has no stdlib
/// injected, so no `index`/`index_ref` traits to dispatch against.
auto test_run_index_ref_dispatches_to_at_ref() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_index_ref.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_index_ref_bin";

  write_file(source_path, read_program("run_index_ref_dispatches_to_at_ref.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected the index_ref program to compile cleanly");
  expect(run_report->run.has_value(), "expected a run outcome to be recorded");
  expect(run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == 35,
         "expected the bytecode VM's exit code to be 7 * 5 == 35");

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value(),
         "expected compile driver to return a report");
  expect(build_report->build.has_value(),
         "expected a build outcome to be recorded");
  expect(build_report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     build_report->build->message));

  const auto exit_status = std::system(output_path.string().c_str());
  expect(exit_status != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(exit_status) == 35,
         "expected the linked executable's exit code to be 7 * 5 == 35");
#endif
}

/// Two files of one module may each have a `file def` of one name (chapter
/// 12). Each file reaches its own by a bare call, a qualified one, a method
/// call and as a value, whether the function is generic, unannotated or
/// compile-time, and both backends keep the two apart.
auto test_file_functions_of_one_name() -> void {
  auto temp = make_temp_dir();
  auto other_path = temp.path / "other.cn";
  auto main_path = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "file_functions_bin";

  write_file(other_path,
             read_program("file_functions_of_one_name_1.cn"));
  write_file(main_path,
             read_program("file_functions_of_one_name_2.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_path.string(), other_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected each file to have its own `helper`: " +
             run_report->diagnostics);
  expect(run_report->run.has_value(), "expected a run outcome to be recorded");
  expect(run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == 163,
         std::format("expected the VM to call each file's own functions and "
                     "give 14 + 149, got {}",
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = {main_path.string(), other_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };

  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value(),
         "expected compile driver to return a build report");
  expect(build_report->build.has_value(),
         "expected a build outcome to be recorded");
  expect(build_report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     build_report->build->message));

  const auto exit_status = std::system(output_path.string().c_str());
  expect(exit_status != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(exit_status) == 163,
         "expected the native program to give 14 + 149 as well");
#endif
}

/// A function imported from another module and used as a *plain value* —
/// bound to a `let` of `fn` type, and passed as a call argument — rather
/// than called directly. Both uses used to type-check and then fail in
/// lowering with "reference to `target` is not a local binding", because
/// `semantic::checker::resolve_ident`'s import/wildcard branches returned
/// the function's type without recording *which* declaration, in which
/// module, they had resolved — so `hir::lower_ident` built an
/// `hir_local_ref` with no `owner_module` and both backends looked the name
/// up under the *referencing* module's key and found nothing. The identical
/// construct on a same-module function, or a lambda literal, always worked,
/// which is what made this look like a checker gap rather than a lowering
/// one. The checker's `resolved_fn_values` closes it, mirroring
/// `resolved_callees` for the call case.
///
/// Runs the program on both tiers (the bytecode VM and a linked native
/// binary) and asserts the computed value, not just that compilation
/// succeeded: the exit code is `twice(target()) == 14`, so a reference that
/// silently resolved to the wrong function would still be caught.
auto test_cross_module_function_used_as_a_value() -> void {
  auto temp = make_temp_dir();
  auto inner_path = temp.path / "inner.cn";
  auto main_path = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "fn_value_bin";

  write_file(inner_path,
             read_program("cross_module_function_used_as_a_value_1.cn"));
  write_file(main_path,
             read_program("cross_module_function_used_as_a_value_2.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_path.string(), inner_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected a bare cross-module function value to compile cleanly: " +
             run_report->diagnostics);
  expect(run_report->run.has_value(), "expected a run outcome to be recorded");
  expect(run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == 14,
         "expected the bytecode VM to reach `inner.twice` through a bare "
         "`target`/`twice` value reference and compute twice(target()) == 14");

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = {main_path.string(), inner_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };

  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value(),
         "expected compile driver to return a build report");
  expect(build_report->build.has_value(),
         "expected a build outcome to be recorded");
  expect(build_report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     build_report->build->message));

  const auto exit_status = std::system(output_path.string().c_str());
  expect(exit_status != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(exit_status) == 14,
         "expected the LLVM tier to agree with the VM: twice(target()) == 14");
#endif
}

/// The statics of one module read from another, in every way a static can be
/// asked for: borrowed whole and in part, called, followed through a reference,
/// and as a length in a type of either module or in a `static` expression. The
/// computed value is checked on both tiers.
auto test_statics_of_another_module() -> void {
  auto temp = make_temp_dir();
  auto lib_path = temp.path / "lib.cn";
  auto main_path = temp.path / "main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "statics_bin";

  write_file(lib_path,
             read_program("statics_of_another_module_1.cn"));
  write_file(main_path,
             read_program("statics_of_another_module_2.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_path.string(), lib_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  cinder::driver::inject_stdlib_prelude(run_cfg);
  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected the statics of another module to compile cleanly: " +
             run_report->diagnostics);
  expect(run_report->run.has_value(), "expected a run outcome to be recorded");
  expect(run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == 159,
         std::format("expected 159 from the bytecode VM, got {}",
                     run_report->run->exit_code));

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = {main_path.string(), lib_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };

  cinder::driver::inject_stdlib_prelude(build_cfg);
  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value(),
         "expected compile driver to return a build report");
  expect(build_report->build.has_value(),
         "expected a build outcome to be recorded");
  expect(build_report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     build_report->build->message));

  const auto exit_status = std::system(output_path.string().c_str());
  expect(exit_status != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(exit_status) == 159,
         "expected the LLVM tier to agree with the VM: 159");
#endif
}

/// The *module-qualified* spelling of the same thing: `inner.target` named
/// as a plain value through a whole-module import (`use outer.inner`) rather
/// than a member import that brings the bare name into scope. (Spelled out
/// in full from another root, `outer.inner.target` is rejected: `outer` is
/// not visible from `main` — spec "Visible Modules".) The
/// bare-name form above resolves through `resolve_ident`; a dotted path
/// parses as `module_path_expr` and goes through `infer_module_path` +
/// `hir::lower_module_path` instead, which recorded nothing and died with
/// "only a two-segment `value.field` path is lowered by the first milestone".
/// `infer_module_path` now records the resolution in `resolved_fn_values`
/// exactly as `resolve_ident` does, and `lower_module_path` reads it back.
///
/// This is what let `--test`'s synthesized runner drop its zero-arg lambda
/// wrappers (`driver/test_discovery.cpp`) — it names each discovered function
/// by a path through an import of the suite's module.
///
/// Asserts the computed value on both tiers (`twice(target()) == 14`), not
/// merely that it compiled, so a path that resolved to the wrong declaration
/// would still fail.
auto test_module_qualified_function_used_as_a_value() -> void {
  auto temp = make_temp_dir();
  auto inner_path = temp.path / "qualified_inner.cn";
  auto main_path = temp.path / "qualified_main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "qualified_fn_value_bin";

  write_file(inner_path,
             read_program("module_qualified_function_used_as_a_value_1.cn"));
  write_file(main_path,
             read_program("module_qualified_function_used_as_a_value_2.cn"));

  cinder::driver::cli_config run_cfg{
      .program_name = "cinder",
      .sources = {main_path.string(), inner_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto run_report = cinder::driver::compile_sources(run_cfg, false);
  expect(run_report.has_value(), "expected compile driver to return a report");
  expect(run_report->error_count == 0,
         "expected a module-qualified function value to compile cleanly: " +
             run_report->diagnostics);
  expect(run_report->run.has_value(), "expected a run outcome to be recorded");
  expect(run_report->run->succeeded,
         "expected `main` to run without panicking");
  expect(run_report->run->exit_code == 14,
         "expected the bytecode VM to reach `outer.inner.twice` through a "
         "qualified path value reference and compute twice(target()) == 14");

  cinder::driver::cli_config build_cfg{
      .program_name = "cinder",
      .sources = {main_path.string(), inner_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };

  auto build_report = cinder::driver::compile_sources(build_cfg, false);
  expect(build_report.has_value(),
         "expected compile driver to return a build report");
  expect(build_report->build.has_value(),
         "expected a build outcome to be recorded");
  expect(build_report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     build_report->build->message));

  const auto qualified_exit = std::system(output_path.string().c_str());
  expect(qualified_exit != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(qualified_exit) == 14,
         "expected the LLVM tier to agree with the VM on a qualified "
         "function-value path: twice(target()) == 14");
#endif
}

/// Same program as `test_build_links_and_runs_a_heap_using_program`, built
/// at `-O2` instead of the default `-O0` — proves `cli_config::opt_level`
/// actually reaches `llvm_codegen::emit_object_file`'s
/// `optimize_module` call and that a real `llvm::PassBuilder` pipeline
/// still produces a correct, linkable, runnable binary for a heap-using
/// program (struct construction/field access), not just a scalar one.
auto test_build_at_o2_still_links_and_runs_correctly() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_struct_o2.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_struct_o2_bin";

  write_file(source_path,
             read_program("build_links_and_runs_a_heap_using_program.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
      .opt_level = cinder::driver::optimization_level::o2,
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0, "expected valid source to compile cleanly");
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected `-O2 --compile` to link successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  const auto exit_status = std::system(output_path.string().c_str());
  expect(exit_status != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(exit_status) == 42,
         "expected -O2's main()'s point{x:1,y:41}.x + .y to still be 42");
#endif
}

/// Regression test for `spec/string-formatting-design.md` on the AOT/LLVM
/// backend specifically (the bytecode VM path is covered by
/// `src/testdata/std_test/string_interpolation.cn`): builds and actually
/// runs a program using several format styles, and checks its real stdout —
/// this is what caught two real bugs during development (an `if`/`else`
/// *expression* yielding `str` failing LLVM codegen, and a `usize` literal
/// passed where `std.fmt`'s `fmt_radix_i64` declares a `uint8` parameter),
/// neither of which a VM-only or exit-code-only test would have surfaced.
auto test_build_links_and_runs_a_string_interpolation_program() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_interp.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_interp_bin";

  write_file(
      source_path,
      read_program("build_links_and_runs_a_string_interpolation_program.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected valid source to compile cleanly: " + report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  expect(close_status == 0, "expected the linked executable to exit cleanly");
  expect(output == "Hi, Alice!\nHex: 00ff\n",
         std::format("unexpected stdout from the interpolation program: `{}`",
                     output));
}

/// A closure drops the values moved into its environment on the LLVM tier
/// too: at the end of its own scope, in a callee it was passed to, and only
/// on the path that moved the value in (`std_test/closure_drops.cn` and
/// `drop_flags.cn` cover the VM).
auto test_build_closure_drops_its_captures() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_closure_drops.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_closure_drops_bin";

  write_file(source_path, read_program("build_closure_drops_its_captures.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected valid source to compile cleanly: " + report->diagnostics);
  expect(report->build.has_value() && report->build->succeeded,
         "expected `--build` to link successfully");

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  expect(close_status == 0, "expected the linked executable to exit cleanly");
  expect(output == "saw 1\ndrop 1\ndone\ndone\ndrop 1\ndrop 2\napplied 2\n",
         std::format("unexpected stdout from the closure-drop program: `{}`",
                     output));
}

/// Builds `source` with `--build`, runs the executable with stderr folded
/// into stdout, and returns its exit status and output.
auto build_and_run(const std::string &source, std::string_view label)
    -> std::pair<int, std::string> {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample.cn";
  auto output_path = temp.path / "sample_bin";
  write_file(source_path, source);
  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = (temp.path / "meta").string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);
  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value() && report->error_count == 0 &&
             report->build.has_value() && report->build->succeeded,
         std::format("[{}] expected `--build` to link: {}", label,
                     report.has_value() ? report->diagnostics : ""));
  auto *pipe = popen(std::format("{} 2>&1", output_path.string()).c_str(),
                     "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  return {WEXITSTATUS(close_status), output};
}

/// Task results and zero-sized owners on the LLVM tier (todo 20 and 29).
/// The corpus does not run a program that panics in the JIT, so 261 to 266
/// and 269 are checked on the VM only; this runs them as built executables.
/// `std_test/zero_sized_drops` prints each drop, so a missing or doubled one,
/// or one by the wrong owner, changes the output.
auto test_build_task_results_and_zero_sized_drops() -> void {
  static const auto std_dir = cinder::testing::find_test_data_dir("std_test");
  const auto [status, output] = build_and_run(
      cinder::testing::load_test_data_file(std_dir.string(),
                                           "zero_sized_drops.cn"),
      "zero_sized_drops");
  const auto expected = cinder::testing::load_test_data_file(
      std_dir.string(), "zero_sized_drops.expected");
  expect(status == 0 && output == expected,
         std::format("unexpected zero-sized drops (status {}):\n{}", status,
                     output));

  static const auto corpus_dir =
      cinder::testing::find_test_data_dir("codegen_stress");
  const auto panics = [&](std::string_view file, std::string_view message) {
    const auto [code, text] = build_and_run(
        cinder::testing::load_test_data_file(corpus_dir.string(), file), file);
    expect(code == cinder::bytecode::k_panic_exit_code &&
               text.find(message) != std::string::npos,
           std::format("[{}] expected the panic `{}`, got status {}: `{}`",
                       file, message, code, text));
  };
  for (const auto *file : {"261_closure_owns_zero_sized_marker.cn",
                           "262_generator_owns_zero_sized_marker.cn",
                           "263_task_owns_zero_sized_marker.cn",
                           "264_task_block_owns_zero_sized_marker.cn",
                           "265_call_moves_zero_sized_marker.cn",
                           "266_unread_task_result_dropped.cn"}) {
    panics(file, "panic: marker dropped");
  }
  panics("269_await_lent_error_panics.cn", "has lent out");
}

/// `--run`'s exit code should mirror whatever the executed function
/// returned (mirroring any other process's `main` return value), and the
/// rendered summary should stay silent on a clean run unless
/// `--show-compile-details` was requested — `main.cpp`'s job is to turn
/// `run_outcome::exit_code` into the process exit status and to skip
/// printing `render_compile_summary`'s output when it comes back empty;
/// this test covers the `compile_sources`/`render_compile_summary` half of
/// that contract directly.
auto test_run_reports_exit_code_and_silent_summary() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_exit.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("run_reports_exit_code_and_silent_summary.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0, "expected valid source to compile cleanly");
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded, "expected `main` to run without panicking");
  expect(report->run->exit_code == 42,
         "expected the run's exit code to match main()'s returned value");

  auto quiet_summary = cinder::driver::render_compile_summary(*report);
  expect(quiet_summary.empty(),
         "expected a clean run's summary to be silent by default");

  auto detailed_summary = cinder::driver::render_compile_summary(*report, true);
  expect(detailed_summary.find("main() -> 42") != std::string::npos,
         "expected --show-compile-details to include the run's return value");
}

/// A function's declared return type is resolved once, in the file where
/// the function itself is written, but every external call site used to
/// re-resolve that same return-type AST node from scratch under its *own*
/// module's imports (`signature_return_type` inside
/// `check_call`'s non-generic path never swapped `file_id_` to
/// the callee's declaring file). A return type naming a type the callee's
/// module only reached via `use` (`def make() -> option[foo]` over `use
/// other.foo`) then resolved to `option[_]` for every caller outside that
/// module, and reached lowering with no concrete type at all
/// ("could not lower module ... no concrete checked type is available").
/// The call still type-checked cleanly, so only an executed run — not a
/// clean-compile assertion — can catch a regression here.
auto test_run_resolves_call_return_type_naming_a_transitively_used_type()
    -> void {
  auto temp = make_temp_dir();
  auto shape_source = temp.path / "shapes.cn";
  auto factory_source = temp.path / "factory.cn";
  auto main_source = temp.path / "sample_main.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(shape_source, read_program("run_resolves_call_return_type_naming_"
                                        "a_transitively_used_type_1.cn"));
  write_file(factory_source,
             read_program("run_resolves_call_return_type_naming_a_transitively_"
                          "used_type_2.cn"));
  write_file(main_source, read_program("run_resolves_call_return_type_naming_a_"
                                       "transitively_used_type_3.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {shape_source.string(), factory_source.string(),
                  main_source.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected cross-module option-returning call to check cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded, "expected `main` to run without panicking");
  expect(report->run->exit_code == 42,
         "expected the call's inferred return type to carry through "
         "lowering as `option[point]`, not `option[_]`");
}

/// `std.algo.max_by[I, T](it: I, cmp: fn(&T, &T) -> ordering) -> option[T]
/// where I: iterator[T]` has two sources for `T`: `cmp`'s own signature, and
/// the `where I: iterator[T]` bound. Which one wins becomes the runtime
/// representation the whole `max_by` instance is compiled against.
///
/// This used to run `nums.iter().max_by(cmp_int)` with an `int32`-typed
/// comparator over a `&int32`-yielding iterator, which type-checked only
/// because a function type let a reference meet its target; the instance
/// then read addresses as numbers. Function types now have to agree exactly
/// on references (`report_fn_value_reference_mismatch.cn`), so the sample
/// iterates values and compares through references. Asserting the exit code,
/// not just a clean compile, is what makes it able to fail.
auto test_run_generic_bound_solves_t_over_conflicting_argument() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_max_by.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      source_path,
      read_program("run_generic_bound_solves_t_over_conflicting_argument.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `max_by` with a `fn(&int32, &int32)` comparator to "
         "compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 5,
         std::format("expected max([3, 1, 4, 1, 5]) == 5, got {}",
                     report->run->exit_code));
}

/// `<`/`<=`/`>`/`>=` had no dispatch mechanism at all for a non-scalar
/// operand — `check.cpp`'s own comment on `infer_comparison` said so
/// (`wire_dispatch` was passed `false` for every comparison but `==`/`!=`):
/// unlike arithmetic operators and equality, `ord` was type-checked (any
/// `ord`-implementing type could sit on either side of `<`) but never wired
/// to a real call, so lowering fell through to the scalar-only bytecode
/// path and failed with "no scalar bytecode representation" for anything
/// but a builtin number.
///
/// `wire_ord_dispatch` (`check.cpp`) now finds the operand's real `cmp`
/// method (the trait's method is `cmp`, not `ord` — the one place the
/// existing same-name-as-trait shortcut `require_operand_trait` uses
/// doesn't hold) and `hir::lower_binary` translates its `ordering` result to
/// `bool` via a synthesized match, mirroring how `lower_try` already
/// synthesizes a match over `option`/`result`. Exercises all four operators
/// against both an unequal and an equal pair, since `<=`/`>=` are the ones
/// `is_equality`'s sibling path could get backwards (`@equal` has to read as
/// true for `<=`/`>=` and false for `<`/`>`) — a computed `bool` per operator
/// is what makes that distinction actually testable, not just "compiles".
auto test_run_ord_dispatch_translates_ordering_to_bool() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_ord.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("run_ord_dispatch_translates_ordering_to_bool.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `<`/`<=`/`>`/`>=` against an `ord`-implementing struct to "
         "compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 111111,
         std::format("expected a<b, a<=b, b>a, b>=a, a<=c, a>=c true and "
                     "a<c, a>c false (score 111111), got {}",
                     report->run->exit_code));
}

/// `std.string`'s new `cmp` (backing `ord for str` via `wire_ord_dispatch`)
/// is the one piece the general dispatch mechanism above can't exercise on
/// its own: it needs a real `rt_str_cmp` intrinsic, wired through both the
/// bytecode VM's dispatch table (`src/bytecode/vm.cpp`) and the LLVM tier's
/// C-ABI wrapper (`src/runtime/string.cpp`), on top of the shared
/// `cinder::runtime::str_compare` algorithm (`string_ops.cpp`). Runs `max()`
/// over `list[str]` — the exact construct `demo/algorithm-max.cn` needed
/// and previously failed with "type `str` has no scalar bytecode
/// representation yet" — end to end, checking the actual winning string
/// rather than just a clean compile.
auto test_run_str_ord_dispatch_supports_lexicographic_max() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_str_max.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      source_path,
      read_program("run_str_ord_dispatch_supports_lexicographic_max.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `max()` over `list[str]` to compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 1,
         std::format("expected max([\"apple\", \"banana\", \"cherry\"]) == "
                     "\"cherry\", got exit code {}",
                     report->run->exit_code));
}

/// A contract the compiler can neither prove nor refute is enforced where it
/// always could be: at run time. `--no-contract-checks` is the one thing that
/// takes that enforcement away — the spec's release elision, and the
/// programmer's assertion that the contract holds by other means.
auto test_run_enforces_unproven_contract_unless_disabled() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_contract.cn";
  auto metadata_dir = temp.path / "meta";

  // `opaque` hides the argument from the reasoning solver, so the call is
  // neither proved nor refuted at compile time.
  write_file(source_path,
             read_program("run_enforces_unproven_contract_unless_disabled.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto checked = cinder::driver::compile_sources(cfg, false);
  expect(checked.has_value(), "expected compile driver to return a report");
  expect(checked->error_count == 0,
         "expected an unprovable contract to compile cleanly: " +
             checked->diagnostics);
  expect(checked->run.has_value(), "expected a run outcome to be recorded");
  expect(!checked->run->succeeded,
         "expected the violated precondition to panic at run time");
  expect(checked->run->message.find("precondition violated") !=
             std::string::npos,
         "expected the panic to name the broken precondition: " +
             checked->run->message);

  cfg.contract_checks = false;
  auto elided = cinder::driver::compile_sources(cfg, false);
  expect(elided.has_value(), "expected compile driver to return a report");
  expect(elided->run.has_value(), "expected a run outcome to be recorded");
  expect(elided->run->succeeded,
         "expected `--no-contract-checks` to drop the check entirely, letting "
         "the same call run: " +
             elided->run->message);
  expect(elided->run->exit_code == -4,
         "expected the unchecked call to compute half(-8) == -4");
}

/// M4 end-to-end check: a `static let` bound to a quoted expression
/// (`` `(...)` ``), spliced back into `main`'s body with `~`, must actually
/// execute the quoted arithmetic under `--run` — not just type-check. This
/// is the first runnable program exercising quote/splice reification
/// (`checker::infer_expr`'s `splice_expr` case grafting the fragment,
/// `hir::lower`'s new `splice_expr` case following `spliced_fragments`).
auto test_run_executes_spliced_quoted_expression() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_splice.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path, "module sample\n"
                          "static let doubled: expr = `(21 + 21)`\n"
                          "def main() -> int32:\n"
                          "  return ~doubled\n");

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected a spliced quoted expression to compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded, "expected `main` to run without panicking");
  expect(report->run->exit_code == 42,
         "expected `~doubled` to splice in `21 + 21` and actually execute "
         "it, returning 42");
}

/// M4.5 end-to-end check: `expr.lit(42)` — the AST-builder intrinsic that
/// programmatically constructs a new `expr` quote value, rather than
/// capturing existing syntax with `` `(...)` `` — must actually execute
/// once spliced back in, mirroring `test_run_executes_spliced_quoted_
/// expression` for M4's backtick-quote case.
auto test_run_executes_spliced_builder_constructed_expression() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_builder_splice.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      source_path,
      read_program("run_executes_spliced_builder_constructed_expression.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected a spliced `expr.lit`-built expression to compile "
         "cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded, "expected `main` to run without panicking");
  expect(report->run->exit_code == 42,
         "expected `~built` to splice in the `expr.lit(42)`-constructed "
         "fragment and actually execute it, returning 42");
}

/// M4.6 end-to-end check: `~make_show_impl()` at module top level — item-
/// level splice — must inject a real `impl show for point` that later
/// checking, method lookup, and lowering all see, so `p.show()` actually
/// executes the spliced method's body under `--run`. Proves `semantic::
/// checker::resolve_item_splices` (evaluated before `build_method_table`/
/// `validate_impl_coherence`, so the injected impl participates in
/// coherence/method-table bookkeeping exactly like one written directly in
/// source) and `hir::lower_module`'s new `synthesized_item_splices` walk.
auto test_run_executes_item_level_splice_injected_impl() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_item_splice.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path, "module sample\n"
                          "type point = { x: int32 }\n"
                          "trait show:\n"
                          "    def show(self) -> int32\n"
                          "static def make_show_impl() -> def_expr:\n"
                          "    return `(impl show for point:\n"
                          "        def show(self) -> int32:\n"
                          "            return 42)`\n"
                          "~make_show_impl()\n"
                          "def main() -> int32:\n"
                          "  let p = point{x: 1}\n"
                          "  return p.show()\n");

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected an item-level splice injecting `impl show for point` to "
         "compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded, "expected `main` to run without panicking");
  expect(report->run->exit_code == 42,
         "expected `p.show()` to call the item-splice-injected method and "
         "actually execute it, returning 42");
}

/// A lambda whose body is a string interpolation capturing an outer local.
/// Interpolation desugars into calls to `std.fmt` helpers whose callees are
/// `hir_local_ref`s to module-level functions; `free_variables` reports those
/// globals alongside the genuinely-captured `prefix`, and both backends must
/// filter the globals out of the closure environment (otherwise lowering fails
/// with "a captured variable could not be found"). Needs the full `std`
/// session (unlike the std-free corpus sibling `036_lambda_captures_local_not_
/// global.cn`), so it runs here through `compile_sources`. `g(42)` yields
/// "n=42", whose length is 4.
auto test_run_lambda_body_string_interpolation_captures() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_lambda_interp.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("run_lambda_body_string_interpolation_captures.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  // String interpolation desugars against `std.fmt`, so this program needs the
  // auto-imported prelude/stdlib that `main.cpp` injects for real invocations
  // (`compile_sources` compiles exactly the sources it is handed).
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected a lambda whose body interpolates a captured local to "
         "compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 4,
         "expected the interpolating lambda to render \"n=42\" (length 4), "
         "capturing `prefix` while resolving the `std.fmt` helpers directly");
}

/// End-to-end check that a hand-rolled type implementing the *real*
/// `std.iter.iterator[T]` trait drives a `for` loop. `check_body_node`'s
/// `for_stmt` case records the resolved `next` dispatch and `hir::lower_
/// iterator_loop` desugars `for x in it: ...` into `while let @some(x) =
/// it.next(): ...`; `next(mut self)` mutates the handle each pass. Needs the
/// full `std` session for `std.iter`, so it runs here (unlike the std-free
/// corpus sibling `037_user_iterator_for_loop.cn`, which defines its own
/// `iterator` trait). Sum of 0..5 == 10.
auto test_run_for_loop_over_user_std_iterator() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_user_iterator.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("run_for_loop_over_user_std_iterator.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected a for-loop over a user `std.iter.iterator` to compile "
         "cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 10,
         "expected `for x in it` over a 0..5 counter iterator to sum to 10");
}

/// A free function generic over *types* is monomorphized once per concrete
/// type its call sites solve for (`identity$int32`, `choose$int32`) and then
/// runs — the template that used to fail lowering wholesale now reaches a
/// backend through its instances (`name_generic_call`).
auto test_run_type_generic_free_function() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_type_generic.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path, read_program("run_type_generic_free_function.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected a type-generic free function to compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 40,
         "expected identity(7) + choose(true,30,99) + choose(false,1,3) = 40");
}

/// M5 end-to-end check: hygiene must prevent a spliced `let` from
/// *clobbering* a splice-site binding of the same name, not just avoid a
/// compile error. `main` binds its own `temp` to `1`, then splices a quoted
/// `let temp: int32 = 99` right after it — `check_body_node`'s `splice_stmt`
/// case reuses the enclosing scope (no push), so without hygiene the
/// spliced `let` would silently rebind `temp` in that same scope, and
/// `return temp` would come back `99`, not `1`. `comptime::
/// rename_internal_bindings` (`hygiene.cpp`) renames the fragment's own
/// `temp` to a fresh synthetic name before it's ever spliced, so the two
/// bindings coexist independently — proven here by checking the actual
/// runtime value, which a mere "compiles without error" check couldn't
/// distinguish from the old, unhygienic behavior.
auto test_run_hygiene_prevents_spliced_let_from_clobbering_splice_site()
    -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_hygiene.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path, "module sample\n"
                          "static let make_temp: stmt = `let temp: int32 = "
                          "99`\n"
                          "def main() -> int32:\n"
                          "  let temp: int32 = 1\n"
                          "  ~make_temp\n"
                          "  return temp\n");

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected splicing a quoted `let temp = 99` next to an existing "
         "`temp` binding to compile cleanly under hygiene: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded, "expected `main` to run without panicking");
  expect(report->run->exit_code == 1,
         "expected `main`'s own `temp` (1) to survive the spliced `let "
         "temp = 99` untouched — hygiene renamed the spliced binding, so "
         "it didn't clobber the splice site's `temp`");
}

/// M6 end-to-end check: `point.field_count()` (`comptime::
/// try_eval_type_reflection_call`, `reflect.cpp`) must actually reflect
/// `point`'s real field count at compile time, and that value must reach a
/// runnable program — routed here through `expr.lit(...)` (M4.5) +
/// `~splice` (M4), the same proven "compile-time value becomes real code"
/// path `test_run_executes_spliced_builder_constructed_expression` already
/// exercises, with reflection just supplying the argument. (A bare scalar
/// `static let` referenced by *plain name*, with no splice at all, is a
/// separate path — see `test_run_scalar_static_let_referenced_by_name`.)
auto test_run_reflects_struct_field_count_into_runtime_constant() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_reflect.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(
      source_path,
      read_program("run_reflects_struct_field_count_into_runtime_constant.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `expr.lit(point.field_count())` spliced into `main` to "
         "compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded, "expected `main` to run without panicking");
  expect(report->run->exit_code == 3,
         "expected `point.field_count()` to reflect `point`'s real 3 "
         "fields (x, y, z) and for that value to reach `main` at runtime "
         "via the spliced literal");
}

/// A scalar `static let` referenced by plain name (no `~splice`, no
/// `expr`/`stmt` quote type at all — just an ordinary `int32` constant)
/// from an unrelated runtime function used to fail at *bytecode
/// compilation*, not at type-checking: `hir::lower_ident` had no route to
/// a runtime representation for it (neither a real local — no `let`/
/// parameter ever declared one — nor a function), so it emitted an
/// unresolvable `hir_local_ref` and `bytecode_compiler` rejected it with
/// "reference to `count` is not a local binding". `semantic::checker::
/// resolve_ident` now evaluates the binding eagerly (via `comptime::
/// evaluator`, exactly like any other compile-time constant) and records
/// a synthesized literal for `hir::lower_ident` to embed directly — this
/// is the fix, proven end-to-end here rather than just documented as a
/// known gap. `point.field_count()` doubles as the value source so this
/// also covers reflection reaching runtime through the *simpler*, more
/// natural path (no explicit `expr.lit`/`~splice` needed at all).
auto test_run_scalar_static_let_referenced_by_name() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_scalar_static_let.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("run_scalar_static_let_referenced_by_name.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected a scalar `static let count: int32 = point.field_count()` "
         "referenced by plain name from `main` to compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded, "expected `main` to run without panicking");
  expect(report->run->exit_code == 3,
         "expected `return count` to embed `count`'s compile-time-evaluated "
         "value (3) directly, with no splice syntax required");
}

/// Todo item 8 end-to-end check: a call to a `static def` from *ordinary*
/// (non-`static`) runtime code used to fail at bytecode compilation, not at
/// type-checking — `checker::register_comptime_globals` marks every free
/// top-level `static def` compile-time-only, and `hir::lower_module`'s
/// const-generic-instance loop correctly skips lowering it, but nothing
/// took its place: an ordinary call site still lowered to a plain
/// `hir_call` naming an instance no compiled function backed, failing with
/// "call to `is_int32$T` could not be resolved to a function in this
/// compiled module". `checker::try_fold_comptime_only_call` now evaluates
/// such a call outright (the same way `static assert`/`static if` already
/// could) and splices the result in as a literal. Proven with two different
/// concrete instantiations from the same generic call site so a fold that
/// always returned `true` (or otherwise ignored the actual argument type)
/// would still be caught: only `classify(5)` should see `is_int32[int32]`
/// answer `true`.
auto test_run_static_def_call_from_ordinary_generic_body() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_static_def_call.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("run_static_def_call_from_ordinary_generic_body.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  // `T.name() == "int32"` compares strings, which needs `std.string`.
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected an ordinary generic function's body to call a "
         "comptime-only `static def` (`is_int32[T]()`) cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 42,
         "expected `classify(5)` to fold `is_int32[int32]()` to `true` and "
         "`classify(2.5)` to fold `is_int32[float64]()` to `false`, proving "
         "the fold reflects the real concrete type argument rather than a "
         "fixed answer");
}

/// A `static assert` in a generic function's body is copied into each
/// instance of the function. Two instances are made, so the copy runs twice.
auto test_static_assert_in_generic_function_body() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_static_in_generic.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("static_assert_in_generic_function_body.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->run.has_value() && report->run->succeeded &&
             report->run->exit_code == 84,
         "expected 84 from a generic function with a `static assert`: " +
             report->diagnostics);
}

/// M7 end-to-end check: `type ... deriving show` on a concrete struct now
/// gets a *real*, dynamically-derived `show()` method — not just a type
/// that happens to check `p.show(): str` with no runtime body, which is all
/// `deriving show` ever did before this milestone (`checker::
/// derived_method_result` only ever provided a result *type*, and the one
/// existing runtime path for it — string interpolation's implicit `.show()`
/// dispatch — explicitly refused to lower it: "this type's capability comes
/// only from `deriving`, which has no runtime body yet"). `checker::
/// resolve_deriving_traits` now splices `~derive_show[point]()`
/// (`src/std/deriving.cn`, module `std.derive`) in behind the scenes for
/// every concrete, struct-shaped `deriving show`, so `p.show()` here calls
/// a method built at
/// compile time from `point`'s own real field list via reflection
/// (`T.fields()`) and the AST-builder intrinsics — proven by checking the
/// program's actual stdout, not just its exit code, since only the real
/// formatted text (not just "did it compile") distinguishes a working
/// derivation from a lucky compile.
auto test_build_derives_show_via_deriving_clause() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_show.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_derive_show_bin";

  write_file(source_path,
             read_program("build_derives_show_via_deriving_clause.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `type point = {...} deriving show` to compile cleanly: " +
             report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  expect(close_status == 0, "expected the linked executable to exit cleanly");
  expect(
      output == "point { x: 3, y: 4 }\n",
      std::format("unexpected stdout from the derived `show()`: `{}`", output));
}

/// M7 follow-up ("make everything use the new style"): `eq` and `debug`
/// re-derived for real too, the same way `show` was — `checker::
/// resolve_deriving_traits` now splices in `derive_eq`/`derive_debug`
/// (`src/std/deriving.cn`) alongside `derive_show` for every trait named
/// in `deriving` that has one. `derive_eq`'s generated `def eq(self, other:
/// &self) -> bool` is what caught a real, independent, pre-existing bug in
/// *both* backends: field access through a `&self`-typed reference operand
/// (`other.x`) failed with "field access `.x` is only supported on struct
/// values" — confirmed with a hand-written `impl eq` with no comptime
/// involvement at all, so this wasn't specific to generated code. Root
/// cause: `bytecode_compiler::compile_field`/`llvm_codegen::compile_field`
/// looked up the field's byte offset directly against `field.object`'s
/// recorded type, which still carries the unstripped `&T` the checker
/// records (per `strip_refs`'s own doc comment in both files) — every other
/// call site already stripped refs before a type-kind-sensitive lookup;
/// these two didn't. Fixed by routing the `runtime::struct_field_offset`
/// lookup through `strip_refs` in both. `ord`/`hash` are deliberately not
/// covered here — `ordering` has no real variants or runtime representation
/// anywhere yet, and no builtin scalar implements `.hash()`; both still use
/// the old type-check-only `derived_method_result` path.
auto test_build_derives_eq_and_debug_via_deriving_clause() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_eq_debug.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_derive_eq_debug_bin";

  write_file(source_path,
             read_program("build_derives_eq_and_debug_via_deriving_clause.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `deriving show, eq, debug` to compile cleanly: " +
             report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  expect(output == "point { x: 3, y: 4 }\n",
         std::format("unexpected stdout from the derived `debug()`: `{}`",
                     output));
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(close_status) == 42,
         "expected `a.eq(&b)` true and `a.eq(&c)` false from the derived "
         "`eq()`, i.e. exit code 42");
#endif
}

/// spec/todo.md item 5: `deriving ord` used to type-check and then fail
/// lowering — `a.cmp(&b)` on a `deriving ord` type reported "no concrete
/// checked type is available for this node", because `ord` was excluded from
/// `k_real_derive_traits` and stayed on the type-check-only
/// `derived_method_result` path, which supplies a result *type* and no body.
/// `derive_ord` (`src/std/deriving.cn`) now folds the type's fields into a
/// lexicographic chain of `ord_cmp`/`ord_then` calls (`src/std/traits.cn`),
/// spliced in by `resolve_deriving_traits` like `show`/`eq`/`debug`.
///
/// The derived `cmp` is checked against computed answers rather than "it
/// compiles": a `cmp` that always returns `@equal` compiles perfectly, and so
/// does one that folds the fields in the wrong order. So every case below is
/// one a wrong-but-plausible derivation gets wrong —
///
///   * `a` vs `c` differ in the *first* field while the second points the
///     other way (`c.y` is below `a.y`), which catches a fold that ignores
///     `ord_then`'s short-circuit or runs the fields backwards;
///   * a `str` field, whose `<` has no builtin codegen and must dispatch to
///     `std.string`'s `str::cmp`;
///   * a struct field that itself derives `ord`, so the generated body has to
///     recurse through another generated body;
///   * a field-less struct, the fold's identity;
///   * `<`/`<=`/`>`/`>=` on the type, which route through `wire_ord_dispatch`
///     and previously had no `cmp` to find on a `deriving`-only type.
///
/// Each contributes one bit of the exit code, so a failure says which case
/// broke rather than only that something did. All eight is 255.
auto test_run_derives_ord_via_deriving_clause() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_ord.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("run_derives_ord_via_deriving_clause_1.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `deriving ord` to compile cleanly: " + report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 255,
         std::format("expected every derived-`ord` case to hold (255), got {}",
                     report->run->exit_code));
}

/// spec/todo.md item 5, generic half: `deriving` on a *generic* type produced
/// no runnable method body for any of its traits. `resolve_deriving_traits`
/// (`src/semantic/check.cpp`) bailed on `!decl.type_params.empty()`, because
/// every `derive_<trait>[T]()` in `src/std/deriving.cn` needs a single
/// concrete `T` to reflect over via `T.fields()`/`T.variants()` — so
/// `type wrap[T] = { value: T } deriving show` stayed on the type-check-only
/// `derived_method_result` path: `w.show()` type-checked and then failed
/// lowering with "no concrete checked type is available for this node".
///
/// Each *instantiation* now derives its own impl, lazily, the first time a
/// lookup on it needs one (`ensure_derived_instance_impls`). The cases below
/// are chosen so that a plausible-but-wrong implementation fails at least
/// one:
///
///   * `wrap[int32]` and `wrap[str]` in the same program (bits 1, 2). Two
///     instantiations of one declaration, each rendering its own field — the
///     single-impl-shared-by-every-`T` mistake renders one of them wrong or
///     fails to compile the second;
///   * `wrap[wrap[int32]]` (bit 4). The derived body reaches `show` on
///     another instantiation of the same generic *through string
///     interpolation*, which resolves through `interp_dispatch` rather than
///     through a call — a separate path that recorded the uncompiled
///     template and produced `wrap::show`, a name nothing was ever emitted
///     under. It is also the case that makes derivation re-enter itself:
///     deriving the outer instance checks a body that derives the inner one;
///   * `eq` (bit 8) and `ord` (bit 16), where `ord` is exercised both as
///     `.cmp()` and as `<`. The operator forms route through
///     `require_operand_trait`/`wire_ord_dispatch`, two more dispatch sites
///     that named the template rather than the instance;
///   * `hash` (bit 32) on a generic, including that equal values hash equal
///     and unequal ones don't;
///   * a generic *sum* type (bit 64), which derives through
///     `derive_show_sum`/`derive_hash_sum` over `T.variants()`;
///   * a *const*-generic type (bit 128): `buf[4]` and `buf[8]` are two
///     instantiations distinguished by a value, not a type. Paired with the
///     check that a hand-written `impl show for over[int32]` still wins over
///     the same type's `deriving show`, while `over[str]` keeps the derived
///     one — user impls take priority per instantiation, not per
///     declaration.
///
/// Each contributes one bit of the exit code, so a failure says which case
/// broke. All eight is 255.
/// The program both generic-`deriving` tests below run — one through the
/// bytecode VM, one through the LLVM/AOT backend. Shared so the two backends
/// are checked against the identical source rather than against two copies
/// that can drift apart.
[[nodiscard]] auto generic_deriving_source() -> std::string {
  // `wrap`, not `box`: the prelude's own `box` silently shadows a user type
  // of that name, which would turn every case here into a confusing
  // diagnostic about a type the test never wrote (CLAUDE.md records this
  // exact trap).
  return read_program("run_derives_ord_via_deriving_clause_2.cn");
}

auto test_run_derives_for_generic_types() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_generic.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path, generic_deriving_source());

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `deriving` on a generic type to compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 255,
         std::format(
             "expected every generic-`deriving` case to hold (255), got {}",
             report->run->exit_code));
}

/// The AOT half of `test_run_derives_for_generic_types`: the identical
/// program, compiled through LLVM and linked, rather than run on the bytecode
/// VM. Per-instantiation derivation reaches the backends only through what
/// the checker records — the monomorphized instance in
/// `const_generic_instances`, and a `resolved_callee`/`interp_dispatch`/
/// `operator_dispatch` naming it — and each backend resolves those names with
/// its own `resolve_callee_key`. A mistake that names the uncompiled template
/// (`wrap::show` rather than `wrap::show$wrap_int32_`) can therefore surface
/// in one tier and not the other, so both are checked against the same
/// source.
auto test_build_derives_for_generic_types() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_generic_aot.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_derive_generic_bin";

  write_file(source_path, generic_deriving_source());

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `deriving` on a generic type to compile cleanly for AOT: " +
             report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  std::array<char, 256> buffer{};
  while (std::fread(buffer.data(), 1, buffer.size(), pipe) > 0) {
  }
  const auto close_status = pclose(pipe);
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(close_status) == 255,
         std::format("expected every generic-`deriving` case to hold (255) "
                     "under the LLVM backend too, got {}",
                     WEXITSTATUS(close_status)));
#else
  (void)close_status;
#endif
}

/// spec/todo.md item 5: `f.type_name` inside a `deriving`-triggered
/// `derive_<trait>[T]()` call must report a field's *concrete, instantiated*
/// type, not the declaration's raw syntax — `checker::evaluate_derive_call`
/// now precomputes each field's substituted type (`struct_field_type` +
/// `type_table::display`) and hands it to the evaluator for the duration of
/// that one call (`comptime::evaluator::push_field_type_context`).
///
/// None of the five real derivations (`src/std/deriving.cn`) read
/// `type_name` today, so this test supplies its own minimal `derive_show`
/// (in place of the real one — `deriving.cn` is dropped from the injected
/// prelude below to avoid a duplicate top-level `static def derive_show`
/// registration, since `comptime::evaluator`'s `pending_functions_` table is
/// keyed by bare name, session-wide, independent of module) whose generated
/// `show` body returns the field's `type_name` directly. For a generic
/// `type wrap[T] = { value: T } deriving show` instantiated as
/// `wrap[int32]` (`wrap`, not `box`: the prelude's own `box` would silently
/// shadow a user type of that name — CLAUDE.md records this exact trap),
/// the field `value`'s declared type is the literal `T` — before this fix
/// `f.type_name` inside the derive call would report `"T"` regardless of
/// instantiation; this test's `wrap[int32]{...}.show()` must instead report
/// the resolved `"int32"`.
auto test_deriving_reflects_field_concrete_type() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_field_type_name.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             "module sample\n"
             "static def derive_show[T]() -> def_expr:\n"
             "    var body: expr = expr.lit(\"\")\n"
             "    static for f in T.fields():\n"
             "        body = expr.interp_concat(body, expr.lit(f.type_name))\n"
             "    return `(impl show for ~(expr.ident(T.name())):\n"
             "        def show(self) -> string:\n"
             "            return ~body)`\n"
             "type wrap[T] = { value: T } deriving show\n"
             "def main() -> int32:\n"
             "    let w: wrap[int32] = { value: 42 }\n"
             "    if w.show() == \"int32\":\n"
             "        return 255\n"
             "    return 0\n");

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);
  std::erase_if(cfg.sources, [](const std::string &source) -> bool {
    return std::filesystem::path(source).filename() == "deriving.cn";
  });

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected the test's own `derive_show[T]()` to compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 255,
         std::format("expected `wrap[int32]`'s field `value` to report "
                     "type_name \"int32\" (not \"T\"), got exit code {}",
                     report->run->exit_code));
}

/// spec/todo.md item 5, final struct-trait holdout: `deriving hash` used to
/// type-check and then fail lowering with "no concrete checked type is
/// available for this node", on the stated grounds that no builtin scalar
/// implemented `.hash()` and that there was no hash-combining primitive to
/// fold field hashes with. The second half was wrong: `*%`/`+%` (wrapping
/// arithmetic) are implemented in both backends, and they are what an FNV-1a
/// fold needs — plain `*`/`+` are overflow-checked and would panic on the
/// second field. So `std.traits` now carries real `impl hash` blocks for the
/// scalars plus `hash_seed`/`hash_combine`/`hash_value`/`hash_tag`, and
/// `derive_hash`/`derive_hash_sum` (`src/std/deriving.cn`) fold with them.
///
/// As with the `ord` tests, every case is a computed answer, not "it
/// compiles" — and for hashing the weak-but-plausible derivation is the real
/// hazard, since almost any of them produces a `uint64` that looks fine:
///
///   * equal values hash equal, unequal values hash apart (bits 1, 2) — the
///     floor, which even a derivation that hashed nothing but the type name
///     fails on the second half;
///   * `{x: 1, y: 2}` and `{x: 2, y: 1}` hash *apart* (bit 4). This is the
///     one that catches a commutative combiner — a fold written with `^` or
///     `+%` alone passes every other case here and collides on every
///     transposition;
///   * a field-less struct hashes to exactly `hash_seed()` (bit 8), the
///     fold's identity;
///   * `point { x: 3, y: 4 }` hashes to the value an independent FNV-1a
///     implementation computes (bit 16). Every other case is *relative*, so a
///     uniformly-wrong-but-self-consistent mixer would satisfy them all; this
///     bit is the absolute anchor that pins the algorithm. It is expected to
///     change only if the mixing function is deliberately changed;
///   * a `str` field (bit 32), which has no scalar representation and must
///     dispatch to `std.traits`' own byte-loop `impl hash for str`;
///   * a struct field that itself derives `hash` (bit 64), so a generated
///     body recurses through another generated body;
///   * a sum type (bit 128): two *payload-less* variants hash apart, which
///     catches a `derive_hash_sum` that folds payloads but forgets
///     `hash_tag`, and two same-shaped variants with different payloads hash
///     apart, which catches one that folds the tag but forgets the payloads.
///
/// Each contributes one bit of the exit code, so a failure says which case
/// broke rather than only that something did. All eight is 255.
auto test_run_derives_hash_via_deriving_clause() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_hash.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("run_derives_hash_via_deriving_clause.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `deriving hash` to compile cleanly: " + report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking — an FNV-1a fold written "
         "with checked `*`/`+` instead of `*%`/`+%` panics on overflow here: " +
             report->run->message);
  expect(report->run->exit_code == 255,
         std::format("expected every derived-`hash` case to hold (255), got {}",
                     report->run->exit_code));
}

/// spec/todo.md item 6 (now stale): claimed `deriving hash` "does not lower
/// through the HIR/LLVM tier at all" and is "exercised only via the tier-0
/// bytecode VM (`cli_test.cpp`'s `run` mode), not `codegen_stress_test`".
/// The first half was never true by the time that entry was written —
/// `hash` joined `show`/`eq`/`debug`/`ord` on the real-derivation path in
/// the same change (`9030718`) that made generic `deriving` work, and
/// `evaluate_derive_call`/`ensure_derived_instance_impls` name no template,
/// concrete or generic, sum or struct; direct `--compile` runs of concrete,
/// generic, and sum-type `deriving hash` all lower and execute correctly.
/// The second half is real: `codegen_stress_test.cpp`'s `check_source`
/// builds its `parsed_module` list from the corpus file alone, with no
/// stdlib injected, so a corpus file cannot invoke a derived method (`.hash()`,
/// `.eq()`, `.show()` — not specific to `hash`) without hitting exactly the
/// old "no concrete checked type is available for this node" failure, since
/// `evaluate_derive_call`'s `has_pending_function` guard degrades quietly to
/// the type-check-only fallback when `std.derive` was never injected. Wiring
/// stdlib injection into that harness is future scope; this test closes the
/// coverage gap the way `test_build_links_and_runs_a_heap_using_program`
/// does for heap types — the LLVM tier, driven through the real driver
/// (`cli_config::build`), actually linking and running a native binary —
/// using the exact same source and exit-code encoding as
/// `test_run_derives_hash_via_deriving_clause` above, so the two tests are
/// directly comparable.
auto test_build_derives_hash_via_deriving_clause() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_hash_build.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_derive_hash_build_bin";

  write_file(source_path,
             read_program("run_derives_hash_via_deriving_clause.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `deriving hash` to build cleanly: " + report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected `deriving hash` to link successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  const auto exit_status = std::system(output_path.string().c_str());
  expect(exit_status != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(exit_status) == 255,
         std::format("expected every derived-`hash` case to hold (255) via "
                     "the LLVM tier, got {}",
                     WEXITSTATUS(exit_status)));
#endif
}

/// spec/specification/04-stdlib/testing/61-std-test.md: `std.test`'s
/// `test_case`/`test_suite`/`case`/`skipped`/`suite`/`run_suites` all depend
/// on calling a function stored in a struct field at runtime — the exact
/// construct `infer_method_call` (src/semantic/check.cpp) failed to record a
/// checked type for, and `hir_local_ref`-to-a-module-function
/// (src/llvm_codegen/codegen.cpp) failed to wrap into the `{fn_ptr;
/// env_ptr}` shape the LLVM tier's indirect-call path expects. Exercises a
/// full suite: `before_all`/`after_all`/`before_each`/`after_each`, a
/// passing case, a failing case (asserting the exact rendered mismatch
/// message), and a `skipped` case that must never run — via a real linked
/// executable on the LLVM tier, asserting both the literal stdout report and
/// the process exit code, not just "compiles cleanly".
auto test_build_runs_std_test_suite_via_llvm_tier() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_std_test_build.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_std_test_build_bin";

  write_file(source_path,
             read_program("build_runs_std_test_suite_via_llvm_tier.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected the std.test suite to build cleanly: " +
             report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected `--build` to link successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 512> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  const auto expected_output =
      "suite starting\n"
      "ok sample.before_all\n"
      "ok pass\n"
      "ok pass.after_each\n"
      "FAILED fail: values not equal (expected: 5, actual: 4)\n"
      "ok fail.after_each\n"
      "skip skipped_case\n"
      "suite done\n"
      "ok sample.after_all\n"
      "5 passed, 1 failed, 1 skipped\n";
  expect(output == expected_output,
         std::format("unexpected stdout from the std.test run: `{}`", output));
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(close_status) == 1,
         std::format("expected run_suites to return 1 (one failed case) via "
                     "the LLVM tier, got {}",
                     WEXITSTATUS(close_status)));
#endif
}

/// spec/specification/04-stdlib/testing/61-std-test.md's Discovery section:
/// `--test` (`cli_config::test_mode`, `discover_and_inject_test_runner` in
/// `src/driver/test_discovery.cpp`) finds an inline `tests` submodule,
/// classifies its functions by name (`before_all`/`after_all`/
/// `before_each`/`after_each` exactly, `skip_`-prefixed as skipped,
/// everything else a case), and synthesizes a `main` calling
/// `std.test.run_suites` — with no `std.test` call anywhere in the source
/// itself. Asserts the exact report and exit code through a real linked
/// executable, exercising the same struct-field-closure fix as the
/// explicit-registration test above, but reached via generated source text
/// instead of hand-written calls.
auto test_build_discovers_and_runs_tests_submodule_via_llvm_tier() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_discovery_build.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_discovery_build_bin";

  write_file(source_path,
             read_program(
                 "build_discovers_and_runs_tests_submodule_via_llvm_tier.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
      .test_mode = true,
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `--test` discovery to build cleanly: " +
             report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected `--test`'s synthesized runner to link "
                     "successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 512> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  const auto expected_output = "geometry suite starting\n"
                               "ok app.geometry.before_all\n"
                               "ok app.geometry.test_area\n"
                               "ok app.geometry.test_zero_area\n"
                               "skip app.geometry.skip_negative\n"
                               "3 passed, 0 failed, 1 skipped\n";
  expect(
      output == expected_output,
      std::format("unexpected stdout from `--test` discovery: `{}`", output));
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(close_status) == 0,
         std::format("expected the discovered suite (all cases passing or "
                     "skipped) to exit 0, got {}",
                     WEXITSTATUS(close_status)));
#endif
}

/// `--test` "does not override a user-written entry point" — a source that
/// already declares `main` compiles and runs unchanged, even though it also
/// has a `tests` submodule alongside it (`discover_and_inject_test_runner`'s
/// `file_declares_main` bail-out).
auto test_build_test_mode_leaves_existing_main_unchanged() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_discovery_existing_main.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_discovery_existing_main_bin";

  write_file(source_path,
             read_program("build_test_mode_leaves_existing_main_unchanged.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
      .test_mode = true,
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected the existing-`main` program to build cleanly: " +
             report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected the existing-`main` program to link "
                     "successfully: {}",
                     report->build->message));

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  expect(output == "ordinary program\n",
         std::format("expected `--test` to leave the user's own `main` in "
                     "place, got stdout `{}`",
                     output));
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(close_status) == 7,
         std::format("expected the user's own `main` to return 7 unchanged, "
                     "got {}",
                     WEXITSTATUS(close_status)));
#endif
}

/// 61-std-test.md's discovery rule is stated over every reachable module,
/// and an inline submodule is an ordinary module: a `tests` submodule
/// nested inside another inline submodule is a suite named after *its own*
/// parent, not after the file's module. Asserts the run's printed report,
/// not just a clean build — the earlier top-level-only scan compiled
/// cleanly too, then died with a missing-`main` error that never mentioned
/// tests.
auto test_build_discovers_nested_tests_submodules_via_llvm_tier() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_nested_discovery_build.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_nested_discovery_build_bin";

  write_file(
      source_path,
      read_program("build_discovers_nested_tests_submodules_via_llvm_tier.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
      .test_mode = true,
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected nested `--test` discovery to build cleanly: " +
             report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected the nested-discovery runner to link "
                     "successfully: {}",
                     report->build->message));

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 512> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  // Each suite is named after the module directly enclosing its `tests`
  // submodule, so a nested suite must not be reported as `app.*`.
  const auto expected_output = "ok app.geometry.test_area\n"
                               "skip app.geometry.skip_todo\n"
                               "ok app.counter.test_bump\n"
                               "ok app.test_file_level\n"
                               "3 passed, 0 failed, 1 skipped\n";
  expect(output == expected_output,
         std::format("unexpected stdout from nested `--test` discovery: `{}`",
                     output));
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(close_status) == 0,
         std::format("expected the nested suites (all passing or skipped) to "
                     "exit 0, got {}",
                     WEXITSTATUS(close_status)));
#endif
}

/// `--test` over sources that parse cleanly but declare no test at all is an
/// error naming the sources, not a fall-through to the compile's
/// missing-`main` failure (which never mentions tests). A source declaring
/// its own `main` is the separate, already-covered case and stays legal.
auto test_test_mode_without_any_tests_is_an_error() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_no_tests.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("test_mode_without_any_tests_is_an_error.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .test_mode = true,
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(!report.has_value(),
         "expected `--test` with no discoverable tests to fail");
  expect(report.error().contains("`--test` found no tests in"),
         std::format("expected the failure to say no tests were found, got: {}",
                     report.error()));
  expect(report.error().contains(source_path.string()),
         std::format("expected the failure to name the scanned source, got: {}",
                     report.error()));
  expect(report.error().contains("module tests:"),
         std::format("expected the failure to show how to declare a test, "
                     "got: {}",
                     report.error()));
}

/// A `tests` submodule holding only hooks contributes no suite
/// (61-std-test.md), so `--test` over nothing but hooks reports "no tests"
/// rather than running an empty suite.
auto test_test_mode_hooks_without_cases_find_no_tests() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_hooks_only.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("test_mode_hooks_without_cases_find_no_tests.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .test_mode = true,
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(!report.has_value(),
         "expected a hooks-only `tests` submodule to contribute no suite");
  expect(report.error().contains("`--test` found no tests in"),
         std::format("expected the hooks-only failure to say no tests were "
                     "found, got: {}",
                     report.error()));
}

/// spec/specification/01-core/11-error-handling.md: `?` propagating a
/// `result[_, E1]` operand out of a function declared `result[_, E2]` with
/// `E1 != E2` now requires (and, when found, applies) `impl from[E1] for
/// E2` — see `checker::maybe_wire_try_conversion` and `hir::lower_try`.
/// Asserts a computed value through the real linked executable, not just
/// "compiles cleanly": each converted `parse_error` variant must land on
/// the `app_error` variant its `from` impl maps it to, distinguishable only
/// by actually running the conversion.
auto test_build_try_applies_from_conversion() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_try_from_conversion_build.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_try_from_conversion_build_bin";

  write_file(source_path, read_program("build_try_applies_from_conversion.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `?` with a `from`-conversion to build cleanly: " +
             report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected the `from`-conversion sample to link "
                     "successfully: {}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  const auto exit_status = std::system(output_path.string().c_str());
  expect(exit_status != -1, "expected the linked executable to launch");
#ifdef WEXITSTATUS
  // `run(true)` propagates `@bad_digit(7)` converted to `@parse(7)`, then
  // `run(false)` succeeds with `42` — `7 + 42 == 49`, a value only reachable
  // if the conversion actually ran (any missed conversion, or converting to
  // the wrong variant, sends control down `@other`/`@ok(_)` instead).
  expect(WEXITSTATUS(exit_status) == 49,
         std::format("expected the `from`-converted error's payload to "
                     "reach `main` via the LLVM tier, got {}",
                     WEXITSTATUS(exit_status)));
#endif
}

/// spec/todo.md item 7: `hash` had no impls for `float32`/`float64` because
/// `as uint64` on a float is a value conversion (`compile_cast` emits
/// `FPToUI`), not the bit-pattern reinterpret hashing needs. `std.traits` now
/// backs both scalars with a real bitcast intrinsic
/// (`rt_bitcast_f64_to_u64`/`rt_bitcast_f32_to_u32`) plus explicit
/// canonicalization of the two cases a raw bit-pattern hash would disagree
/// with `==` on: `+0.0`/`-0.0` (equal, but different bits) and NaN (every
/// payload compares unequal to itself, yet all must hash alike).
///
/// Every case is a computed answer against an independent FNV-1a
/// implementation, not "it compiles":
///
///   * `+0.0` and `-0.0` hash equal (bit 1) — the canonicalization a bare
///     `rt_bitcast_f64_to_u64`/`rt_bitcast_f32_to_u32` without it would fail,
///     since their bit patterns differ;
///   * two differently-signed NaN bit patterns hash equal (bit 2) — the same
///     canonicalization on the NaN side;
///   * a struct with non-zero, non-NaN float fields hashes apart from one
///     with all-zero fields (bit 4);
///   * `{x: 3.5, y: 4.5}` hashes to the value an independent FNV-1a
///     implementation computes over the IEEE-754 bit patterns (bit 8) — the
///     absolute anchor pinning both the bitcast and the fold, since a
///     uniformly-wrong-but-self-consistent mixer would satisfy every other
///     case here.
auto test_run_derives_hash_for_floats() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_hash_float.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path, read_program("run_derives_hash_for_floats.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected `deriving hash` on float fields to compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(report->run->exit_code == 15,
         std::format("expected every float-`hash` case to hold (15), got {}",
                     report->run->exit_code));
}

/// `ord` is the first derived trait with a `requires` bound (`ord requires
/// eq`), which makes `type ... deriving ord` alone the first way a user can
/// get an impl-level diagnostic about an impl they never wrote. A derived
/// impl's own span points into the quote it was built from in
/// `src/std/deriving.cn`, so reporting at it against the user's file id
/// lands on an arbitrary byte offset in the user's source — here, a column
/// past the end of a two-line file. `impl_report_span` redirects it to the
/// `deriving` clause instead, and the help names the fix in terms of what
/// the user wrote (add `eq` to the clause) rather than the synthesized impl.
auto test_deriving_ord_without_eq_points_at_the_deriving_clause() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_ord_no_eq.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program(
                 "deriving_ord_without_eq_points_at_the_deriving_clause_1.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 1,
         "expected exactly one error for `deriving ord` without `eq`: " +
             report->diagnostics);
  expect(report->diagnostics.find(
             "trait `ord` requires `eq`, but `point` does not implement it") !=
             std::string::npos,
         "expected the unsatisfied-requirement error: " + report->diagnostics);
  expect(report->diagnostics.find("type point = { x: int32 } deriving ord") !=
             std::string::npos,
         "expected the diagnostic to quote the `deriving` clause's own line, "
         "not an arbitrary offset from the quote in `std/deriving.cn`: " +
             report->diagnostics);
  expect(report->diagnostics.find("Add `eq` to this `deriving` clause") !=
             std::string::npos,
         "expected the help to name the fix in terms of the `deriving` clause "
         "the user wrote: " +
             report->diagnostics);
}

/// spec/todo.md item 5 (sum-shaped half): `deriving` on a sum type used to
/// type-check and then fail lowering with "no concrete checked type is
/// available for this node", because `resolve_deriving_traits`
/// (`src/semantic/check.cpp`) only spliced a real body for a struct-shaped
/// type. `derive_show_sum`/`derive_eq_sum`/`derive_ord_sum`
/// (`src/std/deriving.cn`) now build one over `T.variants()` (`src/
/// comptime/reflect.cpp`) via the `expr.match_on`/`expr.arm`/
/// `expr.ctor_pattern` AST builders (`src/comptime/eval.cpp`), for both a
/// payload-less sum (`color`) and a sum with payloads (`shape`).
///
/// As with `test_run_derives_ord_via_deriving_clause`, every case is checked
/// against a computed answer, not "it compiles": a `show` that always
/// returns the type name compiles fine, and so does an `eq`/`cmp` that
/// ignores the variant tag or the payloads entirely. Each contributes one
/// bit of the exit code, so a failure says which case broke. All eight is
/// 255.
auto test_run_derives_sum_type_via_deriving_clause() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_derive_sum.cn";
  auto metadata_dir = temp.path / "meta";

  write_file(source_path,
             read_program("run_derives_sum_type_via_deriving_clause.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected sum-shaped `deriving` to compile cleanly: " +
             report->diagnostics);
  expect(report->run.has_value(), "expected a run outcome to be recorded");
  expect(report->run->succeeded,
         "expected `main` to run without panicking: " + report->run->message);
  expect(
      report->run->exit_code == 255,
      std::format("expected every derived sum-type case to hold (255), got {}",
                  report->run->exit_code));
}

/// Script mode, end to end: a `module main` file with no `def main` at all,
/// whose top-level statements `parser::synthesize_script_main` collects into
/// an implicit `def main() -> unit`. The parser tests cover the synthesis at
/// the AST level; this covers the rest of the pipeline — that the synthesized
/// function survives semantic analysis, lowers, links, and actually runs —
/// and it asserts the program's real stdout rather than a clean compile,
/// because the failure mode worth catching is a `main` that is accepted and
/// then never executes its statements (or executes them out of source
/// order). The shape mirrors `demo/script-mode.cn`: statements interleaved
/// with a `def` declaration, which must stay a declaration rather than being
/// swept into `main`'s body.
auto test_build_runs_script_mode_implicit_main() -> void {
  auto temp = make_temp_dir();
  auto source_path = temp.path / "sample_script_mode.cn";
  auto metadata_dir = temp.path / "meta";
  auto output_path = temp.path / "sample_script_mode_bin";

  write_file(source_path,
             read_program("build_runs_script_mode_implicit_main.cn"));

  cinder::driver::cli_config cfg{
      .program_name = "cinder",
      .sources = {source_path.string()},
      .metadata_dir = metadata_dir.string(),
      .show_help = false,
      .build = true,
      .build_function = "main",
      .build_output = output_path.string(),
  };
  cinder::driver::inject_stdlib_prelude(cfg);

  auto report = cinder::driver::compile_sources(cfg, false);
  expect(report.has_value(), "expected compile driver to return a report");
  expect(report->error_count == 0,
         "expected a script-mode file with an implicit `main` to compile "
         "cleanly: " +
             report->diagnostics);
  expect(report->build.has_value(), "expected a build outcome to be recorded");
  expect(report->build->succeeded,
         std::format("expected the script-mode program to link successfully: "
                     "{}",
                     report->build->message));
  expect(fs::exists(output_path), "expected a linked executable to be written");

  auto *pipe = popen(output_path.string().c_str(), "r"); // NOLINT
  expect(pipe != nullptr, "expected the linked executable to launch");
  auto output = std::string{};
  std::array<char, 256> buffer{};
  size_t read = 0;
  while ((read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0) {
    output.append(buffer.data(), read);
  }
  const auto close_status = pclose(pipe);
  // The leading "first" pins source order: the statement before the `def`
  // must still run before the loop that follows it.
  const auto expected_output = "first\n"
                               "1: odd\n"
                               "2: even\n"
                               "3: odd\n"
                               "total: 6\n";
  expect(
      output == expected_output,
      std::format("unexpected stdout from the implicit `main`: `{}`", output));
#ifdef WEXITSTATUS
  expect(WEXITSTATUS(close_status) == 0,
         std::format("expected the implicit `main() -> unit` to exit 0, got {}",
                     WEXITSTATUS(close_status)));
#endif
}

/// `uninit` storage is capped at `hir::k_max_frame_stack_bytes` (1 MiB) per
/// function frame, summed over every buffer in it — a language rule
/// reported as the program's error, whether or not code was asked for.
/// Exactly 1 MiB is accepted; one more `int64` slot, split across two
/// buffers so only the sum is over, is not.
auto test_compile_sources_enforces_frame_stack_budget() -> void {
  const auto compile = [](std::string_view name,
                          const std::string &program) -> auto {
    auto temp = make_temp_dir();
    auto source_path = temp.path / std::format("{}.cn", name);
    write_file(source_path, program);
    cinder::driver::cli_config cfg{
        .program_name = "cinder",
        .sources = {source_path.string()},
        .metadata_dir = (temp.path / "meta").string(),
        .show_help = false,
    };
    auto report = cinder::driver::compile_sources(cfg, false);
    expect(report.has_value(), "expected compile driver to return a report");
    return std::move(*report);
  };

  const auto at_limit =
      compile("at_limit",
              read_program("compile_sources_enforces_frame_stack_budget_1.cn"));
  expect(at_limit.error_count == 0,
         "expected a frame of exactly 1 MiB of `uninit` storage to compile");

  const auto over =
      compile("over_limit",
              read_program("compile_sources_enforces_frame_stack_budget_2.cn"));
  expect(over.error_count == 1,
         "expected one error for a frame one slot over 1 MiB");
  expect(over.diagnostics.find("`f` needs 1048584 bytes of `uninit` stack "
                               "storage, more than the 1 MiB one function "
                               "frame may use") != std::string::npos,
         std::format("expected the frame-budget error naming `f` and both "
                     "sizes, got:\n{}",
                     over.diagnostics));
  expect(over.diagnostics.find("this buffer takes 584 bytes") !=
             std::string::npos,
         "expected each contributing buffer to be labelled with its size");
  expect(over.diagnostics.find("gap in the compiler") == std::string::npos,
         "expected the frame budget to be the program's error, not reported "
         "as a compiler gap");
  expect(over.hir_modules.size() == 1 && over.hir_modules[0].lowered,
         "expected the module itself to have lowered before the check");

  // A buffer of a struct counts the struct's inline bytes (32 per `quad`),
  // not one word per element.
  const auto aggregate =
      compile("aggregate",
              read_program("compile_sources_enforces_frame_stack_budget_3.cn"));
  expect(aggregate.error_count == 1 &&
             aggregate.diagnostics.find("this buffer takes 1056000 bytes") !=
                 std::string::npos &&
             aggregate.diagnostics.find("gap in the compiler") ==
                 std::string::npos,
         std::format("expected a 33000-`quad` buffer to be over the budget at "
                     "its inline size, got:\n{}",
                     aggregate.diagnostics));
}

/// A frame over the limit with no `uninit` buffer in it is the program's
/// error too, reported at the largest values the function holds.
auto test_compile_sources_reports_large_frames() -> void {
  const auto compile = [](const std::string &program, bool build) -> auto {
    auto temp = make_temp_dir();
    auto source_path = temp.path / "main.cn";
    write_file(source_path, program);
    cinder::driver::cli_config cfg{
        .program_name = "cinder",
        .sources = {source_path.string()},
        .metadata_dir = (temp.path / "meta").string(),
        .show_help = false,
        .run = !build,
        .build = build,
        .build_output = (temp.path / "out").string(),
    };
    auto report = cinder::driver::compile_sources(cfg, false);
    expect(report.has_value(), "expected compile driver to return a report");
    expect(!report->run.has_value() && !report->build.has_value(),
           "expected nothing to run or be built");
    expect(!report->diagnostics.contains("internal compiler error"),
           std::format("expected a large frame to be the program's error, "
                       "got:\n{}",
                       report->diagnostics));
    return std::move(*report);
  };
  const auto expect_text = [](const cinder::driver::compile_report &report,
                              std::string_view text) -> void {
    expect(report.diagnostics.contains(text),
           std::format("expected `{}` in:\n{}", text, report.diagnostics));
  };

  for (const auto build : {false, true}) {
    const auto one = compile(read_program("large_frame_1.cn"), build);
    expect(one.error_count == 1, "expected one error, for `main` alone");
    expect_text(one, "error: `main` needs ");
    expect_text(one, "of stack storage, more than the 1 MiB one function "
                     "frame may use");
    expect_text(one, "main.cn:9:5");
    expect_text(one, "`a` takes 1600000 bytes");
    expect(!one.diagnostics.contains("`small` takes"),
           "expected a small variable to be left out");
  }

  const auto several = compile(read_program("large_frame_2.cn"), false);
  expect(several.error_count == 2,
         "expected one error for the method and one for the lambda");
  expect_text(several, "`grid.sum` needs ");
  expect_text(several, "`first` takes 625 KiB");
  expect_text(several, "`second` takes 720000 bytes");
  expect_text(several, "a lambda in `main` needs ");
  expect_text(several, "`b` takes 1600000 bytes");

  const auto comptime = compile(read_program("large_frame_3.cn"), false);
  expect(comptime.error_count == 1, "expected one error at compile time");
  expect_text(comptime, "compile-time call to `total` failed: `total` needs ");
  expect_text(comptime, "main.cn:4:5");
}

/// A case `main` runs, alone or in its shard.
struct test_case {
  std::string_view name;
  void (*run)();
};

} // namespace

/// Run the CLI driver regression tests.
auto main() -> int {
  const auto cases = std::to_array<test_case>({
      {"test_parse_args_accepts_sources", test_parse_args_accepts_sources},
      {"test_parse_args_supports_help_and_double_dash",
       test_parse_args_supports_help_and_double_dash},
      {"test_parse_args_supports_version", test_parse_args_supports_version},
      {"test_parse_args_accepts_metadata_dir",
       test_parse_args_accepts_metadata_dir},
      {"test_metadata_records_function_summaries",
       test_metadata_records_function_summaries},
      {"test_parse_args_rejects_unknown_options",
       test_parse_args_rejects_unknown_options},
      {"test_parse_args_accepts_show_compile_details",
       test_parse_args_accepts_show_compile_details},
      {"test_parse_args_accepts_optimization_level",
       test_parse_args_accepts_optimization_level},
      {"test_rendering_helpers", test_rendering_helpers},
      {"test_compile_sources_writes_module_metadata",
       test_compile_sources_writes_module_metadata},
      {"test_compile_sources_writes_functor_instantiation_metadata",
       test_compile_sources_writes_functor_instantiation_metadata},
      {"test_compile_sources_folds_static_if_import_selection",
       test_compile_sources_folds_static_if_import_selection},
      {"test_ownership_error_blocks_run_and_build",
       test_ownership_error_blocks_run_and_build},
      {"test_shared_handle_misuse_is_rejected",
       test_shared_handle_misuse_is_rejected},
      {"test_compile_sources_rejects_use_gated_by_nonliteral_static_if",
       test_compile_sources_rejects_use_gated_by_nonliteral_static_if},
      {"test_compile_sources_folds_static_if_top_level_type_selection",
       test_compile_sources_folds_static_if_top_level_type_selection},
      {"test_compile_sources_folds_static_if_top_level_type_selection_else",
       test_compile_sources_folds_static_if_top_level_type_selection_else},
      {"test_compile_sources_lowers_module_to_hir",
       test_compile_sources_lowers_module_to_hir},
      {"test_compile_sources_reports_unbuilt_feature",
       test_compile_sources_reports_unbuilt_feature},
      {"test_compile_sources_skips_lowering_when_parse_only",
       test_compile_sources_skips_lowering_when_parse_only},
      {"test_compile_sources_enforces_frame_stack_budget",
       test_compile_sources_enforces_frame_stack_budget},
      {"test_compile_sources_reports_large_frames",
       test_compile_sources_reports_large_frames},
      {"test_compile_sources_reports_parser_errors",
       test_compile_sources_reports_parser_errors},
      {"test_local_binding_shadows_same_named_module",
       test_local_binding_shadows_same_named_module},
      {"test_platform_strings_are_dropped", test_platform_strings_are_dropped},
      {"test_dotted_names_through_module_values_and_root_alias",
       test_dotted_names_through_module_values_and_root_alias},
      {"test_unary_minus_through_generic_impl_in_template",
       test_unary_minus_through_generic_impl_in_template},
      {"test_comptime_bare_names_resolve_per_module",
       test_comptime_bare_names_resolve_per_module},
      {"test_comptime_loops_compute_static_values",
       test_comptime_loops_compute_static_values},
      {"test_comptime_str_methods", test_comptime_str_methods},
      {"test_comptime_str_casing", test_comptime_str_casing},
      {"test_static_str_read_at_run_time", test_static_str_read_at_run_time},
      {"test_static_list_read_at_run_time", test_static_list_read_at_run_time},
      {"test_static_aggregate_read_at_run_time",
       test_static_aggregate_read_at_run_time},
      {"test_static_unreadable_at_run_time_is_reported",
       test_static_unreadable_at_run_time_is_reported},
      {"test_comptime_error_names_call_site",
       test_comptime_error_names_call_site},
      {"test_comptime_list_method_runs", test_comptime_list_method_runs},
      {"test_comptime_vm_values_round_trip",
       test_comptime_vm_values_round_trip},
      {"test_comptime_vm_aggregate_arguments",
       test_comptime_vm_aggregate_arguments},
      {"test_comptime_vm_overflow_points_into_callee",
       test_comptime_vm_overflow_points_into_callee},
      {"test_comptime_vm_expression_overflow",
       test_comptime_vm_expression_overflow},
      {"test_comptime_vm_quote", test_comptime_vm_quote},
      {"test_comptime_vm_item_splice", test_comptime_vm_item_splice},
      {"test_comptime_vm_lazy_let", test_comptime_vm_lazy_let},
      {"test_comptime_vm_call_time_static", test_comptime_vm_call_time_static},
      {"test_comptime_typed_methods", test_comptime_typed_methods},
      {"test_comptime_generic_receiver_method",
       test_comptime_generic_receiver_method},
      {"test_comptime_unannotated_static_read_early",
       test_comptime_unannotated_static_read_early},
      {"test_failed_static_initializer_blocks_lowering",
       test_failed_static_initializer_blocks_lowering},
      {"test_comparison_literal_follows_later_solved_operand",
       test_comparison_literal_follows_later_solved_operand},
      {"test_literal_follows_later_use_through_join_and_method",
       test_literal_follows_later_use_through_join_and_method},
      {"test_stdlib_immune_to_user_root_module_names",
       test_stdlib_immune_to_user_root_module_names},
      {"test_aliased_import_of_parentless_module_runs",
       test_aliased_import_of_parentless_module_runs},
      {"test_compile_sources_reports_nested_parser_errors",
       test_compile_sources_reports_nested_parser_errors},
      {"test_compile_sources_handles_multiple_files",
       test_compile_sources_handles_multiple_files},
      {"test_compile_sources_merges_multi_file_module_declarations",
       test_compile_sources_merges_multi_file_module_declarations},
      {"test_compile_sources_accepts_declared_external_submodule",
       test_compile_sources_accepts_declared_external_submodule},
      {"test_compile_sources_reports_missing_parent_submodule_declaration",
       test_compile_sources_reports_missing_parent_submodule_declaration},
      {"test_compile_sources_reports_inline_external_submodule_conflict",
       test_compile_sources_reports_inline_external_submodule_conflict},
      {"test_compile_sources_resolves_session_imports",
       test_compile_sources_resolves_session_imports},
      {"test_compile_sources_typechecks_stdlib_io_and_console",
       test_compile_sources_typechecks_stdlib_io_and_console},
      {"test_compile_sources_reports_duplicate_module_scope_symbol",
       test_compile_sources_reports_duplicate_module_scope_symbol},
      {"test_compile_sources_reports_duplicate_inline_submodule_scope_symbol",
       test_compile_sources_reports_duplicate_inline_submodule_scope_symbol},
      {"test_compile_sources_resolves_super_qualified_type_paths",
       test_compile_sources_resolves_super_qualified_type_paths},
      {"test_compile_sources_reports_unresolved_qualified_type_path",
       test_compile_sources_reports_unresolved_qualified_type_path},
      {"test_compile_sources_reports_unresolved_module_qualified_reference",
       test_compile_sources_reports_unresolved_module_qualified_reference},
      {"test_compile_sources_reports_unresolved_session_import",
       test_compile_sources_reports_unresolved_session_import},
      {"test_compile_sources_reports_inaccessible_session_import",
       test_compile_sources_reports_inaccessible_session_import},
      {"test_build_links_and_runs_a_heap_using_program",
       test_build_links_and_runs_a_heap_using_program},
      {"test_out_of_bounds_index_terminates_for_every_container",
       test_out_of_bounds_index_terminates_for_every_container},
      {"test_panic_in_task_stops_siblings_then_exits",
       test_panic_in_task_stops_siblings_then_exits},
      {"test_blocking_wait_in_a_task_finishes_on_both_tiers",
       test_blocking_wait_in_a_task_finishes_on_both_tiers},
      {"test_build_task_has_the_stack_of_the_main_thread",
       test_build_task_has_the_stack_of_the_main_thread},
      {"test_run_index_mut_dispatches_to_at_mut",
       test_run_index_mut_dispatches_to_at_mut},
      {"test_run_index_ref_dispatches_to_at_ref",
       test_run_index_ref_dispatches_to_at_ref},
      {"test_file_functions_of_one_name", test_file_functions_of_one_name},
      {"test_cross_module_function_used_as_a_value",
       test_cross_module_function_used_as_a_value},
      {"test_statics_of_another_module", test_statics_of_another_module},
      {"test_module_qualified_function_used_as_a_value",
       test_module_qualified_function_used_as_a_value},
      {"test_build_at_o2_still_links_and_runs_correctly",
       test_build_at_o2_still_links_and_runs_correctly},
      {"test_build_links_and_runs_a_string_interpolation_program",
       test_build_links_and_runs_a_string_interpolation_program},
      {"test_build_closure_drops_its_captures",
       test_build_closure_drops_its_captures},
      {"test_build_task_results_and_zero_sized_drops",
       test_build_task_results_and_zero_sized_drops},
      {"test_run_reports_exit_code_and_silent_summary",
       test_run_reports_exit_code_and_silent_summary},
      {"test_run_resolves_call_return_type_naming_a_transitively_used_type",
       test_run_resolves_call_return_type_naming_a_transitively_used_type},
      {"test_run_generic_bound_solves_t_over_conflicting_argument",
       test_run_generic_bound_solves_t_over_conflicting_argument},
      {"test_run_ord_dispatch_translates_ordering_to_bool",
       test_run_ord_dispatch_translates_ordering_to_bool},
      {"test_run_str_ord_dispatch_supports_lexicographic_max",
       test_run_str_ord_dispatch_supports_lexicographic_max},
      {"test_run_enforces_unproven_contract_unless_disabled",
       test_run_enforces_unproven_contract_unless_disabled},
      {"test_run_executes_spliced_quoted_expression",
       test_run_executes_spliced_quoted_expression},
      {"test_run_executes_spliced_builder_constructed_expression",
       test_run_executes_spliced_builder_constructed_expression},
      {"test_run_executes_item_level_splice_injected_impl",
       test_run_executes_item_level_splice_injected_impl},
      {"test_run_lambda_body_string_interpolation_captures",
       test_run_lambda_body_string_interpolation_captures},
      {"test_run_for_loop_over_user_std_iterator",
       test_run_for_loop_over_user_std_iterator},
      {"test_run_type_generic_free_function",
       test_run_type_generic_free_function},
      {"test_run_hygiene_prevents_spliced_let_from_clobbering_splice_site",
       test_run_hygiene_prevents_spliced_let_from_clobbering_splice_site},
      {"test_run_reflects_struct_field_count_into_runtime_constant",
       test_run_reflects_struct_field_count_into_runtime_constant},
      {"test_run_scalar_static_let_referenced_by_name",
       test_run_scalar_static_let_referenced_by_name},
      {"test_run_static_def_call_from_ordinary_generic_body",
       test_run_static_def_call_from_ordinary_generic_body},
      {"test_static_assert_in_generic_function_body",
       test_static_assert_in_generic_function_body},
      {"test_build_derives_show_via_deriving_clause",
       test_build_derives_show_via_deriving_clause},
      {"test_build_derives_eq_and_debug_via_deriving_clause",
       test_build_derives_eq_and_debug_via_deriving_clause},
      {"test_run_derives_ord_via_deriving_clause",
       test_run_derives_ord_via_deriving_clause},
      {"test_run_derives_hash_via_deriving_clause",
       test_run_derives_hash_via_deriving_clause},
      {"test_build_derives_hash_via_deriving_clause",
       test_build_derives_hash_via_deriving_clause},
      {"test_build_runs_std_test_suite_via_llvm_tier",
       test_build_runs_std_test_suite_via_llvm_tier},
      {"test_build_discovers_and_runs_tests_submodule_via_llvm_tier",
       test_build_discovers_and_runs_tests_submodule_via_llvm_tier},
      {"test_build_test_mode_leaves_existing_main_unchanged",
       test_build_test_mode_leaves_existing_main_unchanged},
      {"test_build_discovers_nested_tests_submodules_via_llvm_tier",
       test_build_discovers_nested_tests_submodules_via_llvm_tier},
      {"test_test_mode_without_any_tests_is_an_error",
       test_test_mode_without_any_tests_is_an_error},
      {"test_test_mode_hooks_without_cases_find_no_tests",
       test_test_mode_hooks_without_cases_find_no_tests},
      {"test_build_try_applies_from_conversion",
       test_build_try_applies_from_conversion},
      {"test_run_derives_hash_for_floats", test_run_derives_hash_for_floats},
      {"test_run_derives_for_generic_types",
       test_run_derives_for_generic_types},
      {"test_build_derives_for_generic_types",
       test_build_derives_for_generic_types},
      {"test_deriving_reflects_field_concrete_type",
       test_deriving_reflects_field_concrete_type},
      {"test_deriving_ord_without_eq_points_at_the_deriving_clause",
       test_deriving_ord_without_eq_points_at_the_deriving_clause},
      {"test_run_derives_sum_type_via_deriving_clause",
       test_run_derives_sum_type_via_deriving_clause},
      {"test_build_runs_script_mode_implicit_main",
       test_build_runs_script_mode_implicit_main},
  });
  const auto shard = cinder::testing::current_shard();
  auto ran = std::size_t{0};
  try {
    for (std::size_t position = 0; position < cases.size(); ++position) {
      if (shard.owns(position)) {
        cases[position].run();
        ++ran;
      }
    }
  } catch (const std::exception &ex) {
    std::cerr << "cli_test failed with exception: " << ex.what() << '\n';
    return 1;
  }
  std::cout << "cli_test: shard " << shard.index << " of " << shard.total
            << " ran " << ran << " of " << cases.size() << " cases\n";
  return 0;
}
