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

#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>
#include <cstdint>
#include <type_traits>

namespace mullion {

// the installed headers lack these 1.2 ABI types (DirectX-Headers, d3d12.h): 1.1 parameters, sampler flags appended
constexpr auto RootSignatureVersion12 = D3D_ROOT_SIGNATURE_VERSION(3);
struct StaticSamplerDesc1 {
  D3D12_STATIC_SAMPLER_DESC Desc;
  uint32_t Flags;
};
struct RootSignatureDesc2 {
  UINT NumParameters;
  const D3D12_ROOT_PARAMETER1 *pParameters;
  UINT NumStaticSamplers;
  const StaticSamplerDesc1 *pStaticSamplers;
  D3D12_ROOT_SIGNATURE_FLAGS Flags;
};
struct VersionedRootSignatureDesc2 {
  D3D_ROOT_SIGNATURE_VERSION Version;
  RootSignatureDesc2 Desc_1_2;
};
static_assert(sizeof(VersionedRootSignatureDesc2) == sizeof(D3D12_VERSIONED_ROOT_SIGNATURE_DESC));

struct RawRootSignatureDesc {
  uint32_t Version;
  uint32_t NumParameters;
  uint32_t RootParametersOffset;
  uint32_t NumStaticSamplers;
  uint32_t StaticSamplersOffset;
  uint32_t Flags;
};

struct RawRootParameter {
  uint32_t ParameterType;
  uint32_t ShaderVisibility;
  uint32_t PayloadOffset;
};

struct RawRootDescriptorTable {
  uint32_t NumDescriptorRanges;
  uint32_t DescriptorRangesOffset;
};

template <typename TO, typename FROM>
void
SetFlag(TO *A, const FROM *B) {}

template <>
inline void
SetFlag(D3D12_ROOT_DESCRIPTOR1 *A, const D3D12_ROOT_DESCRIPTOR *B) {
  A->Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
};

template <>
inline void
SetFlag(D3D12_ROOT_DESCRIPTOR1 *A, const D3D12_ROOT_DESCRIPTOR1 *B) {
  A->Flags = B->Flags;
};

template <>
inline void
SetFlag(D3D12_DESCRIPTOR_RANGE1 *A, const D3D12_DESCRIPTOR_RANGE *B) {
  if (B->RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
    A->Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
  else
    A->Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
};

template <>
inline void
SetFlag(D3D12_DESCRIPTOR_RANGE1 *A, const D3D12_DESCRIPTOR_RANGE1 *B) {
  A->Flags = B->Flags;
};

template <typename T> struct GetType {
  using ROOT_PARAMETER = std::decay_t<decltype(std::declval<T>().pParameters[0])>;
  using ROOT_DESCRIPTOR = decltype(std::declval<T>().pParameters[0].Descriptor);
  using DESCRIPTOR_RANGE =
      std::decay_t<decltype(std::declval<T>().pParameters[0].DescriptorTable.pDescriptorRanges[0])>;
  using STATIC_SAMPLER = std::decay_t<decltype(std::declval<T>().pStaticSamplers[0])>;
};

class RootSignatureDeserializer {
public:
  RootSignatureDeserializer() = default;
  RootSignatureDeserializer(const RootSignatureDeserializer &) = delete;
  RootSignatureDeserializer &operator=(const RootSignatureDeserializer &) = delete;
  RootSignatureDeserializer(RootSignatureDeserializer &&) noexcept = default;
  RootSignatureDeserializer &operator=(RootSignatureDeserializer &&) noexcept = default;

  template <typename T>
  T *
  AllocateBuffer(size_t Count, size_t Size = sizeof(T)) {
    if (Count == 0 || Size == 0 || Count > SIZE_MAX / Size)
      return nullptr;
    Allocation allocation(std::malloc(Size * Count));
    auto *ptr = static_cast<T *>(allocation.get());
    if (allocation)
      allocations_.push_back(std::move(allocation));
    return ptr;
  }

  template <typename ROOT_SIGNATURE_DESC>
  HRESULT
  DeserializeVersionedRootSignatureImpl(ROOT_SIGNATURE_DESC &Output, SIZE_T DataSize) {
    using ROOT_PARAMETER = GetType<ROOT_SIGNATURE_DESC>::ROOT_PARAMETER;
    using ROOT_DESCRIPTOR = GetType<ROOT_SIGNATURE_DESC>::ROOT_DESCRIPTOR;
    using DESCRIPTOR_RANGE = GetType<ROOT_SIGNATURE_DESC>::DESCRIPTOR_RANGE;
    using STATIC_SAMPLER = GetType<ROOT_SIGNATURE_DESC>::STATIC_SAMPLER;

    // offsets are DWORD-aligned; division checks counts without overflowing (DXC, DxilRootSignatureSerializer.cpp)
    auto contains = [DataSize](uint32_t Offset, size_t Count, size_t Stride) {
      return Offset % alignof(uint32_t) == 0 && Offset <= DataSize && Count <= (DataSize - Offset) / Stride;
    };
    if (!contains(raw_root_sig_->RootParametersOffset, raw_root_sig_->NumParameters, sizeof(RawRootParameter)) ||
        !contains(raw_root_sig_->StaticSamplersOffset, raw_root_sig_->NumStaticSamplers, sizeof(STATIC_SAMPLER)))
      return E_INVALIDARG;

    Output.Flags = (D3D12_ROOT_SIGNATURE_FLAGS)raw_root_sig_->Flags;
    /* Root Parameters */
    auto Parameters = (const RawRootParameter *)((char *)raw_root_sig_ + raw_root_sig_->RootParametersOffset);
    auto pParameters = AllocateBuffer<ROOT_PARAMETER>(raw_root_sig_->NumParameters);
    if (raw_root_sig_->NumParameters && !pParameters)
      return E_OUTOFMEMORY;
    for (unsigned i = 0; i < raw_root_sig_->NumParameters; i++) {
      ROOT_PARAMETER &ParameterOut = pParameters[i];
      auto RootParameter = Parameters[i];
      auto ParameterType = RootParameter.ParameterType;
      auto ShaderVisibility = (D3D12_SHADER_VISIBILITY)RootParameter.ShaderVisibility;
      ParameterOut.ParameterType = (D3D12_ROOT_PARAMETER_TYPE)ParameterType;
      ParameterOut.ShaderVisibility = ShaderVisibility;
      switch (ParameterType) {
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
        if (!contains(RootParameter.PayloadOffset, 1, sizeof(RawRootDescriptorTable)))
          return E_INVALIDARG;
        auto Table = (const RawRootDescriptorTable *)((char *)raw_root_sig_ + RootParameter.PayloadOffset);
        if (!contains(Table->DescriptorRangesOffset, Table->NumDescriptorRanges, sizeof(DESCRIPTOR_RANGE)))
          return E_INVALIDARG;
        ParameterOut.DescriptorTable.NumDescriptorRanges = Table->NumDescriptorRanges;
        auto Ranges = (DESCRIPTOR_RANGE *)((char *)raw_root_sig_ + Table->DescriptorRangesOffset);
        ParameterOut.DescriptorTable.pDescriptorRanges = Ranges;

        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
        if (!contains(RootParameter.PayloadOffset, 1, sizeof(D3D12_ROOT_CONSTANTS)))
          return E_INVALIDARG;
        ParameterOut.Constants = *(D3D12_ROOT_CONSTANTS *)((char *)raw_root_sig_ + RootParameter.PayloadOffset);
        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_CBV:
      case D3D12_ROOT_PARAMETER_TYPE_SRV:
      case D3D12_ROOT_PARAMETER_TYPE_UAV: {
        if (!contains(RootParameter.PayloadOffset, 1, sizeof(ROOT_DESCRIPTOR)))
          return E_INVALIDARG;
        ParameterOut.Descriptor = *(ROOT_DESCRIPTOR *)((char *)raw_root_sig_ + RootParameter.PayloadOffset);
        break;
      }
      default:
        return E_INVALIDARG;
      }
    }
    Output.NumParameters = raw_root_sig_->NumParameters;
    Output.pParameters = pParameters;

    /* Static Samplers */
    Output.NumStaticSamplers = raw_root_sig_->NumStaticSamplers;
    Output.pStaticSamplers =
        Output.NumStaticSamplers
            ? (const STATIC_SAMPLER *)((char *)raw_root_sig_ + raw_root_sig_->StaticSamplersOffset)
            : nullptr;

    return S_OK;
  };

  template <typename ROOT_SIGNATURE_DESC_FROM, typename ROOT_SIGNATURE_DESC_TO>
  HRESULT
  ConvertVersionedRootSignature(ROOT_SIGNATURE_DESC_FROM &From, ROOT_SIGNATURE_DESC_TO &To) {
    using ROOT_PARAMETER_TO = GetType<ROOT_SIGNATURE_DESC_TO>::ROOT_PARAMETER;
    using DESCRIPTOR_RANGE_TO = GetType<ROOT_SIGNATURE_DESC_TO>::DESCRIPTOR_RANGE;
    using STATIC_SAMPLER_FROM = GetType<ROOT_SIGNATURE_DESC_FROM>::STATIC_SAMPLER;
    using STATIC_SAMPLER_TO = GetType<ROOT_SIGNATURE_DESC_TO>::STATIC_SAMPLER;

    auto pParametersTo = AllocateBuffer<ROOT_PARAMETER_TO>(From.NumParameters);
    if (From.NumParameters && !pParametersTo)
      return E_OUTOFMEMORY;

    To.Flags = From.Flags;
    To.NumParameters = From.NumParameters;
    To.pParameters = pParametersTo;
    To.NumStaticSamplers = From.NumStaticSamplers;
    if constexpr (std::is_same_v<STATIC_SAMPLER_FROM, STATIC_SAMPLER_TO>) {
      To.pStaticSamplers = From.pStaticSamplers;
    } else {
      auto samplers = AllocateBuffer<STATIC_SAMPLER_TO>(From.NumStaticSamplers);
      if (From.NumStaticSamplers && !samplers)
        return E_OUTOFMEMORY;
      for (unsigned i = 0; i < From.NumStaticSamplers; i++) {
        samplers[i] = {};
        // CD3DX12_STATIC_SAMPLER_DESC1 copies the common fields and initializes added flags to NONE
        memcpy(&samplers[i], &From.pStaticSamplers[i], sizeof(D3D12_STATIC_SAMPLER_DESC));
      }
      To.pStaticSamplers = samplers;
    }

    for (unsigned i = 0; i < From.NumParameters; i++) {
      const auto &ParameterFrom = From.pParameters[i];
      auto &ParameterTo = pParametersTo[i];
      ParameterTo.ParameterType = ParameterFrom.ParameterType;
      ParameterTo.ShaderVisibility = ParameterFrom.ShaderVisibility;
      switch (ParameterFrom.ParameterType) {
      case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
        ParameterTo.DescriptorTable.NumDescriptorRanges = ParameterFrom.DescriptorTable.NumDescriptorRanges;

        auto pRanges = AllocateBuffer<DESCRIPTOR_RANGE_TO>(ParameterTo.DescriptorTable.NumDescriptorRanges);
        if (ParameterTo.DescriptorTable.NumDescriptorRanges && !pRanges)
          return E_OUTOFMEMORY;
        ParameterTo.DescriptorTable.pDescriptorRanges = pRanges;

        for (unsigned j = 0; j < ParameterTo.DescriptorTable.NumDescriptorRanges; j++) {
          const auto &RangeFrom = ParameterFrom.DescriptorTable.pDescriptorRanges[j];
          auto &RangeTo = pRanges[j];
          RangeTo.OffsetInDescriptorsFromTableStart = RangeFrom.OffsetInDescriptorsFromTableStart;
          RangeTo.NumDescriptors = RangeFrom.NumDescriptors;
          RangeTo.BaseShaderRegister = RangeFrom.BaseShaderRegister;
          RangeTo.RegisterSpace = RangeFrom.RegisterSpace;
          RangeTo.RangeType = RangeFrom.RangeType;
          SetFlag(&RangeTo, &RangeFrom);
        }

        break;
      }
      case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
        ParameterTo.Constants = ParameterFrom.Constants;
        break;
      case D3D12_ROOT_PARAMETER_TYPE_CBV:
      case D3D12_ROOT_PARAMETER_TYPE_SRV:
      case D3D12_ROOT_PARAMETER_TYPE_UAV:
        SetFlag(&ParameterTo.Descriptor, &ParameterFrom.Descriptor);
        ParameterTo.Descriptor.RegisterSpace = ParameterFrom.Descriptor.RegisterSpace;
        ParameterTo.Descriptor.ShaderRegister = ParameterFrom.Descriptor.ShaderRegister;
        break;
      }
    }

    return S_OK;
  }

  HRESULT
  Deserialize(const void *pBytecode, SIZE_T DataSize) {
    if (!pBytecode || DataSize < sizeof(RawRootSignatureDesc))
      return E_INVALIDARG;
    raw_root_sig_ = AllocateBuffer<RawRootSignatureDesc>(1, DataSize);
    if (!raw_root_sig_)
      return E_OUTOFMEMORY;

    memcpy(raw_root_sig_, pBytecode, DataSize);

    desc_1_0_.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    desc_1_1_.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;

    HRESULT hr;
    switch (raw_root_sig_->Version) {
    case D3D_ROOT_SIGNATURE_VERSION_1_0: {
      hr = DeserializeVersionedRootSignatureImpl(desc_1_0_.Desc_1_0, DataSize);
      if (FAILED(hr))
        return hr;
      hr = ConvertVersionedRootSignature(desc_1_0_.Desc_1_0, desc_1_1_.Desc_1_1);
      if (FAILED(hr))
        return hr;
      break;
    }
    case D3D_ROOT_SIGNATURE_VERSION_1_1: {
      hr = DeserializeVersionedRootSignatureImpl(desc_1_1_.Desc_1_1, DataSize);
      if (FAILED(hr))
        return hr;
      hr = ConvertVersionedRootSignature(desc_1_1_.Desc_1_1, desc_1_0_.Desc_1_0);
      if (FAILED(hr))
        return hr;
      break;
    }
    case RootSignatureVersion12:
      desc_1_2_.Version = RootSignatureVersion12;
      hr = DeserializeVersionedRootSignatureImpl(desc_1_2_.Desc_1_2, DataSize);
      if (FAILED(hr))
        return hr;
      hr = ConvertVersionedRootSignature(desc_1_2_.Desc_1_2, desc_1_1_.Desc_1_1);
      if (FAILED(hr))
        return hr;
      return ConvertVersionedRootSignature(desc_1_1_.Desc_1_1, desc_1_0_.Desc_1_0);
    default:
      hr = E_INVALIDARG;
    }

    return hr;
  }

  D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc_1_0_{};
  D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc_1_1_{};
  VersionedRootSignatureDesc2 desc_1_2_{};
  RawRootSignatureDesc *raw_root_sig_ = nullptr;

private:
  struct FreeDeleter {
    void operator()(void *ptr) const noexcept { std::free(ptr); }
  };
  using Allocation = std::unique_ptr<void, FreeDeleter>;
  std::vector<Allocation> allocations_;
};

static_assert(!std::is_copy_constructible_v<RootSignatureDeserializer>);
static_assert(!std::is_copy_assignable_v<RootSignatureDeserializer>);
static_assert(std::is_nothrow_move_constructible_v<RootSignatureDeserializer>);
static_assert(std::is_nothrow_move_assignable_v<RootSignatureDeserializer>);

} // namespace mullion