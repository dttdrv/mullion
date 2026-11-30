// the same Direct3D 11 and 12 cases on two implementations, for tests/compare/compare.py to set side by side: built for
// Windows it runs on Mullion in a Wine, built for macOS (x86_64) on D3DMetal through d3dmetal-native, loaded from the
// path --backend names. a case's line holds the HRESULT of each step, the values it asked for, a hash of each buffer
// it read back (the bytes go to --out), and its CPU and GPU time. no expectation lives here: what one implementation
// does is checked against the other, and against the laws a case names (a round trip returns its input)
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

#ifndef WIDL_EXPLICIT_AGGREGATE_RETURNS
// D3DMetal returns aggregates through a pointer, as Windows does; Mullion's PE build agrees without the macro
#error "build with WIDL_EXPLICIT_AGGREGATE_RETURNS"
#endif

namespace {

using D3D12CreateDeviceFn = HRESULT (WINAPI *)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
using D3D11CreateDeviceFn = HRESULT (WINAPI *)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *,
                                               UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
D3D12CreateDeviceFn d3d12_create;
D3D11CreateDeviceFn d3d11_create;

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

std::string out_dir;
FILE *results;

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
  // bytes read back, tightly packed (rows of row_bytes, no pitch): the hash goes in the line, the bytes beside it
  void
  blob(const std::string &key, const void *data, size_t size, uint32_t row_bytes, uint32_t rows, uint32_t texel,
       uint32_t format) {
    char text[192];
    snprintf(text, sizeof(text),
             "{\"fnv\":\"%016llx\",\"size\":%zu,\"row_bytes\":%u,\"rows\":%u,\"texel\":%u,\"format\":%u}",
             (unsigned long long)fnv((const uint8_t *)data, size), size, row_bytes, rows, texel, format);
    add("blob." + key, text);
    std::string path = out_dir + "/" + name + "." + key + ".bin";
    if (FILE *f = fopen(path.c_str(), "wb")) {
      fwrite(data, 1, size, f);
      fclose(f);
    }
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
      if (frequency && t[1] >= t[0] && t[1])
        out.value("gpu_ns." + std::to_string(submissions), (t[1] - t[0]) * 1000000000ull / frequency);
      else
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
               std::vector<std::vector<uint8_t>> *got = nullptr) {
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
      out.blob(key + "." + std::to_string(i), packed.data(), packed.size(), width, height, texel_bytes, rd.Format);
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
    if (!g.read_texture(out, tex, "rtv" + std::to_string(f.format), f.texel_bytes))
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
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.123456789f, 0, 0, nullptr);
    D3D12_RECT rect = {4, 2, 20, 9};
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.875f, 0, 1, &rect);
    g.barrier(tex, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (!g.read_texture(out, tex, "dsv" + std::to_string(f.format), f.texel_bytes))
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
    if (!g.read_texture(out, tex, "uav" + std::to_string(fm.format), fm.texel_bytes))
      return;
  }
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
             formats[i].format);
  }
  D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
  UINT64 t0 = 0, t1 = 0;
  while (context->GetData(disjoint, &dj, sizeof(dj), 0) == S_FALSE) {
  }
  if (SUCCEEDED(context->GetData(begin, &t0, 8, 0)) && SUCCEEDED(context->GetData(end, &t1, 8, 0)) && !dj.Disjoint &&
      dj.Frequency && t1 >= t0 && t1)
    out.value("gpu_ns.0", (t1 - t0) * 1000000000ull / dj.Frequency);
  else
    out.add("gpu_ns.0", "null");
  out.value("timestamp_disjoint", dj.Disjoint);
}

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
    {"d3d11.caps", d3d11_caps},
    {"d3d11.clear_copy", d3d11_clear_copy},
};

} // namespace

// compare [--backend <library>] --out <directory> [--list] [case name prefixes...]: the cases' lines go to
// <directory>/results.jsonl, as an implementation may write its own logs to the standard output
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
#else
  void *library = dlopen(backend.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!library)
    fprintf(stderr, "compare: %s\n", dlerror());
  d3d12_create = library ? (D3D12CreateDeviceFn)dlsym(library, "D3D12CreateDevice") : nullptr;
  d3d11_create = library ? (D3D11CreateDeviceFn)dlsym(library, "D3D11CreateDevice") : nullptr;
#endif
  if (!d3d12_create || !d3d11_create) {
    fprintf(stderr, "compare: no D3D12CreateDevice or D3D11CreateDevice in %s\n", backend.c_str());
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
