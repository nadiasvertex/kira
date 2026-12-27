#pragma once

#include <expected>
#include <map>
#include <optional>
#include <string>

#include "aot.h"
#include "defaults.h"
#include "interpret.h"
#include "lower.h"
#include "module_metadata.h"
#include "src/semantic/emit.h"
#include "src/core/verify.h"
#include "src/hir/lower_core.h"

namespace cinder::driver {
/// Parsed command-line inputs for one `cinder` invocation.
struct cli_config {
  std::string program_name{}; ///< Executable name shown in usage and diagnostics.
  std::vector<std::string>
      sources; ///< Source file paths to compile in this session.
  std::map<std::string, std::string>
      generated_sources{}; ///< Compiler-synthesized sources, keyed by the
                         ///< name they appear under in `sources` (and in
                         ///< diagnostics). `parse_sources` takes their text
                         ///< from here instead of reading the disk, so
                         ///< nothing synthesized ever touches the file
                         ///< system — concurrent compiles can't observe
                         ///< each other's half-written or differing copies.
  std::string test_runner_source{}; ///< Key of the `--test` runner, if any.
  std::optional<unsigned>
      stdlib_boundary{}; ///< Number of user-provided
                       ///< sources before `inject_stdlib_prelude` appended
                       ///< stdlib files to `sources`; unset when it was never
                       ///< called (all of `sources` is then user code).
                       ///< `compile_sources` uses this to skip move-checking
                       ///< the stdlib.
  std::string metadata_dir =
      std::string(k_default_metadata_dir); ///< Output root for metadata files.
  bool show_help = false; ///< True when argument parsing requested help output.
  bool show_version =
      false; ///< True when `--version` was requested; the caller should
             ///< print the compiler version and exit instead of compiling.
  bool show_compile_details =
      false; ///< Print the per-module "Compiled N module(s)"/"Lowered N/M
             ///< module(s) to HIR." listing (and, in `run` mode, the
             ///< executed function's rendered return value) that
             ///< `render_compile_summary` otherwise omits as noise —
             ///< especially unwanted when just interpreting a program.
             ///< Requested via `--show-compile-details`.
  bool parse_only = false; ///< Skip name resolution and type checking
                           ///< (parser-focused drivers).
  bool contract_checks =
      true; ///< Whether a `pre`/`post`/`invariant` the checker could not
            ///< prove becomes a runtime check that panics when violated.
            ///< `--no-contract-checks` is the spec's release elision
            ///< ("Release builds may elide runtime contract checks with an
            ///< explicit flag — doing so is the programmer's assertion that
            ///< all contracts hold by other means").
  bool inline_calls =
      true; ///< Whether small functions are inlined at their call sites
            ///< (`hir::inline_small_calls`) before either backend runs.
            ///< `--no-inline` turns it off, for measuring what it buys or
            ///< ruling it out while chasing a miscompile.
  bool run = false; ///< Compile to bytecode and execute `run_function`
                    ///< via the bytecode VM (`src/bytecode/vm.h`) after a
                    ///< successful compile. `parse_args` defaults this
                    ///< to true whenever `--compile` was not
                    ///< requested, so plain `cinder SOURCE` runs it
                    ///< without needing an explicit `--run`.
  std::string run_function =
      std::string(k_default_run_function); ///< Zero-argument function to
                                           ///< execute when `run` is set.
  bool build = false; ///< Compile to a native object file via
                      ///< `src/llvm_codegen`, link it against Cinder's AOT
                      ///< runtime support library, and produce a standalone
                      ///< executable. Requested via `--compile`.
  std::string build_function =
      std::string(k_default_run_function); ///< Zero-argument function to use as
                                           ///< the executable's entry point
                                           ///< when `build` is set.
  std::string build_output{}; ///< Output executable path; empty derives one
                            ///< from the first source file's stem.
  optimization_level opt_level =
      k_default_optimization_level; ///< `-O0`/`-O1`/`-O2`/`-O3` — only takes
                                    ///< effect on `build`'s LLVM output;
                                    ///< `run` (the bytecode VM) never runs
                                    ///< any LLVM optimization pass.
  bool test_mode = false; ///< Requested via `--test`: `compile_sources`
                          ///< scans for `tests` inline submodules and
                          ///< synthesizes a `main` that runs every
                          ///< discovered suite, instead of requiring the
                          ///< caller to provide one — see
                          ///< `discover_and_inject_test_runner`
                          ///< (`test_discovery.h`).
  bool core_check =
      false; ///< After the ownership check, run the core verifier over the
             ///< core the checker emitted (`src/semantic/emit.h`),
             ///< reporting the result in `compile_report::core`.
             ///< Only when checking found no errors. The environment
             ///< variable `CINDER_CORE_VERIFY` turns it on as well.
};

/// What building and verifying the typed core found (`cli_config::core_check`).
struct core_report {
  /// The functions the emitter built, as (module, function) pairs.
  std::vector<std::pair<std::string, std::string>> built;
  /// The subset of `built` that are generic templates.
  std::vector<std::pair<std::string, std::string>> templates;
  /// The subset of `templates` whose parameters carry bounds
  /// (`core::function::bounds`), which the verifier's rule B1 reads.
  std::vector<std::pair<std::string, std::string>> bounded_templates;
  /// The functions it could not build, and why.
  std::vector<core::emission_gap> gaps;
  /// The `static def`s it could not build, and why. Not reported: one the
  /// emitter cannot build never ran at compile time either.
  std::vector<core::emission_gap> compile_time_gaps;
  /// What the verifier rejected in the functions that were built.
  std::vector<core::violation> violations;
  /// The functions the ownership check met only by their signature
  /// (`core::emitted_program::signature_summaries`).
  std::vector<std::string> signature_summaries;
};

/// Aggregate result of compiling all requested source files.
struct compile_report {
  std::vector<driver::compiled_module>
      modules;             ///< Metadata artifacts emitted during the session.
  std::string diagnostics; ///< Rendered diagnostics and driver I/O errors.
  uint32_t error_count =
      0; ///< Total error count across parsing and driver validation.
  std::vector<hir_lowering_result>
      hir_modules; ///< Per-module HIR lowering outcomes.
  std::optional<run_outcome>
      run; ///< Populated only when `cli_config::run` was set.
  std::optional<build_outcome>
      build; ///< Populated only when `cli_config::build` was set.
  std::optional<core_report>
      core; ///< Populated only when the core check ran (`core_check`).
};

/// Parse, validate, and emit metadata for each requested source file.
///
/// @param cfg Command-line configuration that names source inputs and outputs.
/// @param use_color Whether rendered diagnostics should include ANSI colors.
[[nodiscard]] auto compile_sources(const cli_config &cfg,
                                   bool use_color = false)
    -> std::expected<compile_report, std::string>;

/// Appends `prelude.cn`, `std/traits.cn`, and the rest of the stdlib
/// prelude files (found next to the running binary via the same
/// bundled-data search `find_bazel_archive` uses) to `cfg.sources`, unless
/// a source with the same resolved path is already
/// present. This is how every real `cinder` invocation gets the auto-imported
/// prelude — `compile_sources` itself takes exactly the sources it's given,
/// so its own unit tests are unaffected; only `main.cpp`'s real entry point
/// calls this before compiling. Silently does nothing if the stdlib files
/// can't be located (e.g. running a binary copied out of its Bazel tree).
auto inject_stdlib_prelude(cli_config &cfg) -> void;

/// Render a short CLI summary of emitted metadata artifacts and errors.
///
/// @param report Aggregate result of `compile_sources`.
/// @param show_compile_details Include the per-module compile/HIR-lowering
/// listing and (on a successful `run`) the executed function's rendered
/// return value. When false, only failure information is rendered — a
/// clean `run` with nothing to report yields an empty string, matching
/// `cli_config::show_compile_details`'s default of not printing anything
/// when interpreting a program that ran without error.
[[nodiscard]] auto render_compile_summary(const compile_report &report,
                                          bool show_compile_details = false)
    -> std::string;

} // namespace cinder::driver
