#include "mullion_device.hpp"
#include "mullion_heartbeat.hpp"
#include "mullion_info.hpp"

namespace mullion {

Device::Device(WMT::Device device) :
    device_(device),
    cmd_queue_((heartbeat::KeepAllocations(device), device_)) {
  metal_version_ = ShaderMetalVersion(device_);
  MaximizeConcurrentCompilation(device_);
  if (!device_.supportsFamily(WMTGPUFamilyApple7)) {
    WARN("Experimental non-Apple GPU support");
    max_object_threadgroups_ = 1024;
  } else {
    max_object_threadgroups_ = -1ull;
  }
}

uint32_t
Device::maxMeshThreadgroups() {
  std::call_once(mesh_grid_asked_, [&] { max_mesh_threadgroups_ = MeshGridLimit(device_); });
  return max_mesh_threadgroups_;
}

} // namespace mullion
