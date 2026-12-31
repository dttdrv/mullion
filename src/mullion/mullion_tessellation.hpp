#pragma once

#include "../airconv/tessellation_limits.hpp"

namespace mullion {

// what a tessellation pipeline's draws follow from. an object threadgroup has 32 threads, a group of patches
struct Tessellation {
  // the threads each patch takes in the object stage; zero for a pipeline that does not tessellate
  uint32_t threads_per_patch = 0;
  // the object threadgroups that share a patch group's mesh threadgroups (tessellation_grids)
  uint32_t parts = 1;
  // object groups in one Metal draw, across patches, instances and workload grids. zero is unrestricted.
  uint32_t max_object_threadgroups = 0;
  // with stream output, what a patch group's scratch holds (SM50StreamOutputTessellationScratch): a total for each
  // workload its object threadgroup may have, and a count for each geometry invocation of one, none where every
  // invocation emits the same (fixed_stream_primitives)
  uint32_t so_workloads = 0, so_invocations = 0;

  uint32_t
  patches_per_group() const {
    return 32 / threads_per_patch;
  }
  uint32_t
  groups(uint32_t patches) const {
    return patches / patches_per_group() + (patches % patches_per_group() != 0);
  }
};

// a geometry shader (`geometry`, null for none) runs in the mesh stage after the domain shader, a threadgroup for each
// primitive; stream output runs the domain shader in one's place (dxbc::tessellation_geometry)
inline Tessellation
CutTessellation(
    const MTL_SHADER_REFLECTION &hull, const SM50_SHADER_PSO_TESSELLATOR_DATA &stages,
    const MTL_GEOMETRY_SHADER_REFLECTION *geometry, bool stream_output, uint64_t mesh_bytes
) {
  auto partitioning = microsoft::D3D11_SB_TESSELLATOR_PARTITIONING(hull.Tessellator.Partition);
  auto domain = microsoft::D3D11_SB_TESSELLATOR_DOMAIN(hull.Tessellator.Domain);
  auto output = microsoft::D3D11_SB_TESSELLATOR_OUTPUT_PRIMITIVE(hull.Tessellator.OutputPrimitive);
  auto factor = dxbc::get_final_factor(hull.Tessellator.MaxFactor, partitioning, stages.max_potential_tess_factor).second;
  auto workloads = dxbc::get_max_potential_workload_count(factor, domain, partitioning) * (32 / hull.ThreadsPerPatch);
  auto instances = geometry ? geometry->InstanceCount : 1;
  auto pieces =
      geometry || stream_output
          ? dxbc::get_max_workload_vertices(factor, domain)
          : dxbc::tessellation_pieces(factor, domain, output, stages.mesh_vertex_size, stages.conservative).count;
  auto grids = dxbc::tessellation_grids(workloads, pieces, instances, stages.max_mesh_threadgroups);
  // stream output's group and the primitives before it (tessellation_payload_type)
  uint32_t payload =
      std::min(16384u, (std::max(hull.MeshPayloadSize, 16u) + (stream_output ? 36u : 0u) + 15) & ~15u);
  // Apple7 and Apple8 share 4 GiB between payload and mesh output. On an M1 Pro, 4096 patches in 80
  // instances at 7776 payload bytes each began aliasing at 2 GiB (d3d12_tessellation_large_draw).
  // Counting only the payload also lost 55 of 2560 factor-64 patches (d3d12_tessellation_mesh_output).
  uint32_t object_limit = 0;
  if (mesh_bytes != UINT64_MAX) {
    auto bytes = payload + uint64_t(grids.workloads) * pieces * grids.instances * dxbc::mesh_size_limit;
    object_limit = uint32_t(std::clamp<uint64_t>(mesh_bytes / 2 / bytes, 1, UINT32_MAX));
  }
  return {
      .threads_per_patch = hull.ThreadsPerPatch,
      .parts = grids.parts,
      .max_object_threadgroups = object_limit,
      .so_workloads = stream_output ? workloads : 0,
      .so_invocations = stream_output && geometry && !geometry->FixedEmits ? pieces * instances : 0,
  };
}

} // namespace mullion
