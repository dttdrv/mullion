/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "d3d12_device.hpp"
#include "d3d12_descriptor_heap.hpp"
#include "d3d12_pageable.hpp"
#include "com/com_pointer.hpp"
#include "airconv_public.h"
#include "mullion_sampler.hpp"
#include "log/log.hpp"
#include "log/trace.hpp"
#include <bit>
#include <set>

namespace mullion {

// MULLION_TRACE_SHADER: each distinct sampler that makes pipelines take a slower path (a custom border color or a
// minimum or maximum filter, which remake them, or an anisotropic filter with a bias, whose samples take gradients)
static void
TraceSampler(const D3D12_SAMPLER_DESC &d, bool custom) {
  static mullion::mutex lock;
  static std::set<std::string> seen;
  auto line = str::format(
      "sampler: filter ", uint32_t(d.Filter), ", address ", uint32_t(d.AddressU), " ", uint32_t(d.AddressV), " ",
      uint32_t(d.AddressW), ", bias ", d.MipLODBias, ", anisotropy ", d.MaxAnisotropy, ", comparison ",
      uint32_t(d.ComparisonFunc), ", border ", custom ? "custom " : "", d.BorderColor[0], " ", d.BorderColor[1], " ",
      d.BorderColor[2], " ", d.BorderColor[3], ", lod ", d.MinLOD, " to ", d.MaxLOD
  );
  std::lock_guard<mullion::mutex> guard(lock);
  if (seen.insert(line).second)
    TRACE_IN(Shader, line);
}

struct SRVTextureGPUStorage {
  uint64_t resource_id;
  uint64_t metadata;
  uint64_t padding[2];
};

static_assert(D3D12_REQ_MIP_LEVELS <= (1u << SM50_TEXTURE_VIEW_METADATA_FIRST_MIP_BITS));

// the bits of a view's place that say how to read a writable sparse texture's residency: none where the GPU reads it
// by texel, as it says itself when first asked (MTLDevice_sparseResidencyInTiles). an M3 Max read it by tile with
// macOS 26.6 and reads it by texel with 27.2
static uint64_t
ResidencyTile(WMT::Device device, Texture *texture) {
  static const bool tiles = device.sparseResidencyInTiles();
  if (!tiles)
    return 0;
  auto tile = device.sparseTileSize(texture->textureType(), texture->pixelFormat(), texture->sampleCount(), WMTSparsePageSize16);
  uint64_t depth = std::countr_zero(tile.depth);
  return uint64_t(std::countr_zero(tile.width)) << SM50_TEXTURE_VIEW_METADATA_RESIDENCY_WIDTH |
         uint64_t(std::countr_zero(tile.height)) << SM50_TEXTURE_VIEW_METADATA_RESIDENCY_HEIGHT |
         (depth & 1) << SM50_TEXTURE_VIEW_METADATA_RESIDENCY_DEPTH0 |
         (depth >> 1 & 1) << SM50_TEXTURE_VIEW_METADATA_RESIDENCY_DEPTH1 |
         (depth >> 2 & 1) << SM50_TEXTURE_VIEW_METADATA_RESIDENCY_DEPTH2;
}

using UAVTextureGPUStorage = SRVTextureGPUStorage;

// a typed buffer view: its texture, then (element count << 32) | its first element in the texture. padding[1] is
// the view's first byte in memory, for a shader that declares the slot structured or raw, as games give a typed
// R32 view to a StructuredBuffer<uint> (Hogwarts Legacy's tile lists; dxbc_binding_rootsig's GetBufferDescriptor
// tells the two apart by the upper half of the metadata, which a structured or raw view's byte length leaves 0)
struct UAVTexelBufferGPUStorage {
  uint64_t resource_id;
  uint64_t metadata;
  uint64_t padding[2];
};

using SRVTexelBufferGPUStorage = UAVTexelBufferGPUStorage;

struct UAVBufferGPUStorage {
  uint64_t pointer;
  uint64_t metadata;
  uint64_t counter_pointer;
  uint64_t padding;
};

using SRVBufferGPUStorage = UAVBufferGPUStorage;

struct ShaderVisibleDescriptorGPUStorage {
  union {
    SRVTextureGPUStorage SRVTexture;
    CBVCommonStorage ConstantBuffer;
    UAVTextureGPUStorage UAVTexture;
    UAVTexelBufferGPUStorage UAVTexelBuffer;
    UAVBufferGPUStorage UAVBuffer;
    SRVTexelBufferGPUStorage SRVTexelBuffer;
    SRVBufferGPUStorage SRVBuffer;
    std::array<uint64_t, 4> ZeroFilled;
  };

  ShaderVisibleDescriptorGPUStorage();
};

// a GPU handle is the descriptor's address, so both kinds of handle step by its size
static_assert(sizeof(ShaderVisibleDescriptorGPUStorage) == 1 << EMBEDDED_DESCRIPTOR_HANDLE::kIncrementBits);

// a multisample view's sample pattern, and a view of planes' sample count (SM50_TEXTURE_MULTISAMPLE_METADATA)
static uint64_t
PlanesMetadata(Texture *texture) {
  return (texture->centered ? SM50_TEXTURE_MULTISAMPLE_METADATA_CENTERED : 0) |
         (texture->paired ? SM50_TEXTURE_MULTISAMPLE_METADATA_PAIRED : 0) |
         uint64_t(texture->plane_count) << SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT;
}

inline uint64_t
TextureMetadata(uint32_t array_length, float min_lod) {
  return ((uint64_t)array_length << 32) | (uint64_t)std::bit_cast<uint32_t>(min_lod);
}

// the Metal texture type a shader reads a view of `dimension` as: 1D and 2D views as 2D arrays
// (lowering_texture_to_array). an unordered access view's dimensions have the same values
static WMTTextureType
TextureType(D3D12_SRV_DIMENSION dimension) {
  static_assert(UINT(D3D12_UAV_DIMENSION_TEXTURE2DARRAY) == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                UINT(D3D12_UAV_DIMENSION_TEXTURE3D) == D3D12_SRV_DIMENSION_TEXTURE3D);
  switch (dimension) {
  case D3D12_SRV_DIMENSION_BUFFER:
    return WMTTextureTypeTextureBuffer;
  case D3D12_SRV_DIMENSION_TEXTURE2DMS:
    return WMTTextureType2DMultisample;
  case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
    return WMTTextureType2DMultisampleArray;
  case D3D12_SRV_DIMENSION_TEXTURE3D:
    return WMTTextureType3D;
  case D3D12_SRV_DIMENSION_TEXTURECUBE:
    return WMTTextureTypeCube;
  case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
    return WMTTextureTypeCubeArray;
  default:
    return WMTTextureType2DArray;
  }
}

class MTLD3D12DescriptorHeapImpl final : public MTLD3D12Pageable<MTLD3D12DescriptorHeap> {

  D3D12_DESCRIPTOR_HEAP_DESC desc_;

  // zero bytes are a null descriptor, so the system's zeroed pages hold them: a page becomes memory once one of its
  // descriptors is written, which in a large heap of few used ones is a small part
  std::span<ShaderVisibleDescriptorCPUStorage> descriptors_;
  Rc<Buffer> buffer_;
  ShaderVisibleDescriptorGPUStorage *mapped_argument_buffer_ = nullptr;
  uint64_t argument_buffer_gpu_address_ = 0;

public:
  MTLD3D12DescriptorHeapImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12DescriptorHeap>(pDevice) {}

  HRESULT
  Initialize(const D3D12_DESCRIPTOR_HEAP_DESC *pDesc) {
    if (!pDesc)
      return FAIL(E_INVALIDARG);
    desc_ = *pDesc;
    switch (pDesc->Type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: {
      break;
    }
    default:
      return FAIL(E_INVALIDARG);
    }
    static_assert(ShaderVisibleDescriptorType::Null == ShaderVisibleDescriptorType{});
    if (UINT count = pDesc->NumDescriptors) {
      auto storage = VirtualAlloc(nullptr, count * sizeof(descriptors_[0]), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (!storage)
        return FAIL(E_OUTOFMEMORY);
      descriptors_ = {(ShaderVisibleDescriptorCPUStorage *)storage, count};
    }

    if (pDesc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
      buffer_ = new Buffer(descriptors_.size() * sizeof(ShaderVisibleDescriptorGPUStorage), device_->GetMTLDevice());

      Flags<BufferAllocationFlag> flags;
#ifdef __i386__
      IMPLEMENT_ME
#endif
      buffer_->rename(buffer_->allocate(flags));
      mapped_argument_buffer_ =
          reinterpret_cast<ShaderVisibleDescriptorGPUStorage *>(buffer_->current()->mappedMemory(0));
      argument_buffer_gpu_address_ = buffer_->current()->gpuAddress();
      device_->RegisterResidencyAndVA(buffer_->current());
    } else if (!descriptors_.empty()) {
      // what CopyDescriptors takes to a heap shaders read: zeroed like that heap's own memory, so a descriptor nothing
      // has written is copied as the null descriptor it is there
      mapped_argument_buffer_ = reinterpret_cast<ShaderVisibleDescriptorGPUStorage *>(VirtualAlloc(
          nullptr, descriptors_.size() * sizeof(ShaderVisibleDescriptorGPUStorage), MEM_RESERVE | MEM_COMMIT,
          PAGE_READWRITE
      ));
      if (!mapped_argument_buffer_)
        return FAIL(E_OUTOFMEMORY);
    }

    return S_OK;
  };

  ~MTLD3D12DescriptorHeapImpl() {
    if (!descriptors_.empty())
      VirtualFree(descriptors_.data(), 0, MEM_RELEASE);
    if (buffer_) {
      // shaders read the heap by its address, which no pass binds: its buffer stays for the work in flight, as a
      // buffer released in flight does (~MTLD3D12Buffer)
      device_->UnregisterVA(buffer_->current());
      EndAfterWorkInFlight(device_, [device = device_, buffer = std::move(buffer_)] {
        if (!buffer->current()->flags().test(BufferAllocationFlag::AllocatedOnHeap))
          device->UnregisterResidency(buffer->current()->buffer());
      });
    } else if (mapped_argument_buffer_) {
      VirtualFree(mapped_argument_buffer_, 0, MEM_RELEASE);
    }
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12DescriptorHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12DescriptorHeap), riid)) {
      WARN("D3D12DescriptorHeap: Unknown interface query ", str::format(riid));
    }

    return MTLD3D12Pageable::QueryInterface(riid, ppvObject);
  }

  virtual D3D12_DESCRIPTOR_HEAP_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_DESCRIPTOR_HEAP_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  }

  virtual D3D12_CPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetCPUDescriptorHandleForHeapStart(D3D12_CPU_DESCRIPTOR_HANDLE *__ret) {
    *__ret = GetShaderVisibleDescriptor(this, 0);
    return __ret;
  }

  virtual D3D12_GPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetGPUDescriptorHandleForHeapStart(D3D12_GPU_DESCRIPTOR_HANDLE *__ret) {
    __ret->ptr = argument_buffer_gpu_address_;
    return __ret;
  }

  virtual HRESULT
  AddShaderResourceView(
      UINT Index, Texture *Texture, TextureViewKey View, FLOAT ResourceMinLODClamp, std::array<float, 2> BorderRange,
      bool Multisample
  ) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    auto &cpu_storage = descriptors_[Index];
    cpu_storage.type = ShaderVisibleDescriptorType::SRVTexture;
    cpu_storage.SRVTexture.texture = Texture;
    cpu_storage.SRVTexture.view = View;
    if (mapped_argument_buffer_) {
      auto &texture_view = Texture->view(View);
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.SRVTexture.resource_id = texture_view.gpuResourceID;
      gpu_storage.SRVTexture.metadata = TextureMetadata(Texture->arrayLength(View), ResourceMinLODClamp);
      if (Multisample)
        gpu_storage.SRVTexture.metadata =
            TextureMetadata(Texture->arrayLength(View), 0) |
            (Texture->sampleCount() == 1 ? SM50_TEXTURE_MULTISAMPLE_METADATA_SINGLE : 0) |
            PlanesMetadata(Texture);
      gpu_storage.SRVTexture.padding[0] = std::bit_cast<uint64_t>(BorderRange);
      // the view's place in its resource, which sampler feedback is recorded for: the first mip and how many mips the
      // resource has, a byte each, then 16 bits each for the first slice and the resource's width and height
      gpu_storage.SRVTexture.padding[1] = View.mip_start | Texture->miplevelCount() << 8 | View.array_start << 16 |
                                          (uint64_t)Texture->width() << 32 | (uint64_t)Texture->height() << 48;
      if (Texture->isSparse() && (Texture->usage() & WMTTextureUsageShaderWrite))
        gpu_storage.SRVTexture.padding[1] |= SM50_TEXTURE_VIEW_METADATA_SPARSE_WRITE | ResidencyTile(device_->GetMTLDevice(), Texture);
    }
    return S_OK;
  }
    virtual HRESULT
  AddConstantBufferView(UINT Index, UINT64 VA, UINT32 SizeInBytes) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    auto &cpu_storage = descriptors_[Index];
    cpu_storage.type = ShaderVisibleDescriptorType::ConstantBuffer;
    cpu_storage.ConstantBuffer.address = VA;
    cpu_storage.ConstantBuffer.size = SizeInBytes;
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.ConstantBuffer.address = VA && SizeInBytes ? VA : device_->GetNullBuffer();
      gpu_storage.ConstantBuffer.size = SizeInBytes;
    }
    return S_OK;
  }

  virtual HRESULT
  AddUnorderedAccessView(
      UINT Index, Texture *Texture, TextureViewKey View, UINT FirstWSlice, UINT WSize, bool MinMipFeedback
  ) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    auto &cpu_storage = descriptors_[Index];
    cpu_storage.type = ShaderVisibleDescriptorType::UAVTexture;
    cpu_storage.UAVTexture.texture = Texture; // 
    cpu_storage.UAVTexture.view = View;
    cpu_storage.UAVTexture.first_slice = FirstWSlice;
    cpu_storage.UAVTexture.slice_count = WSize;
    if (mapped_argument_buffer_) {
      auto &texture_view = Texture->view(View);
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.UAVTexture.resource_id = texture_view.gpuResourceID;
      gpu_storage.UAVTexture.metadata =
          WSize ? (uint64_t)FirstWSlice << 32 | WSize
                : TextureMetadata(Texture->arrayLength(View), 0) | MinMipFeedback |
                      (Texture->plane_count ? PlanesMetadata(Texture) : 0);
      // backing allocation, then first slice and mip as DWORDs, for aliased 64-bit atomics
      gpu_storage.UAVTexture.padding[0] = texture_view.allocation->gpuResourceID;
      gpu_storage.UAVTexture.padding[1] = std::bit_cast<uint64_t>(
          std::array<uint32_t, 2>{uint32_t(View.array_start), uint32_t(View.mip_start)}
      );
    }
    return S_OK;
  }

  virtual HRESULT
  AddUnorderedAccessView(UINT Index, Buffer *UAVBuffer, BufferViewKey View, BufferSlice Slice) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    auto &cpu_storage = descriptors_[Index];
    cpu_storage.type = ShaderVisibleDescriptorType::UAVTexelBuffer;
    cpu_storage.UAVTexelBuffer.buffer = UAVBuffer;
    cpu_storage.UAVTexelBuffer.slice = Slice;
    cpu_storage.UAVTexelBuffer.view = View;
    if (mapped_argument_buffer_) { 
      auto &gpu_storage = mapped_argument_buffer_[Index];
      if (UAVBuffer) {
        auto [buffer_view, first] = UAVBuffer->view_(View, UAVBuffer->current(), Slice.firstElement);
        uint32_t low = buffer_view.gpu_resource_id
            ? uint32_t(first)
            : (SM50_TEXEL_BUFFER_METADATA_SPARSE | uint32_t(ORIGINAL_FORMAT(UAVBuffer->pixelFormat(View))));
        gpu_storage.UAVTexelBuffer.resource_id = buffer_view.gpu_resource_id;
        gpu_storage.UAVTexelBuffer.metadata = ((uint64_t)Slice.elementCount << 32) | low;
        gpu_storage.UAVTexelBuffer.padding[0] = UAVBuffer->current()->gpuAddress();
        gpu_storage.UAVTexelBuffer.padding[1] = UAVBuffer->current()->gpuAddress() + Slice.byteOffset;
      } else {
        gpu_storage.UAVTexelBuffer.resource_id = 0;
        gpu_storage.UAVTexelBuffer.metadata = 0;
        gpu_storage.UAVTexelBuffer.padding[0] = 0;
        gpu_storage.UAVTexelBuffer.padding[1] = 0;
      }
    }
    return S_OK;
  }

  virtual HRESULT
  AddUnorderedAccessView(UINT Index, Buffer *UAVBuffer, BufferSlice Slice, Buffer *Counter, UINT CounterOffsetInBytes) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    auto &cpu_storage = descriptors_[Index];
    cpu_storage.type = ShaderVisibleDescriptorType::UAVBuffer;
    cpu_storage.UAVBuffer.buffer = UAVBuffer;
    cpu_storage.UAVBuffer.slice = Slice;
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      if (UAVBuffer) {
        gpu_storage.UAVBuffer.pointer = UAVBuffer->current()->gpuAddress() + Slice.byteOffset;
        gpu_storage.UAVBuffer.metadata = Slice.byteLength;
        gpu_storage.UAVBuffer.counter_pointer = Counter ? Counter->current()->gpuAddress() + CounterOffsetInBytes : 0;
      } else {
        gpu_storage.UAVBuffer.pointer = device_->GetNullBuffer();
        gpu_storage.UAVBuffer.metadata = 0;
        gpu_storage.UAVBuffer.counter_pointer = 0;
      }
    }
    return S_OK;
  }

  virtual HRESULT AddShaderResourceView(UINT Index, Buffer *Buffer, BufferViewKey View, BufferSlice Slice) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    auto &cpu_storage = descriptors_[Index];
    cpu_storage.type = ShaderVisibleDescriptorType::SRVTexelBuffer;
    cpu_storage.SRVTexelBuffer.buffer = Buffer;
    cpu_storage.SRVTexelBuffer.slice = Slice;
    cpu_storage.SRVTexelBuffer.view = View;
    if (mapped_argument_buffer_) { 
      auto &gpu_storage = mapped_argument_buffer_[Index];
      if (Buffer) {
        auto [buffer_view, first] = Buffer->view_(View, Buffer->current(), Slice.firstElement);
        uint32_t low = buffer_view.gpu_resource_id
            ? uint32_t(first)
            : (SM50_TEXEL_BUFFER_METADATA_SPARSE | uint32_t(ORIGINAL_FORMAT(Buffer->pixelFormat(View))));
        gpu_storage.UAVTexelBuffer.resource_id = buffer_view.gpu_resource_id;
        gpu_storage.UAVTexelBuffer.metadata = ((uint64_t)Slice.elementCount << 32) | low;
        gpu_storage.UAVTexelBuffer.padding[1] = Buffer->current()->gpuAddress() + Slice.byteOffset;
      } else {
        gpu_storage.UAVTexelBuffer.resource_id = 0;
        gpu_storage.UAVTexelBuffer.metadata = 0;
        gpu_storage.UAVTexelBuffer.padding[1] = 0;
      }
    }
    return S_OK;
  }

  virtual HRESULT
  AddAccelerationStructureView(UINT Index, UINT64 VA) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    descriptors_[Index].type = ShaderVisibleDescriptorType::Null;
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.SRVBuffer.pointer = VA;
      gpu_storage.SRVBuffer.metadata = 0;
    }
    return S_OK;
  }

  virtual HRESULT AddShaderResourceView(UINT Index, Buffer *Buffer, BufferSlice Slice) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    auto &cpu_storage = descriptors_[Index];
    cpu_storage.type = ShaderVisibleDescriptorType::SRVBuffer;
    cpu_storage.SRVBuffer.buffer = Buffer;
    cpu_storage.SRVBuffer.slice = Slice;
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      if (Buffer) {
        gpu_storage.SRVBuffer.pointer = Buffer->current()->gpuAddress() + Slice.byteOffset;
        gpu_storage.SRVBuffer.metadata = Slice.byteLength;
      } else {
        gpu_storage.SRVBuffer.pointer = device_->GetNullBuffer();
        gpu_storage.SRVBuffer.metadata = 0;
      }
    }
    return S_OK;
  }

  virtual HRESULT
  AddShaderResourceView(UINT Index, D3D12_SHADER_RESOURCE_VIEW_DESC const *pDesc) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    if (!pDesc)
      return FAIL(E_INVALIDARG);
    auto &cpu_storage = descriptors_[Index];
    cpu_storage.type = ShaderVisibleDescriptorType::Null;
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.ZeroFilled = {{}};
      if (pDesc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
          (pDesc->Format == DXGI_FORMAT_UNKNOWN || pDesc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW))
        gpu_storage.SRVBuffer.pointer = device_->GetNullBuffer();
      else
        AddUnboundTexture(gpu_storage, TextureType(pDesc->ViewDimension), pDesc->Format, false);
    }
    return S_OK;
  }

  virtual HRESULT
  AddUnorderedAccessView(UINT Index, D3D12_UNORDERED_ACCESS_VIEW_DESC const *pDesc) {
    if (Index >= descriptors_.size())
      return FAIL(E_INVALIDARG);
    if (!pDesc)
      return FAIL(E_INVALIDARG);
    auto &cpu_storage = descriptors_[Index];
    cpu_storage.type = ShaderVisibleDescriptorType::Null;
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.ZeroFilled = {{}};
      if (pDesc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
          (pDesc->Format == DXGI_FORMAT_UNKNOWN || pDesc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW))
        gpu_storage.UAVBuffer.pointer = device_->GetNullBuffer();
      else
        // a multisample one is a view of planes, a 2D array (SM50_TEXTURE_MULTISAMPLE_METADATA_PLANE_COUNT)
        AddUnboundTexture(
            gpu_storage,
            pDesc->ViewDimension == UAV_DIMENSION_TEXTURE2DMS || pDesc->ViewDimension == UAV_DIMENSION_TEXTURE2DMSARRAY
                ? WMTTextureType2DArray
                : TextureType(D3D12_SRV_DIMENSION(pDesc->ViewDimension)),
            pDesc->Format, true
        );
    }
    return S_OK;
  }

  // a null texture view's stand-in, of `type` and of the type a shader reads `Format` as
  // (InternalCommandLibrary::UnboundTexture). a texture and a texel buffer descriptor have one layout
  void
  AddUnboundTexture(ShaderVisibleDescriptorGPUStorage &gpu_storage, WMTTextureType type, DXGI_FORMAT Format, bool write) {
    static_assert(sizeof(SRVTextureGPUStorage) == sizeof(UAVTexelBufferGPUStorage));
    MTL_DXGI_FORMAT_DESC format;
    auto pixel = SUCCEEDED(MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format))
                     ? WMTPixelFormat(ORIGINAL_FORMAT(format.PixelFormat))
                     : WMTPixelFormatInvalid;
    auto sample = !IsIntegerFormat(pixel)                       ? SM50_SAMPLE_FLOAT
                  : MTLGetUnsignedIntegerFormat(pixel) == pixel ? SM50_SAMPLE_UINT
                                                                : SM50_SAMPLE_INT;
    auto stand_in = device_->GetLib().UnboundTexture(type, sample, write);
    if (stand_in.fresh) {
      device_->RegisterResidency(stand_in.texture);
      if (stand_in.backing)
        device_->RegisterResidency(stand_in.backing);
    }
    gpu_storage.SRVTexture.resource_id = stand_in.id;
    gpu_storage.SRVTexture.metadata = SM50_TEXTURE_METADATA_UNBOUND;
  }

  virtual ShaderVisibleDescriptorCPUStorage const &
  GetDescriptor(UINT Index) {
    return descriptors_[Index];
  }

  static std::tuple<MTLD3D12DescriptorHeapImpl *, UINT>
  Find(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
    auto [heap, index] = GetShaderVisibleDescriptorHeap(pDevice, Handle);
    return {static_cast<MTLD3D12DescriptorHeapImpl *>(heap), index};
  }

  // a run of descriptors is its bytes: what shaders read, and what ClearUnorderedAccessView reads of a view
  void
  CopyTo(UINT From, MTLD3D12DescriptorHeapImpl *pHeapTo, UINT DescriptorTo, UINT CopyCount) {
    static_assert(
        std::is_trivially_copyable_v<ShaderVisibleDescriptorCPUStorage> &&
        std::is_trivially_copyable_v<ShaderVisibleDescriptorGPUStorage>
    );
    if (!Holds(From, CopyCount) || !pHeapTo->Holds(DescriptorTo, CopyCount))
      return;
    memcpy(&pHeapTo->descriptors_[DescriptorTo], &descriptors_[From], CopyCount * sizeof(descriptors_[0]));
    memcpy(
        &pHeapTo->mapped_argument_buffer_[DescriptorTo], &mapped_argument_buffer_[From],
        CopyCount * sizeof(mapped_argument_buffer_[0])
    );
  }

  // whether the heap has `Count` descriptors from `First`, and any: a run Direct3D defines
  bool
  Holds(UINT First, UINT Count) {
    return Count && uint64_t(First) + Count <= descriptors_.size();
  }
};

class MTLD3D12RenderTargetDescriptorHeapImpl final : public MTLD3D12Pageable<MTLD3D12RenderTargetDescriptorHeap> {

  D3D12_DESCRIPTOR_HEAP_DESC desc_;

  std::vector<MTL_RENDER_TARGET_DESC> render_targets_;

public:
  MTLD3D12RenderTargetDescriptorHeapImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12RenderTargetDescriptorHeap>(pDevice) {}

  HRESULT
  Initialize(const D3D12_DESCRIPTOR_HEAP_DESC *pDesc) {
    if (!pDesc)
      return FAIL(E_INVALIDARG);
    desc_ = *pDesc;
    switch (pDesc->Type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV: {
      if (pDesc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
        return FAIL(E_INVALIDARG);
      render_targets_.resize(pDesc->NumDescriptors);
      break;
    }
    default:
      return FAIL(E_INVALIDARG);
    }
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12DescriptorHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12DescriptorHeap), riid)) {
      WARN("D3D12DescriptorHeap: Unknown interface query ", str::format(riid));
    }

    return MTLD3D12Pageable::QueryInterface(riid, ppvObject);
  }

  virtual D3D12_DESCRIPTOR_HEAP_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_DESCRIPTOR_HEAP_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  }

  virtual D3D12_CPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetCPUDescriptorHandleForHeapStart(D3D12_CPU_DESCRIPTOR_HANDLE *__ret) {
    *__ret = GetRenderTargetDescriptor(this, 0);
    return __ret;
  }

  virtual D3D12_GPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetGPUDescriptorHandleForHeapStart(D3D12_GPU_DESCRIPTOR_HANDLE *__ret) {
    __ret->ptr = 0;
    return __ret;
  }

  virtual HRESULT
  AddRenderTarget(UINT Index, MTL_RENDER_TARGET_DESC const *pDesc) {
    if (Index >= render_targets_.size())
      return FAIL(E_INVALIDARG);
    if (pDesc)
      render_targets_[Index] = *pDesc;
    else
      render_targets_[Index] = {};
    return S_OK;
  }

  virtual MTL_RENDER_TARGET_DESC
  GetRenderTarget(UINT Index) {
    return render_targets_[Index];
  }

  static std::tuple<MTLD3D12RenderTargetDescriptorHeapImpl *, UINT>
  Find(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
    auto [heap, index] = GetRenderTargetHeap(pDevice, Handle);
    return {static_cast<MTLD3D12RenderTargetDescriptorHeapImpl *>(heap), index};
  }

  void
  CopyTo(UINT From, MTLD3D12RenderTargetDescriptorHeapImpl *pHeapTo, UINT DescriptorTo, UINT CopyCount) {
    if (uint64_t(From) + CopyCount > render_targets_.size() ||
        uint64_t(DescriptorTo) + CopyCount > pHeapTo->render_targets_.size())
      return;
    std::copy_n(render_targets_.begin() + From, CopyCount, pHeapTo->render_targets_.begin() + DescriptorTo);
  }
};

struct SamplerGPUStorage {
  uint64_t sampler;
  uint64_t cube_sampler;
  uint64_t metadata;
  uint64_t border;
};

static_assert(sizeof(SamplerGPUStorage) == sizeof(SM50_SAMPLER_BORDER));

class MTLD3D12SamplerDescriptorHeapImpl final : public MTLD3D12Pageable<MTLD3D12SamplerDescriptorHeap> {

  D3D12_DESCRIPTOR_HEAP_DESC desc_;

  std::vector<Rc<Sampler>> samplers_;

  Rc<Buffer> buffer_;
  SamplerGPUStorage *mapped_argument_buffer_ = nullptr;
  uint64_t argument_buffer_gpu_address_ = 0;
  // the descriptors' borders follow them in the same memory
  SM50_SAMPLER_BORDER *borders_ = nullptr;

  // where shaders find a descriptor's border, when it has one and the heap is one they read
  uint64_t
  BorderAddress(UINT Index) {
    return borders_[Index].white_sampler && argument_buffer_gpu_address_
               ? argument_buffer_gpu_address_ + (uintptr_t)&borders_[Index] - (uintptr_t)mapped_argument_buffer_
               : 0;
  }

  void
  SetBorder(UINT Index, const SM50_SAMPLER_BORDER &Border) {
    borders_[Index] = Border;
    mapped_argument_buffer_[Index].border = BorderAddress(Index);
  }

public:
  MTLD3D12SamplerDescriptorHeapImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12SamplerDescriptorHeap>(pDevice) {}

  HRESULT
  Initialize(const D3D12_DESCRIPTOR_HEAP_DESC *pDesc) {
    if (!pDesc)
      return FAIL(E_INVALIDARG);
    desc_ = *pDesc;
    switch (pDesc->Type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: {
      break;
    }
    default:
      return FAIL(E_INVALIDARG);
    }
    samplers_.resize(pDesc->NumDescriptors);

    if (pDesc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
      buffer_ = new Buffer(samplers_.size() * 2 * sizeof(SamplerGPUStorage), device_->GetMTLDevice());

      Flags<BufferAllocationFlag> flags;
#ifdef __i386__
      IMPLEMENT_ME
#endif
      buffer_->rename(buffer_->allocate(flags));
      mapped_argument_buffer_ = reinterpret_cast<SamplerGPUStorage *>(buffer_->current()->mappedMemory(0));
      argument_buffer_gpu_address_ = buffer_->current()->gpuAddress();
      // FIXME: is residency required for descriptor heap? Should be the case for Metal 4
      device_->RegisterResidencyAndVA(buffer_->current());
    } else {
      mapped_argument_buffer_ =
          reinterpret_cast<SamplerGPUStorage *>(calloc(samplers_.size(), 2 * sizeof(SamplerGPUStorage)));
      if (!mapped_argument_buffer_)
        return FAIL(E_OUTOFMEMORY);
    }
    borders_ = reinterpret_cast<SM50_SAMPLER_BORDER *>(mapped_argument_buffer_ + samplers_.size());

    // Direct3D leaves a descriptor nothing has written undefined. a sampler of no Metal sampler state is not one a
    // shader can sample through, so every descriptor starts as the sampler Direct3D 11 has by default
    // (D3D11_SAMPLER_DESC): linear filters, clamped addresses, no comparison and every LOD
    if (!samplers_.empty()) {
      const D3D12_SAMPLER_DESC unwritten{
          D3D12_FILTER_MIN_MAG_MIP_LINEAR,
          D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
          D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
          D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
          0.0f,
          1,
          D3D12_COMPARISON_FUNC_NEVER,
          {1.0f, 1.0f, 1.0f, 1.0f},
          -D3D12_FLOAT32_MAX,
          D3D12_FLOAT32_MAX
      };
      HRESULT hr = AddSampler(0, &unwritten, false);
      if (FAILED(hr))
        return hr;
      std::fill(samplers_.begin() + 1, samplers_.end(), samplers_[0]);
      std::fill_n(mapped_argument_buffer_ + 1, samplers_.size() - 1, mapped_argument_buffer_[0]);
    }

    return S_OK;
  };

  ~MTLD3D12SamplerDescriptorHeapImpl() {
    if (buffer_) {
      // as the descriptor heap's (~MTLD3D12DescriptorHeapImpl)
      device_->UnregisterVA(buffer_->current());
      EndAfterWorkInFlight(device_, [device = device_, buffer = std::move(buffer_)] {
        if (!buffer->current()->flags().test(BufferAllocationFlag::AllocatedOnHeap))
          device->UnregisterResidency(buffer->current()->buffer());
      });
    } else {
      free(mapped_argument_buffer_);
    }
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12DescriptorHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12DescriptorHeap), riid)) {
      WARN("D3D12DescriptorHeap: Unknown interface query ", str::format(riid));
    }

    return MTLD3D12Pageable::QueryInterface(riid, ppvObject);
  }

  virtual D3D12_DESCRIPTOR_HEAP_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_DESCRIPTOR_HEAP_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  }

  virtual D3D12_CPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetCPUDescriptorHandleForHeapStart(D3D12_CPU_DESCRIPTOR_HANDLE *__ret) {
    *__ret = GetSamplerDescriptor(this, 0);
    return __ret;
  }

  virtual D3D12_GPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetGPUDescriptorHandleForHeapStart(D3D12_GPU_DESCRIPTOR_HANDLE *__ret) {
    __ret->ptr = argument_buffer_gpu_address_;
    return __ret;
  }


  virtual HRESULT
  AddSampler(UINT Index, const D3D12_SAMPLER_DESC *pDesc, bool IntegerBorder) {
    if (!pDesc)
      return FAIL(E_INVALIDARG);
    if (Index >= samplers_.size())
      return FAIL(E_INVALIDARG);

    MTLD3D12CachedSampler cached;
    HRESULT hr = GetSampler(device_, *pDesc, cached, IntegerBorder);
    // Metal made no sampler state: the descriptor keeps the sampler it had
    if (FAILED(hr))
      return hr;
    auto &sampler = cached.sampler;
    // MULLION_D3D12_MINMAX_FILTER=0 leaves the minimum and maximum filters' emulation out of pipelines (A/B runs): such
    // samplers then filter as Metal's do
    static const bool minmax_filter = env::getEnvVar("MULLION_D3D12_MINMAX_FILTER") != "0";
    auto emulations = minmax_filter ? cached.emulations : cached.emulations & ~uint64_t(SM50_SHADER_FLAG_NO_MINMAX_FILTER);
    if (emulations & ~device_->sampler_emulations)
      device_->sampler_emulations |= emulations;
    if (trace::On(trace::Shader) &&
        (cached.emulations || (D3D12_DECODE_IS_ANISOTROPIC_FILTER(pDesc->Filter) && pDesc->MipLODBias != 0)))
      TraceSampler(*pDesc, cached.emulations & SM50_SHADER_FLAG_NO_CUSTOM_BORDER);
    samplers_[Index] = sampler;
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.sampler = sampler->sampler_state_handle;
      gpu_storage.cube_sampler = sampler->sampler_state_cube_handle;
      gpu_storage.metadata = sampler->metadata;
      SM50_SAMPLER_BORDER border{sampler->sampler_state_white_handle, sampler->integer_border};
      std::copy_n(sampler->border_color, 4, border.color);
      SetBorder(Index, border);
    }

    return S_OK;
  }

  static std::tuple<MTLD3D12SamplerDescriptorHeapImpl *, UINT>
  Find(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
    auto [heap, index] = GetSamplerDescriptorHeap(pDevice, Handle);
    return {static_cast<MTLD3D12SamplerDescriptorHeapImpl *>(heap), index};
  }

  // a run of samplers is its bytes and its borders', but for each border's address, which is of the heap it is in
  void
  CopyTo(UINT From, MTLD3D12SamplerDescriptorHeapImpl *pHeapTo, UINT DescriptorTo, UINT CopyCount) {
    if (uint64_t(From) + CopyCount > samplers_.size() || uint64_t(DescriptorTo) + CopyCount > pHeapTo->samplers_.size())
      return;
    std::copy_n(samplers_.begin() + From, CopyCount, pHeapTo->samplers_.begin() + DescriptorTo);
    std::copy_n(mapped_argument_buffer_ + From, CopyCount, pHeapTo->mapped_argument_buffer_ + DescriptorTo);
    std::copy_n(borders_ + From, CopyCount, pHeapTo->borders_ + DescriptorTo);
    for (UINT i = DescriptorTo; i < DescriptorTo + CopyCount; i++)
      pHeapTo->mapped_argument_buffer_[i].border = pHeapTo->BorderAddress(i);
  }
};

// CopyDescriptors between two heaps of a type: each run that lies in one source range and one destination range
template <typename Heap>
static void
CopyRuns(
    MTLD3D12Device *pDevice, UINT DstRangeCount, const D3D12_CPU_DESCRIPTOR_HANDLE *DstRangeStarts,
    const UINT *DstRangeSizes, UINT SrcRangeCount, const D3D12_CPU_DESCRIPTOR_HANDLE *SrcRangeStarts,
    const UINT *SrcRangeSizes
) {
  UINT dst_range = 0, dst_done = 0, src_range = 0, src_done = 0;
  while (dst_range < DstRangeCount && src_range < SrcRangeCount) {
    UINT dst_size = DstRangeSizes ? DstRangeSizes[dst_range] : 1;
    UINT src_size = SrcRangeSizes ? SrcRangeSizes[src_range] : 1;
    UINT count = std::min(dst_size - dst_done, src_size - src_done);

    auto [dst_heap, dst_first] = Heap::Find(pDevice, DstRangeStarts[dst_range]);
    auto [src_heap, src_first] = Heap::Find(pDevice, SrcRangeStarts[src_range]);
    src_heap->CopyTo(src_first + src_done, dst_heap, dst_first + dst_done, count);

    dst_done += count;
    src_done += count;
    if (dst_done >= dst_size) {
      ++dst_range;
      dst_done = 0;
    }
    if (src_done >= src_size) {
      ++src_range;
      src_done = 0;
    }
  }
}

void
CopyDescriptors(
    MTLD3D12Device *pDevice, UINT DstDescriptorRangeCount, const D3D12_CPU_DESCRIPTOR_HANDLE *DstDescriptorRangeOffsets,
    const UINT *DstDescriptorRangeSizes, UINT SrcDescriptorRangeCount,
    const D3D12_CPU_DESCRIPTOR_HANDLE *SrcDescriptorRangeOffsets, const UINT *SrcDescriptorRangeSizes,
    D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType
) {
  switch (DescriptorHeapType) {
  case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV:
    return CopyRuns<MTLD3D12DescriptorHeapImpl>(
        pDevice, DstDescriptorRangeCount, DstDescriptorRangeOffsets, DstDescriptorRangeSizes, SrcDescriptorRangeCount,
        SrcDescriptorRangeOffsets, SrcDescriptorRangeSizes
    );
  case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER:
    return CopyRuns<MTLD3D12SamplerDescriptorHeapImpl>(
        pDevice, DstDescriptorRangeCount, DstDescriptorRangeOffsets, DstDescriptorRangeSizes, SrcDescriptorRangeCount,
        SrcDescriptorRangeOffsets, SrcDescriptorRangeSizes
    );
  case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
  case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
    return CopyRuns<MTLD3D12RenderTargetDescriptorHeapImpl>(
        pDevice, DstDescriptorRangeCount, DstDescriptorRangeOffsets, DstDescriptorRangeSizes, SrcDescriptorRangeCount,
        SrcDescriptorRangeOffsets, SrcDescriptorRangeSizes
    );
  default:
    return;
  }
}

HRESULT
CreateDescriptorHeap(
    MTLD3D12Device *pDevice, const D3D12_DESCRIPTOR_HEAP_DESC *pDesc, REFIID riid, void **ppDescriptorHeap
) {
  InitReturnPtr(ppDescriptorHeap);
  if (!pDesc)
    return FAIL(E_INVALIDARG);
  if (pDesc->NumDescriptors >> EMBEDDED_DESCRIPTOR_HANDLE::kDescriptorBits) {
    ERR("CreateDescriptorHeap: ", pDesc->NumDescriptors, " descriptors of type ", pDesc->Type, " are too many");
    return E_INVALIDARG;
  }
  switch (pDesc->Type) {
  case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: {
    auto descriptor_heap = Com(new MTLD3D12DescriptorHeapImpl(pDevice));
    HRESULT hr = descriptor_heap->Initialize(pDesc);
    if (FAILED(hr))
      return hr;
    if (!ppDescriptorHeap)
      return S_FALSE;
    return descriptor_heap->QueryInterface(riid, ppDescriptorHeap);
  }
  case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: {
    auto sampler_heap = Com(new MTLD3D12SamplerDescriptorHeapImpl(pDevice));
    HRESULT hr = sampler_heap->Initialize(pDesc);
    if (FAILED(hr))
      return hr;
    if (!ppDescriptorHeap)
      return S_FALSE;
    return sampler_heap->QueryInterface(riid, ppDescriptorHeap);
  }
  case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
  case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: {
    auto descriptor_heap = Com(new MTLD3D12RenderTargetDescriptorHeapImpl(pDevice));
    HRESULT hr = descriptor_heap->Initialize(pDesc);
    if (FAILED(hr))
      return hr;
    if (!ppDescriptorHeap)
      return S_FALSE;
    return descriptor_heap->QueryInterface(riid, ppDescriptorHeap);
  }
  default:
    break;
  }
  return FAIL(E_INVALIDARG);
}

} // namespace mullion