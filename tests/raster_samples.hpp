// contract: D3D11.3 19.2.4: "Standard sample patterns are defined for the following sample counts:
// 1(trivial), 2, 4, 8, 16." 22.4.22: "If sampleIndex is out of bounds a zero vector is returned."
// 16.3.2: "The InputCoverage bitfield is not affected by depth/stencil tests, but it is ANDed with the SampleMask
// Rasterizer state." source: D3D11_3_FunctionalSpec.htm; DXIL.rst operations 75,76,77,90,91.
// 3.5.5: "Else the attribute is evaluated at the first covered sample, in increasing order of sample index".
// 3.5.6.4: "The SampleMask Rasterizer State does not affect rasterization behavior at all here."
// 3.5.6.2: "Shader invocation happens for a candidate pixel if any of the output sample locations is in the SampleMask".
// 15.16.1: "Rasterization rules must remain stable for vertex positions up to and including" 3.4e34 pixels.
// 3.4.5: quadrilateral lines are "a simple rectangle with width 1.4f, drawn with triangles."
// positions below are transcribed from the specification's ordered pattern diagrams, not from the implementation.
#pragma once
#include "raster.hpp"
#include <numeric>
#include <random>
#include <set>

namespace raster_samples {
using namespace raster;
enum class RenderMode { Regular, RtvForced, RtvForcedMsaa, UavForced, UavDefault };
enum Pass {
  Shading,
  Queries,
  Unbound,
  Export,
  Forced,
  IndexOnly,
  ModifierOnly,
  LegacyShading,
  LegacyIndex,
  LegacyModifier,
  LegacyExport,
  LegacyCoverage,
  Varying,
  Centroid,
  PerspectiveVarying,
  PerspectiveCentroid,
  PositionDepth,
  ForcedMsaa,
  Uav,
  // a pass without targets of quadrilateral lines: what a GPU without the forced count rasterizes in pairs, so only
  // pixels inside the primitive under every standard pattern are compared, and a line's pixel may see one of its two
  // triangles' coverage (halves)
  UavInterior,
  // a forced count's wireframe (D3D11.3 15.13): its edges' aliased lines (3.4.3), which sample no pattern, compared
  // away from the corners, where Apple's line ends leave the diamond rule (d3d11_raster's known failures)
  Wireframe,
  // a forced sample count with a target bound and the shader writing only memory: invoked where the sample mask has
  // one of the target's samples (3.5.6.2)
  ForcedMemory
};
inline std::vector<std::array<int, 2>> pattern(unsigned count) {
  switch (count) {
  case 1:
    return {{0, 0}};
  case 2:
    return {{4, 4}, {-4, -4}};
  case 4:
    return {{-2, -6}, {6, -2}, {-6, 2}, {2, 6}};
  case 8:
    return {{1, -3}, {-1, 3}, {5, 1}, {-3, -5}, {-5, 5}, {-7, -1}, {3, 7}, {7, -7}};
  case 16:
    return {{1, 1},  {-1, -3}, {-3, 2},  {4, -1}, {-5, -2}, {2, 5},  {5, 3}, {3, -5},
            {-2, 6}, {0, -7},  {-4, -6}, {-6, 4}, {-8, 0},  {7, -4}, {6, 7}, {-7, -8}};
  default:
    return {};
  }
}
static const char hlsl[] = R"hlsl(
Texture2DMS<float4> image : register(t0);
#ifdef LEGACY
#define COVERAGE_INPUT
#define COVERAGE_VALUE 1
#else
#define COVERAGE_INPUT , uint mask : SV_Coverage
#define COVERAGE_VALUE mask
// D3D11 numbers UAVs after the render targets bound beside them
#ifndef RESULT
#define RESULT u0
#endif
RWStructuredBuffer<float4> result : register(RESULT);
#endif
float4 ps_sample(sample float4 p : SV_Position, uint sid : SV_SampleIndex COVERAGE_INPUT) : SV_Target {
  return float4(p.xy, sid+1, COVERAGE_VALUE);
}
float4 ps_index(float4 p : SV_Position, uint sid : SV_SampleIndex COVERAGE_INPUT) : SV_Target {
  return float4(p.xy,sid+1,COVERAGE_VALUE);
}
float4 ps_modifier(sample float4 p : SV_Position COVERAGE_INPUT) : SV_Target {
  return float4(p.xy,1,COVERAGE_VALUE);
}
#ifdef PERSPECTIVE
#define INTERPOLATION linear
#else
#define INTERPOLATION noperspective
#endif
float4 ps_varying(float4 p : SV_Position, INTERPOLATION sample float2 uv : TEXCOORD0) : SV_Target {
  return float4(uv,p.xy);
}
float4 ps_centroid(float4 p : SV_Position, INTERPOLATION centroid float2 uv : TEXCOORD0) : SV_Target {
  return float4(uv,p.xy);
}
float4 ps_depth(sample float4 p : SV_Position) : SV_Target { return float4(p.zw,p.xy); }
float4 ps_query(float4 p : SV_Position) : SV_Target {
  uint n = uint(p.x) + uint(p.y) * WIDTH;
  int index = n < COUNT ? int(n) : n == COUNT ? COUNT : n == COUNT+1 ? -1 : COUNT+1;
  return float4(GetRenderTargetSamplePosition(index), image.GetSamplePosition(index));
}
struct Output { float4 color : SV_Target; uint mask : SV_Coverage; };
Output ps_export(float4 p : SV_Position COVERAGE_INPUT) {
  uint n = (uint(p.x) + uint(p.y)*WIDTH) % (2*COUNT+2);
  Output o; o.color = float4(COVERAGE_VALUE, GetRenderTargetSampleCount(), 1, 1);
  o.mask = n == 0 ? 0 : n == 1 ? ~0u : n < COUNT+2 ? 1u << (n-2) : ~(1u << (n-COUNT-2));
  return o;
}
float4 vs_read(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
float4 ps_read(float4 p : SV_Position) : SV_Target {
  uint sid = uint(p.x) / WIDTH;
  return image.Load(uint2(uint(p.x) % WIDTH, uint(p.y)), sid);
}
float4 ps_color() : SV_Target { return 1; }
#ifndef LEGACY
void ps_uav(float4 p : SV_Position, uint coverage : SV_Coverage) {
  result[uint(p.y)*WIDTH+uint(p.x)] = float4(coverage,p.xy,1);
}
float4 ps_forced(float4 p : SV_Position, uint coverage : SV_Coverage) : SV_Target {
  return float4(coverage,p.xy,1);
}
[numthreads(1,1,1)] void cs(uint3 p : SV_DispatchThreadID) {
  for (uint sid = 0; sid < STORAGE_COUNT; sid++) result[(p.y*WIDTH+p.x)*STORAGE_COUNT+sid] = image.Load(p.xy,sid);
}
#endif
)hlsl";

// its varyings span 1e13 and more, past what a float interpolates at the pixels drawn: only coverage is compared
constexpr char far_corner[] = "far corner";
// a triangle whose edges pass through no pixel's diamond corner, so its aliased lines have no ties: Wireframe's alone
constexpr char wireframe[] = "wireframe";
inline std::vector<Case> cases() {
  std::vector<Case> out;
  auto c = base("fullscreen sample queries");
  c.vertices = {vertex(0, 0), vertex(width * 2, 0), vertex(0, height * 2)};
  out.push_back(c);
  for (unsigned step = 0; step < sample_grid; step++) {
    c = base("standard-pattern diagonal edge sweep");
    float offset = float(step) / sample_grid;
    c.vertices = {vertex(1 + offset, 1), vertex(width - 1 + offset, 1), vertex(1 + offset, height - 1)};
    out.push_back(c);
  }
  for (unsigned rotation = 0; rotation < Triangle; rotation++) {
    c = base("sample and centroid interpolation with unequal homogeneous w");
    const float values[] = {0.5f, 1, 2};
    for (unsigned i = 0; i < c.vertices.size(); i++) {
      auto p = project(c.vertices[i], c.viewport);
      c.vertices[i] = vertex(float(p.x), float(p.y), 0.5f, values[(i + rotation) % Triangle]);
    }
    out.push_back(c);
  }
  for (unsigned sx = 0; sx < sample_grid; sx++)
    for (unsigned sy = 0; sy < sample_grid; sy++) {
      c = base("point sample coverage");
      c.shape = Point;
      c.vertices = {vertex(width / 2 + float(sx) / sample_grid, height / 2 + float(sy) / sample_grid)};
      out.push_back(c);
    }
  for (unsigned component = 0; component < distances; component++) {
    c = base("clip distance at sample resolution");
    c.mode = Clip;
    c.vertices[0].distance[component] = -1;
    out.push_back(c);
    // the same line with the triangle's other side of it left: forced samples on it are drawn there too (15.4.1)
    c.name += ", the corner's side kept";
    for (unsigned i = 0; i < Triangle; i++)
      c.vertices[i].distance[component] = i ? -1 : 1;
    out.push_back(c);
  }
  for (int dx : {-2, -1, 0, 1, 2})
    for (int dy : {-2, -1, 0, 1, 2})
      if ((dx || dy) && std::gcd(std::abs(dx), std::abs(dy)) == 1)
        for (bool aa : {false, true}) {
          c = base("quadrilateral line octant and ignored alpha-AA flag");
          c.shape = Line;
          c.multisample = true;
          c.aa = aa;
          c.vertices = {vertex(width / 2 + 0.25f, height / 2 + 0.25f),
                        vertex(width / 2 + 0.25f + dx * (int(width) / 2 - 2) / 2,
                               height / 2 + 0.25f + dy * (int(height) / 2 - 2) / 2)};
          out.push_back(c);
          for (unsigned i = 0; i < c.vertices.size(); i++) {
            auto p = project(c.vertices[i], c.viewport);
            c.vertices[i] = vertex(float(p.x), float(p.y), 0.5f, i ? 2.0f : 0.5f);
          }
          c.name += " with unequal w";
          out.push_back(c);
        }
  const size_t size = out.size();
  for (size_t i = 0; i < size; i++)
    if (out[i].shape != Line) {
      auto c = out[i];
      c.multisample = true;
      c.name += " with ignored MultisampleEnable";
      out.push_back(std::move(c));
    }
  // Clip half way between adjacent sixteenths. An offset taken from the pixel corner instead of its center
  // shifts the cut by half a pixel, independently of tie breaking on the cut itself. Exercise both axes and signs.
  for (unsigned axis : {0u, 1u})
    for (int sign : {-1, 1}) {
      c = base("clip distance between samples");
      c.mode = Clip;
      for (auto &v : c.vertices) {
        auto p = project(v, c.viewport);
        float size = float(axis ? height : width);
        v.distance[axis] = sign * (float(axis ? p.y : p.x) - size / 2 - 5 / 32.0f);
      }
      out.push_back(c);
    }
  // a corner past the viewport by far more than a float can step from it. the near corners are off the sixteenths
  // samples lie on, so the clipped edge's snap to 256ths decides no sample
  for (float away : {1e13f, 1e30f})
    for (int side : {-1, 1}) {
      c = base(far_corner);
      float close = side > 0 ? 2 : width - 2;
      c.vertices = {vertex(close, 2 + 1 / 32.0f), vertex(close, height - 2 - 1 / 32.0f),
                    vertex(width / 2 + side * away, height / 2 + 1 / 32.0f)};
      out.push_back(c);
      c.vertices = {vertex(2 + 1 / 32.0f, close), vertex(width - 2 - 1 / 32.0f, close),
                    vertex(width / 2 + 1 / 32.0f, height / 2 + side * away)};
      c.name += " below or above";
      out.push_back(c);
    }
  c = base(wireframe);
  c.vertices = {vertex(2 + 77 / 256.0f, 3 + 51 / 256.0f), vertex(13 + 179 / 256.0f, 2 + 29 / 256.0f),
                vertex(5 + 101 / 256.0f, 13 + 153 / 256.0f)};
  out.push_back(c);
  return out;
}
inline unsigned export_mask(unsigned n, unsigned count) {
  n %= 2 * count + 2;
  return n == 0 ? 0 : n == 1 ? ~0u : n < count + 2 ? 1u << (n - 2) : ~(1u << (n - count - 2));
}
struct Job {
  size_t geometry;
  unsigned mask;
  Pass pass;
  // drawn through a geometry shader that passes its triangle on (raster.hpp's gs_triangle)
  bool geometry_shader = false;
};
inline bool far_cornered(const Case &c) { return c.name.starts_with(far_corner); }
inline bool wire_only(const Case &c) { return c.name == wireframe; }
inline std::vector<Job> jobs(unsigned count, bool centered = false) {
  std::vector<Job> out;
  auto geometry = cases();
  for (size_t i = 0; i < geometry.size(); i++)
    if ((count > 1 || geometry[i].shape != Line) && !far_cornered(geometry[i]) && !wire_only(geometry[i]))
      for (auto pass : {Shading, IndexOnly, ModifierOnly, Varying, Centroid, PerspectiveVarying, PerspectiveCentroid,
                        PositionDepth}) {
        // S19.2.4.1 forbids sample-frequency shading and quad lines with the CENTER pattern.
        if (centered && (geometry[i].shape == Line || (pass != Centroid && pass != PerspectiveCentroid)))
          continue;
        out.push_back({i, ~0u, pass});
        if (centered)
          out.push_back({i, ~0u, Export});
      }
  std::vector<unsigned> masks = {0, ~0u, (1u << count) - 1, 1u << count};
  for (unsigned sid = 0; sid < count; sid++) {
    masks.push_back(1u << sid);
    masks.push_back(~(1u << sid));
  }
  for (size_t i : {0u, 1u})
    for (unsigned mask : masks) {
      if (!centered)
        out.push_back({i, mask, Shading});
      out.push_back({i, mask, Export});
      out.push_back({i, mask, Centroid});
      out.push_back({i, mask, PerspectiveCentroid});
    }
  out.push_back({0, ~0u, Queries});
  out.push_back({0, ~0u, Unbound});
  return out;
}
inline std::vector<Job> forced_jobs(unsigned storage = 1) {
  std::vector<Job> out;
  auto geometry = cases();
  std::vector<unsigned> masks = {0, ~0u};
  for (unsigned sid = 0; sid < storage; sid++) {
    masks.push_back(1u << sid);
    masks.push_back(~(1u << sid));
  }
  for (size_t i = 0; i < geometry.size(); i++)
    if (geometry[i].shape != Line && !wire_only(geometry[i]))
      for (unsigned mask : masks)
        out.push_back({i, mask, storage == 1 ? Forced : ForcedMsaa});
  for (size_t i = 0; storage == 1 && i < geometry.size(); i++)
    if (geometry[i].shape == Triangle && !far_cornered(geometry[i]) && !wire_only(geometry[i]))
      out.push_back({i, ~0u, Forced, true});
  for (size_t i = 0; storage == 1 && i < geometry.size(); i++)
    if (wire_only(geometry[i]))
      out.push_back({i, ~0u, Wireframe});
    else if (geometry[i].shape == Triangle && geometry[i].mode == None && !far_cornered(geometry[i]))
      for (unsigned mask : masks)
        out.push_back({i, mask, ForcedMemory});
  return out;
}
// a pass without targets: as forced_jobs gives it, then quadrilateral lines, which no target-independent rasterizer
// takes
inline std::vector<Job> uav_jobs() {
  auto out = forced_jobs();
  std::erase_if(out, [](const Job &j) { return j.pass != Forced; });
  for (auto &j : out)
    j.pass = Uav;
  auto geometry = cases();
  for (size_t i = 0; i < geometry.size(); i++)
    if (geometry[i].shape == Line && geometry[i].multisample)
      out.push_back({i, ~0u, UavInterior});
  return out;
}
inline std::array<std::array<Screen, 3>, 4> line_triangles(const Case &c) {
  auto r = rectangle(project(c.vertices[0], c.viewport), project(c.vertices[1], c.viewport));
  return {{{r[0], r[1], r[2]}, {r[2], r[1], r[3]}, {r[0], r[1], r[3]}, {r[0], r[3], r[2]}}};
}
inline unsigned triangle_mask(const std::array<Screen, 3> &t, unsigned x, unsigned y,
                              const std::vector<std::array<int, 2>> &positions, unsigned pair = 1) {
  unsigned bits = 0;
  for (unsigned sid = 0; sid < positions.size(); sid++) {
    Color unused;
    if (triangle(t, x + 0.5 + double(positions[sid][0]) / sample_grid,
                 y + 0.5 + double(positions[sid][1]) / sample_grid, unused, true))
      bits |= (pair == 1 ? 1u : 3u) << (pair * sid);
  }
  return bits;
}
// the coverages a pixel of a quadrilateral line sees from one of its two triangles, split along either diagonal: of
// the count's standard pattern, or of pairs of the half count's, as a GPU without the count rasterizes them
inline std::set<unsigned> halves(const Case &c, unsigned x, unsigned y, unsigned count) {
  auto triangles = line_triangles(c);
  std::set<unsigned> out;
  for (unsigned pair : {1u, 2u}) {
    auto positions = pattern(count / pair);
    for (auto &t : triangles)
      if (unsigned bits = triangle_mask(t, x, y, positions, pair))
        out.insert(bits);
  }
  return out;
}
// whether the pixel shader finds the draw's samples: a forced count beside a target, or without one, as these shaders
// read SV_Coverage. only these draw every sample on a clip distance's line, as 15.4.1 asks (expected's line_drawn)
inline bool target_independent(Pass pass, unsigned count) {
  return (pass == Forced || pass == Uav) && count > 1;
}
inline bool match_samples(const Color *got, const Case &c, unsigned count, unsigned mask, Pass pass, bool centered,
                          const std::array<Screen, 3> *half) {
  // a wireframe writes its edges' lines (the reference's wire) and nothing else
  if (pass == Wireframe) {
    auto wire = c;
    wire.wire = true;
    auto lines = expected(wire);
    unsigned wrong = 0;
    for (unsigned y = 0; y < height; y++)
      for (unsigned x = 0; x < width; x++) {
        if (std::any_of(c.vertices.begin(), c.vertices.end(), [&](auto &v) {
              auto p = project(v, c.viewport);
              return std::abs(x + 0.5 - p.x) <= 1.5 && std::abs(y + 0.5 - p.y) <= 1.5;
            }))
          continue;
        bool want = lines[y * width + x][0] != 0, written = got[y * width + x][3] != 0;
        if (want != written && wrong++ < 4)
          expect(false, "wireframe pixel %u,%u written %d, want %d", x, y, written, want);
      }
    return wrong == 0;
  }
  auto positions = pattern(pass == ForcedMsaa ? 1 : count);
  if (centered)
    positions.assign(count, {0, 0});
  std::vector<std::vector<Color>> coverage;
  for (auto p : positions)
    coverage.push_back(
        expected(c, double(p[0]) / sample_grid, double(p[1]) / sample_grid, target_independent(pass, count)));
  // the points a pixel is inside the primitive at: every standard pattern's samples
  std::vector<std::vector<Color>> inside;
  if (pass == UavInterior)
    for (unsigned n : {1u, 2u, 4u, 8u, 16u})
      for (auto p : pattern(n))
        inside.push_back(expected(c, double(p[0]) / sample_grid, double(p[1]) / sample_grid));
  const bool interior = pass == UavInterior;
  const bool single = pass == Forced || pass == Uav || interior || pass == ForcedMemory;
  unsigned wrong = 0;
  for (unsigned y = 0; y < height; y++)
    for (unsigned x = 0; x < width; x++) {
      unsigned pixel = y * width + x, covered = 0;
      for (unsigned sid = 0; sid < positions.size(); sid++)
        if (coverage[sid][pixel][0])
          covered |= 1u << sid;
      if (pass != ForcedMsaa && !single)
        covered &= mask;
      if (interior && !std::all_of(inside.begin(), inside.end(), [&](auto &v) { return v[pixel][0] != 0; }))
        continue;
      unsigned first = half && covered ? triangle_mask(*half, x, y, positions) : 0;
      unsigned storage = single ? 1 : count;
      for (unsigned sid = 0; sid < storage; sid++) {
        unsigned bits = covered;
        if (half)
          bits &= (first & (1u << sid)) ? first : ~first;
        Color want{};
        bool written = pass == Uav || pass == UavInterior          ? bits != 0
                       : pass == Forced || pass == ForcedMemory    ? bits && (mask & 1)
                       : pass == ForcedMsaa ? bits && (mask >> sid & 1)
                                            : bits >> sid & 1;
        if (pass == Export || pass == LegacyExport)
          written &= (export_mask(pixel, count) >> sid & 1) != 0;
        if (written) {
          if (pass == ForcedMsaa || single)
            want = {float(bits), x + 0.5f, y + 0.5f, 1};
          else if (pass == Shading || pass == IndexOnly || pass == ModifierOnly || pass == LegacyShading ||
                   pass == LegacyIndex || pass == LegacyModifier)
            want = {x + 0.5f + (pass == IndexOnly || pass == LegacyIndex ? 0 : float(positions[sid][0]) / sample_grid),
                    y + 0.5f + (pass == IndexOnly || pass == LegacyIndex ? 0 : float(positions[sid][1]) / sample_grid),
                    pass == ModifierOnly || pass == LegacyModifier ? 1 : float(sid + 1),
                    pass >= LegacyShading ? 1 : float(bits)};
          else if (pass == Export || pass == LegacyExport)
            want = {pass == LegacyExport ? 1 : float(bits), float(count), 1, 1};
          else if (pass == LegacyCoverage)
            want = {1, 1, 1, 1};
          else if (pass == PositionDepth)
            want = {coverage[sid][pixel][1], coverage[sid][pixel][2], x + 0.5f + float(positions[sid][0]) / sample_grid,
                    y + 0.5f + float(positions[sid][1]) / sample_grid};
          else if (pass == Varying || pass == Centroid || pass == PerspectiveVarying || pass == PerspectiveCentroid) {
            unsigned selected = sid;
            bool center = false;
            if (pass == Centroid || pass == PerspectiveCentroid) {
              center = bits == (1u << count) - 1;
              if (!center) {
                selected = 0;
                while (!(bits >> selected & 1))
                  selected++;
              }
            }
            double px = x + 0.5 + (center ? 0 : double(positions[selected][0]) / sample_grid);
            double py = y + 0.5 + (center ? 0 : double(positions[selected][1]) / sample_grid);
            if (c.shape == Point) {
              auto p = project(c.vertices[0], c.viewport);
              px = p.x;
              py = p.y;
            } else if (c.shape == Line) {
              auto a = project(c.vertices[0], c.viewport), b = project(c.vertices[1], c.viewport);
              double dx = b.x - a.x, dy = b.y - a.y;
              double t = ((px - a.x) * dx + (py - a.y) * dy) / (dx * dx + dy * dy);
              px = a.x + t * dx;
              py = a.y + t * dy;
            }
            want = {float(px / width * 2 - 1), float(1 - py / height * 2), x + 0.5f, y + 0.5f};
            if (pass == PerspectiveVarying || pass == PerspectiveCentroid) {
              std::vector<Screen> points;
              for (auto &v : c.vertices)
                points.push_back(project(v, c.viewport));
              std::vector<double> weights(c.shape, 1);
              if (c.shape == Triangle) {
                double area = edge(points[0], points[1], points[2].x, points[2].y);
                for (unsigned i = 0; i < Triangle; i++)
                  weights[i] = edge(points[(i + 1) % Triangle], points[(i + 2) % Triangle], px, py) / area;
              } else if (c.shape == Line) {
                auto a = points[0], b = points[1];
                double dx = b.x - a.x, dy = b.y - a.y;
                weights[1] = ((px - a.x) * dx + (py - a.y) * dy) / (dx * dx + dy * dy);
                weights[0] = 1 - weights[1];
              }
              double denominator = 0, u = 0, v = 0;
              for (unsigned i = 0; i < c.shape; i++) {
                double coefficient = weights[i] * points[i].invw;
                denominator += coefficient;
                u += coefficient * (c.vertices[i].position[0] / c.vertices[i].position[3]);
                v += coefficient * (c.vertices[i].position[1] / c.vertices[i].position[3]);
              }
              want[0] = float(u / denominator);
              want[1] = float(v / denominator);
            }
          } else if (pixel < count) {
            want = {float(positions[pixel][0]) / sample_grid, float(positions[pixel][1]) / sample_grid,
                    pass == Unbound ? 0 : float(positions[pixel][0]) / sample_grid,
                    pass == Unbound ? 0 : float(positions[pixel][1]) / sample_grid};
          }
        }
        auto &actual = got[pixel * storage + sid];
        if (pass == UavInterior && c.shape == Line && written)
          for (unsigned half : halves(c, x, y, count))
            if (float(half) == actual[0])
              want[0] = actual[0];
        for (unsigned lane = 0; lane < lanes; lane++)
          if (std::abs(actual[lane] - want[lane]) >
                  (2 * Triangle + 1) * std::numeric_limits<float>::epsilon() * std::max(1.0f, std::abs(want[lane])) ||
              !std::isfinite(actual[lane])) {
            if (half)
              return false;
            if (wrong++ < 4)
              expect(false, "sample %u pixel %u,%u lane %u = %g, want %g", sid, x, y, lane, actual[lane], want[lane]);
          }
      }
    }
  return wrong == 0;
}
inline void compare(const Color *got, const Case &c, unsigned count, unsigned mask, Pass pass, bool centered = false) {
  // D3D11.3 3.4.5 draws a quadrilateral line with triangles. At the diagonal the shader can see just the
  // triangle owning this sample, both for SV_Coverage and for centroid selection (3.5.5). Require one split
  // to explain the entire draw. Otherwise check and report against the unsplit rectangle as before.
  if (c.shape == Line && (pass == Shading || pass == IndexOnly || pass == ModifierOnly ||
                          pass == Centroid || pass == PerspectiveCentroid)) {
    auto triangles = line_triangles(c);
    for (unsigned diagonal : {0u, 2u})
      if (match_samples(got, c, count, mask, pass, centered, &triangles[diagonal]))
        return;
  }
  match_samples(got, c, count, mask, pass, centered, nullptr);
}

// forced samples on a clip distance's zero line and just beside it (15.4.1), at the far corner of a large target, where
// a small triangle's corners are nearly equal in clip space. every triangle is drawn at once, clipped by the scissor to
// the target's last pixels, and writes the coverage its shader sees to a slot of its own. corners are whole 256ths of a
// pixel and distances over w whole numbers, so what is expected is exact in 64 bits. with a corner near or behind the
// eye (Line's farthest) it is found in clip space, and compared away from the line only
namespace clip_line {
constexpr int target_width = 3840, target_height = 2160, left = target_width - int(width),
              top = target_height - int(height), grid = 1 << subpixel_bits;
static const char hlsl[] = R"hlsl(
#ifndef RESULT
#define RESULT u0
#endif
RWStructuredBuffer<uint> coverages : register(RESULT);
struct Corner { float4 position : SV_Position; float clip : SV_ClipDistance0; nointerpolation uint slot : SLOT; };
Corner vs_line(float4 position : POSITION, float4 d : DISTANCE0) {
  Corner c; c.position = position; c.clip = d.x; c.slot = uint(d.y); return c;
}
[maxvertexcount(3)] void gs_line(triangle Corner c[3], inout TriangleStream<Corner> stream) {
  stream.Append(c[0]); stream.Append(c[1]); stream.Append(c[2]);
}
struct Corners { float4 position[3] : POSITION; float4 d[3] : DISTANCE; };
Corners vs_point(Corners c) { return c; }
[maxvertexcount(3)] void gs_point(point Corners c[1], inout TriangleStream<Corner> stream) {
  for (uint i = 0; i < 3; i++) stream.Append(vs_line(c[0].position[i], c[0].d[i]));
}
void ps_line(Corner c, uint coverage : SV_Coverage) {
  uint2 at = uint2(c.position.xy) - uint2(LEFT, TOP);
#ifdef VERTEX_VALUES
  uint slot = GetAttributeAtVertex(c.slot, 1);
#else
  uint slot = c.slot;
#endif
  coverages[(slot * HEIGHT + at.y) * WIDTH + at.x] = coverage;
}
)hlsl";
inline std::vector<std::string> defines() {
  return {"WIDTH=" + std::to_string(width), "HEIGHT=" + std::to_string(height), "LEFT=" + std::to_string(left),
          "TOP=" + std::to_string(top)};
}
// what draws the triangles: a vertex shader, a geometry shader of them or of a point for each, or a vertex shader whose
// pixel shader reads an input at a vertex (GetAttributeAtVertex), for which the mesh stage passes on one triangle
enum class Stage { Vertex, Geometry, Points, VertexValues };
inline const char *name(Stage stage) {
  const char *names[] = {"vertex shader", "geometry shader", "geometry shader of points", "vertex values"};
  return names[unsigned(stage)];
}
// Stage::Points' input layout, three Vertex a point
template <typename Element> inline std::vector<Element> corner_elements() {
  std::vector<Element> out;
  for (unsigned i = 0; i < Triangle; i++) {
    out.push_back({"POSITION", i, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, unsigned(i * sizeof(Vertex)), {}, 0});
    out.push_back({"DISTANCE", i, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
                   unsigned(i * sizeof(Vertex) + offsetof(Vertex, distance)), {}, 0});
  }
  return out;
}
using Place = std::array<int64_t, 2>;
struct Line {
  std::string name;
  std::array<Place, 3> corner;
  std::array<int64_t, 3> distance; // over w
  std::array<float, 3> w;
  std::array<int, 3> z; // over w, in quarters
  // a triangle with a corner near or behind the eye: its vertices, the distance over w at the window's place (x, y) in
  // pixels, plane[0] x + plane[1] y + plane[2], a pixel's slope being 1, and the pixels from the line to the farthest
  // point it is drawn with
  std::array<Vertex, 3> vertex{};
  std::array<double, 3> plane{};
  double farthest = 0;
};
inline int64_t cross(const Place &a, const Place &b, const Place &p) {
  return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]);
}
// a point's weights of the corners, times twice the triangle's area, all 0 outside it (3.4.2.1)
inline std::array<int64_t, 3> weights(const std::array<Place, 3> &v, const Place &p) {
  const int64_t sign = cross(v[0], v[1], v[2]) < 0 ? -1 : 1;
  std::array<int64_t, 3> out;
  for (unsigned i = 0; i < Triangle; i++) {
    auto &a = v[(i + 1) % Triangle], &b = v[(i + 2) % Triangle];
    const int64_t dx = sign * (b[0] - a[0]), dy = sign * (b[1] - a[1]);
    out[i] = sign * cross(a, b, p);
    if (out[i] < 0 || (!out[i] && !(dy < 0 || (!dy && dx > 0))))
      return {};
  }
  return out;
}
inline Place sample_place(unsigned x, unsigned y, const std::array<int, 2> &offset) {
  const int sub = grid / int(sample_grid);
  return {(left + int(x)) * grid + grid / 2 + offset[0] * sub, (top + int(y)) * grid + grid / 2 + offset[1] * sub};
}
// how far beside the line a sample of a triangle with a `farthest` point may be drawn or left out, in pixels: the
// tolerance's limit of a 256th, and what floats lose of a value as large as the farthest point's distance: 2^-22 of it
// in the corners' weights, the most add_far lets a triangle lose, and as much in Metal's interpolation
inline double unsure(double farthest) { return 1.0 / grid + std::ldexp(farthest, -21); }
// triangles whose third corner is `w` from the eye, with the target's last pixels well inside them. half of the lines
// pass a sample and half pass beside it by more than is unsure, by less than 2^-20 of the way to the farthest point
template <typename Random>
inline void
add_far(std::vector<Line> &out, const char *name, Random &random, unsigned count, float w) {
  const double size[] = {double(target_width), double(target_height)};
  const auto offsets = pattern(count);
  auto real = [&](double low, double high) { return low + (high - low) * double(random() % 65536) / 65536; };
  for (unsigned made = 0; made < 16;) {
    Line l{name, {}, {}, {}, {}};
    const auto place = sample_place(random() % width, random() % height, offsets[random() % count]);
    const std::array<double, 2> at = {double(place[0]) / grid, double(place[1]) / grid};
    // the depth plane cuts what is behind the eye, at a w of 1/16
    const double cut_w = w < 0 ? 1.0 / 16 : 0;
    for (unsigned i = 0; i < Triangle; i++) {
      auto &p = l.vertex[i].position;
      p[3] = i < 2 ? float(real(1, 8)) : w;
      for (unsigned axis = 0; axis < 2; axis++) {
        const double ndc = (at[axis] + real(-4000, 4000)) / size[axis] * 2 - 1;
        p[axis] = i < 2 ? float((axis ? -ndc : ndc) * p[3]) : float(real(-1, 1));
      }
      p[2] = cut_w ? float(p[3] - cut_w) : p[3] / 2;
    }
    // a corner's homogeneous barycentric's slopes and value over the window, each over w
    double det = 0;
    auto affine = [&](auto &&value) -> std::array<double, 3> {
      std::array<double, 3> sum{};
      for (unsigned i = 0; i < Triangle; i++) {
        auto &a = l.vertex[(i + 1) % Triangle].position, &b = l.vertex[(i + 2) % Triangle].position;
        const double row[] = {double(a[1]) * b[3] - double(a[3]) * b[1], double(a[3]) * b[0] - double(a[0]) * b[3],
                              double(a[0]) * b[1] - double(a[1]) * b[0]};
        // the same for every corner
        det = row[0] * l.vertex[i].position[0] + row[1] * l.vertex[i].position[1] + row[2] * l.vertex[i].position[3];
        for (unsigned k = 0; k < 3; k++)
          sum[k] += row[k] * value(i);
      }
      return {sum[0] / det * 2 / size[0], -sum[1] / det * 2 / size[1], (sum[2] - sum[0] + sum[1]) / det};
    };
    auto value_at = [](const std::array<double, 3> &plane, const std::array<double, 2> &p) {
      return plane[0] * p[0] + plane[1] * p[1] + plane[2];
    };
    // the corners before the plane that cuts the triangle, and where its edges cross it
    std::vector<std::array<double, 2>> points;
    for (unsigned i = 0; i < Triangle; i++) {
      auto &a = l.vertex[i].position, &b = l.vertex[(i + 1) % Triangle].position;
      auto add = [&](double t) {
        const double x = a[0] + t * (b[0] - a[0]), y = a[1] + t * (b[1] - a[1]), over = a[3] + t * (b[3] - a[3]);
        points.push_back({(x / over + 1) * size[0] / 2, (1 - y / over) * size[1] / 2});
      };
      if (a[3] >= cut_w)
        add(0);
      if ((a[3] >= cut_w) != (b[3] >= cut_w))
        add((cut_w - a[3]) / (double(b[3]) - a[3]));
    }
    double reach = 0;
    for (auto &p : points)
      reach = std::max(reach, std::hypot(p[0] - at[0], p[1] - at[1]));
    bool inside = true;
    for (unsigned i = 0; i < Triangle; i++) {
      auto edge = affine([&](unsigned k) { return double(k == i); });
      inside &= value_at(edge, at) / std::hypot(edge[0], edge[1]) > 32 + std::ldexp(reach, -20);
    }
    if (!inside)
      continue;
    const double angle = real(0, 6.28), way[] = {std::cos(angle), std::sin(angle)};
    double most = 0;
    for (auto &p : points)
      most = std::max(most, std::abs(way[0] * (p[0] - at[0]) + way[1] * (p[1] - at[1])));
    const double beside = made % 4 < 2 ? 0 : 1.5 * unsure(most), off = made % 2 ? -beside : beside;
    for (auto &v : l.vertex) {
      auto &p = v.position;
      v.distance[0] = float(way[0] * ((double(p[0]) + p[3]) * size[0] / 2 - at[0] * p[3]) +
                            way[1] * ((double(p[3]) - p[1]) * size[1] / 2 - at[1] * p[3]) + off * p[3]);
    }
    l.plane = affine([&](unsigned i) { return double(l.vertex[i].distance[0]); });
    l.farthest = most + std::abs(off);
    // no triangle whose corners' weights lose more than Metal's interpolation in floats: a cut one's are taken in clip
    // space, by differences of products that may nearly cancel
    double lost = 0;
    for (unsigned i = 0; i < Triangle; i++) {
      auto &a = l.vertex[(i + 1) % Triangle].position, &b = l.vertex[(i + 2) % Triangle].position;
      auto part = [&](unsigned j, unsigned k) { return std::abs(double(a[j]) * b[k]) + std::abs(double(a[k]) * b[j]); };
      for (auto &p : points)
        lost = std::max(lost, std::abs(l.vertex[i].distance[0] / det) *
                                  (part(1, 3) * std::abs(p[0] / size[0] * 2 - 1) +
                                   part(3, 0) * std::abs(1 - p[1] / size[1] * 2) + part(0, 1)));
    }
    if (std::ldexp(lost, -24) > std::ldexp(l.farthest, -22))
      continue;
    out.push_back(l);
    made++;
  }
}
inline std::vector<Line> lines(unsigned count) {
  std::vector<Line> out;
  std::mt19937 random(count);
  auto below = [&](int n) { return int(random() % unsigned(n)); };
  auto between = [&](int low, int high) { return low + below(high - low + 1); };
  const auto offsets = pattern(count);
  auto add = [&](const std::string &name, unsigned wanted, int most_scale, auto &&corners) {
    for (unsigned made = 0; made < wanted;) {
      Line l{name, {}, {}, {1, 1, 1}, {2, 2, 2}};
      const auto at = sample_place(below(width), below(height), offsets[below(count)]);
      corners(l, at);
      std::shuffle(l.corner.begin(), l.corner.end(), random);
      const int64_t area = std::abs(cross(l.corner[0], l.corner[1], l.corner[2]));
      const Place way = {between(-2, 2), between(-2, 2)};
      if (!area || (!way[0] && !way[1]) || weights(l.corner, at) == std::array<int64_t, 3>{})
        continue;
      int64_t largest = 1;
      for (unsigned i = 0; i < Triangle; i++) {
        l.distance[i] = way[0] * (l.corner[i][1] - at[1]) - way[1] * (l.corner[i][0] - at[0]);
        largest = std::max(largest, std::abs(l.distance[i]));
      }
      int scale = 0;
      while (scale < most_scale && largest << (scale + 1) < 1 << 22)
        scale++;
      // on the sample, beside it by what the distances resolve, and by a 256th of a pixel over the way's length
      const int64_t beside[] = {0, 0, -1, -between(2, 16), 1, -(int64_t(1) << scale), int64_t(1) << scale};
      const int64_t shift = beside[made % std::size(beside)];
      for (auto &d : l.distance)
        d = (d << scale) + shift;
      if (made % 2)
        for (auto &w : l.w)
          w = std::ldexp(1.0f, between(-1, 1) + (made % 4 == 3 ? 9 : 0));
      out.push_back(l);
      // and with the triangle's other side of the line left
      for (auto &d : l.distance)
        d = -d;
      out.push_back(l);
      made++;
    }
  };
  for (int size : {2, 4, 14})
    add("right triangle of " + std::to_string(size) + " pixels", 42, 22, [&](Line &l, const Place &) {
      const int64_t x = left + below(width - size + 1), y = top + below(height - size + 1);
      const bool right = below(2), low = below(2);
      l.corner = {{{x + right * size, y + low * size},
                   {x + !right * size, y + low * size},
                   {x + right * size, y + !low * size}}};
      for (auto &c : l.corner)
        c = {c[0] * grid, c[1] * grid};
    });
  add("thin triangle", 42, 22, [&](Line &l, const Place &at) {
    const int dx = between(-7, 7), dy = between(-7, 7);
    int part[] = {between(-16, -8), between(8, 16), between(-16, 16)};
    for (unsigned i = 0; i < Triangle; i++)
      l.corner[i] = {at[0] + dx * part[i] * grid / 16 + between(-32, 32),
                     at[1] + dy * part[i] * grid / 16 + between(-32, 32)};
    // an eighth of a pixel at least
    if (std::abs(double(cross(l.corner[0], l.corner[1], l.corner[2]))) < grid / 8 * 2.0 * grid * std::hypot(dx, dy))
      l.corner = {};
  });
  add("large triangle", 42, 0, [&](Line &l, const Place &at) {
    for (auto &c : l.corner)
      c = {at[0] + between(-1400 * grid, 1400 * grid), at[1] + between(-1400 * grid, 1400 * grid)};
  });
  // cut by the depth plane, for which the mesh stage weighs the distances otherwise
  add("triangle a depth plane cuts", 21, 22, [&](Line &l, const Place &) {
    l.corner = {{{left + 1, top + 1}, {left + 15, top + 1}, {left + 1, top + 15}}};
    for (auto &c : l.corner)
      c = {c[0] * grid, c[1] * grid};
    l.z = {-1, 3, 3};
  });
  add_far(out, "corner behind the eye", random, count, -5);
  add_far(out, "corner at a w of 1/1024", random, count, 1.0f / 1024);
  add_far(out, "corner at a w of 1/64", random, count, 1.0f / 64);
  return out;
}
inline std::vector<Vertex> vertices(const std::vector<Line> &lines) {
  std::vector<Vertex> out;
  for (size_t n = 0; n < lines.size(); n++)
    for (unsigned i = 0; i < Triangle; i++) {
      auto &l = lines[n];
      if (l.farthest) {
        out.push_back(l.vertex[i]);
        out.back().distance[1] = float(n);
        continue;
      }
      const float w = l.w[i];
      const double x = double(l.corner[i][0]) / grid, y = double(l.corner[i][1]) / grid;
      Vertex v{{float(x / target_width * 2 - 1) * w, float(1 - y / target_height * 2) * w, l.z[i] / 4.0f * w, w}, {}};
      v.distance[0] = float(l.distance[i]) * w;
      v.distance[1] = float(n);
      out.push_back(v);
    }
  return out;
}
inline void compare(const uint32_t *got, const std::vector<Line> &lines, unsigned count, const char *path) {
  const auto offsets = pattern(count);
  unsigned wrong = 0, on = 0;
  // the largest a sample came out from its side of the line, over the largest distance at the triangle's corners grown
  // by a pixel's square: how far outside one was drawn, and how far inside or on the line one was not
  double drawn = 0, dropped = 0, drawn_pixels = 0;
  // the same of the triangles with far points, over the way to the farthest and in pixels
  double far_drawn = 0, far_dropped = 0, far_pixels = 0;
  for (size_t n = 0; n < lines.size(); n++) {
    auto &l = lines[n];
    for (unsigned i = 0; l.farthest && i < width * height * count; i++) {
      const unsigned x = i / count % width, y = i / count / width, sid = i % count;
      const auto at = sample_place(x, y, offsets[sid]);
      const bool is = got[(n * height + y) * width + x] >> sid & 1;
      const double away = l.plane[0] * double(at[0]) / grid + l.plane[1] * double(at[1]) / grid + l.plane[2];
      if (is == (away >= 0))
        continue;
      (is ? far_drawn : far_dropped) = std::max(is ? far_drawn : far_dropped, std::abs(away) / l.farthest);
      far_pixels = std::max(far_pixels, std::abs(away));
      if (std::abs(away) > unsure(l.farthest) && wrong++ < 4)
        expect(false, "%s, %s %zu: sample %u of pixel %u,%u, %g pixels inside the clip distance's line, drawn %d", path,
               l.name.c_str(), n, sid, x, y, away, is);
    }
    if (l.farthest)
      continue;
    const double area = double(std::abs(cross(l.corner[0], l.corner[1], l.corner[2])));
    // the slopes of a value of the corners, a pixel's
    auto slopes = [&](auto &value) {
      const double signed_area = double(cross(l.corner[0], l.corner[1], l.corner[2]));
      std::array<double, 2> out{};
      for (unsigned i = 0; i < Triangle; i++) {
        auto &a = l.corner[(i + 1) % Triangle], &b = l.corner[(i + 2) % Triangle];
        out[0] -= double(value[i]) * double(b[1] - a[1]) / signed_area * grid;
        out[1] += double(value[i]) * double(b[0] - a[0]) / signed_area * grid;
      }
      return out;
    };
    const auto slope = slopes(l.distance), depth_slope = slopes(l.z);
    const double steep = std::hypot(slope[0], slope[1]), depth_steep = std::hypot(depth_slope[0], depth_slope[1]);
    double largest = 0;
    for (auto d : l.distance)
      largest = std::max(largest, std::abs(double(d)) + (std::abs(slope[0]) + std::abs(slope[1])) / 2);
    const bool cut = l.z[0] < 0 || l.z[1] < 0 || l.z[2] < 0;
    // what is drawn may lie this far outside, in pixels: some tolerance for Metal's interpolation, which is in floats,
    // but less than positions snap to (15.16). a triangle a depth plane cuts has more of it, to either side
    const double most = cut ? 1.0 / 16 : std::min(1.0 / grid, std::ldexp(largest / steep, -17));
    for (unsigned y = 0; y < height; y++)
      for (unsigned x = 0; x < width; x++) {
        const uint32_t bits = got[(n * height + y) * width + x];
        for (unsigned sid = 0; sid < count; sid++) {
          const auto at = sample_place(x, y, offsets[sid]);
          const auto weight = weights(l.corner, at);
          const bool inside = weight != std::array<int64_t, 3>{}, is = bits >> sid & 1;
          int64_t sum = 0;
          double depth = 0;
          for (unsigned i = 0; i < Triangle; i++) {
            sum += weight[i] * l.distance[i];
            depth += double(weight[i]) * l.z[i] / area;
          }
          const double away = double(sum) / area;
          if (inside && cut && (std::abs(depth) / depth_steep < 0.25 || std::abs(away) / steep < most))
            continue;
          const bool want = inside && depth >= 0 && sum >= 0;
          on += want && !sum;
          if (inside && depth >= 0 && is != want)
            (is ? drawn : dropped) = std::max(is ? drawn : dropped, std::abs(away) / largest);
          if (inside && depth >= 0 && is && !want)
            drawn_pixels = std::max(drawn_pixels, -away / steep);
          if (is == want || (is && inside && depth >= 0 && -away / steep <= most))
            continue;
          if (wrong++ < 4)
            expect(false, "%s, %s %zu: sample %u of pixel %u,%u, %g pixels inside the clip distance's line, drawn %d",
                   path, l.name.c_str(), n, sid, x, y, inside ? away / steep : 0.0, is);
        }
        expect(!(bits >> count), "%s, %s %zu: coverage %#x of %u samples", path, l.name.c_str(), n, bits, count);
      }
  }
  expect(on > 0, "no sample lies on a clip distance's line");
  printf("%s %ux: %zu triangles, %u samples on the line, %u wrong; drawn outside by 2^%.2f, dropped inside by 2^%.2f "
         "of the largest distance; drawn outside by %.2g pixels\n",
         path, count, lines.size(), on, wrong, std::log2(drawn), std::log2(dropped), drawn_pixels);
  printf("%s %ux, far points: drawn outside by 2^%.2f, dropped inside by 2^%.2f of the way there, at most %.2g px\n",
         path, count, std::log2(far_drawn), std::log2(far_dropped), far_pixels);
}
} // namespace clip_line
} // namespace raster_samples
