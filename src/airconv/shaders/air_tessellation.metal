#include <metal_stdlib>

using namespace metal;

// the fixed function tessellator. its points are those of Direct3D's reference tessellator, which D3D11.3 11.7.1
// names as the tessellator's definition: every coordinate is 16.16 fixed point, placed by one factor's partition of
// [0, 1], so a point is the same bits whichever edge reaches it.
//
// the hull stage cuts a patch into rings and writes workloads, each a mesh threadgroup's work: one or two frames, a
// frame being a side of a ring (its outer edge) and the same side of the next ring in (its inner edge), which the
// mesh stage fills with triangles, joined as the reference joins them (11.7.6). an isoline patch's workloads hold two
// lines instead.

enum class partitioning {
  integer,
  pow2,
  fractional_odd,
  fractional_even,
};

using fxp = uint;

constexpr constant fxp fxp_one = 0x10000;
constexpr constant fxp fxp_half = 0x8000;
constexpr constant fxp fxp_third = 0x5555;
constexpr constant fxp fxp_two_thirds = 0xaaaa;

// a factor the tessellator takes, and whether it cuts into an odd number of segments
struct tess_factor {
  fxp value;
  bool odd;
};

// whether a factor is above a positive bound: compared as bits, false for a NaN whatever the compiler assumes of
// floats
bool
above(float factor, float bound) {
  return as_type<uint>(factor) - as_type<uint>(bound) - 1 < 0x7f800000u - as_type<uint>(bound);
}

// a hull shader's factor culls its patch unless it is above zero
bool
culls(float factor) {
  return !above(factor, 0);
}

// in its partitioning's range, and whole when the partitioning is (D3D11.3 11.7.11). pow2 is integer here: rounding
// to a power of two is the hull shader's work (11.7.7.1)
tess_factor
take(float factor, partitioning p, float lower) {
  bool whole = p == partitioning::integer || p == partitioning::pow2;
  float upper = p == partitioning::fractional_odd ? 63 : 64;
  // a NaN becomes the lower bound
  factor = !above(factor, lower) ? lower : above(factor, upper) ? upper : factor;
  if (whole)
    factor = ceil(factor);
  fxp value = rint(factor * 65536.0f);
  return {value, whole ? bool(value >> 16 & 1) : p == partitioning::fractional_odd};
}

float
lowest(partitioning p) {
  return p == partitioning::fractional_even ? 2 : 1;
}

// one factor's partition of [0, 1]
struct tess_partition {
  fxp inv_floor, inv_ceil; // a segment's length at the whole factors around this one
  fxp fraction;            // how far the factor is from the lower to the upper
  int half_points;         // the points before the middle
  int split;               // the lower factor's point that is splitting in two
  int points;
};

fxp
ceil(fxp x) {
  return (x + 0xffff) & ~0xffffu;
}

int
without_top_bit(int x) {
  return x > 0 ? x & ~(0x40000000 >> (clz(x) - 1)) : 0;
}

// n / d below 2^24, as a float quotient and the one step it may be off by: a GPU divides integers in a long sequence,
// which every point paid twice
uint
divide(uint n, uint d) {
  uint q = uint(float(n) / float(d));
  return q - (q * d > n) + ((q + 1) * d <= n);
}

tess_partition
partition_of(fxp factor, bool odd) {
  tess_partition p;
  fxp halved = (factor + 1) / 2;
  // a factor of 1 without odd parity is cut as 2
  if (odd || halved == fxp_half)
    halved += fxp_half;
  fxp lower = halved & ~0xffffu, upper = ceil(halved);
  p.fraction = halved - lower;
  p.half_points = upper >> 16;
  p.split = lower == upper ? p.half_points + 1
            : odd ? (lower == fxp_one ? 0 : (without_top_bit((lower >> 16) - 1) << 1) + 1)
                  : (without_top_bit(lower >> 16) << 1) + 1;
  int floor_segments = (lower >> 15) - odd, ceil_segments = (upper >> 15) - odd;
  p.inv_floor = divide(fxp_one + floor_segments / 2, floor_segments);
  p.inv_ceil = divide(fxp_one + ceil_segments / 2, ceil_segments);
  p.points = odd ? ceil(fxp_half + (factor + 1) / 2) >> 15 : (ceil((factor + 1) / 2) >> 15) + 1;
  return p;
}

// where a partition's point is
fxp
place(tess_partition p, bool odd, int point) {
  bool flip = point >= p.half_points;
  if (flip)
    point = (p.half_points << 1) - point - odd;
  if (point == p.half_points)
    return fxp_half;
  int on_floor = point - (point > p.split);
  fxp location = (on_floor * p.inv_floor * (fxp_one - p.fraction) + point * p.inv_ceil * p.fraction + fxp_half) >> 16;
  return flip ? fxp_one - location : location;
}

fxp
place(tess_factor factor, int point) {
  return place(partition_of(factor.value, factor.odd), factor.odd, point);
}

int
points(tess_factor factor) {
  return partition_of(factor.value, factor.odd).points;
}

// how an edge's points lie in the domain, from their place along the edge and the coordinate the edge keeps
enum edge_kind : uchar {
  quad_u,     // (place, kept)
  quad_v,     // (kept, place)
  tri_0,      // a triangle's sides, by the edge they are parallel to: u = 0,
  tri_1,      // v = 0,
  tri_2,      // w = 0
  tri_center, // the one point in the middle of a triangle
  edge_kind_mask = 7,
  edge_odd = 8,      // its factor's parity
  edge_reverse = 16, // its points go down its factor's partition
  // of a frame's inner edge, how the frame's triangles join its edges (tess_zip). without these, as a ring's side
  // between two rings of the inside factor
  stitch_transition = 32, // the patch's outermost ring, whose edges have two factors
  stitch_strip = 64,      // the two middle rows of a quad patch whose shorter axis has an even count of points
  stitch_turned = 128,    // of a strip: its middle quad is cut the other way
  // of a workload's last edge: it is no workload but the record of a patch a template draws (tess_record)
  template_edge = 7,
};

// a run of points along one side of a ring
struct tess_edge {
  fxp factor;    // the factor whose partition places the points
  fxp kept;      // the coordinate that is the same for all of them
  uchar first;   // the first point's index on the partition
  char segments; // its points less one, or -1 for no edge
  char owned;    // how many of them, from the first, the workload outputs when the tessellator outputs points
  uchar kind;
};

constexpr constant tess_edge no_edge = {0, 0, 0, -1, 0, 0};

struct tess_workload {
  // a frame's inner edge, then its outer edge; then the second frame's
  tess_edge edge[4];
  int patch_index;
};

tess_edge
run(uchar kind, tess_factor factor, int start, int end, bool reverse, fxp kept, int owned = 0) {
  return {factor.value,
          kept,
          uchar(reverse ? end : start),
          char(end - start),
          char(owned),
          uchar(kind | (factor.odd ? edge_odd : 0) | (reverse ? edge_reverse : 0))};
}

struct tess_frame {
  tess_edge inner, outer;
};

constexpr constant tess_frame no_frame = {no_edge, no_edge};

// where a patch writes its workloads: the payload's room for its threadgroup's, and the place of the patch's next
// one, which counts them. the patches' workloads follow each other in the patches' order, so a patch starts where
// those before it end: it is counted first, with no room, and written once every patch of the threadgroup is counted.
//
// or a mesh threadgroup takes a group of the patch's workloads, one after another, as many as have together no more
// vertices than `group_limit`'s lower 16 bits and no more primitives than its upper 16 bits (0: each takes its own
// threadgroup, and there are no groups); a workload has no more primitives than vertices of its own. the patch then
// writes its workloads in a room of its own, at once, and each group as the place of its first workload and, in the
// upper 16 bits, the end of its last
struct tess_output {
  object_data tess_workload *workloads;
  // the place of the patch's next workload; with groups, then the next group's, the vertices of the group being
  // filled (0 before the patch's first), the group's first workload, and the most primitives the group has
  thread int *next;
  int capacity;
  int patch_index;
  object_data int *groups;
  int group_limit;
};

// a frame's vertices: its edges' points
int
vertices(tess_frame frame) {
  return frame.inner.segments + 1 + frame.outer.segments + 1;
}

// whether two edges have the same points: an edge's points are a function of these (point)
bool
same_points(tess_edge a, tess_edge b) {
  uchar placing = edge_kind_mask | edge_odd | edge_reverse;
  return a.segments >= 0 && a.factor == b.factor && a.kept == b.kept && a.first == b.first &&
         a.segments == b.segments && (a.kind & placing) == (b.kind & placing);
}

// the edges of a workload that are an edge of the one before it, as a group lays a side's workloads out: its first
// frame's outer edge, ring i + 1's, is the inner edge of the one before's first; its second frame's inner edge, ring
// j's, the outer edge of the one before's second. a bit each, for edges 1 and 2. patches share none
int
shared_edges(tess_workload before, tess_workload workload) {
  if (before.patch_index != workload.patch_index)
    return 0;
  return (same_points(before.edge[0], workload.edge[1]) ? 2 : 0) | (same_points(before.edge[3], workload.edge[2]) ? 4 : 0);
}

int
shared_vertices(tess_workload before, tess_workload workload) {
  int shared = shared_edges(before, workload);
  return (shared & 2 ? workload.edge[1].segments + 1 : 0) + (shared & 4 ? workload.edge[2].segments + 1 : 0);
}

// the payload has room for the most workloads its patches can have (get_max_potential_workload_count): one past it
// is not written
void
emit(tess_output out, tess_frame a, tess_frame b) {
  int index = out.next[0]++;
  tess_workload workload = {{a.inner, a.outer, b.inner, b.outer}, out.patch_index};
  if (index < out.capacity)
    out.workloads[index] = workload;
  if (!out.group_limit)
    return;
  int added = vertices(a) + vertices(b);
  // a workload after another of its group takes the points it shares with it from it (place_edges)
  int shared = 0;
  if (out.next[2] && index - 1 < out.capacity) {
    tess_workload before = out.workloads[index - 1];
    shared = shared_vertices(before, workload);
  }
  // a group has fewer workloads than a SIMD group has lanes: one each, and one past them (get_group_layout)
  if (out.next[2] && out.next[2] + added - shared <= (out.group_limit & 0xffff) &&
      out.next[4] + added <= out.group_limit >> 16 && index - out.next[3] < 31) {
    out.next[2] += added - shared;
    out.next[4] += added;
  } else {
    out.next[1]++;
    out.next[2] = added;
    out.next[3] = index;
    out.next[4] = added;
  }
  if (index < out.capacity)
    out.groups[out.next[1] - 1] = out.next[3] | (index + 1) << 16;
}

// a workload is one frame, or two that are small together: ring i's and ring (rings - 1 - i)'s, counting the rings
// of the patch's longer axis, which keeps a workload's points near twice the longest edge's. the frame inside the last
// ring, if the patch has one, takes a free place among the middle ring's workloads, or its own.
//
// with groups, one side's workloads come one after another, ring by ring, then the next side's: a workload then
// shares two edges with the one before it (shared_vertices). a patch's primitives may come in any order (D3D11.3
// 11.7.9)
template <typename Patch>
void
emit_workloads(Patch patch, tess_output out) {
  bool last = patch.has_last();
  int rings = patch.rings(), long_rings = patch.long_rings();
  if (out.group_limit) {
    for (int t = 0; t < Patch::sides; t++)
      for (int i = 0, j = long_rings - 1; i < rings && i < j; i++, j--)
        emit(out, patch.frame(i, t), j < rings ? patch.frame(j, t) : no_frame);
  } else {
    for (int i = 0, j = long_rings - 1; i < rings && i < j; i++, j--)
      for (int t = 0; t < Patch::sides; t++)
        emit(out, patch.frame(i, t), j < rings ? patch.frame(j, t) : no_frame);
  }
  // the middle ring, where the rings of the longer axis meet
  int i = (long_rings - 1) / 2;
  if ((long_rings & 1) && i < rings)
    for (int t = 0; t < Patch::sides; t += 2) {
      bool free = t + 1 == Patch::sides;
      emit(out, patch.frame(i, t), !free ? patch.frame(i, t + 1) : last ? patch.last_frame() : no_frame);
      last = last && !free;
    }
  if (last)
    emit(out, patch.last_frame(), no_frame);
}

// where an edge's point i is in the domain
float2 point(tess_edge edge, int i);

// where a frame's inner and outer edges run: the ring and side of each (inner_k, inner_s, outer_k, outer_s), by which
// a patch numbers their points (number). an edge whose points run against its side's has side -1 - s
struct tess_along {
  int inner_k, inner_s, outer_k, outer_s;
};

// ring 0's point i of side s, numbered around the ring from side 0's first point: a side's last point is the next
// side's first. side `sides` gives the ring's count
template <typename Patch>
int
ring_number(Patch patch, int s, int i) {
  int at = i, around = 0;
  for (int t = 0; t < Patch::sides; t++) {
    at += t < s ? patch.ring0[t] : 0;
    around += patch.ring0[t];
  }
  return s == Patch::sides ? around : at < around ? at : at - around;
}

struct quad_patch {
  enum { sides = 4 };
  // the factors of the edges u = 0, v = 0, u = 1, v = 1, and of the inside along u and v
  tess_factor out[4], in[2];
  // the inside factors' points, and the segments of ring 0's sides, their edges' factors'
  int n[2];
  int ring0[4];

  // ring k's side s, around the patch from its edge s
  tess_edge side(int k, int s) const {
    bool reverse = s == 0 || s == 3;
    if (k == 0)
      return run(s & 1 ? quad_u : quad_v, out[s], 0, ring0[s], reverse, s >= 2 ? fxp_one : 0);
    int axis = s & 1 ? 0 : 1, other = 1 - axis;
    return run(axis ? quad_v : quad_u, in[axis], k, n[axis] - 1 - k, reverse, place(in[other], s < 2 ? k : n[other] - 1 - k));
  }
  int shorter() const { return min(n[0], n[1]); }
  int rings() const { return (shorter() - 1) >> 1; }
  int long_rings() const { return (max(n[0], n[1]) - 1) >> 1; }
  int side_of(int t) const { return 3 - t; }
  tess_frame frame(int ring, int t) const {
    int s = side_of(t);
    tess_frame f = {side(ring + 1, s), side(ring, s)};
    f.outer.owned = f.outer.segments;
    // with an odd count of points the middle is a row of them: the inner edge of the sides along it
    if ((shorter() & 1) && ring + 1 == rings() && s == (n[0] >= n[1] ? 1 : 2))
      f.inner.owned = f.inner.segments + 1;
    if (ring == 0)
      f.inner.kind |= stitch_transition;
    return f;
  }
  // with an even count the last ring is two rows, which are a frame
  bool has_last() const { return !(shorter() & 1); }
  tess_frame last_frame() const {
    int k = shorter() / 2 - 1;
    // the reference's rows: along u when that axis has more points, cut alike; along v otherwise, the middle quad
    // the other way when that axis has an even count too
    bool along_u = n[0] > n[1];
    tess_frame f = along_u ? tess_frame{side(k, 3), side(k, 1)} : tess_frame{side(k, 2), side(k, 0)};
    // the far row, turned to run with the near one
    f.inner.first += f.inner.kind & edge_reverse ? -f.inner.segments : f.inner.segments;
    f.inner.kind ^= edge_reverse;
    f.inner.kind |= stitch_strip | (!along_u && !(n[1] & 1) ? stitch_turned : 0);
    f.inner.owned = f.inner.segments + 1;
    f.outer.owned = f.outer.segments + 1;
    return f;
  }
  // where the last frame's edges run (tess_along): the far row turned against its side
  tess_along last_along() const {
    int k = shorter() / 2 - 1;
    return n[0] > n[1] ? tess_along{k, -1 - 3, k, 1} : tess_along{k, -1 - 2, k, 0};
  }
  // the patch's points, numbered: ring 0's around it (ring_number), then the inside's by the inside factors' grid,
  // row by row, which numbers the middle row of an odd count once
  int number(int k, int s, int i) const {
    if (!k)
      return ring_number(*this, s, i);
    int a = s == 0 ? k : s == 1 ? k + i : s == 2 ? n[0] - 1 - k : n[0] - 1 - k - i;
    int b = s == 0 ? n[1] - 1 - k - i : s == 1 ? k : s == 2 ? k + i : n[1] - 1 - k;
    return ring_number(*this, sides, 0) + (a - 1) + (b - 1) * (n[0] - 2);
  }
};

struct tri_patch {
  enum { sides = 3 };
  // the factors of the edges u = 0, v = 0, w = 0, and of the inside
  tess_factor out[3], in;
  int n;
  // the segments of ring 0's sides, their edges' factors'
  int ring0[3];

  fxp kept(int k) const { return (place(in, k) * fxp_two_thirds + fxp_half) >> 16; }
  tess_edge side(int k, int s) const {
    if (k == 0)
      return run(tri_0 + s, out[s], 0, ring0[s], s != 1, 0);
    if (2 * k == n - 1)
      return run(tri_center, in, 0, 0, false, 0);
    return run(tri_0 + s, in, k, n - 1 - k, s != 1, kept(k));
  }
  int rings() const { return (n - 1) >> 1; }
  int long_rings() const { return rings(); }
  int side_of(int t) const { return (t + 1) % 3; }
  tess_frame frame(int ring, int t) const {
    int s = side_of(t);
    tess_frame f = {side(ring + 1, s), side(ring, s)};
    f.outer.owned = f.outer.segments;
    if ((n & 1) && ring + 1 == rings() && t == 0)
      f.inner.owned = 1;
    if (ring == 0)
      f.inner.kind |= stitch_transition;
    return f;
  }
  // with an even count the last ring is one triangle: a side, and the last point of the next
  bool has_last() const { return !(n & 1); }
  tess_frame last_frame() const {
    int k = n / 2 - 1;
    return {run(tri_2, in, k, k, true, kept(k), 1), run(tri_1, in, k, k + 1, false, kept(k), 2)};
  }
  // its point is side 0's first, its edge's side 1's two
  tess_along last_along() const { return {n / 2 - 1, 0, n / 2 - 1, 1}; }
  // ring 0's points around it (ring_number), then the inside's ring by ring, 3 (n - 1 - 2k) points each, then the
  // center one
  int number(int k, int s, int i) const {
    if (!k)
      return ring_number(*this, s, i);
    int m = n - 1 - 2 * k, base = ring_number(*this, sides, 0) + 3 * (k - 1) * (n - 1 - k), along = s * m + i;
    return m ? base + (along < 3 * m ? along : along - 3 * m) : base;
  }
};

bool make_patch(thread quad_patch &patch, partitioning p, float in0, float in1, float out0, float out1, float out2, float out3);
bool make_patch(thread tri_patch &patch, partitioning p, float in, float out0, float out1, float out2);

// a patch's frames, every ring's sides then the last frame, and where frame f's edges run
template <typename Patch>
int
frame_count(Patch patch) {
  return patch.rings() * Patch::sides + patch.has_last();
}

template <typename Patch>
tess_frame
nth_frame(Patch patch, int f, thread tess_along &along) {
  int ring = f / Patch::sides, t = f % Patch::sides;
  if (ring < patch.rings()) {
    int s = patch.side_of(t);
    along = {ring + 1, s, ring, s};
    return patch.frame(ring, t);
  }
  along = patch.last_along();
  return patch.last_frame();
}

// the number of an edge's point i
template <typename Patch>
int
edge_number(Patch patch, int k, int s, tess_edge edge, int i) {
  return s < 0 ? patch.number(k, -1 - s, edge.segments - i) : patch.number(k, s, i);
}

// tessellation templates: a patch whose factors all have the same points (and so the same parity) is tessellated
// alike whatever their fractions, which only place its points. such a patch of `n` points a side (2 to
// template_most_points) is drawn from the template of its domain and `n`, which the device makes once
// (mullion_tessellation_templates.cpp): meshlets of at most template_vertices vertices and template_primitives
// triangles, each vertex the place of a point (a quad's grid coordinates a | b << 8, a triangle's ring, side and
// place on the side k | s << 8 | i << 16), each triangle its corners as the meshlet's vertices, clockwise, a byte each.
// a patch whose edges' factors differ from its inside's is drawn from the interior template of its inside's points
// (a quad's two inside factors the same points): its rings but ring 0, which depend on the inside factor alone, while
// ring 0's frames, which join the edges to it, are workloads (emit_template).
// the buffer is words: the version, the count of templates, then for each kind (whole, interior), domain (triangle,
// quad) and n the first meshlet and the meshlets, then each meshlet's first vertex, its vertices | its triangles << 16,
// its first triangle and a word unused, then the vertices and triangles they name
constant constexpr int template_version = 2;
constant constexpr int template_most_points = 65;
constant constexpr int template_count = 4 * (template_most_points + 1);
// the fewest points a side of an inside an interior template draws
constant constexpr int template_least_interior = 7;
constant constexpr int template_meshlets = 2 + 2 * template_count;
constant constexpr int template_vertices = 128;
constant constexpr int template_primitives = 256;

struct tess_template {
  int first, count;
};

tess_template
template_of(device const uint *templates, bool quad, int n, bool interior = false) {
  if (!templates || n < 2 || n > template_most_points)
    return {0, 0};
  int at = 2 + 2 * ((int(interior) * 2 + int(quad)) * (template_most_points + 1) + n);
  return {int(templates[at]), int(templates[at + 1])};
}

struct tess_meshlet {
  uint vertices, vertex_count, triangles, triangle_count;
};

tess_meshlet
meshlet_of(device const uint *templates, int index) {
  device const uint *at = templates + template_meshlets + 4 * index;
  return {at[0], at[1] & 0xffff, at[2], at[1] >> 16};
}

// the points of each side of a patch that a template draws, or 0
int
template_points(quad_patch patch) {
  int n = patch.n[0];
  bool odd = patch.in[0].odd, same = patch.n[1] == n && patch.in[1].odd == odd;
  for (int s = 0; s < 4; s++)
    same = same && patch.ring0[s] == n - 1 && patch.out[s].odd == odd;
  return same ? n : 0;
}

int
template_points(tri_patch patch) {
  int n = patch.n;
  bool same = true;
  for (int s = 0; s < 3; s++)
    same = same && patch.ring0[s] == n - 1 && patch.out[s].odd == patch.in.odd;
  return same ? n : 0;
}

// the inside's points of a patch an interior template may draw, or 0
int
inside_points(quad_patch patch) {
  return patch.n[0] == patch.n[1] && patch.in[0].odd == patch.in[1].odd ? patch.n[0] : 0;
}

int
inside_points(tri_patch patch) {
  return patch.n;
}

// what a template's patch keeps in the payload, in the place of its first workload: its factors, which place its
// points, and its points a side. the patch's group entries are its meshlets, `m | 0xffff << 16` for meshlet m, so
// that a group's first and end (first workload and end, from the patch's room) tell the meshlet and the room
struct tess_record {
  fxp factor[6]; // a quad's edges' and inside's, a triangle's edges' then its inside's in factor[4]
  uchar odd;     // a bit for each factor's parity
  uchar quad;
  uchar n;
  uchar interior; // drawn from the interior template of its inside's points (tess_template)
  int unused2[4];
  uchar unused3[3];
  uchar kind; // template_edge, where a workload has its last edge's
  int patch_index;
};

tess_record
record_of(quad_patch patch, int patch_index) {
  tess_record r = {};
  for (int i = 0; i < 4; i++) {
    r.factor[i] = patch.out[i].value;
    r.odd |= patch.out[i].odd << i;
  }
  for (int i = 0; i < 2; i++) {
    r.factor[4 + i] = patch.in[i].value;
    r.odd |= patch.in[i].odd << (4 + i);
  }
  r.quad = 1;
  r.n = patch.n[0];
  r.kind = template_edge;
  r.patch_index = patch_index;
  return r;
}

tess_record
record_of(tri_patch patch, int patch_index) {
  tess_record r = {};
  for (int i = 0; i < 3; i++) {
    r.factor[i] = patch.out[i].value;
    r.odd |= patch.out[i].odd << i;
  }
  r.factor[4] = patch.in.value;
  r.odd |= patch.in.odd << 4;
  r.quad = 0;
  r.n = patch.n;
  r.kind = template_edge;
  r.patch_index = patch_index;
  return r;
}

quad_patch
quad_of(tess_record r) {
  quad_patch patch;
  for (int i = 0; i < 4; i++) {
    patch.out[i] = {r.factor[i], bool(r.odd >> i & 1)};
    patch.ring0[i] = r.n - 1;
  }
  for (int i = 0; i < 2; i++) {
    patch.in[i] = {r.factor[4 + i], bool(r.odd >> (4 + i) & 1)};
    patch.n[i] = r.n;
  }
  return patch;
}

tri_patch
tri_of(tess_record r) {
  tri_patch patch;
  for (int i = 0; i < 3; i++) {
    patch.out[i] = {r.factor[i], bool(r.odd >> i & 1)};
    patch.ring0[i] = r.n - 1;
  }
  patch.in = {r.factor[4], bool(r.odd >> 4 & 1)};
  patch.n = r.n;
  return patch;
}

// where a template's vertex is: a quad's grid point (a, b), on ring 0 placed by the factor of its edge (u = 0, v = 0,
// u = 1, v = 1), inside by the inside factors (quad_patch::number); a triangle's point i of ring k's side s
float2
template_point(quad_patch patch, uint code) {
  int a = code & 0xff, b = code >> 8 & 0xff, last = patch.n[0] - 1;
  uint2 uv = a == 0      ? uint2(0, place(patch.out[0], b))
             : b == 0    ? uint2(place(patch.out[1], a), 0)
             : a == last ? uint2(fxp_one, place(patch.out[2], b))
             : b == last ? uint2(place(patch.out[3], a), fxp_one)
                         : uint2(place(patch.in[0], a), place(patch.in[1], b));
  return float2(uv) / 65536.0f;
}

float2
template_point(tri_patch patch, uint code) {
  return point(patch.side(code & 0xff, code >> 8 & 0xff), code >> 16);
}

// with groups and templates (`out.group_limit`'s bit 31, for a pipeline whose tessellator outputs triangles), a
// patch a template draws is its record and its meshlets' groups
//
// a patch drawn from an interior template keeps its record in the place of its first workload too, then ring 0's
// frames, a workload each, which group as emit groups them, then the meshlets' groups
template <typename Patch>
bool
emit_template(Patch patch, tess_output out, device const uint *templates) {
  if (!(out.group_limit & int(0x80000000u)))
    return false;
  out.group_limit &= 0x7fffffff;
  bool quad = Patch::sides == 4;
  tess_template t = template_of(templates, quad, template_points(patch));
  bool interior = !t.count;
  int frames = interior ? Patch::sides : 0;
  if (interior)
    t = template_of(templates, quad, inside_points(patch), true);
  if (!t.count || t.count > out.capacity || 1 + frames > out.capacity)
    return false;
  tess_record record = record_of(patch, out.patch_index);
  record.interior = interior;
  ((object_data tess_record *)out.workloads)[0] = record;
  out.next[0] = 1;
  // the one group of a template of one meshlet may take other patches' too (merge_patches)
  if (!interior) {
    tess_meshlet meshlet = meshlet_of(templates, t.first);
    out.next[2] = meshlet.vertex_count;
    out.next[4] = meshlet.triangle_count;
  }
  for (int f = 0; f < frames; f++)
    emit(out, patch.frame(0, f), no_frame);
  for (int m = 0; m < t.count; m++) {
    // a meshlet's group names a workload's place, whose patch is the patch (get_domain_patch_index)
    if (m >= 1 + frames)
      out.workloads[m].patch_index = out.patch_index;
    out.groups[out.next[1]++] = m | 0xffff << 16;
  }
  out.next[0] = max(out.next[0], t.count);
  return true;
}

// a group of a template's meshlet (emit_template): the patch's record and the meshlet
bool
is_template(int first, int end) {
  return end - first > 0x8000;
}

// the record at workload `w`'s place, and its template's meshlet m
tess_meshlet
record_meshlet(int w, int m, object_data int *data, device const uint *templates, thread tess_record &record) {
  record = ((object_data tess_record *)data)[w];
  return meshlet_of(templates, template_of(templates, record.quad, record.n, record.interior).first + m);
}

tess_meshlet
template_meshlet(int first, int end, object_data int *data, device const uint *templates, thread tess_record &record) {
  int room = end - 0xffff;
  return record_meshlet(room, first - room, data, templates, record);
}

// whether a group's workload is the record of a patch that is one meshlet (merge_patches)
bool
is_record(object_data tess_workload &workload, device const uint *templates) {
  return templates && (workload.edge[3].kind & edge_kind_mask) == template_edge;
}

// where a meshlet's vertex is
float2
meshlet_point(tess_record record, tess_meshlet meshlet, int i, device const uint *templates) {
  uint code = templates[meshlet.vertices + i];
  return record.quad ? template_point(quad_of(record), code) : template_point(tri_of(record), code);
}

// patches that follow each other and are one group each share a mesh threadgroup, as many as have together no more
// vertices and primitives than `limit` packs: a mesh threadgroup is a whole SIMD group, which a patch of a small factor
// leaves mostly idle. the workloads of a patch that joins move behind those of the group's first patch, which ends
// before the joining patch's own room, as no patch has more than its room.
//
// `counts` has four of each patch, once every patch has its groups: its groups and workloads, and the vertices and most
// primitives of its last group. `before` gets the groups before each patch, for one that joined or has none those that
// follow it, so a group's patch is the last whose `before` it reaches
[[maybe_unused]] int merge_patches(
    threadgroup int *counts, object_data int *data, object_data int *groups, object_data int *before, int patches,
    int room, int limit
) asm("mullion.merge_patches");

int
merge_patches(
    threadgroup int *counts, object_data int *data, object_data int *groups, object_data int *before, int patches,
    int room, int limit
) {
  object_data tess_workload *workloads = (object_data tess_workload *)data;
  // the open group's place, and what it has: as many workloads as SIMD lanes when no patch may join
  int all = 0, first = 0, count = 32, vertices = 0, primitives = 0;
  for (int p = 0; p < patches; p++) {
    threadgroup int *patch = counts + 4 * p;
    before[p] = all;
    if (patch[0] == 1 && count + patch[1] < 32 && vertices + patch[2] <= (limit & 0xffff) &&
        primitives + patch[3] <= limit >> 16) {
      for (int w = 0; w < patch[1]; w++)
        workloads[first + count + w] = workloads[p * room + w];
      count += patch[1];
      vertices += patch[2];
      primitives += patch[3];
      groups[first] = count << 16;
    } else if (patch[0]) {
      all += patch[0];
      first = p * room;
      count = patch[0] == 1 ? patch[1] : 32;
      vertices = patch[2];
      primitives = patch[3];
    }
  }
  return all;
}

void generate_workload_quad(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, object_data int *groups,
    int group_limit, int partition,
    float in0, float in1, float out0, float out1, float out2, float out3, device const uint *templates
) asm("mullion.generate_workload.quad");

void
generate_workload_quad(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, object_data int *groups,
    int group_limit, int partition,
    float in0, float in1, float out0, float out1, float out2, float out3, device const uint *templates
) {
  quad_patch patch;
  tess_output out = {(object_data tess_workload *)out_buffer, out_next, capacity, patch_index, groups, group_limit};
  if (make_patch(patch, partitioning(partition), in0, in1, out0, out1, out2, out3) && !emit_template(patch, out, templates)) {
    out.group_limit &= 0x7fffffff;
    emit_workloads(patch, out);
  }
}

// a quad patch of these factors, as the hull shader writes them; false if they cull it
bool
make_patch(thread quad_patch &patch, partitioning p, float in0, float in1, float out0, float out1, float out2, float out3) {
  if (culls(out0) || culls(out1) || culls(out2) || culls(out3))
    return false;
  float lower = lowest(p);
  patch.out[0] = take(out0, p, lower);
  patch.out[1] = take(out1, p, lower);
  patch.out[2] = take(out2, p, lower);
  patch.out[3] = take(out3, p, lower);
  for (int i = 0; i < 4; i++)
    patch.ring0[i] = points(patch.out[i]) - 1;
  // fractional odd: one factor above 1 puts a frame inside the patch (D3D11.3 11.7.11.3). a factor is above 1 if
  // its fixed point value is
  float epsilon = 1.0f / 65536.0f, one = 1 + epsilon / 2;
  if (p == partitioning::fractional_odd && (above(out0, one) || above(out1, one) || above(out2, one) ||
                                            above(out3, one) || above(in0, one) || above(in1, one)))
    lower = 1 + epsilon;
  patch.in[0] = take(in0, p, lower);
  patch.in[1] = take(in1, p, lower);
  // a patch whose factors are all 1 is its four corners
  bool ones = p != partitioning::fractional_even;
  for (int i = 0; i < 4; i++)
    ones = ones && patch.out[i].value == fxp_one;
  for (int i = 0; i < 2; i++)
    ones = ones && patch.in[i].value == fxp_one;
  for (int i = 0; i < 2; i++) {
    // a whole inside factor of 1 beside larger ones is cut as 2
    if (!ones && patch.in[i].value == fxp_one)
      patch.in[i].odd = false;
    patch.n[i] = points(patch.in[i]);
  }
  return true;
}

void generate_workload_triangle(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, object_data int *groups,
    int group_limit, int partition,
    float in, float out0, float out1, float out2, device const uint *templates
) asm("mullion.generate_workload.triangle");

void
generate_workload_triangle(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, object_data int *groups,
    int group_limit, int partition,
    float in, float out0, float out1, float out2, device const uint *templates
) {
  tri_patch patch;
  tess_output out = {(object_data tess_workload *)out_buffer, out_next, capacity, patch_index, groups, group_limit};
  if (make_patch(patch, partitioning(partition), in, out0, out1, out2) && !emit_template(patch, out, templates)) {
    out.group_limit &= 0x7fffffff;
    emit_workloads(patch, out);
  }
}

// a triangle patch of these factors; false if they cull it. a patch whose factors are all 1 is its three corners: two
// points across, which make it one triangle (last_frame)
bool
make_patch(thread tri_patch &patch, partitioning p, float in, float out0, float out1, float out2) {
  if (culls(out0) || culls(out1) || culls(out2))
    return false;
  float lower = lowest(p);
  patch.out[0] = take(out0, p, lower);
  patch.out[1] = take(out1, p, lower);
  patch.out[2] = take(out2, p, lower);
  for (int i = 0; i < 3; i++)
    patch.ring0[i] = points(patch.out[i]) - 1;
  float epsilon = 1.0f / 65536.0f, one = 1 + epsilon / 2;
  if (p == partitioning::fractional_odd && (above(out0, one) || above(out1, one) || above(out2, one)))
    lower = 1 + epsilon;
  patch.in = take(in, p, lower);
  bool ones = p != partitioning::fractional_even && patch.in.value == fxp_one;
  for (int i = 0; i < 3; i++)
    ones = ones && patch.out[i].value == fxp_one;
  if (!ones && patch.in.value == fxp_one)
    patch.in.odd = false;
  patch.n = points(patch.in);
  return true;
}

void generate_workload_isoline(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, object_data int *groups,
    int group_limit, int partition,
    float density, float detail, device const uint *templates
) asm("mullion.generate_workload.isoline");

void
generate_workload_isoline(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, object_data int *groups,
    int group_limit, int partition,
    float density, float detail, device const uint *templates
) {
  if (culls(density) || culls(detail))
    return;
  tess_output out = {(object_data tess_workload *)out_buffer, out_next, capacity, patch_index, groups, group_limit};
  partitioning p = partitioning(partition);
  // the lines' count is whole whatever the partitioning, and no line is at v = 1 (D3D11.3 11.6)
  tess_factor across = take(density, partitioning::integer, 1);
  tess_factor along = take(detail, p, lowest(p));
  int lines = points(across) - 1, last = points(along) - 1;
  for (int line = 0; line < lines; line += 2) {
    tess_frame pair = {run(quad_u, along, 0, last, false, place(across, line), last + 1), no_edge};
    if (line + 1 < lines)
      pair.outer = run(quad_u, along, 0, last, false, place(across, line + 1), last + 1);
    emit(out, pair, no_frame);
  }
}

float2
point(tess_edge edge, int i) {
  uchar kind = edge.kind & edge_kind_mask;
  if (kind == tri_center)
    return float2(fxp_third) / 65536.0f;
  bool odd = edge.kind & edge_odd;
  tess_partition p = partition_of(edge.factor, odd);
  int q = edge.kind & edge_reverse ? edge.first - i : edge.first + i;
  // a triangle's corner is the first point of the side that starts there: the three sides' formulas round apart
  if (kind >= tri_0 && i == edge.segments) {
    if (kind == tri_2)
      q = p.points - 1 - q;
    kind = tri_0 + (kind - tri_0 + 1) % 3;
  }
  fxp at = place(p, odd, q), along = at - (edge.kept + 1) / 2;
  uint2 uv = kind == quad_u   ? uint2(at, edge.kept)
             : kind == quad_v ? uint2(edge.kept, at)
             : kind == tri_0  ? uint2(edge.kept, along)
             : kind == tri_1  ? uint2(along, edge.kept)
                              : uint2(along, fxp_one - along - edge.kept);
  return float2(uv) / 65536.0f;
}

int get_domain_patch_index(int workload_index, object_data int *data) asm("mullion.get_domain_patch_index");

int
get_domain_patch_index(int workload_index, object_data int *data) {
  return ((object_data tess_workload *)data)[workload_index].patch_index;
}

struct domain_location {
  float2 uv;
  bool active;
  bool iterate;
  int patch_index; // of a group's vertex: its patch in the object threadgroup
};

// the workload's vertices are its edges' points, in order
domain_location
workload_vertex(object_data tess_workload &workload, int index) {
  domain_location ret{float2(0), false, false, 0};
  for (int e = 0; e < 4; e++) {
    tess_edge edge = workload.edge[e];
    if (index >= 0 && index <= edge.segments) {
      ret.active = true;
      ret.uv = point(edge, index);
    }
    index -= edge.segments + 1;
  }
  return ret;
}

domain_location get_domain_location(int workload_index, int thread_index, object_data int *data) asm(
    "mullion.get_domain_location"
);

domain_location
get_domain_location(int workload_index, int thread_index, object_data int *data) {
  simdgroup_barrier(mem_flags::mem_none);

  domain_location ret = workload_vertex(((object_data tess_workload *)data)[workload_index], thread_index);

  simdgroup_barrier(mem_flags::mem_none);
  ret.iterate = simd_all(ret.active);

  return ret;
};

struct dummy_vertex {
  float4 pos [[position]];
};

struct culled_primitive {
  bool culled [[primitive_culled]];
};

// the mesh's real limits and topology are the mesh function's
using Mesh = metal::mesh<dummy_vertex, culled_primitive, 130, 128, topology::triangle>;

// what the domain shader's threads keep of each vertex, in threadgroup memory, for the primitives made of them, or null
// for what the shader does not output: `behind` has a bit for every cull distance the vertex is behind, and a primitive
// is discarded when one distance has all its vertices behind (D3D11.3 15.4.2). `layers` and `viewports` are its render
// target array index and viewport index, of which a primitive takes its leading vertex's (13.4, 15.15): a primitive is
// not numbered as a vertex is, and a group has more primitives than vertices
struct tess_kept {
  threadgroup uint *behind, *layers, *viewports;
  // of a group's primitives: their patch's number, which the pixel shader reads
  bool numbered = false;
  uint patch_id = 0;
};

struct layered_primitive {
  uint layer [[render_target_array_index]];
};
struct viewport_primitive {
  uint viewport [[viewport_array_index]];
};
struct numbered_primitive {
  uint id [[primitive_id]];
};

// a primitive's outputs, `a` its leading vertex
void
set_outputs(Mesh mesh, tess_kept kept, short primitive, short a, short b, short c) {
  if (kept.behind)
    mesh.set_primitive(primitive, culled_primitive{(kept.behind[a] & kept.behind[b] & kept.behind[c]) != 0});
#if defined(__METAL_VERSION__)
  // the mesh by the outputs it has: setting a primitive sets every output of the type
  if (kept.layers)
    reinterpret_cast<thread metal::mesh<dummy_vertex, layered_primitive, 130, 128, topology::triangle> &>(mesh)
        .set_primitive(primitive, layered_primitive{kept.layers[a]});
  if (kept.viewports)
    reinterpret_cast<thread metal::mesh<dummy_vertex, viewport_primitive, 130, 128, topology::triangle> &>(mesh)
        .set_primitive(primitive, viewport_primitive{kept.viewports[a]});
  if (kept.numbered)
    reinterpret_cast<thread metal::mesh<dummy_vertex, numbered_primitive, 130, 128, topology::triangle> &>(mesh)
        .set_primitive(primitive, numbered_primitive{kept.patch_id});
#endif
}

// a frame's triangles zip its edges together, as the reference's StitchTransition and StitchRegular do (11.7.6):
// each steps along one edge, an outer step taking the outer edge's next segment and the inner edge's point, an inner
// step the inner edge's next segment and the outer edge's point. all are clockwise
struct tess_zip {
  tess_edge inner, outer;
  short slot, i, o;
  // the edges' containing ruler epoch (D3D11.3 11.7.5); the inner edge omits two end segments (11.7.6.2)
  int places = inner.kind & stitch_transition
                   ? 1 << (clz(0u) - clz(uint(max((inner.segments + 2) / 2, outer.segments / 2) - 1)))
                   : 0;

  int slots() const {
    return inner.kind & stitch_transition ? 4 * places + 2 : 2 * inner.segments + (inner.kind & stitch_strip ? 0 : 2);
  }
  // what slot `at` is: 1 an inner step, 2 an outer step, 0 none
  int step(int at) const {
    if (inner.kind & stitch_transition) {
      // from each end to the middle, a step along an edge at every place where it has a point, the outer edge first
      // seen from the middle; in the middle what the edges' parities leave
      int middle = at - 2 * places;
      if (middle == 0 || middle == 1) {
        bool in_odd = inner.kind & edge_odd, out_odd = outer.kind & edge_odd;
        return in_odd && out_odd ? 1 + middle : middle ? 0 : in_odd ? 1 : out_odd ? 2 : 0;
      }
      int mirrored = middle < 0 ? at : 4 * places + 1 - at, place = mirrored / 2;
      int introduced = place ? (places + place) >> (ctz(place) + 1) : 0;
      return mirrored & 1 ? (introduced < outer.segments / 2 ? 2 : 0)
                          : (place && introduced < (inner.segments + 2) / 2 ? 1 : 0);
    }
    int segments = inner.segments;
    // a row of quads, each cut from the inner edge's point to the outer edge's next
    if (inner.kind & stitch_strip)
      return (at & 1) != ((inner.kind & stitch_turned) && at / 2 == (segments + 1) / 2 - 1) ? 1 : 2;
    // a triangle at each end, and between them quads cut towards the nearer end
    if (at == 0 || at == 2 * segments + 1)
      return 2;
    return ((at - 1) & 1) == ((at - 1) / 2 < (segments + 1) / 2) ? 2 : 1;
  }
  // the next triangle, as vertices of the workload, where the edges' first points are `base_inner` and `base_outer`
  bool next(thread short3 &triangle, short base_inner, short base_outer) {
    while (slot < slots()) {
      int kind = step(slot++);
      if (kind == 1 && i < inner.segments) {
        triangle = short3(base_inner + i, base_outer + o, base_inner + i + 1);
        i++;
        return true;
      }
      if (kind == 2 && o < outer.segments) {
        triangle = short3(base_outer + o, base_outer + o + 1, base_inner + i);
        o++;
        return true;
      }
    }
    return false;
  }
  // whether every slot is a step, as when the inner edge has two segments fewer (a ring's side between two of the inside
  // factor's) or as many (a strip): triangle t is then the one of slot t
  bool direct() const {
    return !(inner.kind & stitch_transition) && outer.segments == inner.segments + (inner.kind & stitch_strip ? 0 : 2);
  }
  // of a direct zip, triangle t. after the first slot (none in a strip), each pair of slots steps along both edges, the
  // inner edge first where it is turned: in the half nearer the start, or a strip's turned quad
  short3 triangle(int t, short base_inner, short base_outer) const {
    bool strip = inner.kind & stitch_strip;
    int a = t - !strip, p = a >> 1, e = a & 1;
    bool turn = strip ? (inner.kind & stitch_turned) && p == (inner.segments + 1) / 2 - 1 : p < (inner.segments + 1) / 2;
    int i = p + (turn && e), o = p + !strip + (!turn && e);
    return e != turn ? short3(base_inner + i, base_outer + o, base_inner + i + 1)
                     : short3(base_outer + o, base_outer + o + 1, base_inner + i);
  }
};

// the workload's triangle `n`, numbered as its frames' zips make them; false past the last
bool
workload_triangle(object_data tess_workload &workload, int n, thread short3 &triangle) {
  short base = 0;
  for (int frame = 0; frame < 4 && workload.edge[frame].segments >= 0; frame += 2) {
    tess_zip zip = {workload.edge[frame], workload.edge[frame + 1], 0, 0, 0};
    short inner = zip.inner.segments, outer = zip.outer.segments;
    while (zip.next(triangle, base, base + inner + 1))
      if (n-- == 0)
        return true;
    base += inner + outer + 2;
  }
  return false;
}

void
generate_triangles(int workload_index, object_data int *data, Mesh mesh, tess_kept kept, short ccw_xor) {
  object_data tess_workload &workload = ((object_data tess_workload *)data)[workload_index];
  short primitives = 0, base = 0;
  for (int frame = 0; frame < 4 && workload.edge[frame].segments >= 0; frame += 2) {
    tess_zip zip = {workload.edge[frame], workload.edge[frame + 1], 0, 0, 0};
    short inner = zip.inner.segments, outer = zip.outer.segments;
    for (short3 triangle(0, 0, 0); zip.next(triangle, base, base + inner + 1); primitives++) {
      mesh.set_index(primitives * 3, triangle[0]);
      mesh.set_index(primitives * 3 + (1 ^ ccw_xor), triangle[1]);
      mesh.set_index(primitives * 3 + (2 ^ ccw_xor), triangle[2]);
      set_outputs(mesh, kept, primitives, triangle[0], triangle[1], triangle[2]);
    }
    base += inner + outer + 2;
  }
  mesh.set_primitive_count(primitives);
}

void generatePrimitiveTriangle(
    int workload_index, object_data int *data, Mesh mesh, threadgroup uint *behind, threadgroup uint *layers = nullptr,
    threadgroup uint *viewports = nullptr
) asm("mullion.domain_generate_primitives.triangle");

void
generatePrimitiveTriangle(
    int workload_index, object_data int *data, Mesh mesh, threadgroup uint *behind, threadgroup uint *layers,
    threadgroup uint *viewports
) {
  generate_triangles(workload_index, data, mesh, {behind, layers, viewports}, 0);
}

void generatePrimitiveTriangleCCW(
    int workload_index, object_data int *data, Mesh mesh, threadgroup uint *behind, threadgroup uint *layers = nullptr,
    threadgroup uint *viewports = nullptr
) asm("mullion.domain_generate_primitives.triangle_ccw");

void
generatePrimitiveTriangleCCW(
    int workload_index, object_data int *data, Mesh mesh, threadgroup uint *behind, threadgroup uint *layers,
    threadgroup uint *viewports
) {
  generate_triangles(workload_index, data, mesh, {behind, layers, viewports}, 3);
}

void generatePrimitiveLine(
    int workload_index, object_data int *data, Mesh mesh, threadgroup uint *behind, threadgroup uint *layers = nullptr,
    threadgroup uint *viewports = nullptr
) asm("mullion.domain_generate_primitives.line");

void
generatePrimitiveLine(
    int workload_index, object_data int *data, Mesh mesh, threadgroup uint *behind, threadgroup uint *layers,
    threadgroup uint *viewports
) {
  tess_kept kept = {behind, layers, viewports};
  object_data tess_workload &workload = ((object_data tess_workload *)data)[workload_index];
  short primitives = 0, base = 0;
  for (int e = 0; e < 4; e++) {
    short segments = workload.edge[e].segments;
    for (short i = 0; i < segments; i++, primitives++) {
      mesh.set_index(primitives * 2, base + i);
      mesh.set_index(primitives * 2 + 1, base + i + 1);
      set_outputs(mesh, kept, primitives, base + i, base + i + 1, base + i);
    }
    base += segments + 1;
  }
  mesh.set_primitive_count(primitives);
}

void generatePrimitivePoint(
    int workload_index, object_data int *data, Mesh mesh, threadgroup uint *behind, threadgroup uint *layers = nullptr,
    threadgroup uint *viewports = nullptr
) asm("mullion.domain_generate_primitives.point");

void
generatePrimitivePoint(
    int workload_index, object_data int *data, Mesh mesh, threadgroup uint *behind, threadgroup uint *layers,
    threadgroup uint *viewports
) {
  tess_kept kept = {behind, layers, viewports};
  object_data tess_workload &workload = ((object_data tess_workload *)data)[workload_index];
  short primitives = 0, base = 0;
  // a patch's points are output once (D3D11.3 11.7.14): a workload outputs the ones that are its own
  for (int e = 0; e < 4; e++) {
    for (short i = 0; i < workload.edge[e].owned; i++, primitives++) {
      mesh.set_index(primitives, base + i);
      set_outputs(mesh, kept, primitives, base + i, base + i, base + i);
    }
    base += workload.edge[e].segments + 1;
  }
  mesh.set_primitive_count(primitives);
}

// a group of workloads, `first` to `end`, which one mesh threadgroup makes: their vertices are their edges' points, one
// workload's after another, but for an edge that is one of the workload's before (shared_edges), whose points it
// takes from it. so are their primitives. the workloads are one patch's, or of patches that share the threadgroup
// (merge_patches), of which one may be a template's record: its meshlet's vertices are then its first edge's

// the points edge `e` of a workload has
int
edge_points(int w, int e, object_data int *data, device const uint *templates) {
  object_data tess_workload &workload = ((object_data tess_workload *)data)[w];
  if (!is_record(workload, templates))
    return workload.edge[e].segments + 1;
  tess_record record;
  return e ? 0 : record_meshlet(w, 0, data, templates, record).vertex_count;
}

// where a workload's edges' points start among the group's vertices, from where those of the workload before start;
// `vertices` counts the group's
void
place_edges(
    object_data int *data, int first, int w, thread int *base, thread int &vertices, device const uint *templates
) {
  object_data tess_workload *workloads = (object_data tess_workload *)data;
  int shared = w > first ? shared_edges(workloads[w - 1], workloads[w]) : 0, outer = base[0], inner = base[3];
  for (int e = 0; e < 4; e++) {
    if (shared >> e & 1) {
      base[e] = e == 1 ? outer : inner;
      continue;
    }
    base[e] = vertices;
    vertices += edge_points(w, e, data, templates);
  }
}

// the group's workload of SIMD lane `lane`: where its own edges' points start among the group's vertices
// (place_edges), the first being where all its own start; an edge it shares with the one before has none of its own and
// starts with a later edge or before the first; past the group's last workload, all are the group's vertex count
int4 get_group_layout(int first, int end, int lane, object_data int *data, device const uint *templates) asm(
    "mullion.get_group_layout"
);

int4
get_group_layout(int first, int end, int lane, object_data int *data, device const uint *templates) {
  // a template's meshlet's vertices are its own
  if (is_template(first, end)) {
    tess_record record;
    int count = template_meshlet(first, end, data, templates, record).vertex_count;
    return int4(count, count, count, count);
  }
  int w = first + lane;
#if defined(__METAL_VERSION__)
  // a lane's own points follow those of the lanes before
  object_data tess_workload *workloads = (object_data tess_workload *)data;
  bool mine = w < end;
  int shared = mine && w > first ? shared_edges(workloads[w - 1], workloads[w]) : 0, size[4];
  for (int e = 0; e < 4; e++)
    size[e] = mine && !(shared >> e & 1) ? edge_points(w, e, data, templates) : 0;
  int start = simd_prefix_exclusive_sum(size[0] + size[1] + size[2] + size[3]);
  return int4(start, start + size[0], start + size[0] + size[1], start + size[0] + size[1] + size[2]);
#else
  // the host has one thread, which lays out the workloads before
  int base[4] = {0, 0, 0, 0}, vertices = 0;
  for (int k = first; k < end; k++) {
    place_edges(data, first, k, base, vertices, templates);
    if (k == w)
      return int4(base[0], base[1], base[2], base[3]);
  }
  return int4(vertices, vertices, vertices, vertices);
#endif
}

// lane `lane`'s layout
int4
group_lane(int4 layout, int lane, int first, int end, object_data int *data, device const uint *templates) {
#if defined(__METAL_VERSION__)
  return simd_shuffle(layout, ushort(lane));
#else
  return get_group_layout(first, end, lane, data, templates);
#endif
}

// the group's vertex `thread_index`, `layout` being the thread's lane's (get_group_layout)
domain_location get_group_location(
    int first, int end, int thread_index, int4 layout, object_data int *data, device const uint *templates
) asm("mullion.get_group_location");

domain_location
get_group_location(int first, int end, int thread_index, int4 layout, object_data int *data, device const uint *templates) {
  simdgroup_barrier(mem_flags::mem_none);
  if (is_template(first, end)) {
    tess_record record;
    tess_meshlet meshlet = template_meshlet(first, end, data, templates, record);
    domain_location ret{float2(0), uint(thread_index) < meshlet.vertex_count, false, record.patch_index};
    if (ret.active)
      ret.uv = meshlet_point(record, meshlet, thread_index, templates);
    simdgroup_barrier(mem_flags::mem_none);
    ret.iterate = simd_all(ret.active);
    return ret;
  }

  object_data tess_workload *workloads = (object_data tess_workload *)data;
  int count = end - first;
  domain_location ret{float2(0), thread_index < group_lane(layout, 31, first, end, data, templates).x, false, 0};
  // the workload whose own points the vertex is among: the last that starts at or before it
  int k = 0;
  for (int step = 16; step; step >>= 1) {
    int start = group_lane(layout, min(k + step, 31), first, end, data, templates).x;
    if (k + step < count && start <= thread_index)
      k += step;
  }
  int4 base = group_lane(layout, k, first, end, data, templates);
  tess_workload workload = workloads[first + k];
  ret.patch_index = workload.patch_index;
  // an edge of its own: the last whose points the vertex is among, as a shared edge starts with a later one or before
  // the workload's own points
  tess_edge edge = no_edge;
  int at = 0;
  for (int e = 0; e < 4; e++)
    if (thread_index >= base[e] && thread_index <= base[e] + workload.edge[e].segments) {
      edge = workload.edge[e];
      at = thread_index - base[e];
    }
  if (ret.active) {
    if (is_record(workloads[first + k], templates)) {
      tess_record record;
      tess_meshlet meshlet = record_meshlet(first + k, 0, data, templates, record);
      ret.uv = meshlet_point(record, meshlet, thread_index - base.x, templates);
    } else {
      ret.uv = point(edge, at);
    }
  }

  simdgroup_barrier(mem_flags::mem_none);
  ret.iterate = simd_all(ret.active);
  return ret;
}

// the primitives are made by every thread of the mesh threadgroup, which is one SIMD group of 32: thread `lane`
// makes the primitives numbered lane, lane + 32 and so on, or for triangles those of a frame's zip slots lane,
// lane + 32 and so on. a zip slot's triangle is numbered by the steps taken before it: of the edges' segments, the
// inner steps before it, as far as the inner edge's segments, and the outer steps before it likewise
// (tess_zip::next takes a step while its edge has a segment left), so it is the triangle one thread would make

// which of 32 of a zip's slots, from `chunk` on, are inner steps (x) and outer steps (y), a bit each
uint2
zip_kinds(tess_zip zip, int slots, int chunk, int lane) {
#if defined(__METAL_VERSION__)
  int at = chunk + lane, kind = at < slots ? zip.step(at) : 0;
  return uint2(uint(simd_vote::vote_t(simd_ballot(kind == 1))), uint(simd_vote::vote_t(simd_ballot(kind == 2))));
#else
  // the host has one thread, which looks at every slot
  uint2 kinds(0, 0);
  for (int k = 0; k < 32 && chunk + k < slots; k++) {
    int kind = zip.step(chunk + k);
    kinds.x |= uint(kind == 1) << k;
    kinds.y |= uint(kind == 2) << k;
  }
  return kinds;
#endif
}

void
put_triangle(Mesh mesh, tess_kept kept, int n, short3 triangle, short ccw_xor) {
  mesh.set_index(n * 3, triangle[0]);
  mesh.set_index(n * 3 + (1 ^ ccw_xor), triangle[1]);
  mesh.set_index(n * 3 + (2 ^ ccw_xor), triangle[2]);
  set_outputs(mesh, kept, n, triangle[0], triangle[1], triangle[2]);
}

// a workload's triangles, from primitive `primitives` of the mesh on, its edges' points starting at `base`; returns
// where they end
int
group_triangles(
    object_data tess_workload &workload, thread int *base, int primitives, Mesh mesh, tess_kept kept, short ccw_xor,
    int lane
) {
  uint below = (1u << lane) - 1;
  for (int frame = 0; frame < 4 && workload.edge[frame].segments >= 0; frame += 2) {
    tess_zip zip = {workload.edge[frame], workload.edge[frame + 1], 0, 0, 0};
    int inner = zip.inner.segments, outer = zip.outer.segments, slots = zip.slots();
    int base_inner = base[frame], base_outer = base[frame + 1];
    if (zip.direct()) {
      for (int t = lane; t < inner + outer; t += 32)
        put_triangle(mesh, kept, primitives + t, zip.triangle(t, base_inner, base_outer), ccw_xor);
      primitives += inner + outer;
      continue;
    }
    // the inner and outer steps of the slots before the chunk
    int inner_steps = 0, outer_steps = 0;
    for (int chunk = 0; chunk < slots; chunk += 32) {
      uint2 kinds = zip_kinds(zip, slots, chunk, lane);
      int i = inner_steps + popcount(kinds.x & below), o = outer_steps + popcount(kinds.y & below);
      int taken_i = min(i, inner), taken_o = min(o, outer);
      bool step_inner = (kinds.x >> lane & 1) && i < inner, step_outer = (kinds.y >> lane & 1) && o < outer;
      if (step_inner || step_outer) {
        short3 triangle = step_inner ? short3(base_inner + i, base_outer + taken_o, base_inner + i + 1)
                                     : short3(base_outer + o, base_outer + o + 1, base_inner + taken_i);
        put_triangle(mesh, kept, primitives + taken_i + taken_o, triangle, ccw_xor);
      }
      inner_steps += popcount(kinds.x);
      outer_steps += popcount(kinds.y);
    }
    primitives += min(inner_steps, inner) + min(outer_steps, outer);
  }
  return primitives;
}

// lines and points: a primitive's edge is the one its number falls in, counting each edge's segments or the points
// that are the workload's own
int
group_runs(
    object_data tess_workload &workload, thread int *base, int primitives, Mesh mesh, tess_kept kept, int vertices,
    int lane
) {
  for (int e = 0; e < 4; e++) {
    int segments = workload.edge[e].segments, count = vertices == 2 ? segments : workload.edge[e].owned;
    for (int i = lane; i < count; i += 32) {
      int n = primitives + i, at = base[e] + i;
      mesh.set_index(n * vertices, at);
      if (vertices == 2)
        mesh.set_index(n * 2 + 1, at + 1);
      set_outputs(mesh, kept, n, at, at + vertices - 1, at);
    }
    primitives += max(count, 0);
  }
  return primitives;
}

// a meshlet's triangles, as they are, its vertices starting at `base`; returns where they end
int
group_meshlet(
    tess_meshlet meshlet, int base, int primitives, Mesh mesh, tess_kept kept, short ccw_xor, int lane,
    device const uint *templates
) {
  for (uint t = lane; t < meshlet.triangle_count; t += 32) {
    uint word = templates[meshlet.triangles + t];
    short3 triangle(base + (word & 0xff), base + (word >> 8 & 0xff), base + (word >> 16 & 0xff));
    put_triangle(mesh, kept, primitives + t, triangle, ccw_xor);
  }
  return primitives + meshlet.triangle_count;
}

// `vertices`: 3 for clockwise triangles, -3 for counter-clockwise ones. `first_patch`: the number of the object
// threadgroup's first patch
void
generate_group(
    int first, int end, object_data int *data, Mesh mesh, tess_kept kept, int vertices, int lane,
    device const uint *templates, uint first_patch
) {
  kept.numbered = true;
  short ccw_xor = vertices == 3 ? 0 : 3;
  if (is_template(first, end)) {
    tess_record record;
    tess_meshlet meshlet = template_meshlet(first, end, data, templates, record);
    kept.patch_id = first_patch + record.patch_index;
    group_meshlet(meshlet, 0, 0, mesh, kept, ccw_xor, lane, templates);
    if (lane == 0)
      mesh.set_primitive_count(meshlet.triangle_count);
    return;
  }
  object_data tess_workload *workloads = (object_data tess_workload *)data;
  int primitives = 0, base[4] = {0, 0, 0, 0}, placed = 0;
  for (int w = first; w < end; w++) {
    place_edges(data, first, w, base, placed, templates);
    kept.patch_id = first_patch + workloads[w].patch_index;
    if (is_record(workloads[w], templates)) {
      tess_record record;
      tess_meshlet meshlet = record_meshlet(w, 0, data, templates, record);
      primitives = group_meshlet(meshlet, base[0], primitives, mesh, kept, ccw_xor, lane, templates);
    } else if (vertices == 3 || vertices == -3) {
      primitives = group_triangles(workloads[w], base, primitives, mesh, kept, ccw_xor, lane);
    } else {
      primitives = group_runs(workloads[w], base, primitives, mesh, kept, vertices, lane);
    }
  }
  if (lane == 0)
    mesh.set_primitive_count(primitives);
}

void generateGroupTriangle(
    int first, int end, object_data int *data, Mesh mesh, threadgroup uint *behind, int lane, device const uint *templates,
    threadgroup uint *layers = nullptr, threadgroup uint *viewports = nullptr, uint first_patch = 0
) asm("mullion.domain_generate_group.triangle");

void
generateGroupTriangle(
    int first, int end, object_data int *data, Mesh mesh, threadgroup uint *behind, int lane, device const uint *templates,
    threadgroup uint *layers, threadgroup uint *viewports, uint first_patch
) {
  generate_group(first, end, data, mesh, {behind, layers, viewports}, 3, lane, templates, first_patch);
}

void generateGroupTriangleCCW(
    int first, int end, object_data int *data, Mesh mesh, threadgroup uint *behind, int lane, device const uint *templates,
    threadgroup uint *layers = nullptr, threadgroup uint *viewports = nullptr, uint first_patch = 0
) asm("mullion.domain_generate_group.triangle_ccw");

void
generateGroupTriangleCCW(
    int first, int end, object_data int *data, Mesh mesh, threadgroup uint *behind, int lane, device const uint *templates,
    threadgroup uint *layers, threadgroup uint *viewports, uint first_patch
) {
  generate_group(first, end, data, mesh, {behind, layers, viewports}, -3, lane, templates, first_patch);
}

void generateGroupLine(
    int first, int end, object_data int *data, Mesh mesh, threadgroup uint *behind, int lane, device const uint *templates,
    threadgroup uint *layers = nullptr, threadgroup uint *viewports = nullptr, uint first_patch = 0
) asm("mullion.domain_generate_group.line");

void
generateGroupLine(
    int first, int end, object_data int *data, Mesh mesh, threadgroup uint *behind, int lane, device const uint *templates,
    threadgroup uint *layers, threadgroup uint *viewports, uint first_patch
) {
  generate_group(first, end, data, mesh, {behind, layers, viewports}, 2, lane, templates, first_patch);
}

void generateGroupPoint(
    int first, int end, object_data int *data, Mesh mesh, threadgroup uint *behind, int lane, device const uint *templates,
    threadgroup uint *layers = nullptr, threadgroup uint *viewports = nullptr, uint first_patch = 0
) asm("mullion.domain_generate_group.point");

void
generateGroupPoint(
    int first, int end, object_data int *data, Mesh mesh, threadgroup uint *behind, int lane, device const uint *templates,
    threadgroup uint *layers, threadgroup uint *viewports, uint first_patch
) {
  generate_group(first, end, data, mesh, {behind, layers, viewports}, 1, lane, templates, first_patch);
}

// a geometry shader takes the workload's primitives one at a time, each numbered as above

// which of the workload's vertices is `corner` of its primitive `n`, when the tessellator outputs `vertices` a
// primitive; -1 past the last primitive
int
primitive_vertex(object_data tess_workload &workload, int n, int corner, int vertices) {
  if (vertices == 3) {
    short3 triangle(0, 0, 0);
    return workload_triangle(workload, n, triangle) ? triangle[corner] : -1;
  }
  int base = 0;
  for (int e = 0; e < 4; e++) {
    // a line's segments, or the points that are the workload's own
    int count = vertices == 2 ? workload.edge[e].segments : workload.edge[e].owned;
    if (n < count)
      return base + n + corner;
    n -= max(count, 0);
    base += workload.edge[e].segments + 1;
  }
  return -1;
}

domain_location get_domain_primitive_location(
    int workload_index, int primitive, int corner, int vertices, int ccw, object_data int *data
) asm("mullion.get_domain_primitive_location");

// counter-clockwise triangles have their second and third vertices exchanged, as generate_triangles does
domain_location
get_domain_primitive_location(
    int workload_index, int primitive, int corner, int vertices, int ccw, object_data int *data
) {
  object_data tess_workload &workload = ((object_data tess_workload *)data)[workload_index];
  return workload_vertex(workload, primitive_vertex(workload, primitive, ccw && corner ? 3 - corner : corner, vertices));
}

// a mesh threadgroup that has a piece of a workload makes `count` of its primitives, from `first`, each of vertices
// of its own: a thread's is a corner of one
domain_location get_domain_piece_location(
    int workload_index, int first, int thread_index, int count, int vertices, int ccw, object_data int *data
) asm("mullion.get_domain_piece_location");

domain_location
get_domain_piece_location(
    int workload_index, int first, int thread_index, int count, int vertices, int ccw, object_data int *data
) {
  simdgroup_barrier(mem_flags::mem_none);

  int primitive = thread_index / vertices;
  domain_location ret =
      get_domain_primitive_location(workload_index, first + primitive, thread_index % vertices, vertices, ccw, data);
  ret.active = ret.active && primitive < count;

  simdgroup_barrier(mem_flags::mem_none);
  ret.iterate = simd_all(ret.active);

  return ret;
}

void generate_piece(
    int workload_index, int first, int count, int vertices, object_data int *data, Mesh mesh, threadgroup uint *behind,
    threadgroup uint *layers = nullptr, threadgroup uint *viewports = nullptr
) asm("mullion.domain_generate_piece");

void
generate_piece(
    int workload_index, int first, int count, int vertices, object_data int *data, Mesh mesh, threadgroup uint *behind,
    threadgroup uint *layers, threadgroup uint *viewports
) {
  tess_kept kept = {behind, layers, viewports};
  object_data tess_workload &workload = ((object_data tess_workload *)data)[workload_index];
  short primitives = 0;
  for (; primitives < count && primitive_vertex(workload, first + primitives, 0, vertices) >= 0; primitives++) {
    short base = primitives * vertices;
    for (short corner = 0; corner < vertices; corner++)
      mesh.set_index(base + corner, base + corner);
    set_outputs(mesh, kept, primitives, base, base + vertices - 1, base + (vertices - 1) / 2);
  }
  mesh.set_primitive_count(primitives);
}
