#pragma once
#include "trace.hpp"

namespace patches {

constexpr UINT side = 8;
struct Draw {
  UINT points, count, instances, first, expected;
  constexpr UINT
  vertices() const {
    return count * points;
  }
};

// every patch covers the target. the payload shader adds one plus the zero-based instance ID, even at first = 5.
constexpr Draw payload{32, 4096, 80, 5, 4096 * (80 * 81 / 2)};
constexpr Draw output{4, 64, 40, 0, 64 * 40};
constexpr Draw wide{4, 2560, 1, 0, output.expected};
static_assert(payload.expected < (1u << 24));

inline void
check(const void *mapped, UINT pitch, UINT expected) {
  for (UINT y = 0; y < side; y++) {
    auto row = reinterpret_cast<const float *>(static_cast<const BYTE *>(mapped) + y * pitch);
    for (UINT x = 0; x < side; x++)
      expect(row[x] == float(expected), "patch pixel (%u, %u) reads %g, expected %u", x, y, row[x], expected);
  }
}

constexpr char payload_shader[] = R"hlsl(
struct Point { float4 at : PIXEL; float4 extra[7] : EXTRA; };
Point vs(uint id : SV_VertexID, uint instance : SV_InstanceID) {
  uint corner = id % 4;
  Point p;
  p.at = float4(corner % 2, corner / 2, instance, 0);
  [unroll] for (uint k = 0; k < 7; k++)
    p.extra[k] = k + 1;
  return p;
}
struct Factors { float edges[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; };
Factors factors() {
  Factors f;
  f.edges[0] = f.edges[1] = f.edges[2] = f.edges[3] = f.inside[0] = f.inside[1] = 1;
  return f;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(32)]
[patchconstantfunc("factors")] Point hs(InputPatch<Point, 32> patch, uint i : SV_OutputControlPointID) {
  return patch[i];
}
struct Vertex { float4 position : SV_Position; float value : VALUE; };
[domain("quad")] Vertex ds(Factors f, float2 uv : SV_DomainLocation, const OutputPatch<Point, 32> patch) {
  float2 at = lerp(lerp(patch[0].at.xy, patch[1].at.xy, uv.x), lerp(patch[2].at.xy, patch[3].at.xy, uv.x), uv.y);
  Vertex v;
  v.position = float4(at.x * 2 - 1, 1 - at.y * 2, 0.5, 1);
  float sum = 0;
  [unroll] for (uint k = 0; k < 7; k++)
    sum += patch[31].extra[k].x + patch[31].extra[k].w;
  v.value = sum / 56 + patch[31].at.z;
  return v;
}
float ps(Vertex v) : SV_Target { return v.value; }
)hlsl";

constexpr char output_shader[] = R"hlsl(
struct Point { float4 at : PIXEL; };
Point vs(uint id : SV_VertexID) {
  uint corner = id % 4;
  Point p;
  p.at = float4(corner % 2, corner / 2, 1, 0);
  return p;
}
struct Factors { float edges[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; };
Factors factors() {
  Factors f;
  f.edges[0] = f.edges[1] = f.edges[2] = f.edges[3] = f.inside[0] = f.inside[1] = 64;
  return f;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)]
[patchconstantfunc("factors")] [maxtessfactor(64.0)] Point hs(InputPatch<Point, 4> patch, uint i : SV_OutputControlPointID) {
  return patch[i];
}
struct Vertex { float4 position : SV_Position; nointerpolation float4 extra[8] : EXTRA; };
[domain("quad")] Vertex ds(Factors f, float2 uv : SV_DomainLocation, const OutputPatch<Point, 4> patch) {
  float2 at = lerp(lerp(patch[0].at.xy, patch[1].at.xy, uv.x), lerp(patch[2].at.xy, patch[3].at.xy, uv.x), uv.y);
  Vertex v;
  v.position = float4(at.x * 2 - 1, 1 - at.y * 2, 0.5, 1);
  [unroll] for (uint k = 0; k < 8; k++)
    v.extra[k] = patch[k % 4].at.z * float4(1, 2, 3, 4) * (k + 1);
  return v;
}
float ps(Vertex v) : SV_Target {
  float sum = 0;
  [unroll] for (uint k = 0; k < 8; k++)
    sum += dot(v.extra[k], 1) / (k + 1);
  return sum / 80;
}
)hlsl";

} // namespace patches
