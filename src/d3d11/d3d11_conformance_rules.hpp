#pragma once

#include <cmath>
#include <cstdint>

namespace mullion {

// D3D11.1 MapOnDefaultBuffers: FL11+ D3D11_USAGE_DEFAULT buffers may enable CPU
// read/write access when bound only as SRV and/or UAV (and not shared).
constexpr bool
IsDefaultBufferCpuAccessValid(
    bool is_buffer, bool fl11_or_higher, uint32_t bind_flags, uint32_t cpu_access_flags,
    uint32_t allowed_bind_mask, uint32_t allowed_cpu_mask
) {
  if (!cpu_access_flags)
    return true;
  return is_buffer && fl11_or_higher && !(cpu_access_flags & ~allowed_cpu_mask) && bind_flags != 0 &&
         !(bind_flags & ~allowed_bind_mask);
}

// D3D10 CreateGeometryShaderWithStreamOutput declaration/stride validation:
// - pSODeclaration and NumEntries must be both present or both empty.
// - OutputStreamStride is only valid when all entries target slot 0 (one_slot).
constexpr bool
ValidateD3D10StreamOutputArgs(
    bool has_declaration, uint32_t num_entries, bool all_slot_zero, uint32_t output_stride, bool &use_stride
) {
  use_stride = false;
  if (has_declaration != (num_entries != 0))
    return false;
  bool one_slot = num_entries != 0 && all_slot_zero;
  if (!one_slot && output_stride != 0)
    return false;
  use_stride = one_slot;
  return true;
}

// Feature levels below 11_0 use integer viewport bounds (D3D10_VIEWPORT).
inline double
ViewportBoundForFeatureLevel(float value, bool integer_viewport) {
  return integer_viewport ? std::trunc(value) : value;
}

} // namespace mullion
