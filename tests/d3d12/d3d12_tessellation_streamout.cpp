// contract: stream output after a tessellator (D3D11.3 14): every primitive the tessellator makes reaches stream
// output, after the domain shader and a geometry shader if there is one, as a list, in the pipeline's order (4.2):
// draw instance, patch, and in a patch the tessellator's order, which is the implementation's own but the same for the
// same input on the same device (4.2, 11.5). the expectation is Microsoft's reference tessellator (../reference, which
// 11.7.1 names): a patch's primitives are the reference's, a triangle with its winding (cw, or ccw reversed) from any
// corner, a line either way round, each point once (11.7.14); a patch an edge factor of 0 culls has none. each vertex
// carries its patch, instance and control points. the filled size moves on by what was written, a second draw
// appends, the statistics count the primitives written and needed, and a buffer too small stops at the first
// primitive that does not fit (14.5), its contents the first primitives of the same draw into room enough. a geometry
// shader of two instances takes each tessellated primitive in turn, its instances in order, each emitting it
// (patch + instance) % 3 times, or once where it emits the same every time; the domain shader's stream is drawn too
// where it is the rasterized stream; and ExecuteIndirect's draw writes what the direct draw does.
#include "d3d12_test.hpp"
#include "../tessellator.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <vector>

static const char shaders[] = R"hlsl(
cbuffer Factors : register(b0) { float4 factors[2 * PATCHES]; };
struct CP { uint2 id : ID; };
CP vs(uint v : SV_VertexID, uint i : SV_InstanceID) { CP o; o.id = uint2(v, i); return o; }
struct PC {
  float edges[EDGES] : SV_TessFactor;
#if INSIDES
  float inside[INSIDES] : SV_InsideTessFactor;
#endif
};
PC pc(uint id : SV_PrimitiveID) {
  PC o;
  [unroll] for (int i = 0; i < EDGES; i++)
    o.edges[i] = factors[2 * id][i];
#if INSIDES
  [unroll] for (int j = 0; j < INSIDES; j++)
    o.inside[j] = factors[2 * id + 1][j];
#endif
  return o;
}
[domain(DOMAIN)] [partitioning("integer")] [outputtopology(TOPOLOGY)] [outputcontrolpoints(3)]
[patchconstantfunc("pc")] [maxtessfactor(64)]
CP hs(InputPatch<CP, 3> ip, uint i : SV_OutputControlPointID) { return ip[i]; }
struct DSO {
  float4 pos : SV_Position;
  float3 location : WHERE;
  uint4 id : ID;
};
[domain(DOMAIN)]
DSO ds(PC pc, LOCATION location : SV_DomainLocation, const OutputPatch<CP, 3> p, uint patch : SV_PrimitiveID) {
  DSO o;
  o.location = float3(location PAD);
  o.id = uint4(patch, p[0].id.y, p[0].id.x + p[1].id.x + p[2].id.x, 0x5eed);
  // the domain's triangle or square over the target's upper left half or whole
  o.pos = float4(o.location.x * 2 - 1, 1 - o.location.y * 2, 0, 1);
  return o;
}
[instance(2)] [maxvertexcount(2 * CORNERS)]
void gs(PRIMITIVE DSO v[CORNERS], uint i : SV_GSInstanceID, inout STREAM<DSO> s) {
  uint n = FIXED ? 1 : (v[0].id.x + i) % 3;
  for (uint k = 0; k < n; k++) {
    [unroll] for (uint c = 0; c < CORNERS; c++) {
      DSO o = v[c];
      o.id.w = i * 16 + k;
      s.Append(o);
    }
    s.RestartStrip();
  }
}
uint ps(nointerpolation uint4 id : ID) : SV_Target { return 1 + id.x + PATCHES * id.y; }
)hlsl";

using reference::Domain;

namespace {

// patch 41 covers the whole triangle in one primitive, after patch 40 covers it in many (11.7.9)
const uint32_t patches = 42, instances = 2, stride = 28, sentinel = 0xa5a5a5a5u, target_size = 16;
// a patch's factors, the edges' then the inside's, from the patch's row: 1, several workloads, mixed, and culled
const float rows[][6] = {
    {1, 1, 1, 5, 5, 5},   {2, 2, 2, 2, 2, 2},       {3, 1, 2, 3, 2, 1}, {0, 1, 1, 1, 1, 1},  {4, 4, 4, 4, 4, 4},
    {1, 1, 1, 1, 1, 1},   {7, 3, 5, 2, 6, 3},       {16, 9, 12, 11, 10, 13}, {33, 2, 1, 1, 1, 1},
};

struct Case {
  const char *name;
  Domain domain;
  const char *topology;
  // 0 none, 1 emits that vary, 2 one emit
  int gs;
};
const Case cases[] = {
    {"triangles", reference::triangle, "triangle_cw", 0},
    {"counter-clockwise triangles", reference::triangle, "triangle_ccw", 0},
    {"points", reference::quad, "point", 0},
    {"lines", reference::isoline, "line", 0},
    {"geometry shader", reference::triangle, "triangle_cw", 1},
    {"fixed geometry shader", reference::triangle, "triangle_cw", 2},
};

uint32_t
corners_of(const Case &c) {
  return !strcmp(c.topology, "point") ? 1 : !strcmp(c.topology, "line") ? 2 : 3;
}

tessellator::Factors
patch_factors(Domain domain, uint32_t patch) {
  auto &row = rows[patch % std::size(rows)];
  tessellator::Factors f{};
  for (uint32_t i = 0; i < tessellator::edges[domain]; i++)
    f[i] = row[i];
  for (uint32_t i = 0; i < tessellator::insides[domain]; i++)
    f[4 + i] = row[3 + i];
  return f;
}

using Corner = std::array<uint32_t, 3>;
using Primitive = std::vector<Corner>;

// a primitive as a key that is the same whichever corner it starts at; a line's either way round
Primitive
normal(Primitive p) {
  if (p.size() == 2 && p[1] < p[0])
    std::swap(p[0], p[1]);
  if (p.size() == 3)
    std::rotate(p.begin(), std::min_element(p.begin(), p.end()), p.end());
  return p;
}

// the reference's primitives of a patch, normalized and sorted
const std::vector<Primitive> &
expected(const Case &c, uint32_t patch) {
  static std::map<std::pair<const Case *, uint32_t>, std::vector<Primitive>> known;
  auto [at, added] = known.try_emplace({&c, patch % std::size(rows)});
  if (!added)
    return at->second;
  auto factors = patch_factors(c.domain, patch);
  auto &out = at->second;
  uint32_t corners = corners_of(c);
  if (corners == 1) {
    for (auto &p : tessellator::expected_points(c.domain, reference::integer, factors))
      out.push_back({p});
  } else {
    auto rf = tessellator::reference_factors(c.domain, factors);
    auto points = reference::corners(c.domain, reference::integer, rf.data(), corners);
    for (size_t i = 0; i + corners <= points.size(); i += corners) {
      Primitive p;
      for (uint32_t k = 0; k < corners; k++) {
        float location[3] = {points[i + k].u, points[i + k].v, c.domain == reference::triangle ? 1 - points[i + k].u - points[i + k].v : 0};
        Corner bits;
        memcpy(bits.data(), location, sizeof(location));
        p.push_back(bits);
      }
      // the reference's triangles are clockwise
      if (!strcmp(c.topology, "triangle_ccw"))
        std::swap(p[1], p[2]);
      out.push_back(normal(p));
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

// what instance i of the geometry shader emits for each of a patch's primitives
uint32_t
emits(const Case &c, uint32_t patch, uint32_t i) {
  return c.gs == 0 ? (i == 0) : c.gs == 2 ? 1 : (patch + i) % 3;
}

// the primitives a draw writes
uint64_t
draw_primitives(const Case &c) {
  uint64_t n = 0;
  for (uint32_t instance = 0; instance < instances; instance++)
    for (uint32_t p = 0; p < patches; p++)
      n += expected(c, p).size() * (emits(c, p, 0) + emits(c, p, 1));
  return n;
}

// the failures in `count` primitives of a draw's capture at `got`
unsigned
check(const Case &c, const uint8_t *got, uint64_t count) {
  unsigned failures = 0;
  auto fail = [&](const char *what, uint64_t at, uint64_t value, uint64_t want) {
    if (failures++ < 12)
      printf("%s, %s, primitive %llu: %#llx, want %#llx\n", c.name, what, (unsigned long long)at,
             (unsigned long long)value, (unsigned long long)want);
  };
  uint32_t corners = corners_of(c);
  auto word = [&](uint64_t primitive, uint32_t corner, uint32_t w) {
    return reinterpret_cast<const uint32_t *>(got + (primitive * corners + corner) * stride)[w];
  };
  uint64_t at = 0;
  for (uint32_t instance = 0; instance < instances; instance++)
    for (uint32_t patch = 0; patch < patches; patch++) {
      // the patch's primitives, the geometry shader's for each one after another
      uint32_t per = emits(c, patch, 0) + emits(c, patch, 1);
      auto &want = expected(c, patch);
      std::vector<Primitive> seen;
      for (size_t t = 0; t < want.size() && per; t++) {
        Primitive first;
        for (uint32_t e = 0; e < per; e++, at++) {
          if (at >= count)
            return failures + 1;
          Primitive p;
          for (uint32_t k = 0; k < corners; k++) {
            p.push_back({word(at, k, 0), word(at, k, 1), word(at, k, 2)});
            uint32_t id[4] = {word(at, k, 3), word(at, k, 4), word(at, k, 5), word(at, k, 6)};
            uint32_t i = e < emits(c, patch, 0) ? 0 : 1, copy = i ? e - emits(c, patch, 0) : e;
            if (id[0] != patch)
              fail("patch", at, id[0], patch);
            if (id[1] != instance)
              fail("instance", at, id[1], instance);
            if (id[2] != 9 * patch + 3)
              fail("control points", at, id[2], 9 * patch + 3);
            if (id[3] != (c.gs ? i * 16 + copy : 0x5eed))
              fail("emit", at, id[3], c.gs ? i * 16 + copy : 0x5eed);
          }
          p = normal(p);
          if (e == 0)
            first = p;
          else if (p != first)
            fail("a geometry shader's copy of its primitive", at, 0, 0);
        }
        seen.push_back(first);
      }
      std::sort(seen.begin(), seen.end());
      if (per && seen != want)
        fail("the patch's primitives against the reference's", at, patch, want.size());
    }
  if (at != count)
    fail("primitives", at, count, at);
  return failures;
}

} // namespace

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_ROOT_PARAMETER parameter{D3D12_ROOT_PARAMETER_TYPE_CBV};
  auto rs = root_signature(device.Get(), {1, &parameter, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT});
  if (!rs) {
    printf("failed: root signature\n");
    return 1;
  }
  const D3D12_SO_DECLARATION_ENTRY entries[] = {{0, "WHERE", 0, 0, 3, 0}, {0, "ID", 0, 0, 4, 0}};
  const UINT strides[] = {stride};
  // `raster`: stream 0 drawn too
  auto pipeline = [&](const Case &c, bool raster) {
    ComPtr<ID3D12PipelineState> pso;
    uint32_t corners = corners_of(c);
    std::vector<std::string> d = {
        "PATCHES=" + std::to_string(patches),
        "EDGES=" + std::to_string(tessellator::edges[c.domain]),
        "INSIDES=" + std::to_string(tessellator::insides[c.domain]),
        std::string("DOMAIN=\"") + tessellator::domain_names[c.domain] + "\"",
        std::string("TOPOLOGY=\"") + c.topology + "\"",
        c.domain == reference::triangle ? "LOCATION=float3" : "LOCATION=float2",
        c.domain == reference::triangle ? "PAD=" : "PAD=, 0",
        "CORNERS=" + std::to_string(corners),
        corners == 1 ? "PRIMITIVE=point" : corners == 2 ? "PRIMITIVE=line" : "PRIMITIVE=triangle",
        corners == 1 ? "STREAM=PointStream" : corners == 2 ? "STREAM=LineStream" : "STREAM=TriangleStream",
        c.gs == 2 ? "FIXED=1" : "FIXED=0",
    };
    auto vs = compiler.compile(shaders, "vs", "vs", d), hs = compiler.compile(shaders, "hs", "hs", d),
         ds = compiler.compile(shaders, "ds", "ds", d), ps = compiler.compile(shaders, "ps", "ps", d);
    auto gs = c.gs ? compiler.compile(shaders, "gs", "gs", d) : vs;
    if (vs.empty() || hs.empty() || ds.empty() || gs.empty() || ps.empty())
      return pso;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs)};
    desc.HS = bytecode(hs);
    desc.DS = bytecode(ds);
    if (c.gs)
      desc.GS = bytecode(gs);
    desc.StreamOutput = {entries, (UINT)std::size(entries), strides, 1, raster ? 0u : D3D12_SO_NO_RASTERIZED_STREAM};
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    desc.SampleDesc = {1, 0};
    if (raster) {
      desc.PS = bytecode(ps);
      desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      desc.NumRenderTargets = 1;
      desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
    }
    if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso))))
      printf("%s: CreateGraphicsPipelineState failed\n", c.name);
    return pso;
  };
  std::vector<ComPtr<ID3D12PipelineState>> psos;
  for (auto &c : cases) {
    psos.push_back(pipeline(c, false));
    if (!psos.back())
      return 1;
  }
  auto raster_pso = pipeline(cases[0], true);
  if (!raster_pso)
    return 1;

  // the factors, a cbuffer for each case's domain
  const UINT64 alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
  const UINT64 factors_bytes = (2 * patches * 16 + alignment - 1) & ~(alignment - 1);
  auto factors = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 3 * factors_bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *mapped;
  CHECK(factors->Map(0, nullptr, (void **)&mapped));
  for (uint32_t domain = 0; domain < 3; domain++)
    for (uint32_t p = 0; p < patches; p++) {
      auto f = patch_factors(Domain(domain), p);
      memcpy(mapped + domain * factors_bytes + 32 * p, f.data(), 32);
    }
  factors->Unmap(0, nullptr);

  // a region for each case (the first one's two draws), the overflow's, the indirect draw's and the rasterized
  // draws', then the filled sizes, a word and a guard each
  std::vector<uint64_t> totals;
  for (auto &c : cases)
    totals.push_back(draw_primitives(c));
  const uint64_t first = totals[0], fits = first / 2 + 1;
  std::vector<uint64_t> at, bytes;
  uint64_t end = 0;
  auto region = [&](uint64_t size) {
    at.push_back(end);
    bytes.push_back(size);
    end += size + 256;
  };
  for (size_t i = 0; i < std::size(cases); i++)
    region(stride * corners_of(cases[i]) * totals[i] * (i ? 1 : 2));
  enum { Overflow = std::size(cases), Indirect, Raster, RasterIndirect };
  region(stride * 3 * fits + 8);
  region(stride * 3 * first);
  region(stride * 3 * first);
  region(stride * 3 * first);
  const uint64_t filled_at = (end + 7) & ~7ull, regions = at.size(), total = filled_at + 8 * regions;
  auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, total, D3D12_RESOURCE_STATE_COPY_DEST);
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!out || !upload || !readback) {
    printf("failed: buffers of %llu bytes\n", (unsigned long long)total);
    return 1;
  }
  CHECK(upload->Map(0, nullptr, (void **)&mapped));
  std::fill_n(reinterpret_cast<uint32_t *>(mapped), filled_at / 4, sentinel);
  for (uint64_t i = 0; i < regions; i++)
    reinterpret_cast<uint32_t *>(mapped + filled_at)[2 * i] = 0, reinterpret_cast<uint32_t *>(mapped + filled_at)[2 * i + 1] = sentinel;
  upload->Unmap(0, nullptr);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), psos[0].Get(), IID_PPV_ARGS(&list)));
  const D3D12_DRAW_ARGUMENTS arguments{3 * patches, instances, 0, 0};
  auto argument_buffer = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(arguments), D3D12_RESOURCE_STATE_GENERIC_READ);
  CHECK(argument_buffer->Map(0, nullptr, (void **)&mapped));
  memcpy(mapped, &arguments, sizeof(arguments));
  argument_buffer->Unmap(0, nullptr);
  ComPtr<ID3D12CommandSignature> signature;
  D3D12_INDIRECT_ARGUMENT_DESC operation{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  D3D12_COMMAND_SIGNATURE_DESC signature_desc{sizeof(arguments), 1, &operation};
  CHECK(device->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&signature)));
  ComPtr<ID3D12Resource> target;
  D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2 * target_size, target_size, 1, 1,
                                  DXGI_FORMAT_R32_UINT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  CHECK(device->CreateCommittedResource(
      &default_heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  ComPtr<ID3D12QueryHeap> statistics;
  D3D12_QUERY_HEAP_DESC statistics_desc{D3D12_QUERY_HEAP_TYPE_SO_STATISTICS, 2};
  CHECK(device->CreateQueryHeap(&statistics_desc, IID_PPV_ARGS(&statistics)));
  auto statistics_out =
      buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 2 * sizeof(D3D12_QUERY_DATA_SO_STATISTICS), D3D12_RESOURCE_STATE_COPY_DEST);

  list->CopyBufferRegion(out.Get(), 0, upload.Get(), 0, total);
  transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT);
  auto base = out->GetGPUVirtualAddress();
  auto targets = [&](uint64_t r) {
    D3D12_STREAM_OUTPUT_BUFFER_VIEW view{base + at[r], bytes[r], base + filled_at + 8 * r};
    list->SOSetTargets(0, 1, &view);
  };
  const float clear[4] = {};
  list->ClearRenderTargetView(rtv, clear, 0, nullptr);
  D3D12_VIEWPORT viewport{0, 0, (float)target_size, (float)target_size, 0, 1};
  D3D12_RECT scissor{0, 0, (LONG)(2 * target_size), (LONG)target_size};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->SetGraphicsRootSignature(rs.Get());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
  auto draw = [&](uint32_t start = 0) {
    list->DrawInstanced(arguments.VertexCountPerInstance, arguments.InstanceCount, 0, start);
  };
  for (size_t i = 0; i < std::size(cases); i++) {
    step("stream output of %s", cases[i].name);
    list->SetPipelineState(psos[i].Get());
    list->SetGraphicsRootConstantBufferView(0, factors->GetGPUVirtualAddress() + cases[i].domain * factors_bytes);
    targets(i);
    // the first case's two draws append, counted
    if (i == 0) {
      list->BeginQuery(statistics.Get(), D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0, 0);
      draw();
      // the start only offsets attribute fetch. SV_InstanceID still starts at zero
      draw(5);
      list->EndQuery(statistics.Get(), D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0, 0);
    } else {
      draw();
    }
  }
  list->SetPipelineState(psos[0].Get());
  list->SetGraphicsRootConstantBufferView(0, factors->GetGPUVirtualAddress() + cases[0].domain * factors_bytes);
  step("stream output past the buffer's end");
  targets(Overflow);
  list->BeginQuery(statistics.Get(), D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0, 1);
  draw();
  list->EndQuery(statistics.Get(), D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0, 1);
  step("stream output of an indirect draw");
  targets(Indirect);
  list->ExecuteIndirect(signature.Get(), 1, argument_buffer.Get(), 0, nullptr, 0);
  step("stream output of a rasterized stream");
  list->SetPipelineState(raster_pso.Get());
  targets(Raster);
  draw();
  viewport.TopLeftX = target_size;
  list->RSSetViewports(1, &viewport);
  targets(RasterIndirect);
  list->ExecuteIndirect(signature.Get(), 1, argument_buffer.Get(), 0, nullptr, 0);
  list->ResolveQueryData(statistics.Get(), D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0, 0, 2, statistics_out.Get(), 0);
  transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyBufferRegion(readback.Get(), 0, out.Get(), 0, total);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  auto pixels =
      buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * target_size, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_TEXTURE_COPY_LOCATION pixels_dst{pixels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
      pixels_src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  pixels_dst.PlacedFootprint = {0, {DXGI_FORMAT_R32_UINT, 2 * target_size, target_size, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
  list->CopyTextureRegion(&pixels_dst, 0, 0, 0, &pixels_src, nullptr);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  CHECK(list->Close());

  for (UINT replay : {0u, 1u}) {
    step("tessellated stream output, replay %u", replay);
    CHECK(forget(readback.Get()));
    CHECK(forget(statistics_out.Get()));
    CHECK(forget(pixels.Get()));
    CHECK(execute(device.Get(), queue.Get(), list.Get()));
    uint8_t *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    unsigned failures = 0;
    auto expect = [&](const char *what, uint64_t value, uint64_t want) {
      if (value != want && failures++ < 12)
        printf("%s: %#llx, want %#llx\n", what, (unsigned long long)value, (unsigned long long)want);
    };
    auto filled = [&](uint64_t r) { return reinterpret_cast<const uint32_t *>(got + filled_at)[2 * r]; };
    auto guard = [&](uint64_t r) { return reinterpret_cast<const uint32_t *>(got + filled_at)[2 * r + 1]; };
    auto first_bytes = stride * 3 * first;
    for (size_t i = 0; i < std::size(cases); i++) {
      uint64_t draws = i ? 1 : 2, drawn = stride * corners_of(cases[i]) * totals[i];
      expect(cases[i].name, filled(i), draws * drawn);
      for (uint64_t d = 0; d < draws; d++)
        failures += check(cases[i], got + at[i] + d * drawn, totals[i]);
      expect("past the draws", reinterpret_cast<const uint32_t *>(got + at[i] + draws * drawn)[0], sentinel);
    }
    // the same draw again writes the same, and so do its indirect and rasterized forms
    expect("the second draw as the first", memcmp(got + at[0], got + at[0] + first_bytes, first_bytes), 0);
    expect("indirect filled size", filled(Indirect), first_bytes);
    expect("indirect as direct", memcmp(got + at[Indirect], got + at[0], first_bytes), 0);
    for (auto r : {Raster, RasterIndirect}) {
      expect("rasterized filled size", filled(r), first_bytes);
      expect("rasterized as not", memcmp(got + at[r], got + at[0], first_bytes), 0);
    }
    // the overflow: the first `fits` whole primitives, then nothing
    expect("overflow filled size", filled(Overflow), stride * 3 * fits);
    expect("overflow's primitives", memcmp(got + at[Overflow], got + at[0], stride * 3 * fits), 0);
    expect("past the overflow's primitives", reinterpret_cast<const uint32_t *>(got + at[Overflow] + stride * 3 * fits)[0], sentinel);
    for (uint64_t r = 0; r < regions; r++)
      expect("word after a filled size", guard(r), sentinel);
    D3D12_QUERY_DATA_SO_STATISTICS *counted;
    CHECK(statistics_out->Map(0, nullptr, (void **)&counted));
    expect("two draws' primitives written", counted[0].NumPrimitivesWritten, 2 * first);
    expect("two draws' primitives needed", counted[0].PrimitivesStorageNeeded, 2 * first);
    expect("overflow's primitives written", counted[1].NumPrimitivesWritten, fits);
    expect("overflow's primitives needed", counted[1].PrimitivesStorageNeeded, first);
    statistics_out->Unmap(0, nullptr);
    // the last patch of the last instance wins in each viewport, away from the triangle edge
    uint8_t *drawn;
    CHECK(pixels->Map(0, nullptr, (void **)&drawn));
    for (uint32_t y = 0; y < target_size; y++)
      for (uint32_t x = 0; x < target_size; x++) {
        int32_t side = int32_t(x + y + 1) - int32_t(target_size);
        if (side == 0 || side == -1 || side == 1)
          continue;
        auto row = reinterpret_cast<const uint32_t *>(drawn + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * y);
        uint32_t want = side < 0 ? instances * patches : 0;
        expect("direct patch", row[x], want);
        expect("indirect patch", row[x + target_size], want);
      }
    pixels->Unmap(0, nullptr);
    readback->Unmap(0, nullptr);
    if (failures) {
      printf("failed: %u wrong values\n", failures);
      return 1;
    }
  }
  printf("passed: %llu triangles a draw, %llu points, %llu lines, %llu and %llu from geometry shaders\n",
         (unsigned long long)totals[0], (unsigned long long)totals[2], (unsigned long long)totals[3],
         (unsigned long long)totals[4], (unsigned long long)totals[5]);
  return 0;
}
