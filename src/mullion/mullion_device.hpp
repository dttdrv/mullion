#pragma once
#include "Metal.hpp"
#include "mullion_command_queue.hpp"
#include <mutex>

namespace mullion {

class Device {
public:
  explicit Device(WMT::Device device);

  WMT::Device device() { return device_; }
  CommandQueue &queue() { return cmd_queue_; }
  WMTMetalVersion metalVersion() { return metal_version_; }
  uint64_t maxObjectThreadgroups() { return max_object_threadgroups_; }
  // the most threadgroups a mesh grid may have (MeshGridLimit), asked of the device once, when first needed
  uint32_t maxMeshThreadgroups();

private:
  WMT::Reference<WMT::Device> device_;
  CommandQueue cmd_queue_;
  WMTMetalVersion metal_version_;
  uint64_t max_object_threadgroups_;
  std::once_flag mesh_grid_asked_;
  uint32_t max_mesh_threadgroups_ = 0;
};

} // namespace mullion
