// contract: ID3D12Device12's GetResourceAllocationInfo3 gives each resource the size, alignment and offset that
// GetResourceAllocationInfo2 gives it for the same D3D12_RESOURCE_DESC1, with a castable format list or without one,
// and a description the device refuses gets the invalid allocation both give (UINT64_MAX bytes). a castable format
// list changes no texture's allocation: the device reports no D3D12_OPTIONS12.RelaxedFormatCastingSupported and refuses
// castable formats at creation (VulkanOn12, "Format List Casting"), so it never places a texture by a format list.
// the interface is declared here as the Agility SDK's d3d12.h (DirectX-Headers, d3d12.idl) declares it, for a
// toolchain whose d3d12.h ends at ID3D12Device10.
#include "d3d12_test.hpp"

#ifndef __ID3D12Device11_INTERFACE_DEFINED__
#define __ID3D12Device11_INTERFACE_DEFINED__
typedef enum D3D12_SAMPLER_FLAGS { D3D12_SAMPLER_FLAG_NONE = 0 } D3D12_SAMPLER_FLAGS;
typedef struct D3D12_SAMPLER_DESC2 {
  D3D12_FILTER Filter;
  D3D12_TEXTURE_ADDRESS_MODE AddressU, AddressV, AddressW;
  FLOAT MipLODBias;
  UINT MaxAnisotropy;
  D3D12_COMPARISON_FUNC ComparisonFunc;
  union {
    FLOAT FloatBorderColor[4];
    UINT UintBorderColor[4];
  };
  FLOAT MinLOD, MaxLOD;
  D3D12_SAMPLER_FLAGS Flags;
} D3D12_SAMPLER_DESC2;
MIDL_INTERFACE("5405c344-d457-444e-b4dd-2366e45aee39")
ID3D12Device11 : public ID3D12Device10 {
  virtual void STDMETHODCALLTYPE CreateSampler2(const D3D12_SAMPLER_DESC2 *, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;
};
__CRT_UUID_DECL(ID3D12Device11, 0x5405c344, 0xd457, 0x444e, 0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39)
#endif

#ifndef __ID3D12Device12_INTERFACE_DEFINED__
#define __ID3D12Device12_INTERFACE_DEFINED__
MIDL_INTERFACE("5af5c532-4c91-4cd0-b541-15a405395fc5")
ID3D12Device12 : public ID3D12Device11 {
#ifdef WIDL_EXPLICIT_AGGREGATE_RETURNS
  virtual D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE GetResourceAllocationInfo3(
      D3D12_RESOURCE_ALLOCATION_INFO *__ret, UINT VisibleMask, UINT NumResourceDescs,
      const D3D12_RESOURCE_DESC1 *pResourceDescs, const UINT32 *pNumCastableFormats,
      const DXGI_FORMAT *const *ppCastableFormats, D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1
  ) = 0;
  D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo3(
      UINT VisibleMask, UINT NumResourceDescs, const D3D12_RESOURCE_DESC1 *pResourceDescs,
      const UINT32 *pNumCastableFormats, const DXGI_FORMAT *const *ppCastableFormats,
      D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1
  ) {
    D3D12_RESOURCE_ALLOCATION_INFO __ret;
    return *GetResourceAllocationInfo3(
        &__ret, VisibleMask, NumResourceDescs, pResourceDescs, pNumCastableFormats, ppCastableFormats,
        pResourceAllocationInfo1
    );
  }
#else
  virtual D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo3(
      UINT VisibleMask, UINT NumResourceDescs, const D3D12_RESOURCE_DESC1 *pResourceDescs,
      const UINT32 *pNumCastableFormats, const DXGI_FORMAT *const *ppCastableFormats,
      D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1
  ) = 0;
#endif
};
__CRT_UUID_DECL(ID3D12Device12, 0x5af5c532, 0x4c91, 0x4cd0, 0xb5, 0x41, 0x15, 0xa4, 0x05, 0x39, 0x5f, 0xc5)
#endif

static bool
same_allocation(const D3D12_RESOURCE_ALLOCATION_INFO &a, const D3D12_RESOURCE_ALLOCATION_INFO &b) {
  return a.SizeInBytes == b.SizeInBytes && a.Alignment == b.Alignment;
}

static bool
same_resource(const D3D12_RESOURCE_ALLOCATION_INFO1 &a, const D3D12_RESOURCE_ALLOCATION_INFO1 &b) {
  return a.SizeInBytes == b.SizeInBytes && a.Alignment == b.Alignment && a.Offset == b.Offset;
}

int
main() {
  ComPtr<ID3D12Device> base;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&base)));
  ComPtr<ID3D12Device12> device;
  CHECK(base.As(&device));

  // a buffer and two textures of different sizes: every kind of allocation the device answers for
  const D3D12_RESOURCE_DESC1 descs[3] = {
      {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1000, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE},
      {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 256, 256, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
       D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE},
      {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 64, 32, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
       D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE},
  };

  step("GetResourceAllocationInfo2 for a buffer and two textures");
  D3D12_RESOURCE_ALLOCATION_INFO1 infos2[3]{};
  const auto info2 = device->GetResourceAllocationInfo2(0, 3, descs, infos2);
  if (!expect(info2.SizeInBytes != ~UINT64(0) && info2.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
              "the three resources take %llu bytes aligned to %llu", info2.SizeInBytes, info2.Alignment))
    return verdict();
  for (UINT i = 0; i < 3; i++)
    expect(infos2[i].SizeInBytes && infos2[i].Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
               !(infos2[i].Offset % infos2[i].Alignment) &&
               infos2[i].Offset + infos2[i].SizeInBytes <= info2.SizeInBytes,
           "resource %u takes %llu bytes at %llu aligned to %llu, of %llu", i, infos2[i].SizeInBytes,
           infos2[i].Offset, infos2[i].Alignment, info2.SizeInBytes);

  step("GetResourceAllocationInfo3 without castable formats");
  D3D12_RESOURCE_ALLOCATION_INFO1 infos3[3]{};
  const auto info3 = device->GetResourceAllocationInfo3(0, 3, descs, nullptr, nullptr, infos3);
  expect(
      same_allocation(info3, info2),
      "GetResourceAllocationInfo3 takes %llu bytes aligned to %llu; GetResourceAllocationInfo2 takes %llu and %llu",
      info3.SizeInBytes, info3.Alignment, info2.SizeInBytes, info2.Alignment
  );
  for (UINT i = 0; i < 3; i++)
    expect(
        same_resource(infos3[i], infos2[i]),
        "resource %u: GetResourceAllocationInfo3 gives %llu bytes at %llu aligned to %llu; "
        "GetResourceAllocationInfo2 gives %llu, %llu and %llu",
        i, infos3[i].SizeInBytes, infos3[i].Offset, infos3[i].Alignment, infos2[i].SizeInBytes, infos2[i].Offset,
        infos2[i].Alignment
    );

  // the format lists a texture of each description can be read as, which place it nowhere else
  step("GetResourceAllocationInfo3 with castable formats");
  const DXGI_FORMAT srgb[] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB};
  const DXGI_FORMAT srgb_and_unorm[] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM};
  const UINT32 counts[3] = {0, 1, 2};
  const DXGI_FORMAT *const lists[3] = {nullptr, srgb, srgb_and_unorm};
  D3D12_RESOURCE_ALLOCATION_INFO1 infos4[3]{};
  const auto info4 = device->GetResourceAllocationInfo3(0, 3, descs, counts, lists, infos4);
  expect(
      same_allocation(info4, info2),
      "a castable format list makes the three resources take %llu bytes aligned to %llu; without one they take %llu "
      "and %llu",
      info4.SizeInBytes, info4.Alignment, info2.SizeInBytes, info2.Alignment
  );
  for (UINT i = 0; i < 3; i++)
    expect(
        same_resource(infos4[i], infos2[i]),
        "resource %u with a castable format list takes %llu bytes at %llu aligned to %llu; without one, %llu, %llu "
        "and %llu",
        i, infos4[i].SizeInBytes, infos4[i].Offset, infos4[i].Alignment, infos2[i].SizeInBytes, infos2[i].Offset,
        infos2[i].Alignment
    );
  const auto info5 = device->GetResourceAllocationInfo3(0, 3, descs, counts, lists, nullptr);
  expect(
      same_allocation(info5, info2),
      "without per-resource infos the three resources take %llu bytes aligned to %llu; with them, %llu and %llu",
      info5.SizeInBytes, info5.Alignment, info2.SizeInBytes, info2.Alignment
  );

  // three samples are no sample count (D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS): the description is refused
  step("a resource description the device refuses");
  D3D12_RESOURCE_DESC1 refused = descs[1];
  refused.SampleDesc.Count = 3;
  const auto refused2 = device->GetResourceAllocationInfo2(0, 1, &refused, nullptr);
  const auto refused3 = device->GetResourceAllocationInfo3(0, 1, &refused, nullptr, nullptr, nullptr);
  expect(
      same_allocation(refused3, refused2) && refused2.SizeInBytes == ~UINT64(0),
      "a refused description: GetResourceAllocationInfo3 gives %llu bytes aligned to %llu; GetResourceAllocationInfo2 "
      "gives %llu and %llu",
      refused3.SizeInBytes, refused3.Alignment, refused2.SizeInBytes, refused2.Alignment
  );

  return verdict();
}
