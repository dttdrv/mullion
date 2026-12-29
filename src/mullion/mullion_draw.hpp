#pragma once

#include "mullion_pass.hpp"
#include "mullion_tessellation.hpp"
#include <type_traits>

namespace mullion {

// Metal 3 validates the last vertex but the exclusive instance end on direct draws.
// indirect arguments preserve Direct3D's 32-bit wrap without splitting a primitive.
inline bool
NeedsIndirectInstances(uint32_t first, uint32_t count) {
  return uint64_t(first) + count > UINT32_MAX;
}

inline bool
NeedsIndirectDraw(WMTDirectDraw draw) {
  return NeedsIndirectInstances(draw.base_instance, draw.instance_count) ||
         uint64_t(draw.vertex_start) + draw.vertex_count > uint64_t(UINT32_MAX) + 1;
}

template <bool Indexed>
auto &
AppendIndirectDraw(auto &heap, WMTPrimitiveType primitive, obj_handle_t arguments, uint64_t offset) {
  using Command = std::conditional_t<Indexed, wmtcmd_render_draw_indexed_indirect, wmtcmd_render_draw_indirect>;
  auto &cmd =
      RecordCommand<Command>(heap, Indexed ? WMTRenderCommandDrawIndexedIndirect : WMTRenderCommandDrawIndirect);
  cmd.primitive_type = primitive;
  cmd.indirect_args_buffer = arguments;
  cmd.indirect_args_offset = offset;
  return cmd;
}

// a tessellated draw of `groups` patch groups for each of `instances`
template <bool Indexed>
auto &
AppendTessellationDraw(
    auto &heap, const Tessellation &tessellation, uint64_t arguments_offset, uint32_t groups, uint32_t instances
) {
  using Command = std::conditional_t<
      Indexed, wmtcmd_render_mullion_tessellation_mesh_draw_indexed, wmtcmd_render_mullion_tessellation_mesh_draw>;
  auto &cmd = RecordCommand<Command>(
      heap, Indexed ? WMTRenderCommandMullionTessellationMeshDrawIndexed : WMTRenderCommandMullionTessellationMeshDraw
  );
  cmd.draw_arguments_offset = arguments_offset;
  cmd.instance_count = instances;
  cmd.threads_per_patch = tessellation.threads_per_patch;
  cmd.patch_per_group = tessellation.patches_per_group();
  cmd.patch_per_mesh_instance = groups;
  cmd.parts = tessellation.parts;
  return cmd;
}

} // namespace mullion
