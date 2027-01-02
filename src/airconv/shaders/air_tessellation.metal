#include <metal_stdlib>

using namespace metal;

// the fixed function tessellator. its points are those of Direct3D's reference tessellator, which D3D11.3 11.7.1
// names as the tessellator's definition: every coordinate is 16.16 fixed point, placed by one factor's partition of
// [0, 1], so a point is the same bits whichever edge reaches it.
//
// the hull stage cuts a patch into rings and writes workloads, each a mesh threadgroup's work: one or two frames, a
// frame being a side of a ring (its outer edge) and the same side of the next ring in (its inner edge), which the
// mesh stage fills with triangles, joined as the reference joins them (11.7.6). an isoline patch's workloads hold two
// lines instead. where a whole patch's mesh needs no geometry shader, it writes the patch's factors alone, and the mesh
// stage finds each point and triangle by its number (tess_record).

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
// those before it end: it is counted first, with no room, and written once every patch of the threadgroup is counted
struct tess_output {
  object_data tess_workload *workloads;
  thread int *next;
  int capacity;
  int patch_index;
};

// the payload has room for the most workloads its patches can have (get_max_potential_workload_count): one past it
// is not written
void
emit(tess_output out, tess_frame a, tess_frame b) {
  int index = out.next[0]++;
  if (index < out.capacity)
    out.workloads[index] = {{a.inner, a.outer, b.inner, b.outer}, out.patch_index};
}

// a workload is one frame, or two that are small together: ring i's and ring (rings - 1 - i)'s, counting the rings
// of the patch's longer axis, which keeps a workload's points near twice the longest edge's. the frame inside the last
// ring, if the patch has one, takes a free place among the middle ring's workloads, or its own.
template <typename Patch>
void
emit_workloads(Patch patch, tess_output out) {
  bool last = patch.has_last();
  int rings = patch.rings(), long_rings = patch.long_rings();
  for (int i = 0, j = long_rings - 1; i < rings && i < j; i++, j--)
    for (int t = 0; t < Patch::sides; t++)
      emit(out, patch.frame(i, t), j < rings ? patch.frame(j, t) : no_frame);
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

// the one of a patch's sides' values that is side s's. a thread's array that a variable indexes may not stay in registers,
// so what a mesh threadgroup asks for every vertex and triangle picks its value here
template <typename T>
T
of_side(T a, T b, T c, T d, int s) {
  return s == 0 ? a : s == 1 ? b : s == 2 ? c : d;
}

// where an edge's point i is in the domain
float2 point(tess_edge edge, int i);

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

  int segments(int s) const { return of_side(ring0[0], ring0[1], ring0[2], ring0[3], s); }
  // the inside's points along side s
  int points_along(int s) const { return s & 1 ? n[0] : n[1]; }

  // ring k's side s, around the patch from its edge s
  tess_edge side(int k, int s) const {
    bool reverse = s == 0 || s == 3;
    if (k == 0)
      return run(s & 1 ? quad_u : quad_v, of_side(out[0], out[1], out[2], out[3], s), 0, segments(s), reverse, s >= 2 ? fxp_one : 0);
    tess_factor along = s & 1 ? in[0] : in[1], across = s & 1 ? in[1] : in[0];
    return run(s & 1 ? quad_u : quad_v, along, k, points_along(s) - 1 - k, reverse, place(across, s < 2 ? k : points_along(s + 1) - 1 - k));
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

  int segments(int s) const { return of_side(ring0[0], ring0[1], ring0[2], 0, s); }
  fxp kept(int k) const { return (place(in, k) * fxp_two_thirds + fxp_half) >> 16; }
  tess_edge side(int k, int s) const {
    if (k == 0)
      return run(tri_0 + s, of_side(out[0], out[1], out[2], out[2], s), 0, segments(s), s != 1, 0);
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

struct isoline_patch {
  tess_factor along, across;
  int segments, lines;
};

bool
make_patch(thread isoline_patch &patch, partitioning p, float density, float detail) {
  if (culls(density) || culls(detail))
    return false;
  // the lines' count is whole whatever the partitioning, and no line is at v = 1 (D3D11.3 11.6)
  patch.across = take(density, partitioning::integer, 1);
  patch.along = take(detail, p, lowest(p));
  patch.lines = points(patch.across) - 1;
  patch.segments = points(patch.along) - 1;
  return true;
}

// what the device makes once for all tessellated draws (mullion_tessellation_templates.cpp), as words: a version, then
// for each count n of a triangle's inside points a side the first meshlet and the meshlets of its rings but ring 0,
// which depend on n alone; how ring 0 joins them (ring_step); then each meshlet's first vertex, its vertices | its
// triangles << 16, its first triangle and a word unused, then the vertices and triangles they name. a vertex is the
// place of a point, ring, side and place on the side as k | s << 8 | i << 16, a triangle its corners as the meshlet's
// vertices, clockwise, a byte each. an inside of one meshlet has its vertices in the order of their numbers
// (tri_patch::number). two points a side have no ring but ring 0, and the template is the whole patch
[[maybe_unused]] constant constexpr int template_version = 3;
constant constexpr int template_most_points = 65;
constant constexpr int template_vertices = 128;
[[maybe_unused]] constant constexpr int template_primitives = 256;
// ring 0's inner edge has at most 62 segments and its outer 64
constant constexpr int template_steps = 2 * (template_most_points + 1);
constant constexpr int template_step_words = 8;
constant constexpr int template_meshlets = template_steps + 63 * 65 * template_step_words;

struct tess_template {
  int first, count;
};

tess_template
template_of(device const uint *templates, int n) {
  return {int(templates[2 * n]), int(templates[2 * n + 1])};
}

struct tess_meshlet {
  uint vertices, vertex_count, triangles, triangle_count;
};

tess_meshlet
meshlet_of(device const uint *templates, int index) {
  device const uint *at = templates + template_meshlets + 4 * index;
  return {at[0], at[1] & 0xffff, at[2], at[1] >> 16};
}

// triangle t between a side of ring 0 of `outer` segments and the inner edge's `inner`: the steps along the inner and
// the outer edge before it, and whether it is an inner step. how two edges are joined (tess_zip) depends on their
// segments alone: a word holds 16 triangles, a bit each, and the inner steps before them in its upper half
struct tess_step {
  int i, o;
  bool inner;
};

tess_step
ring_step(device const uint *templates, int inner, int outer, int t) {
  uint word = templates[template_steps + (inner * 65 + outer) * template_step_words + (t >> 4)], bit = 1u << (t & 15);
  int i = (word >> 16) + popcount(word & (bit - 1));
  return {i, t - i, (word & bit) != 0};
}

// what the object stage leaves the mesh stage of a patch whose mesh threadgroups each make a part of it: its factors,
// and how it is cut
struct tess_record {
  fxp factor[6];  // a quad's edges' and inside's; a triangle's edges' then its inside's in factor[4]; a line's detail's
  uchar ring0[4]; // the segments of the edges, or of a line
  uchar n[2];     // the inside's points along each axis, or the lines
  uchar odd;      // a bit for each factor's parity
  uchar sides : 3; // the sides of ring 0 a part takes; 0: the patch is one part, unless its points are output
  uchar rows : 5;  // the rows of blocks a quad's inside is cut into (blocks_of)
};

tess_record
record_of(quad_patch patch) {
  tess_record r = {};
  for (int s = 0; s < 4; s++) {
    r.factor[s] = patch.out[s].value;
    r.odd |= patch.out[s].odd << s;
    r.ring0[s] = patch.ring0[s];
  }
  for (int i = 0; i < 2; i++) {
    r.factor[4 + i] = patch.in[i].value;
    r.odd |= patch.in[i].odd << (4 + i);
    r.n[i] = patch.n[i];
  }
  return r;
}

tess_record
record_of(tri_patch patch) {
  tess_record r = {};
  for (int s = 0; s < 3; s++) {
    r.factor[s] = patch.out[s].value;
    r.odd |= patch.out[s].odd << s;
    r.ring0[s] = patch.ring0[s];
  }
  r.factor[4] = patch.in.value;
  r.odd |= patch.in.odd << 4;
  r.n[0] = patch.n;
  return r;
}

void
patch_of(tess_record r, thread quad_patch &patch) {
  for (int s = 0; s < 4; s++) {
    patch.out[s] = {r.factor[s], bool(r.odd >> s & 1)};
    patch.ring0[s] = r.ring0[s];
  }
  for (int i = 0; i < 2; i++) {
    patch.in[i] = {r.factor[4 + i], bool(r.odd >> (4 + i) & 1)};
    patch.n[i] = r.n[i];
  }
}

void
patch_of(tess_record r, thread tri_patch &patch) {
  for (int s = 0; s < 3; s++) {
    patch.out[s] = {r.factor[s], bool(r.odd >> s & 1)};
    patch.ring0[s] = r.ring0[s];
  }
  patch.in = {r.factor[4], bool(r.odd >> 4 & 1)};
  patch.n = r.n[0];
}

// the parts of a patch: a mesh of part_vertices vertices has the whole patch, or 1 to all sides of ring 0, or a piece of
// its inside: a meshlet of a triangle's, a block of a quad's cells. each vertex and triangle is found by its number,
// so every thread has one until they run out. an isoline patch's part is whole lines
constant constexpr int part_vertices = template_vertices;
constant constexpr int part_line_vertices = 130;

// a patch's segments along the inner edge of ring 0's side s
int inner_segments(quad_patch patch, int s) { return patch.points_along(s) - 3; }
int inner_segments(tri_patch patch, int) { return patch.n - 3; }

// the points inside ring 0
int inside_points(quad_patch patch) { return (patch.n[0] - 2) * (patch.n[1] - 2); }
int inside_points(tri_patch patch) { return (3 * (patch.n - 2) * (patch.n - 2) + 1) / 4; }

// a patch whose factors are all 1 is ring 0's corners, with nothing inside
bool only_corners(quad_patch patch) { return patch.n[0] == 2; }
bool only_corners(tri_patch patch) { return patch.n == 2; }

// the blocks that cut a quad's inside into `rows` rows, as wide as a part has vertices for
struct tess_blocks {
  int cells[2]; // of a block, along each axis
  int across;   // blocks a row
};

tess_blocks
blocks_of(quad_patch patch, int rows) {
  int high = (patch.n[1] - 4 + rows) / rows, wide = part_vertices / (high + 1) - 1;
  return {{wide, high}, (patch.n[0] - 4 + wide) / wide};
}

// the fewest blocks. one of 7 cells high has the most triangles, so no more rows than of those can win
int
inside_parts(quad_patch patch, thread tess_record &record, device const uint *) {
  int fewest = 0;
  for (int rows = 1; rows <= (patch.n[1] + 3) / 7; rows++) {
    int blocks = rows * blocks_of(patch, rows).across;
    if (!fewest || blocks < fewest) {
      fewest = blocks;
      record.rows = rows;
    }
  }
  return fewest;
}

int
inside_parts(tri_patch patch, thread tess_record &, device const uint *templates) {
  // three points a side have one inside, which ring 0's sides reach
  return patch.n > 3 ? template_of(templates, patch.n).count : 0;
}

// writes a patch's record and returns its parts, `corners` being those of the tessellator's output primitives
template <typename Patch>
int
write_record(Patch patch, object_data tess_record *record, int corners, device const uint *templates) {
  tess_record r = record_of(patch);
  int points = ring_number(patch, Patch::sides, 0) + inside_points(patch), parts = 1;
  if (corners == 1) {
    parts = (points + part_vertices - 1) / part_vertices;
  } else if (points > part_vertices) {
    int longest = 0;
    for (int s = 0; s < Patch::sides; s++)
      longest = max(longest, patch.ring0[s] + inner_segments(patch, s) + 2);
    r.sides = min(part_vertices / longest, int(Patch::sides));
    parts = (Patch::sides + r.sides - 1) / r.sides + inside_parts(patch, r, templates);
  }
  *record = r;
  return parts;
}

[[maybe_unused]] int write_patch_quad(
    object_data int *record, int corners, int partition, float in0, float in1, float out0, float out1, float out2,
    float out3, device const uint *templates
) asm("mullion.write_patch.quad");

int
write_patch_quad(
    object_data int *record, int corners, int partition, float in0, float in1, float out0, float out1, float out2,
    float out3, device const uint *templates
) {
  quad_patch patch;
  return make_patch(patch, partitioning(partition), in0, in1, out0, out1, out2, out3)
             ? write_record(patch, (object_data tess_record *)record, corners, templates)
             : 0;
}

[[maybe_unused]] int write_patch_triangle(
    object_data int *record, int corners, int partition, float in, float out0, float out1, float out2,
    device const uint *templates
) asm("mullion.write_patch.triangle");

int
write_patch_triangle(
    object_data int *record, int corners, int partition, float in, float out0, float out1, float out2,
    device const uint *templates
) {
  tri_patch patch;
  return make_patch(patch, partitioning(partition), in, out0, out1, out2)
             ? write_record(patch, (object_data tess_record *)record, corners, templates)
             : 0;
}

[[maybe_unused]] int write_patch_isoline(
    object_data int *record, int corners, int partition, float density, float detail, device const uint *templates
) asm("mullion.write_patch.isoline");

int
write_patch_isoline(object_data int *record, int, int partition, float density, float detail, device const uint *) {
  isoline_patch patch;
  if (!make_patch(patch, partitioning(partition), density, detail))
    return 0;
  tess_record r = {};
  r.factor[0] = patch.along.value;
  r.factor[1] = patch.across.value;
  r.odd = patch.along.odd | patch.across.odd << 1;
  r.ring0[0] = patch.segments;
  r.n[0] = patch.lines;
  *(object_data tess_record *)record = r;
  int lines = part_line_vertices / (patch.segments + 1);
  return (patch.lines + lines - 1) / lines;
}

// a mesh threadgroup's part of a patch. its vertices are the points of ring 0's sides, then the inside's; so are its
// triangles
struct tess_part {
  tess_record patch;
  int corners;              // of the output primitives
  int vertices, primitives;
  int first;                // the first of ring 0's sides, of the patch's points when they are output, or of its lines
  int sides;                // how many sides of ring 0
  int ring_vertices, ring_triangles;
  int at[2], cells[2];      // a quad's block: its first point in the inside factors' grid, and its cells along each axis
  tess_meshlet meshlet;     // a triangle's inside
};
// the converter's room for them (record_words, kPartWords)
static_assert(sizeof(tess_record) == 8 * 4 && sizeof(tess_part) == 23 * 4, "words of a record and a part");

// the inside of part `index` past ring 0's, or of a whole patch
void
take_inside(quad_patch patch, int index, bool whole, device const uint *, thread tess_part &part) {
  int first = whole && only_corners(patch) ? 0 : 1;
  int cells[2] = {patch.n[0] - 1 - 2 * first, patch.n[1] - 1 - 2 * first};
  tess_blocks blocks = {{cells[0], cells[1]}, 1};
  if (!whole)
    blocks = blocks_of(patch, part.patch.rows);
  int block[2] = {index % blocks.across, index / blocks.across};
  for (int i = 0; i < 2; i++) {
    int at = block[i] * blocks.cells[i];
    part.at[i] = first + at;
    part.cells[i] = min(cells[i] - at, blocks.cells[i]);
  }
  part.vertices += (part.cells[0] + 1) * (part.cells[1] + 1);
  part.primitives += 2 * part.cells[0] * part.cells[1];
}

void
take_inside(tri_patch patch, int index, bool, device const uint *templates, thread tess_part &part) {
  part.meshlet = meshlet_of(templates, template_of(templates, patch.n).first + index);
  part.vertices += part.meshlet.vertex_count;
  part.primitives += part.meshlet.triangle_count;
}

template <typename Patch>
void
take_part(int index, device const uint *templates, thread tess_part &part) {
  Patch patch;
  patch_of(part.patch, patch);
  int around = ring_number(patch, Patch::sides, 0), sides = part.patch.sides;
  if (part.corners == 1) {
    part.first = index * part_vertices;
    part.vertices = part.primitives = min(around + inside_points(patch) - part.first, part_vertices);
    return;
  }
  bool whole = !sides;
  if (whole) {
    part.sides = only_corners(patch) ? 0 : Patch::sides;
    index = 0;
  } else {
    part.first = index * sides;
    part.sides = clamp(Patch::sides - part.first, 0, sides);
    index -= (Patch::sides + sides - 1) / sides;
  }
  for (int s = part.first; s < part.first + part.sides; s++) {
    int inner = inner_segments(patch, s);
    // a side's last point is the next side's first in a whole patch, and the inner edge's points are the inside's
    part.ring_vertices += patch.ring0[s] + (whole ? 0 : inner + 2);
    part.ring_triangles += patch.ring0[s] + inner;
  }
  part.vertices = part.ring_vertices;
  part.primitives = part.ring_triangles;
  if (whole || !part.sides)
    take_inside(patch, index, whole, templates, part);
}

// `domain`: a patch's sides, or 2 for an isoline's
void
take_part(int domain, int index, device const uint *templates, thread tess_part &part) {
  if (domain == 4)
    return take_part<quad_patch>(index, templates, part);
  if (domain == 3)
    return take_part<tri_patch>(index, templates, part);
  int segments = part.patch.ring0[0], lines = part_line_vertices / (segments + 1);
  part.first = index * lines;
  lines = min(part.patch.n[0] - part.first, lines);
  part.vertices = lines * (segments + 1);
  part.primitives = part.corners == 1 ? part.vertices : lines * segments;
}

// which of a patch's points a vertex is: point i of ring k's side s, or for k = 1 of a quad point (s, i) of the
// inside factors' grid
struct tess_place {
  int k, s, i;
};

float2
point(quad_patch patch, tess_place p) {
  return p.k ? float2(uint2(place(patch.in[0], p.s), place(patch.in[1], p.i))) / 65536.0f : point(patch.side(0, p.s), p.i);
}

float2
point(tri_patch patch, tess_place p) {
  return point(patch.side(p.k, p.s), p.i);
}

tess_place
inside_point(quad_patch, tess_part part, int i, device const uint *) {
  int row = part.cells[0] + 1;
  return {1, part.at[0] + i % row, part.at[1] + i / row};
}

tess_place
inside_point(tri_patch, tess_part part, int i, device const uint *templates) {
  uint code = templates[part.meshlet.vertices + i];
  return {int(code & 0xff), int(code >> 8 & 0xff), int(code >> 16)};
}

// the inside's point of number `i` (number)
tess_place
numbered_point(quad_patch patch, int i) {
  int row = patch.n[0] - 2;
  return {1, 1 + i % row, 1 + i / row};
}

tess_place
numbered_point(tri_patch patch, int i) {
  int k = 1, m = patch.n - 3;
  for (; m > 0 && i >= 3 * m; m -= 2, k++)
    i -= 3 * m;
  return {k, m > 0 ? i / m : 0, m > 0 ? i % m : 0};
}

// ring 1's point i of side s
tess_place
ring1_point(quad_patch patch, int s, int i) {
  int u = patch.n[0] - 2, v = patch.n[1] - 2;
  return {1, of_side(1, 1 + i, u, u - i, s), of_side(v - i, 1, 1 + i, v, s)};
}

tess_place
ring1_point(tri_patch, int s, int i) {
  return {1, s, i};
}

template <typename Patch>
float2
part_point(tess_part part, int i, device const uint *templates) {
  Patch patch;
  patch_of(part.patch, patch);
  // the threads of a SIMD group choose points of ring 0 and of the inside, then place them together: a SIMD group
  // whose threads part runs what each of them does
  tess_place p;
  int s = part.first, inner = 0;
  int around = part.corners == 1 ? ring_number(patch, Patch::sides, 0) : part.ring_vertices;
  if (part.corners == 1) {
    i += part.first;
    s = 0;
  }
  if (i >= around) {
    p = part.corners == 1 ? numbered_point(patch, i - around) : inside_point(patch, part, i - around, templates);
  } else {
    // a side's last point is the next side's first, but in a part of some sides, which has each side's outer edge, then
    // its inner
    bool sides = part.corners != 1 && part.patch.sides;
    for (int points; i >= (points = (inner ? inner_segments(patch, s) : patch.segments(s)) + sides);) {
      i -= points;
      s += inner || !sides;
      inner ^= sides;
    }
    p = inner ? ring1_point(patch, s, i) : tess_place{0, s, i};
  }
  return point(patch, p);
}

// the two triangles of a quad's cell from grid point (a, b) to (a + 1, b + 1), as two grid points along each axis, a bit
// each: corner c's are bits 2c and 2c + 1. a ring's sides and the middle strip are cut into triangles as tess_zip joins
// them, seen from the side the cell is on, whose outer edge has m segments and whose cell it is the c'th of
uint
cell_triangle(quad_patch patch, int a, int b, int t) {
  int a1 = patch.n[0] - 2 - a, b1 = patch.n[1] - 2 - b, k = min(min(a, a1), min(b, b1));
  bool along_u = b == k && b1 == k && patch.n[0] > patch.n[1], along_v = a == k && a1 == k && patch.n[0] <= patch.n[1];
  int s = along_u;
  bool turned;
  if (along_u || along_v) {
    turned = along_v && !(patch.n[1] & 1) && b1 - k == (patch.n[1] - 2 * k) / 2 - 1;
  } else {
    // the sides the cell is on, a bit each
    uint on = uint(a == k) | uint(b == k) << 1 | uint(a1 == k) << 2 | uint(b1 == k) << 3;
    s = on & 1 ? 0 : on & 2 ? 1 : on & 4 ? 2 : 3;
    int c = of_side(b1, a, b, a1, s) - k;
    // a ring's corner cell has a triangle of the side that starts there and one of the side that ends there
    int before = (s + 3) & 3, after = (s + 1) & 3;
    if (c == 0 && on >> before & 1)
      s = t ? before : s;
    else if (c == patch.points_along(s) - 2 - 2 * k && on >> after & 1)
      s = t ? s : after;
    int m = patch.points_along(s) - 1 - 2 * k;
    c = of_side(b1, a, b, a1, s) - k;
    turned = c - 1 < (m - 1) / 2 && c < m - 1;
    if (c == 0)
      t = 1;
    else if (c == m - 1)
      t = 0;
  }
  // the cell's points seen from the side: along it (1) and inward (2). the outer step, or the inner one, which starts
  // on the inner edge
  uint seen = turned ? (t ? 0x34 : 0x32) : (t ? 0x36 : 0x24);
  // each side's own axes, turned to the grid's
  uint along = seen & 0x15, inward = seen >> 1 & 0x15;
  uint u = s == 0 ? inward : s == 1 ? along : s == 2 ? inward ^ 0x15 : along ^ 0x15;
  uint v = s == 0 ? along ^ 0x15 : s == 1 ? inward : s == 2 ? along : inward ^ 0x15;
  return u | v << 1;
}

short3
inside_triangle(quad_patch patch, tess_part part, int t, device const uint *) {
  int cell = t >> 1, x = cell % part.cells[0], y = cell / part.cells[0], row = part.cells[0] + 1;
  uint corners = cell_triangle(patch, part.at[0] + x, part.at[1] + y, t & 1);
  int at = y * row + x;
  return short3(at + (corners & 1) + (corners >> 1 & 1) * row, at + (corners >> 2 & 1) + (corners >> 3 & 1) * row,
                at + (corners >> 4 & 1) + (corners >> 5 & 1) * row);
}

short3
inside_triangle(tri_patch, tess_part part, int t, device const uint *templates) {
  uint word = templates[part.meshlet.triangles + t];
  return short3(word & 0xff, word >> 8 & 0xff, word >> 16 & 0xff);
}

template <typename Patch>
short3
part_triangle(tess_part part, int t, device const uint *templates) {
  Patch patch;
  patch_of(part.patch, patch);
  if (t >= part.ring_triangles) {
    short3 inside = inside_triangle(patch, part, t - part.ring_triangles, templates);
    int base = part.ring_vertices;
    return short3(base + inside[0], base + inside[1], base + inside[2]);
  }
  bool whole = !part.patch.sides;
  int s = part.first, base = 0, inner = inner_segments(patch, s);
  while (t >= patch.segments(s) + inner) {
    t -= patch.segments(s) + inner;
    base += patch.segments(s) + inner + 2;
    inner = inner_segments(patch, ++s);
  }
  tess_step step = ring_step(templates, inner, patch.segments(s), t);
  // the edges' points before and after the step
  int o = whole ? patch.number(0, s, step.o) : base + step.o, i = whole ? patch.number(1, s, step.i) : base + patch.segments(s) + 1 + step.i;
  int next = !whole ? (step.inner ? i : o) + 1 : step.inner ? patch.number(1, s, step.i + 1) : patch.number(0, s, step.o + 1);
  return step.inner ? short3(i, o, next) : short3(o, next, i);
}

void generate_workload_quad(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, int partition,
    float in0, float in1, float out0, float out1, float out2, float out3
) asm("mullion.generate_workload.quad");

void
generate_workload_quad(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, int partition,
    float in0, float in1, float out0, float out1, float out2, float out3
) {
  quad_patch patch;
  tess_output out = {(object_data tess_workload *)out_buffer, out_next, capacity, patch_index};
  if (make_patch(patch, partitioning(partition), in0, in1, out0, out1, out2, out3))
    emit_workloads(patch, out);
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
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, int partition,
    float in, float out0, float out1, float out2
) asm("mullion.generate_workload.triangle");

void
generate_workload_triangle(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, int partition,
    float in, float out0, float out1, float out2
) {
  tri_patch patch;
  tess_output out = {(object_data tess_workload *)out_buffer, out_next, capacity, patch_index};
  if (make_patch(patch, partitioning(partition), in, out0, out1, out2))
    emit_workloads(patch, out);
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
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, int partition,
    float density, float detail
) asm("mullion.generate_workload.isoline");

void
generate_workload_isoline(
    int patch_index, thread int *out_next, object_data int *out_buffer, int capacity, int partition,
    float density, float detail
) {
  isoline_patch patch;
  if (!make_patch(patch, partitioning(partition), density, detail))
    return;
  tess_output out = {(object_data tess_workload *)out_buffer, out_next, capacity, patch_index};
  tess_factor along = patch.along, across = patch.across;
  int lines = patch.lines, last = patch.segments;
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
};

// the workload's vertices are its edges' points, in order
domain_location
workload_vertex(object_data tess_workload &workload, int index) {
  domain_location ret{float2(0), false, false};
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
// not numbered as a vertex is, and a part has more primitives than vertices
struct tess_kept {
  threadgroup uint *behind, *layers, *viewports;
  // of a part's primitives: their patch's number, which the pixel shader reads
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

// a mesh threadgroup that makes part `index` of a patch, from its record: `out` gets what its threads take of it
// (tess_part), and the call returns its vertices. thread `lane` makes the vertices and the primitives numbered lane,
// lane + 32 and so on
[[maybe_unused]] int take_part(
    object_data int *record, int domain, int index, int corners, device const uint *templates, thread int *out
) asm("mullion.take_part");

int
take_part(object_data int *record, int domain, int index, int corners, device const uint *templates, thread int *out) {
  tess_part part = {};
  part.patch = *(object_data tess_record *)record;
  part.corners = corners;
  take_part(domain, index, templates, part);
  *(thread tess_part *)out = part;
  return part.vertices;
}

// the domain location of the part's vertex i
[[maybe_unused]] float2 get_part_point(thread int *data, int domain, int i, device const uint *templates) asm("mullion.get_part_point");

float2
get_part_point(thread int *data, int domain, int i, device const uint *templates) {
  tess_part part = *(thread tess_part *)data;
  if (domain == 4)
    return part_point<quad_patch>(part, i, templates);
  if (domain == 3)
    return part_point<tri_patch>(part, i, templates);
  int row = part.patch.ring0[0] + 1;
  tess_factor along = {part.patch.factor[0], bool(part.patch.odd & 1)}, across = {part.patch.factor[1], bool(part.patch.odd >> 1)};
  return float2(uint2(place(along, i % row), place(across, part.first + i / row))) / 65536.0f;
}

void
put_triangle(Mesh mesh, tess_kept kept, int n, short3 triangle, short ccw_xor) {
  mesh.set_index(n * 3, triangle[0]);
  mesh.set_index(n * 3 + (1 ^ ccw_xor), triangle[1]);
  mesh.set_index(n * 3 + (2 ^ ccw_xor), triangle[2]);
  set_outputs(mesh, kept, n, triangle[0], triangle[1], triangle[2]);
}

[[maybe_unused]] void generate_part(
    thread int *data, int domain, int lane, int ccw, Mesh mesh, uint patch_id, device const uint *templates,
    threadgroup uint *behind, threadgroup uint *layers = nullptr, threadgroup uint *viewports = nullptr
) asm("mullion.domain_generate_part");

void
generate_part(
    thread int *data, int domain, int lane, int ccw, Mesh mesh, uint patch_id, device const uint *templates,
    threadgroup uint *behind, threadgroup uint *layers, threadgroup uint *viewports
) {
  tess_part part = *(thread tess_part *)data;
  tess_kept kept = {behind, layers, viewports, true, patch_id};
  int segments = part.patch.ring0[0];
  for (int n = lane; n < part.primitives; n += 32) {
    if (part.corners == 3) {
      put_triangle(mesh, kept, n, domain == 4 ? part_triangle<quad_patch>(part, n, templates)
                                              : part_triangle<tri_patch>(part, n, templates), ccw ? 3 : 0);
    } else {
      // a line's segments, or points
      int at = part.corners == 2 ? n + n / segments : n;
      for (int c = 0; c < part.corners; c++)
        mesh.set_index(n * part.corners + c, at + c);
      set_outputs(mesh, kept, n, at, at + part.corners - 1, at);
    }
  }
  if (lane == 0)
    mesh.set_primitive_count(part.primitives);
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
