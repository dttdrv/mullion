/*
 * Copyright 2026 Feifan He for CodeWeavers
 * Copyright 2026 Paweł Kołodziejski
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <metal_common>
#include <metal_texture>
#include <metal_math>
#include <metal_integer>
#include <metal_stdlib>
#include "../airconv/airconv_ray.h"
#include "mullion_command_constants.hpp"

using namespace metal;
using namespace mullion;

// D3D12 packs the mask and flags into the two preceding fields. its 3x4 transform is row-major.
// the structure address points at a Metal resource ID or a compute tree address.
struct D3D12Instance {
  float transform[12];
  uint id_and_mask;                // 24 and 8 bits
  uint hit_group_and_flags;        // 24 and 8 bits
  ulong structure;
};

inline ulong convert_instance(
    constant SM50_RAY_INSTANCE_CONVERSION &conversion, device SM50_RAY_INSTANCE &out, uint index
) {
  device const D3D12Instance *instance =
      conversion.pointers ? (device const D3D12Instance *)(((device const ulong *)conversion.instances)[index])
                          : (device const D3D12Instance *)conversion.instances + index;
  for (uint r = 0; r < 3; r++)
    for (uint c = 0; c < 4; c++)
      out.transform[3 * c + r] = instance->transform[4 * r + c];
  ulong structure = instance->structure;
  out.options = instance->hit_group_and_flags >> 24 & 0xf;
  out.mask = structure ? instance->id_and_mask >> 24 : 0;
  out.intersection_function_table_offset = instance->hit_group_and_flags & 0xffffff;
  out.user_id = instance->id_and_mask & 0xffffff;
  out.structure = structure ? *(device const ulong *)structure : 0;
  if (conversion.kept) {
    device ulong *structures = (device ulong *)conversion.kept;
    structures[index] = structure;
    ((device D3D12Instance *)(structures + conversion.count))[index] = *instance;
  }
  return structure;
}

[[kernel]] void acceleration_structure_instances(
    constant SM50_RAY_INSTANCE_CONVERSION &conversion [[buffer(0)]],
    device SM50_NATIVE_INSTANCE *converted [[buffer(1)]],
    uint index [[thread_position_in_grid]]
) {
  converted[index].mesh = convert_instance(conversion, converted[index].descriptor, index);
}

#include "mullion_bvh.h"

// DXR pipelines. every shader of a state object is a visible function of one signature, called by its slot in the
// pipeline's function table: the kernel calls the ray generation shader, and shaders call what follows (TraceRay,
// ReportHit and CallShader call these functions by name). a trace is an intersection query that runs the hit
// groups' any hit and intersection shaders as it meets their geometry, then a closest hit or a miss shader (DXR
// spec, "TraceRay control flow"). a shader reads its system values and finds its resources through its context
#include "../airconv/airconv_ray_query.h"

using namespace metal::raytracing;

struct MullionRayContext;
// the context, then by shader kind: payload and attributes, a callable's parameter, a trace's arguments and payload
typedef void MullionRayShader(thread MullionRayContext &, thread void *, thread void *);

// AccelerationStructureHeader (d3d12_acceleration_structure.hpp)
struct MullionRayScene {
  instance_acceleration_structure structure;
  ulong instances;
};

// mirrored by ray_context_type in dxil_converter.cpp
struct MullionRayContext {
  visible_function_table<MullionRayShader> shaders;
  constant SM50_RAY_DISPATCH *dispatch;
  constant ulong *root_arguments;
  constant ulong *static_samplers;
  ulong local_arguments; // the address of the shader record's local root arguments
  thread void *payload;  // of the ray, for the any hit shaders an intersection shader's reports run
  uint index[3];
  uint ray_flags;
  float world_origin[3];
  float tmin;
  float world_direction[3];
  float tcurrent;
  float object_origin[3];
  uint instance_index;
  float object_direction[3];
  uint instance_id;
  float object_to_world[12]; // row-major 3x4
  float world_to_object[12];
  uint geometry_index;
  uint primitive_index;
  uint hit_kind;
  uint verdict; // SM50_RAY_VERDICT, of an any hit shader
  // ReportHit: the hit an intersection shader reports, and whether it was accepted
  float reported_t;
  uint reported_kind;
  uint reported_size; // of its attributes
  uint accepted;
  // for the intersection shader's reports: the hit group's any hit shader if the geometry is not opaque, whether the
  // search has ended, and whether a report was accepted; and CallShader's index
  uint any_hit;
  uint ended;
  uint committed;
  uint callable;
  uint attributes[8]; // of the accepted report (D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES)
  constant ulong *sparse_buffers;
};

static_assert(sizeof(MullionRayContext) == 304 + sizeof(constant ulong *), "ray_context_type mirrors this layout");

static device const SM50_RAY_SHADER_IDENTIFIER *ray_record(ulong table, ulong stride, uint index) {
  return (device const SM50_RAY_SHADER_IDENTIFIER *)(table + stride * index);
}

// with direct calls (kRayFCIndex_DirectCalls), a call of a shader by its slot is a call of the dispatcher for its kind
// of shader, which the pipeline makes (d3d12_state_object.cpp): a switch of direct calls of the pipeline's shaders of
// that kind, which takes the table for the slots it does not have. Metal can then compile the whole into the kernel:
// on an Apple M4 an intersection query in a function the kernel reaches through the table takes about four times as
// long as in the kernel, and a kernel that can call through a table is slower even where it never does. no
// dispatcher reaches itself, as Metal compiles no recursion of direct calls: a shader that may trace or call a
// callable shader (SM50_RAY_SHADER_CALLS) is called through the table, but for ray generation shaders, which only
// the kernel calls
constant bool direct_calls_value [[function_constant(kRayFCIndex_DirectCalls)]];
constant bool direct_calls = is_function_constant_defined(direct_calls_value) && direct_calls_value;

enum MullionRayRole { kRayGeneration, kRayClosest, kRayAnyHit, kRayIntersection, kRayCallable };
[[visible]] void mullion_ray_generation_shader(uint function, thread MullionRayContext &, thread void *, thread void *);
[[visible]] void mullion_ray_closest_shader(uint function, thread MullionRayContext &, thread void *, thread void *);
[[visible]] void mullion_ray_any_hit_shader(uint function, thread MullionRayContext &, thread void *, thread void *);
[[visible]] void mullion_ray_intersection_shader(uint function, thread MullionRayContext &, thread void *, thread void *);
[[visible]] void mullion_ray_callable_shader(uint function, thread MullionRayContext &, thread void *, thread void *);

// a shader of the kind (closest for closest hit and miss shaders)
static void ray_call(thread MullionRayContext &c, MullionRayRole role, uint function, thread void *first,
                     thread void *second) {
  if (!direct_calls) {
    c.shaders[function](c, first, second);
    return;
  }
  switch (role) {
  case kRayGeneration:
    return mullion_ray_generation_shader(function, c, first, second);
  case kRayClosest:
    return mullion_ray_closest_shader(function, c, first, second);
  case kRayAnyHit:
    return mullion_ray_any_hit_shader(function, c, first, second);
  case kRayIntersection:
    return mullion_ray_intersection_shader(function, c, first, second);
  case kRayCallable:
    return mullion_ray_callable_shader(function, c, first, second);
  }
}

static void ray_shader(thread MullionRayContext &c, MullionRayRole role, device const SM50_RAY_SHADER_IDENTIFIER *record,
                       uint function, thread void *first, thread void *second) {
  c.local_arguments = (ulong)record + sizeof(SM50_RAY_SHADER_IDENTIFIER);
  ray_call(c, role, function, first, second);
}

// the kinds of shaders the pipeline has. without any hit shaders, a triangle that is not opaque is a hit, as an opaque
// one is, unless the ray culls by opacity; without intersection shaders, a procedural primitive is never a hit, as a
// culled one is not, unless the ray skips triangles (Metal has no mode that culls both). a query that can then return
// no candidates runs about a third faster (Apple M4, probe rt_dispatch_rays)
constant bool any_hit_shaders_value [[function_constant(kRayFCIndex_AnyHitShaders)]];
constant bool any_hit_shaders = !is_function_constant_defined(any_hit_shaders_value) || any_hit_shaders_value;
constant bool intersection_shaders_value [[function_constant(kRayFCIndex_IntersectionShaders)]];
constant bool intersection_shaders =
    !is_function_constant_defined(intersection_shaders_value) || intersection_shaders_value;

static void ray_matrix(thread float *out, float4x3 m) {
  for (uint row = 0; row < 3; row++)
    for (uint column = 0; column < 4; column++)
      out[row * 4 + column] = m[column][row];
}

enum {
  kRayFlagAcceptFirstHit = 0x4,
  kRayFlagSkipClosestHit = 0x8,
  kRayFlagCullOpaque = 0x40,
  kRayFlagCullNonOpaque = 0x80,
  kRayFlagSkipTriangles = 0x100,
  // D3D12_HIT_KIND_TRIANGLE_FRONT_FACE and _BACK_FACE
  kHitKindFront = 0xfe,
  kHitKindBack = 0xff,
};

static bool ray_next(thread MullionComputeQuery &query, bool, ulong) {
  return query.next();
}

static bool ray_next(thread MullionNativeQuery &query, bool simple, ulong instances) {
  return simple ? query.next() : mullion_native_next(query, instances);
}

static void ray_query_reset(thread MullionComputeQuery &query, ray r, device MullionRayScene *scene, uint mask,
                            uint flags, bool) {
  query.reset(r, *(device const ulong *)scene, scene->instances, mask, flags);
}

static void ray_query_reset(thread MullionNativeQuery &query, ray r, device MullionRayScene *scene, uint mask,
                            uint flags, bool simple) {
  // Metal enumerates front-face culling before back-face culling, the reverse of DXR.
  intersection_params params;
  uint cull = flags >> 4 & 3;
  params.force_opacity(simple ? forced_opacity::opaque : (forced_opacity)(flags & 3));
  params.set_triangle_cull_mode((triangle_cull_mode)(cull >> 1 | (cull << 1 & 2)));
  params.set_opacity_cull_mode((opacity_cull_mode)(flags >> 6 & 3));
  params.set_geometry_cull_mode(simple ? geometry_cull_mode::bounding_box : (geometry_cull_mode)(flags >> 8 & 3));
  params.accept_any_intersection(flags & kRayFlagAcceptFirstHit);
  query.reset(r, scene->structure, mask, params);
}

// a trace; `kSimple` where the pipeline has no any hit and no intersection shaders and the ray culls neither by
// opacity nor triangles (any_hit_shaders): every triangle is then opaque and every procedural primitive culled, which
// Metal compiles into a query that returns no candidates only where the modes are constant
template <bool kSimple, typename Query>
static void ray_trace(thread MullionRayContext &parent, thread SM50_RAY_TRACE &trace, thread void *payload) {
  // the shaders of this ray have their own context: the caller's system values are its own ray's
  MullionRayContext c = parent;
  constant SM50_RAY_DISPATCH &dispatch = *c.dispatch;
  c.payload = payload;
  c.ray_flags = trace.flags;
  for (uint i = 0; i < 3; i++) {
    c.world_origin[i] = trace.origin[i];
    c.world_direction[i] = trace.direction[i];
  }
  c.tmin = trace.tmin;
  c.tcurrent = trace.tmax;

  intersection_type committed = intersection_type::none;
  uint attributes[8];
  thread float2 &barycentrics = *(thread float2 *)attributes;
  uint procedural_kind = 0;
  if (trace.scene) {
    device MullionRayScene *scene = (device MullionRayScene *)trace.scene;
    uint flags = trace.flags | dispatch.pipeline_flags;
    ray r(float3(trace.origin[0], trace.origin[1], trace.origin[2]),
          float3(trace.direction[0], trace.direction[1], trace.direction[2]), trace.tmin, trace.tmax);
    Query query;
    ray_query_reset(query, r, scene, trace.mask & 0xff, flags, kSimple);
    // the hit group of a geometry of an instance ("Hit group table indexing"); the instance's contribution is its
    // intersection function table offset in MTLIndirectAccelerationStructureInstanceDescriptor
    auto hit_group = [&](uint instance, uint geometry) {
      uint contribution;
      if (is_same<Query, MullionComputeQuery>::value)
        contribution = ((device const SM50_RAY_INSTANCE *)scene->instances)[instance].intersection_function_table_offset;
      else
        contribution = ((device const SM50_NATIVE_INSTANCE *)scene->instances)[instance].descriptor.intersection_function_table_offset;
      return ray_record(
          dispatch.hit_group_table, dispatch.hit_group_stride,
          trace.ray_contribution + trace.geometry_multiplier * geometry + contribution
      );
    };
    bool ended = false;
    while (!ended && ray_next(query, kSimple, scene->instances)) {
      auto record = hit_group(query.get_candidate_instance_id(), query.get_candidate_geometry_id());
      c.instance_index = query.get_candidate_instance_id();
      c.instance_id = query.get_candidate_user_instance_id();
      c.geometry_index = query.get_candidate_geometry_id();
      c.primitive_index = query.get_candidate_primitive_id();
      float3 origin = query.get_candidate_ray_origin(), direction = query.get_candidate_ray_direction();
      for (uint i = 0; i < 3; i++) {
        c.object_origin[i] = origin[i];
        c.object_direction[i] = direction[i];
      }
      ray_matrix(c.object_to_world, query.get_candidate_object_to_world_transform());
      ray_matrix(c.world_to_object, query.get_candidate_world_to_object_transform());
      // the ray's extent ends at the closest hit so far
      float closest = query.get_committed_intersection_type() == intersection_type::none
                          ? trace.tmax
                          : query.get_committed_distance();
      c.tcurrent = closest;
      if (query.get_candidate_intersection_type() == intersection_type::triangle) {
        // a triangle that is not opaque: its any hit shader decides, and without one it is a hit
        if (record->function[1]) {
          float2 candidate = query.get_candidate_triangle_barycentric_coord();
          c.tcurrent = query.get_candidate_triangle_distance();
          c.hit_kind = query.is_candidate_triangle_front_facing() ? kHitKindFront : kHitKindBack;
          c.verdict = SM50_RAY_VERDICT_ACCEPT;
          ray_shader(c, kRayAnyHit, record, record->function[1], payload, &candidate);
          if (c.verdict == SM50_RAY_VERDICT_IGNORE)
            continue;
          ended = c.verdict == SM50_RAY_VERDICT_END_SEARCH;
        }
        query.commit_triangle_intersection();
        ended |= bool(trace.flags & kRayFlagAcceptFirstHit);
      } else if (record->function[2]) {
        // a procedural primitive: its intersection shader reports hits (mullion_ray_report_hit)
        c.any_hit = query.is_candidate_non_opaque_bounding_box() ? record->function[1] : 0;
        c.ended = c.committed = 0;
        ray_shader(c, kRayIntersection, record, record->function[2], payload, nullptr);
        if (c.committed) {
          query.commit_bounding_box_intersection(c.tcurrent);
          procedural_kind = c.hit_kind;
          for (uint i = 0; i < 8; i++)
            attributes[i] = c.attributes[i];
        }
        ended = c.ended;
      }
    }
    committed = query.get_committed_intersection_type();
    if (committed != intersection_type::none) {
      auto record = hit_group(query.get_committed_instance_id(), query.get_committed_geometry_id());
      c.instance_index = query.get_committed_instance_id();
      c.instance_id = query.get_committed_user_instance_id();
      c.geometry_index = query.get_committed_geometry_id();
      c.primitive_index = query.get_committed_primitive_id();
      float3 origin = query.get_committed_ray_origin(), direction = query.get_committed_ray_direction();
      for (uint i = 0; i < 3; i++) {
        c.object_origin[i] = origin[i];
        c.object_direction[i] = direction[i];
      }
      ray_matrix(c.object_to_world, query.get_committed_object_to_world_transform());
      ray_matrix(c.world_to_object, query.get_committed_world_to_object_transform());
      c.tcurrent = query.get_committed_distance();
      c.hit_kind = procedural_kind;
      if (committed == intersection_type::triangle) {
        barycentrics = query.get_committed_triangle_barycentric_coord();
        c.hit_kind = query.is_committed_triangle_front_facing() ? kHitKindFront : kHitKindBack;
      }
      if (!(trace.flags & kRayFlagSkipClosestHit) && record->function[0])
        ray_shader(c, kRayClosest, record, record->function[0], payload, attributes);
      return;
    }
  }
  // a ray that hit nothing still ends where it was to
  c.tcurrent = trace.tmax;
  auto record = ray_record(dispatch.miss_table, dispatch.miss_stride, trace.miss_index);
  if (dispatch.miss_table && record->function[0])
    ray_shader(c, kRayClosest, record, record->function[0], payload, nullptr);
}

[[visible]] void mullion_ray_trace(thread MullionRayContext &parent, thread void *arguments, thread void *payload) {
  thread SM50_RAY_TRACE &trace = *(thread SM50_RAY_TRACE *)arguments;
  uint flags = trace.flags | parent.dispatch->pipeline_flags;
  if (!any_hit_shaders && !intersection_shaders &&
      !(flags & (kRayFlagCullOpaque | kRayFlagCullNonOpaque | kRayFlagSkipTriangles)))
    ray_trace<true, intersection_query<instancing, triangle_data>>(parent, trace, payload);
  else
    ray_trace<false, intersection_query<instancing, triangle_data>>(parent, trace, payload);
}

[[visible]] void mullion_compute_trace(thread MullionRayContext &parent, thread void *arguments, thread void *payload) {
  ray_trace<false, MullionComputeQuery>(parent, *(thread SM50_RAY_TRACE *)arguments, payload);
}

// an intersection shader's ReportHit: the hit is accepted if it is within the ray's extent, which for a procedural
// primitive includes its ends ("Ray extents"), and the any hit shader of geometry that is not opaque does not ignore
// it. it then ends the extent. a hit that ends the search also stops the intersection shader, which returns when
// it sees `ended` (dxil_converter.cpp)
[[visible]] void mullion_ray_report_hit(thread MullionRayContext &c, thread void *attributes, thread void *) {
  c.accepted = 0;
  float t = c.reported_t;
  if (c.ended || !(t >= c.tmin && t <= c.tcurrent))
    return;
  float closest = c.tcurrent;
  uint kind = c.hit_kind;
  c.tcurrent = t;
  c.hit_kind = c.reported_kind;
  if (c.any_hit) {
    c.verdict = SM50_RAY_VERDICT_ACCEPT;
    ray_call(c, kRayAnyHit, c.any_hit, c.payload, attributes);
    if (c.verdict == SM50_RAY_VERDICT_IGNORE) {
      c.tcurrent = closest;
      c.hit_kind = kind;
      return;
    }
    c.ended = c.verdict == SM50_RAY_VERDICT_END_SEARCH;
  }
  for (uint i = 0; i < (c.reported_size + 3) / 4 && i < 8; i++)
    c.attributes[i] = ((thread uint *)attributes)[i];
  c.accepted = c.committed = 1;
  c.ended |= uint(bool(c.ray_flags & kRayFlagAcceptFirstHit));
}

[[visible]] void mullion_ray_call(thread MullionRayContext &parent, thread void *parameter, thread void *) {
  constant SM50_RAY_DISPATCH &dispatch = *parent.dispatch;
  auto record = ray_record(dispatch.callable_table, dispatch.callable_stride, parent.callable);
  if (!dispatch.callable_table || !record->function[0])
    return;
  MullionRayContext c = parent;
  ray_shader(c, kRayCallable, record, record->function[0], parameter, nullptr);
}

[[kernel]] void dispatch_rays(
    constant ulong *root_arguments [[buffer(0)]],
    constant ulong *static_samplers [[buffer(1)]],
    constant SM50_RAY_DISPATCH &dispatch [[buffer(SM50_RAY_BINDING_DISPATCH)]],
    visible_function_table<MullionRayShader> shaders [[buffer(SM50_RAY_BINDING_FUNCTIONS)]],
    constant ulong *sparse_buffers [[buffer(kSparseBufferArgumentIndex)]],
    uint3 index [[thread_position_in_grid]]
) {
  auto record = (device const SM50_RAY_SHADER_IDENTIFIER *)dispatch.ray_generation_record;
  // an indirect dispatch runs whole threadgroups
  if (!dispatch.ray_generation_record || !record->function[0] || index.x >= dispatch.dimensions[0])
    return;
  MullionRayContext c = {};
  c.shaders = shaders;
  c.dispatch = &dispatch;
  c.root_arguments = root_arguments;
  c.static_samplers = static_samplers;
  c.sparse_buffers = sparse_buffers;
  for (uint i = 0; i < 3; i++)
    c.index[i] = index[i];
  ray_shader(c, kRayGeneration, record, record->function[0], nullptr, nullptr);
}
