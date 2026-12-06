// contract: MapOnDefaultBuffers usage validation, D3D10 stream-output declaration/stride
// rules, and FL10 integer viewport truncation enforce D3D11/D3D10 conformance boundaries.
#include "d3d11_conformance_rules.hpp"

#include <cstdio>

namespace {

constexpr uint32_t kBindVertex = 1u << 0;
constexpr uint32_t kBindSrv = 1u << 3;
constexpr uint32_t kBindRenderTarget = 1u << 5;
constexpr uint32_t kBindUav = 1u << 7;
constexpr uint32_t kAllowedDefaultBind = kBindSrv | kBindUav;

constexpr uint32_t kCpuWrite = 0x10000u;
constexpr uint32_t kCpuRead = 0x20000u;
constexpr uint32_t kAllowedCpu = kCpuRead | kCpuWrite;

int failures = 0;

void check(const char *name, bool cond) {
  if (!cond) {
    std::fprintf(stderr, "FAIL %s\n", name);
    failures++;
  }
}

} // namespace

int main() {
  // 1. MapOnDefaultBuffers (IsDefaultBufferCpuAccessValid).
  {
    // No CPU access is always allowed regardless of buffer/FL/bind flags.
    check("no_cpu_texture_fl10",
          mullion::IsDefaultBufferCpuAccessValid(false, false, kBindRenderTarget, 0u, kAllowedDefaultBind, kAllowedCpu));
    check("no_cpu_buffer_empty_bind",
          mullion::IsDefaultBufferCpuAccessValid(true, false, 0u, 0u, kAllowedDefaultBind, kAllowedCpu));

    // FL11+ SRV/UAV default buffers with CPU read/write are allowed.
    check("fl11_srv_read",
          mullion::IsDefaultBufferCpuAccessValid(true, true, kBindSrv, kCpuRead, kAllowedDefaultBind, kAllowedCpu));
    check("fl11_uav_write",
          mullion::IsDefaultBufferCpuAccessValid(true, true, kBindUav, kCpuWrite, kAllowedDefaultBind, kAllowedCpu));
    check("fl11_srv_uav_rw",
          mullion::IsDefaultBufferCpuAccessValid(
              true, true, kBindSrv | kBindUav, kCpuRead | kCpuWrite, kAllowedDefaultBind, kAllowedCpu
          ));

    // Rejected cases: textures, FL < 11.0, empty bind, disallowed bind flags, unknown CPU flags.
    check("reject_texture_cpu_access",
          !mullion::IsDefaultBufferCpuAccessValid(false, true, kBindSrv, kCpuRead, kAllowedDefaultBind, kAllowedCpu));
    check("reject_fl10_cpu_access",
          !mullion::IsDefaultBufferCpuAccessValid(true, false, kBindSrv, kCpuRead, kAllowedDefaultBind, kAllowedCpu));
    check("reject_zero_bind",
          !mullion::IsDefaultBufferCpuAccessValid(true, true, 0u, kCpuRead, kAllowedDefaultBind, kAllowedCpu));
    check("reject_vertex_bind",
          !mullion::IsDefaultBufferCpuAccessValid(
              true, true, kBindSrv | kBindVertex, kCpuWrite, kAllowedDefaultBind, kAllowedCpu
          ));
    check("reject_rtv_bind",
          !mullion::IsDefaultBufferCpuAccessValid(
              true, true, kBindRenderTarget, kCpuWrite, kAllowedDefaultBind, kAllowedCpu
          ));
    check("reject_unknown_cpu_flag",
          !mullion::IsDefaultBufferCpuAccessValid(true, true, kBindSrv, 0x40000u, kAllowedDefaultBind, kAllowedCpu));
  }

  // 2. D3D10 CreateGeometryShaderWithStreamOutput argument validation.
  {
    bool use_stride = true;
    // Empty declaration with zero entries and zero stride is valid (no stride passed).
    check("so_empty_ok", mullion::ValidateD3D10StreamOutputArgs(false, 0, false, 0, use_stride) && !use_stride);
    // Empty declaration with non-zero stride is rejected.
    check("so_empty_nonzero_stride", !mullion::ValidateD3D10StreamOutputArgs(false, 0, false, 16, use_stride));
    // Mismatched declaration pointer vs entry count is rejected both ways.
    check("so_decl_with_zero_entries", !mullion::ValidateD3D10StreamOutputArgs(true, 0, true, 0, use_stride));
    check("so_null_with_nonzero_entries", !mullion::ValidateD3D10StreamOutputArgs(false, 2, true, 16, use_stride));
    // All entries on slot 0: stride is forwarded (including 0 or positive stride).
    check("so_single_slot_stride", mullion::ValidateD3D10StreamOutputArgs(true, 2, true, 32, use_stride) && use_stride);
    check("so_single_slot_zero_stride",
          mullion::ValidateD3D10StreamOutputArgs(true, 1, true, 0, use_stride) && use_stride);
    // Multi-slot entries: stride must be 0, and use_stride must be false (pass nullptr/0 to D3D11).
    check("so_multi_slot_zero_stride",
          mullion::ValidateD3D10StreamOutputArgs(true, 2, false, 0, use_stride) && !use_stride);
    check("so_multi_slot_nonzero_stride", !mullion::ValidateD3D10StreamOutputArgs(true, 2, false, 16, use_stride));
  }

  // 3. Feature level viewport truncation (FL < 11_0 truncates toward zero; FL >= 11_0 preserves fraction).
  {
    check("fl10_pos_trunc", mullion::ViewportBoundForFeatureLevel(12.75f, true) == 12.0);
    check("fl10_neg_trunc", mullion::ViewportBoundForFeatureLevel(-3.75f, true) == -3.0);
    check("fl11_pos_frac", mullion::ViewportBoundForFeatureLevel(12.75f, false) == 12.75);
    check("fl11_neg_frac", mullion::ViewportBoundForFeatureLevel(-3.75f, false) == -3.75);
  }

  if (failures)
    return 1;
  std::printf("PASS d3d11_conformance_rules\n");
  return 0;
}
