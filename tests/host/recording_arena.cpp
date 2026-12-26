// RecordingArena::Acquire must reject requests larger than kSize before rounding up to whole blocks,
// including values near SIZE_MAX that would otherwise wrap around to a small block count.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>

#ifndef _WIN32
namespace {
struct SYSTEM_INFO {
  uint32_t dwAllocationGranularity;
};
constexpr uint32_t MEM_RESERVE = 0x2000;
constexpr uint32_t MEM_COMMIT = 0x1000;
constexpr uint32_t MEM_RELEASE = 0x8000;
constexpr uint32_t PAGE_READWRITE = 0x04;

inline void
GetSystemInfo(SYSTEM_INFO *info) {
  info->dwAllocationGranularity = 65536;
}
inline void *
VirtualAlloc(void *, size_t, uint32_t, uint32_t) {
  static char dummy;
  return &dummy;
}
inline int
VirtualFree(void *, size_t, uint32_t) {
  return 1;
}
} // namespace
#endif

#include "../../src/d3d12/d3d12_recording_arena.hpp"

int
main() {
  unsigned wrong = 0, checked = 0;
  auto check = [&](bool ok, const char *what) {
    ++checked;
    if (!ok) {
      ++wrong;
      std::printf("FAIL: %s\n", what);
    }
  };

  mullion::RecordingArena arena;
  check(arena.Initialize(65536 * 4), "Initialize succeeds");

  // Requests exceeding kSize must be rejected, including values near SIZE_MAX that wrap on + block_ - 1.
  constexpr size_t kSize = mullion::RecordingArena::kSize;
  constexpr size_t kMax = std::numeric_limits<size_t>::max();
  check(!arena.Acquire(kSize + 1).has_value(), "Acquire(kSize + 1) rejected");
  check(!arena.Acquire(kMax).has_value(), "Acquire(SIZE_MAX) rejected");
  check(!arena.Acquire(kMax - 65535).has_value(), "Acquire(SIZE_MAX - block + 1) rejected");
  check(!arena.Acquire(kMax - 1).has_value(), "Acquire(SIZE_MAX - 1) rejected");

  // Normal acquisitions still work and the rejected calls did not consume any blocks.
  auto first = arena.Acquire(1);
  check(first.has_value() && first->offset == 0 && first->length == 65536, "Acquire(1) returns first block");
  if (first)
    arena.Release(*first);

  auto full = arena.Acquire(65536 * 4);
  check(full.has_value() && full->offset == 0 && full->length == 65536 * 4, "Acquire(usable) returns full usable run");
  if (full)
    arena.Release(*full);

  std::printf("%u of %u wrong\n", wrong, checked);
  return wrong ? 1 : 0;
}
