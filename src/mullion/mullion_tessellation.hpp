#pragma once

#include "../airconv/tessellation_limits.hpp"

namespace mullion {

// what a tessellation pipeline's draws follow from. an object threadgroup has 32 threads, a group of patches
struct Tessellation {
  // the threads each patch takes in the object stage; zero for a pipeline that does not tessellate
  uint32_t threads_per_patch = 0;
  // the object threadgroups that share a patch group's mesh threadgroups (tessellation_grids)
  uint32_t parts = 1;
  // the most bytes an object threadgroup asks of a draw: its payload and, for each mesh threadgroup of its grid, the
  // most a mesh holds (mesh_size_limit)
  uint32_t object_bytes = 16384;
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

  // each object threadgroup has a payload, and on Apple7 and Apple8 past 2 GB of them in a draw a group's payload is
  // another's: 4096 patches in 80 instances, 7776 bytes each, drew 276169 = 2^31 / 7776 of them and no error
  // (d3d12_tessellation_large_draw, M1 Pro). a draw past it runs by this many of its instances.
  // divided one factor at a time, so the product of groups, parts and bytes neither wraps nor is 0
  uint32_t
  instances_per_draw(uint32_t groups, uint32_t instances, uint64_t mesh_bytes_per_draw) const {
    if (mesh_bytes_per_draw == -1ull)
      return instances;
    auto most = mesh_bytes_per_draw / 2 / groups / std::max(parts, 1u) / object_bytes;
    return uint32_t(std::clamp<uint64_t>(most, 1, instances));
  }
};

// a geometry shader (`geometry`, null for none) runs in the mesh stage after the domain shader, a threadgroup for each
// primitive; stream output runs the domain shader in one's place (dxbc::tessellation_geometry)
inline Tessellation
CutTessellation(
    const MTL_SHADER_REFLECTION &hull, const SM50_SHADER_PSO_TESSELLATOR_DATA &stages,
    const MTL_GEOMETRY_SHADER_REFLECTION *geometry, bool stream_output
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
  return {
      .threads_per_patch = hull.ThreadsPerPatch,
      .parts = grids.parts,
      // the mesh output counts in a draw's budget as the payload does: 64 patches of factor 64 in 40 instances, 65
      // mesh threadgroups each, drew 2505 of the 2560 and no error (d3d12_tessellation_mesh_output, M1 Pro)
      .object_bytes = uint32_t(std::min<uint64_t>(
          payload + uint64_t(grids.workloads) * pieces * grids.instances * dxbc::mesh_size_limit, UINT32_MAX
      )),
      .so_workloads = stream_output ? workloads : 0,
      .so_invocations = stream_output && geometry && !geometry->FixedEmits ? pieces * instances : 0,
  };
}

} // namespace mullion
