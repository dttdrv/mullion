#include "mullion_device.hpp"
#include "mullion_info.hpp"
#include <bit>
#include <type_traits>

namespace mullion {

Device::Device(WMT::Device device) :
    device_(device),
    commands_(device_),
    mesh_bytes_per_draw_(MeshBytesPerDraw(device_)),
    indirect_mesh_arguments_(device_.supportsFamily(WMTGPUFamilyApple9)) {
  device_.setShouldMaximizeConcurrentCompilation(true);
}

const DepthStencilStates *
Device::depthStencil(WMTDepthStencilInfo info) try {
  static_assert(std::has_unique_object_representations_v<WMTDepthStencilInfo>);
  if (!info.front_stencil.enabled)
    info.front_stencil = {};
  if (!info.back_stencil.enabled)
    info.back_stencil = {};
  auto key = std::bit_cast<DepthStencilKey>(info);
  std::lock_guard lock(depth_stencil_lock_);
  if (auto found = depth_stencil_states_.find(key); found != depth_stencil_states_.end())
    return &found->second;

  DepthStencilStates table;
  // a plane is absent, tested, or writable. only the canonical combinations need a cache lookup.
  const unsigned tested = unsigned(info.depth_compare_function != WMTCompareFunctionAlways || info.depth_write_enabled) |
                          (unsigned(info.front_stencil.enabled || info.back_stencil.enabled) << 1);
  const unsigned writable = unsigned(info.depth_write_enabled) |
                            (unsigned(info.front_stencil.write_mask || info.back_stencil.write_mask) << 1);
  for (uint32_t planes = 0; planes < 4; planes++) {
    for (uint32_t readonly = 0; readonly < 4; readonly++) {
      auto &state = table.states_[planes][readonly];
      auto active = planes & tested, masked = readonly & active & writable;
      if (active != planes || masked != readonly) {
        state = table.states_[active][masked];
        continue;
      }
      auto effective = info;
      if (!(planes & 1))
        effective.depth_compare_function = WMTCompareFunctionAlways;
      effective.depth_write_enabled &= (planes & ~readonly & 1) != 0;
      if (!(planes & 2))
        effective.front_stencil = effective.back_stencil = {};
      else if (readonly & 2)
        effective.front_stencil.write_mask = effective.back_stencil.write_mask = 0;
      auto variant = std::bit_cast<DepthStencilKey>(effective);
      auto object = depth_stencil_objects_.find(variant);
      if (object == depth_stencil_objects_.end()) {
        auto native = device_.newDepthStencilState(effective);
        if (!native)
          return nullptr;
        object = depth_stencil_objects_.emplace(variant, std::move(native)).first;
      }
      state = object->second;
    }
  }
  return &depth_stencil_states_.emplace(key, table).first->second;
} catch (const std::bad_alloc &) {
  return nullptr;
}

uint32_t
Device::maxMeshThreadgroups() {
  std::call_once(mesh_grid_asked_, [&] { max_mesh_threadgroups_ = MeshGridLimit(device_); });
  return max_mesh_threadgroups_;
}

} // namespace mullion
