#include "mullion_device.hpp"
#include "mullion_info.hpp"

namespace mullion {

Device::Device(WMT::Device device) :
    device_(device),
    cmd_queue_(device_),
    mesh_bytes_per_draw_(MeshBytesPerDraw(device_)) {
  device_.setShouldMaximizeConcurrentCompilation(true);
}

uint32_t
Device::maxMeshThreadgroups() {
  std::call_once(mesh_grid_asked_, [&] { max_mesh_threadgroups_ = MeshGridLimit(device_); });
  return max_mesh_threadgroups_;
}

} // namespace mullion
