#pragma once
#include "Metal.hpp"
#include "mullion_api.hpp"
#include "mullion_command.hpp"
#include "mullion_state.hpp"
#include <atomic>
#include <map>
#include <mutex>

namespace mullion {

class PipelineArchive;

class Device {
public:
  MULLION_API explicit Device(WMT::Device device);

  MULLION_API ~Device();
  MULLION_API const DepthStencilStates *depthStencil(WMTDepthStencilInfo info);
  MULLION_API PipelineArchive *archive();
  PipelineArchive *readyArchive() const { return archive_.load(std::memory_order_acquire); }

  WMT::Device device() const { return device_; }
  InternalCommandLibrary &commands() { return commands_; }
  bool supportsIndirectMeshArguments() const { return indirect_mesh_arguments_; }
  uint64_t meshBytesPerDraw() const { return mesh_bytes_per_draw_; }
  // the most threadgroups a mesh grid may have (MeshGridLimit), asked of the device once, when first needed
  MULLION_API uint32_t maxMeshThreadgroups();

private:
  WMT::Reference<WMT::Device> device_;
  InternalCommandLibrary commands_;
  using DepthStencilKey = std::array<uint8_t, sizeof(WMTDepthStencilInfo)>;
  mullion::mutex depth_stencil_lock_;
  std::map<DepthStencilKey, WMT::Reference<WMT::DepthStencilState>> depth_stencil_objects_;
  std::map<DepthStencilKey, DepthStencilStates> depth_stencil_states_;
  const uint64_t mesh_bytes_per_draw_;
  const bool indirect_mesh_arguments_;
  std::once_flag archive_opened_;
  std::atomic<PipelineArchive *> archive_{nullptr};
  std::once_flag mesh_grid_asked_;
  uint32_t max_mesh_threadgroups_ = 0;
};

} // namespace mullion
