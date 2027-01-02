#pragma once

#include "airconv_ray.h"

#define SM50_BVH_INNER 0xffffffffu
#define SM50_BVH_OPAQUE 1u
#define SM50_BVH_BOX 2u
#define SM50_BVH_GROUP 128u

enum SM50_BVH_FORMAT {
  SM50_BVH_INVALID,
  SM50_BVH_FLOAT2, SM50_BVH_FLOAT3,
  SM50_BVH_HALF2, SM50_BVH_HALF3,
  SM50_BVH_SNORM16_2, SM50_BVH_SNORM16_3,
  SM50_BVH_UNORM16_2, SM50_BVH_UNORM16_3,
  SM50_BVH_SNORM8_2, SM50_BVH_SNORM8_3,
  SM50_BVH_UNORM8_2, SM50_BVH_UNORM8_3,
  SM50_BVH_UNORM10,
};

struct SM50_BVH_GEOMETRY {
  sm50_ray_qword vertices, indices, transform;
  sm50_ray_dword stride, vertex_count;
  sm50_ray_dword end, format, index_stride, flags;
};

enum SM50_BVH_STORAGE {
  SM50_BVH_INSTANCES,
  SM50_BVH_RETAINED,
  SM50_BVH_EMBEDDED,
};

struct SM50_BVH_BUILD {
  sm50_ray_qword nodes, records;
  struct SM50_RAY_INSTANCE_CONVERSION instances;
  sm50_ray_dword count, geometry_count, step;
  enum SM50_BVH_STORAGE storage;
};

/* preorder. an inner node's escape skips its subtree. a retained leaf stores the geometry
   in item and the one-based primitive in escape. a single leaf still ends the tree at 1. */
struct SM50_BVH_NODE {
  float lower[3];
  sm50_ray_dword escape;
  float upper[3];
  sm50_ray_dword item;
};

struct SM50_BVH_INVERSE {
  float transform[12];
};

typedef float SM50_TRIANGLE_VERTICES[9];

struct SM50_BVH_PRIMITIVE {
  SM50_TRIANGLE_VERTICES vertices;
  sm50_ray_dword geometry;
  sm50_ray_dword primitive;
  sm50_ray_dword flags;
};

#if defined(__cplusplus) || defined(__METAL__)
static_assert(sizeof(SM50_BVH_GEOMETRY) == 48, "geometry layout");
static_assert(sizeof(SM50_BVH_BUILD) == 56, "build layout");
static_assert(sizeof(SM50_BVH_NODE) == 32, "node layout");
static_assert(sizeof(SM50_BVH_INVERSE) == 48, "instance layout");
static_assert(sizeof(SM50_BVH_PRIMITIVE) == 48, "primitive layout");
#endif
