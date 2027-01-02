#include "../airconv_ray_query.h"

// entry points linked into DXIL shaders by dxil_converter.cpp
using Query = thread MullionComputeQuery &;

[[maybe_unused]] bool query_native_next(MullionNativeQuery, ulong) asm("mullion.ray_query.native_next");

bool query_native_next(MullionNativeQuery q, ulong instances) {
  return mullion_native_next(q, instances);
}

[[maybe_unused]] void query_reset(Query, float3, float3, float, float, ulong, ulong, uint, uint)
    asm("mullion.ray_query.reset");

void query_reset(Query q, float3 o, float3 d, float tmin, float tmax, ulong scene, ulong instances, uint mask, uint flags) {
  q.reset(metal::raytracing::ray(o, d, tmin, tmax), scene, instances, mask, flags);
}

[[maybe_unused]] void query_commit_box(Query, float) asm("mullion.ray_query.commit_bounding_box_intersection");

void query_commit_box(Query q, float distance) {
  q.commit_bounding_box_intersection(distance);
}

#define QUERY(type, name)                                                                                              \
  [[maybe_unused]] type query_##name(Query) asm("mullion.ray_query." #name);                                           \
  type query_##name(Query q) { return type(q.name()); }

QUERY(bool, next)
QUERY(void, abort)
QUERY(void, commit_triangle_intersection)
QUERY(uint, get_candidate_intersection_type)
QUERY(uint, get_committed_intersection_type)
QUERY(bool, is_candidate_non_opaque_bounding_box)
QUERY(bool, is_candidate_triangle_front_facing)
QUERY(bool, is_committed_triangle_front_facing)
QUERY(float2, get_candidate_triangle_barycentric_coord)
QUERY(float2, get_committed_triangle_barycentric_coord)
QUERY(float3, get_world_space_ray_origin)
QUERY(float3, get_world_space_ray_direction)
QUERY(float, get_ray_min_distance)
QUERY(float, get_candidate_triangle_distance)
QUERY(float, get_committed_distance)
QUERY(uint, get_candidate_instance_id)
QUERY(uint, get_candidate_user_instance_id)
QUERY(uint, get_candidate_geometry_id)
QUERY(uint, get_candidate_primitive_id)
QUERY(float3, get_candidate_ray_origin)
QUERY(float3, get_candidate_ray_direction)
QUERY(uint, get_committed_instance_id)
QUERY(uint, get_committed_user_instance_id)
QUERY(uint, get_committed_geometry_id)
QUERY(uint, get_committed_primitive_id)
QUERY(float3, get_committed_ray_origin)
QUERY(float3, get_committed_ray_direction)

// return just the column DXIL reads, without an indirect matrix return
#define COLUMN(hit, order)                                                                                             \
  [[maybe_unused]] float3 query_##hit##_##order(Query, uint) asm("mullion.ray_query.get_" #hit "_" #order "_transform"); \
  float3 query_##hit##_##order(Query q, uint column) {                                                                \
    return MullionComputeQuery::load3(q.order(q.hit.instance) + 3 * (column < 4 ? column : 0));                     \
  }

COLUMN(candidate, object_to_world)
COLUMN(candidate, world_to_object)
COLUMN(committed, object_to_world)
COLUMN(committed, world_to_object)
