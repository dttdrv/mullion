// contract: RecordingArena::Acquire rejects requests larger than kSize before block rounding (avoiding size_t
// overflow on SIZE_MAX-class inputs), hands out non-overlapping runs within Usable(), and reuses released blocks.
#include "../../src/d3d12/d3d12_recording_arena.hpp"
#include <cstdint>
#include <cstdio>
#include <limits>

namespace {
unsigned failures = 0;

void
check(bool cond, const char *what) {
  if (!cond) {
    std::printf("failed: %s\n", what);
    failures++;
  }
}
} // namespace

int
main() {
  mullion::RecordingArena arena;
  check(arena.Initialize(256 * 1024), "Initialize");

  // Impossible and overflowing byte counts must return nullopt without wrapping.
  const size_t max_size = std::numeric_limits<size_t>::max();
  check(!arena.Acquire(mullion::RecordingArena::kSize + 1).has_value(), "kSize + 1 rejected");
  check(!arena.Acquire(max_size).has_value(), "SIZE_MAX rejected");
  check(!arena.Acquire(max_size - 1).has_value(), "SIZE_MAX - 1 rejected");
  check(!arena.Acquire(max_size - 65535).has_value(), "SIZE_MAX - 65535 rejected");

  // Normal acquire, exhaustion within Usable(), Grow(), and Release() reuse.
  auto a = arena.Acquire(128 * 1024);
  auto b = arena.Acquire(128 * 1024);
  check(a.has_value() && b.has_value(), "acquire within initial usable limit");
  if (a && b)
    check(a->offset + a->length <= b->offset || b->offset + b->length <= a->offset, "runs do not overlap");
  check(!arena.Acquire(64 * 1024).has_value(), "exhausted initial usable limit");

  arena.Grow(512 * 1024);
  auto c = arena.Acquire(128 * 1024);
  check(c.has_value(), "acquire after Grow");

  if (a)
    arena.Release(*a);
  if (b)
    arena.Release(*b);
  auto d = arena.Acquire(256 * 1024);
  check(d.has_value(), "reacquire released contiguous blocks");

  std::printf("%s: %u failures\n", failures ? "failed" : "passed", failures);
  return failures != 0;
}
