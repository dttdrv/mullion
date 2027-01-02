#pragma once

#ifdef __METAL__
#include <metal_stdlib>
#include <metal_raytracing>
#endif
#include "airconv_bvh_read.h"

// a DXIL query lives in a thread allocation of this size. a TraceRay uses it directly in Metal.
struct MullionComputeQuery {
  enum class Kind : sm50_ray_dword { none, front, back, opaque_box, non_opaque_box };
  struct Hit {
    sm50_ray_dword instance, geometry, primitive;
    Kind kind;
    float distance, u, v;
  };
  struct Coordinates {
    float x, y, z;
  };

  sm50_ray_qword scene, instances;
  Coordinates origin, direction;
  float minimum;
  sm50_ray_dword mask, flags, top, bottom;
  Hit candidate, committed;

  enum : sm50_ray_dword {
    force_opaque = 1, force_non_opaque = 2, accept_first = 4,
    cull_back = 0x10, cull_front = 0x20, cull_opaque = 0x40, cull_non_opaque = 0x80,
    skip_triangles = 0x100, skip_boxes = 0x200,
  };

#ifdef __METAL__
  using Type = metal::raytracing::intersection_type;
  using Transform = metal::float4x3;

  void reset(metal::raytracing::ray r, ulong nodes, ulong descriptors, uint inclusion, uint ray_flags) thread {
    scene = nodes;
    instances = descriptors;
    origin = {r.origin.x, r.origin.y, r.origin.z};
    direction = {r.direction.x, r.direction.y, r.direction.z};
    minimum = r.min_distance;
    mask = inclusion;
    flags = ray_flags;
    top = scene && mask ? 0 : SM50_BVH_INNER;
    bottom = SM50_BVH_INNER;
    committed.kind = Kind::none;
    committed.distance = r.max_distance;
  }

  void abort() thread { top = SM50_BVH_INNER; }

  void commit_triangle_intersection() thread {
    committed = candidate;
    if (flags & accept_first)
      abort();
  }

  void commit_bounding_box_intersection(float distance) thread {
    // a procedural primitive can be committed several times, including at the same t
    if (minimum <= distance && distance <= committed.distance) {
      candidate.distance = distance;
      candidate.u = candidate.v = 0;
      committed = candidate;
      if (flags & accept_first)
        abort();
    }
  }

  template <typename Pointer>
  static float3 load3(Pointer p) { return float3(p[0], p[1], p[2]); }

  static Transform transform(device const float *p) {
    return Transform(load3(p), load3(p + 3), load3(p + 6), load3(p + 9));
  }

  device const SM50_RAY_INSTANCE &instance(uint i) const thread {
    return ((device const SM50_RAY_INSTANCE *)instances)[i];
  }

  device const float *object_to_world(uint i) const thread { return instance(i).transform; }

  device const float *world_to_object(uint i) const thread {
    auto nodes = (device const SM50_BVH_NODE *)scene;
    auto matrices = (device const SM50_BVH_INVERSE *)(nodes + nodes->escape);
    return matrices[i].transform;
  }

  float3 get_world_space_ray_origin() const thread { return float3(origin.x, origin.y, origin.z); }
  float3 get_world_space_ray_direction() const thread { return float3(direction.x, direction.y, direction.z); }
  float get_ray_min_distance() const thread { return minimum; }
  float get_candidate_triangle_distance() const thread { return candidate.distance; }
  float get_committed_distance() const thread { return committed.distance; }
  bool is_candidate_non_opaque_bounding_box() const thread { return candidate.kind == Kind::non_opaque_box; }

  static Type type(Kind kind) {
    switch (kind) {
    case Kind::none: return Type::none;
    case Kind::front:
    case Kind::back: return Type::triangle;
    case Kind::opaque_box:
    case Kind::non_opaque_box: return Type::bounding_box;
    }
  }

#define MULLION_HIT_ACCESSORS(hit)                                                                                     \
  Type get_##hit##_intersection_type() const thread { return type(hit.kind); }                                         \
  uint get_##hit##_instance_id() const thread { return hit.instance; }                                                \
  uint get_##hit##_user_instance_id() const thread { return instance(hit.instance).user_id; }                         \
  uint get_##hit##_geometry_id() const thread { return hit.geometry; }                                                \
  uint get_##hit##_primitive_id() const thread { return hit.primitive; }                                              \
  bool is_##hit##_triangle_front_facing() const thread { return hit.kind == Kind::front; }                           \
  float2 get_##hit##_triangle_barycentric_coord() const thread { return float2(hit.u, hit.v); }                       \
  Transform get_##hit##_object_to_world_transform() const thread { return transform(object_to_world(hit.instance)); }   \
  Transform get_##hit##_world_to_object_transform() const thread { return transform(world_to_object(hit.instance)); }   \
  float3 get_##hit##_ray_origin() const thread {                                                                        \
    return get_##hit##_world_to_object_transform() * float4(get_world_space_ray_origin(), 1);                          \
  }                                                                                                                    \
  float3 get_##hit##_ray_direction() const thread {                                                                     \
    return get_##hit##_world_to_object_transform() * float4(get_world_space_ray_direction(), 0);                       \
  }
  MULLION_HIT_ACCESSORS(candidate)
  MULLION_HIT_ACCESSORS(committed)
#undef MULLION_HIT_ACCESSORS

  // a parallel ray belongs to a slab exactly when its origin does. keep it out of the division,
  // including when it lies on the face. widen the far bound for the subtraction, reciprocal and multiply.
  uint leaf(device const SM50_BVH_NODE *nodes, thread uint &cursor, float3 o, float3 d) const thread {
    bool3 parallel = d == 0;
    float3 reciprocal = 1.0f / metal::select(d, float3(1), parallel);
    while (cursor < nodes->escape) {
      device const auto &node = nodes[cursor];
      float3 lo = load3(node.lower), hi = load3(node.upper);
      float3 a = (lo - o) * reciprocal, b = (hi - o) * reciprocal;
      float3 near = metal::select(metal::min(a, b), float3(minimum), parallel);
      float3 far = metal::select(metal::max(a, b), float3(committed.distance), parallel);
      float first = metal::max(minimum, metal::max3(near.x, near.y, near.z));
      float last = metal::min(committed.distance, metal::min3(far.x, far.y, far.z));
      if (lo.x > hi.x || metal::any(parallel & ((o < lo) | (o > hi))) ||
          first > last * (1.0f + 4.0f * FLT_EPSILON)) {
        cursor = node.item == SM50_BVH_INNER ? node.escape : cursor + 1;
      } else {
        cursor++;
        if (node.item != SM50_BVH_INNER)
          return node.item;
      }
    }
    return SM50_BVH_INNER;
  }

  // round the two products the same way regardless of the order of the edge's endpoints.
  // on cancellation the two FMA residuals distinguish a near miss from an exact edge.
  static float edge(float2 a, float2 b) {
    float2 p = metal::precise::fma(a, b.yx, float2(0));
    if (p.x == p.y)
      p = metal::precise::fma(a, b.yx, -p);
    return p.x - p.y;
  }

  struct Projection {
    float2 a, b, c;
    float3 depth;
    float dz, w, u, v, area;

    // orient the ray plane toward the incoming ray. Metal can already select a single diagonal.
    bool inclusive(float2 p, float2 q) const thread {
      return (p.y < q.y || (p.y == q.y && p.x < q.x)) != (area < 0);
    }

    bool owns_boundary() const thread {
      return (w != 0 || inclusive(b, c)) && (u != 0 || inclusive(c, a)) && (v != 0 || inclusive(a, b));
    }
  };

  template <typename Pointer>
  static Projection project(Pointer vertices, float3 o, float3 d) {
    // shear along the dominant axis, so all triangles sharing a vertex project it identically
    float3 ad = metal::abs(d);
    uint k = ad.x > ad.y ? 0 : 1;
    k = ad.z > ad[k] ? 2 : k;
    if (d[k] == 0)
      return {};
    uint x = (k + 1) % 3, y = (k + 2) % 3;
    float2 slope = float2(d[x], d[y]) / d[k];
    float3 p = load3(vertices) - o, q = load3(vertices + 3) - o, r = load3(vertices + 6) - o;
    float2 a = metal::precise::fma(-slope, float2(p[k]), float2(p[x], p[y]));
    float2 b = metal::precise::fma(-slope, float2(q[k]), float2(q[x], q[y]));
    float2 c = metal::precise::fma(-slope, float2(r[k]), float2(r[x], r[y]));
    float w = edge(b, c), u = edge(c, a), v = edge(a, b);
    return {a, b, c, float3(p[k], q[k], r[k]), d[k], w, u, v, w + u + v};
  }

  bool triangle(Projection p, uint options) thread {
    float3 weights(p.w, p.u, p.v);
    bool clockwise = p.area < 0;
    if (p.area == 0 || (clockwise ? metal::any(weights > 0) : metal::any(weights < 0)) || !p.owns_boundary())
      return false;
    bool front = (clockwise != (p.dz < 0)) != bool(options & 2);
    if (!(options & 1) && (flags & (front ? cull_front : cull_back)))
      return false;
    float u = p.u / p.area, v = p.v / p.area;
    float t = (p.depth.x + u * (p.depth.y - p.depth.x) + v * (p.depth.z - p.depth.x)) / p.dz;
    if (!(minimum < t && t < committed.distance))
      return false;
    candidate.kind = front ? Kind::front : Kind::back;
    candidate.distance = t;
    candidate.u = u;
    candidate.v = v;
    return true;
  }

  bool next() thread {
    auto nodes = (device const SM50_BVH_NODE *)scene;
    while (top != SM50_BVH_INNER) {
      if (bottom == SM50_BVH_INNER) {
        uint i = leaf(nodes, top, get_world_space_ray_origin(), get_world_space_ray_direction());
        if (i == SM50_BVH_INNER) {
          abort();
          break;
        }
        if (!(instance(i).mask & mask) || !instance(i).structure)
          continue;
        candidate.instance = i;
        bottom = 0;
      }
      device const auto &descriptor = instance(candidate.instance);
      auto geometry = (device const SM50_BVH_NODE *)descriptor.structure;
      auto header = (device const SM50_RAY_HEADER *)geometry - 1;
      auto table = (device const SM50_BVH_GEOMETRY *)header->records;
      auto payload = (device const SM50_BVH_PRIMITIVE *)(geometry + geometry->escape);
      float3 o = get_candidate_ray_origin(), d = get_candidate_ray_direction();
      while (true) {
        uint index = leaf(geometry, bottom, o, d);
        if (index == SM50_BVH_INNER)
          break;
        uint attributes = table ? table[index].flags : payload[index].flags;
        bool box = attributes & SM50_BVH_BOX;
        if (flags & (box ? skip_boxes : skip_triangles))
          continue;
        // DXR opacity precedence is ray, instance, geometry
        uint mode = flags & (force_opaque | force_non_opaque);
        if (!mode)
          mode = (descriptor.options >> 2) & (force_opaque | force_non_opaque);
        bool opaque = mode ? mode == force_opaque : bool(attributes & SM50_BVH_OPAQUE);
        if (flags & (opaque ? cull_opaque : cull_non_opaque))
          continue;
        uint primitive = table ? geometry[bottom - 1].escape - 1 : payload[index].primitive;
        if (box) {
          candidate.kind = opaque ? Kind::opaque_box : Kind::non_opaque_box;
        } else if (table) {
          SM50_TRIANGLE_VERTICES vertices;
          float3 lo(INFINITY), hi(-INFINITY);
          if (!bvh_triangle(table[index], primitive, vertices, lo, hi) ||
              !triangle(project(vertices, o, d), descriptor.options))
            continue;
        } else if (!triangle(project(payload[index].vertices, o, d), descriptor.options)) {
          continue;
        }
        candidate.geometry = table ? index : payload[index].geometry;
        candidate.primitive = primitive;
        if (box || !opaque)
          return true;
        commit_triangle_intersection();
        if (top == SM50_BVH_INNER)
          return false;
      }
      bottom = SM50_BVH_INNER;
    }
    return false;
  }
#endif
};

#ifdef __METAL__
using MullionNativeQuery =
    metal::raytracing::intersection_query<metal::raytracing::instancing, metal::raytracing::triangle_data>;

static inline bool mullion_native_next(thread MullionNativeQuery &q, ulong instances) {
  while (q.next()) {
    if (q.get_candidate_intersection_type() != metal::raytracing::intersection_type::triangle)
      return true;
    float2 uv = q.get_candidate_triangle_barycentric_coord();
    if (uv.x != 0 && uv.y != 0 && uv.x + uv.y != 1)
      return true;
    // a rounded barycentric can be zero on an interior hit. only exact projected edges need an owner.
    auto scene = (device const SM50_NATIVE_INSTANCE *)instances;
    auto mesh = (device const SM50_RAY_HEADER *)scene[q.get_candidate_instance_id()].mesh;
    auto geometries = (device const SM50_BVH_GEOMETRY *)mesh->records;
    auto origin = q.get_candidate_ray_origin(), direction = q.get_candidate_ray_direction();
    MullionComputeQuery::Projection p;
    if (geometries) {
      SM50_TRIANGLE_VERTICES vertices;
      float3 lo(INFINITY), hi(-INFINITY);
      if (!bvh_triangle(geometries[q.get_candidate_geometry_id()], q.get_candidate_primitive_id(), vertices, lo, hi))
        return true;
      p = MullionComputeQuery::project(vertices, origin, direction);
    } else {
      // without retained build inputs Metal carries the positions on the primitives
      p = MullionComputeQuery::project(static_cast<device const float *>(q.get_candidate_primitive_data()), origin, direction);
    }
    if (p.area == 0 || p.owns_boundary())
      return true;
  }
  return false;
}
#endif
