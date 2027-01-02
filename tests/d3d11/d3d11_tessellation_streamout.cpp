// contract: stream output after a tessellator (D3D11.3 14): every primitive the tessellator makes reaches stream
// output, after the domain shader and a geometry shader if there is one, as a list, in the pipeline's order (4.2):
// draw instance, patch, and in a patch the tessellator's order, which is the implementation's own but the same for the
// same input on the same device (4.2, 11.5). the expectation is Microsoft's reference tessellator (../reference, which
// 11.7.1 names): a patch's primitives are the reference's, a triangle with its winding (cw, or ccw reversed) from any
// corner, a line either way round, each point once (11.7.14); a patch an edge factor of 0 culls has none. each vertex
// carries its patch, instance and control points. a second draw appending starts where the first ended, the
// statistics count the primitives written and needed, and a buffer too small stops at the first primitive that does
// not fit (14.5), its contents the first primitives of the same draw into room enough, and sets the overflow
// predicate. a geometry shader of two instances takes each tessellated primitive in turn, its instances in order, each
// emitting it (patch + instance) % 3 times, or once where it emits the same every time. the domain shader's stream is
// drawn too where it is the rasterized stream; and the indexed, indirect and DrawAuto draws write what the direct draw
// does of the same patches.
#include "d3d11_test.hpp"
#include "../tessellator.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <vector>

static const char hlsl[] = R"hlsl(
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
// a vertex shader streaming out alone
static const char count_hlsl[] = "uint vs_count(uint v : SV_VertexID) : COUNT { return v; }";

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

// the primitives a draw of `drawn` instances writes
uint64_t
draw_primitives(const Case &c, uint32_t drawn = instances) {
  uint64_t n = 0;
  for (uint32_t instance = 0; instance < drawn; instance++)
    for (uint32_t p = 0; p < patches; p++)
      n += expected(c, p).size() * (emits(c, p, 0) + emits(c, p, 1));
  return n;
}

// the failures in `count` primitives of a draw of `drawn` instances, its capture at `got`
unsigned
check(const Case &c, const uint8_t *got, uint64_t count, uint32_t drawn = instances) {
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
  for (uint32_t instance = 0; instance < drawn; instance++)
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
main() {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context));

  const D3D11_SO_DECLARATION_ENTRY entries[] = {{0, "WHERE", 0, 0, 3, 0}, {0, "ID", 0, 0, 4, 0}};
  const UINT strides[] = {stride};
  struct Shaders {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11HullShader> hs;
    ComPtr<ID3D11DomainShader> ds;
    ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11PixelShader> ps;
  };
  // a case's shaders, its geometry shader the one with stream output; `raster`: stream 0 drawn too
  auto make = [&](const Case &c, bool raster, Shaders &s) {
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
    auto vs = compile(hlsl, "vs", "vs", d), hs = compile(hlsl, "hs", "hs", d), ds = compile(hlsl, "ds", "ds", d),
         ps = compile(hlsl, "ps", "ps", d);
    // without a geometry shader the domain shader's output streams out
    auto gs = c.gs ? compile(hlsl, "gs", "gs", d) : ds;
    if (!vs || !hs || !ds || !gs || !ps)
      return false;
    return SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &s.vs)) &&
           SUCCEEDED(device->CreateHullShader(hs->GetBufferPointer(), hs->GetBufferSize(), nullptr, &s.hs)) &&
           SUCCEEDED(device->CreateDomainShader(ds->GetBufferPointer(), ds->GetBufferSize(), nullptr, &s.ds)) &&
           SUCCEEDED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &s.ps)) &&
           SUCCEEDED(device->CreateGeometryShaderWithStreamOutput(
               gs->GetBufferPointer(), gs->GetBufferSize(), entries, (UINT)std::size(entries), strides, 1,
               raster ? 0 : D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &s.gs
           ));
  };
  std::vector<Shaders> shaders(std::size(cases));
  for (size_t i = 0; i < std::size(cases); i++)
    if (!make(cases[i], false, shaders[i])) {
      printf("failed: %s: shaders\n", cases[i].name);
      return 1;
    }
  Shaders raster_shaders;
  if (!make(cases[0], true, raster_shaders)) {
    printf("failed: rasterized shaders\n");
    return 1;
  }
  // a vertex shader streaming out alone: the vertices DrawAuto draws
  auto count_code = compile(count_hlsl, "vs_count", "vs");
  const D3D11_SO_DECLARATION_ENTRY count_entry{0, "COUNT", 0, 0, 1, 0};
  const UINT count_stride = 4;
  ComPtr<ID3D11VertexShader> count_vs;
  ComPtr<ID3D11GeometryShader> count_so;
  if (!count_code)
    return 1;
  CHECK(device->CreateVertexShader(count_code->GetBufferPointer(), count_code->GetBufferSize(), nullptr, &count_vs));
  CHECK(device->CreateGeometryShaderWithStreamOutput(
      count_code->GetBufferPointer(), count_code->GetBufferSize(), &count_entry, 1, &count_stride, 1,
      D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &count_so
  ));

  // the factors, a constant buffer for each domain
  ComPtr<ID3D11Buffer> factors[3];
  for (uint32_t domain = 0; domain < 3; domain++) {
    std::vector<float> words(8 * patches);
    for (uint32_t p = 0; p < patches; p++) {
      auto f = patch_factors(Domain(domain), p);
      memcpy(words.data() + 8 * p, f.data(), 32);
    }
    D3D11_BUFFER_DESC desc{(UINT)(words.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER};
    D3D11_SUBRESOURCE_DATA data{words.data()};
    CHECK(device->CreateBuffer(&desc, &data, &factors[domain]));
  }

  std::vector<uint64_t> totals;
  for (auto &c : cases)
    totals.push_back(draw_primitives(c));
  const uint64_t first = totals[0], fits = first / 2 + 1, half = draw_primitives(cases[0], 1);
  // a buffer for each case (the first one's two draws), then the others', with room past what they write
  enum { Overflow = std::size(cases), Indirect, Indexed, IndexedIndirect, IndirectGeometry, Auto, Raster, RasterIndirect };
  std::vector<ComPtr<ID3D11Buffer>> outs;
  std::vector<uint64_t> bytes;
  auto region = [&](uint64_t size, uint64_t room = 256) {
    bytes.push_back(size);
    outs.push_back(buffer(device.Get(), (UINT)(size + room), D3D11_BIND_STREAM_OUTPUT, sentinel));
  };
  for (size_t i = 0; i < std::size(cases); i++)
    region(stride * corners_of(cases[i]) * totals[i] * (i ? 1 : 2));
  // room for `fits` primitives and less than one more
  region(stride * 3 * fits, 8);
  region(stride * 3 * first);
  region(stride * 3 * first);
  region(stride * 3 * first);
  region(stride * 3 * totals[4]);
  region(stride * 3 * half);
  region(stride * 3 * first);
  region(stride * 3 * first);
  for (auto &out : outs)
    if (!out) {
      printf("failed: stream output buffers\n");
      return 1;
    }
  auto counts = buffer(device.Get(), 4 * 3 * patches, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER);

  const D3D11_DRAW_INSTANCED_INDIRECT_ARGS arguments{3 * patches, instances, 0, 0};
  const D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS indexed_arguments{3 * patches, instances, 0, 0, 0};
  uint32_t argument_words[9];
  memcpy(argument_words, &arguments, sizeof(arguments));
  memcpy(argument_words + 4, &indexed_arguments, sizeof(indexed_arguments));
  D3D11_BUFFER_DESC arguments_desc{sizeof(argument_words), D3D11_USAGE_DEFAULT, 0, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS};
  D3D11_SUBRESOURCE_DATA arguments_data{argument_words};
  ComPtr<ID3D11Buffer> argument_buffer, indices;
  CHECK(device->CreateBuffer(&arguments_desc, &arguments_data, &argument_buffer));
  std::vector<uint32_t> index_words(3 * patches);
  for (uint32_t i = 0; i < index_words.size(); i++)
    index_words[i] = i;
  D3D11_BUFFER_DESC index_desc{(UINT)(index_words.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER};
  D3D11_SUBRESOURCE_DATA index_data{index_words.data()};
  CHECK(device->CreateBuffer(&index_desc, &index_data, &indices));

  D3D11_TEXTURE2D_DESC target_desc{2 * target_size, target_size, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET};
  ComPtr<ID3D11Texture2D> target, target_read;
  ComPtr<ID3D11RenderTargetView> rtv;
  CHECK(device->CreateTexture2D(&target_desc, nullptr, &target));
  CHECK(device->CreateRenderTargetView(target.Get(), nullptr, &rtv));
  target_desc.Usage = D3D11_USAGE_STAGING;
  target_desc.BindFlags = 0;
  target_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  CHECK(device->CreateTexture2D(&target_desc, nullptr, &target_read));
  D3D11_RASTERIZER_DESC raster_desc{D3D11_FILL_SOLID, D3D11_CULL_NONE};
  raster_desc.DepthClipEnable = TRUE;
  ComPtr<ID3D11RasterizerState> raster;
  CHECK(device->CreateRasterizerState(&raster_desc, &raster));
  D3D11_VIEWPORT viewport{0, 0, (float)target_size, (float)target_size, 0, 1};
  const UINT clear[4] = {};
  context->ClearRenderTargetView(rtv.Get(), reinterpret_cast<const float *>(clear));
  context->RSSetState(raster.Get());
  context->RSSetViewports(1, &viewport);

  auto query = [&](D3D11_QUERY type) {
    ComPtr<ID3D11Query> q;
    D3D11_QUERY_DESC desc{type};
    device->CreateQuery(&desc, &q);
    return q;
  };
  auto statistics = query(D3D11_QUERY_SO_STATISTICS_STREAM0), overflow_statistics = query(D3D11_QUERY_SO_STATISTICS_STREAM0),
       fitting = query(D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0), overflowing = query(D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0);
  if (!statistics || !overflow_statistics || !fitting || !overflowing) {
    printf("failed: queries\n");
    return 1;
  }

  auto bind = [&](const Shaders &s, const Case &c) {
    context->VSSetShader(s.vs.Get(), nullptr, 0);
    context->HSSetShader(s.hs.Get(), nullptr, 0);
    context->DSSetShader(s.ds.Get(), nullptr, 0);
    context->GSSetShader(s.gs.Get(), nullptr, 0);
    context->PSSetShader(nullptr, nullptr, 0);
    context->HSSetConstantBuffers(0, 1, factors[c.domain].GetAddressOf());
  };
  auto targets = [&](size_t r, UINT offset = 0) { context->SOSetTargets(1, outs[r].GetAddressOf(), &offset); };
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
  for (size_t i = 0; i < std::size(cases); i++) {
    step("stream output of %s", cases[i].name);
    bind(shaders[i], cases[i]);
    targets(i);
    // the first case's two draws, the second appending, counted
    if (i == 0) {
      context->Begin(statistics.Get());
      context->Begin(fitting.Get());
      context->DrawInstanced(3 * patches, instances, 0, 0);
      targets(i, ~0u);
      // the start only offsets attribute fetch. SV_InstanceID still starts at zero
      context->DrawInstanced(3 * patches, instances, 0, 5);
      context->End(fitting.Get());
      context->End(statistics.Get());
    } else {
      context->DrawInstanced(3 * patches, instances, 0, 0);
    }
  }
  bind(shaders[0], cases[0]);
  step("stream output past the buffer's end");
  targets(Overflow);
  context->Begin(overflow_statistics.Get());
  context->Begin(overflowing.Get());
  context->DrawInstanced(3 * patches, instances, 0, 0);
  context->End(overflowing.Get());
  context->End(overflow_statistics.Get());
  step("stream output of an indirect draw");
  targets(Indirect);
  context->DrawInstancedIndirect(argument_buffer.Get(), 0);
  step("stream output of an indexed draw");
  context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R32_UINT, 0);
  targets(Indexed);
  context->DrawIndexedInstanced(3 * patches, instances, 0, 0, 5);
  step("stream output of an indexed indirect draw");
  targets(IndexedIndirect);
  context->DrawIndexedInstancedIndirect(argument_buffer.Get(), 4 * sizeof(uint32_t));
  step("stream output of a geometry shader's indirect draw");
  bind(shaders[4], cases[4]);
  targets(IndirectGeometry);
  context->DrawInstancedIndirect(argument_buffer.Get(), 0);
  step("stream output of DrawAuto");
  // the vertices DrawAuto draws, one instance of every patch
  context->HSSetShader(nullptr, nullptr, 0);
  context->DSSetShader(nullptr, nullptr, 0);
  context->VSSetShader(count_vs.Get(), nullptr, 0);
  context->GSSetShader(count_so.Get(), nullptr, 0);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
  UINT zero = 0;
  context->SOSetTargets(1, counts.GetAddressOf(), &zero);
  context->Draw(3 * patches, 0);
  context->SOSetTargets(0, nullptr, nullptr);
  context->IASetVertexBuffers(0, 1, counts.GetAddressOf(), &count_stride, &zero);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
  bind(shaders[0], cases[0]);
  targets(Auto);
  context->DrawAuto();
  step("stream output of a rasterized stream");
  bind(raster_shaders, cases[0]);
  context->PSSetShader(raster_shaders.ps.Get(), nullptr, 0);
  context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
  targets(Raster);
  context->DrawInstanced(3 * patches, instances, 0, 0);
  viewport.TopLeftX = target_size;
  context->RSSetViewports(1, &viewport);
  targets(RasterIndirect);
  context->DrawInstancedIndirect(argument_buffer.Get(), 0);
  context->SOSetTargets(0, nullptr, nullptr);

  step("reading back");
  unsigned failures = 0;
  auto expect = [&](const char *what, uint64_t value, uint64_t want) {
    if (value != want && failures++ < 12)
      printf("%s: %#llx, want %#llx\n", what, (unsigned long long)value, (unsigned long long)want);
  };
  std::vector<std::vector<uint32_t>> got;
  for (auto &out : outs)
    got.push_back(read(device.Get(), context.Get(), out.Get()));
  auto at = [&](size_t r) { return reinterpret_cast<const uint8_t *>(got[r].data()); };
  auto past = [&](size_t r) { return got[r][bytes[r] / 4]; };
  for (size_t i = 0; i < std::size(cases); i++) {
    uint64_t draws = i ? 1 : 2, drawn = stride * corners_of(cases[i]) * totals[i];
    for (uint64_t d = 0; d < draws; d++)
      failures += check(cases[i], at(i) + d * drawn, totals[i]);
    expect("past the draws", past(i), sentinel);
  }
  // the same draw again writes the same, and so do its other forms
  auto first_bytes = stride * 3 * first;
  expect("the second draw as the first", memcmp(at(0), at(0) + first_bytes, first_bytes), 0);
  const std::pair<int, const char *> others[] = {
      {Indirect, "indirect"}, {Indexed, "indexed"}, {IndexedIndirect, "indexed indirect"},
      {Raster, "rasterized"}, {RasterIndirect, "rasterized indirect"}};
  for (auto [r, name] : others) {
    expect(name, memcmp(at(r), at(0), first_bytes), 0);
    expect(name, past(r), sentinel);
  }
  expect("geometry shader's indirect", memcmp(at(IndirectGeometry), at(4), stride * 3 * totals[4]), 0);
  expect("geometry shader's indirect", past(IndirectGeometry), sentinel);
  failures += check(cases[0], at(Auto), half, 1);
  expect("DrawAuto", past(Auto), sentinel);
  // the overflow: the first `fits` whole primitives, then nothing
  expect("overflow's primitives", memcmp(at(Overflow), at(0), stride * 3 * fits), 0);
  expect("past the overflow's primitives", past(Overflow), sentinel);
  D3D11_QUERY_DATA_SO_STATISTICS counted{}, overflow_counted{};
  BOOL fit = TRUE, overflowed = FALSE;
  auto get = [&](ID3D11Query *q, void *data, UINT size) {
    HRESULT hr;
    while ((hr = context->GetData(q, data, size, 0)) == S_FALSE)
      Sleep(1);
    return hr;
  };
  CHECK(get(statistics.Get(), &counted, sizeof(counted)));
  CHECK(get(overflow_statistics.Get(), &overflow_counted, sizeof(overflow_counted)));
  CHECK(get(fitting.Get(), &fit, sizeof(fit)));
  CHECK(get(overflowing.Get(), &overflowed, sizeof(overflowed)));
  expect("two draws' primitives written", counted.NumPrimitivesWritten, 2 * first);
  expect("two draws' primitives needed", counted.PrimitivesStorageNeeded, 2 * first);
  expect("overflow's primitives written", overflow_counted.NumPrimitivesWritten, fits);
  expect("overflow's primitives needed", overflow_counted.PrimitivesStorageNeeded, first);
  expect("two draws overflowed", fit, FALSE);
  expect("overflow overflowed", overflowed, TRUE);
  // the last patch of the last instance wins in each viewport, away from the triangle edge
  context->CopyResource(target_read.Get(), target.Get());
  D3D11_MAPPED_SUBRESOURCE mapped;
  CHECK(context->Map(target_read.Get(), 0, D3D11_MAP_READ, 0, &mapped));
  for (uint32_t y = 0; y < target_size; y++)
    for (uint32_t x = 0; x < target_size; x++) {
      int32_t side = int32_t(x + y + 1) - int32_t(target_size);
      if (side == 0 || side == -1 || side == 1)
        continue;
      auto row = reinterpret_cast<const uint32_t *>((const uint8_t *)mapped.pData + mapped.RowPitch * y);
      uint32_t want = side < 0 ? instances * patches : 0;
      expect("direct patch", row[x], want);
      expect("indirect patch", row[x + target_size], want);
    }
  context->Unmap(target_read.Get(), 0);
  if (failures) {
    printf("failed: %u wrong values\n", failures);
    return 1;
  }
  printf("passed: %llu triangles a draw, %llu points, %llu lines, %llu and %llu from geometry shaders\n",
         (unsigned long long)totals[0], (unsigned long long)totals[2], (unsigned long long)totals[3],
         (unsigned long long)totals[4], (unsigned long long)totals[5]);
  return 0;
}
