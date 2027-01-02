#pragma once
#include "../src/winemetal/winemetal.h"
#include <array>

namespace clear_values {
// the first use of a view must not build the others.
struct ViewCalls {
  decltype(&WMTDiagTakeCalls) take = nullptr;

  explicit ViewCalls(HMODULE bridge) {
    if (!bridge)
      return;
    auto start = (decltype(&WMTDiagTimeCalls))GetProcAddress(bridge, "WMTDiagTimeCalls");
    take = (decltype(take))GetProcAddress(bridge, "WMTDiagTakeCalls");
    if (expect(start && take, "missing bridge call counters"))
      start();
  }

  uint64_t
  count(WMTUnixCall call) const {
    WMTDiagCall calls[WMTUnixCallCount]{};
    expect(take(calls, WMTUnixCallCount) == WMTUnixCallCount, "incomplete bridge call counters");
    return calls[call].count;
  }

  void
  buffer(UINT added) const {
    if (take) {
      auto made = count(WMTUnix_MTLBuffer_newTexture);
      printf("%llu new Metal buffer views, expected %u\n", made, added);
      expect(made == added, "made %llu buffer views, expected %u", made, added);
    }
  }

  void
  check(UINT slices, UINT used, UINT added) const {
    if (!take)
      return;
    auto created = count(WMTUnix_MTLTexture_newTextureView);
    printf("%u registered slices, %u distinct clears, %llu new Metal views\n", slices, used, created);
    expect(created == added, "%u distinct clears made %llu new views, expected %u", used, created, added);
  }
};

struct Slice {
  UINT index;
  float red;
  UINT used, added;
};

inline std::array<Slice, 3>
selected(UINT slices) {
  return {Slice{slices - 1, 0.25f, 1, 1}, Slice{0, 0.75f, 2, 1}, Slice{slices - 1, 0.5f, 2, 0}};
}
} // namespace clear_values
