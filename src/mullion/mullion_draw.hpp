#pragma once

#include "mullion_pass.hpp"
#include "mullion_tessellation.hpp"
#include <type_traits>

namespace mullion {

inline void
AppendIndexedDraw(
    auto &heap, WMTPrimitiveType primitive, WMTIndexType type, obj_handle_t buffer, uint64_t offset,
    uint32_t count, uint32_t instances, int32_t base_vertex, uint32_t base_instance
) {
  auto &cmd = RecordCommand<wmtcmd_render_draw_indexed>(heap, WMTRenderCommandDrawIndexed);
  cmd.primitive_type = primitive;
  cmd.index_type = type;
  cmd.index_count = count;
  cmd.index_buffer = buffer;
  cmd.index_buffer_offset = offset;
  cmd.instance_count = instances;
  cmd.base_vertex = base_vertex;
  cmd.base_instance = base_instance;
}

template <bool Indexed>
auto &
AppendIndirectDraw(auto &heap, WMTPrimitiveType primitive, uint64_t address) {
  using Command = std::conditional_t<Indexed, wmtcmd_render_draw_indexed_indirect, wmtcmd_render_draw_indirect>;
  auto &cmd =
      RecordCommand<Command>(heap, Indexed ? WMTRenderCommandDrawIndexedIndirect : WMTRenderCommandDrawIndirect);
  cmd.primitive_type = primitive;
  cmd.indirect_args_address = address;
  return cmd;
}

// a tessellated draw of `groups` patch groups for each of `instances`
template <bool Indexed>
auto &
AppendTessellationDraw(
    auto &heap, const Tessellation &tessellation, uint64_t arguments_address, uint32_t groups, uint32_t instances
) {
  using Command = std::conditional_t<
      Indexed, wmtcmd_render_mullion_tessellation_mesh_draw_indexed, wmtcmd_render_mullion_tessellation_mesh_draw>;
  auto &cmd = RecordCommand<Command>(
      heap, Indexed ? WMTRenderCommandMullionTessellationMeshDrawIndexed : WMTRenderCommandMullionTessellationMeshDraw
  );
  cmd.draw_arguments_address = arguments_address;
  cmd.instance_count = instances;
  cmd.threads_per_patch = tessellation.threads_per_patch;
  cmd.patch_per_group = tessellation.patches_per_group();
  cmd.patch_per_mesh_instance = groups;
  cmd.parts = tessellation.parts;
  cmd.max_object_threadgroups = tessellation.max_object_threadgroups;
  return cmd;
}

inline void
AppendResolvedTessellationDraw(
    auto &heap, RenderEncoderData &pass, const Tessellation &tessellation, const uint32_t *grid
) {
  assert(tessellation.max_object_threadgroups && grid);
  pass.resolve_mesh_grids = true;
  auto &cmd = RecordCommand<wmtcmd_render_mullion_tessellation_resolved>(
      heap, WMTRenderCommandMullionTessellationResolved
  );
  cmd.grid.set(grid);
  cmd.threads_per_patch = tessellation.threads_per_patch;
  cmd.max_object_threadgroups = tessellation.max_object_threadgroups;
}

} // namespace mullion
