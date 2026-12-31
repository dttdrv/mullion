#pragma once

#include "mullion_pass.hpp"
#include "mullion_tessellation.hpp"
#include <type_traits>

namespace mullion {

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
  pass.resolve_tessellation = true;
  auto &cmd = RecordCommand<wmtcmd_render_mullion_tessellation_resolved>(
      heap, WMTRenderCommandMullionTessellationResolved
  );
  cmd.grid.set(grid);
  cmd.threads_per_patch = tessellation.threads_per_patch;
  cmd.max_object_threadgroups = tessellation.max_object_threadgroups;
}

} // namespace mullion
