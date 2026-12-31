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

#pragma once
#include "d3d12.h"
#include "mullion_buffer.hpp"
#include "mullion_clear_regions.hpp"
#include "mullion_texture.hpp"
#include "util_math.hpp"
#include <algorithm>
#include <bit>
#include <cstdint>

namespace mullion {

// what a CPU descriptor handle says: the heap and the descriptor's index in it. a step of kDescriptorStep is the next one
constexpr unsigned kDescriptorStepBits = 5;
constexpr UINT kDescriptorStep = 1u << kDescriptorStepBits;

#ifdef _WIN64

// a heap is aligned to a page and a user address has 47 bits, which leaves the heap's bits; consecutive descriptors'
// handles differ in the bits above the low ones, and the descriptor's index has the rest
constexpr unsigned kDescriptorAddressBits = 47,
                   kDescriptorHeapBits = kDescriptorAddressBits - std::countr_zero(unsigned(MULLION_PAGE_SIZE)),
                   kDescriptorIndexBits = 64 - kDescriptorStepBits - kDescriptorHeapBits;

class alignas(MULLION_PAGE_SIZE) DescriptorHandles : public ID3D12DescriptorHeap {
public:
  D3D12_CPU_DESCRIPTOR_HANDLE
  FirstHandle() const {
    return {reinterpret_cast<SIZE_T>(this) >> (kDescriptorAddressBits - kDescriptorHeapBits)
            << (kDescriptorStepBits + kDescriptorIndexBits)};
  }

  static std::pair<DescriptorHandles *, UINT>
  Find(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    auto heap = handle.ptr >> (kDescriptorStepBits + kDescriptorIndexBits)
                                  << (kDescriptorAddressBits - kDescriptorHeapBits);
    return {reinterpret_cast<DescriptorHandles *>(heap),
            UINT(handle.ptr >> kDescriptorStepBits & ((SIZE_T(1) << kDescriptorIndexBits) - 1))};
  }

protected:
  void NameHandles(const void *, SIZE_T) {}
  void ForgetHandles() {}
};

#else

// 32 bits do not hold an address and an index: a handle is an address in the heap's own storage, which has at least
// kDescriptorStep bytes a descriptor and shares no page, and the page says whose it is. a program may hold a handle one
// past a heap's end or into a heap that is gone, as long as it names no descriptor by it: only using one looks it up
constexpr unsigned kDescriptorIndexBits = 24;

class DescriptorHandles : public ID3D12DescriptorHeap {
  static constexpr SIZE_T kPages = (UINT64(1) << 32) / MULLION_PAGE_SIZE;
  static inline DescriptorHandles *owners_[kPages];
  SIZE_T first_ = 0, bytes_ = 0;

  void
  Own(DescriptorHandles *owner) {
    std::fill(
        owners_ + first_ / MULLION_PAGE_SIZE, owners_ + align(uint64_t(first_) + bytes_, MULLION_PAGE_SIZE) / MULLION_PAGE_SIZE,
        owner
    );
  }

public:
  D3D12_CPU_DESCRIPTOR_HANDLE
  FirstHandle() const {
    return {first_};
  }

  static std::pair<DescriptorHandles *, UINT>
  Find(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    auto heap = owners_[handle.ptr / MULLION_PAGE_SIZE];
    return {heap, heap ? UINT(handle.ptr - heap->first_) >> kDescriptorStepBits : 0};
  }

protected:
  // `storage` is the heap's until ForgetHandles
  void
  NameHandles(const void *storage, SIZE_T bytes) {
    first_ = reinterpret_cast<SIZE_T>(storage);
    bytes_ = bytes;
    Own(this);
  }

  // before the storage is freed, which another heap may have at once
  void ForgetHandles() { Own(nullptr); }
};

#endif

enum class ShaderVisibleDescriptorType {
  Null,
  SRVTexture,
  ConstantBuffer,
  UAVTexture,
  UAVTexelBuffer,
  UAVBuffer,
  SRVTexelBuffer,
  SRVBuffer,
};

struct UAVTextureCPUStorage {
  Texture *texture = nullptr;
  TextureViewKey view{};
  UINT first_slice = 0;
  UINT slice_count = 0;
};

struct UAVTexelBufferCPUStorage {
  Buffer *buffer;
  uint64_t firstElement;
  UINT elementCount;
  uint32_t viewIndex;

  // typed buffer descriptors always come from Buffer::createView
  BufferViewKey
  view() const {
    return {viewIndex, std::nullopt};
  }
};

struct UAVBufferCPUStorage {
  Buffer *buffer;
  BufferClearRange range;
};

// only UAV clears read CPU metadata. copies of all other views use the shader's own descriptor.
struct ShaderVisibleDescriptorCPUStorage {
  ShaderVisibleDescriptorType type;
  union {
    UAVTextureCPUStorage UAVTexture;
    UAVTexelBufferCPUStorage UAVTexelBuffer;
    UAVBufferCPUStorage UAVBuffer;
  };

  ShaderVisibleDescriptorCPUStorage() : type(ShaderVisibleDescriptorType::Null) {}
};

class MTLD3D12DescriptorHeap : public DescriptorHandles {
public:
  virtual HRESULT AddShaderResourceView(
      UINT Index, Texture *Texture, TextureViewKey View, FLOAT ResourceMinLODClamp, std::array<float, 2> BorderRange,
      bool Multisample
  ) = 0;

  virtual HRESULT AddConstantBufferView(UINT Index, UINT64 VA, UINT32 SizeInBytes) = 0;

  // an acceleration structure is its memory's address, where shaders find its header
  virtual HRESULT AddAccelerationStructureView(UINT Index, UINT64 VA) = 0;

  // FirstWSlice and WSize: a 3D view's W range, which the shader applies (a Metal view cannot select it).
  // MinMipFeedback: a sampler feedback map of that kind, which records LODs before their clamps
  virtual HRESULT AddUnorderedAccessView(
      UINT Index, Texture *Texture, TextureViewKey View, UINT FirstWSlice, UINT WSize, bool MinMipFeedback = false
  ) = 0;

  virtual HRESULT AddUnorderedAccessView(UINT Index, Buffer *Buffer, BufferViewKey View, BufferSlice Slice) = 0;

  virtual HRESULT AddUnorderedAccessView(
      UINT Index, Buffer *UAVBuffer, BufferClearRange Range, Buffer *Counter, UINT CounterOffsetInBytes
  ) = 0;

  virtual HRESULT AddShaderResourceView(UINT Index, Buffer *Buffer, BufferViewKey View, BufferSlice Slice) = 0;

  virtual HRESULT AddShaderResourceView(UINT Index, Buffer *Buffer, BufferSlice Slice) = 0;

  virtual HRESULT AddShaderResourceView(UINT Index, D3D12_SHADER_RESOURCE_VIEW_DESC const *pDesc) = 0;

  virtual HRESULT AddUnorderedAccessView(UINT Index, D3D12_UNORDERED_ACCESS_VIEW_DESC const *pDesc) = 0;

  virtual ShaderVisibleDescriptorCPUStorage const &GetDescriptor(UINT Index) = 0;
};

class MTLD3D12SamplerDescriptorHeap : public DescriptorHandles {
public:
  // `IntegerBorder`: as GetSampler takes it
  virtual HRESULT AddSampler(UINT Index, const D3D12_SAMPLER_DESC *Desc, bool IntegerBorder = false) = 0;
  virtual unsigned Emulations(uint64_t table, uint64_t slots) = 0;
};

struct MTL_RENDER_TARGET_DESC {
  Texture *Texture;
  TextureViewKey View;
  UINT Width;
  UINT Height;
  UINT DepthPlane;
  UINT RenderTargetArrayLength;
  UINT Flags;
  DXGI_FORMAT DepthFormat = DXGI_FORMAT_UNKNOWN;
  // the view's format with the channels it stores, which its view does not swizzle
  WMTPixelFormat Format = WMTPixelFormatInvalid;
  bool operator==(const MTL_RENDER_TARGET_DESC &) const = default;
};

class MTLD3D12RenderTargetDescriptorHeap : public DescriptorHandles {
public:
  virtual HRESULT AddRenderTarget(UINT Index, MTL_RENDER_TARGET_DESC const *pDesc) = 0;
  virtual MTL_RENDER_TARGET_DESC GetRenderTarget(UINT Index) = 0;
};

class MTLD3D12Device;

// ID3D12Device::CopyDescriptors between heaps of `DescriptorHeapType`: the source ranges' descriptors in order, to
// the destination ranges in order, where a range without sizes is one descriptor
void CopyDescriptors(
    MTLD3D12Device *pDevice, UINT DstDescriptorRangeCount, const D3D12_CPU_DESCRIPTOR_HANDLE *DstDescriptorRangeOffsets,
    const UINT *DstDescriptorRangeSizes, UINT SrcDescriptorRangeCount,
    const D3D12_CPU_DESCRIPTOR_HANDLE *SrcDescriptorRangeOffsets, const UINT *SrcDescriptorRangeSizes,
    D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType
);

} // namespace mullion