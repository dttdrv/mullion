#pragma once
#include <cstdint>

namespace mullion {

constexpr uint32_t MULLION_GAMMA_CP_COUNT = 1024;

// a presenter takes the ramp again when its version is another, and 0 is none's
struct MullionGammaRamp {
  float red[MULLION_GAMMA_CP_COUNT];
  float green[MULLION_GAMMA_CP_COUNT];
  float blue[MULLION_GAMMA_CP_COUNT];
  uint64_t version;
};

} // namespace mullion
