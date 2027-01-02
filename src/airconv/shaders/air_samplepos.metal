#include <metal_stdlib>

using namespace metal;

// D3D11.3 19.2.4. use the same packed offsets as SetSamplePositions. on indirect-capable pipelines
// Metal shader validation rejects even in-range loads from a shader-global array.
static uint sample_byte(int2 p) {
    return ((p.y & 15) << 4) | (p.x & 15);
}

static uint four_samples(int2 a, int2 b, int2 c, int2 d) {
    return sample_byte(a) | sample_byte(b) << 8 | sample_byte(c) << 16 | sample_byte(d) << 24;
}

static float2 offset(uint word, uint index) {
    uint at = word >> ((index & 3) * 8);
    return float2(int(at << 28) >> 28, int(at << 24) >> 28) / 16;
}

float2 sample_pos(uint sample_count, uint index) asm("mullion.sample_pos.i32");

float2 sample_pos(uint sample_count, uint index) {
    // "If sampleIndex is out of bounds a zero vector is returned." (D3D11.3 22.4.22)
    if (index >= sample_count)
        return 0;
    switch (sample_count) {
    case 2:
        return offset(sample_byte({4, 4}) | sample_byte({-4, -4}) << 8, index & 1);
    case 4:
        return offset(four_samples({-2, -6}, {6, -2}, {-6, 2}, {2, 6}), index);
    case 8: {
        uint2 pattern(four_samples({1, -3}, {-1, 3}, {5, 1}, {-3, -5}),
                      four_samples({-5, 5}, {-7, -1}, {3, 7}, {7, -7}));
        return offset(pattern[index / 4], index);
    }
    case 16: {
        uint4 pattern(four_samples({1, 1}, {-1, -3}, {-3, 2}, {4, -1}),
                      four_samples({-5, -2}, {2, 5}, {5, 3}, {3, -5}),
                      four_samples({-2, 6}, {0, -7}, {-4, -6}, {-6, 4}),
                      four_samples({-8, 0}, {7, -4}, {6, 7}, {-7, -8}));
        return offset(pattern[index / 4], index);
    }
    default:
        return 0;
    }
}

float2 forced_sample_pos(uint count, uint index, uint programmed, uint4 pattern) asm("mullion.forced_sample_pos.i32");

float2 forced_sample_pos(uint count, uint index, uint programmed, uint4 pattern) {
    if (programmed != count || index >= count)
        return sample_pos(count, index);
    return offset(pattern[index / 4], index);
}

uint forced_coverage(
    float2 position, float2 c0, float2 c1, float2 c2, float2 c3, float2 c4, uint count, uint programmed, uint4 pattern
) asm("mullion.forced_coverage.i32");

// the samples of the pattern of `count` (forced_sample_pos) in the pixel at `position` that the convex polygon of
// corners c0 to c4 in the window covers (the last repeated where it has fewer): each sample inside every edge, or on one
// that is a top or left edge (D3D11.3 3.4.2.1), with the corners snapped to a 256th of a pixel. the polygon is first
// clipped to a box 2^17 pixels from the origin, past every viewport (15.6: 16384 or less) and its guard band, as a
// rasterizer clips to its guard band: what it covers there is the same, and the edge functions are exact in 64 bits.
// an edge of no length tests nothing; a polygon of no area, or with a corner not finite, covers no sample
uint forced_coverage(
    float2 position, float2 c0, float2 c1, float2 c2, float2 c3, float2 c4, uint count, uint programmed, uint4 pattern
) {
    const float far = 1 << 17;
    float2 a[9] = {c0, c1, c2, c3, c4}, b[9];
    uint n = 5;
    // by the exponent's bits, which fast math leaves defined where it does not isfinite (MSL 8.1)
    for (uint k = 0; k < 5; k++)
        if (any((as_type<uint2>(a[k]) & 0x7f800000) == 0x7f800000))
            return 0;
    for (uint plane = 0; plane < 4; plane++) {
        uint axis = plane & 1, m = 0;
        float sign = plane < 2 ? 1 : -1;
        for (uint k = 0; k < n; k++) {
            float2 from = a[k], to = a[(k + 1) % n];
            float df = far - sign * from[axis], dt = far - sign * to[axis];
            if (df >= 0)
                b[m++] = from;
            // stepped from the end nearer the plane: from a far one (15.16.1: up to 3.4e34) the step rounds to the
            // whole edge, and the corner lands off the plane
            if ((df >= 0) != (dt >= 0))
                b[m++] = fabs(df) < fabs(dt) ? from + (to - from) * (df / (df - dt)) : to + (from - to) * (dt / (dt - df));
        }
        for (uint k = 0; k < m; k++)
            a[k] = b[k];
        n = m;
    }
    long2 p[9];
    long area = 0;
    for (uint k = 0; k < n; k++)
        p[k] = long2(rint(a[k] * 256));
    for (uint k = 0; k < n; k++)
        area += p[k].x * p[(k + 1) % n].y - p[(k + 1) % n].x * p[k].y;
    if (area == 0)
        return 0;
    // the edges turned to run with a positive area, as a triangle of negative area is taken with two corners swapped
    long turn = area > 0 ? 1 : -1;
    long2 center = long2(floor(position)) * 256 + 128;
    uint mask = 0;
    for (uint i = 0; i < count; i++) {
        long2 s = center + long2(forced_sample_pos(count, i, programmed, pattern) * 256);
        bool inside = true;
        for (uint k = 0; k < n; k++) {
            long2 from = p[k], d = (p[(k + 1) % n] - from) * turn;
            if (d.x == 0 && d.y == 0)
                continue;
            long e = d.x * (s.y - from.y) - d.y * (s.x - from.x);
            inside = inside && (e > 0 || (e == 0 && (d.y < 0 || (d.y == 0 && d.x > 0))));
        }
        mask |= uint(inside) << i;
    }
    return mask;
}
