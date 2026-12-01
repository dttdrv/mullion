// the same Direct3D 11 and 12 cases on two implementations, for tests/compare/compare.py to set side by side: built for
// Windows it runs on Mullion in a Wine, built for macOS (x86_64) on D3DMetal through d3dmetal-native, loaded from the
// path --backend names. a case's line holds the HRESULT of each step, the values it asked for, a hash of each buffer
// it read back (the bytes go to --out), and its CPU and GPU time. no expectation lives here: what one implementation
// does is checked against the other, and against the laws a case names (a round trip returns its input)
#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <windows.h>
#endif
#include <d3d11_4.h>
#include <d3d12.h>
#ifdef _WIN32
#include <d3dcompiler.h>
#include <dxcapi.h>
#include "../dxbc_hash.hpp"
#endif

#ifndef WIDL_EXPLICIT_AGGREGATE_RETURNS
// D3DMetal returns aggregates through a pointer, as Windows does; Mullion's PE build agrees without the macro
#error "build with WIDL_EXPLICIT_AGGREGATE_RETURNS"
#endif

// the suite's references, which report through expect: here a verdict is all a case wants of them
inline bool
expect(bool ok, const char *, ...) {
  return ok;
}
#include "copy_formats.hpp"
#include "../clear_values.hpp"
#include "judge.hpp"
#include "sequences.hpp"

namespace {

using D3D12CreateDeviceFn = HRESULT (WINAPI *)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
using D3D11CreateDeviceFn = HRESULT (WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *,
                                               UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
using D3D12SerializeRootSignatureFn = HRESULT (WINAPI *)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
                                                         ID3DBlob **, ID3DBlob **);
D3D12CreateDeviceFn d3d12_create;
D3D11CreateDeviceFn d3d11_create;
D3D12SerializeRootSignatureFn d3d12_serialize;

template <typename T> struct Ref {
  T *p = nullptr;
  Ref() = default;
  Ref(const Ref &) = delete;
  Ref &operator=(const Ref &) = delete;
  ~Ref() {
    if (p)
      p->Release();
  }
  T *operator->() const { return p; }
  operator T *() const { return p; }
  T **put() { return &p; }
  void **out() { return reinterpret_cast<void **>(&p); }
};

uint64_t
fnv(const uint8_t *data, size_t size) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < size; i++)
    h = (h ^ data[i]) * 0x100000001b3ull;
  return h;
}

std::string out_dir, shader_dir;
FILE *results;

// the cases' HLSL, compiled once by Microsoft's compilers in the Windows build (--compile) and read by both sides from
// the directory --shaders names, so that both run the same bytes. each shader is kept as <name>.<front end>: dxil
// (DXC, SM 6.0), dxbc51 (d3dcompiler_47, SM 5.1, for Direct3D 12) and dxbc50 (SM 5.0, for Direct3D 11)
struct Shader {
  const char *name, *stage, *hlsl;
};

// 32 inputs that tell the operations' edge cases apart: signed zeros, infinities, quiet and signalling NaNs,
// denormals, the ends of float and half, halfway values, and integers past 2^24 and 2^31
const uint32_t alu_inputs[32] = {
    0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001,
    0x00000001, 0x807fffff, 0x7f7fffff, 0x3f000000, 0x3fc00000, 0x40200000, 0xc0200000, 0x4b800001,
    0x477fe000, 0x477ff000, 0x33800000, 0x387fc000, 0x4f000000, 0xcf000001, 0x4f800000, 0x3eaaaaab,
    0x40490fdb, 0xc0490fdb, 0x42c80000, 0x3dcccccd, 0x12345678, 0xffffffff, 0x00800000, 0x7fffffff};
constexpr uint32_t alu_ops = 32;
// what the ALU shader's words hold, in order, for the report to name a difference by operation and input
const char *const alu_names = "[\"round\",\"floor\",\"ceil\",\"trunc\",\"frac\",\"sqrt\",\"rsqrt\",\"rcp\",\"exp2\","
                              "\"log2\",\"sin\",\"cos\",\"min(x,1)\",\"max(x,-1)\",\"saturate\",\"mad(x,3,0.5)\","
                              "\"f32tof16\",\"f16tof32\",\"(int)x\",\"(uint)x\",\"firstbithigh\",\"firstbitlow\","
                              "\"countbits\",\"reversebits\",\"u/(i&7)\",\"u%(i&7)\",\"(float)(int)u\",\"(float)u\","
                              "\"(int)u>>i\",\"u<<i\",\"isnan\",\"isinf\"]";

std::string
alu_rows() {
  std::string rows = "[";
  for (uint32_t i = 0; i < 32; i++) {
    char text[16];
    snprintf(text, sizeof(text), "%s\"%08x\"", i ? "," : "", alu_inputs[i]);
    rows += text;
  }
  return rows + "]";
}
const Shader shaders[] = {
    {"alu", "cs", R"(
ByteAddressBuffer input : register(t0);
RWByteAddressBuffer output : register(u0);
[numthreads(32, 1, 1)]
void main(uint i : SV_DispatchThreadID) {
  uint u = input.Load(i * 4);
  float x = asfloat(u);
  uint r[32];
  r[0] = asuint(round(x));
  r[1] = asuint(floor(x));
  r[2] = asuint(ceil(x));
  r[3] = asuint(trunc(x));
  r[4] = asuint(frac(x));
  r[5] = asuint(sqrt(x));
  r[6] = asuint(rsqrt(x));
  r[7] = asuint(1.0 / x);
  r[8] = asuint(exp2(x));
  r[9] = asuint(log2(x));
  r[10] = asuint(sin(x));
  r[11] = asuint(cos(x));
  r[12] = asuint(min(x, 1.0));
  r[13] = asuint(max(x, -1.0));
  r[14] = asuint(saturate(x));
  r[15] = asuint(mad(x, 3.0, 0.5));
  r[16] = f32tof16(x);
  r[17] = asuint(f16tof32(u));
  r[18] = asuint((int)x);
  r[19] = (uint)x;
  r[20] = firstbithigh(u);
  r[21] = firstbitlow(u);
  r[22] = countbits(u);
  r[23] = reversebits(u);
  r[24] = u / (i & 7);
  r[25] = u % (i & 7);
  r[26] = asuint((float)(int)u);
  r[27] = asuint((float)u);
  r[28] = asuint((int)u >> i);
  r[29] = u << i;
  r[30] = isnan(x) ? 1 : 0;
  r[31] = isinf(x) ? 1 : 0;
  [unroll] for (uint k = 0; k < 32; k++)
    output.Store((i * 32 + k) * 4, r[k]);
}
)"},
    // two triangles that share the diagonal y = x of a 32 x 32 target, which runs through the centres of the pixels
    // with x + y = 31 (the top-left rule gives each to one of them), then a sliver whose left edge runs through the
    // centres of column 10; each pixel shows the attributes it interpolated, its primitive and where it was sampled
    {"raster_vs", "vs", R"(
struct V { float4 pos : SV_Position; float2 attr : ATTR; };
static const float2 positions[9] = {
  float2(-1, -1), float2(-1, 1), float2(1, 1),
  float2(-1, -1), float2(1, 1), float2(1, -1),
  float2(-0.34375, -1), float2(-0.34375, 1), float2(-0.3, 0)};
static const float2 attrs[9] = {
  float2(0, 0), float2(1, 0), float2(0, 1),
  float2(0, 0), float2(1, 0), float2(0, 1),
  float2(0.1, 0.2), float2(0.7, 0.3), float2(1.0 / 3.0, 2.0 / 3.0)};
V main(uint id : SV_VertexID) {
  V v;
  v.pos = float4(positions[id], 0.5, 1);
  v.attr = attrs[id];
  return v;
}
)"},
    {"raster_ps", "ps", R"(
struct V { float4 pos : SV_Position; float2 attr : ATTR; };
float4 main(V v, uint primitive : SV_PrimitiveID) : SV_Target {
  return float4(v.attr, primitive, frac(v.pos.x) + frac(v.pos.y) * 16);
}
)"},
};

// whether a texel read back, at (x, y) of its subresource, is one the specification allows: judge::Verdict
using Judge = std::function<uint8_t(const uint8_t *texel, uint32_t x, uint32_t y)>;

// one case's line: written as it goes, so a case that crashes still names its last step
struct Out {
  std::string name, fields;
  std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
  bool failed = false;

  void
  add(const std::string &key, const std::string &json) {
    fields += (fields.empty() ? "" : ",") + ("\"" + key + "\":" + json);
  }
  void
  value(const std::string &key, uint64_t v) {
    add(key, std::to_string(v));
  }
  // a step's HRESULT; a failed step ends the case where the caller says
  bool
  step(const char *what, HRESULT hr) {
    char text[16];
    snprintf(text, sizeof(text), "\"0x%08x\"", (unsigned)hr);
    add(std::string("hr.") + what, text);
    if (FAILED(hr))
      failed = true;
    return SUCCEEDED(hr);
  }
  // bytes read back, tightly packed (rows of row_bytes, no pitch): the hash goes in the line, the bytes beside it.
  // with a judge, each texel's verdict goes beside them too (.spec, a byte a texel), and the line counts them
  void
  blob(const std::string &key, const void *data, size_t size, uint32_t row_bytes, uint32_t rows, uint32_t texel,
       uint32_t format, const Judge &verdict = {}) {
    std::string verdicts;
    if (verdict)
      for (size_t at = 0; at + texel <= size; at += texel)
        verdicts += char(verdict((const uint8_t *)data + at, uint32_t(at % row_bytes / texel), uint32_t(at / row_bytes)));
    char text[256];
    snprintf(text, sizeof(text),
             "{\"fnv\":\"%016llx\",\"size\":%zu,\"row_bytes\":%u,\"rows\":%u,\"texel\":%u,\"format\":%u,\"judged\":%s,"
             "\"outside\":%zu,\"open\":%zu}",
             (unsigned long long)fnv((const uint8_t *)data, size), size, row_bytes, rows, texel, format,
             verdict ? "true" : "false", (size_t)std::count(verdicts.begin(), verdicts.end(), char(judge::outside)),
             (size_t)std::count(verdicts.begin(), verdicts.end(), char(judge::open)));
    add("blob." + key, text);
    auto keep = [&](const char *suffix, const void *bytes, size_t n) {
      if (FILE *f = fopen((out_dir + "/" + name + "." + key + suffix).c_str(), "wb")) {
        fwrite(bytes, 1, n, f);
        fclose(f);
      }
    };
    keep(".bin", data, size);
    if (verdict)
      keep(".spec", verdicts.data(), verdicts.size());
  }
  // a law the case checks on one implementation alone
  void
  law(const char *what, bool held) {
    add(std::string("law.") + what, held ? "true" : "false");
    if (!held)
      failed = true;
  }
  ~Out() {
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count();
    fprintf(results, "{\"case\":\"%s\",\"cpu_ns\":%lld,%s%s\"ok\":%s}\n", name.c_str(), (long long)ns,
            fields.c_str(), fields.empty() ? "" : ",", failed ? "false" : "true");
    fflush(results);
  }
};

std::string
load_shader(Out &out, const char *name, const char *front_end) {
  std::string code, path = shader_dir + "/" + name + "." + front_end;
  if (FILE *f = fopen(path.c_str(), "rb")) {
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)))
      code.append(chunk, n);
    fclose(f);
  }
  char text[24];
  snprintf(text, sizeof(text), "\"%016llx\"", (unsigned long long)fnv((const uint8_t *)code.data(), code.size()));
  out.add(std::string("shader.") + name + "." + front_end, code.empty() ? "null" : text);
  if (code.empty())
    out.step(("read shader " + path).c_str(), E_FAIL);
  return code;
}

// a D3D12 device with one direct queue, list and fence; each submission is timed on the GPU by two timestamps
struct D12 {
  Ref<ID3D12Device> device;
  Ref<ID3D12CommandQueue> queue;
  Ref<ID3D12CommandAllocator> allocator;
  Ref<ID3D12GraphicsCommandList> list;
  Ref<ID3D12Fence> fence;
  Ref<ID3D12QueryHeap> stamps;
  Ref<ID3D12Resource> stamp_readback;
  uint64_t fence_value = 0, frequency = 0;
  int submissions = 0;

  bool
  open(Out &out) {
    if (!out.step("D3D12CreateDevice", d3d12_create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), device.out())))
      return false;
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (!out.step("CreateCommandQueue", device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), queue.out())) ||
        !out.step("CreateCommandAllocator", device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                           __uuidof(ID3D12CommandAllocator), allocator.out())) ||
        !out.step("CreateCommandList",
                  device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                            __uuidof(ID3D12GraphicsCommandList), list.out())) ||
        !out.step("CreateFence", device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), fence.out())))
      return false;
    D3D12_QUERY_HEAP_DESC hd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2};
    if (!out.step("CreateQueryHeap", device->CreateQueryHeap(&hd, __uuidof(ID3D12QueryHeap), stamps.out())) ||
        !out.step("GetTimestampFrequency", queue->GetTimestampFrequency(&frequency)))
      return false;
    out.value("timestamp_frequency", frequency);
    stamp_readback.p = buffer(out, 16, D3D12_HEAP_TYPE_READBACK);
    list->EndQuery(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 0);
    return stamp_readback;
  }

  ID3D12Resource *
  buffer(Out &out, uint64_t size, D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES hp = {type};
    D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                              D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (type == D3D12_HEAP_TYPE_DEFAULT)
      rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES state = type == D3D12_HEAP_TYPE_UPLOAD     ? D3D12_RESOURCE_STATE_GENERIC_READ
                                  : type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST
                                                                     : D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource *res = nullptr;
    out.step("CreateCommittedResource(buffer)",
             device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, __uuidof(ID3D12Resource),
                                             (void **)&res));
    return res;
  }

  // closes, runs and waits for the list, and opens it again; the GPU time between the two timestamps is recorded
  bool
  submit(Out &out) {
    list->EndQuery(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 1);
    list->ResolveQueryData(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stamp_readback, 0);
    if (!out.step("Close", list->Close()))
      return false;
    ID3D12CommandList *lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    if (!out.step("Signal", queue->Signal(fence, ++fence_value)) ||
        !out.step("SetEventOnCompletion", fence->SetEventOnCompletion(fence_value, nullptr)))
      return false;
    uint64_t *t = nullptr;
    D3D12_RANGE all = {0, 16};
    if (out.step("Map(timestamps)", stamp_readback->Map(0, &all, (void **)&t))) {
      // two zeros are no measurement: an implementation that ignores timestamp queries leaves the buffer as made
      if (frequency && t[1] >= t[0] && t[1]) {
        out.value("gpu_ns." + std::to_string(submissions), (t[1] - t[0]) * 1000000000ull / frequency);
        out.value("gpu_ticks." + std::to_string(submissions), t[1] - t[0]);
      } else
        out.add("gpu_ns." + std::to_string(submissions), "null");
      D3D12_RANGE none = {};
      stamp_readback->Unmap(0, &none);
    }
    submissions++;
    if (!out.step("Reset(allocator)", allocator->Reset()) || !out.step("Reset(list)", list->Reset(allocator, nullptr)))
      return false;
    list->EndQuery(stamps, D3D12_QUERY_TYPE_TIMESTAMP, 0);
    return true;
  }

  void
  barrier(ID3D12Resource *res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    list->ResourceBarrier(1, &b);
  }

  void
  uav_barrier(ID3D12Resource *res) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    list->ResourceBarrier(1, &b);
  }

  // every subresource of a texture in COPY_SOURCE, read back into `blob.<key>.<subresource>`, rows packed
  bool
  read_texture(Out &out, ID3D12Resource *tex, const std::string &key, uint32_t texel_bytes,
               std::vector<std::vector<uint8_t>> *got = nullptr, const Judge &verdict = {}) {
    D3D12_RESOURCE_DESC rd = tex->GetDesc();
    uint32_t count = rd.MipLevels * (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : rd.DepthOrArraySize);
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(count);
    std::vector<UINT> rows(count);
    std::vector<UINT64> row_bytes(count);
    uint64_t total = 0;
    device->GetCopyableFootprints(&rd, 0, count, 0, fp.data(), rows.data(), row_bytes.data(), &total);
    out.value(key + ".footprint_total", total);
    Ref<ID3D12Resource> rb;
    rb.p = buffer(out, total, D3D12_HEAP_TYPE_READBACK);
    if (!rb)
      return false;
    for (uint32_t i = 0; i < count; i++) {
      D3D12_TEXTURE_COPY_LOCATION dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      dst.PlacedFootprint = fp[i];
      src.SubresourceIndex = i;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (!submit(out))
      return false;
    uint8_t *data = nullptr;
    D3D12_RANGE all = {0, (SIZE_T)total};
    if (!out.step("Map(readback)", rb->Map(0, &all, (void **)&data)))
      return false;
    for (uint32_t i = 0; i < count; i++) {
      std::vector<uint8_t> packed;
      uint32_t width = fp[i].Footprint.Width * texel_bytes, height = rows[i] * fp[i].Footprint.Depth;
      for (uint32_t r = 0; r < height; r++) {
        auto row = data + fp[i].Offset + (uint64_t)r * fp[i].Footprint.RowPitch;
        packed.insert(packed.end(), row, row + width);
      }
      out.blob(key + "." + std::to_string(i), packed.data(), packed.size(), width, height, texel_bytes, rd.Format, verdict);
      if (got)
        got->push_back(std::move(packed));
    }
    D3D12_RANGE none = {};
    rb->Unmap(0, &none);
    return true;
  }

  ID3D12Resource *
  texture(Out &out, DXGI_FORMAT format, uint32_t width, uint32_t height, uint16_t mips, D3D12_RESOURCE_FLAGS flags,
          D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear) {
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, mips, format, {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ID3D12Resource *res = nullptr;
    out.step("CreateCommittedResource(texture)",
             device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, clear, __uuidof(ID3D12Resource),
                                             (void **)&res));
    return res;
  }
};

// the D3D12 feature structs that take no input but a node index of 0, by id, with their sizes from the Windows SDK's
// d3d12.h (checked against the header where it has them)
struct Feature {
  D3D12_FEATURE id;
  uint32_t size;
};
const Feature plain_features[] = {
    {D3D12_FEATURE(0), 60},  {D3D12_FEATURE(1), 16},  {D3D12_FEATURE(6), 8},   {D3D12_FEATURE(8), 24},
    {D3D12_FEATURE(16), 20}, {D3D12_FEATURE(18), 8},  {D3D12_FEATURE(19), 4},  {D3D12_FEATURE(21), 20},
    {D3D12_FEATURE(22), 4},  {D3D12_FEATURE(23), 12}, {D3D12_FEATURE(24), 8},  {D3D12_FEATURE(25), 8},
    {D3D12_FEATURE(27), 12}, {D3D12_FEATURE(28), 8},  {D3D12_FEATURE(30), 20}, {D3D12_FEATURE(32), 8},
    {D3D12_FEATURE(36), 4},  {D3D12_FEATURE(37), 24}, {D3D12_FEATURE(39), 8},  {D3D12_FEATURE(40), 4},
    {D3D12_FEATURE(41), 12}, {D3D12_FEATURE(42), 24}, {D3D12_FEATURE(43), 12}, {D3D12_FEATURE(44), 8},
    {D3D12_FEATURE(45), 8},  {D3D12_FEATURE(46), 8},  {D3D12_FEATURE(47), 4},
};
static_assert(sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS) == 60 && sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS5) == 12 &&
              sizeof(D3D12_FEATURE_DATA_ARCHITECTURE1) == 20);
#ifdef _WIN32
static_assert(sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS9) == 24 && sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS13) == 24 &&
              sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS18) == 4);
#endif
// the last DXGI format the SDK names (DXGI_FORMAT_A4B4G4R4_UNORM), past the gap after DXGI_FORMAT_V408
const uint32_t last_format = 191;

void
d3d12_caps(Out &out) {
  Ref<ID3D12Device> device;
  if (!out.step("D3D12CreateDevice", d3d12_create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), device.out())))
    return;
  for (auto &f : plain_features) {
    uint32_t words[16] = {};
    std::string key = "feature." + std::to_string(f.id);
    HRESULT hr = device->CheckFeatureSupport(f.id, words, f.size);
    // an implementation that does not know a feature fails the query: an answer, not a failed step
    out.add(key + ".supported", SUCCEEDED(hr) ? "true" : "false");
    if (SUCCEEDED(hr))
      for (uint32_t i = 0; i < f.size / 4; i++)
        out.value(key + ".w" + std::to_string(i), words[i]);
  }
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_12_0,
                                D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL(0xc200)};
  D3D12_FEATURE_DATA_FEATURE_LEVELS fl = {5, levels};
  if (out.step("CheckFeatureSupport(FEATURE_LEVELS)", device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl))))
    out.value("max_feature_level", fl.MaxSupportedFeatureLevel);
  D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL(0x69)};
  // an implementation lowers the model it is asked for to the highest it has; one that does not know 6.9 says so
  while (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) && sm.HighestShaderModel > 0x60)
    sm.HighestShaderModel = D3D_SHADER_MODEL(sm.HighestShaderModel - 1);
  out.value("shader_model", sm.HighestShaderModel);
  D3D12_FEATURE_DATA_ROOT_SIGNATURE rs = {D3D_ROOT_SIGNATURE_VERSION(3)};
  while (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_ROOT_SIGNATURE, &rs, sizeof(rs))) && rs.HighestVersion > 1)
    rs.HighestVersion = D3D_ROOT_SIGNATURE_VERSION(rs.HighestVersion - 1);
  out.value("root_signature", rs.HighestVersion);
  for (uint32_t format = 1; format <= last_format; format++) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {DXGI_FORMAT(format)};
    HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs));
    std::string key = "format." + std::to_string(format);
    if (SUCCEEDED(hr)) {
      out.value(key + ".s1", fs.Support1);
      out.value(key + ".s2", fs.Support2);
    } else {
      out.value(key + ".s1", 0);
      out.value(key + ".s2", 0);
    }
    D3D12_FEATURE_DATA_FORMAT_INFO fi = {DXGI_FORMAT(format)};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &fi, sizeof(fi))))
      out.value(key + ".planes", fi.PlaneCount);
    uint32_t samples = 0;
    for (uint32_t count = 2; count <= 16; count *= 2) {
      D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS ms = {DXGI_FORMAT(format), count};
      if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &ms, sizeof(ms))) &&
          ms.NumQualityLevels)
        samples |= count;
    }
    out.value(key + ".samples", samples);
  }
}

const CopyFormat *
copy_format(DXGI_FORMAT id) {
  for (auto &f : copy_formats)
    if (f.id == id)
      return &f;
  return nullptr;
}

using Color = std::array<float, 4>;

// what clear_values.hpp allows a clear of a float color to store in a format, for the color each texel was cleared to
Judge
cleared(DXGI_FORMAT id, std::function<Color(uint32_t x, uint32_t y)> color) {
  const CopyFormat *f = copy_format(id);
  auto channels = f ? clear_values::channels(*f) : std::vector<clear_values::Channel>{};
  if (channels.empty())
    return {};
  auto kind = clear_values::kind(*f);
  return [=](const uint8_t *texel, uint32_t x, uint32_t y) {
    return uint8_t(clear_values::check(texel, kind, channels, color(x, y), x, y) ? judge::within : judge::outside);
  };
}

// ClearUnorderedAccessViewUint "copies the lower ni bits from each array element i to the corresponding channel"
// (Microsoft Learn, ID3D12GraphicsCommandList::ClearUnorderedAccessViewUint)
Judge
cleared_bits(DXGI_FORMAT id, std::function<std::array<uint32_t, 4>(uint32_t x, uint32_t y)> values) {
  const CopyFormat *f = copy_format(id);
  auto channels = f ? clear_values::channels(*f) : std::vector<clear_values::Channel>{};
  if (channels.empty())
    return {};
  return [=](const uint8_t *texel, uint32_t x, uint32_t y) {
    auto v = values(x, y);
    uint32_t at = 0;
    for (auto c : channels) {
      uint64_t stored = 0;
      for (uint32_t bit = 0; bit < c.bits; bit++, at++)
        stored |= uint64_t(texel[at / 8] >> (at % 8) & 1) << bit;
      if (stored != (v[c.component] & ((uint64_t(1) << c.bits) - 1)))
        return uint8_t(judge::outside);
    }
    return uint8_t(judge::within);
  };
}

// a render target cleared whole, then a rectangle of it to another color: values that round differently in each format
void
d3d12_clear_rtv(Out &out) {
  D12 g;
  if (!g.open(out))
    return;
  struct {
    DXGI_FORMAT format;
    uint32_t texel_bytes;
  } formats[] = {{DXGI_FORMAT_R8G8B8A8_UNORM, 4},     {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4},
                 {DXGI_FORMAT_B8G8R8A8_UNORM, 4},     {DXGI_FORMAT_R10G10B10A2_UNORM, 4},
                 {DXGI_FORMAT_R11G11B10_FLOAT, 4},    {DXGI_FORMAT_R16G16B16A16_FLOAT, 8},
                 {DXGI_FORMAT_R16G16B16A16_UNORM, 8}, {DXGI_FORMAT_R16G16B16A16_SNORM, 8},
                 {DXGI_FORMAT_R32G32B32A32_FLOAT, 16}, {DXGI_FORMAT_R8G8_SNORM, 2},
                 {DXGI_FORMAT_R32_UINT, 4},           {DXGI_FORMAT_R16_SINT, 2}};
  Ref<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  if (!out.step("CreateDescriptorHeap", g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), rtvs.out())))
    return;
  // values between representable ones, out of range, negative, NaN-free: each format rounds or clamps them its way
  const float first[4] = {0.25f, 0.5f, 0.7501f, 1.0f}, second[4] = {-0.3f, 1.7f, 0.0039215689f, 0.33333334f};
  for (auto &f : formats) {
    Ref<ID3D12Resource> tex;
    tex.p = g.texture(out, f.format, 37, 19, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET,
                      nullptr);
    if (!tex)
      return;
    auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateRenderTargetView(tex, nullptr, rtv);
    g.list->ClearRenderTargetView(rtv, first, 0, nullptr);
    D3D12_RECT rect = {5, 3, 30, 11};
    g.list->ClearRenderTargetView(rtv, second, 1, &rect);
    g.barrier(tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto color = [&](uint32_t x, uint32_t y) {
      bool inside = x >= uint32_t(rect.left) && x < uint32_t(rect.right) && y >= uint32_t(rect.top) && y < uint32_t(rect.bottom);
      const float *c = inside ? second : first;
      return Color{c[0], c[1], c[2], c[3]};
    };
    if (!g.read_texture(out, tex, "rtv" + std::to_string(f.format), f.texel_bytes, nullptr, cleared(f.format, color)))
      return;
  }
}

void
d3d12_clear_dsv(Out &out) {
  D12 g;
  if (!g.open(out))
    return;
  Ref<ID3D12DescriptorHeap> dsvs;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  if (!out.step("CreateDescriptorHeap", g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), dsvs.out())))
    return;
  struct {
    DXGI_FORMAT format;
    uint32_t texel_bytes;
  } formats[] = {{DXGI_FORMAT_D32_FLOAT, 4}, {DXGI_FORMAT_D16_UNORM, 2}};
  for (auto &f : formats) {
    Ref<ID3D12Resource> tex;
    tex.p = g.texture(out, f.format, 33, 17, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                      nullptr);
    if (!tex)
      return;
    auto dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateDepthStencilView(tex, nullptr, dsv);
    const float first = 0.123456789f, second = 0.875f;
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, first, 0, 0, nullptr);
    D3D12_RECT rect = {4, 2, 20, 9};
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, second, 0, 1, &rect);
    g.barrier(tex, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    // a depth value converts as a color of one channel does (D3D11.3 3.2.3.6)
    auto depth = [&](uint32_t x, uint32_t y) {
      bool inside = x >= uint32_t(rect.left) && x < uint32_t(rect.right) && y >= uint32_t(rect.top) && y < uint32_t(rect.bottom);
      return Color{inside ? second : first, 0, 0, 0};
    };
    if (!g.read_texture(out, tex, "dsv" + std::to_string(f.format), f.texel_bytes, nullptr, cleared(f.format, depth)))
      return;
  }
}

// bytes uploaded into every mip of a texture and read back: the round trip returns them unchanged
void
d3d12_copy_roundtrip(Out &out) {
  D12 g;
  if (!g.open(out))
    return;
  Ref<ID3D12Resource> tex;
  tex.p = g.texture(out, DXGI_FORMAT_R8G8B8A8_UINT, 61, 23, 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr);
  if (!tex)
    return;
  D3D12_RESOURCE_DESC rd = tex->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[4];
  UINT rows[4];
  UINT64 row_bytes[4], total = 0;
  g.device->GetCopyableFootprints(&rd, 0, 4, 0, fp, rows, row_bytes, &total);
  Ref<ID3D12Resource> up;
  up.p = g.buffer(out, total, D3D12_HEAP_TYPE_UPLOAD);
  if (!up)
    return;
  uint8_t *data = nullptr;
  if (!out.step("Map(upload)", up->Map(0, nullptr, (void **)&data)))
    return;
  std::vector<std::vector<uint8_t>> sent(4);
  uint32_t seed = 0x2545f491;
  for (int i = 0; i < 4; i++)
    for (uint32_t r = 0; r < rows[i]; r++)
      for (uint32_t b = 0; b < fp[i].Footprint.Width * 4; b++) {
        seed = seed * 1664525 + 1013904223;
        data[fp[i].Offset + r * fp[i].Footprint.RowPitch + b] = seed >> 24;
        sent[i].push_back(seed >> 24);
      }
  up->Unmap(0, nullptr);
  for (int i = 0; i < 4; i++) {
    D3D12_TEXTURE_COPY_LOCATION src = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, dst = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    src.PlacedFootprint = fp[i];
    dst.SubresourceIndex = i;
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  g.barrier(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
  std::vector<std::vector<uint8_t>> got;
  if (!g.read_texture(out, tex, "mip", 4, &got))
    return;
  out.law("roundtrip", got == sent);
}

void
d3d12_clear_uav(Out &out) {
  D12 g;
  if (!g.open(out))
    return;
  Ref<ID3D12DescriptorHeap> gpu_heap, cpu_heap;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  if (!out.step("CreateDescriptorHeap(shader visible)",
                g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), gpu_heap.out())))
    return;
  hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
  if (!out.step("CreateDescriptorHeap", g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), cpu_heap.out())))
    return;
  struct {
    DXGI_FORMAT format;
    uint32_t texel_bytes;
    bool uint;
  } formats[] = {{DXGI_FORMAT_R32_UINT, 4, true}, {DXGI_FORMAT_R8G8B8A8_UINT, 4, true}, {DXGI_FORMAT_R16G16_SINT, 4, true},
                 {DXGI_FORMAT_R32_FLOAT, 4, false}, {DXGI_FORMAT_R8G8B8A8_UNORM, 4, false}, {DXGI_FORMAT_R16G16B16A16_FLOAT, 8, false}};
  ID3D12DescriptorHeap *heaps[] = {gpu_heap};
  // values past each format's range: the clear converts them as a store from a shader would
  const UINT u[4] = {0x12345678, 300, 0x8001, 7};
  const float f[4] = {0.3f, -2.0f, 65504.5f, 1.0f / 3.0f};
  for (auto &fm : formats) {
    Ref<ID3D12Resource> tex;
    tex.p = g.texture(out, fm.format, 29, 13, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    if (!tex)
      return;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {fm.format, D3D12_UAV_DIMENSION_TEXTURE2D};
    g.device->CreateUnorderedAccessView(tex, nullptr, &ud, cpu_heap->GetCPUDescriptorHandleForHeapStart());
    g.device->CreateUnorderedAccessView(tex, nullptr, &ud, gpu_heap->GetCPUDescriptorHandleForHeapStart());
    g.list->SetDescriptorHeaps(1, heaps);
    D3D12_RECT rect = {3, 2, 17, 9};
    if (fm.uint) {
      const UINT zero[4] = {0xdeadbeef, 0xdeadbeef, 0xdeadbeef, 0xdeadbeef};
      g.list->ClearUnorderedAccessViewUint(gpu_heap->GetGPUDescriptorHandleForHeapStart(),
                                           cpu_heap->GetCPUDescriptorHandleForHeapStart(), tex, zero, 0, nullptr);
      g.uav_barrier(tex);
      g.list->ClearUnorderedAccessViewUint(gpu_heap->GetGPUDescriptorHandleForHeapStart(),
                                           cpu_heap->GetCPUDescriptorHandleForHeapStart(), tex, u, 1, &rect);
    } else {
      const float zero[4] = {0.75f, 0.75f, 0.75f, 0.75f};
      g.list->ClearUnorderedAccessViewFloat(gpu_heap->GetGPUDescriptorHandleForHeapStart(),
                                            cpu_heap->GetCPUDescriptorHandleForHeapStart(), tex, zero, 0, nullptr);
      g.uav_barrier(tex);
      g.list->ClearUnorderedAccessViewFloat(gpu_heap->GetGPUDescriptorHandleForHeapStart(),
                                            cpu_heap->GetCPUDescriptorHandleForHeapStart(), tex, f, 1, &rect);
    }
    g.barrier(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto inside = [&](uint32_t x, uint32_t y) {
      return x >= uint32_t(rect.left) && x < uint32_t(rect.right) && y >= uint32_t(rect.top) && y < uint32_t(rect.bottom);
    };
    Judge verdict = fm.uint ? cleared_bits(fm.format, [&](uint32_t x, uint32_t y) {
      return inside(x, y) ? std::array<uint32_t, 4>{u[0], u[1], u[2], u[3]} : std::array<uint32_t, 4>{0xdeadbeef, 0xdeadbeef, 0xdeadbeef, 0xdeadbeef};
    })
                            : cleared(fm.format, [&](uint32_t x, uint32_t y) {
                                return inside(x, y) ? Color{f[0], f[1], f[2], f[3]} : Color{0.75f, 0.75f, 0.75f, 0.75f};
                              });
    if (!g.read_texture(out, tex, "uav" + std::to_string(fm.format), fm.texel_bytes, nullptr, verdict))
      return;
  }
}

// every format a clear can write, each implementation's own, tried with every value clear_values.hpp tries (and for
// ClearUnorderedAccessViewUint, words whose low bits each channel width tells apart): texel x of a one-row texture is
// cleared, through a rectangle of its own, to the x-th rotation of the values across the four channels, after the
// whole texture was cleared to a seed none of them is, so a rectangle that clears nothing shows. a format one
// implementation does not offer for the clear is a capability, recorded as `supported.<format>`
enum class Clear { rtv, uav_float, uav_uint };

void
d3d12_clear_values(Out &out, Clear how) {
  D12 g;
  if (!g.open(out))
    return;
  Ref<ID3D12DescriptorHeap> gpu_heap, cpu_heap;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {how == Clear::rtv ? D3D12_DESCRIPTOR_HEAP_TYPE_RTV : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
  if (!out.step("CreateDescriptorHeap", g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), cpu_heap.out())))
    return;
  if (how != Clear::rtv) {
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (!out.step("CreateDescriptorHeap(shader visible)",
                  g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), gpu_heap.out())))
      return;
  }
  const std::vector<uint32_t> words = {0,          1,          0x7f,       0x80,       0xff,       0x100,      0x3ff,
                                       0x400,      0x7fff,     0x8000,     0xffff,     0x10000,    0x7c00,     0xfc00,
                                       0x7e01,     0x3f800000, 0x7fc00001, 0x00000001, 0x12345678, 0x7fffffff, 0x80000000,
                                       0xfffffffe, 0xffffffff};
  const float float_seed = 0.625f;
  const uint32_t word_seed = 0xa5a5a5a5;
  for (auto &format : copy_formats) {
    auto kind = clear_values::kind(format);
    if (format.depth || format.unit != 1 || strstr(format.name, "TYPELESS") || strchr(format.family, 'X') ||
        (how != Clear::uav_uint && !(kind.snorm || kind.unorm || kind.floating)))
      continue;
    auto channels = clear_values::channels(format);
    if (channels.empty())
      continue;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {format.id};
    auto wanted = how == Clear::rtv ? D3D12_FORMAT_SUPPORT1_RENDER_TARGET : D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
    bool supported = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
                     (fs.Support1 & wanted);
    std::string key = std::string(how == Clear::rtv ? "rtv" : "uav") + std::to_string(format.id);
    out.add("supported." + key, supported ? "true" : "false");
    if (!supported)
      continue;
    auto values = clear_values::values(kind, channels);
    const uint32_t width = uint32_t(how == Clear::uav_uint ? words.size() : values.size());
    auto color = [&](uint32_t x, uint32_t) {
      Color c;
      for (uint32_t i = 0; i < 4; i++)
        c[i] = values[(x + i) % values.size()];
      return c;
    };
    auto word = [&](uint32_t x, uint32_t) {
      std::array<uint32_t, 4> w;
      for (uint32_t i = 0; i < 4; i++)
        w[i] = words[(x + 5 * i) % words.size()];
      return w;
    };
    Ref<ID3D12Resource> tex;
    tex.p = g.texture(out, format.id, width, 1, 1,
                      how == Clear::rtv ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                      how == Clear::rtv ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    if (!tex)
      return;
    auto cpu = cpu_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = {};
    if (how == Clear::rtv)
      g.device->CreateRenderTargetView(tex, nullptr, cpu);
    else {
      D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {format.id, D3D12_UAV_DIMENSION_TEXTURE2D};
      g.device->CreateUnorderedAccessView(tex, nullptr, &ud, cpu);
      g.device->CreateUnorderedAccessView(tex, nullptr, &ud, gpu_heap->GetCPUDescriptorHandleForHeapStart());
      gpu = gpu_heap->GetGPUDescriptorHandleForHeapStart();
      ID3D12DescriptorHeap *heaps[] = {gpu_heap};
      g.list->SetDescriptorHeaps(1, heaps);
    }
    const float seed4[4] = {float_seed, float_seed, float_seed, float_seed};
    const UINT word_seed4[4] = {word_seed, word_seed, word_seed, word_seed};
    if (how == Clear::rtv)
      g.list->ClearRenderTargetView(cpu, seed4, 0, nullptr);
    else if (how == Clear::uav_float)
      g.list->ClearUnorderedAccessViewFloat(gpu, cpu, tex, seed4, 0, nullptr);
    else
      g.list->ClearUnorderedAccessViewUint(gpu, cpu, tex, word_seed4, 0, nullptr);
    if (how != Clear::rtv)
      g.uav_barrier(tex);
    for (uint32_t x = 0; x < width; x++) {
      D3D12_RECT rect = {LONG(x), 0, LONG(x + 1), 1};
      if (how == Clear::rtv)
        g.list->ClearRenderTargetView(cpu, color(x, 0).data(), 1, &rect);
      else if (how == Clear::uav_float)
        g.list->ClearUnorderedAccessViewFloat(gpu, cpu, tex, color(x, 0).data(), 1, &rect);
      else
        g.list->ClearUnorderedAccessViewUint(gpu, cpu, tex, word(x, 0).data(), 1, &rect);
    }
    g.barrier(tex, how == Clear::rtv ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
              D3D12_RESOURCE_STATE_COPY_SOURCE);
    Judge verdict = how == Clear::uav_uint ? cleared_bits(format.id, word) : cleared(format.id, color);
    // each texel's input, for the report to name a difference by it, quoted: JSON has no inf or nan
    std::string columns = "[";
    for (uint32_t x = 0; x < width; x++) {
      char text[96];
      if (how == Clear::uav_uint) {
        auto w = word(x, 0);
        snprintf(text, sizeof(text), "%s\"%x,%x,%x,%x\"", x ? "," : "", w[0], w[1], w[2], w[3]);
      } else {
        auto c = color(x, 0);
        snprintf(text, sizeof(text), "%s\"%.9g,%.9g,%.9g,%.9g\"", x ? "," : "", c[0], c[1], c[2], c[3]);
      }
      columns += text;
    }
    out.add("columns." + key + ".0", columns + "]");
    out.add("rows." + key + ".0", "[\"\"]");
    if (!g.read_texture(out, tex, key, format.bytes, nullptr, verdict))
      return;
  }
}

// sequences.hpp's random copies and clears, 12 sequences of 48 operations, each on resources of its own: every
// buffer's and subresource's words read back at the end, each judged by the model of what the sequence leaves
void
d3d12_sequences(Out &out) {
  D12 g;
  if (!g.open(out))
    return;
  using namespace sequences;
  for (uint32_t k = 0; k < 12; k++) {
    Random r{0x9e3779b97f4a7c15ull * (k + 1)};
    Model model(r);
    auto ops = generate(r, 48);
    std::string text = "[";
    for (auto &o : ops)
      text += (text.size() > 1 ? ",\"" : "\"") + o.text() + "\"";
    out.add("ops.s" + std::to_string(k), text + "]");

    std::vector<Ref<ID3D12Resource>> buf(buffers), tex(textures);
    std::vector<D3D12_RESOURCE_STATES> state(buffers + textures, D3D12_RESOURCE_STATE_COMMON);
    for (auto &b : buf)
      if (!(b.p = g.buffer(out, buffer_bytes, D3D12_HEAP_TYPE_DEFAULT)))
        return;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, layers, mips, DXGI_FORMAT_R32_UINT,
                              {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    for (auto &t : tex)
      if (!out.step("CreateCommittedResource(array)",
                    g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                      __uuidof(ID3D12Resource), t.out())))
        return;
    auto resource = [&](bool is_texture, uint32_t i) -> ID3D12Resource * { return is_texture ? tex[i].p : buf[i].p; };
    // the subresources' footprints, one texture's after another's, then the buffers: the layout of the upload and
    // of the read-back buffer alike
    const uint32_t subs = mips * layers;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(subs);
    uint64_t texture_bytes = 0;
    g.device->GetCopyableFootprints(&td, 0, subs, 0, fp.data(), nullptr, nullptr, &texture_bytes);
    texture_bytes = (texture_bytes + placement_alignment - 1) / placement_alignment * placement_alignment;
    const uint64_t total = texture_bytes * textures + uint64_t(buffer_bytes) * buffers;
    Ref<ID3D12Resource> up, back;
    up.p = g.buffer(out, total, D3D12_HEAP_TYPE_UPLOAD);
    back.p = g.buffer(out, total, D3D12_HEAP_TYPE_READBACK);
    uint8_t *data = nullptr;
    if (!up || !back || !out.step("Map(upload)", up->Map(0, nullptr, (void **)&data)))
      return;
    for (uint32_t t = 0; t < textures; t++)
      for (uint32_t sub = 0; sub < subs; sub++)
        for (uint32_t y = 0; y < extent(sub % mips); y++)
          memcpy(data + t * texture_bytes + fp[sub].Offset + y * fp[sub].Footprint.RowPitch,
                 &model.texture[t][sub][y * extent(sub % mips)], extent(sub % mips) * 4);
    for (uint32_t b = 0; b < buffers; b++)
      memcpy(data + textures * texture_bytes + uint64_t(b) * buffer_bytes, model.buffer[b].data(), buffer_bytes);
    up->Unmap(0, nullptr);

    // each list its own allocator, alive until the queue is done with all of them (a deque: a Ref does not move)
    std::deque<Ref<ID3D12CommandAllocator>> allocators;
    std::deque<Ref<ID3D12GraphicsCommandList>> lists;
    auto open_list = [&]() {
      allocators.emplace_back();
      lists.emplace_back();
      return out.step("CreateCommandAllocator", g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                                  __uuidof(ID3D12CommandAllocator),
                                                                                  allocators.back().out())) &&
             out.step("CreateCommandList",
                      g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators.back(), nullptr,
                                                  __uuidof(ID3D12GraphicsCommandList), lists.back().out()));
    };
    auto want = [&](bool is_texture, uint32_t i, D3D12_RESOURCE_STATES to) {
      auto &from = state[is_texture ? buffers + i : i];
      if (from == to)
        return;
      D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
      b.Transition = {resource(is_texture, i), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
      lists.back()->ResourceBarrier(1, &b);
      from = to;
    };
    // a list ends with every resource back in COMMON, where the next list finds it
    auto close_list = [&]() {
      for (uint32_t i = 0; i < buffers + textures; i++)
        want(i >= buffers, i >= buffers ? i - buffers : i, D3D12_RESOURCE_STATE_COMMON);
      if (!out.step("Close", lists.back()->Close()))
        return false;
      ID3D12CommandList *l[] = {lists.back()};
      g.queue->ExecuteCommandLists(1, l);
      return true;
    };
    auto placed = [&](ID3D12Resource *b, uint64_t offset, uint32_t w, uint32_t h) {
      D3D12_TEXTURE_COPY_LOCATION loc = {b, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      loc.PlacedFootprint = {offset, {DXGI_FORMAT_R32_UINT, w, h, 1, Model::row_pitch(w)}};
      return loc;
    };
    auto sub_of = [&](ID3D12Resource *t, uint32_t sub) {
      D3D12_TEXTURE_COPY_LOCATION loc = {t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      loc.SubresourceIndex = sub;
      return loc;
    };
    if (!open_list())
      return;
    for (uint32_t t = 0; t < textures; t++) {
      want(true, t, D3D12_RESOURCE_STATE_COPY_DEST);
      for (uint32_t sub = 0; sub < subs; sub++) {
        D3D12_TEXTURE_COPY_LOCATION src = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, dst = sub_of(tex[t], sub);
        src.PlacedFootprint = fp[sub];
        src.PlacedFootprint.Offset += t * texture_bytes;
        lists.back()->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      }
    }
    for (uint32_t b = 0; b < buffers; b++) {
      want(false, b, D3D12_RESOURCE_STATE_COPY_DEST);
      lists.back()->CopyBufferRegion(buf[b], 0, up, textures * texture_bytes + uint64_t(b) * buffer_bytes, buffer_bytes);
    }

    Ref<ID3D12DescriptorHeap> gpu_heap, cpu_heap;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, uint32_t(ops.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (!out.step("CreateDescriptorHeap(shader visible)", g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), gpu_heap.out())))
      return;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (!out.step("CreateDescriptorHeap", g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), cpu_heap.out())))
      return;
    const uint32_t increment = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    uint32_t slot = 0;
    for (auto &o : ops) {
      model.apply(o);
      auto &list = lists.back();
      switch (o.kind) {
      case copy_buffer:
        want(false, o.src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        want(false, o.dst, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buf[o.dst], o.dst_offset, buf[o.src], o.src_offset, o.size);
        break;
      case upload: {
        want(false, o.src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        want(true, o.dst, D3D12_RESOURCE_STATE_COPY_DEST);
        auto src = placed(buf[o.src], o.src_offset, o.w, o.h), dst = sub_of(tex[o.dst], o.dst_sub);
        list->CopyTextureRegion(&dst, o.x, o.y, 0, &src, nullptr);
        break;
      }
      case copy_texture: {
        // a texture both read and written in one copy is in both states at once: its two subresources apart
        if (o.src == o.dst) {
          want(true, o.src, D3D12_RESOURCE_STATE_COMMON);
          D3D12_RESOURCE_BARRIER b[2] = {{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION}, {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION}};
          b[0].Transition = {tex[o.src], o.src_sub, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
          b[1].Transition = {tex[o.dst], o.dst_sub, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
          list->ResourceBarrier(2, b);
          auto src = sub_of(tex[o.src], o.src_sub), dst = sub_of(tex[o.dst], o.dst_sub);
          D3D12_BOX box = {o.sx, o.sy, 0, o.sx + o.w, o.sy + o.h, 1};
          list->CopyTextureRegion(&dst, o.x, o.y, 0, &src, &box);
          std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
          std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
          list->ResourceBarrier(2, b);
          break;
        }
        want(true, o.src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        want(true, o.dst, D3D12_RESOURCE_STATE_COPY_DEST);
        auto src = sub_of(tex[o.src], o.src_sub), dst = sub_of(tex[o.dst], o.dst_sub);
        D3D12_BOX box = {o.sx, o.sy, 0, o.sx + o.w, o.sy + o.h, 1};
        list->CopyTextureRegion(&dst, o.x, o.y, 0, &src, &box);
        break;
      }
      case download: {
        want(true, o.src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        want(false, o.dst, D3D12_RESOURCE_STATE_COPY_DEST);
        auto src = sub_of(tex[o.src], o.src_sub), dst = placed(buf[o.dst], o.dst_offset, o.w, o.h);
        D3D12_BOX box = {o.sx, o.sy, 0, o.sx + o.w, o.sy + o.h, 1};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        break;
      }
      case clear_texture:
      case clear_buffer: {
        bool is_texture = o.kind == clear_texture;
        want(is_texture, o.dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {DXGI_FORMAT_R32_UINT};
        if (is_texture) {
          ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
          ud.Texture2DArray = {o.dst_sub % mips, o.dst_sub / mips, 1, 0};
        } else {
          ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
          ud.Buffer.FirstElement = o.dst_offset / 4;
          ud.Buffer.NumElements = uint32_t(o.size / 4);
        }
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = cpu_heap->GetCPUDescriptorHandleForHeapStart(),
                                    visible = gpu_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = gpu_heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += slot * increment;
        visible.ptr += slot * increment;
        gpu.ptr += slot * increment;
        slot++;
        ID3D12Resource *target = resource(is_texture, o.dst);
        g.device->CreateUnorderedAccessView(target, nullptr, &ud, cpu);
        g.device->CreateUnorderedAccessView(target, nullptr, &ud, visible);
        ID3D12DescriptorHeap *heaps[] = {gpu_heap};
        list->SetDescriptorHeaps(1, heaps);
        const UINT values[4] = {o.value, o.value, o.value, o.value};
        D3D12_RECT rect = {LONG(o.x), LONG(o.y), LONG(o.x + o.w), LONG(o.y + o.h)};
        list->ClearUnorderedAccessViewUint(gpu, cpu, target, values, is_texture ? 1 : 0, is_texture ? &rect : nullptr);
        D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_UAV};
        b.UAV.pResource = target;
        list->ResourceBarrier(1, &b);
        break;
      }
      case end_list:
        if (!close_list() || !open_list())
          return;
        break;
      }
    }
    for (uint32_t t = 0; t < textures; t++) {
      want(true, t, D3D12_RESOURCE_STATE_COPY_SOURCE);
      for (uint32_t sub = 0; sub < subs; sub++) {
        D3D12_TEXTURE_COPY_LOCATION dst = {back, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = sub_of(tex[t], sub);
        dst.PlacedFootprint = fp[sub];
        dst.PlacedFootprint.Offset += t * texture_bytes;
        lists.back()->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      }
    }
    for (uint32_t b = 0; b < buffers; b++) {
      want(false, b, D3D12_RESOURCE_STATE_COPY_SOURCE);
      lists.back()->CopyBufferRegion(back, textures * texture_bytes + uint64_t(b) * buffer_bytes, buf[b], 0, buffer_bytes);
    }
    if (!close_list() || !out.step("Signal", g.queue->Signal(g.fence, ++g.fence_value)) ||
        !out.step("SetEventOnCompletion", g.fence->SetEventOnCompletion(g.fence_value, nullptr)) ||
        !out.step("Map(readback)", back->Map(0, nullptr, (void **)&data)))
      return;
    std::string name = "s" + std::to_string(k);
    for (uint32_t t = 0; t < textures; t++)
      for (uint32_t sub = 0; sub < subs; sub++) {
        uint32_t e = extent(sub % mips);
        std::vector<uint8_t> packed;
        for (uint32_t y = 0; y < e; y++) {
          auto row = data + t * texture_bytes + fp[sub].Offset + y * fp[sub].Footprint.RowPitch;
          packed.insert(packed.end(), row, row + e * 4);
        }
        out.blob(name + ".t" + std::to_string(t) + "." + std::to_string(sub), packed.data(), packed.size(), e * 4, e, 4,
                 DXGI_FORMAT_R32_UINT, [&, t, sub](const uint8_t *texel, uint32_t x, uint32_t y) {
                   uint32_t word;
                   memcpy(&word, texel, 4);
                   return uint8_t(model.unknown(t, sub, x, y)          ? judge::open
                                  : word == model.texel(t, sub, x, y) ? judge::within
                                                                      : judge::outside);
                 });
      }
    for (uint32_t b = 0; b < buffers; b++)
      out.blob(name + ".b" + std::to_string(b), data + textures * texture_bytes + uint64_t(b) * buffer_bytes, buffer_bytes,
               4096, buffer_bytes / 4096, 4, DXGI_FORMAT_R32_UINT, [&, b](const uint8_t *texel, uint32_t x, uint32_t y) {
                 uint64_t at = uint64_t(y) * 4096 + x * 4;
                 auto &u = model.buffer_unknown[b];
                 return uint8_t(u[at] || u[at + 1] || u[at + 2] || u[at + 3]                ? judge::open
                                : !memcmp(texel, &model.buffer[b][at], 4) ? judge::within
                                                                           : judge::outside);
               });
    D3D12_RANGE none = {};
    back->Unmap(0, &none);
  }
}

// the ALU shader's words: 32 operations on each of 32 inputs, every word seeded with a value no operation gives here
constexpr uint32_t alu_seed = 0xdeadbeef;

// operation x of input y, in thread y
Judge
alu_verdict(bool dxil) {
  return [dxil](const uint8_t *texel, uint32_t x, uint32_t y) {
    uint32_t word;
    memcpy(&word, texel, 4);
    return uint8_t(judge::alu(x, alu_inputs[y], y, word, dxil));
  };
}

void
d3d12_alu(Out &out, const char *front_end) {
  D12 g;
  if (!g.open(out))
    return;
  std::string code = load_shader(out, "alu", front_end);
  if (code.empty())
    return;
  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  D3D12_ROOT_SIGNATURE_DESC rsd = {2, params};
  Ref<ID3DBlob> blob, errors;
  Ref<ID3D12RootSignature> rs;
  Ref<ID3D12PipelineState> pso;
  if (!out.step("D3D12SerializeRootSignature", d3d12_serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put())) ||
      !out.step("CreateRootSignature", g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                                     __uuidof(ID3D12RootSignature), rs.out())))
    return;
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {rs, {code.data(), code.size()}};
  if (!out.step("CreateComputePipelineState",
                g.device->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), pso.out())))
    return;
  const uint64_t in_size = sizeof(alu_inputs), out_size = 32 * alu_ops * 4;
  Ref<ID3D12Resource> input, seed, output, readback;
  input.p = g.buffer(out, in_size, D3D12_HEAP_TYPE_UPLOAD);
  seed.p = g.buffer(out, out_size, D3D12_HEAP_TYPE_UPLOAD);
  output.p = g.buffer(out, out_size, D3D12_HEAP_TYPE_DEFAULT);
  readback.p = g.buffer(out, out_size, D3D12_HEAP_TYPE_READBACK);
  void *data = nullptr;
  if (!input || !seed || !output || !readback || !out.step("Map(input)", input->Map(0, nullptr, &data)))
    return;
  memcpy(data, alu_inputs, in_size);
  input->Unmap(0, nullptr);
  if (!out.step("Map(seed)", seed->Map(0, nullptr, &data)))
    return;
  std::vector<uint32_t> words(out_size / 4, alu_seed);
  memcpy(data, words.data(), out_size);
  seed->Unmap(0, nullptr);
  g.list->CopyBufferRegion(output, 0, seed, 0, out_size);
  g.barrier(output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  g.list->SetComputeRootSignature(rs);
  g.list->SetPipelineState(pso);
  g.list->SetComputeRootShaderResourceView(0, input->GetGPUVirtualAddress());
  g.list->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
  g.list->Dispatch(1, 1, 1);
  g.barrier(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  g.list->CopyBufferRegion(readback, 0, output, 0, out_size);
  if (!g.submit(out))
    return;
  D3D12_RANGE all = {0, (SIZE_T)out_size};
  if (!out.step("Map(readback)", readback->Map(0, &all, &data)))
    return;
  // a row per input, a texel per operation: a difference reads as (operation, input)
  out.blob("words", data, out_size, alu_ops * 4, 32, 4, DXGI_FORMAT_R32_UINT, alu_verdict(!strcmp(front_end, "dxil")));
  out.add("columns.words", alu_names);
  out.add("rows.words", alu_rows());
  D3D12_RANGE none = {};
  readback->Unmap(0, &none);
}

void
d3d12_raster(Out &out, const char *front_end) {
  D12 g;
  if (!g.open(out))
    return;
  std::string vs = load_shader(out, "raster_vs", front_end), ps = load_shader(out, "raster_ps", front_end);
  if (vs.empty() || ps.empty())
    return;
  D3D12_ROOT_SIGNATURE_DESC rsd = {};
  Ref<ID3DBlob> blob, errors;
  Ref<ID3D12RootSignature> rs;
  Ref<ID3D12PipelineState> pso;
  if (!out.step("D3D12SerializeRootSignature", d3d12_serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put())) ||
      !out.step("CreateRootSignature", g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                                     __uuidof(ID3D12RootSignature), rs.out())))
    return;
  const DXGI_FORMAT format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = rs;
  pd.VS = {vs.data(), vs.size()};
  pd.PS = {ps.data(), ps.size()};
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = UINT_MAX;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.RasterizerState.DepthClipEnable = TRUE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1;
  pd.RTVFormats[0] = format;
  pd.SampleDesc = {1, 0};
  if (!out.step("CreateGraphicsPipelineState",
                g.device->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), pso.out())))
    return;
  Ref<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  if (!out.step("CreateDescriptorHeap", g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), rtvs.out())))
    return;
  Ref<ID3D12Resource> tex;
  tex.p = g.texture(out, format, 32, 32, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    nullptr);
  if (!tex)
    return;
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  g.device->CreateRenderTargetView(tex, nullptr, rtv);
  // a value no pixel the triangles cover can hold
  const float seed[4] = {-1, -1, -1, -1};
  g.list->ClearRenderTargetView(rtv, seed, 0, nullptr);
  g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  D3D12_VIEWPORT viewport = {0, 0, 32, 32, 0, 1};
  D3D12_RECT scissor = {0, 0, 32, 32};
  g.list->RSSetViewports(1, &viewport);
  g.list->RSSetScissorRects(1, &scissor);
  g.list->SetGraphicsRootSignature(rs);
  g.list->SetPipelineState(pso);
  g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  g.list->DrawInstanced(9, 1, 0, 0);
  g.barrier(tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  std::vector<std::vector<uint8_t>> got;
  if (!g.read_texture(out, tex, "target", 16, &got))
    return;
  // the first two triangles cover the target: no pixel keeps the seed
  bool covered = got.size() == 1 && got[0].size() == 32 * 32 * 16;
  for (size_t i = 0; covered && i < got[0].size(); i += 16)
    covered = memcmp(&got[0][i], seed, 16) != 0;
  out.law("covered", covered);
}

// timing: n operations of one kind in one command list, on a device of its own. time.record_ns is the CPU time of
// recording them, time.execute_ns that of executing the list and waiting for it, each the least of `runs` lists
// after one list of a single operation (a pipeline compiled at first use, a buffer committed at first GPU use: work
// once per object, not per operation); the GPU's time is what tests/compare/metal_spy.c sees. two cases of a kind
// differ only in n, so the difference of their times over the difference of their n is the cost of one operation,
// the setup they share taken out (compare.py's timing table)
enum class Timed { dispatch, draw, copy };

void
d3d12_time(Out &out, Timed what, uint32_t n) {
  D12 g;
  if (!g.open(out))
    return;
  Ref<ID3DBlob> blob, errors;
  Ref<ID3D12RootSignature> rs;
  Ref<ID3D12PipelineState> pso;
  Ref<ID3D12Resource> a, b;
  Ref<ID3D12DescriptorHeap> rtvs;
  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  D3D12_ROOT_SIGNATURE_DESC rsd = {what == Timed::dispatch ? 2u : 0u, params};
  if (what != Timed::copy &&
      (!out.step("D3D12SerializeRootSignature", d3d12_serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put())) ||
       !out.step("CreateRootSignature", g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                                      __uuidof(ID3D12RootSignature), rs.out()))))
    return;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = {};
  switch (what) {
  case Timed::dispatch: {
    // the ALU case's shader, over a buffer of its inputs, writing the same words each time
    std::string code = load_shader(out, "alu", "dxil");
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {rs, {code.data(), code.size()}};
    if (code.empty() || !out.step("CreateComputePipelineState",
                                  g.device->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), pso.out())))
      return;
    a.p = g.buffer(out, sizeof(alu_inputs), D3D12_HEAP_TYPE_UPLOAD);
    b.p = g.buffer(out, 32 * alu_ops * 4, D3D12_HEAP_TYPE_DEFAULT);
    if (!a || !b)
      return;
    break;
  }
  case Timed::draw: {
    // the raster case's three triangles, into a 32x32 target
    std::string vs = load_shader(out, "raster_vs", "dxil"), ps = load_shader(out, "raster_ps", "dxil");
    const DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rs;
    pd.VS = {vs.data(), vs.size()};
    pd.PS = {ps.data(), ps.size()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = format;
    pd.SampleDesc = {1, 0};
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (vs.empty() || ps.empty() ||
        !out.step("CreateGraphicsPipelineState",
                  g.device->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), pso.out())) ||
        !out.step("CreateDescriptorHeap", g.device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), rtvs.out())))
      return;
    a.p = g.texture(out, format, 32, 32, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    nullptr);
    if (!a)
      return;
    rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateRenderTargetView(a, nullptr, rtv);
    break;
  }
  case Timed::copy:
    // n MiB from one buffer to another, once
    a.p = g.buffer(out, uint64_t(n) << 20, D3D12_HEAP_TYPE_DEFAULT);
    b.p = g.buffer(out, uint64_t(n) << 20, D3D12_HEAP_TYPE_DEFAULT);
    if (!a || !b)
      return;
    break;
  }
  // a list's state starts empty: each list binds again. a buffer is back in COMMON after a list (implicit decay)
  auto bind = [&] {
    if (what == Timed::dispatch) {
      g.barrier(b, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      g.list->SetComputeRootSignature(rs);
      g.list->SetPipelineState(pso);
      g.list->SetComputeRootShaderResourceView(0, a->GetGPUVirtualAddress());
      g.list->SetComputeRootUnorderedAccessView(1, b->GetGPUVirtualAddress());
    } else if (what == Timed::draw) {
      D3D12_VIEWPORT viewport = {0, 0, 32, 32, 0, 1};
      D3D12_RECT scissor = {0, 0, 32, 32};
      g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      g.list->RSSetViewports(1, &viewport);
      g.list->RSSetScissorRects(1, &scissor);
      g.list->SetGraphicsRootSignature(rs);
      g.list->SetPipelineState(pso);
      g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }
  };
  auto work = [&](uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
      if (what == Timed::dispatch)
        g.list->Dispatch(1, 1, 1);
      else if (what == Timed::draw)
        g.list->DrawInstanced(9, 1, 0, 0);
    }
    if (what == Timed::copy)
      g.list->CopyBufferRegion(b, 0, a, 0, uint64_t(n) << 20);
  };
  bind();
  work(1);
  if (!g.submit(out))
    return;
  const int runs = 5;
  auto record = std::chrono::nanoseconds::max(), execute = record;
  for (int run = 0; run < runs; run++) {
    bind();
    auto start = std::chrono::steady_clock::now();
    work(n);
    auto recorded = std::chrono::steady_clock::now();
    if (!g.submit(out))
      return;
    auto done = std::chrono::steady_clock::now();
    record = std::min(record, std::chrono::duration_cast<std::chrono::nanoseconds>(recorded - start));
    execute = std::min(execute, std::chrono::duration_cast<std::chrono::nanoseconds>(done - recorded));
  }
  out.value("time.record_ns", uint64_t(record.count()));
  out.value("time.execute_ns", uint64_t(execute.count()));
  out.value("time.n", n);
  out.value("time.runs", runs);
}

void
d3d11_alu(Out &out) {
  Ref<ID3D11Device> device;
  Ref<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  if (!out.step("D3D11CreateDevice", d3d11_create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                                                  D3D11_SDK_VERSION, device.put(), nullptr, context.put())))
    return;
  std::string code = load_shader(out, "alu", "dxbc50");
  if (code.empty())
    return;
  const UINT out_size = 32 * alu_ops * 4;
  std::vector<uint32_t> words(out_size / 4, alu_seed);
  Ref<ID3D11ComputeShader> cs;
  Ref<ID3D11Buffer> input, output, staging;
  Ref<ID3D11ShaderResourceView> srv;
  Ref<ID3D11UnorderedAccessView> uav;
  D3D11_BUFFER_DESC bd = {sizeof(alu_inputs), D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0,
                          D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS};
  D3D11_SUBRESOURCE_DATA init = {alu_inputs};
  D3D11_SHADER_RESOURCE_VIEW_DESC sd = {DXGI_FORMAT_R32_TYPELESS, D3D11_SRV_DIMENSION_BUFFEREX};
  sd.BufferEx = {0, 32, D3D11_BUFFEREX_SRV_FLAG_RAW};
  if (!out.step("CreateComputeShader", device->CreateComputeShader(code.data(), code.size(), nullptr, cs.put())) ||
      !out.step("CreateBuffer(input)", device->CreateBuffer(&bd, &init, input.put())) ||
      !out.step("CreateShaderResourceView", device->CreateShaderResourceView(input, &sd, srv.put())))
    return;
  bd = {out_size, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS};
  init.pSysMem = words.data();
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {DXGI_FORMAT_R32_TYPELESS, D3D11_UAV_DIMENSION_BUFFER};
  ud.Buffer = {0, out_size / 4, D3D11_BUFFER_UAV_FLAG_RAW};
  if (!out.step("CreateBuffer(output)", device->CreateBuffer(&bd, &init, output.put())) ||
      !out.step("CreateUnorderedAccessView", device->CreateUnorderedAccessView(output, &ud, uav.put())))
    return;
  bd = {out_size, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
  if (!out.step("CreateBuffer(staging)", device->CreateBuffer(&bd, nullptr, staging.put())))
    return;
  ID3D11ShaderResourceView *srvs[] = {srv};
  ID3D11UnorderedAccessView *uavs[] = {uav};
  context->CSSetShader(cs, nullptr, 0);
  context->CSSetShaderResources(0, 1, srvs);
  context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
  context->Dispatch(1, 1, 1);
  context->CopyResource(staging, output);
  D3D11_MAPPED_SUBRESOURCE map;
  if (!out.step("Map", context->Map(staging, 0, D3D11_MAP_READ, 0, &map)))
    return;
  out.blob("words", map.pData, out_size, alu_ops * 4, 32, 4, DXGI_FORMAT_R32_UINT, alu_verdict(false));
  out.add("columns.words", alu_names);
  out.add("rows.words", alu_rows());
  context->Unmap(staging, 0);
}

void
d3d11_caps(Out &out) {
  Ref<ID3D11Device> device;
  D3D_FEATURE_LEVEL level = {};
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  if (!out.step("D3D11CreateDevice", d3d11_create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                                  D3D11_SDK_VERSION, device.put(), &level, nullptr)))
    return;
  out.value("feature_level", level);
  struct {
    D3D11_FEATURE id;
    uint32_t size;
  } features[] = {
#define F(name) {D3D11_FEATURE_##name, sizeof(D3D11_FEATURE_DATA_##name)}
      F(THREADING),
      F(DOUBLES),
      F(D3D10_X_HARDWARE_OPTIONS),
      F(D3D11_OPTIONS),
      F(ARCHITECTURE_INFO),
      F(D3D9_OPTIONS),
      F(SHADER_MIN_PRECISION_SUPPORT),
      F(D3D9_SHADOW_SUPPORT),
      F(D3D11_OPTIONS1),
      F(D3D9_SIMPLE_INSTANCING_SUPPORT),
      F(MARKER_SUPPORT),
      F(D3D9_OPTIONS1),
      F(D3D11_OPTIONS2),
      F(D3D11_OPTIONS3),
      F(GPU_VIRTUAL_ADDRESS_SUPPORT),
      F(D3D11_OPTIONS4),
      F(SHADER_CACHE),
      F(D3D11_OPTIONS5),
#undef F
  };
  for (auto &f : features) {
    uint32_t words[16] = {};
    std::string key = "feature." + std::to_string(f.id);
    HRESULT hr = device->CheckFeatureSupport(f.id, words, f.size);
    out.add(key + ".supported", SUCCEEDED(hr) ? "true" : "false");
    if (SUCCEEDED(hr))
      for (uint32_t i = 0; i < f.size / 4; i++)
        out.value(key + ".w" + std::to_string(i), words[i]);
  }
  for (uint32_t format = 1; format <= last_format; format++) {
    UINT support = 0;
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 s2 = {DXGI_FORMAT(format)};
    std::string key = "format." + std::to_string(format);
    out.value(key + ".s1", SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT(format), &support)) ? support : 0);
    out.value(key + ".s2", SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &s2, sizeof(s2)))
                               ? s2.OutFormatSupport2
                               : 0);
  }
}

void
d3d11_clear_copy(Out &out) {
  Ref<ID3D11Device> device;
  Ref<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  if (!out.step("D3D11CreateDevice", d3d11_create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                                                  D3D11_SDK_VERSION, device.put(), nullptr, context.put())))
    return;
  Ref<ID3D11Query> disjoint, begin, end;
  D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT};
  out.step("CreateQuery(disjoint)", device->CreateQuery(&qd, disjoint.put()));
  qd.Query = D3D11_QUERY_TIMESTAMP;
  out.step("CreateQuery(begin)", device->CreateQuery(&qd, begin.put()));
  out.step("CreateQuery(end)", device->CreateQuery(&qd, end.put()));
  if (out.failed)
    return;
  context->Begin(disjoint);
  context->End(begin);
  struct {
    DXGI_FORMAT format;
    uint32_t texel_bytes;
  } formats[] = {{DXGI_FORMAT_R8G8B8A8_UNORM, 4}, {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4}, {DXGI_FORMAT_R10G10B10A2_UNORM, 4},
                 {DXGI_FORMAT_R16G16B16A16_FLOAT, 8}, {DXGI_FORMAT_R32G32B32A32_FLOAT, 16}, {DXGI_FORMAT_R11G11B10_FLOAT, 4}};
  const float color[4] = {0.25f, 0.5f, 0.7501f, 1.0f};
  std::vector<Ref<ID3D11Texture2D>> staging(sizeof(formats) / sizeof(formats[0]));
  for (size_t i = 0; i < staging.size(); i++) {
    D3D11_TEXTURE2D_DESC td = {37, 19, 1, 1, formats[i].format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET};
    Ref<ID3D11Texture2D> tex;
    Ref<ID3D11RenderTargetView> rtv;
    if (!out.step("CreateTexture2D", device->CreateTexture2D(&td, nullptr, tex.put())) ||
        !out.step("CreateRenderTargetView", device->CreateRenderTargetView(tex, nullptr, rtv.put())))
      return;
    context->ClearRenderTargetView(rtv, color);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!out.step("CreateTexture2D(staging)", device->CreateTexture2D(&td, nullptr, staging[i].put())))
      return;
    context->CopyResource(staging[i], tex);
  }
  context->End(end);
  context->End(disjoint);
  for (size_t i = 0; i < staging.size(); i++) {
    D3D11_MAPPED_SUBRESOURCE map;
    if (!out.step("Map", context->Map(staging[i], 0, D3D11_MAP_READ, 0, &map)))
      return;
    std::vector<uint8_t> packed;
    uint32_t width = 37 * formats[i].texel_bytes;
    for (uint32_t r = 0; r < 19; r++)
      packed.insert(packed.end(), (uint8_t *)map.pData + r * map.RowPitch, (uint8_t *)map.pData + r * map.RowPitch + width);
    context->Unmap(staging[i], 0);
    out.blob("rtv" + std::to_string(formats[i].format), packed.data(), packed.size(), width, 19, formats[i].texel_bytes,
             formats[i].format, cleared(formats[i].format, [&](uint32_t, uint32_t) { return Color{color[0], color[1], color[2], color[3]}; }));
  }
  D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
  UINT64 t0 = 0, t1 = 0;
  // an implementation that never completes the query is an answer too, not a case that runs until compare.py ends it
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  HRESULT done;
  while ((done = context->GetData(disjoint, &dj, sizeof(dj), 0)) == S_FALSE && std::chrono::steady_clock::now() < deadline) {
  }
  out.add("timestamp_query_done", done == S_OK ? "true" : "false");
  if (done == S_OK && context->GetData(begin, &t0, 8, 0) == S_OK && context->GetData(end, &t1, 8, 0) == S_OK &&
      !dj.Disjoint && dj.Frequency && t1 >= t0 && t1)
    out.value("gpu_ns.0", (t1 - t0) * 1000000000ull / dj.Frequency);
  else
    out.add("gpu_ns.0", "null");
  out.value("timestamp_disjoint", dj.Disjoint);
}

#ifdef _WIN32
// every shader through each front end, into <dir>/<name>.<front end>; how many failed to compile
int
compile_all(const std::string &dir) {
  using D3DCompileFn = decltype(&D3DCompile);
  HMODULE fxc = LoadLibraryA("d3dcompiler_47.dll"), dxc_dll = LoadLibraryA("dxcompiler.dll");
  auto fxc_compile = fxc ? (D3DCompileFn)(void *)GetProcAddress(fxc, "D3DCompile") : nullptr;
  auto dxc_create = dxc_dll ? (DxcCreateInstanceProc)(void *)GetProcAddress(dxc_dll, "DxcCreateInstance") : nullptr;
  IDxcCompiler3 *dxc = nullptr;
  if (!fxc_compile || !dxc_create || FAILED(dxc_create(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), (void **)&dxc))) {
    fprintf(stderr, "compare: d3dcompiler_47.dll and dxcompiler.dll are needed to compile\n");
    return 1;
  }
  int failed = 0;
  auto keep = [&](const Shader &shader, const char *front_end, const std::string &code) {
    if (code.empty()) {
      failed++;
      return;
    }
    if (FILE *f = fopen((dir + "/" + shader.name + "." + front_end).c_str(), "wb")) {
      fwrite(code.data(), 1, code.size(), f);
      fclose(f);
    } else
      failed++;
  };
  for (auto &shader : shaders) {
    for (const char *model : {"5_1", "5_0"}) {
      std::string profile = std::string(shader.stage) + "_" + model, code;
      ID3DBlob *blob = nullptr, *errors = nullptr;
      if (SUCCEEDED(fxc_compile(shader.hlsl, strlen(shader.hlsl), shader.name, nullptr, nullptr, "main", profile.c_str(), 0,
                                0, &blob, &errors)))
        code.assign((const char *)blob->GetBufferPointer(), blob->GetBufferSize());
      else if (errors)
        fprintf(stderr, "%s %s: %s\n", shader.name, profile.c_str(), (const char *)errors->GetBufferPointer());
      keep(shader, model[2] == '1' ? "dxbc51" : "dxbc50", code);
      if (blob)
        blob->Release();
      if (errors)
        errors->Release();
    }
    std::wstring profile = std::wstring(shader.stage, shader.stage + strlen(shader.stage)) + L"_6_0";
    const wchar_t *args[] = {L"-E", L"main", L"-T", profile.c_str()};
    DxcBuffer source = {shader.hlsl, strlen(shader.hlsl), DXC_CP_UTF8};
    IDxcResult *result = nullptr;
    IDxcBlob *object = nullptr;
    std::string code;
    if (SUCCEEDED(dxc->Compile(&source, args, 4, nullptr, __uuidof(IDxcResult), (void **)&result)) &&
        SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob), (void **)&object, nullptr)) && object)
      code.assign((const char *)object->GetBufferPointer(), object->GetBufferSize());
    // DXC leaves the hash zero without dxil.dll beside it: the container is signed as Direct3D checks it (INF-0004)
    if (code.size() >= dxbc::hashed_from && code.find_first_not_of('\0', dxbc::hash_at) >= dxbc::hashed_from)
      dxbc::sign(code);
    keep(shader, "dxil", code);
    if (object)
      object->Release();
    if (result)
      result->Release();
  }
  dxc->Release();
  return failed;
}
#endif

struct Case {
  const char *name;
  void (*run)(Out &);
};
const Case cases[] = {
    {"d3d12.caps", d3d12_caps},
    {"d3d12.clear_rtv", d3d12_clear_rtv},
    {"d3d12.clear_dsv", d3d12_clear_dsv},
    {"d3d12.clear_uav", d3d12_clear_uav},
    {"d3d12.copy_roundtrip", d3d12_copy_roundtrip},
    {"d3d12.clear_values.rtv", [](Out &out) { d3d12_clear_values(out, Clear::rtv); }},
    {"d3d12.clear_values.uav_float", [](Out &out) { d3d12_clear_values(out, Clear::uav_float); }},
    {"d3d12.clear_values.uav_uint", [](Out &out) { d3d12_clear_values(out, Clear::uav_uint); }},
    {"d3d12.sequences", d3d12_sequences},
    {"d3d12.time.dispatch.1000", [](Out &out) { d3d12_time(out, Timed::dispatch, 1000); }},
    {"d3d12.time.dispatch.4000", [](Out &out) { d3d12_time(out, Timed::dispatch, 4000); }},
    {"d3d12.time.draw.1000", [](Out &out) { d3d12_time(out, Timed::draw, 1000); }},
    {"d3d12.time.draw.4000", [](Out &out) { d3d12_time(out, Timed::draw, 4000); }},
    {"d3d12.time.copy.16", [](Out &out) { d3d12_time(out, Timed::copy, 16); }},
    {"d3d12.time.copy.64", [](Out &out) { d3d12_time(out, Timed::copy, 64); }},
    {"d3d12.alu.dxil", [](Out &out) { d3d12_alu(out, "dxil"); }},
    {"d3d12.alu.dxbc", [](Out &out) { d3d12_alu(out, "dxbc51"); }},
    {"d3d11.alu.dxbc", d3d11_alu},
    {"d3d12.raster.dxil", [](Out &out) { d3d12_raster(out, "dxil"); }},
    {"d3d12.raster.dxbc", [](Out &out) { d3d12_raster(out, "dxbc51"); }},
    {"d3d11.caps", d3d11_caps},
    {"d3d11.clear_copy", d3d11_clear_copy},
};

} // namespace

// compare [--backend <library>] --out <directory> [--shaders <directory>] [--list] [case name prefixes...]: the
// cases' lines go to <directory>/results.jsonl, as an implementation may write its own logs to the standard output.
// compare.exe --compile <directory> writes the cases' shaders there
int
main(int argc, char **argv) {
  std::string backend;
  std::vector<std::string> chosen;
  bool list = false;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--backend" && i + 1 < argc)
      backend = argv[++i];
    else if (a == "--out" && i + 1 < argc)
      out_dir = argv[++i];
    else if (a == "--shaders" && i + 1 < argc)
      shader_dir = argv[++i];
#ifdef _WIN32
    else if (a == "--compile" && i + 1 < argc)
      return compile_all(argv[++i]) ? 1 : 0;
#endif
    else if (a == "--list")
      list = true;
    else
      chosen.push_back(a);
  }
  if (list) {
    for (auto &c : cases)
      printf("%s\n", c.name);
    return 0;
  }
  results = out_dir.empty() ? nullptr : fopen((out_dir + "/results.jsonl").c_str(), "w");
  if (!results) {
    fprintf(stderr, "compare: --out names no directory that can be written\n");
    return 2;
  }
#ifdef _WIN32
  HMODULE d3d12 = LoadLibraryA(backend.empty() ? "d3d12.dll" : backend.c_str());
  HMODULE d3d11 = LoadLibraryA("d3d11.dll");
  d3d12_create = d3d12 ? (D3D12CreateDeviceFn)(void *)GetProcAddress(d3d12, "D3D12CreateDevice") : nullptr;
  d3d11_create = d3d11 ? (D3D11CreateDeviceFn)(void *)GetProcAddress(d3d11, "D3D11CreateDevice") : nullptr;
  d3d12_serialize =
      d3d12 ? (D3D12SerializeRootSignatureFn)(void *)GetProcAddress(d3d12, "D3D12SerializeRootSignature") : nullptr;
#else
  void *library = dlopen(backend.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!library)
    fprintf(stderr, "compare: %s\n", dlerror());
  d3d12_create = library ? (D3D12CreateDeviceFn)dlsym(library, "D3D12CreateDevice") : nullptr;
  d3d11_create = library ? (D3D11CreateDeviceFn)dlsym(library, "D3D11CreateDevice") : nullptr;
  d3d12_serialize = library ? (D3D12SerializeRootSignatureFn)dlsym(library, "D3D12SerializeRootSignature") : nullptr;
#endif
  if (!d3d12_create || !d3d11_create || !d3d12_serialize) {
    fprintf(stderr, "compare: no D3D12CreateDevice, D3D12SerializeRootSignature or D3D11CreateDevice in %s\n",
            backend.c_str());
    return 2;
  }
  for (auto &c : cases) {
    bool run = chosen.empty();
    for (auto &p : chosen)
      run |= std::string(c.name).rfind(p, 0) == 0;
    if (!run)
      continue;
    Out out;
    out.name = c.name;
    c.run(out);
  }
  return 0;
}
