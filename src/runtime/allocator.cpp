#include "src/runtime/allocator.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <print>
#include <string_view>
#include <utility>
#include <vector>

#include "src/runtime/arena.h"

namespace cinder::runtime {
namespace {

/// Rounds a byte count up to the 8-byte granularity every Cinder heap block is
/// sized and aligned at (the uniform 8-byte slot). Doing it here rather than in
/// each caller means a `realloc` that grows a block by less than a slot is a
/// no-op in `system` mode too, not just in the arena.
[[nodiscard]] auto round_to_slot(uint64_t bytes) -> size_t {
  return static_cast<size_t>((bytes + 7) & ~uint64_t{7});
}

[[noreturn]] void out_of_memory(uint64_t bytes) {
  // No Cinder-level failure channel exists for allocation yet (`rt_alloc`
  // returns a bare `*mut byte`, not a `result`), so this aborts rather than
  // handing generated code a null it has no way to check. Phrased like a
  // compiler diagnostic because it is the user who sees it.
  std::println(stderr,
               "cinder: out of memory\n"
               "  could not allocate {} bytes\n"
               "  note: Cinder's allocator has no failure channel yet, so an "
               "allocation that cannot be satisfied terminates the process",
               bytes);
  std::abort();
}

[[nodiscard]] auto resolve_mode() -> allocator_mode {
  const char *const requested = std::getenv("CINDER_ALLOCATOR");
  if (requested != nullptr && std::string_view{requested} == "arena") {
    return allocator_mode::arena;
  }
  return allocator_mode::system;
}

/// See `heap_allocation_count`.
thread_local uint64_t allocation_count = 0;

/// See `heap_allocation_count_all_threads`.
std::atomic<uint64_t> all_threads_allocation_count = 0;

/// See `heap_live_block_count`.
std::atomic<int64_t> live_blocks = 0;

/// See `heap_quarantine`: how many are alive on this thread, and the blocks
/// freed while one was.
thread_local int quarantine_depth = 0;
thread_local std::vector<void *> quarantined{};

[[nodiscard]] auto quarantining() -> bool { return quarantine_depth > 0; }

/// Frees a system-mode block now.
auto release(void *ptr) -> void {
  live_blocks.fetch_sub(1, std::memory_order_relaxed);
  std::free(ptr);
}

} // namespace

heap_quarantine::heap_quarantine() { ++quarantine_depth; }

heap_quarantine::~heap_quarantine() {
  if (--quarantine_depth > 0) {
    return;
  }
  // No address is reused while its block is held, so one listed twice was
  // freed twice.
  auto held = std::exchange(quarantined, {});
  std::ranges::sort(held, std::less<>{});
  const auto repeated = std::ranges::unique(held);
  held.erase(repeated.begin(), repeated.end());
  for (auto *ptr : held) {
    release(ptr);
  }
}

auto heap_allocation_count() -> uint64_t { return allocation_count; }

auto heap_allocation_count_all_threads() -> uint64_t {
  return all_threads_allocation_count.load(std::memory_order_relaxed);
}

auto heap_live_block_count() -> int64_t {
  return live_blocks.load(std::memory_order_relaxed);
}

auto active_allocator_mode() -> allocator_mode {
  static const allocator_mode mode = resolve_mode();
  return mode;
}

} // namespace cinder::runtime

extern "C" auto cinder_heap_alloc(uint64_t bytes) -> void * {
  const auto size = cinder::runtime::round_to_slot(bytes);
  if (size == 0) {
    return nullptr;
  }
  ++cinder::runtime::allocation_count;
  cinder::runtime::all_threads_allocation_count.fetch_add(
      1, std::memory_order_relaxed);
  cinder::runtime::live_blocks.fetch_add(1, std::memory_order_relaxed);
  if (cinder::runtime::active_allocator_mode() ==
      cinder::runtime::allocator_mode::arena) {
    return cinder::runtime::global_arena().allocate(size);
  }
  // `calloc` rather than `malloc` + `memset`: both backends materialize an
  // aggregate by allocating its slot block and storing only the fields that
  // have an initializer, so the zeroing is load-bearing, and `calloc` can
  // get it from fresh pages for free. Alignment: every platform's `calloc`
  // returns memory aligned for `max_align_t` (>= 8 everywhere Cinder builds),
  // which is what the 8-byte slot invariant needs.
  void *const block = std::calloc(size, 1);
  if (block == nullptr) {
    cinder::runtime::out_of_memory(bytes);
  }
  return block;
}

extern "C" auto cinder_heap_realloc(void *ptr, uint64_t old_bytes,
                                    uint64_t new_bytes) -> void * {
  const auto old_size = cinder::runtime::round_to_slot(old_bytes);
  const auto new_size = cinder::runtime::round_to_slot(new_bytes);
  if (ptr == nullptr) {
    return cinder_heap_alloc(new_bytes);
  }
  if (new_size == 0) {
    cinder_heap_free(ptr, old_bytes);
    return nullptr;
  }
  if (new_size == old_size) {
    return ptr;
  }

  if (cinder::runtime::active_allocator_mode() ==
      cinder::runtime::allocator_mode::arena) {
    // The arena cannot grow a block in place and cannot reclaim the old one,
    // so every resize is a fresh allocation plus a copy. The new block is
    // already zeroed by `bump_arena::allocate`, so only the surviving prefix
    // needs copying.
    void *const grown = cinder::runtime::global_arena().allocate(new_size);
    std::memcpy(grown, ptr, std::min(old_size, new_size));
    return grown;
  }

  if (cinder::runtime::quarantining()) {
    // The old block must keep its bytes, so the new one is a copy.
    void *const moved = cinder_heap_alloc(new_bytes);
    std::memcpy(moved, ptr, std::min(old_size, new_size));
    cinder_heap_free(ptr, old_bytes);
    return moved;
  }
  void *const grown = std::realloc(ptr, new_size);
  if (grown == nullptr) {
    cinder::runtime::out_of_memory(new_bytes);
  }
  if (new_size > old_size) {
    // `realloc` leaves the growth uninitialized; the zero-fill guarantee
    // `allocator.h` documents covers it, because a list that grows its
    // capacity must not expose stale bytes in the slots past its length.
    std::memset(static_cast<std::byte *>(grown) + old_size, 0, // NOLINT
                new_size - old_size);
  }
  return grown;
}

extern "C" void cinder_heap_free(void *ptr, uint64_t bytes) {
  (void)bytes;
  if (ptr == nullptr) {
    return;
  }
  if (cinder::runtime::active_allocator_mode() ==
      cinder::runtime::allocator_mode::arena) {
    return; // The arena never reclaims; see `allocator_mode`.
  }
  if (cinder::runtime::quarantining()) {
    cinder::runtime::quarantined.push_back(ptr);
    return;
  }
  cinder::runtime::release(ptr);
}

extern "C" auto cinder_heap_alloc_aligned(uint64_t bytes, uint64_t align)
    -> void * {
  if (align == 0 || (align & (align - 1)) != 0) {
    std::println(stderr,
                 "cinder: invalid allocation alignment {}\n"
                 "  note: an alignment must be a power of two",
                 align);
    std::abort();
  }
  if (align <= 8) {
    return cinder_heap_alloc(bytes);
  }
  const auto size = cinder::runtime::round_to_slot(bytes);
  if (size == 0) {
    return nullptr;
  }
  ++cinder::runtime::allocation_count;
  cinder::runtime::all_threads_allocation_count.fetch_add(
      1, std::memory_order_relaxed);
  cinder::runtime::live_blocks.fetch_add(1, std::memory_order_relaxed);
  if (cinder::runtime::active_allocator_mode() ==
      cinder::runtime::allocator_mode::arena) {
    return cinder::runtime::global_arena().allocate(size,
                                                    static_cast<size_t>(align));
  }
  // `aligned_alloc` wants a size that is a multiple of the alignment, and
  // does not zero what it returns.
  const auto padded = (size + static_cast<size_t>(align) - 1) /
                      static_cast<size_t>(align) * static_cast<size_t>(align);
  void *const block = std::aligned_alloc(static_cast<size_t>(align), padded);
  if (block == nullptr) {
    cinder::runtime::out_of_memory(bytes);
  }
  std::memset(block, 0, padded);
  return block;
}

extern "C" auto cinder_heap_realloc_aligned(void *ptr, uint64_t old_bytes,
                                            uint64_t new_bytes, uint64_t align)
    -> void * {
  if (ptr == nullptr) {
    return cinder_heap_alloc_aligned(new_bytes, align);
  }
  if (new_bytes == 0) {
    cinder_heap_free(ptr, old_bytes);
    return nullptr;
  }
  // Always a fresh block and a copy: the C library cannot grow an over-aligned
  // block in place, and the new block is already zeroed past the prefix.
  void *const grown = cinder_heap_alloc_aligned(new_bytes, align);
  std::memcpy(grown, ptr, std::min(old_bytes, new_bytes));
  cinder_heap_free(ptr, old_bytes);
  return grown;
}

// --------------------------------------------------------------------------
//  Intrinsic entry points (see allocator.h) — `bytes`/`old_bytes`/
//  `new_bytes` cross as plain native `uint64_t`s now, no boxing needed.
// --------------------------------------------------------------------------

extern "C" auto cinder_rt_alloc(uint64_t bytes) -> uint64_t * {
  return static_cast<uint64_t *>(cinder_heap_alloc(bytes));
}

extern "C" auto cinder_rt_realloc(uint64_t *ptr, uint64_t old_bytes,
                                  uint64_t new_bytes) -> uint64_t * {
  return static_cast<uint64_t *>(
      cinder_heap_realloc(ptr, old_bytes, new_bytes));
}

extern "C" auto cinder_rt_free(uint64_t *ptr, uint64_t bytes) -> uint64_t * {
  cinder_heap_free(ptr, bytes);
  return nullptr; // Cinder `unit`; see allocator.h.
}
