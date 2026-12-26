// the device's tessellation templates (air_tessellation.metal's tess_template), made once from the tessellator's own
// source, built for the host as tests/host/tessellator.cpp builds it
#include "mullion_tessellation_templates.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdio>
#include <utility>
#include <vector>
// first: it names Metal's address spaces away
#include "metal_stdlib"

namespace mullion::tessellation {
// of this file alone, as other files build it too
namespace {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-attributes" // Metal's own, which only its compiler knows
#include "air_tessellation.metal"
#pragma clang diagnostic pop
}

namespace {

// the place of point i of an edge that runs along ring k's side s, as the template keeps it
uint
point_code(const tri_patch &patch, int k, int s, int i) {
  // a side's last point is the next side's first, which the triangle's formulas place
  int m = k ? patch.n - 1 - 2 * k : patch.ring0[s];
  if (m <= 0)
    return uint(k);
  if (i == m) {
    s = (s + 1) % 3;
    i = 0;
  }
  return uint(k) | uint(s) << 8 | uint(i) << 16;
}

uint
morton(uint x, uint y) {
  uint key = 0;
  for (int bit = 0; bit < 16; bit++)
    key |= (x >> bit & 1) << (2 * bit) | (y >> bit & 1) << (2 * bit + 1);
  return key;
}

struct built {
  std::vector<uint32_t> meshlets, vertices, triangles; // meshlets' offsets relative to the vertices and triangles
};

// the triangles of a patch's rings but ring 0, or of one of two points a side, as its points' codes, in meshlets:
// false where a decoded point is not the tessellator's own
bool
build(const tri_patch &patch, built &out, int &meshlet_count) {
  std::vector<uint> codes;              // by the patch's number of each point, from the inside's first
  std::vector<std::array<int, 3>> tris; // as numbers
  int base = only_corners(patch) ? 0 : ring_number(patch, 3, 0);
  auto number_of = [&](int k, int s, const tess_edge &edge, int i) {
    int number = patch.number(k, s, i) - base;
    uint code = point_code(patch, k, s, i);
    float2 at = point(edge, i), decoded = point(patch.side(k, code >> 8 & 0xff), code >> 16);
    if (memcmp(&at, &decoded, sizeof(at)))
      return -1;
    if (codes.size() <= size_t(number))
      codes.resize(number + 1, ~0u);
    if (codes[number] != ~0u && codes[number] != code)
      return -1;
    codes[number] = code;
    return number;
  };
  // three points a side have one inside, and no triangle of its own
  if (patch.n == 3)
    codes = {point_code(patch, 1, 0, 0)};
  // every ring's sides, then the last frame: side 0's first point and side 1
  for (int f = only_corners(patch) ? 0 : 3; f < 3 * patch.rings() + patch.has_last(); f++) {
    int ring = f / 3, inner_s = patch.side_of(f % 3), outer_s = inner_s;
    bool last = ring == patch.rings();
    if (last)
      inner_s = 0, outer_s = 1;
    tess_frame frame = last ? patch.last_frame() : patch.frame(ring, f % 3);
    tess_zip zip = {frame.inner, frame.outer, 0, 0, 0};
    short inner = frame.inner.segments + 1;
    for (short3 t(0, 0, 0); zip.next(t, 0, inner);) {
      std::array<int, 3> numbers;
      for (int c = 0; c < 3; c++) {
        numbers[c] = t[c] < inner ? number_of(ring + !last, inner_s, frame.inner, t[c])
                                  : number_of(ring, outer_s, frame.outer, t[c] - inner);
        if (numbers[c] < 0)
          return false;
      }
      tris.push_back(numbers);
    }
  }
  // one meshlet has the points by their numbers, which ring 0's triangles name in a mesh of the whole patch
  if (codes.size() <= size_t(template_vertices)) {
    out.meshlets.insert(out.meshlets.end(), {uint32_t(out.vertices.size()), uint32_t(codes.size() | tris.size() << 16),
                                             uint32_t(out.triangles.size()), 0});
    out.vertices.insert(out.vertices.end(), codes.begin(), codes.end());
    for (auto &t : tris)
      out.triangles.push_back(uint(t[0]) | uint(t[1]) << 8 | uint(t[2]) << 16);
    meshlet_count = 1;
    return true;
  }
  // near triangles first, by where their corners are, so that a meshlet's share their points
  std::vector<std::pair<uint, size_t>> order;
  for (size_t t = 0; t < tris.size(); t++) {
    uint x = 0, y = 0;
    for (int number : tris[t]) {
      uint code = codes[number];
      float2 at = point(patch.side(code & 0xff, code >> 8 & 0xff), code >> 16);
      x += uint(at.x * 1024);
      y += uint(at.y * 1024);
    }
    order.push_back({morton(x / 3, y / 3), t});
  }
  std::stable_sort(order.begin(), order.end(), [](auto &a, auto &b) { return a.first < b.first; });
  std::vector<int> local(codes.size(), -1);
  std::vector<int> used;
  uint32_t first_vertex = out.vertices.size(), first_triangle = out.triangles.size();
  meshlet_count = 0;
  auto close = [&] {
    if (out.triangles.size() == first_triangle)
      return;
    uint32_t vertices = out.vertices.size() - first_vertex, triangles = out.triangles.size() - first_triangle;
    out.meshlets.insert(out.meshlets.end(), {first_vertex, vertices | triangles << 16, first_triangle, 0});
    meshlet_count++;
    for (int number : used)
      local[number] = -1;
    used.clear();
    first_vertex = out.vertices.size();
    first_triangle = out.triangles.size();
  };
  for (auto [key, t] : order) {
    int added = 0;
    for (int number : tris[t])
      added += local[number] < 0;
    if (out.triangles.size() - first_triangle + 1 > uint32_t(template_primitives) ||
        out.vertices.size() - first_vertex + added > uint32_t(template_vertices))
      close();
    uint word = 0;
    for (int c = 0; c < 3; c++) {
      int number = tris[t][c];
      if (local[number] < 0) {
        local[number] = out.vertices.size() - first_vertex;
        used.push_back(number);
        out.vertices.push_back(codes[number]);
      }
      word |= uint(local[number]) << (8 * c);
    }
    out.triangles.push_back(word);
  }
  close();
  return true;
}

// how the edges of ring 0's frames join (ring_step), each frame once for its edges' segments
void
build_steps(std::vector<uint32_t> &words) {
  std::array<std::array<bool, 65>, 63> made = {};
  for (int inside = 1; inside <= 64; inside++)
    for (int edge = 1; edge <= 64; edge++) {
      tri_patch patch;
      if (!make_patch(patch, partitioning::integer, inside, edge, edge, edge) || only_corners(patch))
        continue;
      tess_frame frame = patch.frame(0, 0);
      tess_zip zip = {frame.inner, frame.outer, 0, 0, 0};
      int inner = frame.inner.segments, outer = frame.outer.segments, steps = 0, t = 0;
      if (std::exchange(made[inner][outer], true))
        continue;
      uint32_t *at = &words[template_steps + (inner * 65 + outer) * template_step_words];
      for (short3 triangle(0, 0, 0); zip.next(triangle, 0, inner + 1); t++) {
        if (!(t & 15))
          at[t >> 4] = steps << 16;
        if (triangle[0] <= inner) {
          at[t >> 4] |= 1u << (t & 15);
          steps++;
        }
      }
    }
}

std::vector<uint32_t>
make() {
  built parts;
  std::vector<uint32_t> header(template_meshlets, 0);
  header[0] = template_version;
  for (int n = 2; n <= template_most_points; n++) {
    // factors all whole: the template of every inside of that many points
    float f = float(n - 1);
    int first = parts.meshlets.size() / 4, count = 0;
    tri_patch patch;
    if (!make_patch(patch, partitioning::integer, f, f, f, f) || patch.n != n || !build(patch, parts, count)) {
      // its meshlets so far are left unnamed
      fprintf(stderr, "mullion: no tessellation template of %d points a side\n", n);
      continue;
    }
    header[2 * n] = first;
    header[2 * n + 1] = count;
  }
  build_steps(header);
  // the meshlets' offsets, from the buffer's start
  uint32_t vertices = template_meshlets + parts.meshlets.size(), triangles = vertices + parts.vertices.size();
  for (size_t m = 0; m < parts.meshlets.size(); m += 4) {
    parts.meshlets[m] += vertices;
    parts.meshlets[m + 2] += triangles;
  }
  std::vector<uint32_t> words = std::move(header);
  words.insert(words.end(), parts.meshlets.begin(), parts.meshlets.end());
  words.insert(words.end(), parts.vertices.begin(), parts.vertices.end());
  words.insert(words.end(), parts.triangles.begin(), parts.triangles.end());
  return words;
}

} // namespace

} // namespace mullion::tessellation

namespace mullion {

const std::vector<uint32_t> &
TessellationTemplates() {
  static const std::vector<uint32_t> words = tessellation::make();
  return words;
}

} // namespace mullion
