#pragma once

#ifdef __METAL__
#include <metal_stdlib>
#endif
#include "airconv_bvh.h"

#ifdef __METAL__
using namespace metal;

inline bool bvh_finite(float3 v) {
  return all((as_type<uint3>(v) & 0x7f800000u) != 0x7f800000u);
}

// D3D aligns to the component. read the position alone, even at the end of the buffer.
template <typename T, uint N>
inline float3 bvh_read(device const uchar *bytes) {
  device const T *p = (device const T *)bytes;
  return float3(float(p[0]), float(p[1]), N == 3 ? float(p[2]) : 0.0f);
}

inline float3 bvh_position(device const uchar *p, uint format) {
  switch (format) {
  case SM50_BVH_FLOAT2: return bvh_read<float, 2>(p);
  case SM50_BVH_FLOAT3: return bvh_read<float, 3>(p);
  case SM50_BVH_HALF2: return bvh_read<half, 2>(p);
  case SM50_BVH_HALF3: return bvh_read<half, 3>(p);
  case SM50_BVH_SNORM16_2: return max(bvh_read<short, 2>(p) / 32767.0f, -1.0f);
  case SM50_BVH_SNORM16_3: return max(bvh_read<short, 3>(p) / 32767.0f, -1.0f);
  case SM50_BVH_UNORM16_2: return bvh_read<ushort, 2>(p) / 65535.0f;
  case SM50_BVH_UNORM16_3: return bvh_read<ushort, 3>(p) / 65535.0f;
  case SM50_BVH_SNORM8_2: return max(bvh_read<char, 2>(p) / 127.0f, -1.0f);
  case SM50_BVH_SNORM8_3: return max(bvh_read<char, 3>(p) / 127.0f, -1.0f);
  case SM50_BVH_UNORM8_2: return bvh_read<uchar, 2>(p) / 255.0f;
  case SM50_BVH_UNORM8_3: return bvh_read<uchar, 3>(p) / 255.0f;
  case SM50_BVH_UNORM10: {
    uint bits = *(device const uint *)p;
    return float3(uint3(bits, bits >> 10, bits >> 20) & 1023u) / 1023.0f;
  }
  default: return float3(INFINITY);
  }
}

// dst carries its address space as its pointer type: thread float * for native edge projection,
// device float * for gathered snapshots and compute payloads. lower and upper are in/out thread bounds.
template <typename Dst>
inline bool bvh_triangle(device const SM50_BVH_GEOMETRY &desc, uint primitive, Dst dst,
                         thread float3 &lower, thread float3 &upper) {
  device const auto *vertices = (device const uchar *)desc.vertices;
  float3 lo = lower, hi = upper;
  for (uint corner = 0; corner < 3; ++corner) {
    uint index = 3 * primitive + corner;
    if (desc.index_stride == 2)
      index = ((device const ushort *)desc.indices)[index];
    else if (desc.index_stride == 4)
      index = ((device const uint *)desc.indices)[index];
    if (index >= desc.vertex_count)
      return false;
    float3 v = bvh_position(vertices + ulong(index) * desc.stride, desc.format);
    if (desc.transform) {
      device const float *m = (device const float *)desc.transform;
      float4 h = float4(v, 1);
      for (uint row = 0; row < 3; ++row, m += 4)
        v[row] = dot(float4(m[0], m[1], m[2], m[3]), h);
    }
    if (!bvh_finite(v))
      return false;
    for (uint axis = 0; axis < 3; ++axis)
      dst[3 * corner + axis] = v[axis];
    lo = min(lo, v);
    hi = max(hi, v);
  }
  lower = lo;
  upper = hi;
  return true;
}
#endif
