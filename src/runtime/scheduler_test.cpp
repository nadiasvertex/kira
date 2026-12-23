#include "src/runtime/scheduler.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include "src/runtime/coroutine.h"
#include "src/testing/test_assert.h"

namespace {

using cinder::testing::expect;
namespace co = cinder::runtime::coroutine;
namespace sched = cinder::runtime::scheduler;

/// A task for these tests: the six coroutine slots, with the `state_ptr`
/// slot pointing at a `body` the test runner calls in place of a compiled
/// step function.
struct fake_task {
  std::array<uint64_t, co::k_slot_count> slots{};
  /// Runs one poll; returns the step function's status word.
  uint64_t (*body)(fake_task &) = nullptr;
  uint64_t input = 0;
  fake_task *other = nullptr;
  std::vector<fake_task *> many{};
  /// Which of the awaits in `body` is next.
  size_t cursor = 0;

  auto raw() -> uint64_t * { return slots.data(); }
};

auto run_fake(void * /*context*/, uint64_t *task) -> uint64_t {
  auto *self = reinterpret_cast<fake_task *>(task); // slots is the first member
  return self->body(*self);
}

auto fake_runner() -> sched::runner { return sched::runner{.run = run_fake}; }

auto result_of(fake_task &t) -> uint64_t { return t.slots[co::k_value_slot]; }

auto yield_result(fake_task &t, uint64_t value) -> uint64_t {
  t.slots[co::k_value_slot] = value;
  return co::raw(co::status::suspended);
}

// A task that produces `input * 2`.
auto double_body(fake_task &t) -> uint64_t {
  return yield_result(t, t.input * 2);
}

// Awaits `other`, which nobody has spawned, and adds one to its result.
auto add_one_body(fake_task &t) -> uint64_t {
  if (!sched::await_poll(t.raw(), t.other->raw())) {
    return co::raw(co::status::pending);
  }
  return yield_result(t, result_of(*t.other) + 1);
}

auto test_block_on_runs_a_task() -> void {
  auto task = fake_task{.body = double_body, .input = 21};
  sched::block_on(task.raw(), sched::pool::io, fake_runner());
  expect(result_of(task) == 42, "block_on should run the task to its result");
  expect(sched::is_finished(task.raw()), "the task should be finished");
}

auto test_await_of_an_unstarted_task_goes_pending_then_resumes() -> void {
  auto inner = fake_task{.body = double_body, .input = 5};
  auto outer = fake_task{.body = add_one_body, .other = &inner};
  sched::block_on(outer.raw(), sched::pool::io, fake_runner());
  expect(result_of(outer) == 11,
         "outer should see the inner task's result plus one");
  expect(sched::is_finished(inner.raw()),
         "awaiting should have started the inner task");
}

auto throwing_body(fake_task & /*t*/) -> uint64_t {
  throw std::runtime_error("boom");
}

auto test_a_failing_task_rethrows_in_the_awaiter() -> void {
  auto task = fake_task{.body = throwing_body};
  auto caught = false;
  try {
    sched::block_on(task.raw(), sched::pool::io, fake_runner());
  } catch (const std::runtime_error &error) {
    caught = std::string_view(error.what()) == "boom";
  }
  expect(caught, "block_on should rethrow the task's failure");

  // A task awaiting the failed one fails the same way.
  auto outer = fake_task{.body = add_one_body, .other = &task};
  caught = false;
  try {
    sched::block_on(outer.raw(), sched::pool::io, fake_runner());
  } catch (const std::runtime_error &) {
    caught = true;
  }
  expect(caught, "a task awaiting a failed task should fail too");
}

// Waits on `other` forever; once cancelled it proceeds and finishes.
auto wait_forever_body(fake_task &t) -> uint64_t {
  if (!sched::await_poll(t.raw(), t.other->raw())) {
    return co::raw(co::status::pending);
  }
  const auto cancelled =
      t.slots[co::k_status_slot] == co::raw(co::status::cancel_requested);
  return yield_result(t, cancelled ? 99 : 0);
}

auto test_cancel_unblocks_a_waiting_task() -> void {
  // `stuck` returns pending without registering a wake, so it never
  // finishes and `waiter` stays waiting on it until cancelled.
  auto stuck = fake_task{.body = [](fake_task &t) -> uint64_t {
    return t.slots[co::k_status_slot] == co::raw(co::status::cancel_requested)
               ? co::raw(co::status::done)
               : co::raw(co::status::pending);
  }};
  auto waiter = fake_task{.body = wait_forever_body, .other = &stuck};
  sched::spawn(waiter.raw(), sched::pool::io, fake_runner());
  // Let the worker park `waiter` on `stuck` before cancelling it.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  expect(sched::cancel(waiter.raw()), "the scheduler owns the waiter");
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!sched::is_finished(waiter.raw()) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(sched::is_finished(waiter.raw()),
         "cancelling a waiting task should let it unwind");
  expect(result_of(waiter) == 99, "the task should have seen the cancel");
  // Let `stuck` unwind too, so it does not keep the scheduler from idling.
  expect(sched::cancel(stuck.raw()), "the scheduler owns the stuck task");
  sched::wait_idle();
}

// ---- A task queued behind a busy worker ----------------------------------

std::atomic<int> g_started{0};

// Waits until a second task has started, which only happens if the pool runs
// the two at once. Gives up after a deadline so a regression fails the test
// instead of hanging it.
auto rendezvous_body(fake_task &t) -> uint64_t {
  g_started.fetch_add(1);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (g_started.load() < 2 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return yield_result(t, g_started.load() >= 2 ? 1 : 0);
}

auto test_a_second_task_does_not_wait_behind_a_busy_worker() -> void {
  auto first = fake_task{.body = rendezvous_body};
  auto second = fake_task{.body = rendezvous_body};
  sched::spawn(first.raw(), sched::pool::cpu, fake_runner());
  // Let a worker pick `first` up, so it is busy when `second` arrives.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  sched::spawn(second.raw(), sched::pool::cpu, fake_runner());
  sched::wait_idle();
  expect(result_of(first) == 1 && result_of(second) == 1,
         "two cpu tasks should run at the same time");
}

// ---- Many tasks on the cpu pool ------------------------------------------

std::atomic<uint64_t> g_ran{0};
std::mutex g_threads_mutex;
std::set<std::thread::id> g_threads;

auto count_body(fake_task &t) -> uint64_t {
  std::this_thread::sleep_for(std::chrono::microseconds(200));
  g_ran.fetch_add(t.input, std::memory_order_relaxed);
  {
    const auto lock = std::scoped_lock(g_threads_mutex);
    g_threads.insert(std::this_thread::get_id());
  }
  return yield_result(t, t.input);
}

// Awaits every task in `many` in order, summing their results.
auto sum_body(fake_task &t) -> uint64_t {
  while (t.cursor < t.many.size()) {
    if (!sched::await_poll(t.raw(), t.many[t.cursor]->raw())) {
      return co::raw(co::status::pending);
    }
    t.input += result_of(*t.many[t.cursor]);
    ++t.cursor;
  }
  return yield_result(t, t.input);
}

auto test_cpu_pool_runs_every_task_in_parallel() -> void {
  constexpr size_t count = 400;
  auto tasks = std::vector<fake_task>(count);
  auto parent = fake_task{.body = sum_body};
  uint64_t expected = 0;
  for (size_t i = 0; i < count; ++i) {
    tasks[i].body = count_body;
    tasks[i].input = i + 1;
    expected += i + 1;
    parent.many.push_back(&tasks[i]);
    sched::spawn(tasks[i].raw(), sched::pool::cpu, fake_runner());
  }
  sched::spawn(parent.raw(), sched::pool::cpu, fake_runner());
  sched::wait_idle();
  expect(g_ran.load() == expected, "every task should have run exactly once");
  expect(result_of(parent) == expected,
         "the parent should have summed every result");
  expect(sched::is_finished(parent.raw()), "the parent should be finished");
  expect(g_threads.size() > 1,
         "the cpu pool should have used more than one thread");
}

auto test_block_on_all_waits_for_every_task() -> void {
  auto a = fake_task{.body = double_body, .input = 3};
  auto b = fake_task{.body = double_body, .input = 4};
  auto group = std::array<uint64_t *, 2>{a.raw(), b.raw()};
  sched::block_on_all(group.data(), group.size(), sched::pool::io,
                      fake_runner());
  expect(result_of(a) == 6 && result_of(b) == 8,
         "block_on_all should return only once every task has its result");
}

auto test_a_failure_in_a_group_cancels_the_rest() -> void {
  // `stuck` never finishes on its own; it finishes only once cancelled.
  auto stuck = fake_task{.body = [](fake_task &t) -> uint64_t {
    return t.slots[co::k_status_slot] == co::raw(co::status::cancel_requested)
               ? co::raw(co::status::done)
               : co::raw(co::status::pending);
  }};
  auto failing = fake_task{.body = throwing_body};
  auto group = std::array<uint64_t *, 2>{stuck.raw(), failing.raw()};
  auto caught = false;
  try {
    sched::block_on_all(group.data(), group.size(), sched::pool::io,
                        fake_runner());
  } catch (const std::runtime_error &error) {
    caught = std::string_view(error.what()) == "boom";
  }
  expect(caught, "block_on_all should rethrow the failing task's failure");
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!sched::is_finished(stuck.raw()) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(sched::is_finished(stuck.raw()),
         "the sibling of a failed task should have been cancelled");
}

} // namespace

// Waits for `other`, then records that it saw it finish.
auto await_other_body(fake_task &t) -> uint64_t {
  if (!sched::await_poll(t.raw(), t.other->raw())) {
    return co::raw(co::status::pending);
  }
  t.input = sched::is_finished(t.other->raw()) ? 1 : 0;
  return co::raw(co::status::done);
}

// Waits for the scheduler to take over `t`.
auto wait_until_owned(fake_task &t) -> void {
  while (std::atomic_ref(t.slots[co::k_record_slot])
             .load(std::memory_order_acquire) == 0) {
    std::this_thread::yield();
  }
}

// Finishes only when cancelled, after a delay long enough for a parent that
// did not wait to be seen as finished first.
auto slow_to_stop_body(fake_task &t) -> uint64_t {
  if (t.slots[co::k_status_slot] == co::raw(co::status::cancel_requested)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    t.input = 1;
    return co::raw(co::status::done);
  }
  return co::raw(co::status::pending);
}

auto test_a_cancelled_await_stops_the_task_it_waits_for() -> void {
  auto child = fake_task{.body = slow_to_stop_body};
  auto parent = fake_task{.body = await_other_body, .other = &child};
  sched::spawn(parent.raw(), sched::pool::cpu, fake_runner());
  wait_until_owned(child);
  (void)sched::cancel(parent.raw());
  sched::wait_idle();
  expect(parent.input == 1,
         "a cancelled task should finish after the task it awaited");
}

// Opens a crew holding `other` and waits, in its body, on `many[0]`.
auto waits_in_crew_body(fake_task &t) -> uint64_t {
  if (t.cursor == 0) {
    t.cursor = 1;
    auto *group = sched::crew_new();
    sched::crew_spawn(group, t.other->raw(), sched::pool::cpu, fake_runner());
  }
  if (!sched::await_poll(t.raw(), t.many[0]->raw())) {
    return co::raw(co::status::pending);
  }
  return co::raw(co::status::done);
}

auto test_a_cancel_reaches_a_crew_while_the_body_waits() -> void {
  // Both stay pending until cancelled. Without the reach into the crew,
  // `child` would only be asked once the parent got past `gate`.
  const auto until_cancelled = [](fake_task &t) -> uint64_t {
    return t.slots[co::k_status_slot] == co::raw(co::status::cancel_requested)
               ? yield_result(t, 1)
               : co::raw(co::status::pending);
  };
  auto child = fake_task{.body = until_cancelled};
  auto gate = fake_task{.body = until_cancelled};
  auto parent = fake_task{.body = waits_in_crew_body, .other = &child};
  parent.many.push_back(&gate);
  sched::spawn(parent.raw(), sched::pool::cpu, fake_runner());
  wait_until_owned(child);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  (void)sched::cancel(parent.raw());
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!sched::is_finished(child.raw()) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(sched::is_finished(child.raw()),
         "cancelling a task should reach its open crew at once");
  sched::wait_idle();
}

// Opens a crew holding `other`, then panics in the crew's body.
auto panics_in_crew_body(fake_task &t) -> uint64_t {
  auto *group = sched::crew_new();
  sched::crew_spawn(group, t.other->raw(), sched::pool::cpu, fake_runner());
  throw std::runtime_error("boom");
}

auto test_a_panic_in_a_crew_body_stops_the_crew_first() -> void {
  auto child = fake_task{.body = slow_to_stop_body};
  auto parent = fake_task{.body = panics_in_crew_body, .other = &child};
  auto threw = false;
  try {
    sched::block_on(parent.raw(), sched::pool::cpu, fake_runner());
  } catch (const std::runtime_error &) {
    threw = true;
  }
  expect(threw, "the panic should reach the caller");
  expect(child.input == 1,
         "the crew's task should stop before its owner finishes");
}

auto test_a_group_failure_waits_for_the_others() -> void {
  auto slow = fake_task{.body = slow_to_stop_body};
  auto bad = fake_task{.body = throwing_body};
  auto tasks = std::array{slow.raw(), bad.raw()};
  auto threw = false;
  try {
    sched::block_on_all(tasks.data(), tasks.size(), sched::pool::cpu,
                        fake_runner());
  } catch (const std::runtime_error &) {
    threw = true;
  }
  expect(threw, "the failure should reach the caller");
  expect(slow.input == 1, "a group should rethrow only once the rest stopped");
}

auto test_shutdown_stops_a_detached_task() -> void {
  auto child = fake_task{.body = slow_to_stop_body};
  sched::spawn(child.raw(), sched::pool::cpu, fake_runner());
  expect(sched::shutdown(), "a task that can stop should stop in time");
  expect(child.input == 1, "shutdown should cancel a detached task");
}

// Never reaches a cancellation check until `release` is set.
std::atomic<bool> release{false};
auto ignores_cancel_body(fake_task &t) -> uint64_t {
  while (!release.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  t.input = 1;
  return co::raw(co::status::done);
}

auto test_shutdown_gives_up_on_a_task_that_will_not_stop() -> void {
  auto stuck = fake_task{.body = ignores_cancel_body};
  sched::spawn(stuck.raw(), sched::pool::cpu, fake_runner());
  expect(!sched::shutdown(), "shutdown should report a task still running");
  release = true;
  sched::wait_idle();
}

/// A plain function on the only `io` worker: it blocks on a task that needs
/// that pool to run.
auto block_on_child(fake_task &t) -> uint64_t {
  sched::block_on(t.other->raw(), sched::pool::io, fake_runner());
  return yield_result(t, result_of(*t.other) + 1);
}

auto test_a_blocked_worker_gives_up_its_place() -> void {
  static auto child = fake_task{};
  static auto parent = fake_task{};
  child.body = +[](fake_task &t) -> uint64_t { return yield_result(t, 41); };
  parent.body = block_on_child;
  parent.other = &child;
  sched::block_on(parent.raw(), sched::pool::io, fake_runner());
  expect(result_of(parent) == 42,
         "expected a blocked worker's child to run on the same pool");
}

/// How many `io` polls are inside `count_running` right now, and the most
/// there have been.
auto polls_now = std::atomic<int>{0};
auto polls_peak = std::atomic<int>{0};

auto count_running(fake_task &t) -> uint64_t {
  const auto now = polls_now.fetch_add(1) + 1;
  auto peak = polls_peak.load();
  while (now > peak && !polls_peak.compare_exchange_weak(peak, now)) {
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  polls_now.fetch_sub(1);
  return yield_result(t, 1);
}

/// Stops counting while blocked, as the worker has given up its place, and
/// counts again once it has one back.
auto block_on_cpu_then_count(fake_task &t) -> uint64_t {
  sched::block_on(t.other->raw(), sched::pool::cpu, fake_runner());
  return count_running(t);
}

auto test_a_woken_worker_waits_for_a_place() -> void {
  // The child runs on the cpu pool, so it finishes while `other` is in the
  // middle of its poll on the spare `io` worker, and the parent wakes then.
  static auto child = fake_task{};
  static auto parent = fake_task{};
  static auto other = fake_task{};
  child.body = +[](fake_task &t) -> uint64_t {
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    return yield_result(t, 1);
  };
  parent.body = block_on_cpu_then_count;
  parent.other = &child;
  other.body = count_running;
  auto all = std::array{parent.raw(), other.raw()};
  sched::block_on_all(all.data(), all.size(), sched::pool::io, fake_runner());
  expect(polls_peak.load() == 1,
         "expected the single-worker io pool to run one poll at a time");
}

// ---- `await yield` -------------------------------------------------------

std::mutex g_turns_mutex;
std::vector<uint64_t> g_turns;

// Records its `input` three times and gives up its worker with `yield_poll`
// after each. `cursor` is even before a record and odd at a yield.
auto take_turns_body(fake_task &t) -> uint64_t {
  while (t.cursor < 6) {
    if (t.cursor % 2 == 0) {
      const auto lock = std::scoped_lock(g_turns_mutex);
      g_turns.push_back(t.input);
      ++t.cursor;
    }
    if (!sched::yield_poll(t.raw())) {
      return co::raw(co::status::pending);
    }
    ++t.cursor;
  }
  return yield_result(t, t.input);
}

auto test_yielding_tasks_take_turns_on_one_worker() -> void {
  // `io` has one worker here, and `block_on_all` queues both tasks before
  // either runs: each yield puts a task behind the other.
  auto a = fake_task{.body = take_turns_body, .input = 1};
  auto b = fake_task{.body = take_turns_body, .input = 2};
  auto group = std::array<uint64_t *, 2>{a.raw(), b.raw()};
  sched::block_on_all(group.data(), group.size(), sched::pool::io,
                      fake_runner());
  const auto want = std::vector<uint64_t>{1, 2, 1, 2, 1, 2};
  expect(g_turns == want,
         "two tasks yielding on one worker should take turns, in the order "
         "they were queued");
  expect(result_of(a) == 1 && result_of(b) == 2,
         "each task should finish after its third yield");
}

std::atomic<int> g_yields{0};

// Yields until cancelled; then records that it saw the cancel and stops.
auto yields_until_cancelled_body(fake_task &t) -> uint64_t {
  if (t.cursor == 1) {
    if (!sched::yield_poll(t.raw())) {
      return co::raw(co::status::pending);
    }
    t.cursor = 0;
  }
  if (t.slots[co::k_status_slot] == co::raw(co::status::cancel_requested)) {
    t.input = 1;
    return co::raw(co::status::done);
  }
  g_yields.fetch_add(1);
  t.cursor = 1;
  if (!sched::yield_poll(t.raw())) {
    return co::raw(co::status::pending);
  }
  return co::raw(co::status::done);
}

auto test_a_cancelled_task_stops_at_a_yield() -> void {
  auto task = fake_task{.body = yields_until_cancelled_body};
  sched::spawn(task.raw(), sched::pool::io, fake_runner());
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (g_yields.load() < 10 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(g_yields.load() >= 10, "a yielding task should keep being resumed");
  expect(sched::cancel(task.raw()), "the scheduler owns the yielding task");
  deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!sched::is_finished(task.raw()) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(sched::is_finished(task.raw()) && task.input == 1,
         "a cancelled task should see the cancel when it resumes at a yield");
  sched::wait_idle();
}

// ---- A cancel that arrives while the task is running ----------------------

std::atomic<bool> g_in_step{false};
std::atomic<bool> g_cancel_sent{false};

// Holds a step open until the test has cancelled the task running it.
auto wait_for_cancel_mid_step() -> void {
  g_in_step.store(true);
  while (!g_cancel_sent.load()) {
    std::this_thread::yield();
  }
}

auto cancel_mid_step(fake_task &task) -> void {
  g_in_step.store(false);
  g_cancel_sent.store(false);
  sched::spawn(task.raw(), sched::pool::cpu, fake_runner());
  while (!g_in_step.load()) {
    std::this_thread::yield();
  }
  (void)sched::cancel(task.raw());
  g_cancel_sent.store(true);
}

auto saw_cancel(const fake_task &t) -> uint64_t {
  return t.slots[co::k_status_slot] == co::raw(co::status::cancel_requested)
             ? 1
             : 0;
}

auto test_a_running_task_sees_a_cancel_at_a_finished_await() -> void {
  auto inner = fake_task{.body = double_body};
  sched::block_on(inner.raw(), sched::pool::cpu, fake_runner());
  auto task = fake_task{.body = [](fake_task &t) -> uint64_t {
                          wait_for_cancel_mid_step();
                          if (!sched::await_poll(t.raw(), t.other->raw())) {
                            return co::raw(co::status::pending);
                          }
                          t.input = saw_cancel(t);
                          return co::raw(co::status::done);
                        },
                        .other = &inner};
  cancel_mid_step(task);
  sched::wait_idle();
  expect(task.input == 1, "a task cancelled while it runs should see the "
                          "cancel at an await that does not suspend");
}

auto test_a_running_task_sees_a_cancel_as_it_resumes_from_a_yield() -> void {
  auto task = fake_task{.body = [](fake_task &t) -> uint64_t {
    if (t.cursor == 1) {
      wait_for_cancel_mid_step();
    }
    t.cursor = 1;
    if (!sched::yield_poll(t.raw())) {
      return co::raw(co::status::pending);
    }
    t.input = saw_cancel(t);
    return co::raw(co::status::done);
  }};
  cancel_mid_step(task);
  sched::wait_idle();
  expect(task.input == 1, "a task cancelled as it resumes from a yield should "
                          "see the cancel there");
}

auto test_a_pending_cancel_reaches_a_task_spawned_after_it() -> void {
  auto child = fake_task{.body = [](fake_task &t) -> uint64_t {
    return saw_cancel(t) == 1 ? co::raw(co::status::done)
                              : co::raw(co::status::pending);
  }};
  // Asked to stop, but only does so once `child` has, or after a while.
  auto gate = fake_task{.body = [](fake_task &t) -> uint64_t {
                          if (saw_cancel(t) == 0) {
                            return co::raw(co::status::pending);
                          }
                          const auto deadline =
                              std::chrono::steady_clock::now() +
                              std::chrono::seconds(5);
                          while (!sched::is_finished(t.other->raw()) &&
                                 std::chrono::steady_clock::now() < deadline) {
                            std::this_thread::sleep_for(
                                std::chrono::milliseconds(1));
                          }
                          t.input = sched::is_finished(t.other->raw()) ? 1 : 0;
                          return co::raw(co::status::done);
                        },
                        .other = &child};
  auto parent = fake_task{
      .body = [](fake_task &t) -> uint64_t {
        if (t.cursor == 0) {
          t.cursor = 1;
          auto *group = sched::crew_new();
          t.input = reinterpret_cast<uint64_t>(group); // NOLINT
          wait_for_cancel_mid_step();
          sched::crew_spawn(group, t.other->raw(), sched::pool::cpu,
                            fake_runner());
        }
        if (t.cursor == 1) {
          if (!sched::await_poll(t.raw(), t.many[0]->raw())) {
            return co::raw(co::status::pending);
          }
          t.cursor = 2;
        }
        auto *group = reinterpret_cast<sched::crew *>(t.input); // NOLINT
        if (!sched::crew_join_poll(t.raw(), group)) {
          return co::raw(co::status::pending);
        }
        sched::crew_free(group);
        return co::raw(co::status::done);
      },
      .other = &child};
  parent.many.push_back(&gate);
  // `gate` is running before the parent waits for it, so it has something to
  // stop.
  sched::spawn(gate.raw(), sched::pool::cpu, fake_runner());
  cancel_mid_step(parent);
  sched::wait_idle();
  expect(gate.input == 1, "a cancel should reach a crew task spawned before "
                          "the cancelled body next waits");
}

auto main() -> int {
  // Read when the cpu pool first starts, so set before any test spawns.
  setenv("CINDER_CPU_WORKERS", "4", 1);
  test_a_blocked_worker_gives_up_its_place();
  test_a_woken_worker_waits_for_a_place();
  test_block_on_runs_a_task();
  test_await_of_an_unstarted_task_goes_pending_then_resumes();
  test_a_failing_task_rethrows_in_the_awaiter();
  test_cancel_unblocks_a_waiting_task();
  test_block_on_all_waits_for_every_task();
  test_a_failure_in_a_group_cancels_the_rest();
  test_a_second_task_does_not_wait_behind_a_busy_worker();
  test_cpu_pool_runs_every_task_in_parallel();
  test_a_cancelled_await_stops_the_task_it_waits_for();
  test_a_cancel_reaches_a_crew_while_the_body_waits();
  test_a_panic_in_a_crew_body_stops_the_crew_first();
  test_a_group_failure_waits_for_the_others();
  test_yielding_tasks_take_turns_on_one_worker();
  test_a_cancelled_task_stops_at_a_yield();
  test_a_running_task_sees_a_cancel_at_a_finished_await();
  test_a_running_task_sees_a_cancel_as_it_resumes_from_a_yield();
  test_a_pending_cancel_reaches_a_task_spawned_after_it();
  test_shutdown_stops_a_detached_task();
  test_shutdown_gives_up_on_a_task_that_will_not_stop();
  return 0;
}
