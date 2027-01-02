#pragma once

#include "../airconv/airconv_bvh.h"
#include "../airconv/airconv_bvh_read.h"

inline void bvh_primitive(device const SM50_BVH_GEOMETRY &desc, uint primitive, device SM50_BVH_PRIMITIVE *out,
                          thread float3 &lower, thread float3 &upper) {
  lower = float3(INFINITY);
  upper = float3(-INFINITY);
  if (!desc.vertices)
    return;
  device const auto *vertices = (device const uchar *)desc.vertices;
  if (desc.flags & SM50_BVH_BOX) {
    device const auto *p = vertices + ulong(primitive) * desc.stride;
    float3 lo = bvh_read<float, 3>(p), hi = bvh_read<float, 3>(p + 12);
    if (!bvh_finite(lo) || !bvh_finite(hi))
      return;
    if (any(lo > hi))
      lo = hi = lo * 0.5f + hi * 0.5f;
    lower = lo;
    upper = hi;
    return;
  }

  if (out) {
    bvh_triangle(desc, primitive, out->vertices, lower, upper);
  } else {
    SM50_TRIANGLE_VERTICES unused;
    bvh_triangle(desc, primitive, unused, lower, upper);
  }
}

inline float3 bvh_column(device const float *p) {
  return float3(p[0], p[1], p[2]);
}

inline void bvh_instance(device const SM50_RAY_INSTANCE &instance, device SM50_BVH_INVERSE &inverse,
                         thread float3 &lower, thread float3 &upper) {
  lower = float3(INFINITY);
  upper = float3(-INFINITY);
  if (!instance.structure || !instance.mask)
    return;
  device const auto &root = *(device const SM50_BVH_NODE *)instance.structure;
  if (!root.escape || root.lower[0] > root.upper[0])
    return;
  float3 lo = bvh_column(root.lower), hi = bvh_column(root.upper);
  float3 t = bvh_column(instance.transform + 9);
  float3x3 columns;
  float3 scale;
  for (uint i = 0; i < 3; ++i) {
    float3 column = bvh_column(instance.transform + i * 3);
    float3 a = abs(column);
    scale[i] = max3(a.x, a.y, a.z);
    if (scale[i] == 0)
      return;
    columns[i] = column / scale[i];
  }

  float3x3 rows(cross(columns[1], columns[2]), cross(columns[2], columns[0]), cross(columns[0], columns[1]));
  float det = dot(columns[0], rows[0]);
  if (det == 0)
    return;
  float3 minimum = t, maximum = t;
  for (uint i = 0; i < 3; ++i) {
    float3 row = (rows[i] / det) / scale[i];
    float offset = -dot(row, t);
    if (!bvh_finite(row) || !bvh_finite(float3(offset)))
      return;
    for (uint j = 0; j < 3; ++j)
      inverse.transform[j * 3 + i] = row[j];
    inverse.transform[9 + i] = offset;

    // one rounded FMA per contribution. step outwards to keep both transformed corners enclosed.
    float3 c = bvh_column(instance.transform + i * 3);
    minimum = nextafter(precise::fma(c, select(float3(lo[i]), float3(hi[i]), c < 0), minimum), float3(-INFINITY));
    maximum = nextafter(precise::fma(c, select(float3(hi[i]), float3(lo[i]), c < 0), maximum), float3(INFINITY));
  }
  lower = minimum;
  upper = maximum;
}

struct Subtree {
  float3 lower, upper;
  uint root, escape;
};

// in preorder, each turn right adds twice the number of skipped leaves. a left turn adds
// one ancestor unless its right child is missing, which only happens on the last leaf's path.
inline uint bvh_leaf(uint index, uint last) {
  uint width = 32u - clz(index ^ last);
  return 2u * index + width - popcount(index & ((1u << width) - 1u));
}

inline void bvh_store(device SM50_BVH_NODE *nodes, thread const Subtree &s, uint item) {
  device auto &node = nodes[s.root];
  for (uint axis = 0; axis < 3; ++axis) {
    node.lower[axis] = s.lower[axis];
    node.upper[axis] = s.upper[axis];
  }
  node.escape = s.escape;
  node.item = item;
}

inline uint bvh_geometry(device const SM50_BVH_GEOMETRY *records, uint count, uint i) {
  uint first = 0, end = count;
  while (first + 1 < end) {
    uint mid = (first + end) / 2;
    if (records[mid - 1].end <= i)
      first = mid;
    else
      end = mid;
  }
  return first;
}

// Metal copies these positions into the structure. the application can release its inputs after the build.
[[kernel]] void acceleration_structure_triangles(
    device const SM50_BVH_GEOMETRY *records [[buffer(0)]], constant uint &count [[buffer(1)]],
    device SM50_TRIANGLE_VERTICES *dst [[buffer(2)]], uint index [[thread_position_in_grid]]
) {
  uint g = bvh_geometry(records, count, index);
  uint primitive = g ? index - records[g - 1].end : index;
  float3 lo(INFINITY), hi(-INFINITY);
  bvh_triangle(records[g], primitive, dst[index], lo, hi);
}

inline void bvh_load_leaf(constant SM50_BVH_BUILD &build, uint i, device SM50_BVH_NODE *nodes, thread Subtree &s) {
  device auto *payload = nodes + (2u * build.count - 1u);
  uint item = i, escape = 0;
  if (build.storage == SM50_BVH_INSTANCES) {
    device auto *instances = (device SM50_RAY_INSTANCE *)build.records;
    convert_instance(build.instances, instances[i], i);
    bvh_instance(instances[i], ((device SM50_BVH_INVERSE *)payload)[i], s.lower, s.upper);
  } else {
    device auto *records = (device const SM50_BVH_GEOMETRY *)build.records;
    uint first = bvh_geometry(records, build.geometry_count, i);
    uint primitive = first ? i - records[first - 1].end : i;
    device SM50_BVH_PRIMITIVE *out = nullptr;
    if (build.storage == SM50_BVH_RETAINED) {
      item = first;
      escape = primitive + 1;
    } else {
      out = (device SM50_BVH_PRIMITIVE *)payload + i;
      out->geometry = first;
      out->primitive = primitive;
      out->flags = records[first].flags;
    }
    bvh_primitive(records[first], primitive, out, s.lower, s.upper);
  }
  s.root = bvh_leaf(i, build.count - 1);
  s.escape = s.root + 1;
  auto leaf = s;
  if (escape)
    leaf.escape = escape;
  bvh_store(nodes, leaf, item);
}

// one dispatch reduces a power-of-two block to a subtree. the next reads only its root.
[[kernel]] void acceleration_structure_tree(
    constant SM50_BVH_BUILD &build [[buffer(0)]], uint index [[thread_position_in_grid]],
    uint lane [[thread_index_in_threadgroup]]
) {
  device auto *nodes = (device SM50_BVH_NODE *)build.nodes;
  if (!build.count) {
    if (!index)
      bvh_store(nodes, {float3(INFINITY), float3(-INFINITY), 0, 0}, SM50_BVH_INNER);
    return;
  }
  threadgroup Subtree group[SM50_BVH_GROUP];
  uint items = 1u + (build.count - 1u) / build.step;
  uint live = min(SM50_BVH_GROUP, items - (index - lane));
  if (lane < live) {
    Subtree s;
    if (build.step == 1) {
      bvh_load_leaf(build, index, nodes, s);
    } else {
      uint start = index * build.step;
      uint count = min(build.step, build.count - start);
      s.root = bvh_leaf(start, build.count - 1) - (32u - clz(count - 1u));
      device const auto &node = nodes[s.root];
      for (uint axis = 0; axis < 3; ++axis) {
        s.lower[axis] = node.lower[axis];
        s.upper[axis] = node.upper[axis];
      }
      s.escape = count == 1 ? s.root + 1 : node.escape;
    }
    group[lane] = s;
  }
  for (uint span = 1; span < live; span *= 2) {
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint left = lane * span * 2;
    if (left + span < live) {
      Subtree s = group[left];
      threadgroup const auto &right = group[left + span];
      s.lower = min(s.lower, right.lower);
      s.upper = max(s.upper, right.upper);
      --s.root;
      s.escape = right.escape;
      bvh_store(nodes, s, SM50_BVH_INNER);
      group[left] = s;
    }
  }
}
