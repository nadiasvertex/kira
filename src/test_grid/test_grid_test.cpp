#include "src/codegen_corpus.h"
#include "src/driver/driver.h"
#include "src/test_grid/grid.h"
#include "src/testing/test_assert.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// Runs the test grid (`grid.h`) named on the command line and compares it with
// `src/testdata/test_grid/known_failures.txt`.
//
// A valid cell passes when `answer` returns the expected value on the bytecode
// VM and on the LLVM JIT, with the core and storage verifiers on and no heap
// block left allocated (`codegen_corpus::survey`). An invalid cell passes when
// the checker reports an error on a line marked `# mistake` or `# settles p`,
// or a feature the compiler does not build on a line marked `# unbuilt`.
//
// The list may only shrink. A failing cell that is not listed fails the test,
// and so does a listed cell that passes or that fails in another way. Each
// line is `<todo item> <kind> <cell>`, with these kinds:
//
//   rejected   the checker reports an error in a valid program
//   gap        the checker reports a feature the compiler does not build
//   internal   an internal compiler error
//   wrong      a wrong value or a heap leak, or only one tier works
//   crash      the compiler or the program dies from a signal or a time limit
//   accepted   an invalid program compiles
//   misplaced  the errors in an invalid program are not at the mistake
//
// Each valid cell also runs with a second value alive that needs a drop: its
// name then ends in `+owned`.
//
// `CINDER_GRID_FILTER=<text>` runs only the cells whose name contains the
// text, and prints each program and what happened to it:
//
//   bazelisk test //src/test_grid:patterns_test --test_output=all
//       --test_env=CINDER_GRID_FILTER=pattern/tuple/
//
// Every compilation checks the standard library again, which takes about two
// seconds, so cells that should pass are compiled together: `batch_program`
// puts each in a submodule of its own. A cell that asks to be `alone` is not
// batched. When a batch does not pass, its halves
// run again, down to one cell. A cell on the list always runs alone. Each
// compilation is a child process, so a crash is an observation.

extern char **environ; // NOLINT

namespace {

namespace fs = std::filesystem;
namespace grid = cinder::test_grid;
using cinder::testing::expect;
using cinder::testing::fail;

constexpr auto k_passed = std::string_view{"passed"};
constexpr auto k_batch_size = size_t{25};
/// Only stops a compiler that hangs.
constexpr auto k_time_limit_seconds = 240U;

struct outcome {
  std::string kind; ///< `k_passed` or a kind of failure.
  std::string detail;
};

constexpr auto k_grids =
    std::array{"borrows",        "brackets", "constructs",  "copies",
               "lent_receivers", "literals", "mistakes",    "names",
               "operands",       "patterns", "projections", "receivers",
               "subjects",       "temporaries"};
/// Ends the name of a valid cell's second program (`grid::beside_owned`).
constexpr auto k_beside_owned = std::string_view{"+owned"};

auto written_cells_of(std::string_view name) -> std::vector<grid::cell> {
  if (name == "constructs") {
    return grid::construct_cells();
  }
  if (name == "patterns") {
    return grid::pattern_cells();
  }
  if (name == "borrows") {
    return grid::borrow_cells();
  }
  if (name == "brackets") {
    return grid::bracket_cells();
  }
  if (name == "copies") {
    return grid::copy_cells();
  }
  if (name == "literals") {
    return grid::literal_cells();
  }
  if (name == "projections") {
    return grid::projection_cells();
  }
  if (name == "lent_receivers") {
    return grid::lent_receiver_cells();
  }
  if (name == "receivers") {
    return grid::receiver_cells();
  }
  if (name == "names") {
    return grid::name_cells();
  }
  if (name == "operands") {
    return grid::operand_cells();
  }
  if (name == "subjects") {
    return grid::subject_cells();
  }
  if (name == "temporaries") {
    return grid::temporary_cells();
  }
  if (name == "mistakes") {
    return grid::mistake_cells();
  }
  fail(std::format("no grid is named `{}`", name));
}

/// The cells of the grid `name`, and each valid one once more beside a second
/// value that needs a drop. The grid of temporaries writes those out itself.
auto cells_of(std::string_view name) -> std::vector<grid::cell> {
  auto cells = written_cells_of(name);
  if (name == "temporaries") {
    return cells;
  }
  const auto written = cells.size();
  for (auto at = size_t{0}; at < written; ++at) {
    if (!cells[at].result.has_value()) {
      continue;
    }
    auto program = grid::beside_owned(cells[at].program);
    if (program != cells[at].program) {
      cells.push_back({.name = cells[at].name + std::string(k_beside_owned),
                       .program = std::move(program),
                       .result = cells[at].result,
                       .alone = cells[at].alone});
    }
  }
  return cells;
}

auto read_file(const fs::path &path) -> std::string {
  auto in = std::ifstream(path);
  auto text = std::stringstream{};
  text << in.rdbuf();
  return text.str();
}

// --- One cell, in the child process ---------------------------------------

/// The kind of failure `text` reports when a stage after the checker words it
/// (`driver/lowering_stage.cpp`, `hir/storage_program.cpp`), or nothing.
auto later_stage_kind(std::string_view text) -> std::string_view {
  if (text.contains("internal compiler error") ||
      text.contains("internal error")) {
    return "internal";
  }
  return {};
}

/// Whether `text` reports a feature the compiler does not build yet
/// (`checker::report_unbuilt`).
auto reports_unbuilt(std::string_view text) -> bool {
  return text.contains("is not supported yet");
}

/// Compiles and runs `source` on the VM as `cinder` does, for its diagnostics.
auto run_driver(const fs::path &source, const fs::path &scratch) -> outcome {
  auto cfg = cinder::driver::cli_config{
      .program_name = "cinder",
      .sources = {source.string()},
      .metadata_dir = (scratch / "meta").string(),
      .run = true,
      .run_function = "main",
  };
  cinder::driver::inject_stdlib_prelude(cfg);
  const auto report = cinder::driver::compile_sources(cfg, false);
  if (!report.has_value()) {
    return {.kind = "internal", .detail = report.error()};
  }
  auto text = report->diagnostics;
  const auto ran = report->run.has_value() && report->run->succeeded;
  if (report->error_count == 0 && ran) {
    return {.kind = std::string(k_passed),
            .detail = std::format("main gave {}", report->run->exit_code)};
  }
  if (report->run.has_value()) {
    text += report->run->message;
  }
  if (const auto kind = later_stage_kind(text); !kind.empty()) {
    return {.kind = std::string(kind), .detail = text};
  }
  if (reports_unbuilt(text)) {
    return {.kind = "gap", .detail = text};
  }
  // The checker passed the program and running it failed, as by a panic.
  if (report->error_count == 0) {
    return {.kind = "wrong", .detail = text};
  }
  return {.kind = "rejected", .detail = text};
}

auto run_valid(const fs::path &source, const fs::path &scratch) -> outcome {
  auto reported = run_driver(source, scratch);
  if (reported.kind != k_passed) {
    return reported;
  }
  const auto seen = cinder::testing::codegen_corpus::survey(source, true);
  if (seen.passed && seen.llvm_passed) {
    return {.kind = std::string(k_passed), .detail = {}};
  }
  return {.kind = "wrong",
          .detail = seen.passed ? "LLVM: " + seen.llvm_status : seen.status};
}

/// Whether the checker reported an error at a mistake in `lines`, or a feature
/// that is not built where one is used. `lines` is the part of `source` after
/// line `before`.
auto reports_mistake(std::string_view reported, const fs::path &source,
                     std::string_view lines, int before) -> bool {
  auto places = std::vector<std::string>{};
  auto unbuilt_places = std::vector<std::string>{};
  auto in = std::istringstream(std::string(lines));
  auto number = before;
  for (auto line = std::string{}; std::getline(in, line);) {
    ++number;
    if (line.ends_with(grid::k_mistake_marker) ||
        line.ends_with(grid::k_settles_marker) ||
        line.ends_with(grid::k_unbuilt_marker)) {
      (line.ends_with(grid::k_unbuilt_marker) ? unbuilt_places : places)
          .push_back(
              std::format("/{}:{}:", source.filename().string(), number));
    }
  }
  // Each error starts a line, and its first `-->` is where it is.
  constexpr auto start = std::string_view{"error: "};
  while (!reported.empty()) {
    const auto next = reported.find("\nerror: ");
    const auto error = reported.substr(0, next);
    reported = next == std::string_view::npos ? std::string_view{}
                                              : reported.substr(next + 1);
    const auto arrow = error.find("--> ");
    if (!error.starts_with(start) || arrow == std::string_view::npos ||
        !later_stage_kind(error).empty()) {
      continue;
    }
    const auto location = error.substr(arrow, error.find('\n', arrow) - arrow);
    const auto &expected = reports_unbuilt(error) ? unbuilt_places : places;
    if (std::ranges::any_of(expected, [&](const std::string &place) -> bool {
          return location.contains(place);
        })) {
      return true;
    }
  }
  return false;
}

/// An expression that runs `cell`, whose program is in `module`.
auto call_of(const grid::cell &cell, std::string_view module) -> std::string {
  const auto is_task = cell.program.contains("async def answer()");
  return std::format("{}{}answer()", is_task ? "await " : "", module);
}

/// `cell`'s program as it stands in `module`.
auto placed(const grid::cell &cell, std::string_view module) -> std::string {
  return grid::fill(cell.program, {{"here", module}});
}

/// The outcome of one cell compiled as a program of its own.
auto run_alone(const grid::cell &cell, const fs::path &scratch) -> outcome {
  const auto source = scratch / "cell.cn";
  std::ofstream(source) << std::format(
      "# expect: {}\nmodule test_grid.cell\n{}"
      "async def main() -> int32:\n    return {}\n",
      cell.result.value_or(0), placed(cell, "test_grid.cell"),
      call_of(cell, ""));
  if (cell.result.has_value()) {
    return run_valid(source, scratch);
  }
  auto reported = run_driver(source, scratch);
  if (reported.kind == k_passed) {
    return {.kind = "accepted", .detail = reported.detail};
  }
  if (reported.kind == "rejected" || reported.kind == "gap") {
    reported.kind = reports_mistake(reported.detail, source, cell.program, 2)
                        ? std::string(k_passed)
                        : std::string{"misplaced"};
  }
  return reported;
}

/// One program with each cell in a submodule `c<index>`. `main` returns the
/// number of the first cell that gives a wrong value, counted from 1, or 0.
struct batch_program {
  std::string text;
  std::vector<int> lines_before; ///< Lines ahead of each cell's program.
};

auto make_batch(const std::vector<grid::cell> &cells) -> batch_program {
  auto out = batch_program{.text = "# expect: 0\nmodule test_grid.batch\n",
                           .lines_before = {}};
  auto calls = std::string{"async def main() -> int32:\n"};
  for (auto at = size_t{0}; at < cells.size(); ++at) {
    out.text += std::format("module c{}:\n", at);
    out.lines_before.push_back(
        static_cast<int>(std::ranges::count(out.text, '\n')));
    auto program = std::istringstream(
        placed(cells[at], std::format("test_grid.batch.c{}", at)));
    for (auto line = std::string{}; std::getline(program, line);) {
      out.text += line.empty() ? "\n" : std::format("    {}\n", line);
    }
    if (cells[at].result.has_value()) {
      calls += std::format("    let r{0} = {1}\n"
                           "    if r{0} != {2}:\n"
                           "        return {3}\n",
                           at, call_of(cells[at], std::format("c{}.", at)),
                           *cells[at].result, at + 1);
    }
  }
  out.text += calls + "    return 0\n";
  return out;
}

/// The names of the cells that pass when `cells` are compiled together. The
/// others have to run alone to tell.
auto run_batch(const std::vector<grid::cell> &cells, const fs::path &scratch)
    -> std::vector<std::string> {
  const auto source = scratch / "batch.cn";
  const auto batch = make_batch(cells);
  std::ofstream(source) << batch.text;
  auto passed = std::vector<std::string>{};
  const auto valid = cells.front().result.has_value();
  if (valid) {
    const auto seen = cinder::testing::codegen_corpus::survey(source, true);
    std::cout << seen.status << "; LLVM: " << seen.llvm_status << '\n';
    if (seen.passed && seen.llvm_passed) {
      for (const auto &cell : cells) {
        passed.push_back(cell.name);
      }
    }
    return passed;
  }
  const auto reported = run_driver(source, scratch);
  std::cout << reported.kind << '\n' << reported.detail << '\n';
  for (auto at = size_t{0}; at < cells.size(); ++at) {
    if (reports_mistake(reported.detail, source, cells[at].program,
                        batch.lines_before[at])) {
      passed.push_back(cells[at].name);
    }
  }
  return passed;
}

/// `--child <grid> <scratch dir>`: runs the cells named in the file `cells`
/// of the scratch directory. For one cell, `outcome` gets its kind and then
/// the detail; for several, the names of those that passed.
auto run_child(const std::vector<std::string> &args) -> int {
  expect(args.size() == 2, "usage: --child <grid> <scratch dir>");
  alarm(k_time_limit_seconds);
  const auto scratch = fs::path(args[1]);
  auto names = std::set<std::string>{};
  auto in = std::ifstream(scratch / "cells");
  for (auto name = std::string{}; std::getline(in, name);) {
    names.insert(name);
  }
  auto cells = cells_of(args[0]);
  std::erase_if(cells, [&](const grid::cell &cell) -> bool {
    return !names.contains(cell.name);
  });
  expect(!cells.empty() && cells.size() == names.size(),
         "a cell to run is not in the grid");
  auto text = std::string{};
  if (cells.size() == 1) {
    const auto seen = run_alone(cells.front(), scratch);
    text = seen.kind + "\n" + seen.detail;
  } else {
    for (const auto &name : run_batch(cells, scratch)) {
      text += name + "\n";
    }
  }
  std::ofstream(scratch / "outcome") << text;
  return 0;
}

// --- The parent -----------------------------------------------------------

/// Runs `args` with its output sent to `log`. Gives the wait status.
auto run_process(const std::vector<std::string> &args, const fs::path &log)
    -> int {
  auto actions = posix_spawn_file_actions_t{};
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 1, log.c_str(),
                                   O_WRONLY | O_CREAT | O_TRUNC, 0600);
  posix_spawn_file_actions_adddup2(&actions, 1, 2);
  auto argv = std::vector<char *>{};
  for (const auto &arg : args) {
    argv.push_back(const_cast<char *>(arg.c_str())); // NOLINT
  }
  argv.push_back(nullptr);
  auto pid = pid_t{};
  const auto rc =
      posix_spawn(&pid, argv[0], &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  expect(rc == 0, "could not start a child process");
  auto status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    expect(errno == EINTR, "could not wait for a child process");
  }
  return status;
}

/// Starts the child processes of one grid.
struct launcher {
  std::string self; ///< This binary.
  std::string grid_name;
  fs::path scratch;

  /// What a child that runs `cells` leaves behind.
  struct result {
    int status = 0;
    std::string outcome;
    std::string log;
  };

  [[nodiscard]] auto run(std::span<const grid::cell> cells) const -> result {
    static auto counter = std::atomic<unsigned>{0};
    const auto dir = scratch / std::to_string(counter++);
    fs::create_directories(dir);
    {
      auto names = std::ofstream(dir / "cells");
      for (const auto &cell : cells) {
        names << cell.name << '\n';
      }
    }
    const auto status =
        run_process({self, "--child", grid_name, dir.string()}, dir / "log");
    auto out = result{.status = status,
                      .outcome = read_file(dir / "outcome"),
                      .log = read_file(dir / "log")};
    fs::remove_all(dir);
    return out;
  }
};

auto observe_alone(const launcher &children, const grid::cell &cell)
    -> outcome {
  const auto ran = children.run(std::span(&cell, 1));
  if (WIFSIGNALED(ran.status)) {
    return {.kind = "crash",
            .detail = WTERMSIG(ran.status) == SIGALRM
                          ? std::string{"did not finish"}
                          : std::format("signal {}\n{}", WTERMSIG(ran.status),
                                        ran.log)};
  }
  const auto eol = ran.outcome.find('\n');
  if (eol == std::string::npos) {
    return {.kind = "crash", .detail = "no outcome: " + ran.log};
  }
  return {.kind = ran.outcome.substr(0, eol),
          .detail = ran.outcome.substr(eol + 1)};
}

/// Runs `work(0)` to `work(count - 1)`, a few at a time.
template <class Work> auto in_parallel(size_t count, const Work &work) -> void {
  auto next = std::atomic<size_t>{0};
  auto threads = std::vector<std::thread>{};
  const auto workers = std::max<size_t>(std::thread::hardware_concurrency(), 2);
  for (auto worker = size_t{0}; worker < workers; ++worker) {
    threads.emplace_back([&] -> void {
      for (auto at = next++; at < count; at = next++) {
        work(at);
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
}

/// Runs `cells` together. Those that do not pass run again in two halves,
/// down to one cell, whose outcome is then its own. Calls `report` once for
/// each cell.
auto settle(const launcher &children, std::vector<grid::cell> cells,
            const std::function<void(const grid::cell &, outcome)> &report)
    -> void {
  if (cells.size() == 1) {
    report(cells.front(), observe_alone(children, cells.front()));
    return;
  }
  auto passed = std::set<std::string>{};
  auto lines = std::istringstream(children.run(cells).outcome);
  for (auto name = std::string{}; std::getline(lines, name);) {
    passed.insert(name);
  }
  auto rest = std::vector<grid::cell>{};
  for (const auto &cell : cells) {
    if (passed.contains(cell.name)) {
      report(cell, {.kind = std::string(k_passed), .detail = {}});
    } else {
      rest.push_back(cell);
    }
  }
  if (rest.empty()) {
    return;
  }
  const auto half =
      rest.begin() + static_cast<std::ptrdiff_t>((rest.size() + 1) / 2);
  settle(children, {rest.begin(), half}, report);
  if (half != rest.end()) {
    settle(children, {half, rest.end()}, report);
  }
}

/// What happened to each cell. `alone` says which ones skip the batches.
auto observe_all(const launcher &children, const std::vector<grid::cell> &cells,
                 const std::function<bool(const grid::cell &)> &alone)
    -> std::map<std::string, outcome> {
  // A batch holds valid cells or invalid ones, not both.
  auto batches = std::vector<std::vector<grid::cell>>{};
  auto valid = std::vector<grid::cell>{};
  auto invalid = std::vector<grid::cell>{};
  const auto flush = [&](std::vector<grid::cell> &batch) -> void {
    if (!batch.empty()) {
      batches.push_back(std::exchange(batch, {}));
    }
  };
  for (const auto &cell : cells) {
    if (alone(cell)) {
      batches.push_back({cell});
      continue;
    }
    auto &batch = cell.result.has_value() ? valid : invalid;
    batch.push_back(cell);
    if (batch.size() == k_batch_size) {
      flush(batch);
    }
  }
  flush(valid);
  flush(invalid);

  auto seen = std::map<std::string, outcome>{};
  auto lock = std::mutex{};
  in_parallel(batches.size(), [&](size_t at) -> void {
    settle(children, batches[at],
           [&](const grid::cell &cell, outcome result) -> void {
             const auto held = std::scoped_lock(lock);
             seen[cell.name] = std::move(result);
           });
  });
  return seen;
}

struct known_failure {
  std::string todo;
  std::string kind;
};

auto find_known_failures() -> fs::path {
  const auto relative = fs::path("src/testdata/test_grid/known_failures.txt");
  if (const auto *srcdir = std::getenv("TEST_SRCDIR"); srcdir != nullptr) {
    return fs::path(srcdir) / "_main" / relative;
  }
  return relative;
}

auto read_known_failures() -> std::map<std::string, known_failure> {
  const auto path = find_known_failures();
  auto in = std::ifstream(path);
  expect(in.is_open(), std::format("could not open {}", path.string()));
  auto known = std::map<std::string, known_failure>{};
  for (auto line = std::string{}; std::getline(in, line);) {
    if (line.empty() || line.starts_with('#')) {
      continue;
    }
    auto words = std::istringstream(line);
    auto entry = known_failure{};
    auto name = std::string{};
    auto extra = std::string{};
    words >> entry.todo >> entry.kind >> name;
    expect(!name.empty() && !(words >> extra) &&
               std::ranges::all_of(
                   entry.todo,
                   [](char c) -> bool { return c >= '0' && c <= '9'; }),
           std::format("known_failures.txt: expected `<todo item> <kind> "
                       "<cell>`, got `{}`",
                       line));
    expect(known.emplace(name, entry).second,
           std::format("known_failures.txt lists `{}` twice", name));
  }
  return known;
}

auto indented(std::string_view text) -> std::string {
  auto out = std::string{"      "};
  for (const auto c : text) {
    out += c;
    if (c == '\n') {
      out += "      ";
    }
  }
  return out;
}

/// The start of what a cell printed. `CINDER_GRID_FILTER` shows all of it.
auto summary(const std::string &detail) -> std::string {
  auto end = size_t{0};
  for (auto line = 0; line < 8 && end != std::string::npos; ++line) {
    end = detail.find('\n', end == 0 ? 0 : end + 1);
  }
  return indented(detail.substr(0, end));
}

/// What is wrong with the list for this cell, if anything.
auto disagreement(const grid::cell &cell, const outcome &seen,
                  const std::map<std::string, known_failure> &known)
    -> std::string {
  const auto entry = known.find(cell.name);
  if (entry == known.end()) {
    return seen.kind == k_passed
               ? std::string{}
               : std::format("{} {}: a new failure\n{}", seen.kind, cell.name,
                             summary(seen.detail));
  }
  const auto &[todo, kind] = entry->second;
  if (seen.kind == k_passed) {
    return std::format("{} passes now: delete its line, which names todo item "
                       "{}, from known_failures.txt",
                       cell.name, todo);
  }
  if (seen.kind != kind) {
    return std::format(
        "{} is listed as `{}` (todo item {}) but is now `{}`\n{}", cell.name,
        kind, todo, seen.kind, summary(seen.detail));
  }
  return {};
}

auto run_grid(const std::string &self, const std::string &grid_name) -> void {
  const auto known = read_known_failures();
  auto names = std::set<std::string>{};
  for (const auto *each : k_grids) {
    for (const auto &cell : cells_of(each)) {
      expect(names.insert(cell.name).second,
             std::format("two cells are named `{}`", cell.name));
    }
  }
  for (const auto &[name, entry] : known) {
    expect(names.contains(name),
           std::format("known_failures.txt lists `{}`, which is not a cell",
                       name));
  }

  auto cells = cells_of(grid_name);
  // A cell that fails already says nothing beside another value.
  std::erase_if(cells, [&](const grid::cell &cell) -> bool {
    auto name = std::string_view{cell.name};
    if (!name.ends_with(k_beside_owned)) {
      return false;
    }
    name.remove_suffix(k_beside_owned.size());
    return known.contains(std::string(name));
  });
  const auto *filter = std::getenv("CINDER_GRID_FILTER");
  const auto filtered = filter != nullptr && *filter != '\0';
  if (filtered) {
    std::erase_if(cells, [&](const grid::cell &cell) -> bool {
      return !cell.name.contains(filter);
    });
  }
  expect(!cells.empty(), "no cell to run");

  const auto scratch =
      fs::temp_directory_path() / std::format("cinder_test_grid_{}", getpid());
  const auto all = observe_all(
      launcher{.self = self, .grid_name = grid_name, .scratch = scratch}, cells,
      [&](const grid::cell &cell) -> bool {
        return filtered || cell.alone || known.contains(cell.name);
      });
  fs::remove_all(scratch);
  auto kinds = std::map<std::string, int>{};
  auto disagreements = 0;
  for (const auto &cell : cells) {
    const auto &seen = all.at(cell.name);
    ++kinds[seen.kind];
    if (filtered) {
      std::cout << std::format("{} {}\n{}\n{}\n", seen.kind, cell.name,
                               indented(cell.program), indented(seen.detail));
    }
    if (const auto text = disagreement(cell, seen, known); !text.empty()) {
      std::cerr << "test grid: " << text << '\n';
      ++disagreements;
    }
  }
  std::cout << std::format("test grid `{}`: {} cells", grid_name, cells.size());
  for (const auto &[kind, count] : kinds) {
    std::cout << std::format(", {} {}", count, kind);
  }
  std::cout << '\n';
  if (disagreements != 0) {
    fail(std::format("{} cell(s) do not agree with known_failures.txt; set "
                     "CINDER_GRID_FILTER to a cell's name to see its program",
                     disagreements));
  }
}

} // namespace

auto main(int argc, char *argv[]) -> int {
  try {
    const auto args = std::vector<std::string>(argv, argv + argc);
    if (args.size() > 1 && args[1] == "--child") {
      return run_child({args.begin() + 2, args.end()});
    }
    expect(args.size() == 2, "usage: test_grid_test <grid>");
    run_grid(args[0], args[1]);
  } catch (const std::exception &error) {
    std::cerr << "test failed: " << error.what() << '\n';
    return 1;
  }
  return 0;
}
