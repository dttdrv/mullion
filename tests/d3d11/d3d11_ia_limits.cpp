// https://learn.microsoft.com/windows/win32/direct3d11/overviews-direct3d-11-devices-downlevel-intro
// the same slots are checked on unused elements, even when no object is requested.
#define WIN32_LEAN_AND_MEAN
#include "../trace.hpp"
#include <d3d10_1.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <string_view>
#include <type_traits>

using Microsoft::WRL::ComPtr;

static bool
ok(HRESULT hr, const char *name) {
  return expect(hr == S_OK, "%s returned %#lx", name, hr);
}

template <typename Device>
static void
measure(Device *device, auto *context, D3D_FEATURE_LEVEL level, bool warp) {
  constexpr bool eleven = std::is_same_v<Device, ID3D11Device>;
  using Element = std::conditional_t<eleven, D3D11_INPUT_ELEMENT_DESC, D3D10_INPUT_ELEMENT_DESC>;
  using Layout = std::conditional_t<eleven, ID3D11InputLayout, ID3D10InputLayout>;
  using Desc = std::conditional_t<eleven, D3D11_BUFFER_DESC, D3D10_BUFFER_DESC>;
  using Buffer = std::conditional_t<eleven, ID3D11Buffer, ID3D10Buffer>;
  if (warp) {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIAdapter1> adapter1;
    DXGI_ADAPTER_DESC1 desc{};
    if (!ok(device->QueryInterface(IID_PPV_ARGS(&dxgi)), "IDXGIDevice") ||
        !ok(dxgi->GetAdapter(&adapter), "GetAdapter") || !ok(adapter.As(&adapter1), "IDXGIAdapter1") ||
        !ok(adapter1->GetDesc1(&desc), "GetDesc1") ||
        !expect((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0, "requested WARP, got hardware"))
      return;
    printf("adapter %ls\n", desc.Description);
  }
  constexpr char shader[] = "float4 main(float4 p : POSITION) : SV_Position { return p; }";
  ComPtr<ID3DBlob> code;
  const char *target = level < D3D_FEATURE_LEVEL_10_0 ? "vs_4_0_level_9_1" : "vs_4_0";
  if (!ok(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "main", target, 0, 0, &code, nullptr),
          "D3DCompile"))
    return;

  constexpr UINT slots = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
  constexpr UINT elements = D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT;
  constexpr UINT stride = D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES;
  constexpr UINT d10_elements = D3D10_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT;
  constexpr UINT d10_slots = D3D10_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
  const UINT slot_limit = level < D3D_FEATURE_LEVEL_10_1 ? d10_slots : slots;
  const UINT element_limit = level < D3D_FEATURE_LEVEL_10_1 ? d10_elements : elements;
  Element fields[elements + 1]{};
  for (UINT i = 0; i <= elements; ++i) {
    fields[i].SemanticName = i ? "COLOR" : "POSITION";
    fields[i].SemanticIndex = i;
    fields[i].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    fields[i].AlignedByteOffset = 16 * i;
  }
  auto layout = [&](UINT count) {
    ComPtr<Layout> created;
    auto hr = device->CreateInputLayout(fields, count, code->GetBufferPointer(), code->GetBufferSize(), &created);
    auto check = device->CreateInputLayout(fields, count, code->GetBufferPointer(), code->GetBufferSize(), nullptr);
    const bool valid = count <= element_limit && fields[0].InputSlot < slot_limit &&
                       (count == 1 || fields[1].InputSlot < slot_limit);
    expect(hr == (valid ? S_OK : E_INVALIDARG) && check == (valid ? S_FALSE : E_INVALIDARG) && bool(created) == valid,
           "%u elements, slots %u,%u offset %u: creation %#lx, validation %#lx, object %u", count, fields[0].InputSlot,
           fields[1].InputSlot, fields[0].AlignedByteOffset, hr, check, unsigned(bool(created)));
  };
  layout(1);
  for (UINT count : {d10_elements, d10_elements + 1, elements, elements + 1})
    layout(count);
  for (UINT i : {0u, 1u}) {
    for (UINT slot : {d10_slots - 1, d10_slots, slots - 1, slots}) {
      fields[i].InputSlot = slot;
      layout(2);
    }
    fields[i].InputSlot = 0;
  }
  for (UINT byte : {stride - 16, stride - 12, stride, 0xfffffff0u}) {
    fields[0].AlignedByteOffset = byte;
    layout(1);
  }

  Desc desc{};
  desc.ByteWidth = 2 * stride;
  desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  ComPtr<Buffer> buffer;
  if (!ok(device->CreateBuffer(&desc, nullptr, &buffer), "CreateBuffer"))
    return;
  for (UINT slot : {0u, d10_slots - 1, d10_slots, slots - 1}) {
    for (UINT bytes : {0u, stride, stride + 4}) {
      UINT offset = stride;
      context->IASetVertexBuffers(slot, 1, buffer.GetAddressOf(), &bytes, &offset);
      ComPtr<Buffer> bound;
      UINT got = ~0u, start = ~0u;
      context->IAGetVertexBuffers(slot, 1, &bound, &got, &start);
      const bool valid = slot < slot_limit;
      expect(bound.Get() == (valid ? buffer.Get() : nullptr) && got == (valid ? bytes : 0) && start == (valid ? offset : 0),
             "slot %u stride %u: bound %u, stride %u offset %u", slot, bytes, unsigned(bool(bound)), got, start);
    }
  }
}

int
main(int argc, char **argv) {
  const bool warp = argc == 2 && std::string_view(argv[1]) == "--warp";
  auto driver = warp ? D3D10_DRIVER_TYPE_WARP : D3D10_DRIVER_TYPE_HARDWARE;
  step("D3D10");
  ComPtr<ID3D10Device> ten;
  if (ok(D3D10CreateDevice(nullptr, driver, nullptr, 0, D3D10_SDK_VERSION, &ten), "D3D10CreateDevice"))
    measure(ten.Get(), ten.Get(), D3D_FEATURE_LEVEL_10_0, warp);
  step("D3D10.1");
  auto module = LoadLibraryA("d3d10_1.dll");
  if (!expect(module != nullptr, "d3d10_1.dll unavailable"))
    return verdict();
  auto create = reinterpret_cast<decltype(&D3D10CreateDevice1)>(GetProcAddress(module, "D3D10CreateDevice1"));
  ComPtr<ID3D10Device1> one;
  if (expect(create != nullptr, "D3D10CreateDevice1 unavailable") &&
      ok(create(nullptr, driver, nullptr, 0, D3D10_FEATURE_LEVEL_10_1, D3D10_1_SDK_VERSION, &one), "D3D10CreateDevice1"))
    measure(one.Get(), one.Get(), D3D_FEATURE_LEVEL_10_1, warp);
  one.Reset();
  FreeLibrary(module);
  for (auto level : {D3D_FEATURE_LEVEL_9_1, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_10_0,
                     D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_11_0}) {
    step("D3D11 level %#x", level);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (ok(D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                             D3D11_SDK_VERSION, &device, nullptr, &context), "D3D11CreateDevice") &&
        expect(device->GetFeatureLevel() == level, "unexpected level %#x", device->GetFeatureLevel()))
      measure(device.Get(), context.Get(), level, warp);
  }
  return verdict();
}
