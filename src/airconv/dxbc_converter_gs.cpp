#include "air_operations.hpp"
#include "air_signature.hpp"
#include "airconv_error.hpp"
#include "dxbc_converter.hpp"
#include "nt/air_builder.hpp"
#include "nt/dxbc_converter_base.hpp"
#include "tessellation_limits.hpp"
#include "llvm/IR/Constants.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/AtomicOrdering.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <optional>
#include <utility>

namespace mullion::dxbc {

using namespace microsoft;

// the vertices of an input primitive
static uint32_t
vertices_per_primitive(D3D10_SB_PRIMITIVE primitive) {
  switch (primitive) {
  case D3D10_SB_PRIMITIVE_POINT:
    return 1;
  case D3D10_SB_PRIMITIVE_LINE:
    return 2;
  case D3D10_SB_PRIMITIVE_TRIANGLE:
    return 3;
  case D3D10_SB_PRIMITIVE_LINE_ADJ:
    return 4;
  case D3D10_SB_PRIMITIVE_TRIANGLE_ADJ:
    return 6;
  default:
    return primitive >= D3D11_SB_PRIMITIVE_1_CONTROL_POINT_PATCH && primitive <= D3D11_SB_PRIMITIVE_32_CONTROL_POINT_PATCH
               ? uint32_t(primitive) - uint32_t(D3D11_SB_PRIMITIVE_1_CONTROL_POINT_PATCH) + 1
               : 0;
  }
}

// an object threadgroup's warp (SM50GeometryWarp): how far on the next starts, its whole primitives, and the vertices
// of one
std::tuple<uint32_t, uint32_t, uint32_t>
get_vertex_primitive_count_in_warp(D3D10_SB_PRIMITIVE primitive, bool strip, uint32_t registers) {
  auto per_primitive = vertices_per_primitive(primitive);
  auto warp = SM50GeometryWarp(per_primitive ? per_primitive : 1, strip, registers);
  return {warp.vertices, warp.primitives, per_primitive};
}

// MULLION_AIRCONV_SKIP=gs-packing: every geometry shader invocation is a mesh threadgroup of its own, as before
// several shared one (it is in the shader cache's key)
static bool
gs_packing_skipped() {
  static const bool skipped = [] {
    auto names = getenv("MULLION_AIRCONV_SKIP") ?: getenv("DXMT_AIRCONV_SKIP");
    return names && strstr(names, "gs-packing");
  }();
  return skipped;
}

// a mesh threadgroup runs several invocations, a thread each, each with slots of its own in the mesh: as many vertices
// as the rasterized stream takes of it, and as many primitives (a strip's are fewer). they are as many as the mesh
// holds: 256 vertices and 512 primitives, and no more bytes than the draw's mesh budget counts a mesh threadgroup
// (get_gs_max_object_threadgroups: 16 KB), each vertex its position, varyings and clip distances and each primitive
// four words of what it carries (its culling, viewport, render target and primitive ID). a shader of points, or of no
// output topology, runs one: packed points drew wrong on an M1 (d3d12_geometry_oversize, d3d10_draw)
uint32_t
geometry_mesh_invocations(const SM50ShaderInternal *pShaderInternal) {
  constexpr uint32_t most = SM50_GEOMETRY_WARP_THREADS, mesh_bytes = 16 * 1024;
  auto topology = pShaderInternal->gs_output_topology;
  uint32_t vertices = std::min<uint32_t>(pShaderInternal->gs_max_vertex_output, 256);
  if (gs_packing_skipped() || !vertices ||
      (topology != D3D10_SB_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP && topology != D3D10_SB_PRIMITIVE_TOPOLOGY_LINESTRIP))
    return 1;
  uint32_t vertex_size = sizeof(float[4]) + pShaderInternal->num_mesh_vertex_data * sizeof(float) +
                         pShaderInternal->clip_distance_scalars.size() * sizeof(float);
  uint32_t invocations = most;
  while (invocations > 1 && (invocations * vertices > 256 || invocations * vertices > 512 ||
                             mesh_size(invocations * vertices, vertex_size, 4 * invocations * vertices) > mesh_bytes))
    invocations--;
  return invocations;
}

uint32_t
geometry_mesh_invocations(const SM50ShaderInternal *pShaderInternal, SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs) {
  SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *pso_data = nullptr;
  args_get_data<SM50_SHADER_PSO_GEOMETRY_SHADER, SM50_SHADER_PSO_GEOMETRY_SHADER_DATA>(pArgs, &pso_data);
  SM50_SHADER_STREAM_OUTPUT_DATA *so = nullptr;
  args_get_data<SM50_SHADER_STREAM_OUTPUT, SM50_SHADER_STREAM_OUTPUT_DATA>(pArgs, &so);
  return SM50GeometryMeshInvocations(
      geometry_mesh_invocations(pShaderInternal),
      pso_data && (pso_data->conservative || pso_data->diamond_lines || pso_data->depth_bias), so
  );
}

std::optional<std::array<uint32_t, 4>>
fixed_stream_primitives(const SM50ShaderInternal *pShaderInternal) {
  uint32_t per_primitive = pShaderInternal->gs_output_topology == D3D10_SB_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ? 3
                           : pShaderInternal->gs_output_topology == D3D10_SB_PRIMITIVE_TOPOLOGY_LINESTRIP   ? 2
                                                                                                         : 1;
  // per stream, the primitives completed and the vertices of the strip so far, as the shader's emits count them; and
  // the vertices emitted, which past the declared most leave what becomes of the rest to the converter
  std::array<uint32_t, 4> primitives{}, strip{};
  uint32_t emitted = 0;
  bool fixed = true;
  std::vector<const BasicBlock *> seen;
  for (auto block = pShaderInternal->entry(); block;) {
    // a block reached again loops
    if (std::ranges::find(seen, block) != seen.end())
      return {};
    seen.push_back(block);
    block->instructions.for_each(patterns{
        [&](const InstEmit &emit) {
          emitted++;
          if (emit.stream >= 4)
            return;
          if (++strip[emit.stream] >= per_primitive)
            primitives[emit.stream]++;
        },
        [&](const InstCut &cut) {
          if (cut.stream < 4)
            strip[cut.stream] = 0;
        },
        [](const auto &) {},
    });
    const BasicBlock *next = nullptr;
    std::visit(
        patterns{
            [&](const BasicBlockUnconditionalBranch &branch) { next = branch.target; },
            [](const BasicBlockReturn &) {},
            [&](const auto &) { fixed = false; },
        },
        block->target
    );
    if (!fixed)
      return {};
    block = const_cast<BasicBlock *>(next);
  }
  if (emitted > pShaderInternal->gs_max_vertex_output)
    return {};
  return primitives;
}

// the sum of `term` over [from, to), 32-bit
template <typename Term>
static pvalue
prefix_sum(llvm::IRBuilder<> &builder, pvalue from, pvalue to, Term term) {
  auto &context = builder.getContext();
  auto function = builder.GetInsertBlock()->getParent();
  auto head = builder.GetInsertBlock();
  auto loop = llvm::BasicBlock::Create(context, "prefix", function);
  auto done = llvm::BasicBlock::Create(context, "prefixed", function);
  builder.CreateCondBr(builder.CreateICmpULT(from, to), loop, done);
  builder.SetInsertPoint(loop);
  auto j = builder.CreatePHI(builder.getInt32Ty(), 2), sum = builder.CreatePHI(builder.getInt32Ty(), 2);
  j->addIncoming(from, head);
  sum->addIncoming(builder.getInt32(0), head);
  auto next_sum = builder.CreateAdd(sum, term(j)), next_j = builder.CreateAdd(j, builder.getInt32(1));
  j->addIncoming(next_j, builder.GetInsertBlock());
  sum->addIncoming(next_sum, builder.GetInsertBlock());
  builder.CreateCondBr(builder.CreateICmpULT(next_j, to), loop, done);
  auto tail = builder.GetInsertBlock();
  builder.SetInsertPoint(done);
  auto total = builder.CreatePHI(builder.getInt32Ty(), 2);
  total->addIncoming(builder.getInt32(0), head);
  total->addIncoming(next_sum, tail);
  return total;
}

// SM50_STREAM_OUTPUT_TARGETS, and where a draw's scratch area keeps what (airconv_public.h)
llvm::StructType *
stream_output_targets_type(llvm::LLVMContext &context, air::AirType &types) {
  auto qwords = llvm::ArrayType::get(types._long, 4);
  return llvm::StructType::get(context, {qwords, qwords, qwords, types._long, types._int, types._int, qwords});
}

// a stream's statistics query, if one is active (`address`): the primitives written and those that would have been
static void
add_stream_output_statistics(llvm::IRBuilder<> &builder, air::AirType &types, pvalue address, pvalue written, pvalue needed) {
  auto &context = builder.getContext();
  auto function = builder.GetInsertBlock()->getParent();
  auto yes = llvm::BasicBlock::Create(context, "so_statistics", function), no = llvm::BasicBlock::Create(context, "so_counted", function);
  builder.CreateCondBr(builder.CreateICmpNE(address, builder.getInt64(0)), yes, no);
  builder.SetInsertPoint(yes);
  auto data = builder.CreateIntToPtr(address, types._long->getPointerTo((uint32_t)air::AddressSpace::device));
  pvalue values[2] = {written, needed};
  for (uint32_t i = 0; i < 2; i++) {
    auto ptr = builder.CreateConstInBoundsGEP1_32(types._long, data, i);
    builder.CreateStore(builder.CreateAdd(builder.CreateLoad(types._long, ptr), values[i]), ptr);
  }
  builder.CreateBr(no);
  builder.SetInsertPoint(no);
}
constexpr uint32_t kStreamOutputTotals = 8; // after the 4 filled sizes, in 32-bit words
// per stream, the totals of each block of object threadgroups (SM50_STREAM_OUTPUT_BLOCK_SHIFT) follow the groups'
// totals, so a group adds up the blocks before its own and its block's groups before it, not every group before it;
// then each invocation's counts
constexpr uint32_t kStreamOutputBlockShift = SM50_STREAM_OUTPUT_BLOCK_SHIFT;

static pvalue
stream_output_blocks(llvm::IRBuilder<> &builder, pvalue groups) {
  return builder.CreateAdd(builder.getInt32(kStreamOutputTotals), builder.CreateMul(groups, builder.getInt32(4)));
}

static pvalue
stream_output_counts(llvm::IRBuilder<> &builder, pvalue groups) {
  auto blocks = builder.CreateLShr(
      builder.CreateAdd(groups, builder.getInt32((1u << kStreamOutputBlockShift) - 1)), kStreamOutputBlockShift
  );
  return builder.CreateAdd(stream_output_blocks(builder, groups), builder.CreateMul(blocks, builder.getInt32(4)));
}
// the last words of the payload, of a vertex shader of `registers` output registers (SM50GeometryPayloadSize): the
// primitives each stream wrote before the object threadgroup's, 64 bits each as the counters they end in are
// (D3D11.3 14.5)
static uint32_t
payload_stream_output_base(uint32_t registers) {
  return SM50GeometryPayloadSize(registers) / 4 - 8;
}
// what a strip's primitives need from before their object threadgroup: the whole primitives there, and how far into
// its strip the group starts
constexpr uint32_t kPayloadPrimitivesBefore = 3;
static uint32_t
payload_strip_offset(uint32_t registers) {
  return payload_stream_output_base(registers) - 1;
}

// a strip primitive's parity counts from its strip's start: the last invalid primitive below it in the group (a cut),
// else the group's offset in its strip
static pvalue
strip_parity(llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, pvalue valid, pvalue primitive, pvalue carry) {
  auto one = builder.getInt32(1);
  auto invalid_below = builder.CreateAnd(builder.CreateNot(valid), builder.CreateSub(builder.CreateShl(one, primitive), one));
  auto start = builder.CreateSub(builder.getInt32(32), air.CreateCountZero(invalid_below, false));
  return builder.CreateAnd(
      builder.CreateSelect(
          builder.CreateICmpEQ(invalid_below, builder.getInt32(0)), builder.CreateAdd(primitive, carry),
          builder.CreateSub(primitive, start)
      ),
      one
  );
}

uint32_t
stream_output_input(air::FunctionSignatureBuilder &signature, llvm::LLVMContext &context, air::AirType &types) {
  return signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = {},
      .location_index = SM50_BINDING_INDEX_STREAM_OUTPUT0,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .type = air::MSLWhateverStruct{"stream_output_targets", stream_output_targets_type(context, types)},
      .raster_order_group = {}
  });
}

// the pixels whose squares the polygon `window` touches: the polygon grown by the square (its Minkowski sum), whose
// corners are the polygon's, each moved to the square's corners between its edges' outward normals. a 256th of a
// pixel more than half, the uncertainty tier 2 has room for, takes the squares that only touch it; as the corners
// are snapped to a 256th, so are the hull's. walked with the polygon's area positive, the normals turn through
// the square's quadrants once, so the polygon's n corners and the square's 4 make n + 4 points, some repeated: a
// corner repeated, or an edge along an axis, adds a point of its own again. a segment's two ends turn half a
// turn each, and a point all of it at its first corner
static std::vector<std::array<pvalue, 2>>
conservative_hull_points(
    llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, const pvalue (&window)[SM50_CONSERVATIVE_CORNERS][2],
    pvalue polygon_area, pvalue clockwise
) {
  auto f = [&](double v) { return air.getFloat(v); };
  auto add = [&](pvalue a, pvalue b) { return builder.CreateFAdd(a, b); };
  auto sub = [&](pvalue a, pvalue b) { return builder.CreateFSub(a, b); };
  std::vector<std::array<pvalue, 2>> points;
  const double half = 0.5 + 1.0 / 256;
  const uint32_t n = SM50_CONSERVATIVE_CORNERS;
  auto positive = builder.CreateFCmpOGE(polygon_area, f(0));
  std::array<pvalue, 2> corner[n];
  for (uint32_t k = 0; k < n; k++)
    for (uint32_t axis = 0; axis < 2; axis++)
      corner[k][axis] = builder.CreateSelect(positive, window[k][axis], window[(n - k) % n][axis]);
  // the square's corners by quadrant of the normals they lie along, turning as the normals do
  const double square[4][2] = {{half, half}, {-half, half}, {-half, -half}, {half, -half}};
  // each edge's quadrant; an edge of no length (a repeated corner) takes the one before it with a length, so its
  // corner adds no turn
  auto i32 = [&](uint32_t v) { return builder.getInt32(v); };
  pvalue own[n], none[n], quadrant[n], carried = i32(0);
  for (uint32_t k = 0; k < n; k++) {
    auto &a = corner[k], &b = corner[(k + 1) % n];
    auto dx = sub(b[0], a[0]), dy = sub(b[1], a[1]);
    // the outward normal (dy, -dx)
    auto right = builder.CreateFCmpOGE(dy, f(0)), up = builder.CreateFCmpOGE(builder.CreateFNeg(dx), f(0));
    own[k] = builder.CreateSelect(right, builder.CreateSelect(up, i32(0), i32(3)), builder.CreateSelect(up, i32(1), i32(2)));
    none[k] = builder.CreateAnd(builder.CreateFCmpOEQ(dx, f(0)), builder.CreateFCmpOEQ(dy, f(0)));
    carried = builder.CreateSelect(none[k], carried, own[k]);
  }
  for (uint32_t k = 0; k < n; k++)
    carried = quadrant[k] = builder.CreateSelect(none[k], carried, own[k]);
  // corner k (between edges k - 1 and k) takes the square's corners from its incoming edge's quadrant on: one more
  // than the quadrants the normal turns there
  pvalue first[n], start[n + 1], turned = i32(0);
  start[0] = i32(0);
  for (uint32_t k = 0; k < n; k++) {
    first[k] = quadrant[(k + n - 1) % n];
    auto turns = builder.CreateAnd(builder.CreateSub(quadrant[k], first[k]), i32(3));
    turned = builder.CreateAdd(turned, turns);
    start[k + 1] = builder.CreateAdd(start[k], builder.CreateAdd(turns, i32(1)));
  }
  // a point (or a polygon of no edges' turn) takes the whole square at its first corner
  auto whole = builder.CreateICmpEQ(turned, i32(0));
  for (uint32_t k = 1; k <= n; k++)
    start[k] = builder.CreateSelect(whole, builder.CreateAdd(start[k], i32(4)), start[k]);
  for (uint32_t v = 0; v < SM50_CONSERVATIVE_HULL_POINTS; v++) {
    // the corner whose points v is among, and which of them
    pvalue at[2] = {corner[0][0], corner[0][1]}, from = first[0], begin = i32(0);
    for (uint32_t k = 1; k < n; k++) {
      auto past = builder.CreateICmpUGE(i32(v), start[k]);
      at[0] = builder.CreateSelect(past, corner[k][0], at[0]), at[1] = builder.CreateSelect(past, corner[k][1], at[1]);
      from = builder.CreateSelect(past, first[k], from), begin = builder.CreateSelect(past, start[k], begin);
    }
    auto q = builder.CreateAnd(builder.CreateAdd(from, builder.CreateSub(i32(v), begin)), i32(3));
    pvalue offset[2] = {f(square[0][0]), f(square[0][1])};
    for (uint32_t c = 1; c < 4; c++) {
      auto is = builder.CreateICmpEQ(q, i32(c));
      offset[0] = builder.CreateSelect(is, f(square[c][0]), offset[0]);
      offset[1] = builder.CreateSelect(is, f(square[c][1]), offset[1]);
    }
    points.push_back({add(at[0], offset[0]), add(at[1], offset[1])});
  }
  // turning as the polygon does, or back where it is degenerate: the other way round from the first point
  auto turned_points = points;
  for (uint32_t v = 1; v < SM50_CONSERVATIVE_HULL_POINTS; v++)
    for (uint32_t axis = 0; axis < 2; axis++)
      points[v][axis] = builder.CreateSelect(
          clockwise, turned_points[v][axis], turned_points[SM50_CONSERVATIVE_HULL_POINTS - v][axis]
      );
  return points;
}

// the viewport an index selects: offset by the view's location under view instancing, and one past the last selects
// the first (D3D11.3 15.8.1, ViewInstancing.md)
static pvalue
viewport_slot(llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, pvalue index) {
  if (air.ViewViewport)
    index = builder.CreateAdd(index, air.ViewViewport);
  return builder.CreateSelect(builder.CreateICmpULT(index, builder.getInt32(SM50_VIEWPORTS)), index, builder.getInt32(0));
}

// a point of a target-independent rasterizer (SM50_SHADER_PSO_PIXEL_SHADER_DATA's forced_samples): its square, a pixel
// wide around its position snapped to a 256th of a pixel (D3D11.3 3.4.6), as the polygon the pixel shader tests
// samples against, and the hull of the pixels it touches as Metal's triangles, front facing as a point is. it is culled
// where its position is outside the view volume, or a NaN. what it interpolates is its own (conservative_weigh)
ConservativeTriangle
conservative_square(
    llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, air::AirType &types, pvalue clip, pvalue viewports,
    pvalue viewport_index
) {
  ConservativeTriangle out;
  out.point = true;
  auto f = [&](double v) { return air.getFloat(v); };
  auto at = [&](pvalue v, uint32_t i) { return builder.CreateExtractElement(v, i); };
  auto add = [&](pvalue a, pvalue b) { return builder.CreateFAdd(a, b); };
  auto sub = [&](pvalue a, pvalue b) { return builder.CreateFSub(a, b); };
  auto mul = [&](pvalue a, pvalue b) { return builder.CreateFMul(a, b); };
  auto div = [&](pvalue a, pvalue b) { return builder.CreateFDiv(a, b); };
  viewport_index = viewport_slot(builder, air, viewport_index);
  auto viewport = builder.CreateLoad(types._float4, builder.CreateGEP(types._float4, viewports, {viewport_index}));
  auto state = builder.CreateLoad(
      types._float4,
      builder.CreateGEP(types._float4, viewports, {builder.getInt32(offsetof(SM50_CONSERVATIVE_VIEWPORTS, state) / sizeof(float[4]))})
  );
  auto clips_depth = builder.CreateFCmpONE(at(state, 0), f(0)), counterclockwise = builder.CreateFCmpONE(at(state, 1), f(0));
  auto x = at(clip, 0), y = at(clip, 1), z = at(clip, 2), w = at(clip, 3);
  // inside -w <= x, y <= w with w above 0, and 0 <= z <= w where depth clips; a NaN compares false
  auto inside = builder.CreateFCmpOGT(w, f(0));
  for (auto c : {x, y})
    inside = builder.CreateAnd(inside, builder.CreateAnd(builder.CreateFCmpOLE(c, w), builder.CreateFCmpOGE(c, builder.CreateFNeg(w))));
  auto depth_in = builder.CreateAnd(builder.CreateFCmpOGE(z, f(0)), builder.CreateFCmpOLE(z, w));
  inside = builder.CreateAnd(inside, builder.CreateOr(builder.CreateNot(clips_depth), depth_in));
  out.culled = builder.CreateNot(inside);
  pvalue center[2] = {add(at(viewport, 0), mul(add(div(x, w), f(1)), mul(at(viewport, 2), f(0.5)))),
                      add(at(viewport, 1), mul(sub(f(1), div(y, w)), mul(at(viewport, 3), f(0.5))))};
  for (auto &c : center)
    c = div(air.CreateFPUnOp(llvm::air::AIRBuilder::rint, mul(c, f(256)), false), f(256));
  // the square turning clockwise in the window, its area positive; the last corner repeated
  const double square[SM50_CONSERVATIVE_CORNERS][2] = {{-0.5, -0.5}, {0.5, -0.5}, {0.5, 0.5}, {-0.5, 0.5}, {-0.5, 0.5}};
  for (uint32_t k = 0; k < SM50_CONSERVATIVE_CORNERS; k++)
    for (uint32_t axis = 0; axis < 2; axis++)
      out.window[k][axis] = add(center[axis], f(square[k][axis]));
  // a front face turns clockwise unless front faces turn counterclockwise (D3D11.3 15.12)
  out.hull_points =
      conservative_hull_points(builder, air, out.window, f(1), builder.CreateNot(counterclockwise));
  out.first_depth = div(z, w), out.viewport = viewport, out.degenerate = builder.getFalse();
  out.points = 0;
  return out;
}

// conservative rasterization of a triangle with corners at `clip`, through the viewport `viewport_index` of
// `viewports` (SM50_CONSERVATIVE_VIEWPORTS). the rasterizer takes the triangle as clipped, to the depth range when the
// pipeline clips depth (D3D11.3 15.5) and to before the eye when not: a polygon in the window of at most
// SM50_CONSERVATIVE_CORNERS corners, snapped to a 256th of a pixel, which the pixel shader tests pixels' squares
// against. Metal rasterizes one triangle around it, a little more than a pixel larger, so every sample of a pixel the
// polygon touches is inside and the pixel's shader runs once: the triangle's edges moved out, or where those meet far
// out (a sharp corner, a corner behind the eye) or there is no area, half of a box twice the polygon's. its points have
// a w of 1, so what Metal interpolates over them is linear in the window: an input over w and the plane's 1/w
// (SM50_CONSERVATIVE_RCP_W), from the corners' homogeneous barycentrics there, which hold behind the eye too. a polygon
// of no area takes the first corner's inputs and faces back ("degenerate triangles must be considered back facing",
// D3D12 conservative rasterization). with `hull` (one raster sample) Metal rasterizes instead the polygon grown by the
// square, SM50_CONSERVATIVE_HULL_POINTS points whose pixels are just those the polygon touches, which the pixel shader
// need not test; without `weigh` it leaves the points in hull_points for conservative_weigh
ConservativeTriangle
conservative_triangle(
    llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, air::AirType &types, pvalue const (&clip)[3],
    pvalue viewports, pvalue viewport_index, bool hull, bool weigh
) {
  using llvm::air::AIRBuilder;
  ConservativeTriangle out;
  auto f = [&](double v) { return air.getFloat(v); };
  auto at = [&](pvalue v, uint32_t i) { return builder.CreateExtractElement(v, i); };
  auto add = [&](pvalue a, pvalue b) { return builder.CreateFAdd(a, b); };
  auto sub = [&](pvalue a, pvalue b) { return builder.CreateFSub(a, b); };
  auto mul = [&](pvalue a, pvalue b) { return builder.CreateFMul(a, b); };
  auto div = [&](pvalue a, pvalue b) { return builder.CreateFDiv(a, b); };
  auto min = [&](pvalue a, pvalue b) { return air.CreateFPBinOp(AIRBuilder::fmin, a, b, false); };
  auto max = [&](pvalue a, pvalue b) { return air.CreateFPBinOp(AIRBuilder::fmax, a, b, false); };
  auto abs = [&](pvalue a) { return air.CreateFPUnOp(AIRBuilder::fabs, a, false); };
  viewport_index = viewport_slot(builder, air, viewport_index);
  auto viewport = builder.CreateLoad(types._float4, builder.CreateGEP(types._float4, viewports, {viewport_index}));
  auto state = builder.CreateLoad(
      types._float4,
      builder.CreateGEP(types._float4, viewports, {builder.getInt32(offsetof(SM50_CONSERVATIVE_VIEWPORTS, state) / sizeof(float[4]))})
  );
  auto clips_depth = builder.CreateFCmpONE(at(state, 0), f(0)), counterclockwise = builder.CreateFCmpONE(at(state, 1), f(0));
  // a corner this near the eye is behind it
  const double eye = 1e-6;
  // the planes the triangle is clipped to, z >= 0 and z <= w, or w above 0 (nothing for the second): Sutherland and
  // Hodgman's, each corner kept in order where it is inside and a corner made where an edge crosses, gathered into one
  // more than it had, the last repeated in those left (a repeated corner makes an edge of no length)
  std::vector<pvalue> polygon(std::begin(clip), std::end(clip));
  out.culled = builder.getFalse();
  for (uint32_t i = 0; i < 2; i++) {
    auto distance = [&](pvalue v) {
      return i ? builder.CreateSelect(clips_depth, sub(at(v, 3), at(v, 2)), f(1))
               : builder.CreateSelect(clips_depth, at(v, 2), sub(at(v, 3), f(eye)));
    };
    std::vector<pvalue> made, kept;
    for (size_t k = 0; k < polygon.size(); k++) {
      auto a = polygon[k], b = polygon[(k + 1) % polygon.size()];
      auto da = distance(a), db = distance(b);
      auto in_a = builder.CreateFCmpOGE(da, f(0)), in_b = builder.CreateFCmpOGE(db, f(0));
      made.push_back(a), kept.push_back(in_a);
      auto t = builder.CreateVectorSplat(4, div(da, sub(da, db)));
      made.push_back(builder.CreateFAdd(a, builder.CreateFMul(t, builder.CreateFSub(b, a))));
      kept.push_back(builder.CreateXor(in_a, in_b));
    }
    std::vector<pvalue> gathered(polygon.size() + 1, made[0]);
    pvalue count = builder.getInt32(0);
    for (size_t j = 0; j < made.size(); j++) {
      for (uint32_t s = 0; s < gathered.size(); s++)
        gathered[s] = builder.CreateSelect(
            builder.CreateAnd(kept[j], builder.CreateICmpULE(count, builder.getInt32(s))), made[j], gathered[s]
        );
      count = builder.CreateAdd(count, builder.CreateZExt(kept[j], builder.getInt32Ty()));
    }
    polygon = std::move(gathered);
    // nothing left by one plane is nothing, whatever the next keeps of the filler
    out.culled = builder.CreateOr(out.culled, builder.CreateICmpEQ(count, builder.getInt32(0)));
  }
  // the window, where pixels are squares a unit wide, and back
  auto window = [&](pvalue x, pvalue y) -> std::array<pvalue, 2> {
    return {add(at(viewport, 0), mul(add(x, f(1)), mul(at(viewport, 2), f(0.5)))),
            add(at(viewport, 1), mul(sub(f(1), y), mul(at(viewport, 3), f(0.5))))};
  };
  // twice the signed area, positive turning clockwise in the window
  auto area = [&](auto &points, size_t n) {
    pvalue sum = f(0);
    for (size_t k = 0; k < n; k++)
      sum = add(sum, sub(mul(points[k][0], points[(k + 1) % n][1]), mul(points[(k + 1) % n][0], points[k][1])));
    return sum;
  };
  // snapped as a rasterizer snaps them, to a 256th of a pixel: a polygon of no area after that is degenerate
  pvalue first_depth = nullptr;
  for (uint32_t k = 0; k < SM50_CONSERVATIVE_CORNERS; k++) {
    auto w = max(at(polygon[k], 3), f(eye));
    auto [x, y] = window(div(at(polygon[k], 0), w), div(at(polygon[k], 1), w));
    out.window[k][0] = x, out.window[k][1] = y;
    for (auto &c : out.window[k])
      c = div(air.CreateFPUnOp(AIRBuilder::rint, mul(c, f(256)), false), f(256));
    if (!k)
      first_depth = div(at(polygon[k], 2), w);
  }
  auto polygon_area = area(out.window, SM50_CONSERVATIVE_CORNERS);
  // the corners' homogeneous barycentrics at a point of the window: the inverse of the matrix of their x, y and w,
  // rows the cross products of its columns (Olano and Greer). they sum to the plane's 1/w there, and weigh the corners'
  // inputs over w; times each corner's w, its barycentrics in the window
  pvalue column[3][3];
  for (uint32_t j = 0; j < 3; j++)
    column[j][0] = at(clip[j], 0), column[j][1] = at(clip[j], 1), column[j][2] = at(clip[j], 3);
  pvalue row[3][3];
  for (uint32_t j = 0; j < 3; j++) {
    auto &a = column[(j + 1) % 3], &b = column[(j + 2) % 3];
    for (uint32_t c = 0; c < 3; c++)
      row[j][c] = sub(mul(a[(c + 1) % 3], b[(c + 2) % 3]), mul(a[(c + 2) % 3], b[(c + 1) % 3]));
  }
  auto det = add(add(mul(column[0][0], row[0][0]), mul(column[0][1], row[0][1])), mul(column[0][2], row[0][2]));
  auto degenerate = builder.CreateOr(builder.CreateFCmpOEQ(polygon_area, f(0)), builder.CreateFCmpOEQ(det, f(0)));
  // the box's half and the hull turn clockwise as the polygon does, or back where it is degenerate
  auto clockwise = builder.CreateSelect(degenerate, counterclockwise, builder.CreateFCmpOGT(polygon_area, f(0)));
  std::vector<std::array<pvalue, 2>> points;
  if (hull) {
    points = conservative_hull_points(builder, air, out.window, polygon_area, clockwise);
  } else {
    // the triangle's edges moved out by the square, where its corners are before the eye
    const double grow = 1 + 1.0 / 64;
    std::array<pvalue, 2> corner[3];
    pvalue before = builder.getTrue();
    for (uint32_t k = 0; k < 3; k++) {
      before = builder.CreateAnd(before, builder.CreateFCmpOGT(at(clip[k], 3), f(eye)));
      corner[k] = window(div(at(clip[k], 0), at(clip[k], 3)), div(at(clip[k], 1), at(clip[k], 3)));
    }
    auto inward = builder.CreateSelect(builder.CreateFCmpOGT(polygon_area, f(0)), f(1), f(-1));
    pvalue nx[3], ny[3], c[3];
    for (uint32_t i = 0; i < 3; i++) {
      auto &a = corner[i], &b = corner[(i + 1) % 3];
      nx[i] = mul(sub(a[1], b[1]), inward), ny[i] = mul(sub(b[0], a[0]), inward);
      c[i] = sub(add(mul(nx[i], a[0]), mul(ny[i], a[1])), mul(add(abs(nx[i]), abs(ny[i])), f(grow)));
    }
    std::array<pvalue, 2> moved[3];
    for (uint32_t k = 0; k < 3; k++) {
      uint32_t a = (k + 2) % 3, b = k; // the edges into and out of corner k
      auto d = sub(mul(nx[a], ny[b]), mul(ny[a], nx[b]));
      moved[k] = {div(sub(mul(c[a], ny[b]), mul(c[b], ny[a])), d), div(sub(mul(nx[a], c[b]), mul(nx[b], c[a])), d)};
    }
    // the box around the polygon, as much larger, and the half of the box twice its size that has it
    pvalue low[2], high[2];
    for (uint32_t axis = 0; axis < 2; axis++) {
      low[axis] = high[axis] = out.window[0][axis];
      for (uint32_t k = 1; k < SM50_CONSERVATIVE_CORNERS; k++)
        low[axis] = min(low[axis], out.window[k][axis]), high[axis] = max(high[axis], out.window[k][axis]);
      low[axis] = sub(low[axis], f(grow)), high[axis] = add(high[axis], f(grow));
    }
    auto width = sub(high[0], low[0]), height = sub(high[1], low[1]);
    std::array<pvalue, 2> box[3] = {
        {low[0], low[1]}, {add(low[0], mul(width, f(2))), low[1]}, {low[0], add(low[1], mul(height, f(2)))}
    };
    auto use_moved = builder.CreateAnd(
        builder.CreateAnd(before, builder.CreateNot(degenerate)),
        builder.CreateFCmpOLE(abs(area(moved, 3)), mul(mul(width, height), f(4)))
    );
    for (uint32_t u = 0; u < 3; u++) {
      uint32_t mirrored = u ? 3 - u : 0;
      std::array<pvalue, 2> point;
      for (uint32_t axis = 0; axis < 2; axis++)
        point[axis] = builder.CreateSelect(
            use_moved, moved[u][axis], builder.CreateSelect(clockwise, box[u][axis], box[mirrored][axis])
        );
      points.push_back(point);
    }
  }
  // what weighs a point of the window: the matrix's rows, the corners and the viewport
  for (uint32_t j = 0; j < 3; j++) {
    out.corners[j] = clip[j];
    for (uint32_t c = 0; c < 3; c++)
      out.row[j][c] = row[j][c];
  }
  out.det = det, out.degenerate = degenerate, out.first_depth = first_depth, out.viewport = viewport;
  out.hull_points = points;
  out.points = 0;
  if (!hull || weigh)
    for (auto &point : points)
      conservative_weigh(builder, air, out, point);
  return out;
}

// the point of a conservative triangle at `point` of the window: its weights of the corners, the plane's 1/w there and
// its position, as the triangle's next point
void
conservative_weigh(
    llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, ConservativeTriangle &out, const std::array<pvalue, 2> &point
) {
  auto f = [&](double v) { return air.getFloat(v); };
  auto at = [&](pvalue v, uint32_t i) { return builder.CreateExtractElement(v, i); };
  auto add = [&](pvalue a, pvalue b) { return builder.CreateFAdd(a, b); };
  auto sub = [&](pvalue a, pvalue b) { return builder.CreateFSub(a, b); };
  auto mul = [&](pvalue a, pvalue b) { return builder.CreateFMul(a, b); };
  auto div = [&](pvalue a, pvalue b) { return builder.CreateFDiv(a, b); };
  auto &viewport = out.viewport, &det = out.det, &degenerate = out.degenerate, &first_depth = out.first_depth;
  auto &row = out.row;
  auto &clip = out.corners;
  auto ndc = [&](pvalue x, pvalue y) -> std::array<pvalue, 2> {
    return {sub(div(sub(x, at(viewport, 0)), mul(at(viewport, 2), f(0.5))), f(1)),
            sub(f(1), div(sub(y, at(viewport, 1)), mul(at(viewport, 3), f(0.5))))};
  };
  uint32_t u = out.points++;
  auto [x, y] = ndc(point[0], point[1]);
  if (out.point) {
    for (uint32_t j = 0; j < 3; j++)
      out.over_w[u][j] = out.linear[u][j] = f(j == 0 ? 1.0 : 0.0);
    out.sum[u] = out.rcp_w[u] = f(1);
    pvalue position = llvm::UndefValue::get(llvm::FixedVectorType::get(builder.getFloatTy(), 4));
    position = builder.CreateInsertElement(position, x, uint64_t(0));
    position = builder.CreateInsertElement(position, y, uint64_t(1));
    position = builder.CreateInsertElement(position, first_depth, uint64_t(2));
    out.position[u] = builder.CreateInsertElement(position, f(1), uint64_t(3));
    return;
  }
  // in floats the window barycentrics sum to about 1, so what is blended is divided by their sum: a constant
  // input stays exact
  pvalue weight[3], linear[3], rcp_w = f(0), z = f(0), sum = f(0);
  for (uint32_t j = 0; j < 3; j++) {
    weight[j] = div(add(add(mul(row[j][0], x), mul(row[j][1], y)), row[j][2]), det);
    linear[j] = mul(weight[j], at(clip[j], 3));
    rcp_w = add(rcp_w, weight[j]);
    z = add(z, mul(weight[j], at(clip[j], 2)));
    sum = add(sum, linear[j]);
  }
  for (uint32_t j = 0; j < 3; j++) {
    auto first = f(j == 0 ? 1.0 : 0.0);
    out.over_w[u][j] = builder.CreateSelect(degenerate, first, weight[j]);
    out.linear[u][j] = builder.CreateSelect(degenerate, first, linear[j]);
  }
  out.sum[u] = builder.CreateSelect(degenerate, f(1), sum);
  out.rcp_w[u] = builder.CreateSelect(degenerate, f(1), div(rcp_w, sum));
  pvalue position = llvm::UndefValue::get(llvm::FixedVectorType::get(builder.getFloatTy(), 4));
  position = builder.CreateInsertElement(position, x, uint64_t(0));
  position = builder.CreateInsertElement(position, y, uint64_t(1));
  position = builder.CreateInsertElement(position, builder.CreateSelect(degenerate, first_depth, div(z, sum)), uint64_t(2));
  out.position[u] = builder.CreateInsertElement(position, f(1), uint64_t(3));

}

void
conservative_varyings(
    llvm::air::AIRBuilder &air, const ConservativeTriangle &triangle, uint32_t u, pvalue vertex, uint32_t at,
    bool barycentrics, bool window
) {
  auto &builder = air.builder;
  for (uint32_t i = 0; window && i < SM50_CONSERVATIVE_VARYINGS; i++)
    air.CreateSetMeshVertexData(
        vertex, builder.getInt32(at + i),
        i == 4 && u < 4 && triangle.depth[u] ? triangle.depth[u] : triangle.window[i / 2][i % 2]
    );
  for (uint32_t i = 0; i < SM50_CONSERVATIVE_RCP_W; i++)
    air.CreateSetMeshVertexData(vertex, builder.getInt32(at + SM50_CONSERVATIVE_VARYINGS + i), triangle.rcp_w[u]);
  // the weights over w, then in the window, as a point of the primitive has them: both linear in the window, as
  // Metal interpolates over the grown triangle
  for (uint32_t i = 0; barycentrics && i < SM50_BARYCENTRIC_ROWS; i++)
    air.CreateSetMeshVertexData(
        vertex, builder.getInt32(at + SM50_CONSERVATIVE_VARYINGS + SM50_CONSERVATIVE_RCP_W + i),
        builder.CreateFDiv((i < 3 ? triangle.over_w : triangle.linear)[u][i % 3], triangle.sum[u])
    );
}

void
define_conservative_varyings(air::FunctionSignatureBuilder &signature, uint32_t at, bool barycentrics, bool window) {
  constexpr uint32_t own = SM50_CONSERVATIVE_VARYINGS + SM50_CONSERVATIVE_RCP_W;
  for (uint32_t i = window ? 0 : SM50_CONSERVATIVE_VARYINGS; i < own + (barycentrics ? SM50_BARYCENTRIC_ROWS : 0); i++)
    signature.DefineMeshVertexOutput(air::OutputMeshData{
        .user = i < own ? "mullion_conservative" + std::to_string(i) : "mullion_barycentrics" + std::to_string(i - own),
        .type = air::msl_float,
        .index = at + i
    });
}

void
conservative_point(
    llvm::IRBuilder<> &builder, air::AirType &types, const ConservativeTriangle &triangle, uint32_t u, const SM50ShaderInternal &stage,
    uint32_t position_reg, uint32_t flat_inputs, uint32_t noperspective_inputs,
    const std::function<pvalue(uint32_t corner, uint32_t reg)> &corner, pvalue output, uint32_t flat_corner
) {
  auto registers_type = llvm::ArrayType::get(types._int4, stage.max_output_register);
  auto real = [&](pvalue bits) { return builder.CreateBitCast(bits, types._float); };
  for (uint32_t reg = 0; reg < stage.max_output_register; reg++) {
    auto component_types = stage.register_types(reg, RegisterComponentType::Float);
    pvalue corners[3];
    for (uint32_t k = 0; k < 3; k++)
      corners[k] = corner(k, reg);
    pvalue value = llvm::UndefValue::get(types._int4);
    for (uint32_t c = 0; c < 4; c++) {
      auto at = [&](uint32_t k) { return builder.CreateExtractElement(corners[k], uint64_t(c)); };
      // a flat register is its own corner's: Metal's flat inputs are the first vertex's, and the pixel shader reads
      // each one's at a vertex (GetAttributeAtVertex)
      bool flat = reg != position_reg &&
                  (component_types[c] != RegisterComponentType::Float || (flat_inputs >> reg & 1));
      pvalue component = at(flat_corner == ~0u ? u : flat_corner);
      if (reg == position_reg) {
        component = builder.CreateBitCast(builder.CreateExtractElement(triangle.position[u], uint64_t(c)), types._int);
      } else if (!flat) {
        auto &parts = noperspective_inputs >> reg & 1 ? triangle.linear : triangle.over_w;
        pvalue sum = nullptr;
        for (uint32_t k = 0; k < 3; k++) {
          // a corner of no weight is left out, as an edge's third corner, whose value may be an infinity
          if (auto weight = llvm::dyn_cast<llvm::ConstantFP>(parts[u][k]); weight && weight->isZero())
            continue;
          auto part = builder.CreateFMul(parts[u][k], real(at(k)));
          sum = sum ? builder.CreateFAdd(sum, part) : part;
        }
        component = builder.CreateBitCast(builder.CreateFDiv(sum, triangle.sum[u]), types._int);
      }
      value = builder.CreateInsertElement(value, component, c);
    }
    builder.CreateStore(value, builder.CreateGEP(registers_type, output, {builder.getInt32(0), builder.getInt32(reg)}));
  }
}

// w above 0 (D3D11.3 15.4): the plane a little before the eye that the mesh stage clips by
constexpr double eye_plane = 1e-6;

// the depth bias of the triangle of corners `clip` (D3D11.3 15.10), SM50_CONSERVATIVE_VIEWPORTS' bias: of the slope of
// its plane in the window, its corners snapped as the rasterizer sets interpolation up on them (15.16.2), and of
// DepthBias times the unit, or where that is 0 times 2 to the exponent of the largest |z| of the triangle clipped
// (15.13: once for each post-clip triangle) less 23; 0 where neither DepthBias nor the slope scale is set. and what it
// adds to normalized z, nothing where the viewport's depth range is empty, whose z is MinDepth for the output merger
// whatever is added
static std::pair<pvalue, pvalue>
triangle_depth_bias(
    llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, air::AirType &types, pvalue const (&clip)[3],
    pvalue viewports, pvalue viewport_index
) {
  using llvm::air::AIRBuilder;
  auto f = [&](double v) { return air.getFloat(v); };
  auto at = [&](pvalue v, uint32_t i) { return builder.CreateExtractElement(v, i); };
  auto add = [&](pvalue a, pvalue b) { return builder.CreateFAdd(a, b); };
  auto sub = [&](pvalue a, pvalue b) { return builder.CreateFSub(a, b); };
  auto mul = [&](pvalue a, pvalue b) { return builder.CreateFMul(a, b); };
  auto div = [&](pvalue a, pvalue b) { return builder.CreateFDiv(a, b); };
  auto min = [&](pvalue a, pvalue b) { return air.CreateFPBinOp(AIRBuilder::fmin, a, b, false); };
  auto max = [&](pvalue a, pvalue b) { return air.CreateFPBinOp(AIRBuilder::fmax, a, b, false); };
  auto abs = [&](pvalue a) { return air.CreateFPUnOp(AIRBuilder::fabs, a, false); };
  auto snap = [&](pvalue a) { return div(air.CreateFPUnOp(AIRBuilder::rint, mul(a, f(256)), false), f(256)); };
  auto row = [&](size_t offset, pvalue index) {
    return builder.CreateLoad(
        types._float4, builder.CreateGEP(types._float4, viewports, {builder.CreateAdd(builder.getInt32(offset / sizeof(float[4])), index)})
    );
  };
  viewport_index = viewport_slot(builder, air, viewport_index);
  auto viewport = row(0, viewport_index), bias = row(offsetof(SM50_CONSERVATIVE_VIEWPORTS, bias), builder.getInt32(0)),
       depths = row(offsetof(SM50_CONSERVATIVE_VIEWPORTS, depths), viewport_index);
  auto low = at(depths, 0), range = sub(at(depths, 1), low);
  pvalue x[3], y[3], z[3];
  for (uint32_t k = 0; k < 3; k++) {
    auto w = at(clip[k], 3);
    x[k] = snap(add(at(viewport, 0), mul(add(div(at(clip[k], 0), w), f(1)), mul(at(viewport, 2), f(0.5)))));
    y[k] = snap(add(at(viewport, 1), mul(sub(f(1), div(at(clip[k], 1), w)), mul(at(viewport, 3), f(0.5)))));
    z[k] = add(low, mul(div(at(clip[k], 2), w), range));
  }
  // the clipped triangle's corners are its edges' ends clipped by w above 0 and by depth where the pipeline clips it,
  // and x and y are the guard band's (15.4). shortcut: a corner where a clip distance's plane crosses another inside
  // the triangle is not among them; exact while no clip distance cuts the triangle
  auto state = row(offsetof(SM50_CONSERVATIVE_VIEWPORTS, state), builder.getInt32(0));
  auto clips_depth = builder.CreateFCmpONE(at(state, 0), f(0));
  pvalue largest_z = f(0);
  for (uint32_t i = 0; i < 3; i++) {
    uint32_t j = (i + 1) % 3;
    pvalue s0 = f(0), s1 = f(1), gone = builder.getFalse();
    auto plane = [&](pvalue di, pvalue dj, pvalue active) {
      auto in_i = builder.CreateFCmpOGE(di, f(0)), in_j = builder.CreateFCmpOGE(dj, f(0));
      auto cross = div(di, sub(di, dj));
      gone = builder.CreateOr(gone, builder.CreateAnd(active, builder.CreateNot(builder.CreateOr(in_i, in_j))));
      s1 = builder.CreateSelect(builder.CreateAnd(active, builder.CreateAnd(in_i, builder.CreateNot(in_j))), min(s1, cross), s1);
      s0 = builder.CreateSelect(builder.CreateAnd(active, builder.CreateAnd(builder.CreateNot(in_i), in_j)), max(s0, cross), s0);
    };
    auto zi = at(clip[i], 2), zj = at(clip[j], 2), wi = at(clip[i], 3), wj = at(clip[j], 3);
    plane(sub(wi, f(eye_plane)), sub(wj, f(eye_plane)), builder.getTrue());
    plane(zi, zj, clips_depth);
    plane(sub(wi, zi), sub(wj, zj), clips_depth);
    gone = builder.CreateOr(gone, builder.CreateFCmpUGT(s0, s1));
    for (auto s : {s0, s1}) {
      auto end = add(low, mul(div(add(zi, mul(s, sub(zj, zi))), add(wi, mul(s, sub(wj, wi)))), range));
      largest_z = builder.CreateSelect(gone, largest_z, max(largest_z, abs(end)));
    }
  }
  auto area = sub(mul(sub(x[1], x[0]), sub(y[2], y[0])), mul(sub(y[1], y[0]), sub(x[2], x[0])));
  auto dzdx = div(sub(mul(sub(z[1], z[0]), sub(y[2], y[0])), mul(sub(z[2], z[0]), sub(y[1], y[0]))), area);
  auto dzdy = div(sub(mul(sub(x[1], x[0]), sub(z[2], z[0])), mul(sub(x[2], x[0]), sub(z[1], z[0]))), area);
  // only a slope scale that is set is multiplied, so an edge-on triangle's infinite slope makes no NaN
  auto scale = at(bias, 1), units = at(bias, 0);
  auto sloped = builder.CreateSelect(builder.CreateFCmpONE(scale, f(0)), mul(scale, max(abs(dzdx), abs(dzdy))), f(0));
  // 2^(e - 23) as a float's bits: the biased exponent less 23, none below the smallest normal
  auto largest = builder.CreateBitCast(largest_z, types._int);
  auto exponent = builder.CreateAnd(builder.CreateLShr(largest, 23), builder.getInt32(0xff));
  auto unit = builder.CreateSelect(
      builder.CreateFCmpOGT(at(bias, 3), f(0)), at(bias, 3),
      builder.CreateBitCast(
          builder.CreateSelect(
              builder.CreateICmpUGT(exponent, builder.getInt32(23)),
              builder.CreateShl(builder.CreateSub(exponent, builder.getInt32(23)), 23), builder.getInt32(0)
          ),
          types._float
      )
  );
  pvalue total = add(mul(units, unit), sloped), clamp = at(bias, 2);
  total = builder.CreateSelect(
      builder.CreateFCmpOGT(clamp, f(0)), min(clamp, total),
      builder.CreateSelect(builder.CreateFCmpOLT(clamp, f(0)), max(clamp, total), total)
  );
  auto set = builder.CreateOr(builder.CreateFCmpONE(units, f(0)), builder.CreateFCmpONE(scale, f(0)));
  total = builder.CreateSelect(set, total, f(0));
  return {total, builder.CreateSelect(builder.CreateFCmpONE(range, f(0)), div(total, range), f(0))};
}

// aliased lines (D3D11.3 3.4.3), and a wireframe triangle's edges (15.13), as Metal cannot draw them: Metal breaks a
// line's ties at diamond corners as Vulkan's perturbed ends do and interpolates along the major axis, where Direct3D
// keeps the lower edges and bottom corner (and a y-major line's right corner) and interpolates by the pixel's projection
// on the line. each edge of the `count` corners (one for a line, three for a triangle) is clipped in the mesh stage as
// the rasterizer clips it (15.4: the view volume, depth where the pipeline clips it, the clip distances; w above 0),
// its ends snapped to a 256th of a pixel, round to nearest even (15.16), and Metal rasterizes a quadrilateral on that
// grid a pixel and a little more around it, every sample of a pixel the diamond rule can cover inside it. the pixel
// shader tests the rule on the snapped ends exactly (SM50_CONSERVATIVE_VARYINGS' first four). its points have a w of
// 1, and the corners' weights there are the projection's, so what Metal interpolates over the quadrilateral is the
// line's. a triangle's edges are culled and faced as the triangle snapped is, of no area facing back (15.11.1)
std::vector<ConservativeTriangle>
diamond_lines(
    llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, air::AirType &types, pvalue const (&clip)[3],
    uint32_t count, const std::vector<std::array<pvalue, 3>> &distances, pvalue viewports, pvalue viewport_index
) {
  using llvm::air::AIRBuilder;
  auto f = [&](double v) { return air.getFloat(v); };
  auto at = [&](pvalue v, uint32_t i) { return builder.CreateExtractElement(v, i); };
  auto add = [&](pvalue a, pvalue b) { return builder.CreateFAdd(a, b); };
  auto sub = [&](pvalue a, pvalue b) { return builder.CreateFSub(a, b); };
  auto mul = [&](pvalue a, pvalue b) { return builder.CreateFMul(a, b); };
  auto div = [&](pvalue a, pvalue b) { return builder.CreateFDiv(a, b); };
  auto min = [&](pvalue a, pvalue b) { return air.CreateFPBinOp(AIRBuilder::fmin, a, b, false); };
  auto max = [&](pvalue a, pvalue b) { return air.CreateFPBinOp(AIRBuilder::fmax, a, b, false); };
  auto abs = [&](pvalue a) { return air.CreateFPUnOp(AIRBuilder::fabs, a, false); };
  auto snap = [&](pvalue a) { return div(air.CreateFPUnOp(AIRBuilder::rint, mul(a, f(256)), false), f(256)); };
  // triangle_depth_bias moves the shader's own index by the view itself
  auto shader_index = viewport_index;
  viewport_index = viewport_slot(builder, air, viewport_index);
  auto viewport = builder.CreateLoad(types._float4, builder.CreateGEP(types._float4, viewports, {viewport_index}));
  auto state = builder.CreateLoad(
      types._float4,
      builder.CreateGEP(types._float4, viewports, {builder.getInt32(offsetof(SM50_CONSERVATIVE_VIEWPORTS, state) / sizeof(float[4]))})
  );
  auto clips_depth = builder.CreateFCmpONE(at(state, 0), f(0)), counterclockwise = builder.CreateFCmpONE(at(state, 1), f(0));
  auto depths = builder.CreateLoad(
      types._float4,
      builder.CreateGEP(
          types._float4, viewports,
          {builder.CreateAdd(
              builder.getInt32(offsetof(SM50_CONSERVATIVE_VIEWPORTS, depths) / sizeof(float[4])), viewport_index
          )}
      )
  );
  auto window = [&](pvalue x, pvalue y) -> std::array<pvalue, 2> {
    return {add(at(viewport, 0), mul(add(x, f(1)), mul(at(viewport, 2), f(0.5)))),
            add(at(viewport, 1), mul(sub(f(1), y), mul(at(viewport, 3), f(0.5))))};
  };
  auto ndc = [&](pvalue x, pvalue y) -> std::array<pvalue, 2> {
    return {sub(div(sub(x, at(viewport, 0)), mul(at(viewport, 2), f(0.5))), f(1)),
            sub(f(1), div(sub(y, at(viewport, 1)), mul(at(viewport, 3), f(0.5))))};
  };
  // a triangle's facing and culling, from its corners snapped (all before the eye) or else its homogeneous
  // determinant, whose sign is the clipped triangle's
  pvalue culled = builder.getFalse(), front = builder.getTrue();
  if (count == 3) {
    std::array<pvalue, 2> corner[3];
    pvalue before = builder.getTrue();
    for (uint32_t k = 0; k < 3; k++) {
      before = builder.CreateAnd(before, builder.CreateFCmpOGT(at(clip[k], 3), f(0)));
      auto [x, y] = window(div(at(clip[k], 0), at(clip[k], 3)), div(at(clip[k], 1), at(clip[k], 3)));
      corner[k] = {snap(x), snap(y)};
    }
    // positive turning clockwise in the window
    auto area = sub(mul(sub(corner[1][0], corner[0][0]), sub(corner[2][1], corner[0][1])),
                    mul(sub(corner[1][1], corner[0][1]), sub(corner[2][0], corner[0][0])));
    pvalue m[3][3];
    for (uint32_t k = 0; k < 3; k++)
      m[k][0] = at(clip[k], 0), m[k][1] = at(clip[k], 1), m[k][2] = at(clip[k], 3);
    auto det = add(add(mul(m[0][0], sub(mul(m[1][1], m[2][2]), mul(m[1][2], m[2][1]))),
                       mul(m[0][1], sub(mul(m[1][2], m[2][0]), mul(m[1][0], m[2][2])))),
                   mul(m[0][2], sub(mul(m[1][0], m[2][1]), mul(m[1][1], m[2][0]))));
    // y points down in the window and up in clip space: a clockwise window triangle has a negative determinant
    auto clockwise = builder.CreateSelect(before, builder.CreateFCmpOGT(area, f(0)), builder.CreateFCmpOLT(det, f(0)));
    auto degenerate = builder.CreateSelect(before, builder.CreateFCmpOEQ(area, f(0)), builder.CreateFCmpOEQ(det, f(0)));
    front = builder.CreateAnd(builder.CreateNot(degenerate), builder.CreateXor(clockwise, counterclockwise));
    auto cull = at(state, 2);
    culled = builder.CreateOr(
        builder.CreateAnd(builder.CreateFCmpOEQ(cull, f(1)), front),
        builder.CreateAnd(builder.CreateFCmpOEQ(cull, f(2)), builder.CreateNot(front))
    );
  }
  // a NaN position or clip distance at any corner discards the primitive (15.4, 15.4.1)
  for (uint32_t k = 0; k < count; k++) {
    for (uint32_t c = 0; c < 4; c++)
      culled = builder.CreateOr(culled, builder.CreateFCmpUNO(at(clip[k], c), at(clip[k], c)));
    for (auto &d : distances)
      culled = builder.CreateOr(culled, builder.CreateFCmpUNO(d[k], d[k]));
  }
  // a wireframe triangle's edges take its depth bias (15.13); a line takes none (15.10)
  pvalue biased = count == 3 ? triangle_depth_bias(builder, air, types, clip, viewports, shader_index).second : f(0);
  std::vector<ConservativeTriangle> out;
  for (uint32_t e = 0; e < (count == 3 ? 3u : 1u); e++) {
    uint32_t i = e, j = (e + 1) % count;
    auto &line = out.emplace_back();
    line.points = 4;
    // the interval [s0, s1] of the edge C(s) = (1 - s) Ci + s Cj that every plane keeps
    pvalue s0 = f(0), s1 = f(1), gone = culled;
    auto plane = [&](pvalue di, pvalue dj, pvalue active = nullptr) {
      auto in_i = builder.CreateFCmpOGE(di, f(0)), in_j = builder.CreateFCmpOGE(dj, f(0));
      auto both_out = builder.CreateAnd(builder.CreateNot(in_i), builder.CreateNot(in_j));
      auto cross = div(di, sub(di, dj));
      auto to = builder.CreateAnd(in_i, builder.CreateNot(in_j)), from = builder.CreateAnd(builder.CreateNot(in_i), in_j);
      if (active)
        both_out = builder.CreateAnd(both_out, active), to = builder.CreateAnd(to, active), from = builder.CreateAnd(from, active);
      gone = builder.CreateOr(gone, both_out);
      s1 = builder.CreateSelect(to, min(s1, cross), s1);
      s0 = builder.CreateSelect(from, max(s0, cross), s0);
    };
    for (int sign : {-1, 1})
      for (uint32_t axis = 0; axis < 2; axis++)
        plane(add(at(clip[i], 3), mul(f(sign), at(clip[i], axis))), add(at(clip[j], 3), mul(f(sign), at(clip[j], axis))));
    plane(at(clip[i], 2), at(clip[j], 2), clips_depth);
    plane(sub(at(clip[i], 3), at(clip[i], 2)), sub(at(clip[j], 3), at(clip[j], 2)), clips_depth);
    for (auto &d : distances)
      plane(d[i], d[j]);
    // w above 0 at both ends (15.4)
    plane(sub(at(clip[i], 3), f(eye_plane)), sub(at(clip[j], 3), f(eye_plane)));
    gone = builder.CreateOr(gone, builder.CreateFCmpUGT(s0, s1));
    auto lerp = [&](pvalue s) {
      return builder.CreateFAdd(clip[i], builder.CreateFMul(builder.CreateVectorSplat(4, s), builder.CreateFSub(clip[j], clip[i])));
    };
    auto a = lerp(s0), b = lerp(s1);
    auto [ax, ay] = window(div(at(a, 0), at(a, 3)), div(at(a, 1), at(a, 3)));
    auto [bx, by] = window(div(at(b, 0), at(b, 3)), div(at(b, 1), at(b, 3)));
    ax = snap(ax), ay = snap(ay), bx = snap(bx), by = snap(by);
    auto dx = sub(bx, ax), dy = sub(by, ay);
    // a line of no length after snapping covers nothing
    gone = builder.CreateOr(gone, builder.CreateAnd(builder.CreateFCmpOEQ(dx, f(0)), builder.CreateFCmpOEQ(dy, f(0))));
    line.culled = gone;
    line.window[0][0] = ax, line.window[0][1] = ay;
    for (uint32_t k = 1; k < SM50_CONSERVATIVE_CORNERS; k++)
      line.window[k][0] = bx, line.window[k][1] = by;
    // the quadrilateral: a pixel and a 64th past each end along the major axis and to either side across it, its
    // corners snapped on the grid as Metal snaps them, where they are weighed
    const double grow = 1 + 1.0 / 64;
    auto y_major = builder.CreateFCmpOGT(abs(dy), abs(dx));
    auto major_a = builder.CreateSelect(y_major, ay, ax), minor_a = builder.CreateSelect(y_major, ax, ay);
    auto major_d = builder.CreateSelect(y_major, dy, dx), minor_d = builder.CreateSelect(y_major, dx, dy);
    auto toward = builder.CreateSelect(builder.CreateFCmpOLT(major_d, f(0)), f(-1), f(1));
    auto slope = div(minor_d, major_d);
    std::array<pvalue, 2> point[4];
    for (uint32_t u = 0; u < 4; u++) {
      // the start's two sides, then the end's
      auto along = u < 2 ? sub(major_a, mul(toward, f(grow))) : add(add(major_a, major_d), mul(toward, f(grow)));
      auto across = add(add(minor_a, mul(slope, sub(along, major_a))), f(u % 2 ? grow : -grow));
      along = snap(along), across = snap(across);
      point[u] = {builder.CreateSelect(y_major, across, along), builder.CreateSelect(y_major, along, across)};
    }
    // the triangles (0, 1, 2) and (1, 3, 2) as they come; whether they run clockwise in the window, which then front
    // faces turn the other way (RasterizeAsLines' counterclockwise)
    auto turn = sub(mul(sub(point[1][0], point[0][0]), sub(point[2][1], point[0][1])),
                    mul(sub(point[1][1], point[0][1]), sub(point[2][0], point[0][0])));
    line.clockwise = builder.CreateXor(builder.CreateFCmpOGT(turn, f(0)), builder.CreateNot(front));
    auto length2 = add(mul(dx, dx), mul(dy, dy));
    auto rcp_wa = div(f(1), at(a, 3)), rcp_wb = div(f(1), at(b, 3));
    for (uint32_t u = 0; u < 4; u++) {
      // the projection of the point on the line, the end's homogeneous weights there, and so the corners'
      auto t = div(add(mul(sub(point[u][0], ax), dx), mul(sub(point[u][1], ay), dy)), length2);
      auto ha = mul(sub(f(1), t), rcp_wa), hb = mul(t, rcp_wb);
      pvalue weight[3] = {f(0), f(0), f(0)};
      weight[i] = add(mul(ha, sub(f(1), s0)), mul(hb, sub(f(1), s1)));
      weight[j] = add(mul(ha, s0), mul(hb, s1));
      pvalue rcp_w = f(0), z = f(0), sum = f(0);
      for (uint32_t k = 0; k < count; k++) {
        line.over_w[u][k] = weight[k];
        line.linear[u][k] = mul(weight[k], at(clip[k], 3));
        rcp_w = add(rcp_w, weight[k]);
        z = add(z, mul(weight[k], at(clip[k], 2))), sum = add(sum, line.linear[u][k]);
      }
      for (uint32_t k = count; k < 3; k++)
        line.over_w[u][k] = line.linear[u][k] = f(0);
      line.sum[u] = sum;
      line.rcp_w[u] = div(rcp_w, sum);
      auto [x, y] = ndc(point[u][0], point[u][1]);
      pvalue position = llvm::UndefValue::get(types._float4);
      position = builder.CreateInsertElement(position, x, uint64_t(0));
      position = builder.CreateInsertElement(position, y, uint64_t(1));
      position = builder.CreateInsertElement(position, f(0.5), uint64_t(2));
      line.position[u] = builder.CreateInsertElement(position, f(1), uint64_t(3));
      line.depth[u] = add(at(depths, 0), mul(add(div(z, sum), biased), sub(at(depths, 1), at(depths, 0))));
    }
    line.front = front;
  }
  return out;
}

llvm::Error
convert_dxbc_geometry_shader(
    SM50ShaderInternal *pShaderInternal, const char *name, SM50ShaderInternal *pVertexStage, llvm::LLVMContext &context,
    llvm::Module &module, SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs, SM50ShaderInternal *pHullStage
) {
  auto func_signature = pShaderInternal->func_signature; // copy
  auto shader_info = &(pShaderInternal->shader_info);

  bool is_strip = false;

  uint32_t max_output_register = pShaderInternal->max_output_register;
  SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *pso_data = nullptr;
  if (args_get_data<SM50_SHADER_PSO_GEOMETRY_SHADER, SM50_SHADER_PSO_GEOMETRY_SHADER_DATA>(pArgs, &pso_data)) {
    is_strip = pso_data->strip_topology;
  }
  SM50_SHADER_STREAM_OUTPUT_DATA *so = nullptr;
  args_get_data<SM50_SHADER_STREAM_OUTPUT, SM50_SHADER_STREAM_OUTPUT_DATA>(pArgs, &so);
  uint32_t rasterized_stream = so ? so->rasterized_stream : 0;
  SM50_SHADER_METAL_VERSION metal_version = SM50_SHADER_METAL_310;
  SM50_SHADER_FLAG shader_flags = {};
  SM50_SHADER_COMMON_DATA *sm50_common = nullptr;
  if (args_get_data<SM50_SHADER_COMMON, SM50_SHADER_COMMON_DATA>(pArgs, &sm50_common)) {
    metal_version = sm50_common->metal_version;
    shader_flags = sm50_common->flags;
  }
  SM50_SHADER_ROOT_SIGNATURE_DATA *rootsig = nullptr;
  args_get_data<SM50_SHADER_ROOT_SIGNATURE, SM50_SHADER_ROOT_SIGNATURE_DATA>(pArgs, &rootsig);
  // after a tessellator (`pHullStage`) the stage before is the domain shader, which this function runs as well, on
  // the mesh stage's usual bindings: the geometry shader then takes the stage's second ones
  auto rootsig_ds = rootsig;
  if (pHullStage)
    args_get_data<SM50_SHADER_ROOT_SIGNATURE2, SM50_SHADER_ROOT_SIGNATURE_DATA>(pArgs, &rootsig);
  // after a tessellator, stream output runs in two passes, and a geometry shader the converter made to pass the
  // tessellator's primitives on to it (pass_through_geometry) binds nothing
  if (pHullStage && so && so->single_pass)
    return llvm::make_error<UnsupportedFeature>("one-pass stream output of a tessellated draw");
  SM50_SHADER_PSO_TESSELLATOR_DATA *tessellator = nullptr;
  if (pHullStage && args_get_data<SM50_SHADER_PSO_TESSELLATOR, SM50_SHADER_PSO_TESSELLATOR_DATA>(pArgs, &tessellator) &&
      !tessellator->geometry)
    rootsig = nullptr;

  IREffect prologue([](auto) { return std::monostate(); });
  IRValue epilogue([](struct context ctx) -> pvalue { return nullptr; });

  io_binding_map resource_map, domain_map;
  air::AirType types(context);

  {
    SignatureContext sig_ctx(prologue, epilogue, func_signature, resource_map);
    for (auto &p : pShaderInternal->signature_handlers) {
      p(sig_ctx);
    }
    // the domain shader's outputs go to the geometry shader, not the mesh
    IREffect none([](auto) { return std::monostate(); });
    IRValue nothing([](struct context ctx) -> pvalue { return nullptr; });
    SignatureContext domain_ctx(none, nothing, func_signature, domain_map);
    if (pHullStage)
      for (auto &p : pVertexStage->signature_handlers)
        p(domain_ctx);
  }
  uint32_t view_idx = DefineViewInstance(func_signature, pArgs);
  auto gs_output_handlers = pShaderInternal->mesh_handlers(func_signature, view_idx != ~0u);

  auto binding_map = rootsig ? setup_binding_rootsig(
                                   shader_info, func_signature, module, D3D10_SB_GEOMETRY_SHADER, rootsig->bytecode,
                                   rootsig->bytecode_length
                               )
                     : pHullStage
                         ? setup_binding_table2(
                               shader_info, func_signature, module, SM50_BINDING_INDEX_CONSTANT_BUFFER2,
                               SM50_BINDING_INDEX_ARGUMENT_TABLE2
                           )
                         : setup_binding_table2(shader_info, func_signature, module);
  if (!binding_map)
    return llvm::make_error<UnsupportedFeature>("invalid root signature or missing resource binding");
  auto domain_binding = !pHullStage ? nullptr
                        : rootsig_ds
                            ? setup_binding_rootsig(
                                  &pVertexStage->shader_info, func_signature, module, D3D11_SB_DOMAIN_SHADER,
                                  rootsig_ds->bytecode, rootsig_ds->bytecode_length
                              )
                            : setup_binding_table2(&pVertexStage->shader_info, func_signature, module);
  if (pHullStage && !domain_binding)
    return llvm::make_error<UnsupportedFeature>("invalid root signature or missing resource binding");

  auto gs_output_topology = pShaderInternal->gs_output_topology;
  int32_t max_vertex_out = pShaderInternal->gs_max_vertex_output;
  air::MeshOutputTopology topology = air::MeshOutputTopology::Point;
  switch (gs_output_topology) {
  case microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    topology = air::MeshOutputTopology::Triangle;
    break;
  case microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_LINESTRIP:
    topology = air::MeshOutputTopology::Line;
    break;
  // a shader that emits nothing declares no topology
  case microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_UNDEFINED:
  case microsoft::D3D10_SB_PRIMITIVE_TOPOLOGY_POINTLIST:
    break;
  default:
    return llvm::make_error<UnsupportedFeature>("unsupported geometry shader output topology");
  }

  // the hull stage's payload has the workloads whose primitives the mesh threadgroups take
  auto tessellation_payload =
      pHullStage ? tessellation_payload_type(
                       pHullStage, get_final_maxtessfactor(pHullStage, pArgs).second, types, context, 0, so != nullptr
                   )
                 : nullptr;
  uint32_t payload_idx = func_signature.DefineInput(air::InputPayload{
      .size = pHullStage ? (uint32_t)module.getDataLayout().getTypeAllocSize(tessellation_payload)
                         : SM50GeometryPayloadSize(pVertexStage->max_output_register)
  });
  // conservative rasterization of the triangles the shader emits: each one Metal triangle of its own
  // (conservative_triangle), which the pipeline asks for only where they fit (MTL_GEOMETRY_SHADER_REFLECTION). after
  // a tessellator the pipeline's say comes with the tessellator's arguments
  SM50_SHADER_PSO_TESSELLATOR_DATA *pso_tess = nullptr;
  if (pHullStage)
    args_get_data<SM50_SHADER_PSO_TESSELLATOR, SM50_SHADER_PSO_TESSELLATOR_DATA>(pArgs, &pso_tess);
  uint32_t flat_inputs = pso_tess ? pso_tess->flat_inputs : pso_data ? pso_data->flat_inputs : 0;
  uint32_t noperspective_inputs = pso_tess ? pso_tess->noperspective_inputs : pso_data ? pso_data->noperspective_inputs : 0;
  bool barycentrics = pso_tess ? pso_tess->barycentrics : pso_data && pso_data->barycentrics;
  bool conservative = (pso_tess ? pso_tess->conservative : pso_data && pso_data->conservative) &&
                      topology == air::MeshOutputTopology::Triangle &&
                      max_vertex_out >= 3;
  // the lines it emits, or its triangles' edges where they are drawn as wireframe, by the diamond rule (diamond_lines),
  // and without a depth attachment its triangles with their depth bias, which the pixel shader adds: each a primitive
  // of its own as a conservative rasterizer's, which the pipeline asks for only where they fit
  // (MTL_GEOMETRY_SHADER_REFLECTION's DiamondFits, ConservativeFits)
  bool diamonds = !pso_tess && pso_data && pso_data->diamond_lines && !conservative &&
                  topology != air::MeshOutputTopology::Point && max_vertex_out >= (topology == air::MeshOutputTopology::Line ? 2 : 3);
  bool biased = !pso_tess && pso_data && pso_data->depth_bias && !conservative && !diamonds &&
                topology == air::MeshOutputTopology::Triangle && max_vertex_out >= 3;
  bool own_primitives = conservative || diamonds || biased;
  // each emitted primitive's corners, and its edges drawn
  uint32_t per_primitive = topology == air::MeshOutputTopology::Line ? 2 : 3,
           edges = topology == air::MeshOutputTopology::Line ? 1 : 3;
  uint32_t triangles = own_primitives ? max_vertex_out - (per_primitive - 1) : 0;
  // a Metal mesh has at most 256 vertices. a geometry shader may declare more where its vertices are smaller than a
  // position, its output being 1024 scalars at most (D3D11.3 13.3), as one that only streams out: stream output takes
  // all its vertices, the rasterizer the first 256
  constexpr uint32_t mesh_vertex_limit = 256;
  uint32_t mesh_vertices = std::min<uint32_t>(max_vertex_out, mesh_vertex_limit);
  // a mesh threadgroup runs `invocations` of the shader, a thread each (geometry_mesh_invocations), each with
  // mesh_vertices of the mesh's vertices and as many of its primitives, from its thread's times that many on. those
  // it leaves are culled, so the mesh has all of them. a conservative or stream output pipeline's runs one
  uint32_t invocations = pHullStage ? 1 : geometry_mesh_invocations(pShaderInternal, pArgs);
  bool packed = invocations > 1;
  if (packed && own_primitives)
    return llvm::make_error<UnsupportedFeature>("geometry shader invocations of primitives of their own sharing a mesh threadgroup");
  // it's intended to declare a bit more max primitive count
  auto mesh_idx = func_signature.DefineInput(air::InputMesh{
      diamonds ? 4 * edges * triangles : own_primitives ? 3 * triangles : invocations * mesh_vertices,
      diamonds ? 2 * edges * triangles : own_primitives ? triangles : invocations * mesh_vertices,
      diamonds ? air::MeshOutputTopology::Triangle : topology
  });
  uint32_t tg_in_grid_idx = func_signature.DefineInput(air::InputThreadgroupPositionInGrid{});
  // a tessellated draw's mesh threadgroups have the domain stage's threads, of which the first does the work; a
  // packed one's threads are its invocations
  uint32_t thread_idx =
      pHullStage || packed ? func_signature.DefineInput(air::InputThreadPositionInThreadgroup{}) : ~0u;
  uint32_t so_idx = so ? stream_output_input(func_signature, context, types) : ~0u;
  // the writing pass counts, not the counting one
  bool statistics = pso_data && pso_data->pipeline_statistics && !(so && so->counting);
  uint32_t statistics_idx = statistics ? func_signature.DefineInput(air::ArgumentBindingBuffer{
                                             .buffer_size = SM50_STATISTIC_COUNT * sizeof(uint64_t),
                                             .location_index = SM50_BINDING_INDEX_PIPELINE_STATISTICS,
                                             .array_size = 1,
                                             .memory_access = air::MemoryAccess::read_write,
                                             .address_space = air::AddressSpace::device,
                                             .type = air::msl_uint,
                                             .arg_name = "pipeline_statistics",
                                         })
                                       : ~0u;

  // the clip distances, or as varyings after the stage's own
  bool clip_varyings = pso_data && pso_data->clip_distance_varyings;
  uint32_t clip_data = pShaderInternal->num_mesh_vertex_data;
  for (uint32_t i = 0; clip_varyings && i < pShaderInternal->clip_distance_scalars.size(); i++)
    func_signature.DefineMeshVertexOutput(
        air::OutputMeshData{.user = clip_varying_name(i), .type = air::msl_float, .index = clip_data + i}
    );
  // a diamond line is clipped by them in the mesh stage
  if (!clip_varyings && pShaderInternal->clip_distance_scalars.size() > 0 && !diamonds) {
    func_signature.DefineMeshVertexOutput(
        air::OutputClipDistance{.count = pShaderInternal->clip_distance_scalars.size()}
    );
  }
  // Metal's points have a size to be given, Direct3D's are a pixel wide (D3D11.3 3.4.6)
  if (topology == air::MeshOutputTopology::Point)
    func_signature.DefineMeshVertexOutput(air::OutputPointSize{});
  // Metal culls by primitive, where Direct3D discards one whose vertices are all behind a cull distance (15.4.2), and
  // a conservative rasterizer or a diamond line one that its clipping leaves nothing of; a primitive of its own is
  // culled by the distances where it is made
  bool culls = pShaderInternal->cull_distance_scalars.size() || own_primitives;
  // and the primitives a packed invocation leaves are culled
  if (culls || packed)
    func_signature.DefineMeshPrimitiveOutput(air::OutputPrimitiveCulled{});
  // and the viewports, and the window coordinates the pixel shader tests against
  uint32_t viewports_idx = 0, conservative_at = pShaderInternal->num_mesh_vertex_data;
  if (own_primitives)
    viewports_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
        .buffer_size = {},
        .location_index = SM50_BINDING_INDEX_VIEWPORTS,
        .array_size = 0,
        .memory_access = air::MemoryAccess::read,
        .address_space = air::AddressSpace::constant,
        .type = air::msl_float4,
        .arg_name = "viewports",
        .raster_order_group = {}
    });
  if (conservative || diamonds)
    define_conservative_varyings(func_signature, conservative_at, barycentrics);
  // the bias after the varyings and clip distances
  uint32_t bias_at = clip_data + (clip_varyings ? pShaderInternal->clip_distance_scalars.size() : 0);
  if (biased)
    func_signature.DefineMeshVertexOutput(air::OutputMeshData{.user = depth_bias_varying, .type = air::msl_float, .index = bias_at});

  auto raster_scale = DefineRasterScale(func_signature);
  auto [function, function_metadata] = func_signature.CreateFunction(name, context, module, 0, false);

  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto active_ = llvm::BasicBlock::Create(context, "active", function);
  auto epilogue_bb = llvm::BasicBlock::Create(context, "epilogue", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(
      {
          .sampleNaNToZero = bool(shader_flags & SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO),
          .defuseFma = bool(shader_flags & SM50_SHADER_FLAG_DEFUSE_FMA),
          .noAtomicMinMax64 = bool(shader_flags & SM50_SHADER_FLAG_NO_ATOMIC_MINMAX64),
          .noCustomBorder = bool(shader_flags & SM50_SHADER_FLAG_NO_CUSTOM_BORDER),
          .noMinMaxFilter = bool(shader_flags & SM50_SHADER_FLAG_NO_MINMAX_FILTER),
          .noComparePointZero = bool(shader_flags & SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO),
          .noAnisoBias = bool(shader_flags & SM50_SHADER_FLAG_NO_ANISO_BIAS),
      },
      builder, nulldbg
  );
  air.RasterScale = function->getArg(raster_scale);
  LoadViewInstance(air, function, view_idx, true);
  setup_metal_version(module, metal_version);

  auto [warp_vertex_count, warp_primitive_count, vertex_per_primitive] =
      get_vertex_primitive_count_in_warp(pShaderInternal->gs_input_primitive, is_strip, pVertexStage->max_output_register);
  if (pHullStage && vertex_per_primitive != (pHullStage->tessellator_output_primitive == D3D11_SB_TESSELLATOR_OUTPUT_POINT ? 1u
                                              : pHullStage->tessellator_output_primitive == D3D11_SB_TESSELLATOR_OUTPUT_LINE ? 2u
                                                                                                                              : 3u))
    return llvm::make_error<UnsupportedFeature>("the geometry shader does not take what the tessellator outputs");
  // the grid has an object threadgroup's primitives, and the shader's instances of each. after a tessellator it has
  // workloads, each one's primitives and their instances, counted on from the grid's first workload and instance
  // (the hull stage shares them between the grids of several object threadgroups)
  auto tg_position_in_grid = function->getArg(tg_in_grid_idx);
  llvm::Value *primitive_id_in_warp = builder.CreateExtractElement(tg_position_in_grid, uint64_t(!!pHullStage));
  // a packed mesh threadgroup takes `invocations` primitives of the warp, a thread each; a thread past the warp's last
  // runs none, and reads the first's place
  llvm::Value *thread = nullptr, *in_warp = nullptr, *vertex_base = builder.getInt32(0), *primitive_base = vertex_base;
  if (packed) {
    thread = builder.CreateExtractElement(function->getArg(thread_idx), uint64_t(0));
    auto primitive = builder.CreateAdd(builder.CreateMul(primitive_id_in_warp, builder.getInt32(invocations)), thread);
    in_warp = builder.CreateICmpULT(primitive, builder.getInt32(warp_primitive_count));
    primitive_id_in_warp = builder.CreateSelect(in_warp, primitive, builder.getInt32(0));
    vertex_base = primitive_base = builder.CreateMul(thread, builder.getInt32(mesh_vertices));
  }
  resource_map.gs_instance_id = builder.CreateExtractElement(tg_position_in_grid, uint64_t(1 + !!pHullStage));
  llvm::Value *workload = nullptr;
  if (pHullStage) {
    auto first = [&](uint32_t field) {
      return builder.CreateLoad(
          types._int, builder.CreateGEP(
                          tessellation_payload,
                          builder.CreateBitCast(function->getArg(payload_idx), tessellation_payload->getPointerTo(6)),
                          {builder.getInt32(0), builder.getInt32(field)}
                      )
      );
    };
    workload = builder.CreateAdd(builder.CreateExtractElement(tg_position_in_grid, uint64_t(0)), first(4));
    resource_map.gs_instance_id = builder.CreateAdd(resource_map.gs_instance_id, first(5));
  }

  auto const zero_const = builder.getInt32(0);
  auto const one_const = builder.getInt32(1);
  auto const two_const = builder.getInt32(2);
  auto next_write_vertex = builder.CreateAlloca(types._int, nullptr, "next_write_vertex");
  builder.CreateStore(zero_const, next_write_vertex);
  // a strip's vertices and primitives are this invocation's from its slots' first on
  auto vertex_offset = builder.CreateAlloca(types._int, nullptr, "vertex_offset");
  builder.CreateStore(vertex_base, vertex_offset);
  auto primitive_count = builder.CreateAlloca(types._int, nullptr, "primitive_count");
  builder.CreateStore(primitive_base, primitive_count);
  // the emits so far, on every stream, and those to the rasterized stream where the mesh has fewer vertices than the
  // shader declares
  auto emits = builder.CreateAlloca(types._int, nullptr, "emits");
  builder.CreateStore(zero_const, emits);
  llvm::Value *rasterized_emits = nullptr;
  if (mesh_vertices < (uint32_t)max_vertex_out)
    builder.CreateStore(zero_const, rasterized_emits = builder.CreateAlloca(types._int, nullptr, "rasterized_emits"));

  auto mesh_ptr = function->getArg(mesh_idx);

  resource_map.mesh = mesh_ptr;

  auto emit_clip_distances = [&](llvm::Value *vertex) {
    for (auto x : llvm::enumerate(pShaderInternal->clip_distance_scalars)) {
      if (x.value().reg >= max_output_register)
        continue;
      auto src_ptr = builder.CreateGEP(
          llvm::ArrayType::get(types._float4, max_output_register), resource_map.output.ptr_float4,
          {builder.getInt32(0), builder.getInt32(x.value().reg), builder.getInt32(x.value().component)}
      );
      auto distance = builder.CreateLoad(types._float, src_ptr);
      if (clip_varyings)
        air.CreateSetMeshVertexData(vertex, clip_data + x.index(), distance);
      else
        air.CreateSetMeshClipDistance(vertex, builder.getInt32(x.index()), distance);
    }
  };

  // the cull distances the last vertices of the strip are behind, a bit for each: negative, or NaN
  llvm::Value *behind[2] = {};
  for (auto &before : behind)
    if (culls)
      builder.CreateStore(zero_const, before = builder.CreateAlloca(types._int));
  // the vertex being emitted completes the primitive `vertices` - 1 back in its strip, once the strip has that many:
  // it is culled when one distance has all its vertices behind. with SM50_SHADER_FLAG_COLLAPSE_CULLED_LINES a line is
  // never marked culled, and this returns whether it is for its caller to collapse it; otherwise it returns null
  bool collapse_lines = shader_flags & SM50_SHADER_FLAG_COLLAPSE_CULLED_LINES;
  auto cull_primitive = [&](llvm::Value *written, llvm::Value *first_primitive, uint32_t vertices) -> llvm::Value * {
    // before that the write goes to a primitive the strip does not have yet, and is written again when it has
    auto complete = builder.CreateICmpUGE(written, builder.getInt32(vertices - 1));
    auto primitive = builder.CreateAdd(
        first_primitive, builder.CreateSelect(complete, builder.CreateSub(written, builder.getInt32(vertices - 1)), written)
    );
    if (!culls) {
      // a packed mesh declares the flag for the slots its invocations leave: an emitted primitive is not culled
      if (packed)
        air.CreateSetMeshPrimitiveCulled(primitive, builder.getFalse());
      return nullptr;
    }
    llvm::Value *mine = zero_const;
    for (auto distance : llvm::enumerate(pShaderInternal->cull_distance_scalars)) {
      auto value = builder.CreateLoad(
          types._float, builder.CreateGEP(
                            llvm::ArrayType::get(types._float4, max_output_register), resource_map.output.ptr_float4,
                            {zero_const, builder.getInt32(distance.value().reg), builder.getInt32(distance.value().component)}
                        )
      );
      mine = builder.CreateOr(
          mine, builder.CreateShl(
                    builder.CreateZExt(builder.CreateFCmpULT(value, llvm::ConstantFP::get(types._float, 0)), types._int),
                    distance.index()
                )
      );
    }
    llvm::Value *all = mine;
    for (uint32_t back = 0; back + 1 < vertices; back++)
      all = builder.CreateAnd(all, builder.CreateLoad(types._int, behind[back]));
    builder.CreateStore(builder.CreateLoad(types._int, behind[0]), behind[1]);
    builder.CreateStore(mine, behind[0]);
    auto culled = builder.CreateAnd(complete, builder.CreateICmpNE(all, zero_const));
    air.CreateSetMeshPrimitiveCulled(primitive, vertices == 2 && collapse_lines ? builder.getFalse() : culled);
    return collapse_lines ? culled : nullptr;
  };

  // what the rasterized stream's emit and cut make of the mesh
  std::function<IREffect()> mesh_emit, mesh_cut;
  if (topology == air::MeshOutputTopology::Triangle) {
    mesh_emit = [&]() -> IREffect {
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      auto current_vertex_offset = builder.CreateLoad(types._int, vertex_offset);
      auto current_vertex_with_offset = builder.CreateAdd(current_vertex_offset, current_write_vertex);

      auto current_primitive_count = builder.CreateLoad(types._int, primitive_count);
      auto current_primitive_idx = builder.CreateAdd(current_primitive_count, current_write_vertex);

      auto even_winding = builder.CreateZExt(
          builder.CreateICmpEQ(zero_const, builder.CreateAnd(current_write_vertex, one_const)), types._int
      );

      MeshOutputContext gs_out_ctx{current_vertex_with_offset, current_primitive_idx};
      for (auto &h : gs_output_handlers) {
        co_yield h(gs_out_ctx);
      }
      emit_clip_distances(current_vertex_with_offset);
      cull_primitive(current_write_vertex, current_primitive_count, 3);

      auto invocation_vertex_end = builder.CreateAdd(vertex_base, builder.getInt32(mesh_vertices));
      auto can_index_tri = builder.CreateICmpULT(
          builder.CreateAdd(current_vertex_with_offset, two_const), invocation_vertex_end
      );
      auto *tri_idx_bb = llvm::BasicBlock::Create(context, "tri_idx", function);
      auto *tri_idx_done = llvm::BasicBlock::Create(context, "tri_idx_done", function);
      builder.CreateCondBr(can_index_tri, tri_idx_bb, tri_idx_done);
      builder.SetInsertPoint(tri_idx_bb);
      auto triple_primitive_idx = builder.CreateMul(current_primitive_idx, builder.getInt32(3));
      air.CreateSetMeshIndex(
          builder.CreateAdd(triple_primitive_idx, zero_const), current_vertex_with_offset
      );
      air.CreateSetMeshIndex(
          builder.CreateAdd(triple_primitive_idx, one_const),
          builder.CreateSub(builder.CreateAdd(current_vertex_with_offset, two_const), even_winding)
      );
      air.CreateSetMeshIndex(
          builder.CreateAdd(triple_primitive_idx, two_const),
          builder.CreateAdd(builder.CreateAdd(current_vertex_with_offset, one_const), even_winding)
      );
      builder.CreateBr(tri_idx_done);
      builder.SetInsertPoint(tri_idx_done);

      builder.CreateStore(builder.CreateAdd(one_const, current_write_vertex), next_write_vertex);

      co_return {};
    };
    mesh_cut = [&]() -> IREffect {
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      builder.CreateStore(zero_const, next_write_vertex);

      auto has_valid_primitive = builder.CreateICmpUGT(current_write_vertex, builder.getInt32(2));
      auto add_primitive_count = builder.CreateSelect(
          has_valid_primitive, builder.CreateSub(current_write_vertex, builder.getInt32(2)), zero_const
      );
      auto add_vertex_count = builder.CreateSelect(has_valid_primitive, current_write_vertex, zero_const);
      builder.CreateStore(
          builder.CreateAdd(builder.CreateLoad(types._int, vertex_offset), add_vertex_count), vertex_offset
      );
      builder.CreateStore(
          builder.CreateAdd(builder.CreateLoad(types._int, primitive_count), add_primitive_count), primitive_count
      );
      co_return {};
    };
  } else if (topology == air::MeshOutputTopology::Line) {
    mesh_emit = [&]() -> IREffect {
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      builder.CreateStore(builder.CreateAdd(one_const, current_write_vertex), next_write_vertex);

      auto current_vertex_offset = builder.CreateLoad(types._int, vertex_offset);
      auto current_vertex_with_offset = builder.CreateAdd(current_vertex_offset, current_write_vertex);

      auto current_primitive_count = builder.CreateLoad(types._int, primitive_count);
      auto current_primitive_idx = builder.CreateAdd(current_primitive_count, current_write_vertex);

      MeshOutputContext gs_out_ctx{current_vertex_with_offset, current_primitive_idx};
      for (auto &h : gs_output_handlers) {
        co_yield h(gs_out_ctx);
      }
      emit_clip_distances(current_vertex_with_offset);
      // a culled line ends where it starts, which draws nothing. before the strip has a line the write goes to this
      // vertex's own line, which is written again below
      if (auto culled = cull_primitive(current_write_vertex, current_primitive_count, 2)) {
        auto complete = builder.CreateICmpUGE(current_write_vertex, one_const);
        auto line = builder.CreateSelect(complete, builder.CreateSub(current_primitive_idx, one_const), current_primitive_idx);
        air.CreateSetMeshIndex(
            builder.CreateAdd(builder.CreateMul(line, builder.getInt32(2)), one_const),
            builder.CreateSelect(
                complete,
                builder.CreateSelect(culled, builder.CreateSub(current_vertex_with_offset, one_const), current_vertex_with_offset),
                builder.CreateAdd(current_vertex_with_offset, one_const)
            )
        );
      }

      auto invocation_vertex_end = builder.CreateAdd(vertex_base, builder.getInt32(mesh_vertices));
      auto can_index_line = builder.CreateICmpULT(
          builder.CreateAdd(current_vertex_with_offset, one_const), invocation_vertex_end
      );
      auto *line_idx_bb = llvm::BasicBlock::Create(context, "line_idx", function);
      auto *line_idx_done = llvm::BasicBlock::Create(context, "line_idx_done", function);
      builder.CreateCondBr(can_index_line, line_idx_bb, line_idx_done);
      builder.SetInsertPoint(line_idx_bb);
      auto double_primitive_idx = builder.CreateMul(current_primitive_idx, builder.getInt32(2));
      air.CreateSetMeshIndex(
          builder.CreateAdd(double_primitive_idx, zero_const), current_vertex_with_offset
      );
      air.CreateSetMeshIndex(
          builder.CreateAdd(double_primitive_idx, one_const),
          builder.CreateAdd(current_vertex_with_offset, one_const)
      );
      builder.CreateBr(line_idx_done);
      builder.SetInsertPoint(line_idx_done);

      co_return {};
    };
    mesh_cut = [&]() -> IREffect {
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      builder.CreateStore(zero_const, next_write_vertex);

      auto has_valid_primitive = builder.CreateICmpUGT(current_write_vertex, builder.getInt32(1));
      auto add_primitive_count = builder.CreateSelect(
          has_valid_primitive, builder.CreateSub(current_write_vertex, builder.getInt32(1)), zero_const
      );
      auto add_vertex_count = builder.CreateSelect(has_valid_primitive, current_write_vertex, zero_const);
      builder.CreateStore(
          builder.CreateAdd(builder.CreateLoad(types._int, vertex_offset), add_vertex_count), vertex_offset
      );
      builder.CreateStore(
          builder.CreateAdd(builder.CreateLoad(types._int, primitive_count), add_primitive_count), primitive_count
      );
      co_return {};
    };
  } else {
    mesh_emit = [&]() -> IREffect {
      // only one accumulator to maintain, simple one ~
      auto current_write_vertex = builder.CreateLoad(types._int, next_write_vertex);
      builder.CreateStore(builder.CreateAdd(one_const, current_write_vertex), next_write_vertex);
      auto point = builder.CreateAdd(vertex_base, current_write_vertex);

      MeshOutputContext gs_out_ctx{point, point};
      for (auto &h : gs_output_handlers) {
        co_yield h(gs_out_ctx);
      }
      emit_clip_distances(point);
      cull_primitive(current_write_vertex, vertex_base, 1);
      air.CreateSetMeshPointSize(point, air.getFloat(1.0));
      air.CreateSetMeshIndex(point, point);
      co_return {};
    };
    mesh_cut = []() -> IREffect {
      // there is nothing to cut!
      co_return {};
    };
  }

  // a primitive of its own each (own_primitives): the strip's last three vertices' output registers, and the primitives
  // emitted (a diamond line's quadrilaterals)
  llvm::Value *emitted = nullptr, *ring = nullptr;
  auto registers_type = llvm::ArrayType::get(types._int4, std::max(max_output_register, 1u));
  auto ring_type = llvm::ArrayType::get(registers_type, 3);
  uint32_t position_reg = ~0u, viewport_reg = ~0u, viewport_component = 0;
  if (own_primitives) {
    {
      llvm::IRBuilder<>::InsertPointGuard guard(builder);
      builder.SetInsertPoint(&*function->getEntryBlock().getFirstInsertionPt());
      ring = builder.CreateAlloca(ring_type);
      emitted = builder.CreateAlloca(types._int);
    }
    builder.CreateStore(zero_const, emitted);
    for (auto &element : pShaderInternal->output_signature) {
      if (element.systemValue() == D3D10_SB_NAME_POSITION)
        position_reg = element.reg();
      if (element.systemValue() == D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX)
        viewport_reg = element.reg(), viewport_component = std::countr_zero(element.mask());
    }
    auto output_at = [&](uint32_t reg) {
      return builder.CreateGEP(registers_type, resource_map.output.ptr_int4, {zero_const, builder.getInt32(reg)});
    };
    auto ring_at = [&](pvalue slot, uint32_t reg) {
      return builder.CreateGEP(ring_type, ring, {zero_const, slot, builder.getInt32(reg)});
    };
    auto real = [&](pvalue bits) { return builder.CreateBitCast(bits, types._float); };
    mesh_emit = [&, ring_at, output_at, real]() -> IREffect {
      auto written = builder.CreateLoad(types._int, next_write_vertex);
      builder.CreateStore(builder.CreateAdd(written, one_const), next_write_vertex);
      for (uint32_t reg = 0; reg < max_output_register; reg++)
        builder.CreateStore(
            builder.CreateLoad(types._int4, output_at(reg)), ring_at(builder.CreateURem(written, builder.getInt32(3)), reg)
        );
      if (position_reg == ~0u)
        co_return {};
      // the triangle this vertex completes, odd ones as (n, n + 2, n + 1), keeping winding
      auto head = builder.GetInsertBlock();
      auto complete = llvm::BasicBlock::Create(context, "conservative_triangle", function);
      auto after = llvm::BasicBlock::Create(context, "conservative_after", function);
      if (builder.GetInsertPoint() != head->end()) {
        auto rest = llvm::SplitBlock(head, &*builder.GetInsertPoint());
        head->getTerminator()->eraseFromParent();
        builder.SetInsertPoint(after);
        builder.CreateBr(rest);
        builder.SetInsertPoint(head);
      }
      builder.CreateCondBr(builder.CreateICmpUGE(written, builder.getInt32(per_primitive - 1)), complete, after);
      builder.SetInsertPoint(complete);
      pvalue slot[3];
      if (per_primitive == 2) {
        // the line this vertex completes, its end repeated as a third corner of no weight
        slot[0] = builder.CreateURem(builder.CreateSub(written, one_const), builder.getInt32(3));
        slot[1] = slot[2] = builder.CreateURem(written, builder.getInt32(3));
      } else {
        auto first = builder.CreateSub(written, two_const);
        auto odd = builder.CreateAnd(first, one_const);
        slot[0] = builder.CreateURem(first, builder.getInt32(3));
        slot[1] = builder.CreateURem(builder.CreateAdd(builder.CreateAdd(first, one_const), odd), builder.getInt32(3));
        slot[2] = builder.CreateURem(builder.CreateSub(builder.CreateAdd(first, two_const), odd), builder.getInt32(3));
      }
      pvalue clip[3];
      for (uint32_t k = 0; k < 3; k++)
        clip[k] = builder.CreateBitCast(builder.CreateLoad(types._int4, ring_at(slot[k], position_reg)), types._float4);
      pvalue viewport_index = zero_const;
      if (viewport_reg != ~0u)
        viewport_index = builder.CreateExtractElement(
            builder.CreateLoad(types._int4, ring_at(slot[0], viewport_reg)), uint64_t(viewport_component)
        );
      auto corner = [&](uint32_t k, uint32_t reg) { return builder.CreateLoad(types._int4, ring_at(slot[k], reg)); };
      // culled by a distance all its corners are behind (15.4.2)
      pvalue behind = builder.getFalse();
      for (auto &distance : pShaderInternal->cull_distance_scalars) {
        pvalue all = builder.getTrue();
        for (uint32_t k = 0; k < per_primitive; k++)
          all = builder.CreateAnd(all, builder.CreateFCmpULT(real(builder.CreateExtractElement(corner(k, distance.reg), uint64_t(distance.component))), llvm::ConstantFP::get(types._float, 0)));
        behind = builder.CreateOr(behind, all);
      }
      if (biased) {
        // the triangle as it is, with its depth bias for the pixel shader
        auto bias = triangle_depth_bias(builder, air, types, clip, function->getArg(viewports_idx), viewport_index).first;
        auto primitive = builder.CreateLoad(types._int, emitted);
        builder.CreateStore(builder.CreateAdd(primitive, one_const), emitted);
        for (uint32_t u = 0; u < 3; u++) {
          for (uint32_t reg = 0; reg < max_output_register; reg++)
            builder.CreateStore(corner(u, reg), output_at(reg));
          auto vertex = builder.CreateAdd(builder.CreateMul(primitive, builder.getInt32(3)), builder.getInt32(u));
          MeshOutputContext gs_out_ctx{vertex, primitive};
          for (auto &h : gs_output_handlers)
            co_yield h(gs_out_ctx);
          emit_clip_distances(vertex);
          air.CreateSetMeshVertexData(vertex, builder.getInt32(bias_at), bias);
          air.CreateSetMeshIndex(vertex, vertex);
        }
        air.CreateSetMeshPrimitiveCulled(primitive, behind);
      }
      if (diamonds) {
        // the line, or the triangle's edges, as quadrilaterals of two triangles each (diamond_lines), clipped by the
        // clip distances there
        std::vector<std::array<pvalue, 3>> distances;
        for (auto &d : pShaderInternal->clip_distance_scalars) {
          auto &values = distances.emplace_back();
          for (uint32_t k = 0; k < 3; k++)
            values[k] = k < per_primitive ? real(builder.CreateExtractElement(corner(k, d.reg), uint64_t(d.component))) : nullptr;
        }
        auto lines = diamond_lines(builder, air, types, clip, per_primitive, distances, function->getArg(viewports_idx), viewport_index);
        auto first = builder.CreateLoad(types._int, emitted);
        builder.CreateStore(builder.CreateAdd(first, builder.getInt32(lines.size())), emitted);
        for (uint32_t e = 0; e < lines.size(); e++) {
          auto quad = builder.CreateAdd(first, builder.getInt32(e));
          auto vertex_base = builder.CreateMul(quad, builder.getInt32(4)), primitive_base = builder.CreateMul(quad, two_const);
          for (uint32_t u = 0; u < 4; u++) {
            // flat inputs are the primitive's first corner's (D3D11.3 8.14)
            conservative_point(
                builder, types, lines[e], u, *pShaderInternal, position_reg, flat_inputs, noperspective_inputs, corner,
                resource_map.output.ptr_int4, 0
            );
            auto vertex = builder.CreateAdd(vertex_base, builder.getInt32(u));
            MeshOutputContext gs_out_ctx{vertex, builder.CreateAdd(primitive_base, builder.getInt32(u / 2))};
            for (auto &h : gs_output_handlers)
              co_yield h(gs_out_ctx);
            conservative_varyings(air, lines[e], u, vertex, conservative_at, barycentrics);
          }
          // (0, 1, 2) and (1, 3, 2), or turned the other way round, counterclockwise where it faces front
          auto index = [&](uint32_t i, uint32_t straight, uint32_t other) {
            air.CreateSetMeshIndex(
                builder.CreateAdd(builder.CreateMul(primitive_base, builder.getInt32(3)), builder.getInt32(i)),
                builder.CreateAdd(vertex_base, builder.CreateSelect(lines[e].clockwise, builder.getInt32(other), builder.getInt32(straight)))
            );
          };
          index(0, 0, 0), index(1, 1, 2), index(2, 2, 1), index(3, 1, 1), index(4, 3, 2), index(5, 2, 3);
          for (uint32_t t = 0; t < 2; t++)
            air.CreateSetMeshPrimitiveCulled(
                builder.CreateAdd(primitive_base, builder.getInt32(t)), builder.CreateOr(lines[e].culled, behind)
            );
        }
      }
      if (!conservative) {
        builder.CreateBr(after);
        builder.SetInsertPoint(after, after->getFirstInsertionPt());
        co_return {};
      }
      auto triangle = conservative_triangle(builder, air, types, clip, function->getArg(viewports_idx), viewport_index);
      auto primitive = builder.CreateLoad(types._int, emitted);
      builder.CreateStore(builder.CreateAdd(primitive, one_const), emitted);
      auto vertex_base = builder.CreateMul(primitive, builder.getInt32(3));
      for (uint32_t u = 0; u < 3; u++) {
        conservative_point(
            builder, types, triangle, u, *pShaderInternal, position_reg, flat_inputs, noperspective_inputs,
            [&](uint32_t k, uint32_t reg) { return builder.CreateLoad(types._int4, ring_at(slot[k], reg)); },
            resource_map.output.ptr_int4
        );
        auto vertex = builder.CreateAdd(vertex_base, builder.getInt32(u));
        MeshOutputContext gs_out_ctx{vertex, primitive};
        for (auto &h : gs_output_handlers)
          co_yield h(gs_out_ctx);
        emit_clip_distances(vertex);
        conservative_varyings(air, triangle, u, vertex, conservative_at, barycentrics);
        air.CreateSetMeshIndex(builder.CreateAdd(vertex_base, builder.getInt32(u)), vertex);
      }
      // culled by a distance all three corners are behind, or by clipping
      pvalue culled = triangle.culled;
      for (auto &distance : pShaderInternal->cull_distance_scalars) {
        pvalue behind = builder.getTrue();
        for (uint32_t k = 0; k < 3; k++) {
          auto value = builder.CreateExtractElement(builder.CreateLoad(types._int4, ring_at(slot[k], distance.reg)), uint64_t(distance.component));
          behind = builder.CreateAnd(behind, builder.CreateFCmpULT(real(value), llvm::ConstantFP::get(types._float, 0)));
        }
        culled = builder.CreateOr(culled, behind);
      }
      air.CreateSetMeshPrimitiveCulled(primitive, culled);
      builder.CreateBr(after);
      builder.SetInsertPoint(after, after->getFirstInsertionPt());
      co_return {};
    };
    mesh_cut = [&]() -> IREffect {
      builder.CreateStore(zero_const, next_write_vertex);
      co_return {};
    };
  }

  // stream output: per stream, the elements that go out, its buffer slots, and while it runs, the primitives this
  // invocation has completed and the vertices of its current strip, the last three kept
  uint32_t vertices_per_primitive = topology == air::MeshOutputTopology::Triangle ? 3
                                    : topology == air::MeshOutputTopology::Line   ? 2
                                                                                  : 1;
  // the primitives the shader generates on all its streams, from how far each stream's strip has come
  pvalue generated = nullptr, strip_length[4] = {};
  if (statistics) {
    builder.CreateStore(zero_const, generated = builder.CreateAlloca(types._int));
    for (auto &length : strip_length)
      builder.CreateStore(zero_const, length = builder.CreateAlloca(types._int));
  }
  std::vector<uint32_t> so_elements[4];
  uint32_t so_slots[4] = {};
  for (uint32_t i = 0; so && i < so->num_elements; i++) {
    so_elements[so->elements[i].stream].push_back(i);
    so_slots[so->elements[i].stream] |= 1u << so->elements[i].output_slot;
  }
  llvm::Value *so_count[4] = {}, *so_strip[4] = {}, *so_ring[4] = {}, *so_base[4] = {}, *so_limit[4] = {},
              *so_snapshot[4] = {}, *so_address[4] = {}, *so_scratch = nullptr;
  auto i64 = [&](pvalue v) { return builder.CreateZExt(v, types._long); };
  auto output_component = [&](const SM50_STREAM_OUTPUT_ELEMENT2 &e) {
    return builder.CreateLoad(
        types._int, builder.CreateGEP(
                        llvm::ArrayType::get(types._int4, max_output_register), resource_map.output.ptr_int4,
                        {zero_const, builder.getInt32(e.reg_id), builder.getInt32(e.component)}
                    )
    );
  };
  // what is built next runs only when `cond` holds, until the returned block: an emit may be built mid-block (DXIL),
  // which then splits there
  auto guard = [&](pvalue cond) {
    auto block = builder.GetInsertBlock();
    auto then = llvm::BasicBlock::Create(context, "so_then", block->getParent());
    llvm::BasicBlock *merge;
    if (builder.GetInsertPoint() == block->end()) {
      merge = llvm::BasicBlock::Create(context, "so_merge", block->getParent());
    } else {
      merge = llvm::SplitBlock(block, &*builder.GetInsertPoint());
      block->getTerminator()->eraseFromParent();
      builder.SetInsertPoint(block);
    }
    builder.CreateCondBr(cond, then, merge);
    builder.SetInsertPoint(then);
    return merge;
  };
  auto rejoin = [&](llvm::BasicBlock *merge) {
    builder.CreateBr(merge);
    builder.SetInsertPoint(merge, merge->begin());
  };
  // a completed primitive of stream `s`, whose vertex j's element k is value(j, k): the second pass writes it, in
  // order after every one before it, unless it would not fit in all the stream's buffers
  auto so_primitive = [&](uint32_t s, std::function<pvalue(uint32_t, uint32_t)> value) {
    auto index = builder.CreateLoad(types._int, so_count[s]);
    builder.CreateStore(builder.CreateAdd(index, one_const), so_count[s]);
    if (so->counting)
      return;
    auto g = builder.CreateAdd(so_base[s], i64(index));
    auto written = guard(builder.CreateICmpULT(g, so_limit[s]));
    for (uint32_t j = 0; j < vertices_per_primitive; j++)
      for (uint32_t k = 0; k < so_elements[s].size(); k++) {
        auto &e = so->elements[so_elements[s][k]];
        if (e.reg_id == ~0u)
          continue;
        auto vertex = builder.CreateAdd(builder.CreateMul(g, builder.getInt64(vertices_per_primitive)), builder.getInt64(j));
        auto at = builder.CreateAdd(
            builder.CreateAdd(so_address[e.output_slot], so_snapshot[e.output_slot]),
            builder.CreateAdd(builder.CreateMul(vertex, builder.getInt64(so->strides[e.output_slot])), builder.getInt64(e.offset))
        );
        builder.CreateStore(
            value(j, k), builder.CreateIntToPtr(at, types._int->getPointerTo((uint32_t)air::AddressSpace::device))
        );
      }
    rejoin(written);
  };
  // an emit completes a point, or a strip's line or triangle (odd triangles as (n, n + 2, n + 1), keeping winding)
  auto so_emit = [&](uint32_t s) {
    if (so_elements[s].empty())
      return;
    auto &elements = so_elements[s];
    if (vertices_per_primitive == 1) {
      so_primitive(s, [&](uint32_t, uint32_t k) { return output_component(so->elements[elements[k]]); });
      return;
    }
    auto ring_type = llvm::ArrayType::get(llvm::ArrayType::get(types._int, elements.size()), 3);
    auto n = builder.CreateLoad(types._int, so_strip[s]);
    for (uint32_t k = 0; k < elements.size(); k++)
      if (so->elements[elements[k]].reg_id != ~0u)
        builder.CreateStore(
            output_component(so->elements[elements[k]]),
            builder.CreateGEP(ring_type, so_ring[s], {zero_const, builder.CreateURem(n, builder.getInt32(3)), builder.getInt32(k)})
        );
    auto count = builder.CreateAdd(n, one_const);
    builder.CreateStore(count, so_strip[s]);
    auto next = guard(builder.CreateICmpUGE(count, builder.getInt32(vertices_per_primitive)));
    auto first = builder.CreateSub(count, builder.getInt32(vertices_per_primitive));
    auto odd = vertices_per_primitive == 3 ? builder.CreateAnd(first, one_const) : zero_const;
    pvalue positions[3] = {
        first, builder.CreateAdd(builder.CreateAdd(first, one_const), odd),
        builder.CreateSub(builder.CreateAdd(first, two_const), odd)
    };
    so_primitive(s, [&](uint32_t j, uint32_t k) {
      return builder.CreateLoad(
          types._int, builder.CreateGEP(
                          ring_type, so_ring[s],
                          {zero_const, builder.CreateURem(positions[j], builder.getInt32(3)), builder.getInt32(k)}
                      )
      );
    });
    rejoin(next);
  };
  // stream output sees every stream, the rasterizer only its own. every emit counts towards maxvertexcount, whatever
  // its stream, and one past it is dropped: "Hardware must enforce the limit above by stopping writes" (D3D11.3 13.3),
  // so it is in neither stream output, the statistics nor the mesh
  resource_map.call_emit = [&](uint32_t stream) -> IREffect {
    auto emitted = builder.CreateLoad(types._int, emits);
    builder.CreateStore(builder.CreateAdd(emitted, one_const), emits);
    auto after_emit = guard(builder.CreateICmpULT(emitted, builder.getInt32(max_vertex_out)));
    if (statistics && stream < 4) {
      auto length = builder.CreateAdd(builder.CreateLoad(types._int, strip_length[stream]), one_const);
      builder.CreateStore(length, strip_length[stream]);
      auto whole = builder.CreateICmpUGE(length, builder.getInt32(vertices_per_primitive));
      builder.CreateStore(
          builder.CreateAdd(builder.CreateLoad(types._int, generated), builder.CreateZExt(whole, types._int)), generated
      );
    }
    if (so && stream < 4)
      so_emit(stream);
    if (stream == rasterized_stream && rasterized_emits) {
      auto drawn = builder.CreateLoad(types._int, rasterized_emits);
      builder.CreateStore(builder.CreateAdd(drawn, one_const), rasterized_emits);
      auto after_mesh = guard(builder.CreateICmpULT(drawn, builder.getInt32(mesh_vertices)));
      co_yield mesh_emit();
      rejoin(after_mesh);
    } else if (stream == rasterized_stream) {
      co_yield mesh_emit();
    }
    rejoin(after_emit);
    co_return {};
  };
  resource_map.call_cut = [&](uint32_t stream) -> IREffect {
    if (statistics && stream < 4)
      builder.CreateStore(zero_const, strip_length[stream]);
    if (so && stream < 4 && so_strip[stream])
      builder.CreateStore(zero_const, so_strip[stream]);
    if (stream == rasterized_stream)
      co_yield mesh_cut();
    co_return {};
  };

  // the geometry payload's words; a tessellated primitive has none of them
  auto payload = function->getArg(payload_idx);
  auto valid_primitive_mask =
      builder.CreateLoad(types._int, builder.CreateConstInBoundsGEP1_32(types._int, payload, 1));
  auto warp_id =
      builder.CreateLoad(types._int, builder.CreateConstInBoundsGEP1_32(types._int, payload, 2));

  // a strip's primitive counts the whole ones before it, in the warp and (the carry) before the warp
  auto below = builder.CreateSub(builder.CreateShl(one_const, primitive_id_in_warp), one_const);
  auto before = builder.CreateLoad(types._int, builder.CreateConstInBoundsGEP1_32(types._int, payload, kPayloadPrimitivesBefore));
  auto strip_offset = builder.CreateLoad(
      types._int,
      builder.CreateConstInBoundsGEP1_32(types._int, payload, payload_strip_offset(pVertexStage->max_output_register))
  );
  bool restarts = is_strip && pShaderInternal->gs_input_primitive != D3D10_SB_PRIMITIVE_POINT;
  resource_map.patch_id = restarts
                              ? builder.CreateAdd(
                                    before,
                                    air.CreateIntUnOp(llvm::air::AIRBuilder::popcount, builder.CreateAnd(valid_primitive_mask, below))
                                )
                              : builder.CreateAdd(
                                    builder.CreateMul(warp_id, builder.getInt32(warp_primitive_count)), primitive_id_in_warp
                                );
  auto strip_odd = strip_parity(builder, air, valid_primitive_mask, primitive_id_in_warp, strip_offset);

  auto input_per_vertex_type = llvm::ArrayType::get(types._int4, pVertexStage->max_output_register);
  auto input_per_vertex_type_float = llvm::ArrayType::get(types._float4, pVertexStage->max_output_register);

  auto input_ptr_int4_type = llvm::ArrayType::get(input_per_vertex_type,  vertex_per_primitive);
  auto input_ptr_float4_type = llvm::ArrayType::get(input_per_vertex_type_float, vertex_per_primitive);
  resource_map.input.type_int4 = input_ptr_int4_type;
  resource_map.input.ptr_int4 = builder.CreateAlloca(input_ptr_int4_type);
  resource_map.input.type_float4 = input_ptr_float4_type;
  resource_map.input.ptr_float4 = builder.CreateBitCast(
      resource_map.input.ptr_int4,
      input_ptr_float4_type->getPointerTo()
  );
  resource_map.input_element_count = pVertexStage->max_output_register;

  resource_map.output.type_int4 = llvm::ArrayType::get(types._int4, max_output_register);
  resource_map.output.ptr_int4 = builder.CreateAlloca(resource_map.output.type_int4);
  // as a vertex shader's (convert_dxbc_vertex_shader)
  builder.CreateStore(llvm::ConstantAggregateZero::get(resource_map.output.type_int4),
                      resource_map.output.ptr_int4);
  resource_map.output.type_float4 = llvm::ArrayType::get(types._float4, max_output_register);
  resource_map.output.ptr_float4 = builder.CreateBitCast(
      resource_map.output.ptr_int4, resource_map.output.type_float4->getPointerTo()
  );
  resource_map.output_element_count = max_output_register;

  setup_temp_register(shader_info, resource_map, types, module, builder);
  setup_immediate_constant_buffer(shader_info, resource_map, types, module, builder);

  // this invocation's place: draw instance, object threadgroup, primitive, geometry instance. after a tessellator, its
  // place in its draw instance's patch group (`so_warp`, which the hull stage leaves in the payload): its workload
  // (`so_workload` among the draw's), the workload's primitive and the geometry instance. a workload's invocations
  // come in that order, and those of its primitives that are run first: of a shader that emits the same each time
  // (fixed_stream_primitives) an invocation's place gives those before it in the workload, and only the workloads'
  // totals are kept
  pvalue so_invocation = nullptr, so_warp = nullptr, so_groups = nullptr, so_counts = nullptr, so_workload = nullptr;
  uint32_t so_workloads = 0, so_per_workload = 0;
  std::optional<std::array<uint32_t, 4>> so_fixed;
  pvalue so_tessellated = nullptr;
  if (so && pHullStage) {
    auto factor = get_final_maxtessfactor(pHullStage, pArgs).second;
    so_workloads = get_max_potential_workload_count(factor, pHullStage->tessellation_domain, pHullStage->tessellation_partition) *
                   next_pow2(32 / next_pow2(pHullStage->hull_maximum_threads_per_patch));
    auto [primitives, instances] = mesh_threadgroups_per_workload(pHullStage, pArgs, factor);
    so_per_workload = primitives * instances;
    so_fixed = fixed_stream_primitives(pShaderInternal);
    so_tessellated = builder.CreateBitCast(function->getArg(payload_idx), tessellation_payload->getPointerTo(6));
  }
  if (so) {
    auto targets_type = stream_output_targets_type(context, types);
    auto targets = function->getArg(so_idx);
    auto field = [&](uint32_t f, int32_t i = -1) {
      auto ptr = builder.CreateStructGEP(targets_type, targets, f);
      if (i >= 0)
        ptr = builder.CreateConstInBoundsGEP2_32(targets_type->getElementType(f), ptr, 0, i);
      return builder.CreateLoad(i < 0 ? targets_type->getElementType(f) : types._long, ptr);
    };
    so_scratch = builder.CreateIntToPtr(field(3), types._int->getPointerTo((uint32_t)air::AddressSpace::device));
    auto warps = field(4), instances = field(5);
    if (pHullStage) {
      so_warp = builder.CreateLoad(
          types._int, builder.CreateGEP(tessellation_payload, so_tessellated, {zero_const, builder.getInt32(kTessellationPayloadGroup)})
      );
      so_workload = builder.CreateAdd(builder.CreateMul(so_warp, builder.getInt32(so_workloads)), workload);
      so_invocation = builder.CreateAdd(
          builder.CreateMul(
              builder.CreateAdd(builder.CreateMul(workload, builder.getInt32(so_per_workload / pShaderInternal->gs_instance_count)), primitive_id_in_warp),
              builder.getInt32(pShaderInternal->gs_instance_count)
          ),
          resource_map.gs_instance_id
      );
    } else {
      auto instance = builder.CreateLoad(types._int, builder.CreateConstInBoundsGEP1_32(types._int, payload, 0));
      so_warp = builder.CreateAdd(builder.CreateMul(instance, warps), warp_id);
      so_invocation = builder.CreateAdd(
          builder.CreateMul(
              builder.CreateAdd(builder.CreateMul(so_warp, builder.getInt32(warp_primitive_count)), primitive_id_in_warp),
              builder.getInt32(pShaderInternal->gs_instance_count)
          ),
          resource_map.gs_instance_id
      );
    }
    so_groups = builder.CreateMul(warps, instances);
    so_counts = stream_output_counts(builder, so_groups);
    auto snapshots = builder.CreateBitCast(so_scratch, types._long->getPointerTo((uint32_t)air::AddressSpace::device));
    for (uint32_t b = 0; b < 4; b++) {
      so_address[b] = field(0, b);
      so_snapshot[b] = so->counting ? nullptr : builder.CreateLoad(types._long, builder.CreateConstInBoundsGEP1_32(types._long, snapshots, b));
    }
    for (uint32_t s = 0; s < 4; s++) {
      if (so_elements[s].empty())
        continue;
      so_count[s] = builder.CreateAlloca(types._int);
      builder.CreateStore(zero_const, so_count[s]);
      so_strip[s] = builder.CreateAlloca(types._int);
      builder.CreateStore(zero_const, so_strip[s]);
      so_ring[s] = builder.CreateAlloca(llvm::ArrayType::get(llvm::ArrayType::get(types._int, so_elements[s].size()), 3));
      if (so->counting)
        continue;
      // a stream's limit: the primitives that fit in every one of its buffers past their start, none when unbound
      so_limit[s] = builder.getInt64(~0ull);
      for (uint32_t b = 0; b < 4; b++) {
        if (!(so_slots[s] & (1u << b)))
          continue;
        auto size = field(1, b);
        auto room = builder.CreateSub(size, builder.CreateSelect(builder.CreateICmpULT(so_snapshot[b], size), so_snapshot[b], size));
        auto fit = builder.CreateUDiv(room, builder.getInt64(uint64_t(vertices_per_primitive) * so->strides[b]));
        fit = builder.CreateSelect(builder.CreateICmpEQ(so_address[b], builder.getInt64(0)), builder.getInt64(0), fit);
        so_limit[s] = builder.CreateSelect(builder.CreateICmpULT(fit, so_limit[s]), fit, so_limit[s]);
      }
      // after a tessellator: those of the groups before (tessellation_stream_output), of the group's workloads before
      // this one and of the workload's invocations before this one
      if (pHullStage) {
        auto qwords = builder.CreateBitCast(
            builder.CreateGEP(tessellation_payload, so_tessellated, {zero_const, builder.getInt32(kTessellationPayloadBefore), zero_const}),
            types._long->getPointerTo(6)
        );
        // the stream's word of the `index`th total or count from `base`
        auto word = [&](pvalue base, pvalue index) {
          return builder.CreateLoad(
              types._int, builder.CreateGEP(types._int, so_scratch, {builder.CreateAdd(base, builder.CreateAdd(builder.CreateMul(index, builder.getInt32(4)), builder.getInt32(s)))})
          );
        };
        auto first_workload = builder.CreateMul(so_warp, builder.getInt32(so_workloads));
        auto workloads = prefix_sum(builder, first_workload, so_workload, [&](pvalue w) { return word(so_counts, w); });
        auto first = builder.CreateMul(workload, builder.getInt32(so_per_workload));
        pvalue invocations;
        if (so_fixed)
          invocations = builder.CreateMul(builder.CreateSub(so_invocation, first), builder.getInt32((*so_fixed)[s]));
        else {
          // the invocations' counts follow the workloads' totals, the group's after the groups' before it
          auto counts = builder.CreateAdd(
              builder.CreateMul(so_groups, builder.getInt32(so_workloads)),
              builder.CreateMul(so_warp, builder.getInt32(so_workloads * so_per_workload))
          );
          invocations = prefix_sum(builder, first, so_invocation, [&](pvalue j) { return word(so_counts, builder.CreateAdd(counts, j)); });
        }
        so_base[s] = builder.CreateAdd(
            builder.CreateLoad(types._long, builder.CreateConstInBoundsGEP1_32(types._long, qwords, s)),
            builder.CreateAdd(i64(workloads), i64(invocations))
        );
        continue;
      }
      // its first primitive: those of the object threadgroups before (the object stage summed them) and of this
      // group's invocations before this one
      auto before = builder.CreateLoad(
          types._long, builder.CreateBitCast(
                           builder.CreateConstInBoundsGEP1_32(
                               types._int, payload, payload_stream_output_base(pVertexStage->max_output_register) + 2 * s
                           ),
                           types._long->getPointerTo(payload->getType()->getPointerAddressSpace())
                       )
      );
      // in one pass every invocation of the group's whole primitives, the first ones, completes the same
      if (so->single_pass) {
        auto fixed = fixed_stream_primitives(pShaderInternal);
        if (!fixed)
          return llvm::make_error<UnsupportedFeature>("one-pass stream output of a geometry shader whose emits vary");
        auto instances = builder.getInt32(pShaderInternal->gs_instance_count);
        auto whole = air.CreateIntUnOp(llvm::air::AIRBuilder::popcount, valid_primitive_mask);
        auto invocation = builder.CreateSelect(
            builder.CreateICmpULT(primitive_id_in_warp, whole),
            builder.CreateAdd(builder.CreateMul(primitive_id_in_warp, instances), resource_map.gs_instance_id),
            builder.CreateMul(whole, instances)
        );
        so_base[s] = builder.CreateAdd(before, builder.CreateMul(i64(invocation), builder.getInt64((*fixed)[s])));
        continue;
      }
      auto from = builder.CreateMul(so_warp, builder.getInt32(warp_primitive_count * pShaderInternal->gs_instance_count));
      auto head = builder.GetInsertBlock();
      auto loop = llvm::BasicBlock::Create(context, "so_prefix", function, active_);
      auto done = llvm::BasicBlock::Create(context, "so_prefixed", function, active_);
      builder.CreateCondBr(builder.CreateICmpULT(from, so_invocation), loop, done);
      builder.SetInsertPoint(loop);
      auto j = builder.CreatePHI(types._int, 2), sum = builder.CreatePHI(types._int, 2);
      j->addIncoming(from, head);
      sum->addIncoming(zero_const, head);
      auto count = builder.CreateLoad(
          types._int, builder.CreateGEP(
                          types._int, so_scratch,
                          {builder.CreateAdd(so_counts, builder.CreateAdd(builder.CreateMul(j, builder.getInt32(4)), builder.getInt32(s)))}
                      )
      );
      auto next_sum = builder.CreateAdd(sum, count), next_j = builder.CreateAdd(j, one_const);
      j->addIncoming(next_j, loop);
      sum->addIncoming(next_sum, loop);
      builder.CreateCondBr(builder.CreateICmpULT(next_j, so_invocation), loop, done);
      builder.SetInsertPoint(done);
      auto total = builder.CreatePHI(types._int, 2);
      total->addIncoming(zero_const, head);
      total->addIncoming(next_sum, loop);
      so_base[s] = builder.CreateAdd(before, i64(total));
    }
  }

  // the domain shader's patch is its workload's; the grid has more threadgroups than most workloads have primitives
  struct context domain_context{
      .builder = builder,
      .air = air,
      .binding = pHullStage ? *domain_binding : *binding_map,
      .llvm = context,
      .module = module,
      .function = function,
      .resource = domain_map,
      .types = types,
      .pso_sample_mask = 0xffffffff,
      .shader_type = pVertexStage->shader_type,
      .metal_version = metal_version,
      .simd_width = sm50_common ? sm50_common->simd_width : 0,
      .own_signature = false,
  };
  dxbc::Converter domain(air, domain_context, domain_map);
  pvalue workloads = nullptr;
  if (pHullStage) {
    setup_temp_register(&pVertexStage->shader_info, domain_map, types, module, builder);
    setup_immediate_constant_buffer(&pVertexStage->shader_info, domain_map, types, module, builder);
    workloads = setup_domain_stage(pVertexStage, pHullStage, tessellation_payload, payload, workload, domain_context);
    // every primitive of a patch has the patch's number (D3D11.3 11.7.9.1)
    resource_map.patch_id = domain_map.patch_id;
  }
  auto corner_location = [&](pvalue corner) {
    return domain.DomainGetPrimitiveLocation(workload, primitive_id_in_warp, corner, get_output_primitive(pHullStage), workloads);
  };
  if (pHullStage) {
    auto first = llvm::BasicBlock::Create(context, "first_thread", function, active_);
    auto idle = llvm::BasicBlock::Create(context, "idle", function, active_);
    builder.CreateCondBr(
        builder.CreateICmpEQ(builder.CreateExtractElement(function->getArg(thread_idx), 0ull), zero_const), first, idle
    );
    builder.SetInsertPoint(idle);
    builder.CreateRetVoid();
    builder.SetInsertPoint(first);
  }
  llvm::Value *active = pHullStage ? corner_location(zero_const).second
                                   : builder.CreateICmpNE(
                                         builder.CreateAnd(valid_primitive_mask, builder.CreateShl(one_const, primitive_id_in_warp)),
                                         zero_const
                                     );
  if (packed)
    active = builder.CreateAnd(in_warp, active);
  builder.CreateCondBr(active, active_, epilogue_bb);
  builder.SetInsertPoint(active_);

  auto vertices_ptr = builder.CreateBitCast(
      builder.CreateConstInBoundsGEP1_32(types._int, function->getArg(payload_idx), 4),
      types._int4->getPointerTo((uint32_t)air::AddressSpace::object_data)
  );

  auto load_vertex = [&](pvalue vertex_index, uint32_t vid) {
    for (unsigned reg = 0; reg < pVertexStage->max_output_register; reg++) {
      builder.CreateStore(
          builder.CreateLoad(
              types._int4, builder.CreateGEP(
                               types._int4, vertices_ptr,
                               {builder.CreateAdd(
                                   builder.CreateMul(vertex_index, builder.getInt32(pVertexStage->max_output_register)),
                                   builder.getInt32(reg)
                               )}
                           )
          ),
          builder.CreateGEP(
              input_ptr_int4_type, resource_map.input.ptr_int4,
              {zero_const, builder.getInt32(vid), builder.getInt32(reg)}
          )
      );
    }
  };

  if (pHullStage) {
    // the domain shader makes the primitive's vertices, a corner at a time
    auto head = builder.GetInsertBlock();
    auto next_corner = llvm::BasicBlock::Create(context, "corner", function);
    auto made = llvm::BasicBlock::Create(context, "corner_made", function);
    auto assembled = llvm::BasicBlock::Create(context, "assembled", function);
    builder.CreateBr(next_corner);
    builder.SetInsertPoint(next_corner);
    auto corner = builder.CreatePHI(types._int, 2);
    corner->addIncoming(zero_const, head);
    domain_map.domain = domain_location(corner_location(corner).first, builder, air);
    // the counting pass of a stream output draw runs the domain shader again too
    air.DiscardWrites = so && so->counting;
    auto entry = convert_basicblocks(pVertexStage->entry(), domain_context, made);
    air.DiscardWrites = false;
    if (auto err = entry.takeError())
      return err;
    builder.CreateBr(entry.get());
    builder.SetInsertPoint(made);
    for (unsigned reg = 0; reg < pVertexStage->max_output_register; reg++)
      builder.CreateStore(
          builder.CreateLoad(
              types._int4,
              builder.CreateConstInBoundsGEP2_32(input_per_vertex_type, domain_map.output.ptr_int4, 0, reg)
          ),
          builder.CreateGEP(input_ptr_int4_type, resource_map.input.ptr_int4, {zero_const, corner, builder.getInt32(reg)})
      );
    auto following = builder.CreateAdd(corner, one_const);
    corner->addIncoming(following, builder.GetInsertBlock());
    builder.CreateCondBr(builder.CreateICmpULT(following, builder.getInt32(vertex_per_primitive)), next_corner, assembled);
    builder.SetInsertPoint(assembled);
    // an adjacency strip's triangles come assembled, as a list's
  } else if (restarts && pShaderInternal->gs_input_primitive != D3D10_SB_PRIMITIVE_TRIANGLE_ADJ) {
    auto leading_vertex_index = primitive_id_in_warp;
    switch (pShaderInternal->gs_input_primitive) {
    case microsoft::D3D10_SB_PRIMITIVE_TRIANGLE: {
      /*
      primitive 0: {0, 1, 2}
      primitive 1: {1, 3, 2}
      ...
      primitive n: {n, n + 1 + (n & 1), n + 2 - (n & 1)}

      counted from the strip's start, so a cut restarts the winding
      */
      auto odd_bit = strip_odd;
      load_vertex(leading_vertex_index, 0);
      load_vertex(builder.CreateAdd(builder.CreateAdd(leading_vertex_index, builder.getInt32(1)), odd_bit), 1);
      load_vertex(builder.CreateSub(builder.CreateAdd(leading_vertex_index, builder.getInt32(2)), odd_bit), 2);
      break;
    }
    case microsoft::D3D10_SB_PRIMITIVE_LINE: {
      /*
      primitive 0: {0, 1}
      primitive 1: {1, 2}
      ...
      primitive n: {n, n+1}
      */
      load_vertex(leading_vertex_index, 0);
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(1)), 1);
      break;
    }
    case microsoft::D3D10_SB_PRIMITIVE_LINE_ADJ: {
      /*
      primitive 0: {0, 1, 2, 3}
      primitive 1: {1, 2, 3, 4}
      ...
      primitive n: {n, n+1, n+2, n+3}
      */
      load_vertex(leading_vertex_index, 0);
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(1)), 1);
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(2)), 2);
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(3)), 3);
      break;
    }
    default:
      return llvm::make_error<UnsupportedFeature>(std::format(
          "unhandled geometry shader input primitive strip: {}", (uint32_t)pShaderInternal->gs_input_primitive
      ));
    }
  } else {
    auto leading_vertex_index = builder.CreateMul(builder.getInt32(vertex_per_primitive), primitive_id_in_warp);
    for (uint32_t vid = 0; vid < vertex_per_primitive; vid++) {
      load_vertex(builder.CreateAdd(leading_vertex_index, builder.getInt32(vid)), vid);
    }
  }

  struct context ctx{
      .builder = builder,
      .air = air,
      .binding = *binding_map,
      .llvm = context,
      .module = module,
      .function = function,
      .resource = resource_map,
      .types = types,
      .pso_sample_mask = 0xffffffff,
      .shader_type = pShaderInternal->shader_type,
      .metal_version = metal_version,
  };

  if (auto err = prologue.build(ctx).takeError()) {
    return err;
  }

  // the counting pass of a stream output draw runs the shader again: only the writing pass leaves its writes
  air.DiscardWrites = so && so->counting;
  auto real_entry = convert_basicblocks(pShaderInternal->entry(), ctx, epilogue_bb);
  air.DiscardWrites = false;
  if (auto err = real_entry.takeError()) {
    return err;
  }
  builder.CreateBr(real_entry.get());
  builder.SetInsertPoint(epilogue_bb);

  if (auto err = epilogue.build(ctx).takeError()) {
    return err;
  }
  if (auto err = mesh_cut().build(ctx).takeError()) {
    return err;
  }
  // a point is a primitive as it is emitted; a strip's are counted where it ends
  llvm::Value *rasterized = builder.CreateLoad(
      types._int, own_primitives ? emitted : topology == air::MeshOutputTopology::Point ? next_write_vertex : primitive_count
  );
  // the primitives emitted, as the statistics count them: a wireframe triangle's three quadrilaterals are one, and the
  // mesh has two triangles of each quadrilateral
  llvm::Value *primitives_emitted = diamonds ? builder.CreateUDiv(rasterized, builder.getInt32(edges)) : rasterized;
  if (diamonds)
    rasterized = builder.CreateMul(rasterized, two_const);
  if (packed) {
    // this invocation's own, from its slots' first on
    if (topology != air::MeshOutputTopology::Point)
      rasterized = builder.CreateSub(rasterized, primitive_base);
    // the slots it leaves are culled, each one ending at its first vertex: a strip's last emits wrote primitives it
    // does not have, of vertices past its own
    uint32_t corners = topology == air::MeshOutputTopology::Triangle ? 3 : topology == air::MeshOutputTopology::Line ? 2 : 1;
    auto from = builder.GetInsertBlock();
    auto loop = llvm::BasicBlock::Create(context, "unused_slots", function);
    auto cull = llvm::BasicBlock::Create(context, "cull_slot", function);
    auto culled = llvm::BasicBlock::Create(context, "slots_culled", function);
    builder.CreateBr(loop);
    builder.SetInsertPoint(loop);
    auto slot = builder.CreatePHI(types._int, 2);
    slot->addIncoming(rasterized, from);
    builder.CreateCondBr(builder.CreateICmpULT(slot, builder.getInt32(mesh_vertices)), cull, culled);
    builder.SetInsertPoint(cull);
    auto primitive = builder.CreateAdd(primitive_base, slot);
    air.CreateSetMeshPrimitiveCulled(primitive, builder.getTrue());
    for (uint32_t corner = 0; corner < corners; corner++)
      air.CreateSetMeshIndex(
          builder.CreateAdd(builder.CreateMul(primitive, builder.getInt32(corners)), builder.getInt32(corner)), vertex_base
      );
    slot->addIncoming(builder.CreateAdd(slot, one_const), cull);
    builder.CreateBr(loop);
    builder.SetInsertPoint(culled);
    // and the mesh has every invocation's, which the first thread says
    auto count = llvm::BasicBlock::Create(context, "count_primitives", function);
    auto counted = llvm::BasicBlock::Create(context, "primitives_counted", function);
    builder.CreateCondBr(builder.CreateICmpEQ(thread, zero_const), count, counted);
    builder.SetInsertPoint(count);
    air.CreateSetMeshPrimitiveCount(builder.getInt32(invocations * mesh_vertices));
    builder.CreateBr(counted);
    builder.SetInsertPoint(counted);
  } else {
    air.CreateSetMeshPrimitiveCount(rasterized);
  }
  if (statistics) {
    auto counted = llvm::BasicBlock::Create(context, "counted", function), count = llvm::BasicBlock::Create(context, "count", function, counted);
    builder.CreateCondBr(active, count, counted);
    builder.SetInsertPoint(count);
    // Metal adds 32-bit words: a count's carry goes to its high word
    auto add = [&](uint32_t statistic, pvalue value) {
      auto word = [&](uint32_t half) {
        return builder.CreateConstInBoundsGEP1_32(types._int, function->getArg(statistics_idx), statistic * 2 + half);
      };
      auto low = air.CreateAtomicRMW(llvm::AtomicRMWInst::Add, word(0), value);
      air.CreateAtomicRMW(
          llvm::AtomicRMWInst::Add, word(1),
          builder.CreateZExt(builder.CreateICmpULT(builder.CreateAdd(low, value), low), types._int)
      );
    };
    add(SM50_STATISTIC_GS_INVOCATIONS, one_const);
    add(SM50_STATISTIC_GS_PRIMITIVES, builder.CreateLoad(types._int, generated));
    add(SM50_STATISTIC_RASTERIZED, diamonds ? primitives_emitted : rasterized);
    // an input primitive's first instance takes it; after a tessellator the hull stage took the patch
    if (!pHullStage)
      add(SM50_STATISTIC_GS_INPUTS, builder.CreateZExt(builder.CreateICmpEQ(resource_map.gs_instance_id, zero_const), types._int));
    builder.CreateBr(counted);
    builder.SetInsertPoint(counted);
  }
  // the first pass leaves each invocation's counts and each object threadgroup's totals, and the filled sizes as the
  // draw starts; the second pass's last invocation, which knows every stream's total, moves the filled sizes on
  // after a tessellator the counting pass leaves each invocation's count where it is needed, and adds it to its
  // workload's, group's and block's totals; the hull stage keeps the filled sizes (tessellation_stream_output)
  if (so && pHullStage) {
    auto at = [&](pvalue index) { return builder.CreateGEP(types._int, so_scratch, {index}); };
    auto add = [&](pvalue index, pvalue count) { air.CreateAtomicRMW(llvm::AtomicRMWInst::Add, at(index), count); };
    for (uint32_t s = 0; so->counting && s < 4; s++) {
      if (so_elements[s].empty())
        continue;
      auto count = builder.CreateLoad(types._int, so_count[s]);
      auto stream = [&](pvalue index) { return builder.CreateAdd(builder.CreateMul(index, builder.getInt32(4)), builder.getInt32(s)); };
      if (!so_fixed)
        builder.CreateStore(
            count, at(builder.CreateAdd(
                       so_counts, stream(builder.CreateAdd(
                                      builder.CreateMul(so_groups, builder.getInt32(so_workloads)),
                                      builder.CreateAdd(builder.CreateMul(so_warp, builder.getInt32(so_workloads * so_per_workload)), so_invocation)
                                  ))
                   ))
        );
      add(builder.CreateAdd(so_counts, stream(so_workload)), count);
      add(builder.CreateAdd(builder.getInt32(kStreamOutputTotals), stream(so_warp)), count);
      add(builder.CreateAdd(stream_output_blocks(builder, so_groups), stream(builder.CreateLShr(so_warp, kStreamOutputBlockShift))), count);
    }
  } else if (so) {
    auto at = [&](pvalue index) { return builder.CreateGEP(types._int, so_scratch, {index}); };
    auto targets_type = stream_output_targets_type(context, types);
    auto filled = [&](uint32_t b) {
      return builder.CreateLoad(
          types._long, builder.CreateConstInBoundsGEP2_32(
                           targets_type->getElementType(2), builder.CreateStructGEP(targets_type, function->getArg(so_idx), 2), 0, b
                       )
      );
    };
    auto last = so->counting ? builder.CreateICmpEQ(so_invocation, zero_const)
                             : builder.CreateICmpEQ(
                                   builder.CreateAdd(so_invocation, one_const),
                                   builder.CreateMul(
                                       so_groups, builder.getInt32(warp_primitive_count * pShaderInternal->gs_instance_count)
                                   )
                               );
    for (uint32_t s = 0; so->counting && s < 4; s++) {
      if (so_elements[s].empty())
        continue;
      auto count = builder.CreateLoad(types._int, so_count[s]);
      builder.CreateStore(count, at(builder.CreateAdd(so_counts, builder.CreateAdd(builder.CreateMul(so_invocation, builder.getInt32(4)), builder.getInt32(s)))));
      air.CreateAtomicRMW(
          llvm::AtomicRMWInst::Add,
          at(builder.CreateAdd(builder.getInt32(kStreamOutputTotals), builder.CreateAdd(builder.CreateMul(so_warp, builder.getInt32(4)), builder.getInt32(s)))),
          count
      );
      auto block = builder.CreateLShr(so_warp, kStreamOutputBlockShift);
      air.CreateAtomicRMW(
          llvm::AtomicRMWInst::Add,
          at(builder.CreateAdd(stream_output_blocks(builder, so_groups), builder.CreateAdd(builder.CreateMul(block, builder.getInt32(4)), builder.getInt32(s)))),
          count
      );
    }
    auto once = llvm::BasicBlock::Create(context, "so_once", function), end = llvm::BasicBlock::Create(context, "so_end", function);
    builder.CreateCondBr(last, once, end);
    builder.SetInsertPoint(once);
    auto snapshots = builder.CreateBitCast(so_scratch, types._long->getPointerTo((uint32_t)air::AddressSpace::device));
    for (uint32_t b = 0; b < 4; b++) {
      uint32_t stream = 4;
      for (uint32_t s = 0; s < 4; s++)
        if (so_slots[s] & (1u << b))
          stream = s;
      if (stream == 4)
        continue;
      // a filled size is 32 bits (Microsoft Learn, Stream Output Counters), 4-byte aligned
      auto location = builder.CreateIntToPtr(filled(b), types._int->getPointerTo((uint32_t)air::AddressSpace::device));
      auto bound = llvm::BasicBlock::Create(context, "so_bound", function), skip = llvm::BasicBlock::Create(context, "so_skip", function);
      builder.CreateCondBr(builder.CreateICmpNE(filled(b), builder.getInt64(0)), bound, skip);
      builder.SetInsertPoint(bound);
      if (so->counting) {
        builder.CreateStore(i64(builder.CreateLoad(types._int, location)), builder.CreateConstInBoundsGEP1_32(types._long, snapshots, b));
      } else {
        auto total = builder.CreateAdd(so_base[stream], i64(builder.CreateLoad(types._int, so_count[stream])));
        auto written = builder.CreateSelect(builder.CreateICmpULT(total, so_limit[stream]), total, so_limit[stream]);
        builder.CreateStore(
            builder.CreateTrunc(
                builder.CreateAdd(so_snapshot[b], builder.CreateMul(written, builder.getInt64(uint64_t(vertices_per_primitive) * so->strides[b]))),
                types._int
            ),
            location
        );
      }
      builder.CreateBr(skip);
      builder.SetInsertPoint(skip);
    }
    for (uint32_t s = 0; !so->counting && s < 4; s++) {
      if (so_elements[s].empty())
        continue;
      auto total = builder.CreateAdd(so_base[s], i64(builder.CreateLoad(types._int, so_count[s])));
      auto written = builder.CreateSelect(builder.CreateICmpULT(total, so_limit[s]), total, so_limit[s]);
      add_stream_output_statistics(
          builder, types,
          builder.CreateLoad(types._long, builder.CreateConstInBoundsGEP2_32(
                                              targets_type->getElementType(6), builder.CreateStructGEP(targets_type, function->getArg(so_idx), 6), 0, s
                                          )),
          written, total
      );
    }
    builder.CreateBr(end);
    builder.SetInsertPoint(end);
  }

  builder.CreateRetVoid();
  module.getOrInsertNamedMetadata("air.mesh")->addOperand(function_metadata);

  return llvm::Error::success();
}

// the mesh stage of a pipeline with stream output and no geometry shader, which gets no threadgroups: its payload is
// the object stage's (SM50StreamOutputDirect)
llvm::Error
convert_null_geometry_shader(
    const SM50ShaderInternal *pVertexStage, const char *name, llvm::LLVMContext &context, llvm::Module &module,
    bool direct
) {
  air::FunctionSignatureBuilder func_signature;
  func_signature.DefineInput(air::InputPayload{
      .size = direct ? uint32_t(SM50_STREAM_OUTPUT_DIRECT_PAYLOAD_SIZE)
                     : SM50GeometryPayloadSize(pVertexStage->max_output_register)
  });
  func_signature.DefineInput(air::InputMesh{1, 1, air::MeshOutputTopology::Point});
  auto [function, function_metadata] = func_signature.CreateFunction(name, context, module, 0, false);
  llvm::IRBuilder<> builder(llvm::BasicBlock::Create(context, "entry", function));
  setup_metal_version(module, SM50_SHADER_METAL_310);
  builder.CreateRetVoid();
  module.getOrInsertNamedMetadata("air.mesh")->addOperand(function_metadata);
  return llvm::Error::success();
}

// without a geometry shader a primitive is its own vertices: those adjacent to it are seen by nothing (D3D11.3 8.15),
// and an untessellated patch goes to stream output whole (11.8.1.2).
// where its vertex `corner` is among the payload's, for the group's primitive `lane`: a strip's primitives share
// their vertices, odd triangles as (n, n + 2, n + 1) with `odd` counted from the strip's start, unless the object
// stage assembled them, as a list's are
struct OwnVertices {
  uint32_t count = 0, first = 0, every = 1;
};
static OwnVertices
own_vertices(D3D10_SB_PRIMITIVE primitive) {
  switch (primitive) {
  case D3D10_SB_PRIMITIVE_POINT:
    return {1};
  case D3D10_SB_PRIMITIVE_LINE:
    return {2};
  case D3D10_SB_PRIMITIVE_TRIANGLE:
    return {3};
  case D3D10_SB_PRIMITIVE_LINE_ADJ:
    return {2, 1};
  case D3D10_SB_PRIMITIVE_TRIANGLE_ADJ:
    return {3, 0, 2};
  default:
    return {vertices_per_primitive(primitive)};
  }
}
static pvalue
own_vertex(
    llvm::IRBuilder<> &builder, D3D10_SB_PRIMITIVE primitive, bool strip, uint32_t registers, pvalue lane, pvalue odd,
    uint32_t corner
) {
  auto own = own_vertices(primitive);
  auto [vertices, primitives, per_primitive] = get_vertex_primitive_count_in_warp(primitive, strip, registers);
  if (!strip || vertices != primitives)
    return builder.CreateAdd(
        builder.CreateMul(lane, builder.getInt32(per_primitive)), builder.getInt32(own.first + corner * own.every)
    );
  auto at = builder.CreateAdd(lane, builder.getInt32(own.first + corner));
  return own.count < 3 || !corner ? at : corner == 1 ? builder.CreateAdd(at, odd) : builder.CreateSub(at, odd);
}

// the mesh stage of a pipeline without a geometry shader that still has to assemble primitives: each mesh
// threadgroup passes a primitive's own vertices on as the vertex shader output them. Metal has no topologies with
// adjacency, and culls by primitive where Direct3D discards one whose vertices are all behind a cull distance
// (D3D11.3 15.4.2)
llvm::Error
convert_pass_through_geometry_shader(
    const SM50ShaderInternal *pVertexStage, const char *name, llvm::LLVMContext &context, llvm::Module &module,
    SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs
) {
  SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *pso_data = nullptr;
  args_get_data<SM50_SHADER_PSO_GEOMETRY_SHADER, SM50_SHADER_PSO_GEOMETRY_SHADER_DATA>(pArgs, &pso_data);
  auto primitive = (D3D10_SB_PRIMITIVE)pso_data->input_primitive;
  bool strip = pso_data->strip_topology;
  auto own = own_vertices(primitive);
  // a patch reaches the rasterizer only through a tessellator or a geometry shader
  if (!own.count || primitive >= D3D11_SB_PRIMITIVE_1_CONTROL_POINT_PATCH)
    return llvm::make_error<UnsupportedFeature>("a primitive that only a geometry shader can take");
  SM50_SHADER_METAL_VERSION metal_version = SM50_SHADER_METAL_310;
  SM50_SHADER_COMMON_DATA *sm50_common = nullptr;
  if (args_get_data<SM50_SHADER_COMMON, SM50_SHADER_COMMON_DATA>(pArgs, &sm50_common))
    metal_version = sm50_common->metal_version;

  air::AirType types(context);
  air::FunctionSignatureBuilder func_signature;
  uint32_t payload_idx =
      func_signature.DefineInput(air::InputPayload{.size = SM50GeometryPayloadSize(pVertexStage->max_output_register)});
  // a quadrilateral line is a rectangle 1.4 pixels wide, two triangles whose corners take their end's attributes
  // (D3D11.3 3.4.5): what Metal's own lines are not. conservative rasterization of triangles: each the triangle
  // conservative_triangle makes of it
  bool quads = pso_data->quad_lines && own.count == 2,
       conservative = pso_data->conservative && (own.count == 3 || (own.count == 1 && pso_data->conservative_hull));
  // or of one raster sample, the fan of its hull, whose vertices all take the first corner's flat inputs; a point's
  // the hull of its square (conservative_square)
  bool hull = conservative && pso_data->conservative_hull;
  // aliased lines, or a wireframe triangle's edges, each a quadrilateral of two triangles (diamond_lines)
  bool diamonds = pso_data->diamond_lines && own.count >= 2 && !quads && !conservative;
  // or triangles with the depth bias Metal adds only to a depth attachment
  bool biased = pso_data->depth_bias && own.count == 3 && !diamonds && !conservative;
  uint32_t edges = own.count == 3 ? 3 : 1;
  uint32_t corners = quads ? 4 : diamonds ? 4 * edges : hull ? SM50_CONSERVATIVE_HULL_POINTS : own.count,
           primitives = quads ? 2 : diamonds ? 2 * edges : hull ? SM50_CONSERVATIVE_HULL_POINTS - 2 : 1;
  func_signature.DefineInput(air::InputMesh{
      corners, primitives,
      quads || diamonds || hull || own.count == 3 ? air::MeshOutputTopology::Triangle
      : own.count == 2        ? air::MeshOutputTopology::Line
                              : air::MeshOutputTopology::Point
  });
  uint32_t tg_in_grid_idx = func_signature.DefineInput(air::InputThreadgroupPositionInGrid{});
  // a hull's points and triangles are shared among the threadgroup's threads, however many the draw gives it
  uint32_t thread_idx = hull ? func_signature.DefineInput(air::InputThreadPositionInThreadgroup{}) : ~0u,
           threads_idx = hull ? func_signature.DefineInput(air::InputThreadsPerThreadgroup{}) : ~0u;
  func_signature.DefineMeshPrimitiveOutput(air::OutputPrimitiveID{});
  // what the vertex shader outputs, as the mesh's: the position, the layer and viewport its first vertex chooses
  // (viewport 0 with a layer and no viewport index, as SM50ShaderInternal::mesh_handlers), and its other registers as
  // varyings
  // a view instanced draw writes both, a layer of 0 too, to which the draw's location is added
  uint32_t view_idx = DefineViewInstance(func_signature, pArgs);
  auto outputs = [&](D3D10_SB_NAME name) {
    return std::ranges::any_of(pVertexStage->output_signature, [&](auto &out) { return out.systemValue() == name; });
  };
  const bool default_layer = view_idx != ~0u && !outputs(D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX);
  const bool default_viewport =
      (default_layer || pVertexStage->mesh_layer_without_viewport()) && !outputs(D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX);
  if (default_layer)
    func_signature.DefineMeshPrimitiveOutput(air::OutputRenderTargetArrayIndex{});
  if (default_viewport)
    func_signature.DefineMeshPrimitiveOutput(air::OutputViewportArrayIndex{});
  struct Varying {
    uint32_t reg, component, index;
  };
  std::vector<Varying> varyings;
  uint32_t declared = 0;
  for (auto &element : pVertexStage->output_signature) {
    switch (element.systemValue()) {
    case D3D10_SB_NAME_POSITION:
      func_signature.DefineMeshVertexOutput(air::OutputPosition{.type = air::msl_float4});
      continue;
    case D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX:
      func_signature.DefineMeshPrimitiveOutput(air::OutputRenderTargetArrayIndex{});
      continue;
    case D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX:
      func_signature.DefineMeshPrimitiveOutput(air::OutputViewportArrayIndex{});
      continue;
    case D3D10_SB_NAME_UNDEFINED:
    case D3D10_SB_NAME_CLIP_DISTANCE:
    case D3D10_SB_NAME_CULL_DISTANCE:
    case D3D12_SB_NAME_SHADING_RATE:
      break;
    default:
      continue;
    }
    if (std::exchange(declared, declared | 1u << element.reg()) >> element.reg() & 1)
      continue;
    auto component_types = pVertexStage->register_types(element.reg(), element.componentType());
    for (uint32_t c = 0; c < 4; c++) {
      varyings.push_back({element.reg(), c, (uint32_t)varyings.size()});
      func_signature.DefineMeshVertexOutput(air::OutputMeshData{
          .user = varying_name(element.reg(), c), .type = varying_type(component_types[c]), .index = varyings.back().index
      });
    }
  }
  // the clip distances, or as varyings after the others
  bool clip_varyings = pso_data->clip_distance_varyings;
  for (uint32_t i = 0; clip_varyings && i < pVertexStage->clip_distance_scalars.size(); i++)
    func_signature.DefineMeshVertexOutput(air::OutputMeshData{
        .user = clip_varying_name(i), .type = air::msl_float, .index = uint32_t(varyings.size() + i)
    });
  // a diamond line is clipped by them in the mesh stage, its quadrilateral not at all
  if (!clip_varyings && !diamonds && pVertexStage->clip_distance_scalars.size())
    func_signature.DefineMeshVertexOutput(air::OutputClipDistance{.count = pVertexStage->clip_distance_scalars.size()});
  // the pixel shader's barycentrics are the line's, not its quadrilateral's triangles'
  bool rows = quads && pso_data->barycentrics;
  uint32_t rows_at = varyings.size() + (clip_varyings ? pVertexStage->clip_distance_scalars.size() : 0);
  for (uint32_t i = 0; rows && i < SM50_BARYCENTRIC_ROWS; i++)
    func_signature.DefineMeshVertexOutput(air::OutputMeshData{
        .user = "mullion_barycentrics" + std::to_string(i), .type = air::msl_float, .index = rows_at + i
    });
  // the cull distances as the pixel shader of a pipeline that culls in it takes them (SM50_CULL_VARYING), after
  // everything else
  uint32_t culls_at = rows_at + (rows ? SM50_BARYCENTRIC_ROWS : 0) + (conservative || diamonds ? SM50_CONSERVATIVE_VARYINGS + SM50_CONSERVATIVE_RCP_W + SM50_BARYCENTRIC_ROWS : 0);
  bool cull_varyings = pso_data->cull_distance_varyings;
  for (uint32_t i = 0; cull_varyings && i < pVertexStage->cull_distance_scalars.size(); i++)
    func_signature.DefineMeshVertexOutput(
        air::OutputMeshData{.user = cull_varying_name(i), .type = air::msl_float, .index = culls_at + i}
    );
  // and the depth bias, after those
  uint32_t bias_at = culls_at + (cull_varyings ? pVertexStage->cull_distance_scalars.size() : 0);
  if (biased)
    func_signature.DefineMeshVertexOutput(air::OutputMeshData{.user = depth_bias_varying, .type = air::msl_float, .index = bias_at});
  if (pVertexStage->cull_distance_scalars.size() || conservative || diamonds)
    func_signature.DefineMeshPrimitiveOutput(air::OutputPrimitiveCulled{});
  // Metal's points have a size to be given, Direct3D's are a pixel wide (D3D11.3 3.4.6)
  if (own.count == 1 && !hull)
    func_signature.DefineMeshVertexOutput(air::OutputPointSize{});
  // and the viewports, and the window coordinates the pixel shader tests against
  uint32_t viewports_idx = 0, conservative_at = varyings.size();
  if (conservative || diamonds || biased)
    viewports_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
        .buffer_size = {},
        .location_index = SM50_BINDING_INDEX_VIEWPORTS,
        .array_size = 0,
        .memory_access = air::MemoryAccess::read,
        .address_space = air::AddressSpace::constant,
        .type = air::msl_float4,
        .arg_name = "viewports",
        .raster_order_group = {}
    });
  if (conservative || diamonds)
    define_conservative_varyings(
        func_signature, conservative_at, pso_data->barycentrics, diamonds || !hull || pso_data->conservative_inner
    );

  auto raster_scale = DefineRasterScale(func_signature);
  auto [function, function_metadata] = func_signature.CreateFunction(name, context, module, 0, false);
  auto entry = llvm::BasicBlock::Create(context, "entry", function);
  auto active = llvm::BasicBlock::Create(context, "active", function);
  auto done = llvm::BasicBlock::Create(context, "done", function);
  llvm::IRBuilder<> builder(entry);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air({}, builder, nulldbg);
  air.RasterScale = function->getArg(raster_scale);
  LoadViewInstance(air, function, view_idx, true);
  setup_metal_version(module, metal_version);
  auto payload = function->getArg(payload_idx);
  auto word = [&](uint32_t i) {
    return builder.CreateLoad(types._int, builder.CreateConstInBoundsGEP1_32(types._int, payload, i));
  };
  auto lane = builder.CreateExtractElement(function->getArg(tg_in_grid_idx), (uint32_t)0);
  auto valid = word(1);
  auto one = builder.getInt32(1), zero = builder.getInt32(0);
  auto is_valid = builder.CreateICmpNE(builder.CreateAnd(valid, builder.CreateShl(one, lane)), zero);
  auto count = builder.CreateAlloca(types._int);
  builder.CreateStore(zero, count);
  builder.CreateCondBr(is_valid, active, done);

  builder.SetInsertPoint(active);
  // mesh threadgroups each emit one primitive, so its ID counts the draw's preceding primitives (D3D11.3 8.17)
  auto below = builder.CreateSub(builder.CreateShl(one, lane), one);
  auto primitive_id = builder.CreateAdd(
      word(kPayloadPrimitivesBefore), air.CreateIntUnOp(llvm::air::AIRBuilder::popcount, builder.CreateAnd(valid, below))
  );
  for (uint32_t i = 0; !hull && i < primitives; i++)
    air.CreateSetMeshPrimitiveID(builder.getInt32(i), primitive_id);
  uint32_t registers = pVertexStage->max_output_register;
  auto odd = strip_parity(builder, air, valid, lane, word(payload_strip_offset(registers)));
  // component `c` of register `reg` of the primitive's vertex `corner`
  auto component = [&](uint32_t corner, uint32_t reg, uint32_t c) {
    auto vertex = own_vertex(builder, primitive, strip, registers, lane, odd, corner);
    return builder.CreateLoad(
        types._int, builder.CreateGEP(
                        types._int, payload,
                        {builder.CreateAdd(
                            builder.CreateMul(vertex, builder.getInt32(registers * 4)), builder.getInt32(4 + reg * 4 + c)
                        )}
                    )
    );
  };
  auto real = [&](pvalue bits) { return builder.CreateBitCast(bits, types._float); };
  // the first vertex's choice of layer or viewport, which is the primitive's (D3D11.3 15.8.1)
  auto chosen = [&](D3D10_SB_NAME name) -> pvalue {
    for (auto &element : pVertexStage->output_signature)
      if (element.systemValue() == name)
        return component(0, element.reg(), std::countr_zero(element.mask()));
    return nullptr;
  };
  // the viewport it chooses, an out-of-range index meaning viewport 0
  auto viewport = [&] {
    pvalue index = chosen(D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX);
    return index ? builder.CreateSelect(builder.CreateICmpULT(index, builder.getInt32(SM50_VIEWPORTS)), index, zero) : zero;
  };
  pvalue clip[3] = {};
  for (uint32_t corner = 0; corner < own.count; corner++)
    for (auto &element : pVertexStage->output_signature) {
      if (element.systemValue() != D3D10_SB_NAME_POSITION)
        continue;
      clip[corner] = llvm::UndefValue::get(types._float4);
      for (uint32_t c = 0; c < 4; c++)
        clip[corner] = builder.CreateInsertElement(clip[corner], real(component(corner, element.reg(), c)), c);
    }
  // the rectangle's half width in x and y of normalized device coordinates. on the screen the line points along
  // d = (xb wa - xa wb, yb wa - ya wb), whichever side of w = 0 either end is, as d/dt (x/w) = d/w^2 along it; its
  // normal in pixels of the viewport (width and height in the raster scale buffer) is then
  // 0.7 (H dy, W dx) / |(W dx, H dy)| / (W/2, -H/2). a line of no length has no rectangle, and its NaN corners are
  // discarded
  pvalue half_width = nullptr;
  if (quads && clip[0]) {
    auto a = clip[0], b = clip[1];
    auto at = [&](pvalue v, uint32_t i) { return builder.CreateExtractElement(v, i); };
    auto chosen_viewport = viewport();
    auto size = [&](uint32_t i) {
      auto index = builder.CreateAdd(builder.CreateShl(chosen_viewport, 1), builder.getInt32(1 + i));
      return builder.CreateLoad(types._float, builder.CreateGEP(types._float, function->getArg(raster_scale), index));
    };
    auto w = size(0), h = size(1);
    auto sx = builder.CreateFMul(w, builder.CreateFSub(builder.CreateFMul(at(b, 0), at(a, 3)), builder.CreateFMul(at(a, 0), at(b, 3))));
    auto sy = builder.CreateFMul(h, builder.CreateFSub(builder.CreateFMul(at(b, 1), at(a, 3)), builder.CreateFMul(at(a, 1), at(b, 3))));
    constexpr float line_width = 1.4f;
    auto scale = builder.CreateFDiv(
        llvm::ConstantFP::get(types._float, line_width),
        air.CreateFPUnOp(llvm::air::AIRBuilder::sqrt, builder.CreateFAdd(builder.CreateFMul(sx, sx), builder.CreateFMul(sy, sy)), false)
    );
    half_width = builder.CreateInsertElement(
        builder.CreateInsertElement(llvm::ConstantAggregateZero::get(types._float4), builder.CreateFDiv(builder.CreateFMul(scale, sy), w), (uint64_t)0),
        builder.CreateFNeg(builder.CreateFDiv(builder.CreateFMul(scale, sx), h)), 1
    );
  }
  // what of each of the primitive's corners each of a triangle's vertices has: its own corner's, or for a conservative
  // rasterizer's triangle what conservative_triangle finds there
  pvalue over_w[SM50_CONSERVATIVE_HULL_POINTS][3], window_linear[SM50_CONSERVATIVE_HULL_POINTS][3],
      grown[SM50_CONSERVATIVE_HULL_POINTS] = {};
  for (uint32_t u = 0; u < own.count; u++)
    for (uint32_t k = 0; k < 3; k++)
      over_w[u][k] = window_linear[u][k] = air.getFloat(u == k ? 1.0 : 0.0);
  std::optional<ConservativeTriangle> triangle;
  if (conservative && clip[0]) {
    triangle = own.count == 1
                   ? conservative_square(builder, air, types, clip[0], function->getArg(viewports_idx), viewport())
                   : conservative_triangle(builder, air, types, clip, function->getArg(viewports_idx), viewport(), hull, !hull);
    for (uint32_t u = 0; u < triangle->points; u++) {
      for (uint32_t k = 0; k < 3; k++)
        over_w[u][k] = triangle->over_w[u][k], window_linear[u][k] = triangle->linear[u][k];
      grown[u] = triangle->position[u];
    }
  }
  pvalue bias = biased && clip[0] ? triangle_depth_bias(builder, air, types, clip, function->getArg(viewports_idx), viewport()).first : nullptr;
  std::vector<ConservativeTriangle> lines;
  if (diamonds && clip[0]) {
    std::vector<std::array<pvalue, 3>> distances;
    for (auto &d : pVertexStage->clip_distance_scalars) {
      auto &values = distances.emplace_back();
      for (uint32_t k = 0; k < 3; k++)
        values[k] = k < own.count ? real(component(k, d.reg, d.component)) : nullptr;
    }
    lines = diamond_lines(builder, air, types, clip, own.count, distances, function->getArg(viewports_idx), viewport());
  }
  // vertex j's value of what the corners have, `bits` reads them
  auto blend = [&](pvalue(&parts)[ConservativeTriangle::kMostPoints][3], uint32_t j, pvalue sum, auto &&bits) {
    pvalue value = nullptr;
    for (uint32_t k = 0; k < own.count; k++) {
      // a corner of no weight is left out, as an edge's third corner, whose value may be an infinity
      if (auto weight = llvm::dyn_cast<llvm::ConstantFP>(parts[j][k]); weight && weight->isZero())
        continue;
      auto part = builder.CreateFMul(parts[j][k], real(bits(k)));
      value = value ? builder.CreateFAdd(value, part) : part;
    }
    return builder.CreateFDiv(value, sum);
  };
  // a diamond line's quadrilateral's points: its edge's corners weighed there, flat inputs the primitive's first
  // corner's (D3D11.3 8.14)
  auto emit_diamond = [&](pvalue vertex, uint32_t u) {
    auto &line = lines[u / 4];
    uint32_t p = u % 4;
    air.CreateSetMeshPosition(vertex, line.position[p]);
    for (auto &v : varyings) {
      bool integer = pVertexStage->register_types(v.reg, RegisterComponentType::Float)[v.component] != RegisterComponentType::Float;
      pvalue value = component(0, v.reg, v.component);
      if (!integer && !(pso_data->flat_inputs >> v.reg & 1)) {
        bool screen = pso_data->noperspective_inputs >> v.reg & 1;
        value = blend(screen ? line.linear : line.over_w, p, line.sum[p], [&](uint32_t k) { return component(k, v.reg, v.component); });
      }
      air.CreateSetMeshVertexData(vertex, builder.getInt32(v.index), integer ? value : real(value));
    }
    for (auto distance : llvm::enumerate(pVertexStage->clip_distance_scalars))
      if (clip_varyings)
        air.CreateSetMeshVertexData(vertex, varyings.size() + distance.index(), air.getFloat(1));
    conservative_varyings(air, line, p, vertex, conservative_at, pso_data->barycentrics);
  };
  // a quadrilateral's corners are its ends' to either side, the first end's two then the second's
  auto emit = [&](pvalue vertex, uint32_t u) {
    if (diamonds) {
      if (clip[0])
        emit_diamond(vertex, u);
      return;
    }
    uint32_t corner = quads ? u / 2 : hull ? 0 : u;
    if (clip[corner]) {
      pvalue position = triangle ? grown[u] : clip[corner];
      if (half_width) {
        auto offset = builder.CreateFMul(half_width, builder.CreateVectorSplat(4, builder.CreateExtractElement(position, 3)));
        position = u % 2 ? builder.CreateFSub(position, offset) : builder.CreateFAdd(position, offset);
      }
      air.CreateSetMeshPosition(vertex, position);
    }
    for (auto &v : varyings) {
      bool integer = pVertexStage->register_types(v.reg, RegisterComponentType::Float)[v.component] != RegisterComponentType::Float;
      bool flat = integer || (pso_data->flat_inputs >> v.reg & 1);
      // a flat varying is its own corner's, as conservative_point's
      auto value = component(corner, v.reg, v.component);
      if (triangle && !triangle->point && !flat) {
        bool screen = pso_data->noperspective_inputs >> v.reg & 1;
        air.CreateSetMeshVertexData(
            vertex, builder.getInt32(v.index),
            blend(screen ? window_linear : over_w, u, triangle->sum[u], [&](uint32_t k) { return component(k, v.reg, v.component); })
        );
        continue;
      }
      air.CreateSetMeshVertexData(vertex, builder.getInt32(v.index), integer ? value : real(value));
    }
    for (auto distance : llvm::enumerate(pVertexStage->clip_distance_scalars)) {
      auto &d = distance.value();
      auto value = triangle && !triangle->point ? blend(over_w, u, triangle->sum[u], [&](uint32_t k) { return component(k, d.reg, d.component); })
                            : real(component(corner, d.reg, d.component));
      if (clip_varyings)
        air.CreateSetMeshVertexData(vertex, varyings.size() + distance.index(), value);
      else
        air.CreateSetMeshClipDistance(vertex, builder.getInt32(distance.index()), value);
    }
    if (triangle)
      conservative_varyings(
          air, *triangle, u, vertex, conservative_at, pso_data->barycentrics, !hull || pso_data->conservative_inner
      );
    for (uint32_t i = 0; rows && clip[corner] && i < SM50_BARYCENTRIC_ROWS; i++) {
      auto rcp_w = builder.CreateFDiv(air.getFloat(1), builder.CreateExtractElement(clip[corner], 3));
      auto weight = i % 3 != corner ? air.getFloat(0) : i < 3 ? rcp_w : air.getFloat(1);
      air.CreateSetMeshVertexData(vertex, builder.getInt32(rows_at + i), weight);
    }
    for (uint32_t i = 0; cull_varyings && i < pVertexStage->cull_distance_scalars.size(); i++) {
      auto &d = pVertexStage->cull_distance_scalars[i];
      auto in_front = builder.CreateFCmpOGE(real(component(corner, d.reg, d.component)), air.getFloat(0));
      air.CreateSetMeshVertexData(
          vertex, builder.getInt32(culls_at + i), builder.CreateSelect(in_front, air.getFloat(1), air.getFloat(0))
      );
    }
    if (bias)
      air.CreateSetMeshVertexData(vertex, builder.getInt32(bias_at), bias);
    if (own.count == 1 && !hull)
      air.CreateSetMeshPointSize(vertex, air.getFloat(1.0));
  };
  for (uint32_t u = 0; !hull && u < corners; u++)
    emit(builder.getInt32(u), u);
  // the primitive's layer and viewport, the first vertex's
  auto primitive_outputs = [&](pvalue i) {
    if (auto layer = chosen(D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX))
      air.CreateSetMeshRenderTargetArrayIndex(i, layer);
    else if (default_layer)
      air.CreateSetMeshRenderTargetArrayIndex(i, builder.getInt32(0));
    if (auto viewport = chosen(D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX))
      air.CreateSetMeshViewportArrayIndex(i, viewport);
    else if (default_viewport)
      air.CreateSetMeshViewportArrayIndex(i, builder.getInt32(0));
  };
  // culled by a distance that every vertex is behind: negative, or NaN
  pvalue culled = triangle ? triangle->culled : builder.getFalse();
  for (auto &distance : pVertexStage->cull_distance_scalars) {
    pvalue behind = builder.getTrue();
    for (uint32_t corner = 0; corner < own.count; corner++)
      behind = builder.CreateAnd(
          behind, builder.CreateFCmpULT(real(component(corner, distance.reg, distance.component)), llvm::ConstantFP::get(types._float, 0))
      );
    culled = builder.CreateOr(culled, behind);
  }
  if (hull && triangle) {
    // each thread the points from its own on, one threadgroup's width apart, and the fan's triangles of the same
    // numbers: (0, k + 1, k + 2) from the first point, those of the points repeated where the hull has fewer having no
    // area
    auto first_k = builder.CreateExtractElement(function->getArg(thread_idx), uint64_t(0));
    auto step = builder.CreateExtractElement(function->getArg(threads_idx), uint64_t(0));
    auto head = builder.GetInsertBlock();
    auto loop = llvm::BasicBlock::Create(context, "hull_point", function, done);
    auto fan = llvm::BasicBlock::Create(context, "hull_triangle", function, done);
    auto next = llvm::BasicBlock::Create(context, "hull_next", function, done);
    auto after = llvm::BasicBlock::Create(context, "hull_after", function, done);
    builder.CreateCondBr(builder.CreateICmpULT(first_k, builder.getInt32(corners)), loop, after);
    builder.SetInsertPoint(loop);
    auto k = builder.CreatePHI(types._int, 2);
    k->addIncoming(first_k, head);
    std::array<pvalue, 2> point = triangle->hull_points[0];
    for (uint32_t v = 1; v < corners; v++) {
      auto is = builder.CreateICmpEQ(k, builder.getInt32(v));
      for (uint32_t axis = 0; axis < 2; axis++)
        point[axis] = builder.CreateSelect(is, triangle->hull_points[v][axis], point[axis]);
    }
    auto whole = *triangle;
    triangle->points = 0;
    conservative_weigh(builder, air, *triangle, point);
    for (uint32_t j = 0; j < 3; j++)
      over_w[0][j] = triangle->over_w[0][j], window_linear[0][j] = triangle->linear[0][j];
    grown[0] = triangle->position[0];
    emit(k, 0);
    *triangle = whole;
    builder.CreateCondBr(builder.CreateICmpULT(k, builder.getInt32(primitives)), fan, next);
    builder.SetInsertPoint(fan);
    auto base = builder.CreateMul(k, builder.getInt32(3));
    air.CreateSetMeshIndex(base, builder.getInt32(0));
    air.CreateSetMeshIndex(builder.CreateAdd(base, builder.getInt32(1)), builder.CreateAdd(k, builder.getInt32(1)));
    air.CreateSetMeshIndex(builder.CreateAdd(base, builder.getInt32(2)), builder.CreateAdd(k, builder.getInt32(2)));
    air.CreateSetMeshPrimitiveID(k, primitive_id);
    primitive_outputs(k);
    air.CreateSetMeshPrimitiveCulled(k, culled);
    builder.CreateBr(next);
    builder.SetInsertPoint(next);
    auto k_next = builder.CreateAdd(k, step);
    k->addIncoming(k_next, next);
    builder.CreateCondBr(builder.CreateICmpULT(k_next, builder.getInt32(corners)), loop, after);
    builder.SetInsertPoint(after);
  }
  // the normal turns the line a quarter clockwise on the screen, so (a+, b+, a-) and (a-, b+, b-) run
  // counterclockwise, and each starts at the first end, whose constant attributes are the line's (D3D11.3 8.14)
  static constexpr uint32_t quad_indices[] = {0, 2, 1, 1, 2, 3};
  for (uint32_t i = 0; !hull && !diamonds && i < (quads ? std::size(quad_indices) : own.count); i++)
    air.CreateSetMeshIndex(builder.getInt32(i), builder.getInt32(quads ? quad_indices[i] : i));
  // a diamond line's (0, 1, 2) and (1, 3, 2), or turned the other way round, counterclockwise where it faces front
  for (uint32_t e = 0; e < lines.size(); e++) {
    auto turned = lines[e].clockwise;
    auto index = [&](uint32_t i, uint32_t straight, uint32_t other) {
      air.CreateSetMeshIndex(
          builder.getInt32(6 * e + i),
          builder.CreateSelect(turned, builder.getInt32(4 * e + other), builder.getInt32(4 * e + straight))
      );
    };
    index(0, 0, 0), index(1, 1, 2), index(2, 2, 1), index(3, 1, 1), index(4, 3, 2), index(5, 2, 3);
  }
  for (uint32_t i = 0; !hull && i < primitives; i++)
    primitive_outputs(builder.getInt32(i));
  if (pVertexStage->cull_distance_scalars.size() || conservative || diamonds)
    for (uint32_t i = 0; !hull && i < primitives; i++)
      air.CreateSetMeshPrimitiveCulled(
          builder.getInt32(i), diamonds && clip[0] ? builder.CreateOr(culled, lines[i / 2].culled) : culled
      );
  builder.CreateStore(builder.getInt32((hull && !triangle) || (diamonds && !clip[0]) ? 0 : primitives), count);
  builder.CreateBr(done);

  builder.SetInsertPoint(done);
  air.CreateSetMeshPrimitiveCount(builder.CreateLoad(types._int, count));
  builder.CreateRetVoid();
  module.getOrInsertNamedMetadata("air.mesh")->addOperand(function_metadata);
  return llvm::Error::success();
}

// stream output without a geometry shader, by an object threadgroup's threads: `valid` its whole primitives of
// `primitive`, `vertices` the vertices' output registers in the payload, `group` its place in the draw and `before` the
// primitives of the groups before it (second pass)
static llvm::Error
stream_out_primitives(
    llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, air::AirType &types, SM50_SHADER_STREAM_OUTPUT_DATA *so,
    pvalue targets, D3D10_SB_PRIMITIVE primitive, bool strip, pvalue vertices, uint32_t registers, pvalue lane,
    uint32_t primitives, pvalue valid, pvalue group, pvalue before, pvalue carry
) {
  auto &context = builder.getContext();
  uint32_t per_primitive = own_vertices(primitive).count;
  if (!per_primitive)
    return llvm::make_error<UnsupportedFeature>("stream output of a primitive that only a geometry shader can take");
  auto function = builder.GetInsertBlock()->getParent();
  auto targets_type = stream_output_targets_type(context, types);
  auto field = [&](uint32_t f, int32_t i = -1) {
    auto ptr = builder.CreateStructGEP(targets_type, targets, f);
    if (i >= 0)
      ptr = builder.CreateConstInBoundsGEP2_32(targets_type->getElementType(f), ptr, 0, i);
    return builder.CreateLoad(i < 0 ? targets_type->getElementType(f) : types._long, ptr);
  };
  auto device = [&](llvm::Type *ty, pvalue address) {
    return builder.CreateIntToPtr(address, ty->getPointerTo((uint32_t)air::AddressSpace::device));
  };
  auto when = [&](pvalue cond, auto then) {
    auto yes = llvm::BasicBlock::Create(context, "so_yes", function), no = llvm::BasicBlock::Create(context, "so_no", function);
    builder.CreateCondBr(cond, yes, no);
    builder.SetInsertPoint(yes);
    then();
    builder.CreateBr(no);
    builder.SetInsertPoint(no);
  };
  auto scratch = device(types._int, field(3));
  auto snapshots = device(types._long, field(3));
  auto zero = builder.getInt32(0), one = builder.getInt32(1);
  auto count = air.CreateIntUnOp(llvm::air::AIRBuilder::popcount, valid);
  uint32_t slots = 0;
  for (uint32_t i = 0; i < so->num_elements; i++)
    slots |= 1u << so->elements[i].output_slot;
  auto first = builder.CreateICmpEQ(lane, zero);
  if (so->counting) {
    // the group's total, added to its block's too, and from the draw's first group, the filled sizes it starts at
    when(first, [&] {
      builder.CreateStore(count, builder.CreateGEP(types._int, scratch, {builder.CreateAdd(builder.getInt32(kStreamOutputTotals), builder.CreateMul(group, builder.getInt32(4)))}));
      auto block = builder.CreateMul(builder.CreateLShr(group, kStreamOutputBlockShift), builder.getInt32(4));
      air.CreateAtomicRMW(
          llvm::AtomicRMWInst::Add,
          builder.CreateGEP(types._int, scratch, {builder.CreateAdd(stream_output_blocks(builder, builder.CreateMul(field(4), field(5))), block)}),
          count
      );
      when(builder.CreateICmpEQ(group, zero), [&] {
        for (uint32_t b = 0; b < 4; b++)
          if (slots & (1u << b))
            when(builder.CreateICmpNE(field(2, b), builder.getInt64(0)), [&] {
              builder.CreateStore(builder.CreateZExt(builder.CreateLoad(types._int, device(types._int, field(2, b))), types._long), builder.CreateConstInBoundsGEP1_32(types._long, snapshots, b));
            });
      });
    });
    return llvm::Error::success();
  }
  pvalue snapshot[4], limit = builder.getInt64(~0ull);
  for (uint32_t b = 0; b < 4; b++) {
    snapshot[b] = builder.CreateLoad(types._long, builder.CreateConstInBoundsGEP1_32(types._long, snapshots, b));
    if (!(slots & (1u << b)))
      continue;
    auto size = field(1, b);
    auto room = builder.CreateSub(size, builder.CreateSelect(builder.CreateICmpULT(snapshot[b], size), snapshot[b], size));
    auto fit = builder.CreateUDiv(room, builder.getInt64(uint64_t(per_primitive) * so->strides[b]));
    fit = builder.CreateSelect(builder.CreateICmpEQ(field(0, b), builder.getInt64(0)), builder.getInt64(0), fit);
    limit = builder.CreateSelect(builder.CreateICmpULT(fit, limit), fit, limit);
  }
  auto below = builder.CreateSub(builder.CreateShl(one, lane), one);
  auto mine = builder.CreateAnd(builder.CreateICmpULT(lane, builder.getInt32(primitives)),
                                builder.CreateICmpNE(builder.CreateAnd(valid, builder.CreateShl(one, lane)), zero));
  when(mine, [&] {
    auto g = builder.CreateAdd(before, builder.CreateZExt(air.CreateIntUnOp(llvm::air::AIRBuilder::popcount, builder.CreateAnd(valid, below)), types._long));
    when(builder.CreateICmpULT(g, limit), [&] {
      // the primitive's own vertices, a strip's parity counted from its last cut
      auto odd = per_primitive == 3 && strip ? strip_parity(builder, air, valid, lane, carry) : zero;
      for (uint32_t j = 0; j < per_primitive; j++) {
        auto position = own_vertex(builder, primitive, strip, registers, lane, odd, j);
        for (uint32_t i = 0; i < so->num_elements; i++) {
          auto &e = so->elements[i];
          if (e.reg_id == ~0u || e.stream)
            continue;
          auto value = builder.CreateLoad(
              types._int, builder.CreateGEP(types._int, vertices, {builder.CreateAdd(builder.CreateMul(position, builder.getInt32(registers * 4)), builder.getInt32(e.reg_id * 4 + e.component))})
          );
          auto vertex = builder.CreateAdd(builder.CreateMul(g, builder.getInt64(per_primitive)), builder.getInt64(j));
          builder.CreateStore(value, device(types._int, builder.CreateAdd(
                                                            builder.CreateAdd(field(0, e.output_slot), snapshot[e.output_slot]),
                                                            builder.CreateAdd(builder.CreateMul(vertex, builder.getInt64(so->strides[e.output_slot])), builder.getInt64(e.offset))
                                                        )));
        }
      }
    });
  });
  // the draw's last group moves the filled sizes on by what the stream wrote
  auto last = builder.CreateICmpEQ(builder.CreateAdd(group, one), builder.CreateMul(field(4), field(5)));
  when(builder.CreateAnd(first, last), [&] {
    auto total = builder.CreateAdd(before, builder.CreateZExt(count, types._long));
    auto written = builder.CreateSelect(builder.CreateICmpULT(total, limit), total, limit);
    add_stream_output_statistics(builder, types, field(6, 0), written, total);
    for (uint32_t b = 0; b < 4; b++)
      if (slots & (1u << b))
        when(builder.CreateICmpNE(field(2, b), builder.getInt64(0)), [&] {
          builder.CreateStore(
              builder.CreateTrunc(
                  builder.CreateAdd(snapshot[b], builder.CreateMul(written, builder.getInt64(uint64_t(per_primitive) * so->strides[b]))),
                  types._int
              ),
              device(types._int, field(2, b))
          );
        });
  });
  return llvm::Error::success();
}

std::unique_ptr<SM50ShaderInternal>
pass_through_geometry(const SM50ShaderInternal &domain, uint32_t corners) {
  auto geometry = std::make_unique<SM50ShaderInternal>();
  geometry->shader_type = microsoft::D3D10_SB_GEOMETRY_SHADER;
  // its outputs are the domain shader's
  geometry->func_signature = domain.func_signature;
  geometry->output_signature = domain.output_signature;
  geometry->max_output_register = domain.max_output_register;
  geometry->clip_distance_scalars = domain.clip_distance_scalars;
  geometry->cull_distance_scalars = domain.cull_distance_scalars;
  geometry->mesh_output_handlers = domain.mesh_output_handlers;
  geometry->num_mesh_vertex_data = domain.num_mesh_vertex_data;
  geometry->varying_registers = domain.varying_registers;
  geometry->gs_input_primitive = corners == 1   ? D3D10_SB_PRIMITIVE_POINT
                                 : corners == 2 ? D3D10_SB_PRIMITIVE_LINE
                                                : D3D10_SB_PRIMITIVE_TRIANGLE;
  geometry->gs_output_topology = corners == 1   ? D3D10_SB_PRIMITIVE_TOPOLOGY_POINTLIST
                                 : corners == 2 ? D3D10_SB_PRIMITIVE_TOPOLOGY_LINESTRIP
                                                : D3D10_SB_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
  geometry->gs_max_vertex_output = corners;
  // each corner's registers, as they are, then an emit
  auto block = geometry->bbs.emplace_back(std::make_unique<BasicBlock>("pass_through")).get();
  for (uint32_t k = 0; k < corners; k++) {
    for (uint32_t r = 0; r < domain.max_output_register; r++)
      block->instructions.push_back(InstMov{
          ._ = {},
          .dst = DstOperandOutput{._ = {.mask = 0xf, .write_type = OperandDataType::Integer}, .regid = r, .phase = ~0u},
          .src = SrcOperandInputICP{
              ._ = {.swizzle = swizzle_identity, .abs = false, .neg = false, .read_type = OperandDataType::Integer},
              .cpid = k,
              .regid = r,
          },
      });
    block->instructions.push_back(InstEmit{});
  }
  block->target = BasicBlockReturn{};
  return geometry;
}

// stream output after a tessellator, by the thread of each of the hull stage's object threadgroups that dispatches its
// mesh grid: the draw's `group`, and with `first_part` the first of the threadgroups that share its patches
// (tessellation_grids). in the counting pass the draw's first group keeps the filled sizes the draw starts at; in the
// writing pass each sums the primitives of the groups before it from the totals the counting pass left (the blocks
// before its block, then its block's groups before it) into `before`, the payload's qword a stream, and the draw's
// last moves the filled sizes on. the mesh stage writes the primitives (convert_dxbc_geometry_shader)
llvm::Error
tessellation_stream_output(
    llvm::IRBuilder<> &builder, llvm::air::AIRBuilder &air, air::AirType &types, SM50_SHADER_STREAM_OUTPUT_DATA *so,
    pvalue targets, uint32_t per_primitive, pvalue group, pvalue first_part, pvalue before
) {
  auto &context = builder.getContext();
  auto function = builder.GetInsertBlock()->getParent();
  auto targets_type = stream_output_targets_type(context, types);
  auto field = [&](uint32_t f, int32_t i = -1) {
    auto ptr = builder.CreateStructGEP(targets_type, targets, f);
    if (i >= 0)
      ptr = builder.CreateConstInBoundsGEP2_32(targets_type->getElementType(f), ptr, 0, i);
    return builder.CreateLoad(i < 0 ? targets_type->getElementType(f) : types._long, ptr);
  };
  auto device = [&](llvm::Type *ty, pvalue address) {
    return builder.CreateIntToPtr(address, ty->getPointerTo((uint32_t)air::AddressSpace::device));
  };
  auto when = [&](pvalue cond, auto then) {
    auto yes = llvm::BasicBlock::Create(context, "so_yes", function), no = llvm::BasicBlock::Create(context, "so_no", function);
    builder.CreateCondBr(cond, yes, no);
    builder.SetInsertPoint(yes);
    then();
    builder.CreateBr(no);
    builder.SetInsertPoint(no);
  };
  auto scratch = device(types._int, field(3));
  auto snapshots = device(types._long, field(3));
  auto word = [&](pvalue index) { return builder.CreateLoad(types._int, builder.CreateGEP(types._int, scratch, {index})); };
  uint32_t slots[4] = {};
  for (uint32_t i = 0; i < so->num_elements; i++)
    slots[so->elements[i].stream] |= 1u << so->elements[i].output_slot;
  auto zero = builder.getInt32(0), one = builder.getInt32(1);
  auto groups = builder.CreateMul(field(4), field(5));
  if (so->counting) {
    when(builder.CreateAnd(first_part, builder.CreateICmpEQ(group, zero)), [&] {
      for (uint32_t b = 0; b < 4; b++)
        if ((slots[0] | slots[1] | slots[2] | slots[3]) & (1u << b))
          when(builder.CreateICmpNE(field(2, b), builder.getInt64(0)), [&] {
            builder.CreateStore(
                builder.CreateZExt(builder.CreateLoad(types._int, device(types._int, field(2, b))), types._long),
                builder.CreateConstInBoundsGEP1_32(types._long, snapshots, b)
            );
          });
    });
    return llvm::Error::success();
  }
  // the first items are the blocks before the group's, the rest its block's groups before it
  auto blocks_before = builder.CreateLShr(group, kStreamOutputBlockShift);
  auto block_start = builder.CreateShl(blocks_before, kStreamOutputBlockShift);
  auto items = builder.CreateAdd(blocks_before, builder.CreateSub(group, block_start));
  auto blocks = stream_output_blocks(builder, groups);
  auto head = builder.GetInsertBlock();
  auto loop = llvm::BasicBlock::Create(context, "so_before", function);
  auto done = llvm::BasicBlock::Create(context, "so_summed", function);
  builder.CreateCondBr(builder.CreateICmpULT(zero, items), loop, done);
  builder.SetInsertPoint(loop);
  auto g = builder.CreatePHI(types._int, 2);
  g->addIncoming(zero, head);
  llvm::PHINode *sums[4];
  pvalue next_sums[4];
  for (uint32_t s = 0; s < 4; s++) {
    sums[s] = builder.CreatePHI(types._long, 2);
    sums[s]->addIncoming(builder.getInt64(0), head);
  }
  auto item = builder.CreateSelect(
      builder.CreateICmpULT(g, blocks_before), builder.CreateAdd(blocks, builder.CreateMul(g, builder.getInt32(4))),
      builder.CreateAdd(
          builder.getInt32(kStreamOutputTotals),
          builder.CreateMul(builder.CreateAdd(block_start, builder.CreateSub(g, blocks_before)), builder.getInt32(4))
      )
  );
  for (uint32_t s = 0; s < 4; s++)
    next_sums[s] = builder.CreateAdd(sums[s], builder.CreateZExt(word(builder.CreateAdd(item, builder.getInt32(s))), types._long));
  auto next_g = builder.CreateAdd(g, one);
  g->addIncoming(next_g, loop);
  for (uint32_t s = 0; s < 4; s++)
    sums[s]->addIncoming(next_sums[s], loop);
  builder.CreateCondBr(builder.CreateICmpULT(next_g, items), loop, done);
  builder.SetInsertPoint(done);
  pvalue sum[4];
  for (uint32_t s = 0; s < 4; s++) {
    auto phi = builder.CreatePHI(types._long, 2);
    phi->addIncoming(builder.getInt64(0), head);
    phi->addIncoming(next_sums[s], loop);
    sum[s] = phi;
  }
  auto qwords = builder.CreateBitCast(before, types._long->getPointerTo(before->getType()->getPointerAddressSpace()));
  for (uint32_t s = 0; s < 4; s++)
    builder.CreateStore(sum[s], builder.CreateConstInBoundsGEP1_32(types._long, qwords, s));
  // the draw's last group moves the filled sizes on by what each stream wrote, the primitives that fit in every one of
  // its buffers past where the draw started
  auto last = builder.CreateICmpEQ(builder.CreateAdd(group, one), groups);
  when(builder.CreateAnd(first_part, last), [&] {
    pvalue snapshot[4];
    for (uint32_t b = 0; b < 4; b++)
      snapshot[b] = builder.CreateLoad(types._long, builder.CreateConstInBoundsGEP1_32(types._long, snapshots, b));
    for (uint32_t s = 0; s < 4; s++) {
      if (!slots[s])
        continue;
      pvalue limit = builder.getInt64(~0ull);
      for (uint32_t b = 0; b < 4; b++) {
        if (!(slots[s] & (1u << b)))
          continue;
        auto size = field(1, b);
        auto room = builder.CreateSub(size, builder.CreateSelect(builder.CreateICmpULT(snapshot[b], size), snapshot[b], size));
        auto fit = builder.CreateUDiv(room, builder.getInt64(uint64_t(per_primitive) * so->strides[b]));
        fit = builder.CreateSelect(builder.CreateICmpEQ(field(0, b), builder.getInt64(0)), builder.getInt64(0), fit);
        limit = builder.CreateSelect(builder.CreateICmpULT(fit, limit), fit, limit);
      }
      auto total = builder.CreateAdd(
          sum[s], builder.CreateZExt(
                      word(builder.CreateAdd(
                          builder.getInt32(kStreamOutputTotals), builder.CreateAdd(builder.CreateMul(group, builder.getInt32(4)), builder.getInt32(s))
                      )),
                      types._long
                  )
      );
      auto written = builder.CreateSelect(builder.CreateICmpULT(total, limit), total, limit);
      add_stream_output_statistics(builder, types, field(6, s), written, total);
      for (uint32_t b = 0; b < 4; b++)
        if (slots[s] & (1u << b))
          when(builder.CreateICmpNE(field(2, b), builder.getInt64(0)), [&] {
            builder.CreateStore(
                builder.CreateTrunc(
                    builder.CreateAdd(snapshot[b], builder.CreateMul(written, builder.getInt64(uint64_t(per_primitive) * so->strides[b]))),
                    types._int
                ),
                device(types._int, field(2, b))
            );
          });
    }
  });
  return llvm::Error::success();
}

// one-pass stream output without a geometry shader or a rasterizer (SM50StreamOutputDirect), by the thread that ran
// the vertex at `position` of its instance, its output registers in `outputs`: it writes the vertex wherever it is one
// of a whole primitive's, the `whole` of the instance's, at `before` (those of the instances before) plus the
// primitive's place. a strip's vertex is in up to as many primitives as a primitive has vertices, those of its object
// threadgroup (from `first`, `primitives` of them), odd triangles as (n, n + 2, n + 1). with `last` (one thread of the
// draw) it moves the filled sizes on by what the draw wrote, `total` the draw's primitives
static llvm::Error
stream_out_vertex(
    llvm::IRBuilder<> &builder, air::AirType &types, SM50_SHADER_STREAM_OUTPUT_DATA *so, pvalue targets,
    D3D10_SB_PRIMITIVE primitive, bool strip, pvalue outputs, uint32_t registers, pvalue position, pvalue before,
    pvalue first, uint32_t primitives, pvalue whole, pvalue last, pvalue total
) {
  auto &context = builder.getContext();
  auto own = own_vertices(primitive);
  uint32_t per_primitive = own.count;
  if (!per_primitive || own.first || per_primitive != vertices_per_primitive(primitive))
    return llvm::make_error<UnsupportedFeature>("direct stream output of a primitive with adjacency or of a patch");
  auto function = builder.GetInsertBlock()->getParent();
  auto targets_type = stream_output_targets_type(context, types);
  auto field = [&](uint32_t f, int32_t i = -1) {
    auto ptr = builder.CreateStructGEP(targets_type, targets, f);
    if (i >= 0)
      ptr = builder.CreateConstInBoundsGEP2_32(targets_type->getElementType(f), ptr, 0, i);
    return builder.CreateLoad(i < 0 ? targets_type->getElementType(f) : types._long, ptr);
  };
  auto device = [&](llvm::Type *ty, pvalue address) {
    return builder.CreateIntToPtr(address, ty->getPointerTo((uint32_t)air::AddressSpace::device));
  };
  auto when = [&](pvalue cond, auto then) {
    auto yes = llvm::BasicBlock::Create(context, "so_yes", function), no = llvm::BasicBlock::Create(context, "so_no", function);
    builder.CreateCondBr(cond, yes, no);
    builder.SetInsertPoint(yes);
    then();
    builder.CreateBr(no);
    builder.SetInsertPoint(no);
  };
  uint32_t slots = 0;
  for (uint32_t i = 0; i < so->num_elements; i++)
    slots |= 1u << so->elements[i].output_slot;
  // the filled sizes as the draw started (stream_output_snapshot), and the primitives that fit in every buffer
  auto snapshots = device(types._long, field(3));
  pvalue snapshot[4], limit = builder.getInt64(~0ull);
  for (uint32_t b = 0; b < 4; b++) {
    snapshot[b] = builder.CreateLoad(types._long, builder.CreateConstInBoundsGEP1_32(types._long, snapshots, b));
    if (!(slots & (1u << b)))
      continue;
    auto size = field(1, b);
    auto room = builder.CreateSub(size, builder.CreateSelect(builder.CreateICmpULT(snapshot[b], size), snapshot[b], size));
    auto fit = builder.CreateUDiv(room, builder.getInt64(uint64_t(per_primitive) * so->strides[b]));
    fit = builder.CreateSelect(builder.CreateICmpEQ(field(0, b), builder.getInt64(0)), builder.getInt64(0), fit);
    limit = builder.CreateSelect(builder.CreateICmpULT(fit, limit), fit, limit);
  }
  auto i64 = [&](pvalue v) { return builder.CreateZExt(v, types._long); };
  // vertex `j` of the instance's primitive `t`
  auto write = [&](pvalue t, uint32_t j) {
    auto g = builder.CreateAdd(before, i64(t));
    when(builder.CreateICmpULT(g, limit), [&] {
      auto vertex = builder.CreateAdd(builder.CreateMul(g, builder.getInt64(per_primitive)), builder.getInt64(j));
      for (uint32_t i = 0; i < so->num_elements; i++) {
        auto &e = so->elements[i];
        if (e.reg_id == ~0u || e.stream)
          continue;
        auto value = builder.CreateLoad(
            types._int, builder.CreateGEP(
                            llvm::ArrayType::get(types._int4, registers), outputs,
                            {builder.getInt32(0), builder.getInt32(e.reg_id), builder.getInt32(e.component)}
                        )
        );
        builder.CreateStore(value, device(types._int, builder.CreateAdd(
                                                         builder.CreateAdd(field(0, e.output_slot), snapshot[e.output_slot]),
                                                         builder.CreateAdd(builder.CreateMul(vertex, builder.getInt64(so->strides[e.output_slot])), builder.getInt64(e.offset))
                                                     )));
      }
    });
  };
  auto one = builder.getInt32(1);
  if (!strip) {
    auto t = builder.CreateUDiv(position, builder.getInt32(per_primitive));
    auto j = builder.CreateURem(position, builder.getInt32(per_primitive));
    when(builder.CreateICmpULT(i64(t), whole), [&] {
      for (uint32_t k = 0; k < per_primitive; k++)
        when(builder.CreateICmpEQ(j, builder.getInt32(k)), [&] { write(t, k); });
    });
  } else {
    auto end = builder.CreateAdd(first, builder.getInt32(primitives));
    for (uint32_t j = 0; j < per_primitive; j++)
      for (uint32_t odd = 0; odd < (per_primitive == 3 && j ? 2u : 1u); odd++) {
        // the vertex's place in the primitive: (n, n + 1 + odd, n + 2 - odd)
        uint32_t at = per_primitive == 3 && j ? (j == 1 ? 1 + odd : 2 - odd) : j;
        auto t = builder.CreateSub(position, builder.getInt32(at));
        pvalue mine = builder.CreateAnd(
            builder.CreateAnd(builder.CreateICmpUGE(position, builder.getInt32(at)), builder.CreateICmpUGE(t, first)),
            builder.CreateAnd(builder.CreateICmpULT(t, end), builder.CreateICmpULT(i64(t), whole))
        );
        if (per_primitive == 3 && j)
          mine = builder.CreateAnd(mine, builder.CreateICmpEQ(builder.CreateAnd(t, one), builder.getInt32(odd)));
        when(mine, [&] { write(t, j); });
      }
  }
  when(last, [&] {
    auto written = builder.CreateSelect(builder.CreateICmpULT(total, limit), total, limit);
    add_stream_output_statistics(builder, types, field(6, 0), written, total);
    for (uint32_t b = 0; b < 4; b++)
      if (slots & (1u << b))
        when(builder.CreateICmpNE(field(2, b), builder.getInt64(0)), [&] {
          builder.CreateStore(
              builder.CreateTrunc(
                  builder.CreateAdd(snapshot[b], builder.CreateMul(written, builder.getInt64(uint64_t(per_primitive) * so->strides[b]))),
                  types._int
              ),
              device(types._int, field(2, b))
          );
        });
  });
  return llvm::Error::success();
}

llvm::Error
convert_dxbc_vertex_for_geometry_shader(
    const SM50ShaderInternal *pShaderInternal, const char *name, const SM50ShaderInternal *pGeometryStage,
    llvm::LLVMContext &context, llvm::Module &module, SM50_SHADER_COMPILATION_ARGUMENT_DATA *pArgs
) {
  auto func_signature = pShaderInternal->func_signature; // copy
  auto shader_info = &(pShaderInternal->shader_info);

  bool is_strip = false;

  uint32_t max_input_register = pShaderInternal->max_input_register;
  uint32_t max_output_register = pShaderInternal->max_output_register;
  SM50_SHADER_IA_INPUT_LAYOUT_DATA *ia_layout = nullptr;
  SM50_SHADER_PSO_GEOMETRY_SHADER_DATA *pso_data = nullptr;
  args_get_data<SM50_SHADER_IA_INPUT_LAYOUT, SM50_SHADER_IA_INPUT_LAYOUT_DATA>(pArgs, &ia_layout);
  if (args_get_data<SM50_SHADER_PSO_GEOMETRY_SHADER, SM50_SHADER_PSO_GEOMETRY_SHADER_DATA>(pArgs, &pso_data)) {
    is_strip = pso_data->strip_topology;
  }
  SM50_SHADER_METAL_VERSION metal_version = SM50_SHADER_METAL_310;
  SM50_SHADER_FLAG shader_flags = {};
  SM50_SHADER_COMMON_DATA *sm50_common = nullptr;
  if (args_get_data<SM50_SHADER_COMMON, SM50_SHADER_COMMON_DATA>(pArgs, &sm50_common)) {
    metal_version = sm50_common->metal_version;
    shader_flags = sm50_common->flags;
  }
  SM50_SHADER_ROOT_SIGNATURE_DATA *rootsig = nullptr;
  args_get_data<SM50_SHADER_ROOT_SIGNATURE, SM50_SHADER_ROOT_SIGNATURE_DATA>(pArgs, &rootsig);

  // without a geometry shader (stream output only) the pipeline names the input primitive, and the object stage
  // streams it out itself
  auto input_primitive = pGeometryStage ? pGeometryStage->gs_input_primitive
                                        : (D3D10_SB_PRIMITIVE)(pso_data ? pso_data->input_primitive : 0);
  // without a geometry shader, mesh threadgroups follow only to pass the primitives on
  bool pass_through = !pGeometryStage && pso_data && pso_data->pass_through;
  uint32_t gs_instances = pGeometryStage ? pGeometryStage->gs_instance_count : pass_through;
  // stream output's second pass starts each object threadgroup's primitives after those of every one before it
  SM50_SHADER_STREAM_OUTPUT_DATA *so = nullptr;
  args_get_data<SM50_SHADER_STREAM_OUTPUT, SM50_SHADER_STREAM_OUTPUT_DATA>(pArgs, &so);
  // a mesh function alone, without an object stage (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's mesh_only): a threadgroup
  // runs the warp's vertices into threadgroup memory and passes its triangles on itself
  bool mesh_only = pass_through && pso_data->mesh_only;
  if (mesh_only && (is_strip || input_primitive != D3D10_SB_PRIMITIVE_TRIANGLE || so || pso_data->quad_lines ||
                    pso_data->conservative))
    return llvm::make_error<UnsupportedFeature>("a mesh stage alone takes lists of triangles only");
  bool so_base = so && !so->counting;
  // in one pass without a geometry shader or a rasterizer each thread streams its own vertex out, kept to itself:
  // nothing goes to the payload (SM50StreamOutputDirect)
  bool direct = so_base && SM50StreamOutputDirect(so->single_pass, pGeometryStage != nullptr, pass_through);
  bool is_indexed_draw = ia_layout && ia_layout->index_buffer_format > 0;
  // with an index buffer view (D3D12), whether the draw has indices is known only at run time
  bool index_view = ia_layout && ia_layout->index_buffer_format == SM50_INDEX_BUFFER_FORMAT_VIEW;

  IREffect prologue([](auto) { return std::monostate(); });
  IRValue epilogue([](struct context ctx) -> pvalue {
    auto retTy = ctx.function->getReturnType();
    if (retTy->isVoidTy()) {
      return nullptr;
    }
    return llvm::UndefValue::get(retTy);
  });

  io_binding_map resource_map;
  air::AirType types(context);

  {
    SignatureContext sig_ctx(prologue, epilogue, func_signature, resource_map);
    sig_ctx.ia_layout = ia_layout;
    sig_ctx.skip_vertex_output = true;
    for (auto &p : pShaderInternal->signature_handlers) {
      p(sig_ctx);
    }
  }

  auto binding_map = rootsig ? setup_binding_rootsig(
                                   shader_info, func_signature, module, D3D10_SB_VERTEX_SHADER, rootsig->bytecode,
                                   rootsig->bytecode_length
                               )
                             : setup_binding_table2(shader_info, func_signature, module);
  if (!binding_map)
    return llvm::make_error<UnsupportedFeature>("invalid root signature or missing resource binding");

  uint32_t payload_idx =
      mesh_only ? ~0u
                : func_signature.DefineInput(air::InputPayload{
                      .size = direct ? uint32_t(SM50_STREAM_OUTPUT_DIRECT_PAYLOAD_SIZE)
                                     : SM50GeometryPayloadSize(max_output_register)
                  });
  // (warp_size, 1, 1)
  uint32_t thread_id_idx = func_signature.DefineInput(air::InputThreadPositionInThreadgroup{});
  // (warp_count, instance_count, 1)
  // warp_count = ceil(index_count / warp_size)
  uint32_t tg_id_idx = func_signature.DefineInput(air::InputThreadgroupPositionInGrid{});
  if (!mesh_only)
    func_signature.DefineInput(air::InputMeshGridProperties{});
  // the mesh stage alone outputs the warp's triangles as the pass-through mesh stage does
  // (convert_pass_through_geometry_shader): the position, the varyings, the clip distances, and the primitive's ID,
  // layer and viewport
  struct MeshVarying {
    uint32_t reg, component, index;
    bool integer;
  };
  std::vector<MeshVarying> mesh_varyings;
  uint32_t mesh_clip_at = 0;
  uint32_t view_idx = DefineViewInstance(func_signature, pArgs);
  auto outputs = [&](D3D10_SB_NAME name) {
    return std::ranges::any_of(pShaderInternal->output_signature, [&](auto &out) { return out.systemValue() == name; });
  };
  const bool default_layer = mesh_only && view_idx != ~0u && !outputs(D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX);
  const bool default_viewport = mesh_only && (default_layer || pShaderInternal->mesh_layer_without_viewport()) &&
                                !outputs(D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX);
  bool mesh_clip_varyings = mesh_only && pso_data->clip_distance_varyings;
  if (mesh_only) {
    auto [vertices, primitives, per_primitive] = get_vertex_primitive_count_in_warp(
        input_primitive, false, pShaderInternal->max_output_register
    );
    func_signature.DefineInput(air::InputMesh{primitives * 3, primitives, air::MeshOutputTopology::Triangle});
    func_signature.DefineMeshPrimitiveOutput(air::OutputPrimitiveID{});
    // viewport 0 with a layer and no viewport index, as SM50ShaderInternal::mesh_handlers, and both in a view
    // instanced draw
    if (default_layer)
      func_signature.DefineMeshPrimitiveOutput(air::OutputRenderTargetArrayIndex{});
    if (default_viewport)
      func_signature.DefineMeshPrimitiveOutput(air::OutputViewportArrayIndex{});
    uint32_t declared = 0;
    for (auto &element : pShaderInternal->output_signature) {
      switch (element.systemValue()) {
      case D3D10_SB_NAME_POSITION:
        func_signature.DefineMeshVertexOutput(air::OutputPosition{.type = air::msl_float4});
        continue;
      case D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX:
        func_signature.DefineMeshPrimitiveOutput(air::OutputRenderTargetArrayIndex{});
        continue;
      case D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX:
        func_signature.DefineMeshPrimitiveOutput(air::OutputViewportArrayIndex{});
        continue;
      case D3D10_SB_NAME_UNDEFINED:
      case D3D10_SB_NAME_CLIP_DISTANCE:
      case D3D10_SB_NAME_CULL_DISTANCE:
      case D3D12_SB_NAME_SHADING_RATE:
        break;
      default:
        continue;
      }
      if (std::exchange(declared, declared | 1u << element.reg()) >> element.reg() & 1)
        continue;
      auto component_types = pShaderInternal->register_types(element.reg(), element.componentType());
      for (uint32_t c = 0; c < 4; c++) {
        uint32_t index = mesh_varyings.size();
        mesh_varyings.push_back({element.reg(), c, index, component_types[c] != RegisterComponentType::Float});
        func_signature.DefineMeshVertexOutput(air::OutputMeshData{
            .user = varying_name(element.reg(), c), .type = varying_type(component_types[c]), .index = index
        });
      }
    }
    mesh_clip_at = mesh_varyings.size();
    for (uint32_t i = 0; mesh_clip_varyings && i < pShaderInternal->clip_distance_scalars.size(); i++)
      func_signature.DefineMeshVertexOutput(
          air::OutputMeshData{.user = clip_varying_name(i), .type = air::msl_float, .index = mesh_clip_at + i}
      );
    if (!mesh_clip_varyings && pShaderInternal->clip_distance_scalars.size())
      func_signature.DefineMeshVertexOutput(air::OutputClipDistance{.count = pShaderInternal->clip_distance_scalars.size()}
      );
  }
  // the stage before the rasterizer scales the positions it writes (llvm::air::AIRBuilder::RasterScale)
  uint32_t mesh_raster_scale = mesh_only ? DefineRasterScale(func_signature) : ~0u;
  uint32_t draw_argument_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = {},
      .location_index = SM50_BINDING_INDEX_DRAW_ARGUMENTS,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .type = is_indexed_draw //
          ? air::MSLWhateverStruct{"draw_indexed_arguments", types._mullion_draw_indexed_arguments}
          : air::MSLWhateverStruct{"draw_arguments", types._mullion_draw_arguments},
      .arg_name = "draw_arguments",
      .raster_order_group = {}
  });
  auto origin_type = llvm::StructType::get(context, {types._int, types._int});
  uint32_t draw_origin_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
      .buffer_size = {},
      .location_index = SM50_BINDING_INDEX_DRAW_ORIGIN,
      .array_size = 0,
      .memory_access = air::MemoryAccess::read,
      .address_space = air::AddressSpace::constant,
      .type = air::MSLWhateverStruct{"draw_origin", origin_type},
      .arg_name = "draw_origin",
      .raster_order_group = {}
  });

  auto index_view_type = llvm::StructType::get(context, {types._long, types._int, types._int});
  uint32_t index_buffer_idx = ~0u;
  if (is_indexed_draw) {
    index_buffer_idx = func_signature.DefineInput(air::ArgumentBindingBuffer{
        .buffer_size = {},
        .location_index = SM50_BINDING_INDEX_INDEX_BUFFER,
        .array_size = 0,
        .memory_access = air::MemoryAccess::read,
        .address_space = air::AddressSpace::device,
        .type = index_view ? air::MSLRepresentableType(air::MSLWhateverStruct{
                                 "index_buffer_view", index_view_type
                             })
                : ia_layout->index_buffer_format == 1 ? air::MSLRepresentableType(air::MSLUshort{})
                                                      : air::MSLRepresentableType(air::MSLUint{}),
        .raster_order_group = {}
    });
  }

  uint32_t so_idx = so_base || (so && !pGeometryStage) ? stream_output_input(func_signature, context, types) : ~0u;

  auto [function, function_metadata] = func_signature.CreateFunction(name, context, module, 0, true);

  auto entry_bb = llvm::BasicBlock::Create(context, "entry", function);
  auto epilogue_bb = llvm::BasicBlock::Create(context, "epilogue", function);
  llvm::IRBuilder<> builder(entry_bb);
  llvm::raw_null_ostream nulldbg{};
  llvm::air::AIRBuilder air(
      {
          .sampleNaNToZero = bool(shader_flags & SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO),
          .defuseFma = bool(shader_flags & SM50_SHADER_FLAG_DEFUSE_FMA),
          .noAtomicMinMax64 = bool(shader_flags & SM50_SHADER_FLAG_NO_ATOMIC_MINMAX64),
          .noCustomBorder = bool(shader_flags & SM50_SHADER_FLAG_NO_CUSTOM_BORDER),
          .noMinMaxFilter = bool(shader_flags & SM50_SHADER_FLAG_NO_MINMAX_FILTER),
          .noComparePointZero = bool(shader_flags & SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO),
          .noAnisoBias = bool(shader_flags & SM50_SHADER_FLAG_NO_ANISO_BIAS),
      },
      builder, nulldbg
  );

  setup_metal_version(module, metal_version);

  auto active = llvm::BasicBlock::Create(context, "active", function);
  auto will_dispatch = llvm::BasicBlock::Create(context, "will_dispatch", function);
  auto dispatch = llvm::BasicBlock::Create(context, "dispatch", function);
  auto return_ = llvm::BasicBlock::Create(context, "return", function);

  auto payload = mesh_only ? nullptr : function->getArg(payload_idx);
  if (mesh_only)
    air.RasterScale = function->getArg(mesh_raster_scale);
  LoadViewInstance(air, function, view_idx, mesh_only);
  auto thread_position_in_group = function->getArg(thread_id_idx);
  auto warp_vertex_id = builder.CreateExtractElement(thread_position_in_group, (uint32_t)0);

  // a draw in parts gives each its first object threadgroup and instance
  auto threadgroup_position_in_grid = function->getArg(tg_id_idx);
  auto draw_origin = builder.CreateLoad(origin_type, function->getArg(draw_origin_idx));
  auto warp_id = builder.CreateAdd(
      builder.CreateExtractElement(threadgroup_position_in_grid, (uint32_t)0), builder.CreateExtractValue(draw_origin, 0)
  );
  auto instance_id = builder.CreateAdd(
      builder.CreateExtractElement(threadgroup_position_in_grid, (uint32_t)1), builder.CreateExtractValue(draw_origin, 1)
  );

  auto draw_arguments = builder.CreateLoad(
    is_indexed_draw ? types._mullion_draw_indexed_arguments
                    : types._mullion_draw_arguments,
    function->getArg(draw_argument_idx)
  );

  auto vertex_count = builder.CreateExtractValue(draw_arguments, 0);
  // a view's format is 0 for a draw without indices, whose arguments have no start index field
  llvm::Value *indexed = builder.getInt1(is_indexed_draw), *view = nullptr, *format = nullptr;
  if (index_view) {
    view = function->getArg(index_buffer_idx);
    format = builder.CreateLoad(types._int, builder.CreateStructGEP(index_view_type, view, 2));
    indexed = builder.CreateICmpNE(format, builder.getInt32(0));
  }
  auto shifted = [&](unsigned field) {
    return builder.CreateSelect(
        indexed, builder.CreateExtractValue(draw_arguments, field), builder.CreateExtractValue(draw_arguments, field - 1)
    );
  };

  resource_map.input.type_int4 = llvm::ArrayType::get(types._int4, max_input_register);
  resource_map.input.ptr_int4 = builder.CreateAlloca(resource_map.input.type_int4);
  resource_map.input.type_float4 = llvm::ArrayType::get(types._float4, max_input_register);
  resource_map.input.ptr_float4 = builder.CreateBitCast(
      resource_map.input.ptr_int4, resource_map.input.type_float4->getPointerTo()
  );
  resource_map.input_element_count = max_input_register;

  auto [warp_vertex_count, warp_primitive_count, vertex_per_primitive] =
      get_vertex_primitive_count_in_warp(input_primitive, is_strip, max_output_register);
  if (!warp_primitive_count)
    return llvm::make_error<UnsupportedFeature>(
        "a primitive whose vertices' output registers do not fit an object threadgroup's payload"
    );

  // the mesh stage alone keeps the warp's vertices' output registers in threadgroup memory
  auto out_int4_type = llvm::ArrayType::get(types._int4, max_output_register);
  auto out_float4_type = llvm::ArrayType::get(types._float4, max_output_register);
  resource_map.output.type_int4 = out_int4_type;
  resource_map.output.type_float4 = out_float4_type;
  llvm::GlobalVariable *mesh_vertices = nullptr;
  if (mesh_only) {
    mesh_vertices = new llvm::GlobalVariable(
        module, llvm::ArrayType::get(out_int4_type, warp_vertex_count), false, llvm::GlobalValue::InternalLinkage,
        llvm::UndefValue::get(llvm::ArrayType::get(out_int4_type, warp_vertex_count)), "mesh_vertices", nullptr,
        llvm::GlobalValue::NotThreadLocal, (uint32_t)air::AddressSpace::threadgroup
    );
    resource_map.output.ptr_int4 = builder.CreateGEP(
        mesh_vertices->getValueType(), mesh_vertices, {builder.getInt32(0), warp_vertex_id}
    );
    resource_map.output.ptr_float4 = builder.CreateBitCast(
        resource_map.output.ptr_int4,
        out_float4_type->getPointerTo((uint32_t)air::AddressSpace::threadgroup)
    );
  }
  auto payload_output_ptr = mesh_only ? nullptr : builder.CreateConstInBoundsGEP1_32(
      types._int, payload, 4
  );

  pvalue direct_outputs = nullptr;
  if (direct) {
    // as a vertex shader's (convert_dxbc_vertex_shader)
    direct_outputs = builder.CreateAlloca(out_int4_type);
    builder.CreateStore(llvm::ConstantAggregateZero::get(out_int4_type), direct_outputs);
    resource_map.output.ptr_int4 = direct_outputs;
    resource_map.output.ptr_float4 = builder.CreateBitCast(
        direct_outputs, out_float4_type->getPointerTo()
    );
  } else if (!mesh_only) {
    resource_map.output.ptr_int4 = builder.CreateBitCast(
        payload_output_ptr,
        out_int4_type->getPointerTo((uint32_t)air::AddressSpace::object_data)
    );
    resource_map.output.ptr_int4 = builder.CreateGEP(
        out_int4_type, resource_map.output.ptr_int4,
        {warp_vertex_id}
    );
    resource_map.output.ptr_float4 = builder.CreateBitCast(
        payload_output_ptr,
        out_float4_type->getPointerTo((uint32_t)air::AddressSpace::object_data)
    );
    resource_map.output.ptr_float4 = builder.CreateGEP(
        out_float4_type, resource_map.output.ptr_float4,
        {warp_vertex_id}
    );
  }

  resource_map.output_element_count = max_output_register;

  llvm::GlobalVariable *valid_vertex_mask = new llvm::GlobalVariable(
      module, types._int, false, llvm::GlobalValue::InternalLinkage, llvm::Constant::getNullValue(types._int),
      "valid_vertex_mask", nullptr, llvm::GlobalValue::NotThreadLocal, (uint32_t)air::AddressSpace::threadgroup
  );

  setup_temp_register(shader_info, resource_map, types, module, builder);
  setup_immediate_constant_buffer(shader_info, resource_map, types, module, builder);

  struct context ctx{
      .builder = builder,
      .air = air,
      .binding = *binding_map,
      .llvm = context,
      .module = module,
      .function = function,
      .resource = resource_map,
      .types = types,
      .pso_sample_mask = 0xffffffff,
      .shader_type = pShaderInternal->shader_type,
      .metal_version = metal_version,
  };

  // the draw's index at `position`, and whether it cuts a strip: D3D12's pipeline names the cutting index, D3D11 cuts
  // at its format's all-ones. without indices a vertex is its position
  bool strip = is_strip && input_primitive != D3D10_SB_PRIMITIVE_POINT;
  bool cuts = strip && index_buffer_idx != ~0u && (!index_view || (pso_data && pso_data->strip_cut));
  auto index_at = [&](pvalue position) -> std::pair<pvalue, pvalue> {
    if (index_view) {
      auto index = index_from_view(
          builder, types, view, format, builder.CreateAdd(builder.CreateExtractValue(draw_arguments, 2), position)
      );
      pvalue cut = builder.getFalse();
      if (cuts)
        cut = builder.CreateAnd(indexed, builder.CreateICmpEQ(index, builder.getInt32(pso_data->strip_cut_index)));
      return {builder.CreateSelect(indexed, index, position), cut};
    }
    if (index_buffer_idx == ~0u)
      return {position, builder.getFalse()};
    auto index_buffer = function->getArg(index_buffer_idx);
    auto type = ia_layout->index_buffer_format == 1 ? builder.getInt16Ty() : types._int;
    auto index = builder.CreateLoad(
        type, builder.CreateGEP(type, index_buffer, {builder.CreateAdd(builder.CreateExtractValue(draw_arguments, 2), position)})
    );
    return {builder.CreateZExt(index, types._int),
            cuts ? builder.CreateICmpEQ(index, llvm::Constant::getAllOnesValue(type)) : (pvalue)builder.getFalse()};
  };
  auto umin = [&](pvalue a, pvalue b) { return builder.CreateSelect(builder.CreateICmpULT(a, b), a, b); };
  auto simd = [&](const char *name, pvalue value) {
    return builder.CreateCall(
        module.getOrInsertFunction(
            name, llvm::FunctionType::get(types._int, {types._int}, false),
            llvm::AttributeList::get(context, {{~0U, llvm::Attribute::get(context, llvm::Attribute::Convergent)}})
        ),
        {value}
    );
  };

  // the group's threads: a strip's primitives share vertices with the next group's, unless they are assembled here
  // (adjacency strips), each of a primitive's vertices by a thread
  uint32_t step = warp_vertex_count / warp_primitive_count;
  bool assembled = strip && step != 1;
  uint32_t threads = assembled ? warp_primitive_count * vertex_per_primitive
                     : strip   ? warp_vertex_count + vertex_per_primitive - step
                               : warp_vertex_count;
  auto group_start = builder.CreateMul(warp_id, builder.getInt32(warp_vertex_count));

  // what the group's primitives need from before it (kPayloadPrimitivesBefore, payload_strip_offset). only cuts make
  // them more than the group's place: then the threads scan the indices before the group in equal runs, each counting
  // the primitives that end in its run and finding the last cut
  pvalue primitives_before = builder.CreateMul(warp_id, builder.getInt32(warp_primitive_count));
  pvalue strip_offset = group_start;
  if (cuts) {
    auto zero = builder.getInt32(0), one = builder.getInt32(1), reach = builder.getInt32(vertex_per_primitive - 1);
    auto start = umin(group_start, vertex_count);
    auto end = builder.CreateAdd(start, umin(builder.CreateSub(vertex_count, start), reach));
    // where primitives lead only every `step` indices, counting them needs each run's length from its start, which a
    // run of the scan that begins mid-strip does not have: there one thread scans alone
    uint32_t scanners = step == 1 ? threads : 1;
    auto length = builder.CreateAdd(
        builder.CreateUDiv(end, builder.getInt32(scanners)),
        builder.CreateZExt(builder.CreateICmpNE(builder.CreateURem(end, builder.getInt32(scanners)), zero), types._int)
    );
    auto lo = umin(builder.CreateMul(warp_vertex_id, length), end);
    auto hi = builder.CreateAdd(lo, umin(length, builder.CreateSub(end, lo)));
    auto head = builder.GetInsertBlock();
    auto loop = llvm::BasicBlock::Create(context, "strip_scan", function, epilogue_bb);
    auto done = llvm::BasicBlock::Create(context, "strip_scanned", function, epilogue_bb);
    auto first = builder.CreateSub(lo, umin(lo, reach));
    // a draw without indices has no cuts to look for
    builder.CreateCondBr(builder.CreateAnd(indexed, builder.CreateICmpULT(first, hi)), loop, done);
    builder.SetInsertPoint(loop);
    auto i = builder.CreatePHI(types._int, 2), run = builder.CreatePHI(types._int, 2),
         whole = builder.CreatePHI(types._int, 2), cut_end = builder.CreatePHI(types._int, 2);
    auto cut = index_at(i).second;
    auto next_run = builder.CreateSelect(cut, zero, builder.CreateAdd(run, one));
    // a primitive ends at an index its strip reaches with all of its vertices, and every `step` after
    auto past = builder.CreateSub(next_run, builder.getInt32(vertex_per_primitive));
    auto ends = builder.CreateAnd(
        builder.CreateICmpUGE(next_run, builder.getInt32(vertex_per_primitive)),
        builder.CreateICmpEQ(builder.CreateURem(past, builder.getInt32(step)), zero)
    );
    auto next_whole =
        builder.CreateAdd(whole, builder.CreateZExt(builder.CreateAnd(builder.CreateICmpUGE(i, lo), ends), types._int));
    auto next_i = builder.CreateAdd(i, one);
    auto next_cut_end = builder.CreateSelect(builder.CreateAnd(cut, builder.CreateICmpULT(i, start)), next_i, cut_end);
    i->addIncoming(first, head), i->addIncoming(next_i, loop);
    run->addIncoming(zero, head), run->addIncoming(next_run, loop);
    whole->addIncoming(zero, head), whole->addIncoming(next_whole, loop);
    cut_end->addIncoming(zero, head), cut_end->addIncoming(next_cut_end, loop);
    builder.CreateCondBr(builder.CreateICmpULT(next_i, hi), loop, done);
    builder.SetInsertPoint(done);
    auto wholes = builder.CreatePHI(types._int, 2), cut_ends = builder.CreatePHI(types._int, 2);
    wholes->addIncoming(zero, head), wholes->addIncoming(next_whole, loop);
    cut_ends->addIncoming(zero, head), cut_ends->addIncoming(next_cut_end, loop);
    primitives_before = builder.CreateSelect(indexed, simd("air.simd_sum.u.i32", wholes), primitives_before);
    strip_offset = builder.CreateSub(group_start, simd("air.simd_max.u.i32", cut_ends));
  }

  // in one pass, an instance's whole primitives without cuts: those of every `vertex_per_primitive` vertices of a
  // list, and of each vertex of a strip from its last's on; the group's come after those of the instances before
  // it, and of its instance's groups before it
  pvalue single_whole = nullptr, single_before = nullptr;
  if (so_base && so->single_pass) {
    if (cuts || assembled)
      return llvm::make_error<UnsupportedFeature>("one-pass stream output of strips that may be cut, or are assembled");
    auto count = builder.CreateZExt(vertex_count, types._long);
    auto reach = builder.getInt64(vertex_per_primitive - 1);
    single_whole = strip ? builder.CreateSelect(builder.CreateICmpUGT(count, reach), builder.CreateSub(count, reach), builder.getInt64(0))
                         : builder.CreateUDiv(count, builder.getInt64(vertex_per_primitive));
    single_before = builder.CreateMul(builder.CreateZExt(instance_id, types._long), single_whole);
  }

  // explicit initialization
  if (!direct)
    air.CreateAtomicRMW(llvm::AtomicRMWInst::BinOp::And, valid_vertex_mask, builder.getInt32(0));

  if (assembled) {
    // a triangle strip with adjacency (D3D11.3 functional spec, 8.15): triangle n of a strip leads at its index 2n and
    // needs index 2n + 5; its vertices alternate with the ones across its edges, which lie two indices back, three
    // ahead and six ahead (the strip's first and last triangles take the odd index beside them instead), and odd
    // triangles swap two corners to keep the winding. thread 6p + k runs vertex k of the group's p-th triangle
    auto zero = builder.getInt32(0), one = builder.getInt32(1);
    auto mine = builder.CreateUDiv(warp_vertex_id, builder.getInt32(vertex_per_primitive));
    auto corner = builder.CreateURem(warp_vertex_id, builder.getInt32(vertex_per_primitive));
    // whether no vertex is at an index of the group, from one before it to where the triangle after its last one
    // would end
    int32_t reach = vertex_per_primitive;
    std::vector<pvalue> missing;
    for (int32_t at = -1; at <= int32_t(warp_vertex_count) + reach; at++) {
      auto position = builder.CreateAdd(group_start, builder.getInt32(at));
      auto in_draw = builder.CreateICmpULT(position, vertex_count);
      missing.push_back(builder.CreateOr(builder.CreateNot(in_draw), index_at(builder.CreateSelect(in_draw, position, zero)).second));
    }
    auto missing_at = [&](int32_t at) { return missing[at + 1]; };
    pvalue offset = strip_offset, found = zero, lead = zero, odd = zero;
    pvalue first = builder.getFalse(), last = builder.getFalse(), valid = builder.getFalse();
    for (int32_t at = 0; at < int32_t(warp_vertex_count); at++) {
      pvalue whole = builder.CreateICmpEQ(builder.CreateAnd(offset, one), zero);
      for (int32_t v = 0; v < reach; v++)
        whole = builder.CreateAnd(whole, builder.CreateNot(missing_at(at + v)));
      auto is_mine = builder.CreateAnd(whole, builder.CreateICmpEQ(found, mine));
      lead = builder.CreateSelect(is_mine, builder.getInt32(at), lead);
      odd = builder.CreateSelect(is_mine, builder.CreateAnd(builder.CreateLShr(offset, 1), one), odd);
      first = builder.CreateSelect(is_mine, missing_at(at - 1), first);
      // the next triangle leads two indices on and needs both vertices past this one's
      last = builder.CreateSelect(is_mine, builder.CreateOr(missing_at(at + reach), missing_at(at + reach + 1)), last);
      valid = builder.CreateOr(valid, is_mine);
      found = builder.CreateAdd(found, builder.CreateZExt(whole, types._int));
      offset = builder.CreateSelect(missing_at(at), zero, builder.CreateAdd(offset, one));
    }
    auto is_odd = builder.CreateICmpNE(odd, zero);
    auto pick = [&](int32_t even, int32_t odd_) { return builder.CreateSelect(is_odd, builder.getInt32(odd_), builder.getInt32(even)); };
    pvalue ahead[] = {
        zero,
        builder.CreateSelect(first, one, pick(-2, 3)),
        pick(2, 4),
        builder.CreateSelect(last, builder.getInt32(5), builder.getInt32(6)),
        pick(4, 2),
        pick(3, -2),
    };
    pvalue relative = ahead[0];
    for (uint32_t k = 1; k < std::size(ahead); k++)
      relative = builder.CreateSelect(builder.CreateICmpEQ(corner, builder.getInt32(k)), ahead[k], relative);
    auto position = builder.CreateAdd(builder.CreateAdd(group_start, lead), relative);
    resource_map.vertex_id = index_at(builder.CreateSelect(valid, position, zero)).first;
    builder.CreateCondBr(valid, active, will_dispatch);
  } else {
    auto global_index_id = builder.CreateAdd(group_start, warp_vertex_id);
    auto index_check = llvm::BasicBlock::Create(context, "index_check", function);
    builder.CreateCondBr(
        builder.CreateICmp(llvm::CmpInst::ICMP_ULT, global_index_id, vertex_count), index_check, will_dispatch
    );
    builder.SetInsertPoint(index_check);
    auto [index, cut] = index_at(global_index_id);
    resource_map.vertex_id = index;
    builder.CreateCondBr(cut, will_dispatch, active);
  }

  builder.SetInsertPoint(active);

  if (!direct)
    air.CreateAtomicRMW(
        llvm::AtomicRMWInst::BinOp::Or, valid_vertex_mask, builder.CreateShl(builder.getInt32(1), warp_vertex_id)
    );

  resource_map.base_vertex_id = is_indexed_draw ? shifted(3) : builder.CreateExtractValue(draw_arguments, 2);
  resource_map.instance_id = instance_id;
  resource_map.vertex_id_with_base = builder.CreateAdd(resource_map.vertex_id, resource_map.base_vertex_id);
  resource_map.base_instance_id = is_indexed_draw ? shifted(4) : builder.CreateExtractValue(draw_arguments, 3);
  resource_map.instance_id_with_base = builder.CreateAdd(resource_map.instance_id, resource_map.base_instance_id);

  if (auto err = prologue.build(ctx).takeError()) {
    return err;
  }

  // the counting pass of a stream output draw runs the shader again: only the writing pass leaves its writes
  air.DiscardWrites = so && so->counting;
  auto real_entry = convert_basicblocks(pShaderInternal->entry(), ctx, epilogue_bb);
  air.DiscardWrites = false;
  if (auto err = real_entry.takeError()) {
    return err;
  }
  builder.CreateBr(real_entry.get());

  builder.SetInsertPoint(epilogue_bb);
  auto epilogue_result = epilogue.build(ctx);
  if (auto err = epilogue_result.takeError()) {
    return err;
  }

  if (direct) {
    // the thread streams its vertex out, and the draw's last group's first thread, which every draw's last group
    // runs, moves the filled sizes on
    auto targets_type = stream_output_targets_type(context, types);
    auto targets = function->getArg(so_idx);
    auto field = [&](uint32_t f) {
      return builder.CreateLoad(targets_type->getElementType(f), builder.CreateStructGEP(targets_type, targets, f));
    };
    auto warps = field(4), instances = field(5);
    auto group = builder.CreateAdd(builder.CreateMul(instance_id, warps), warp_id);
    auto last = builder.CreateAnd(
        builder.CreateICmpEQ(warp_vertex_id, builder.getInt32(0)),
        builder.CreateICmpEQ(builder.CreateAdd(group, builder.getInt32(1)), builder.CreateMul(warps, instances))
    );
    if (auto err = stream_out_vertex(
            builder, types, so, targets, input_primitive, strip, direct_outputs, max_output_register,
            builder.CreateAdd(group_start, warp_vertex_id), single_before,
            builder.CreateMul(warp_id, builder.getInt32(warp_primitive_count)), warp_primitive_count, single_whole, last,
            builder.CreateMul(builder.CreateZExt(instances, types._long), single_whole)
        ))
      return err;
  }

  builder.CreateBr(will_dispatch);

  builder.SetInsertPoint(will_dispatch);

  // the group starts no mesh threadgroups, and passes nothing on
  if (direct) {
    builder.CreateCondBr(builder.CreateICmpEQ(warp_vertex_id, builder.getInt32(0)), dispatch, return_);
    builder.SetInsertPoint(dispatch);
    air.CreateSetMeshProperties(air.getInt3(0, 0, 1));
    builder.CreateBr(return_);
    builder.SetInsertPoint(return_);
    builder.CreateRetVoid();
    module.getOrInsertNamedMetadata("air.object")->addOperand(function_metadata);
    return llvm::Error::success();
  }

  air.CreateBarrier(llvm::air::MemFlags::Threadgroup);

  // the primitives each stream had before this object threadgroup: the group's threads sum the totals of the blocks
  // before its block, then of its block's groups before it, in turn, then over the SIMD group
  pvalue so_before[4] = {};
  if (so_base && so->single_pass) {
    // in one pass, the group's place gives them (single_before). each of the geometry shader's invocations completes
    // the same on a stream, and without one each primitive is one
    std::array<uint32_t, 4> per_invocation = {1, 0, 0, 0};
    if (pGeometryStage) {
      auto fixed = fixed_stream_primitives(pGeometryStage);
      if (!fixed)
        return llvm::make_error<UnsupportedFeature>("one-pass stream output of a geometry shader whose emits vary");
      per_invocation = *fixed;
    }
    // a predicated draw's count is zeroed after its groups were counted
    auto from = builder.CreateMul(builder.CreateZExt(warp_id, types._long), builder.getInt64(warp_primitive_count));
    auto primitives = builder.CreateAdd(
        single_before, builder.CreateSelect(builder.CreateICmpULT(from, single_whole), from, single_whole)
    );
    auto invocations = builder.CreateMul(primitives, builder.getInt64(pGeometryStage ? pGeometryStage->gs_instance_count : 1));
    for (uint32_t s = 0; s < 4; s++)
      so_before[s] = builder.CreateMul(invocations, builder.getInt64(per_invocation[s]));
  } else if (so_base) {
    auto targets_type = stream_output_targets_type(context, types);
    auto targets = function->getArg(so_idx);
    auto field = [&](uint32_t f) {
      return builder.CreateLoad(targets_type->getElementType(f), builder.CreateStructGEP(targets_type, targets, f));
    };
    auto scratch = builder.CreateIntToPtr(field(3), types._int->getPointerTo((uint32_t)air::AddressSpace::device));
    auto group = builder.CreateAdd(builder.CreateMul(instance_id, field(4)), warp_id);
    auto blocks_before = builder.CreateLShr(group, kStreamOutputBlockShift);
    auto block_start = builder.CreateShl(blocks_before, kStreamOutputBlockShift);
    auto items = builder.CreateAdd(blocks_before, builder.CreateSub(group, block_start));
    auto blocks = stream_output_blocks(builder, builder.CreateMul(field(4), field(5)));
    auto head = builder.GetInsertBlock();
    auto loop = llvm::BasicBlock::Create(context, "so_before", function, dispatch);
    auto done = llvm::BasicBlock::Create(context, "so_summed", function, dispatch);
    builder.CreateCondBr(builder.CreateICmpULT(warp_vertex_id, items), loop, done);
    builder.SetInsertPoint(loop);
    auto g = builder.CreatePHI(types._int, 2);
    g->addIncoming(warp_vertex_id, head);
    llvm::PHINode *sums[4];
    pvalue next_sums[4];
    for (uint32_t s = 0; s < 4; s++) {
      sums[s] = builder.CreatePHI(types._long, 2);
      sums[s]->addIncoming(builder.getInt64(0), head);
    }
    // the first items are the blocks before the group's, the rest its block's groups before it
    auto item = builder.CreateSelect(
        builder.CreateICmpULT(g, blocks_before), builder.CreateAdd(blocks, builder.CreateMul(g, builder.getInt32(4))),
        builder.CreateAdd(
            builder.getInt32(kStreamOutputTotals),
            builder.CreateMul(builder.CreateAdd(block_start, builder.CreateSub(g, blocks_before)), builder.getInt32(4))
        )
    );
    for (uint32_t s = 0; s < 4; s++) {
      auto sum = sums[s];
      next_sums[s] = builder.CreateAdd(
          sum, builder.CreateZExt(
                   builder.CreateLoad(
                       types._int, builder.CreateGEP(types._int, scratch, {builder.CreateAdd(item, builder.getInt32(s))})
                   ),
                   types._long
               )
      );
    }
    auto next_g = builder.CreateAdd(g, builder.getInt32(threads));
    g->addIncoming(next_g, loop);
    for (uint32_t s = 0; s < 4; s++)
      sums[s]->addIncoming(next_sums[s], loop);
    builder.CreateCondBr(builder.CreateICmpULT(next_g, items), loop, done);
    builder.SetInsertPoint(done);
    llvm::PHINode *partials[4];
    for (uint32_t s = 0; s < 4; s++) {
      partials[s] = builder.CreatePHI(types._long, 2);
      partials[s]->addIncoming(builder.getInt64(0), head);
      partials[s]->addIncoming(next_sums[s], loop);
    }
    // Metal sums 32-bit values over a SIMD group: pieces small enough that every thread's fit one sum
    uint32_t bits = 32 - std::bit_width(threads - 1);
    for (uint32_t s = 0; s < 4; s++) {
      so_before[s] = builder.getInt64(0);
      for (uint32_t shift = 0; shift < 64; shift += bits) {
        auto piece = builder.CreateTrunc(builder.CreateAnd(builder.CreateLShr(partials[s], shift), (1ull << bits) - 1), types._int);
        so_before[s] = builder.CreateAdd(
            so_before[s], builder.CreateShl(builder.CreateZExt(simd("air.simd_sum.u.i32", piece), types._long), shift)
        );
      }
    }
  }

  // TODO: dispatch phase

  /*
   * calculate valid primitive mask
   * calculate primitive indices
   * pass instance id
   * pass primitive_id_base
   */

  pvalue valid_primitive_mask = builder.getInt32(0);
  auto valid_vertex_result = builder.CreateLoad(types._int, valid_vertex_mask);

  for (unsigned primitive_id = 0; primitive_id < warp_primitive_count; primitive_id++) {
    pvalue primitive_valid_result = builder.getInt1(1);
    uint32_t primitive_vertices_mask = 0;
    // TODO: check primitive is valid
    if (strip && !assembled) {
      switch (input_primitive) {
      case microsoft::D3D10_SB_PRIMITIVE_TRIANGLE: {
        primitive_vertices_mask = 0b111 << primitive_id;
        break;
      }
      case microsoft::D3D10_SB_PRIMITIVE_LINE: {
        primitive_vertices_mask = 0b11 << primitive_id;
        break;
      }
      case microsoft::D3D10_SB_PRIMITIVE_LINE_ADJ: {
        primitive_vertices_mask = 0b1111 << primitive_id;
        break;
      }
      default:
        return llvm::make_error<UnsupportedFeature>(std::format(
            "unhandled geometry shader input primitive strip: {}", (uint32_t)input_primitive
        ));
      }
    } else {
      // primitive is valid if all vertex is valid
      for (unsigned vid_in_prim = 0; vid_in_prim < vertex_per_primitive; vid_in_prim++) {
        primitive_vertices_mask |= (1 << (vid_in_prim + vertex_per_primitive * primitive_id));
      }
    }
    primitive_valid_result = builder.CreateICmpEQ(
        builder.CreateAnd(builder.getInt32(primitive_vertices_mask), valid_vertex_result),
        builder.getInt32(primitive_vertices_mask)
    );

    valid_primitive_mask = builder.CreateOr(
        valid_primitive_mask,
        builder.CreateShl(builder.CreateZExt(primitive_valid_result, ctx.types._int), builder.getInt32(primitive_id))
    );
  }

  // without a geometry shader, each thread streams out a valid primitive of the group: its vertices from the payload,
  // after the valid ones before it (a strip's from its last cut, odd triangles as (n, n + 2, n + 1))
  if (so && !pGeometryStage) {
    if (auto err = stream_out_primitives(builder, air, types, so, function->getArg(so_idx), input_primitive, is_strip,
            payload_output_ptr, max_output_register, warp_vertex_id, warp_primitive_count, valid_primitive_mask,
            builder.CreateAdd(builder.CreateMul(instance_id, builder.CreateLoad(types._int, builder.CreateStructGEP(
                stream_output_targets_type(context, types), function->getArg(so_idx), 4))), warp_id),
            so_before[0], strip_offset))
      return err;
  }

  if (mesh_only) {
    // each of the group's first threads passes one of its triangles on, compacted after those before it that are
    // valid and that no cull distance culls (D3D11.3 15.4.2: every vertex behind one, negative or NaN), its ID counting
    // every primitive before it in the draw's instance (8.17)
    auto is_lane = builder.CreateICmpULT(warp_vertex_id, builder.getInt32(warp_primitive_count));
    auto lane = builder.CreateSelect(is_lane, warp_vertex_id, builder.getInt32(0));
    auto component = [&](pvalue vertex, uint32_t reg, uint32_t c) {
      return builder.CreateLoad(
          types._int, builder.CreateGEP(
                          mesh_vertices->getValueType(), mesh_vertices,
                          {builder.getInt32(0), vertex, builder.getInt32(reg), builder.getInt32(c)}
                      )
      );
    };
    auto real = [&](pvalue bits) { return builder.CreateBitCast(bits, types._float); };
    auto corner = [&](uint32_t k) { return builder.CreateAdd(builder.CreateMul(lane, builder.getInt32(3)), builder.getInt32(k)); };
    auto one = builder.getInt32(1);
    pvalue keep = builder.CreateAnd(
        is_lane, builder.CreateICmpNE(builder.CreateAnd(builder.CreateLShr(valid_primitive_mask, lane), one), builder.getInt32(0))
    );
    for (auto &distance : pShaderInternal->cull_distance_scalars) {
      pvalue behind = builder.getTrue();
      for (uint32_t k = 0; k < 3; k++)
        behind = builder.CreateAnd(
            behind, builder.CreateFCmpULT(real(component(corner(k), distance.reg, distance.component)), air.getFloat(0))
        );
      keep = builder.CreateAnd(keep, builder.CreateNot(behind));
    }
    auto ballot = builder.CreateTrunc(
        builder.CreateCall(
            module.getOrInsertFunction(
                "air.simd_ballot.i64", llvm::FunctionType::get(builder.getInt64Ty(), {builder.getInt1Ty()}, false),
                llvm::AttributeList::get(context, {{~0U, llvm::Attribute::get(context, llvm::Attribute::Convergent)}})
            ),
            {keep}
        ),
        types._int
    );
    auto below = builder.CreateSub(builder.CreateShl(one, lane), one);
    air.CreateSetMeshPrimitiveCount(air.CreateIntUnOp(llvm::air::AIRBuilder::popcount, ballot));
    auto emit = llvm::BasicBlock::Create(context, "mesh_emit", function);
    builder.CreateCondBr(keep, emit, return_);
    builder.SetInsertPoint(emit);
    auto slot = air.CreateIntUnOp(llvm::air::AIRBuilder::popcount, builder.CreateAnd(ballot, below));
    air.CreateSetMeshPrimitiveID(
        slot, builder.CreateAdd(
                  primitives_before,
                  air.CreateIntUnOp(llvm::air::AIRBuilder::popcount, builder.CreateAnd(valid_primitive_mask, below))
              )
    );
    // the first vertex chooses the primitive's layer and viewport (D3D11.3 15.8.1), an out-of-range viewport being 0
    for (auto &element : pShaderInternal->output_signature) {
      auto name = element.systemValue();
      if (name != D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX && name != D3D10_SB_NAME_VIEWPORT_ARRAY_INDEX)
        continue;
      auto value = component(corner(0), element.reg(), std::countr_zero(element.mask()));
      if (name == D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX)
        air.CreateSetMeshRenderTargetArrayIndex(slot, value);
      else
        air.CreateSetMeshViewportArrayIndex(slot, value);
    }
    if (default_layer)
      air.CreateSetMeshRenderTargetArrayIndex(slot, builder.getInt32(0));
    if (default_viewport)
      air.CreateSetMeshViewportArrayIndex(slot, builder.getInt32(0));
    for (uint32_t k = 0; k < 3; k++) {
      auto vertex = builder.CreateAdd(builder.CreateMul(slot, builder.getInt32(3)), builder.getInt32(k));
      auto from = corner(k);
      for (auto &element : pShaderInternal->output_signature) {
        if (element.systemValue() != D3D10_SB_NAME_POSITION)
          continue;
        pvalue position = llvm::UndefValue::get(types._float4);
        for (uint32_t c = 0; c < 4; c++)
          position = builder.CreateInsertElement(position, real(component(from, element.reg(), c)), c);
        air.CreateSetMeshPosition(vertex, position);
      }
      for (auto &v : mesh_varyings) {
        auto value = component(from, v.reg, v.component);
        air.CreateSetMeshVertexData(vertex, builder.getInt32(v.index), v.integer ? value : real(value));
      }
      for (auto distance : llvm::enumerate(pShaderInternal->clip_distance_scalars)) {
        auto value = real(component(from, distance.value().reg, distance.value().component));
        if (mesh_clip_varyings)
          air.CreateSetMeshVertexData(vertex, builder.getInt32(mesh_clip_at + distance.index()), value);
        else
          air.CreateSetMeshClipDistance(vertex, builder.getInt32(distance.index()), value);
      }
      air.CreateSetMeshIndex(vertex, vertex);
    }
    builder.CreateBr(return_);
    builder.SetInsertPoint(return_);
    builder.CreateRetVoid();
    dispatch->eraseFromParent();
    module.getOrInsertNamedMetadata("air.mesh")->addOperand(function_metadata);
    return llvm::Error::success();
  }

  builder.CreateCondBr(
      builder.CreateICmp(llvm::CmpInst::ICMP_EQ, warp_vertex_id, builder.getInt32(0)), dispatch, return_
  );
  builder.SetInsertPoint(dispatch);
  for (uint32_t s = 0; so_base && s < 4; s++)
    builder.CreateStore(
        so_before[s], builder.CreateBitCast(
                          builder.CreateConstInBoundsGEP1_32(
                              types._int, payload, payload_stream_output_base(max_output_register) + 2 * s
                          ),
                          types._long->getPointerTo(payload->getType()->getPointerAddressSpace())
                      )
    );

  builder.CreateStore(instance_id, builder.CreateConstInBoundsGEP1_32(types._int, payload, 0));

  builder.CreateStore(valid_primitive_mask, builder.CreateConstInBoundsGEP1_32(types._int, payload, 1));

  builder.CreateStore(warp_id, builder.CreateConstInBoundsGEP1_32(types._int, payload, 2));

  builder.CreateStore(primitives_before, builder.CreateConstInBoundsGEP1_32(types._int, payload, kPayloadPrimitivesBefore));
  builder.CreateStore(
      strip_offset, builder.CreateConstInBoundsGEP1_32(types._int, payload, payload_strip_offset(max_output_register))
  );

  // a mesh threadgroup takes as many of the primitives as it runs invocations (geometry_mesh_invocations)
  uint32_t mesh_invocations = pGeometryStage ? geometry_mesh_invocations(pGeometryStage, pArgs) : 1;
  uint32_t mesh_threadgroups = (warp_primitive_count + mesh_invocations - 1) / mesh_invocations;
  air.CreateSetMeshProperties(air.getInt3(gs_instances ? mesh_threadgroups : 0, gs_instances, 1));

  builder.CreateBr(return_);

  builder.SetInsertPoint(return_);

  builder.CreateRetVoid();

  module.getOrInsertNamedMetadata("air.object")->addOperand(function_metadata);
  return llvm::Error::success();
};

} // namespace mullion::dxbc

template <> struct environment_cast<::mullion::dxbc::context, ::mullion::air::AIRBuilderContext> {
  ::mullion::air::AIRBuilderContext
  cast(const ::mullion::dxbc::context &src) {
    return {src.llvm, src.module, src.builder, src.types, src.air};
  };
};
