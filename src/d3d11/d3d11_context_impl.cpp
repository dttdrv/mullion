/*
 * This file is included by d3d11_context_{imm|def}.cpp
 * and should be not used as a compilation unit
 * since it is for internal use only (and I don't want to deal with several thousands line of code)
 *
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

#include "Metal.hpp"
#include <d3d12.h>
#include <bit>
#include <deque>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include "d3d11_annotation.hpp"
#include "mullion_geometry.hpp"
#include "d3d11_context.hpp"
#include "d3d11_device_child.hpp"
#include "d3d11_enumerable.hpp"
#include "d3d11_interfaces.hpp"
#include "util_hotpatch.h"
#include "d3d11_private.h"
#include "d3d11_context_state.hpp"
#include "d3d11_device.hpp"
#include "d3d11_pipeline.hpp"
#include "d3d11_query.hpp"
#include "mullion_buffer.hpp"
#include "mullion_context.hpp"
#include "mullion_memory.hpp"
#include "mullion_format.hpp"
#include "mullion_info.hpp"
#include "mullion_ring_bump_allocator.hpp"
#include "mullion_staging.hpp"
#include "d3d11_resource.hpp"
#include "mullion_texture.hpp"
#include "util_flags.hpp"
#include "util_math.hpp"
#include "util_win32_compat.h"

namespace mullion {

inline bool
is_adjacency_topology(D3D11_PRIMITIVE_TOPOLOGY topo) {
  return topo >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ && topo <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
}

inline bool
is_patch_list(D3D11_PRIMITIVE_TOPOLOGY topo) {
  return topo >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST && topo <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST;
}

// metal's primitive types are d3d's first five topologies, in order
constexpr D3D_PRIMITIVE_TOPOLOGY
to_d3d_topology(WMTPrimitiveType primitive) {
  return D3D_PRIMITIVE_TOPOLOGY(D3D_PRIMITIVE_TOPOLOGY_POINTLIST + unsigned(primitive));
}
static_assert(to_d3d_topology(WMTPrimitiveTypeLineStrip) == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP);
static_assert(to_d3d_topology(WMTPrimitiveTypeTriangleStrip) == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

// adjacency and patch lists draw points: a geometry or tessellation stage expands them
inline bool
to_metal_primitive_type(D3D11_PRIMITIVE_TOPOLOGY topo, WMTPrimitiveType& primitive, uint32_t& control_point_num) {
  control_point_num = is_patch_list(topo) ? topo - D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1 : 0;
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    primitive = WMTPrimitiveType(topo - D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    return true;
  default:
    primitive = WMTPrimitiveTypePoint;
    return control_point_num || is_adjacency_topology(topo);
  }
}

inline std::pair<uint32_t, uint32_t> get_primitive_vertex_count(WMTPrimitiveType topology) {
  return get_primitive_vertex_count(to_d3d_topology(topology));
}

// the primitives `vertices` vertices of `topo` make
inline uint64_t
topology_primitives(D3D11_PRIMITIVE_TOPOLOGY topo, uint64_t vertices) {
  auto at_least = [&](uint64_t first) { return vertices >= first ? vertices - first + 1 : 0; };
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    return vertices;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    return vertices / 2;
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    return at_least(2);
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    return vertices / 3;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    return at_least(3);
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    return vertices / 4;
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
    return at_least(4);
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    return vertices / 6;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    return vertices >= 6 ? (vertices - 4) / 2 : 0;
  default:
    if (topo < D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST)
      return 0;
    return vertices / (topo - D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1);
  }
}

inline WMTPrimitiveTopologyClass
to_metal_primitive_topology(D3D11_PRIMITIVE_TOPOLOGY topo) {
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    return WMTPrimitiveTopologyClassPoint;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    return WMTPrimitiveTopologyClassLine;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    return WMTPrimitiveTopologyClassTriangle;
  default:
    return WMTPrimitiveTopologyClassUnspecified;
  }
}

// the primitive a topology's vertices make, as a geometry stage takes it
inline D3D_PRIMITIVE
to_input_primitive(D3D11_PRIMITIVE_TOPOLOGY topo) {
  switch (topo) {
  // none bound yet (ClearState), which a rasterizer state set before the draw asks about
  case D3D_PRIMITIVE_TOPOLOGY_UNDEFINED:
    return D3D_PRIMITIVE_UNDEFINED;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
    return D3D_PRIMITIVE_LINE_ADJ;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    return D3D_PRIMITIVE_TRIANGLE_ADJ;
  default:
    if (is_patch_list(topo))
      return D3D_PRIMITIVE(D3D_PRIMITIVE_1_CONTROL_POINT_PATCH + (topo - D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST));
    // a topology class is its primitive (MTLCompiledGeometryPipelineImpl)
    return (D3D_PRIMITIVE)to_metal_primitive_topology(topo);
  }
}

inline bool is_strip_topology(D3D11_PRIMITIVE_TOPOLOGY topo) {
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    return true;
  default:
    break;
  }
  return false;
}


struct Subresource {
  DXGI_FORMAT Format;
  uint32_t MipLevel;
  uint32_t ArraySlice;
  uint32_t Width;
  uint32_t Height;
  uint32_t Depth;
};

class BlitObject {
public:
  ID3D11Resource *pResource;
  MTL_DXGI_FORMAT_DESC FormatDescription;
  D3D11_RESOURCE_DIMENSION Dimension;
  union {
    D3D11_TEXTURE1D_DESC Texture1DDesc;
    D3D11_TEXTURE2D_DESC1 Texture2DDesc;
    D3D11_TEXTURE3D_DESC1 Texture3DDesc;
    D3D11_BUFFER_DESC BufferDesc;
  };

  BlitObject(MTLD3D11Device *pDevice, ID3D11Resource *pResource) : pResource(pResource) {
    pResource->GetType(&Dimension);
    switch (Dimension) {
    case D3D11_RESOURCE_DIMENSION_UNKNOWN:
      break;
    case D3D11_RESOURCE_DIMENSION_BUFFER:
      static_cast<ID3D11Buffer *>(pResource)->GetDesc(&BufferDesc);
      break;
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
      static_cast<ID3D11Texture1D *>(pResource)->GetDesc(&Texture1DDesc);
      MTLQueryDXGIFormat(pDevice->GetMTLDevice(), Texture1DDesc.Format, FormatDescription);
      break;
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
      static_cast<ID3D11Texture2D1 *>(pResource)->GetDesc1(&Texture2DDesc);
      MTLQueryDXGIFormat(pDevice->GetMTLDevice(), Texture2DDesc.Format, FormatDescription);
      break;
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
      static_cast<ID3D11Texture3D1 *>(pResource)->GetDesc1(&Texture3DDesc);
      MTLQueryDXGIFormat(pDevice->GetMTLDevice(), Texture3DDesc.Format, FormatDescription);
      break;
    }
  };

  // a depth stencil or multisampled texture, which the runtime copies only whole
  bool
  WholeOnly() const {
    switch (Dimension) {
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
      return Texture1DDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL;
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
      return (Texture2DDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL) || Texture2DDesc.SampleDesc.Count > 1;
    default:
      return false;
    }
  }
  // the texture's subresource `index`, mip-major within each slice (D3D11.3 5.3.6), with its extent at the mip; none
  // for a buffer or an index past the subresources
  std::optional<Subresource>
  TextureSubresource(UINT index) const {
    auto at = [&](auto &desc, UINT slices, UINT height, UINT depth) -> std::optional<Subresource> {
      if (index >= desc.MipLevels * slices)
        return std::nullopt;
      UINT mip = index % desc.MipLevels;
      return Subresource{
          desc.Format, mip, index / desc.MipLevels, std::max(1u, desc.Width >> mip), std::max(1u, height >> mip),
          std::max(1u, depth >> mip)
      };
    };
    switch (Dimension) {
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
      return at(Texture1DDesc, Texture1DDesc.ArraySize, 1, 1);
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
      return at(Texture2DDesc, Texture2DDesc.ArraySize, Texture2DDesc.Height, 1);
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
      return at(Texture3DDesc, 1, Texture3DDesc.Height, Texture3DDesc.Depth);
    default:
      return std::nullopt;
    }
  }

};

class TextureCopyCommand {
public:
  UINT Plane = 0;
  ID3D11Resource *pSrc;
  ID3D11Resource *pDst;
  uint32_t SrcSubresource;
  uint32_t DstSubresource;

  Subresource Src;
  Subresource Dst;
  WMTOrigin SrcOrigin;
  WMTSize SrcSize;
  WMTOrigin DstOrigin;
  // the size in the destination's texels, which differ in number where one format is compressed
  WMTSize DstSize;

  MTL_DXGI_FORMAT_DESC SrcFormat;
  MTL_DXGI_FORMAT_DESC DstFormat;

  bool Invalid = true;

  TextureCopyCommand(
      BlitObject &Dst_, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ, BlitObject &Src_, UINT SrcSubresource,
      const D3D11_BOX *pSrcBox
  ) :
      pSrc(Src_.pResource),
      pDst(Dst_.pResource),
      SrcSubresource(SrcSubresource),
      DstSubresource(DstSubresource),
      SrcFormat(Src_.FormatDescription),
      DstFormat(Dst_.FormatDescription) {
    auto dst = Dst_.TextureSubresource(DstSubresource), src = Src_.TextureSubresource(SrcSubresource);
    if (SrcFormat.PixelFormat == WMTPixelFormatInvalid || DstFormat.PixelFormat == WMTPixelFormatInvalid || !dst || !src)
      return;
    Dst = *dst, Src = *src;

    D3D11_BOX box = pSrcBox ? *pSrcBox : D3D11_BOX{0, 0, 0, Src.Width, Src.Height, Src.Depth};
    // an empty box, one past the source or an origin past the destination copies nothing
    if (box.left >= box.right || box.top >= box.bottom || box.front >= box.back || box.left >= Src.Width ||
        box.top >= Src.Height || box.front >= Src.Depth || DstX >= Dst.Width || DstY >= Dst.Height || DstZ >= Dst.Depth)
      return;
    // a box is clipped to the source: a compressed one is whole blocks in D3D11, and Metal's size is in texels
    SrcOrigin = {box.left, box.top, box.front};
    SrcSize = {std::min(box.right, Src.Width) - box.left, std::min(box.bottom, Src.Height) - box.top,
               std::min(box.back, Src.Depth) - box.front};
    DstOrigin = {DstX, DstY, DstZ};
    // and one past the destination copies nothing. a mip smaller than a block has a whole one (D3D11.3 19.5.1), of
    // which Metal's size is the texels inside the mip
    const uint32_t src_unit = SrcFormat.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1,
                   dst_unit = DstFormat.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
    const uint64_t width = align(SrcSize.width, src_unit) / src_unit * dst_unit,
                   height = align(SrcSize.height, src_unit) / src_unit * dst_unit;
    if (DstX + width > align(Dst.Width, dst_unit) || DstY + height > align(Dst.Height, dst_unit) ||
        DstZ + SrcSize.depth > Dst.Depth)
      return;
    DstSize = {std::min<uint64_t>(width, Dst.Width - DstX), std::min<uint64_t>(height, Dst.Height - DstY), SrcSize.depth};
    Invalid = false;
  }
};

class TextureUpdateCommand {
public:
  UINT Plane = 0;
  ID3D11Resource *pDst;
  UINT DstSubresource;
  Subresource Dst;
  WMTOrigin DstOrigin;
  WMTSize DstSize;
  uint32_t EffectiveBytesPerRow;
  uint32_t EffectiveRows;

  MTL_DXGI_FORMAT_DESC DstFormat;

  bool Invalid = true;

  size_t
  SliceBytes() const {
    return size_t(EffectiveRows) * EffectiveBytesPerRow;
  }

  // a planar format's update is one of each plane: this becomes the luma's, and the chroma's is returned, its origin
  // and size subsampled; none for an odd origin or size, which updates nothing
  std::optional<TextureUpdateCommand>
  SplitChroma(WMT::Device device) {
    if ((DstOrigin.x | DstOrigin.y | DstSize.width | DstSize.height) & 1)
      return std::nullopt;
    auto chroma = *this;
    chroma.Plane = 1;
    MTLQueryDXGIFormat(device, Dst.Format, chroma.DstFormat, chroma.Plane);
    chroma.DstOrigin.x /= chroma.DstFormat.SubsampleWidth;
    chroma.DstOrigin.y /= chroma.DstFormat.SubsampleHeight;
    chroma.DstSize.width /= chroma.DstFormat.SubsampleWidth;
    chroma.DstSize.height /= chroma.DstFormat.SubsampleHeight;
    chroma.EffectiveRows = chroma.DstSize.height;
    chroma.EffectiveBytesPerRow = chroma.DstSize.width * chroma.DstFormat.BytesPerTexel;
    DstFormat.Flag &= ~MTL_DXGI_FORMAT_VIDEO_PLANAR;
    return chroma;
  }

  TextureUpdateCommand(BlitObject &Dst_, UINT DstSubresource, const D3D11_BOX *pDstBox) :
      pDst(Dst_.pResource),
      DstSubresource(DstSubresource),
      DstFormat(Dst_.FormatDescription) {

    auto dst = Dst_.TextureSubresource(DstSubresource);
    if (DstFormat.PixelFormat == WMTPixelFormatInvalid || DstFormat.BytesPerTexel == 0 || !dst)
      return;
    Dst = *dst;

    D3D11_BOX DstBox;

    if (pDstBox) {
      if (pDstBox->left >= pDstBox->right)
        return;
      if (pDstBox->top >= pDstBox->bottom)
        return;
      if (pDstBox->front >= pDstBox->back)
        return;
      DstBox = *pDstBox;
    } else {
      DstBox = {0, 0, 0, Dst.Width, Dst.Height, Dst.Depth};
    }

    // Discard, if box does't overlap with the texture at all
    if (DstBox.left >= Dst.Width)
      return;
    if (DstBox.top >= Dst.Height)
      return;
    if (DstBox.front >= Dst.Depth)
      return;

    // It is useful for copying between BC textures
    // since Metal takes virtual size
    // while D3D11 requires block size aligned (typically 4x)
    DstBox.right = std::min(DstBox.right, Dst.Width);
    DstBox.bottom = std::min(DstBox.bottom, Dst.Height);
    DstBox.back = std::min(DstBox.back, Dst.Depth);

    DstOrigin = {DstBox.left, DstBox.top, DstBox.front};
    DstSize = {DstBox.right - DstBox.left, DstBox.bottom - DstBox.top, DstBox.back - DstBox.front};

    if (DstFormat.Flag & MTL_DXGI_FORMAT_BC) {
      EffectiveBytesPerRow = (align(DstSize.width, 4u) >> 2) * DstFormat.BytesPerTexel;
      EffectiveRows = align(DstSize.height, 4u) >> 2;
    } else {
      EffectiveBytesPerRow = DstSize.width * DstFormat.BytesPerTexel;
      EffectiveRows = DstSize.height;
    }

    Invalid = false;
  }
};

struct MULLION_DRAW_ARGUMENTS {
  uint32_t VertexCount;
  uint32_t InstanceCount;
  uint32_t StartVertex;
  uint32_t StartInstance;
};

struct MULLION_DRAW_INDEXED_ARGUMENTS {
  uint32_t IndexCount;
  uint32_t InstanceCount;
  uint32_t StartIndex;
  int32_t BaseVertex;
  uint32_t StartInstance;
};

template <bool Indexed>
using DrawArguments = std::conditional_t<Indexed, MULLION_DRAW_INDEXED_ARGUMENTS, MULLION_DRAW_ARGUMENTS>;

// a draw's arguments as the API gives them: `base_vertex` is an indexed draw's
struct DirectDraw {
  UINT count;
  UINT instances;
  UINT start;
  INT base_vertex;
  UINT start_instance;

  template <bool Indexed>
  DrawArguments<Indexed>
  arguments() const {
    if constexpr (Indexed)
      return {count, instances, start, base_vertex, start_instance};
    else
      return {count, instances, start, start_instance};
  }
};

struct MULLION_DISPATCH_ARGUMENTS {
  uint32_t X;
  uint32_t Y;
  uint32_t Z;
};

template <typename ContextInternalState>
class MTLD3D11ContextExt;

enum class DrawCallStatus { Invalid, Ordinary, Tessellation, Geometry };

template <typename ContextInternalState> class MTLD3D11DeviceContextImplBase : public MTLD3D11DeviceContextBase {
  template<typename ContextInternalState_>
  friend class MTLD3D11ContextExt;

  using mutex_t = ContextInternalState::device_mutex_t;
  static constexpr bool immediate = ContextInternalState::type == D3D11_DEVICE_CONTEXT_IMMEDIATE;

protected:
  // immediate commands run once. a deferred list owns the capture for every replay.
  template <typename T>
  static Rc<T>
  forward_rc(Rc<T> &object) {
    if constexpr (immediate)
      return std::move(object);
    return object;
  }

public:
  D3D11_DEVICE_CONTEXT_TYPE STDMETHODCALLTYPE
  GetType() final {
    return ContextInternalState::type;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) || riid == __uuidof(ID3D11DeviceContext) ||
        riid == __uuidof(ID3D11DeviceContext1) || riid == __uuidof(ID3D11DeviceContext2) ||
        riid == __uuidof(ID3D11DeviceContext3) || riid == __uuidof(ID3D11DeviceContext4) ||
        riid == __uuidof(IMTLD3D11DeviceContext)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(IMTLD3D11ContextExt) || riid == __uuidof(IMTLD3D11ContextExt1) ||
        (riid == __uuidof(IMTLD3D11ContextExt2) && device->GetDirectXVersion() == 9 && immediate)) {
      *ppvObject = ref(&ext_);
      return S_OK;
    }

    if (riid == __uuidof(ID3DUserDefinedAnnotation)) {
      *ppvObject = ref(&annotation_);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D11DeviceContext4), riid)) {
      WARN("D3D11DeviceContext: Unknown interface query ", str::format(riid));
    }
    return E_NOINTERFACE;
  }

  void
  STDMETHODCALLTYPE
  SetResourceMinLOD(ID3D11Resource *pResource, FLOAT MinLOD) override {
    if (auto min_lod = pResource ? GetResourceCommon(pResource)->minLOD() : nullptr) {
      std::lock_guard<mutex_t> lock(mutex);
      *min_lod = MinLOD;
      // every stage that has a view of it bound samples it clamped from here on
      if (auto texture = GetTexture(pResource))
        EmitST([texture = std::move(texture), MinLOD](ArgumentEncodingContext &) { texture->minLOD = MinLOD; });
      for (auto &stage : state_.ShaderStages)
        stage.SRVs.set_dirty();
    }
  }

  FLOAT
  STDMETHODCALLTYPE
  GetResourceMinLOD(ID3D11Resource *pResource) override {
    auto min_lod = pResource ? GetResourceCommon(pResource)->minLOD() : nullptr;
    return min_lod ? *min_lod : 0.0f;
  }

#pragma region Resource Manipulation

  HRESULT
  STDMETHODCALLTYPE
  Map(ID3D11Resource *pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags,
      D3D11_MAPPED_SUBRESOURCE *pMappedResource) final {
    std::lock_guard<mutex_t> lock(mutex);
    if (unlikely(!pResource))
      return E_INVALIDARG;
    auto resource = GetResourceCommon(pResource);
    // a failed Map leaves the pitches intact and clears only the pointer
    if (pMappedResource)
      pMappedResource->pData = nullptr;
    else if (!resource->wrapped_resource || !GetTexture(pResource))
      return E_INVALIDARG;
    if (!resource->CanMap(Subresource, MapType, MapFlags, GetType()))
      return E_INVALIDARG;

    // an upload before the open pass cannot see a later map or rename
    if (MapType != D3D11_MAP_READ)
      WrittenInPass(resource);
    if (MapType >= D3D11_MAP_WRITE_DISCARD && !resource->wrapped_resource) {
      UINT row = 0, depth, flags;
      DynamicBuffer *dynamic;
      if (resource->buffer()) {
        dynamic = resource->dynamicBuffer(&row, &flags);
        depth = row;
      } else {
        dynamic = resource->dynamicTexture(Subresource, &row, &depth);
        flags = D3D11_BIND_SHADER_RESOURCE;
      }
      if (dynamic) {
        if (MapType == D3D11_MAP_WRITE_DISCARD)
          DirtyBindingsOf(resource, flags);
        auto [allocation, sub] = MapDynamicBuffer(dynamic, MapType);
        if constexpr (!immediate) {
          if (!allocation) {
            ERR("DeferredContext: NO_OVERWRITE without a prior DISCARD map.");
            return D3D11_ERROR_DEFERRED_CONTEXT_MAP_WITHOUT_INITIAL_DISCARD;
          }
        }
        *pMappedResource = {allocation->mappedMemory(sub), row, depth};
        return S_OK;
      }
    }
    return MapResource(pResource, Subresource, MapType, MapFlags, pMappedResource);
  }

  void STDMETHODCALLTYPE
  Unmap(ID3D11Resource *pResource, UINT Subresource) final {
    std::lock_guard<mutex_t> lock(mutex);
    if (unlikely(!pResource))
      return;
    auto resource = GetResourceCommon(pResource);
    if constexpr (immediate) {
      if (auto &wrapped = resource->wrapped_resource) {
        wrapped->Unmap(Subresource, nullptr);
        return;
      }
    }
    // a native buffer maps its own storage. staging buffers own a StagingResource instead.
    if (resource->buffer())
      return;
    if constexpr (immediate) {
      if (auto staging = resource->staging(Subresource)) {
        staging->unmap();
        return;
      }
    }
    UINT row, depth;
    if (auto dynamic = resource->dynamicTexture(Subresource, &row, &depth)) {
      BlitObject texture(device, pResource);
      UpdateTexture(TextureUpdateCommand(texture, Subresource, nullptr), dynamic->buffer, row, depth);
    }
  }

  void
  STDMETHODCALLTYPE
  ClearRenderTargetView(ID3D11RenderTargetView *pRenderTargetView, const FLOAT ColorRGBA[4]) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (pRenderTargetView)
      ClearRenderTargetView(static_cast<D3D11RenderTargetView *>(pRenderTargetView), ColorRGBA);
  }

  void
  STDMETHODCALLTYPE
  ClearUnorderedAccessViewUint(ID3D11UnorderedAccessView *pUnorderedAccessView, const UINT Values[4]) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    ClearUnorderedAccessViewUint(static_cast<D3D11UnorderedAccessView *>(pUnorderedAccessView), Values);
  }

  // clears a texture unordered access view whole, by its dimension, with float or integer values
  template <typename Value>
  static void
  ClearTextureUAV(
      ArgumentEncodingContext &enc, WMT::Texture texture, const D3D11_UNORDERED_ACCESS_VIEW_DESC &desc,
      const std::array<Value, 4> &value
  ) {
    constexpr bool floats = std::is_same_v<Value, float>;
    auto &cmd = enc.emulated_cmd;
    switch (desc.ViewDimension) {
    default:
      break;
    case D3D11_UAV_DIMENSION_TEXTURE1D:
    case D3D11_UAV_DIMENSION_TEXTURE2D:
      if constexpr (floats)
        cmd.ClearTexture2DFloat(texture, value);
      else
        cmd.ClearTexture2DUint(texture, value);
      break;
    case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
    case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
      if constexpr (floats)
        cmd.ClearTexture2DArrayFloat(texture, value);
      else
        cmd.ClearTexture2DArrayUint(texture, value);
      break;
    case D3D11_UAV_DIMENSION_TEXTURE3D:
      if constexpr (floats)
        cmd.ClearTexture3DFloat(texture, value, desc.Texture3D.FirstWSlice, desc.Texture3D.WSize);
      else
        cmd.ClearTexture3DUint(texture, value, desc.Texture3D.FirstWSlice, desc.Texture3D.WSize);
      break;
    }
  }

  void
  STDMETHODCALLTYPE
  ClearUnorderedAccessViewUint(D3D11UnorderedAccessView *pUAV, const UINT Values[4]) {
    PrepareTextureUse({pUAV->texture()});
    InvalidateCurrentPass(true);
    SwitchToComputeEncoder();
    UseWrappedView(pUAV, true);
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc;
    pUAV->GetDesc(&desc);
    if (desc.ViewDimension == D3D11_UAV_DIMENSION_BUFFER) {
      // a typed view takes the value's low bits as they are (D3D11.3 5.2.3.2), which a write through the format's
      // unsigned integer view stores: through a signed one Metal clamps them
      auto viewId = pUAV->viewId();
      WMTPixelFormat typed = WMTPixelFormatInvalid;
      if (desc.Format != DXGI_FORMAT_UNKNOWN && !(desc.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW)) {
        typed = pUAV->buffer()->pixelFormat(viewId);
        // RG11B10Float's three channels are the bits of one R32Uint, as for a texture below
        auto unsigned_format =
            typed == WMTPixelFormatRG11B10Float ? WMTPixelFormatR32Uint : MTLGetUnsignedIntegerFormat(typed);
        if (unsigned_format != WMTPixelFormatInvalid && unsigned_format != typed)
          viewId = pUAV->buffer()->createView({.format = unsigned_format, .write = true});
      }
      EmitOP([=, buffer = pUAV->buffer(), slice = pUAV->bufferSlice(),
            value = std::array<uint32_t, 4>({Values[0], Values[1], Values[2], Values[3]}),
            is_raw = desc.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW,
            format = desc.Format](ArgumentEncodingContext &enc) {
        if (is_raw || format == DXGI_FORMAT_UNKNOWN) {
          auto [buffer_alloc, offset] = enc.access(buffer, slice.byteOffset, slice.byteLength, ResourceAccess::Write);
          enc.emulated_cmd.ClearBufferUint(buffer_alloc->buffer(), slice.byteOffset + offset, slice.byteLength >> 2, value);
        } else {
          auto [view, first] = enc.accessView(buffer, viewId, ResourceAccess::Write, slice.firstElement);
          enc.emulated_cmd.ClearTextureBufferUint(
              view.texture, first, slice.elementCount, ClearUAV<ArgumentEncodingContext>::clearColor(value, typed)
          );
        }
      });
    } else
      EmitOP([=, texture = pUAV->texture(), viewId = pUAV->viewId(),
            value = std::array<uint32_t, 4>({Values[0], Values[1], Values[2], Values[3]})](
                 ArgumentEncodingContext &enc
             ) {
        auto view_format = texture->pixelFormat(viewId);
        auto uint_format = MTLGetUnsignedIntegerFormat((WMTPixelFormat)view_format);
        /* RG11B10Float is a special case */
        if (view_format == WMTPixelFormatRG11B10Float) {
          uint_format = WMTPixelFormatR32Uint;
        }

        // a texture made without Metal's format view (d3d11_resource_helper.cpp) has no integer view: its format's
        // values hold all its bit patterns, so the bits are written as the values they encode, as ClearUAV::begin
        // does for Direct3D 12 (GetUIntClearWrite)
        auto write = view_format == uint_format || (texture->usage() & WMTTextureUsagePixelFormatView)
                         ? UIntClearWrite::IntegerView : GetUIntClearWrite((WMTPixelFormat)view_format);
        if (write == UIntClearWrite::Unorm || write == UIntClearWrite::Float) {
          auto ones = ClearUAV<ArgumentEncodingContext>::clearColor(
              std::array<uint32_t, 4>{~0u, ~0u, ~0u, ~0u}, (WMTPixelFormat)view_format
          );
          std::array<float, 4> values;
          for (unsigned i = 0; i < 4; i++)
            values[i] = write == UIntClearWrite::Float ? std::bit_cast<float>(value[i])
                                                       : float(value[i] & ones[i]) / ones[i];
          return ClearTextureUAV(enc, enc.access(texture, viewId, ResourceAccess::Write).texture, desc, values);
        }
        if (uint_format == WMTPixelFormatInvalid) {
          WARN("ClearUnorderedAccessViewUint: unhandled format ", view_format);
          return;
        }
        auto clear_value = ClearUAV<ArgumentEncodingContext>::clearColor(value, view_format);
        auto viewChecked = texture->checkViewUseFormat(viewId, uint_format);
        ClearTextureUAV(enc, enc.access(texture, viewChecked, ResourceAccess::Write).texture, desc, clear_value);
      });
    InvalidateCurrentPass();
  }

  void
  STDMETHODCALLTYPE
  ClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView *pUnorderedAccessView, const FLOAT Values[4]) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    ClearUnorderedAccessViewFloat(static_cast<D3D11UnorderedAccessView *>(pUnorderedAccessView), Values);
  }

  void
  STDMETHODCALLTYPE
  ClearUnorderedAccessViewFloat(D3D11UnorderedAccessView *pUAV, const FLOAT Values[4])  {
    PrepareTextureUse({pUAV->texture()});
    InvalidateCurrentPass(true);
    SwitchToComputeEncoder();
    UseWrappedView(pUAV, true);
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc;
    pUAV->GetDesc(&desc);
    if (desc.ViewDimension == D3D11_UAV_DIMENSION_BUFFER)
      EmitOP([=, buffer = pUAV->buffer(), viewId = pUAV->viewId(), slice = pUAV->bufferSlice(),
            value = std::array<float, 4>({Values[0], Values[1], Values[2], Values[3]}),
            is_raw = desc.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW,
            format = desc.Format](ArgumentEncodingContext &enc) {
        if (is_raw || format == DXGI_FORMAT_UNKNOWN) {
          auto [buffer_alloc, offset] = enc.access(buffer, slice.byteOffset, slice.byteLength, ResourceAccess::Write);
          enc.emulated_cmd.ClearBufferFloat(buffer_alloc->buffer(), slice.byteOffset + offset, slice.byteLength >> 2, value);
        } else {
          auto [view, first] = enc.accessView(buffer, viewId, ResourceAccess::Write, slice.firstElement);
          enc.emulated_cmd.ClearTextureBufferFloat(view.texture, first, slice.elementCount, value);
        }
      });
    else
      EmitOP([=, texture = pUAV->texture(), viewId = pUAV->viewId(),
            value = std::array<float, 4>({Values[0], Values[1], Values[2], Values[3]})](ArgumentEncodingContext &enc) {
        ClearTextureUAV(enc, enc.access(texture, viewId, ResourceAccess::Write).texture, desc, value);
      });
    InvalidateCurrentPass();
  }

  void
  STDMETHODCALLTYPE
  ClearDepthStencilView(ID3D11DepthStencilView *pDepthStencilView, UINT ClearFlags, FLOAT Depth, UINT8 Stencil)
      override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (pDepthStencilView)
      ClearDepthStencilView(static_cast<D3D11DepthStencilView*>(pDepthStencilView), ClearFlags, Depth, Stencil);
  }

  static float
  ClearDepth(D3D11DepthStencilView *dsv, float depth) {
    D3D11_DEPTH_STENCIL_VIEW_DESC desc;
    dsv->GetDesc(&desc);
    return ClearDepthValue(desc.Format, depth);
  }

  // whether ClearView's rectangles are none, or one that is the whole of a view of `width` by `height`
  static bool
  Whole(const D3D11_RECT *pRect, UINT NumRects, uint32_t width, uint32_t height) {
    if (!NumRects)
      return true;
    return NumRects == 1 && !pRect->left && !pRect->top && pRect->right >= 0 && pRect->bottom >= 0 &&
           uint32_t(pRect->right) == width && uint32_t(pRect->bottom) == height;
  }

  // each rectangle clipped to a view of `width` by `height`, those left empty skipped
  template <typename Fn>
  static void
  ForEachRect(const D3D11_RECT *rects, UINT count, int64_t width, int64_t height, Fn &&fn) {
    for (auto &rect : std::span(rects, count)) {
      int64_t x = std::max<int64_t>(rect.left, 0), y = std::max<int64_t>(rect.top, 0);
      int64_t w = std::min<int64_t>(rect.right, width) - x, h = std::min<int64_t>(rect.bottom, height) - y;
      if (w > 0 && h > 0)
        fn(x, y, w, h);
    }
  }

  void
  STDMETHODCALLTYPE
  ClearView(ID3D11View *pView, const FLOAT Color[4], const D3D11_RECT *pRect, UINT NumRects) override {
    std::lock_guard<mutex_t> lock(mutex);

    if (NumRects && !pRect)
      return;
    if (!pView)
      return;

    Com<ID3D11Resource> resource;
    pView->GetResource(&resource);
    PrepareTextureUse({GetTexture(resource.ptr())});

    auto color = std::array<float, 4>({Color[0], Color[1], Color[2], Color[3]});

    if (auto expected = com_cast<ID3D11RenderTargetView>(pView)) {
      auto rtv = static_cast<D3D11RenderTargetView *>(expected.ptr());
      // d3d11 spec: ClearView doesn’t support 3D textures.
      if (rtv->texture()->textureType(rtv->viewId()) == WMTTextureType3D)
        return;
      // a clear of the whole view is a load action (ClearRenderTargetView, ClearDepthStencilView)
      if (Whole(pRect, NumRects, rtv->description().Width, rtv->description().Height))
        return ClearRenderTargetView(rtv, Color);
      color = RenderTargetColor(rtv->pixelFormat(), Color);
      InvalidateCurrentPass(true);
      UseWrappedView(rtv, true);
      EmitST([texture = rtv->texture(), view = rtv->viewId(),
              plane = rtv->description().DepthPlane](ArgumentEncodingContext &enc) {
        if (texture->render_buffer)
          enc.copyBufferRenderTarget(texture, true);
        enc.clear_rt_cmd.begin(texture, view, plane);
      });
      ForEachRect(pRect, NumRects, rtv->description().Width, rtv->description().Height, [&](auto x, auto y, auto w, auto h) {
        EmitOP([=, array_length = rtv->description().RenderTargetArrayLength](ArgumentEncodingContext &enc) {
          enc.clear_rt_cmd.clear(x, y, w, h, array_length, color);
        });
      });
      EmitST([](ArgumentEncodingContext &enc) { enc.clear_rt_cmd.end(); });
      return;
    }
    if (auto expected = com_cast<ID3D11DepthStencilView>(pView)) {
      auto dsv = static_cast<D3D11DepthStencilView *>(expected.ptr());
      // d3d11 spec: ClearView doesn’t support 3D textures.
      if (dsv->texture()->textureType(dsv->viewId()) == WMTTextureType3D)
        return;
      // a clear of the whole view is a load action (ClearRenderTargetView, ClearDepthStencilView)
      if (Whole(pRect, NumRects, dsv->description().Width, dsv->description().Height))
        return ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, color[0], 0);
      InvalidateCurrentPass(true);
      UseWrappedView(dsv, true);
      EmitST([texture = dsv->texture(), view = dsv->viewId()](ArgumentEncodingContext &enc) {
        enc.clear_rt_cmd.begin(texture, view, 0, D3D11_CLEAR_DEPTH);
      });
      auto depth = ClearDepth(dsv, color[0]);
      ForEachRect(pRect, NumRects, dsv->description().Width, dsv->description().Height, [&](auto x, auto y, auto w, auto h) {
        EmitOP([=](ArgumentEncodingContext &enc) { enc.clear_rt_cmd.clear(x, y, w, h, depth, 0); });
      });
      EmitST([](ArgumentEncodingContext &enc) { enc.clear_rt_cmd.end(); });
      return;
    }

    if (auto expected = com_cast<ID3D11UnorderedAccessView>(pView)) {
      auto uav = static_cast<D3D11UnorderedAccessView *>(expected.ptr());
      D3D11_UNORDERED_ACCESS_VIEW_DESC1 desc;
      uav->GetDesc1(&desc);
      if (desc.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE3D)
        return;
      InvalidateCurrentPass(true);
      UseWrappedView(uav, true);
      UINT first_element = 0, element_stride = 1;
      UINT width, height;
      if (desc.ViewDimension != D3D11_UAV_DIMENSION_BUFFER) {
        width = uav->texture()->width(uav->viewId());
        height = uav->texture()->height(uav->viewId());
        EmitST([=, texture = uav->texture(),
                view = uav->viewId()](ArgumentEncodingContext &enc) {
          enc.clear_uav_cmd.begin(color, texture.ptr(), view);
        });
      } else {
        auto slice = uav->bufferSlice();
        width = desc.Buffer.NumElements;
        height = 1;
        if (desc.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW || desc.Format == DXGI_FORMAT_UNKNOWN) {
          first_element = slice.byteOffset / sizeof(uint32_t);
          element_stride = slice.byteLength / (desc.Buffer.NumElements * sizeof(uint32_t));
          EmitST([=, buffer = uav->buffer()](ArgumentEncodingContext &enc) {
            enc.clear_uav_cmd.begin(color, buffer.ptr());
          });
        } else {
          first_element = slice.firstElement;
          EmitST([=, buffer = uav->buffer(), view = uav->viewId()](ArgumentEncodingContext &enc) {
            enc.clear_uav_cmd.begin(color, buffer.ptr(), view);
          });
        }
      }
      // no rectangle is the whole view
      D3D11_RECT whole{0, 0, LONG(width), LONG(height)};
      if (!NumRects)
        pRect = &whole, NumRects = 1;
      ForEachRect(pRect, NumRects, width, height, [&](auto x, auto y, auto w, auto h) {
        EmitOP([=](ArgumentEncodingContext &enc) {
          enc.clear_uav_cmd.clear(first_element + x * element_stride, y, w * element_stride, h);
        });
      });
      EmitST([](ArgumentEncodingContext &enc) { enc.clear_uav_cmd.end(); });
      return;
    }
  }

  void
  STDMETHODCALLTYPE
  GenerateMips(ID3D11ShaderResourceView *pShaderResourceView) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (auto srv = static_cast<D3D11ShaderResourceView *>(pShaderResourceView)) {
      D3D11_SHADER_RESOURCE_VIEW_DESC desc;
      pShaderResourceView->GetDesc(&desc);
      if (desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER || desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX) {
        return;
      }
      BlitObject resource(device, srv->resource_.ptr());
      UINT misc = resource.Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D ? resource.Texture1DDesc.MiscFlags
                  : resource.Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D ? resource.Texture2DDesc.MiscFlags
                                                                           : resource.Texture3DDesc.MiscFlags;
      constexpr UINT required = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      if (!(misc & D3D11_RESOURCE_MISC_GENERATE_MIPS) || (srv->bindFlags() & required) != required)
        return;
      PrepareTextureUse({srv->texture()});
      SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
      UseWrappedView(srv, true);
      EmitOP([tex = srv->texture(), viewId = srv->viewId()](ArgumentEncodingContext &enc) {
        auto fixedViewId = tex->checkViewUseFormat(viewId, MipmapFormat(tex->pixelFormat(viewId)));
        WMT::Texture texture = enc.access(tex, fixedViewId, ResourceAccess::ReadWrite).texture;
        if (texture.mipmapLevelCount() > 1) {
          auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_generate_mipmaps>();
          cmd.type = WMTBlitCommandGenerateMipmaps;
          cmd.texture = texture;
        }
      });
    }
  }

  // Assetto Corsa's Custom Shaders Patch detours ResolveSubresource with an x86 jump for its MSAA resolve. In an
  // x86_64 process on ARM64EC that would land on ARM64 code; a hybrid patchable function gives it an x64 entry to patch.
  MULLION_HOTPATCHABLE
  void
  STDMETHODCALLTYPE
  ResolveSubresource(
      ID3D11Resource *pDstResource, UINT DstSubresource, ID3D11Resource *pSrcResource, UINT SrcSubresource,
      DXGI_FORMAT Format
  ) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (!pDstResource || !pSrcResource)
      return;
    if (pDstResource == pSrcResource && DstSubresource == SrcSubresource)
      return;

    BlitObject Dst(device, pDstResource);
    if (Dst.Dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
      return;
    if (Dst.Texture2DDesc.SampleDesc.Count != 1)
      return;
    if (DstSubresource >= Dst.Texture2DDesc.MipLevels * Dst.Texture2DDesc.ArraySize)
      return;

    BlitObject Src(device, pSrcResource);
    if (Src.Dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
      return;
    if (SrcSubresource >= Src.Texture2DDesc.MipLevels * Src.Texture2DDesc.ArraySize)
      return;

    if (Src.Texture2DDesc.SampleDesc.Count == 1)
      return CopyTexture(TextureCopyCommand(Dst, DstSubresource, 0, 0, 0, Src, SrcSubresource, nullptr));


    MTL_DXGI_FORMAT_DESC format_desc;
    if (FAILED(MTLQueryDXGIFormat(device->GetMTLDevice(), Format, format_desc))) {
      ERR("ResolveSubresource: invalid format ", Format);
      return;
    }
    auto src = static_cast<D3D11ResourceCommon *>(pSrcResource)->texture();
    auto dst = static_cast<D3D11ResourceCommon *>(pDstResource)->texture();
    // Direct3D 9 resolves a depth surface (StretchRect), which Direct3D 11 has no call for. each plane is a draw that
    // takes the first sample: an average is a depth between two surfaces, and of stencil values it is none
    if (const auto planes = DepthStencilPlanarFlags(src->pixelFormat())) {
      if (dst->pixelFormat() != src->pixelFormat())
        return;
      TextureViewDescriptor dst_desc;
      dst_desc.format = dst->pixelFormat();
      dst_desc.type = WMTTextureType2D;
      dst_desc.arraySize = 1;
      dst_desc.firstArraySlice = DstSubresource / Dst.Texture2DDesc.MipLevels;
      dst_desc.miplevelCount = 1;
      dst_desc.firstMiplevel = DstSubresource % Dst.Texture2DDesc.MipLevels;
      TextureViewDescriptor src_desc = dst_desc;
      src_desc.type = WMTTextureType2DMultisample;
      src_desc.firstArraySlice = SrcSubresource;
      src_desc.firstMiplevel = 0;
      auto dst_view = dst->createView(dst_desc);
      auto depth_view = src->createView(src_desc), stencil_view = depth_view;
      if (planes == 3) {
        src_desc.format = WMTPixelFormatX32_Stencil8;
        stencil_view = src->createView(src_desc);
      }
      PrepareTextureUse({src, dst});
      InvalidateCurrentPass();
      EmitOP([=, src = std::move(src), dst = std::move(dst)](ArgumentEncodingContext &enc) {
        for (uint32_t plane : {1u, 2u}) {
          if (!(planes & plane))
            continue;
          enc.clear_rt_cmd.begin(dst, dst_view, 0, plane, true);
          enc.clear_rt_cmd.resolve(
              0, 0, dst->width(dst_view), dst->height(dst_view), src, plane == 1 ? depth_view : stencil_view, 0, 0,
              D3D12_RESOLVE_MODE_DECOMPRESS
          );
          enc.clear_rt_cmd.end();
        }
      });
      return;
    }
    // channels are averaged where they are stored
    auto format = WMTPixelFormat(ORIGINAL_FORMAT(format_desc.PixelFormat));
    bool native = any_bit_set(device->GetMTLPixelFormatCapability(format_desc.PixelFormat) & FormatCapability::Resolve);
    TextureViewDescriptor src_desc;
    src_desc.format = format;
    // the draw reads a texture2d_ms, which an array's own type reads as zeros
    src_desc.type = native ? src->textureType() : WMTTextureType2DMultisample;
    src_desc.arraySize = 1;
    src_desc.firstArraySlice = SrcSubresource; // src must be a MS(Array) texture which has exactly 1 mipmap level
    src_desc.miplevelCount = 1;
    src_desc.firstMiplevel = 0;

    TextureViewDescriptor dst_desc;
    dst_desc.format = format;
    dst_desc.type = WMTTextureType2D;
    dst_desc.arraySize = 1;
    dst_desc.firstArraySlice = DstSubresource / Dst.Texture2DDesc.MipLevels;
    dst_desc.miplevelCount = 1;
    dst_desc.firstMiplevel = DstSubresource % Dst.Texture2DDesc.MipLevels;

    // made before the textures' use, which moves a texture a view casts (Texture::deferFormatView)
    if (!device->PrepareFormatView(src.ptr(), format) || !device->PrepareFormatView(dst.ptr(), format)) {
      ERR("ResolveSubresource: out of memory for a view of ", format);
      return;
    }
    auto src_view = src->createView(src_desc);
    auto dst_view = dst->createView(dst_desc);
    PrepareTextureUse({src, dst});
    // a commit here would part the resolve from the pass it folds into
    InvalidateCurrentPass(true);
    UseWrappedSubresource(pSrcResource, SrcSubresource, false);
    UseWrappedSubresource(pDstResource, DstSubresource, true);
    EmitOP([src = std::move(src), dst = std::move(dst), src_view, dst_view, native](ArgumentEncodingContext &enc) mutable {
      if (native)
        return enc.resolveTexture(forward_rc(src), src_view, forward_rc(dst), dst_view);
      // a format Metal cannot resolve is averaged by a draw
      enc.clear_rt_cmd.begin(dst, dst_view, 0, 0, true);
      enc.clear_rt_cmd.resolve(
          0, 0, src->width(src_view), src->height(src_view), src, src_view, 0, 0, D3D12_RESOLVE_MODE_AVERAGE
      );
      enc.clear_rt_cmd.end();
    });
  }

  void
  STDMETHODCALLTYPE
  CopyResource(ID3D11Resource *pDstResource, ID3D11Resource *pSrcResource) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (!pDstResource || !pSrcResource || (pDstResource == pSrcResource))
      return;

    BlitObject Dst(device, pDstResource);
    BlitObject Src(device, pSrcResource);

    if (Dst.Dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
      if (Src.Dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        CopyBuffer((ID3D11Buffer *)pDstResource, 0, 0, 0, 0, (ID3D11Buffer *)pSrcResource, 0, nullptr);
      return;
    }
    for (UINT subresource = 0; Src.TextureSubresource(subresource); subresource++)
      CopyTexture(TextureCopyCommand(Dst, subresource, 0, 0, 0, Src, subresource, nullptr));
  }

  void
  STDMETHODCALLTYPE
  CopySubresourceRegion(
      ID3D11Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ, ID3D11Resource *pSrcResource,
      UINT SrcSubresource, const D3D11_BOX *pSrcBox
  ) override {
    CopySubresourceRegion1(pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox, 0);
  }

  void
  STDMETHODCALLTYPE
  CopySubresourceRegion1(
      ID3D11Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ, ID3D11Resource *pSrcResource,
      UINT SrcSubresource, const D3D11_BOX *pSrcBox, UINT CopyFlags
  ) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (!pDstResource)
      return;
    if (!pSrcResource)
      return;

    BlitObject Dst(device, pDstResource);
    BlitObject Src(device, pSrcResource);

    switch (Dst.Dimension) {
    case D3D11_RESOURCE_DIMENSION_UNKNOWN:
      break;
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
      if (Src.Dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
        return;
      CopyBuffer(
          (ID3D11Buffer *)pDstResource, DstSubresource, DstX, DstY, DstZ, (ID3D11Buffer *)pSrcResource, SrcSubresource,
          pSrcBox
      );
      break;
    }
    default:
      // the runtime passes a copy with a depth stencil or multisampled texture to a driver only with no box and no
      // offsets (PFND3D11_1DDI_RESOURCECOPYREGION), and drops any other
      if ((pSrcBox || DstX || DstY || DstZ) && (Dst.WholeOnly() || Src.WholeOnly()))
        return;
      CopyTexture(TextureCopyCommand(Dst, DstSubresource, DstX, DstY, DstZ, Src, SrcSubresource, pSrcBox));
      break;
    }
  }

  void
  STDMETHODCALLTYPE
  CopyStructureCount(ID3D11Buffer *pDstBuffer, UINT DstAlignedByteOffset, ID3D11UnorderedAccessView *pSrcView)
      override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (auto uav = static_cast<D3D11UnorderedAccessView *>(pSrcView)) {
      if (!uav->hasCounter())
        return;
      Rc<Buffer> dst;
      if (auto staging_dst = GetStagingResource(pDstBuffer, 0)) {
        SwitchToBlitEncoder(CommandBufferState::ReadbackBlitEncoderActive);
        UseCopyDestination(staging_dst);
        dst = staging_dst->buffer();
      } else if (auto dst_bind = GetResourceCommon(pDstBuffer)) {
        if (!ComputePassOpen())
          SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
        UseWrappedResource(dst_bind, {}, true);
        dst = dst_bind->buffer();
        // between dispatches it is one of them: a blit pass would end theirs, and the next bind everything again
        if (ComputePassOpen()) {
          WrittenInPass(dst_bind);
          DirtyBindingsOf(dst_bind, D3D11_BIND_CONSTANT_BUFFER | D3D11_BIND_SHADER_RESOURCE);
          InvalidateComputePipeline();
          return EmitOP([=, counter = uav->counter(), uav_buffer = uav->buffer()](ArgumentEncodingContext &enc) {
            auto [dst_buffer, dst_offset] = enc.access(dst, DstAlignedByteOffset, 4, ResourceAccess::Write);
            auto [counter_buffer, counter_offset] = enc.access(counter, uav_buffer);
            enc.resolveComputePassBarrier();
            enc.emulated_cmd.CopyUint(
                counter_buffer->buffer(), counter_offset, dst_buffer->buffer(), DstAlignedByteOffset + dst_offset
            );
            // BeginUAVOverlap lets dispatches overlap each other, not the copy
            enc.currentEncoder()->barrier_state.barrierSet |= kBarrierTypeRW;
          });
        }
      } else {
        return;
      }
      EmitOP([=, counter = uav->counter(), uav_buffer = uav->buffer()](ArgumentEncodingContext &enc) {
        auto [dst_buffer, dst_offset] = enc.access(dst, DstAlignedByteOffset, 4, ResourceAccess::Write);
        auto [counter_buffer, counter_offset] = enc.access(counter, uav_buffer);
        auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
        cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
        cmd.copy_length = 4;
        cmd.src = counter_buffer->buffer();
        cmd.src_offset = counter_offset;
        cmd.dst = dst_buffer->buffer();
        cmd.dst_offset = DstAlignedByteOffset + dst_offset;
      });
    }
  }

  void
  STDMETHODCALLTYPE
  UpdateSubresource(
      ID3D11Resource *pDstResource, UINT DstSubresource, const D3D11_BOX *pDstBox, const void *pSrcData,
      UINT SrcRowPitch, UINT SrcDepthPitch
  ) override {
    UpdateSubresource1(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch, 0);
  }

  void
  STDMETHODCALLTYPE
  UpdateSubresource1(
      ID3D11Resource *pDstResource, UINT DstSubresource, const D3D11_BOX *pDstBox, const void *pSrcData,
      UINT SrcRowPitch, UINT SrcDepthPitch, UINT CopyFlags
  ) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (!pDstResource)
      return;

    BlitObject Dst(device, pDstResource);

    if (Dst.Dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
      // Windows leaves a staging buffer as it was (Wine's test_staging_buffers); a dynamic one is updated
      if (Dst.BufferDesc.Usage == D3D11_USAGE_STAGING)
        return;
      uint32_t copy_offset = 0;
      uint32_t copy_len = Dst.BufferDesc.ByteWidth;
      if (pDstBox) {
        if (pDstBox->right <= pDstBox->left || pDstBox->right > Dst.BufferDesc.ByteWidth) {
          return;
        }
        copy_offset = pDstBox->left;
        copy_len = pDstBox->right - copy_offset;
      }
      // D3D11.3 5.3.4.3.1 drops partial constant updates without flags or full-constant alignment.
      constexpr UINT constant_bytes = sizeof(float) * D3D11_COMMONSHADER_CONSTANT_BUFFER_COMPONENTS;
      if ((Dst.BufferDesc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) &&
          ((copy_offset % constant_bytes) || (copy_len % constant_bytes) ||
           ((copy_offset || copy_len != Dst.BufferDesc.ByteWidth) &&
            !(CopyFlags & (D3D11_COPY_DISCARD | D3D11_COPY_NO_OVERWRITE)))))
        return;
      UINT buffer_len, bind_flags;
      // a deferred predicate is decided on replay. a rename here would also replace the skipped buffer.
      if (auto dynamic = GetDynamicBuffer(pDstResource, &buffer_len, &bind_flags);
          dynamic && (immediate || !within_predicated_operation_)) {
        auto resource = GetResourceCommon(pDstResource);
        if ((CopyFlags & D3D11_COPY_DISCARD) || (copy_len == buffer_len && !copy_offset)) {
          auto [allocation, sub] = DiscardBuffer(resource, dynamic, bind_flags);
          allocation->updateContents(copy_offset, pSrcData, copy_len, sub);
          return;
        }
        WrittenInPass(resource);
        if (CopyFlags & D3D11_COPY_NO_OVERWRITE) {
          auto [allocation, sub] = MapDynamicBuffer(dynamic, D3D11_MAP_WRITE_NO_OVERWRITE);
          if (allocation) {
            allocation->updateContents(copy_offset, pSrcData, copy_len, sub);
            return;
          }
          // before the list's first discard, only the execution-time buffer has the untouched bytes.
        }
      }
      Rc<Buffer> dst;
      if (auto bindable = GetResourceCommon(pDstResource))
        dst = bindable->buffer();
      if (dst) {
        auto [mapped, staging_buffer, offset] = AllocateStagingBuffer(copy_len, 16);
        memcpy(mapped, pSrcData, copy_len);
        auto hoisted = HoistedUpdate(GetResourceCommon(pDstResource));
        if (!hoisted)
          SwitchToBlitEncoder(CommandBufferState::UpdateBlitEncoderActive);
        UseWrappedSubresource(pDstResource, DstSubresource, true);
        auto upload_op = [staging_buffer, offset, dst = std::move(dst), copy_offset,
                          copy_len](ArgumentEncodingContext &enc) {
          auto [dst_buffer, dst_offset] = enc.access(dst, copy_offset, copy_len, ResourceAccess::Write);
          auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
          cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
          cmd.copy_length = copy_len;
          cmd.src = staging_buffer;
          cmd.src_offset = offset;
          cmd.dst = dst_buffer->buffer();
          cmd.dst_offset = copy_offset + dst_offset;
        };
        EmitCopy(hoisted, std::move(upload_op));
      } else {
        UNREACHABLE
      }
      return;
    }

    UpdateTexture(TextureUpdateCommand(Dst, DstSubresource, pDstBox), pSrcData, SrcRowPitch, SrcDepthPitch, CopyFlags);
  }

  void
  STDMETHODCALLTYPE
  DiscardResource(ID3D11Resource *pResource) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (auto texture = pResource ? GetTexture(pResource) : nullptr)
      DiscardTexture(texture);
  }

  // DiscardResource and DiscardView store and load nothing of the textures they discard whole
  // (ArgumentEncodingContext::discardTexture); a buffer's discard does nothing
  void
  DiscardTexture(Rc<Texture> texture) {
    // a pass drawing to it ends: what it drew is discarded, and a draw after starts the next
    bool bound = state_.OutputMerger.DSV && state_.OutputMerger.DSV->texture() == texture;
    for (auto &rtv : state_.OutputMerger.RTVs)
      bound |= rtv && rtv->texture() == texture;
    if (bound)
      InvalidateCurrentPass();
    EmitST([texture = std::move(texture)](ArgumentEncodingContext &enc) { enc.discardTexture(texture.ptr()); });
  }

  void
  STDMETHODCALLTYPE
  DiscardView(ID3D11View *pResourceView) override {
    DiscardView1(pResourceView, 0, 0);
  }

  void
  STDMETHODCALLTYPE
  DiscardView1(ID3D11View *pResourceView, const D3D11_RECT *pRects, UINT NumRects) override {
    std::lock_guard<mutex_t> lock(mutex);
    // a view of the whole of a texture of one subresource, without rectangles, discards the texture
    if (!pResourceView || (pRects && NumRects))
      return;
    ID3D11Resource *resource = nullptr;
    pResourceView->GetResource(&resource);
    auto texture = resource ? GetTexture(resource) : nullptr;
    if (resource)
      resource->Release();
    if (texture && texture->miplevelCount() == 1 && texture->arrayLength() == 1 &&
        texture->textureType() != WMTTextureType3D)
      DiscardTexture(texture);
  }
#pragma endregion

#pragma region DrawCall

  void
  STDMETHODCALLTYPE
  Draw(UINT VertexCount, UINT StartVertexLocation) override {
    DrawDirect<false>({VertexCount, 1, StartVertexLocation, 0, 0});
  }

  void
  STDMETHODCALLTYPE
  DrawIndexed(UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation) override {
    DrawDirect<true>({IndexCount, 1, StartIndexLocation, BaseVertexLocation, 0});
  }

  void
  STDMETHODCALLTYPE
  DrawInstanced(UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation)
      override {
    DrawDirect<false>({VertexCountPerInstance, InstanceCount, StartVertexLocation, 0, StartInstanceLocation});
  }

  void
  STDMETHODCALLTYPE
  DrawIndexedInstanced(
      UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation,
      UINT StartInstanceLocation
  ) override {
    DrawDirect<true>(
        {IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation}
    );
  }

  void
  STDMETHODCALLTYPE
  DrawIndexedInstancedIndirect(ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs) override {
    DrawIndirect<true>(pBufferForArgs, AlignedByteOffsetForArgs);
  }

  void
  STDMETHODCALLTYPE
  DrawInstancedIndirect(ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs) override {
    DrawIndirect<false>(pBufferForArgs, AlignedByteOffsetForArgs);
  }

  // what every draw does before it encodes: the lock, the predicate, the topology and the pipeline (`args`: an indirect
  // draw's arguments). `encode` takes the status, the Metal primitive and the patch's control points
  template <bool Indexed, typename Encode>
  void
  DrawCall(ID3D11Buffer *args, Encode &&encode) {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;
    WMTPrimitiveType primitive;
    uint32_t control_points;
    if (!to_metal_primitive_type(state_.InputAssembler.Topology, primitive, control_points))
      return;
    auto status = PreDraw<Indexed>(args);
    if (status != DrawCallStatus::Invalid)
      encode(status, primitive, control_points);
  }

  static void
  BindVertexBase(ArgumentEncodingContext &enc, WMT::Buffer buffer, uint64_t offset) {
    auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setbuffer>();
    cmd.type = WMTRenderCommandSetVertexBuffer;
    cmd.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;
    cmd.buffer = buffer;
    cmd.offset = offset;
  }

  // reading [[base_vertex]] makes Metal re-encode even unchanged draws
  void
  SetVertexBase(uint32_t base) {
    if (pass_vertex_base_ == base || !GetManagedShader<PipelineStage::Vertex>()->reflection().VertexID)
      return;
    pass_vertex_base_ = base;
    auto offset = PreAllocateArgumentBuffer(sizeof(base), alignof(uint32_t));
    EmitST([=](ArgumentEncodingContext &enc) {
      *enc.getMappedArgumentBuffer<uint32_t>(offset) = base;
      BindVertexBase(enc, enc.getFinalArgumentBuffer(), enc.getFinalArgumentBufferOffset(offset));
    });
  }

  template <bool Indexed>
  void
  DrawDirect(DirectDraw draw) {
    if (unlikely(!draw.count || !draw.instances))
      return;
    DrawCall<Indexed>(nullptr, [&](DrawCallStatus status, WMTPrimitiveType primitive, uint32_t control_points) {
      CountDraw(draw.count, draw.instances);
      if (status == DrawCallStatus::Tessellation)
        return TessellationDraw<Indexed>(control_points, draw);
      if (status == DrawCallStatus::Geometry) {
        GeometryDraw<Indexed>(draw);
        if (!StreamOutputRasterizes<Indexed>())
          return;
      }
      SetVertexBase(Indexed ? uint32_t(draw.base_vertex) : draw.start);
      if constexpr (Indexed) {
        auto index_type =
            state_.InputAssembler.IndexBufferFormat == DXGI_FORMAT_R32_UINT ? WMTIndexTypeUInt32 : WMTIndexTypeUInt16;
        UINT index_size = index_type == WMTIndexTypeUInt32 ? sizeof(uint32_t) : sizeof(uint16_t);
        auto index_offset = state_.InputAssembler.IndexBufferOffset + draw.start * index_size;
        EmitRasterDraw([=](ArgumentEncodingContext &enc) {
          auto [index_buffer, index_sub_offset] = enc.currentIndexBuffer();
          if (enc.pipelineStatisticsActive())
            enc.countPipelineStatistics(
                draw.count, draw.instances, get_primitive_vertex_count(primitive), index_size,
                index_offset + index_sub_offset
            );
          enc.bumpVisibilityResultOffset();
          enc.resolveRenderPassBarrier();
          auto &cmd = enc.encodeRenderCommand<wmtcmd_render_draw_indexed>();
          cmd.type = WMTRenderCommandDrawIndexed;
          cmd.primitive_type = primitive;
          cmd.index_count = draw.count;
          cmd.index_type = index_type;
          cmd.index_buffer = index_buffer;
          cmd.index_buffer_offset = index_offset + index_sub_offset;
          cmd.base_vertex = draw.base_vertex;
          cmd.base_instance = draw.start_instance;
          cmd.instance_count = draw.instances;
        });
      } else {
        EmitRasterDraw([=](ArgumentEncodingContext &enc) {
          if (enc.pipelineStatisticsActive())
            enc.countPipelineStatistics(draw.count, draw.instances, get_primitive_vertex_count(primitive));
          enc.bumpVisibilityResultOffset();
          enc.resolveRenderPassBarrier();
          enc.drawPrimitives(primitive, {draw.count, draw.instances, draw.start, draw.start_instance});
        });
      }
    });
  }

  template <bool Indexed>
  void
  DrawIndirect(ID3D11Buffer *args, UINT args_offset) {
    DrawCall<Indexed>(args, [&](DrawCallStatus status, WMTPrimitiveType primitive, uint32_t control_points) {
      auto bindable = GetResourceCommon(args);
      if (!bindable)
        return;
      UseWrappedResource(bindable, {}, false);
      auto arg_buffer = bindable->buffer();
      if (status == DrawCallStatus::Tessellation)
        return TessellationDrawIndirect<Indexed>(control_points, arg_buffer, args_offset);
      if (status == DrawCallStatus::Geometry) {
        GeometryDrawIndirect<Indexed>(arg_buffer, args_offset);
        if (!StreamOutputRasterizes<Indexed>())
          return;
      }
      auto index_type =
          state_.InputAssembler.IndexBufferFormat == DXGI_FORMAT_R32_UINT ? WMTIndexTypeUInt32 : WMTIndexTypeUInt16;
      auto index_offset = state_.InputAssembler.IndexBufferOffset;
      bool bind_base = GetManagedShader<PipelineStage::Vertex>()->reflection().VertexID;
      if (bind_base)
        pass_vertex_base_.reset();
      EmitRasterDraw([=](ArgumentEncodingContext &enc) {
        auto [buffer, buffer_offset] = enc.access<PipelineStage::Vertex>(
            arg_buffer, args_offset, sizeof(DrawArguments<Indexed>), ResourceAccess::Read
        );
        auto [index_buffer, index_sub_offset] = Indexed ? enc.currentIndexBuffer() : decltype(enc.currentIndexBuffer()){};
        if (enc.pipelineStatisticsActive()) {
          // the count's vertex function reads the arguments by address
          enc.makeResident<PipelineStage::Vertex, PipelineKind::Ordinary>(arg_buffer.ptr());
          enc.countPipelineStatistics(
              0, 0, get_primitive_vertex_count(primitive),
              Indexed ? (index_type == WMTIndexTypeUInt32 ? sizeof(uint32_t) : sizeof(uint16_t)) : 0,
              Indexed ? index_offset + index_sub_offset : 0, 0, buffer->gpuAddress() + buffer_offset + args_offset
          );
        }
        enc.bumpVisibilityResultOffset();
        enc.resolveRenderPassBarrier();
        if (bind_base) {
          constexpr size_t base = Indexed ? offsetof(MULLION_DRAW_INDEXED_ARGUMENTS, BaseVertex)
                                          : offsetof(MULLION_DRAW_ARGUMENTS, StartVertex);
          BindVertexBase(enc, buffer->buffer(), buffer_offset + args_offset + base);
        }
        auto &cmd = enc.encodeRenderCommand<
            std::conditional_t<Indexed, wmtcmd_render_draw_indexed_indirect, wmtcmd_render_draw_indirect>>();
        cmd.type = Indexed ? WMTRenderCommandDrawIndexedIndirect : WMTRenderCommandDrawIndirect;
        cmd.primitive_type = primitive;
        cmd.indirect_args_buffer = buffer->buffer();
        cmd.indirect_args_offset = args_offset + buffer_offset;
        if constexpr (Indexed) {
          cmd.index_type = index_type;
          cmd.index_buffer = index_buffer;
          cmd.index_buffer_offset = index_offset + index_sub_offset;
        }
      });
    });
  }

  // the index buffer a mesh draw reads: an empty view of zeros when none is bound, none for a draw without indices
  template <bool Indexed>
  auto
  MeshIndexBuffer() {
    const auto format = IndexFormat<Indexed>();
    auto IndexBufferOffset = state_.InputAssembler.IndexBufferOffset;
    auto index_view_offset =
        format == SM50_INDEX_BUFFER_FORMAT_VIEW
            ? PreAllocateArgumentBuffer(sizeof(D3D12_INDEX_BUFFER_VIEW), alignof(D3D12_INDEX_BUFFER_VIEW))
            : 0;
    return [=](ArgumentEncodingContext &enc) -> std::tuple<WMT::Buffer, uint64_t, uint32_t> {
      if (format == SM50_INDEX_BUFFER_FORMAT_NONE)
        return {};
      if (format == SM50_INDEX_BUFFER_FORMAT_VIEW) {
        *enc.getMappedArgumentBuffer<D3D12_INDEX_BUFFER_VIEW>(index_view_offset) = {0, 0, DXGI_FORMAT_R16_UINT};
        return {enc.getFinalArgumentBuffer(), enc.getFinalArgumentBufferOffset(index_view_offset), 0};
      }
      auto [buffer, offset] = enc.currentIndexBuffer();
      return {buffer, IndexBufferOffset + offset,
              format == SM50_INDEX_BUFFER_FORMAT_UINT32 ? sizeof(uint32_t) : sizeof(uint16_t)};
    };
  }

  template <bool Indexed>
  void
  TessellationDraw(uint32_t control_points, DirectDraw draw) {
    auto index_buffer = MeshIndexBuffer<Indexed>();
    auto arguments_offset = PreAllocateArgumentBuffer(sizeof(DrawArguments<Indexed>), 32);
    auto max_object_threadgroups = max_object_threadgroups_;
    EmitOP([=](ArgumentEncodingContext &enc) {
      *enc.getMappedArgumentBuffer<DrawArguments<Indexed>>(arguments_offset) = draw.arguments<Indexed>();
      auto patches = draw.count / control_points;
      if (!patches)
        return;
      auto threads_per_patch = enc.tess_threads_per_patch;
      auto patch_per_group = 32 / threads_per_patch;
      auto groups = (patches - 1) / patch_per_group + 1;
      if (uint64_t(groups) * draw.instances * enc.tess_parts > max_object_threadgroups) {
        WARN("Omitted mesh draw (TS) because of too many object threadgroups (", groups, "x", draw.instances, ")");
        return;
      }
      auto [ib, ib_offset, ib_stride] = index_buffer(enc);
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(
            draw.count, draw.instances, std::pair{control_points, control_points}, ib_stride, ib_offset,
            Indexed ? draw.start : 0
        );
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      auto encode = [&] {
        auto &cmd = enc.encodeRenderCommand<std::conditional_t<
            Indexed, wmtcmd_render_mullion_tessellation_mesh_draw_indexed,
            wmtcmd_render_mullion_tessellation_mesh_draw>>();
        cmd.type = Indexed ? WMTRenderCommandMullionTessellationMeshDrawIndexed
                           : WMTRenderCommandMullionTessellationMeshDraw;
        cmd.draw_arguments_offset = enc.getFinalArgumentBufferOffset(arguments_offset);
        cmd.instance_count = draw.instances;
        cmd.threads_per_patch = threads_per_patch;
        cmd.patch_per_group = patch_per_group;
        cmd.patch_per_mesh_instance = groups;
        cmd.parts = enc.tess_parts;
        if constexpr (Indexed) {
          cmd.index_buffer = ib;
          cmd.index_buffer_offset = ib_offset;
        }
      };
      TessellationStreamOutput(enc, groups, draw.instances, encode);
    });
  }

  // a tessellated draw, which with stream output runs twice (encodeStreamOutputDraw): its object threadgroups are
  // `groups` patch groups of each of `instances`, each with the pipeline's workloads. no `groups` is an indirect draw's,
  // whose marshal sizes its scratch. returns the stream output targets' address, or 0 for none
  template <typename Draw>
  static uint64_t
  TessellationStreamOutput(ArgumentEncodingContext &enc, uint32_t groups, uint32_t instances, Draw &&draw) {
    auto encoder = enc.currentRenderEncoder();
    if (!encoder->so_count_pso) {
      draw();
      return 0;
    }
    return enc.encodeStreamOutputDraw(
        groups, instances, encoder->so_workload_invocations, draw, encoder->so_workloads
    );
  }

  // the geometry shader's input primitive (D3D10_SB_PRIMITIVE), 0 without one
  uint32_t
  GeometryShaderInput() {
    auto GS = GetManagedShader<PipelineStage::Geometry>();
    return GS ? GS->reflection().GeometryShader.Primitive : 0;
  }

  template <bool Indexed>
  void
  GeometryDraw(DirectDraw draw) {
    auto index_buffer = MeshIndexBuffer<Indexed>();
    auto arguments_offset = PreAllocateArgumentBuffer(sizeof(DrawArguments<Indexed>), 32);
    auto max_object_threadgroups = max_object_threadgroups_;
    auto mesh_budget = mesh_bytes_per_draw_;
    auto vertex_registers = GetManagedShader<PipelineStage::Vertex>()->reflection().NumOutputElement;
    auto gs_primitive = GeometryShaderInput();
    EmitOP([=, topo = state_.InputAssembler.Topology](ArgumentEncodingContext &enc) {
      *enc.getMappedArgumentBuffer<DrawArguments<Indexed>>(arguments_offset) = draw.arguments<Indexed>();
      auto [ib, ib_offset, ib_stride] = index_buffer(enc);
      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topo, vertex_registers, gs_primitive);
      // not one primitive fits an object threadgroup's payload, or they are not the geometry shader's
      if (!vertex_increment_per_wrap)
        return;
      auto warp_count = (draw.count - 1) / vertex_increment_per_wrap + 1;
      auto encoder = enc.currentRenderEncoder();
      auto parts = geometry_draw_parts(
          warp_count, draw.instances,
          get_gs_max_object_threadgroups(
              topo, vertex_registers, encoder->geometry_mesh_instances, max_object_threadgroups, mesh_budget,
              encoder->geometry_mesh_invocations
          )
      );
      if (!parts)
        return;
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(
            draw.count, draw.instances, get_primitive_vertex_count(topo), ib_stride, ib_offset,
            Indexed ? draw.start : 0
        );
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      auto encode = [&] {
        auto &cmd = enc.encodeRenderCommand<
            std::conditional_t<Indexed, wmtcmd_render_mullion_geometry_draw_indexed, wmtcmd_render_mullion_geometry_draw>>();
        cmd.type = Indexed ? WMTRenderCommandMullionGeometryDrawIndexed : WMTRenderCommandMullionGeometryDraw;
        cmd.draw_arguments_offset = enc.getFinalArgumentBufferOffset(arguments_offset);
        cmd.instance_count = draw.instances;
        cmd.warp_count = warp_count;
        cmd.vertex_per_warp = vertex_per_warp;
        cmd.max_object_threadgroups = *parts;
        // a geometry shader invocation a thread
        cmd.mesh_threads = encoder->geometry_mesh_invocations;
        cmd.pack_instances = 0;
        if constexpr (Indexed) {
          cmd.index_buffer = ib;
          cmd.index_buffer_offset = ib_offset;
        }
      };
      if (encoder->so_count_pso)
        enc.encodeStreamOutputDraw(warp_count, draw.instances, vertex_per_warp * encoder->so_geometry_instances, encode);
      else
        encode();
    });
  }

  template <bool Indexed>
  void
  GeometryDrawIndirect(const Rc<Buffer> &arg_buffer, UINT args_offset) {
    auto index_buffer = MeshIndexBuffer<Indexed>();
    auto max_object_threadgroups = max_object_threadgroups_;
    auto mesh_budget = mesh_bytes_per_draw_;
    auto vertex_registers = GetManagedShader<PipelineStage::Vertex>()->reflection().NumOutputElement;
    auto gs_primitive = GeometryShaderInput();
    EmitOP([=, topo = state_.InputAssembler.Topology](ArgumentEncodingContext &enc) {
      auto [buffer, buffer_offset] = enc.access<PipelineStage::Vertex>(
          arg_buffer, args_offset, sizeof(DrawArguments<Indexed>), ResourceAccess::Read
      );
      auto encoder = enc.currentRenderEncoder();
      auto max_part = get_gs_max_object_threadgroups(
          topo, vertex_registers, encoder->geometry_mesh_instances, max_object_threadgroups, mesh_budget,
          encoder->geometry_mesh_invocations
      );
      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topo, vertex_registers, gs_primitive);
      uint32_t invocations = vertex_per_warp * encoder->so_geometry_instances;
      // each part's origin (8 bytes), then each part's grid
      auto parts = indirect_geometry_parts(max_part, enc.indirectGeometryBound(encoder->so_count_pso ? invocations : 0));
      auto dispatch_arg = enc.allocateTempBuffer1(parts * (8 + sizeof(MULLION_DISPATCH_ARGUMENTS)), 8);
      auto grids = dispatch_arg.offset + parts * 8;
      // not one primitive fits an object threadgroup's payload, or they are not the geometry shader's
      if (!vertex_increment_per_wrap)
        return;
      auto [ib, ib_offset, ib_stride] = index_buffer(enc);
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(
            0, 0, get_primitive_vertex_count(topo), ib_stride, ib_offset, 0,
            buffer->gpuAddress() + buffer_offset + args_offset
        );
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      auto encode = [&] {
        auto &cmd = enc.encodeRenderCommand<std::conditional_t<
            Indexed, wmtcmd_render_mullion_geometry_draw_indexed_indirect,
            wmtcmd_render_mullion_geometry_draw_indirect>>();
        cmd.type =
            Indexed ? WMTRenderCommandMullionGeometryDrawIndexedIndirect : WMTRenderCommandMullionGeometryDrawIndirect;
        cmd.dispatch_args_buffer = dispatch_arg.gpu_buffer;
        cmd.dispatch_args_offset = grids;
        cmd.vertex_per_warp = vertex_per_warp;
        cmd.parts = parts;
        cmd.origins_offset = dispatch_arg.offset;
        cmd.mesh_threads = encoder->geometry_mesh_invocations;
        cmd.indirect_args_buffer = buffer->buffer();
        cmd.indirect_args_offset = buffer_offset + args_offset;
        cmd.imm_draw_arguments = enc.getFinalArgumentBuffer();
        if constexpr (Indexed) {
          cmd.index_buffer = ib;
          cmd.index_buffer_offset = ib_offset;
        }
      };
      // with stream output, the marshal sizes the draw's scratch from the arguments it reads
      uint64_t targets = 0;
      if (encoder->so_count_pso)
        targets = enc.encodeStreamOutputDraw(0, 0, invocations, encode);
      else
        encode();
      enc.encodeGSDispatchArgumentsMarshal(
          buffer->buffer(), buffer->gpuAddress() + buffer_offset, args_offset, vertex_increment_per_wrap,
          dispatch_arg.gpu_buffer, dispatch_arg.gpu_address, grids, max_part, parts,
          dispatch_arg.gpu_address + dispatch_arg.offset, targets, invocations
      );
    });
  }

  template <bool Indexed>
  void
  TessellationDrawIndirect(uint32_t control_points, const Rc<Buffer> &arg_buffer, UINT args_offset) {
    auto index_buffer = MeshIndexBuffer<Indexed>();
    auto max_object_threadgroups = max_object_threadgroups_;
    EmitOP([=](ArgumentEncodingContext &enc) {
      auto [buffer, buffer_offset] = enc.access<PipelineStage::Vertex>(
          arg_buffer, args_offset, sizeof(DrawArguments<Indexed>), ResourceAccess::Read
      );
      auto dispatch_arg = enc.allocateTempBuffer1(sizeof(MULLION_DISPATCH_ARGUMENTS), 4);
      auto [ib, ib_offset, ib_stride] = index_buffer(enc);
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(
            0, 0, std::pair{control_points, control_points}, ib_stride, ib_offset, 0,
            buffer->gpuAddress() + buffer_offset + args_offset
        );
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      auto encode = [&] {
        auto &cmd = enc.encodeRenderCommand<std::conditional_t<
            Indexed, wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect,
            wmtcmd_render_mullion_tessellation_mesh_draw_indirect>>();
        cmd.type = Indexed ? WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect
                           : WMTRenderCommandMullionTessellationMeshDrawIndirect;
        cmd.dispatch_args_buffer = dispatch_arg.gpu_buffer;
        cmd.dispatch_args_offset = dispatch_arg.offset;
        cmd.patch_per_group = 32 / enc.tess_threads_per_patch;
        cmd.threads_per_patch = enc.tess_threads_per_patch;
        cmd.indirect_args_buffer = buffer->buffer();
        cmd.indirect_args_offset = buffer_offset + args_offset;
        cmd.imm_draw_arguments = enc.getFinalArgumentBuffer();
        if constexpr (Indexed) {
          cmd.index_buffer = ib;
          cmd.index_buffer_offset = ib_offset;
        }
      };
      TessellationDispatchMarshal(
          enc, buffer->buffer(), buffer->gpuAddress() + buffer_offset, args_offset, control_points, dispatch_arg,
          max_object_threadgroups, TessellationStreamOutput(enc, 0, 0, encode)
      );
    });
  }

  // the marshal that makes an indirect tessellated draw's grid from its arguments (`args_va`, `args_offset` past it):
  // with stream output at `targets`, the one that also gives the targets their scratch
  static void
  TessellationDispatchMarshal(
      ArgumentEncodingContext &enc, WMT::Buffer args, uint64_t args_va, uint32_t args_offset, uint32_t control_points,
      const auto &dispatch, uint64_t max_object_threadgroups, uint64_t targets
  ) {
    auto patch_per_group = 32 / enc.tess_threads_per_patch;
    auto encoder = enc.currentRenderEncoder();
    if (targets)
      enc.encodeGSDispatchArgumentsMarshal(
          args, args_va, args_offset, 1, dispatch.gpu_buffer, dispatch.gpu_address, dispatch.offset,
          max_object_threadgroups, enc.tess_parts, 0, targets, encoder->so_workload_invocations, control_points,
          patch_per_group, encoder->so_workloads
      );
    else
      enc.encodeTSDispatchArgumentsMarshal(
          args, args_va, args_offset, control_points, patch_per_group, enc.tess_parts, dispatch.gpu_buffer,
          dispatch.gpu_address, dispatch.offset, max_object_threadgroups
      );
  }

  void
  STDMETHODCALLTYPE
  DrawAuto() override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    WMTPrimitiveType Primitive;
    uint32_t ControlPointCount;
    if (!to_metal_primitive_type(state_.InputAssembler.Topology, Primitive, ControlPointCount))
      return;
    auto &vertex_buffers = state_.InputAssembler.VertexBuffers;
    if (!vertex_buffers.test_bound(0) || !vertex_buffers[0].Stride)
      return;
    auto &slot = vertex_buffers[0];
    // the draw's arguments are made as its pass starts, from what stream output filled in the passes before
    InvalidateCurrentPass(true);
    DrawCallStatus status = PreDraw<false>();
    if (status == DrawCallStatus::Invalid)
      return;
    if (status == DrawCallStatus::Ordinary) {
      UploadBindings<PipelineKind::Ordinary, PipelineStage::Vertex, PipelineStage::Pixel>(state_.OutputMerger.UAVs);
      SetVertexBase(0);
    }
    auto max_object_threadgroups = max_object_threadgroups_;
    auto mesh_budget = mesh_bytes_per_draw_;
    auto vertex_registers = GetManagedShader<PipelineStage::Vertex>()->reflection().NumOutputElement;
    auto gs_primitive = GeometryShaderInput();
    auto ordinary = [Primitive](ArgumentEncodingContext &enc) {
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(0, 0, get_primitive_vertex_count(Primitive), 0, 0, 0,
                                    enc.draw_auto_arguments.gpu_address + enc.draw_auto_arguments.offset);
      auto &cmd = enc.encodeRenderCommand<wmtcmd_render_draw_indirect>();
      cmd.type = WMTRenderCommandDrawIndirect;
      cmd.primitive_type = Primitive;
      cmd.indirect_args_buffer = enc.draw_auto_arguments.gpu_buffer;
      cmd.indirect_args_offset = enc.draw_auto_arguments.offset;
    };
    EmitOP([=, topo = state_.InputAssembler.Topology, offset = slot.Offset, stride = slot.Stride,
            vertices = slot.Buffer->buffer(),
            filled = slot.Buffer->streamOutputFilled()](ArgumentEncodingContext &enc) {
      auto encoder = enc.currentRenderEncoder();
      auto arguments = enc.draw_auto_arguments = enc.allocateTempBuffer1(sizeof(MULLION_DRAW_ARGUMENTS), 16);
      // a draw that does not stream out has no use for its object threadgroup count
      auto unused = enc.allocateTempBuffer1(sizeof(uint32_t), 4);
      DrawAutoArgumentsMarshal task{};
      auto [counter, counter_offset] = enc.access<PipelineStage::Vertex>(filled, vertices);
      task.filled_buffer = counter->buffer();
      task.filled_va = counter->gpuAddress() + counter_offset;
      task.draw_arguments_buffer = arguments.gpu_buffer;
      task.draw_arguments_va = arguments.gpu_address + arguments.offset;
      task.warps_buffer = unused.gpu_buffer;
      task.warps_va = unused.gpu_address + unused.offset;
      task.offset = offset;
      task.stride = stride;
      task.vertex_count_per_warp = 1;
      if (enc.pipelineStatisticsActive() && status != DrawCallStatus::Ordinary)
        enc.countPipelineStatistics(0, 0, get_primitive_vertex_count(topo), 0, 0, 0,
                                    arguments.gpu_address + arguments.offset);
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      if (status == DrawCallStatus::Geometry) {
        auto [vertex_per_warp, vertex_increment_per_warp] = get_gs_vertex_count(topo, vertex_registers, gs_primitive);
        // not one primitive fits an object threadgroup's payload, or they are not the geometry shader's
        if (!vertex_increment_per_warp)
          return;
        // the buffer bounds the vertices, and the marshal tells the targets the object threadgroups there are
        uint32_t max_vertices = offset < vertices->length() ? (vertices->length() - offset) / stride : 0;
        uint32_t max_warps = max_vertices / vertex_increment_per_warp + (max_vertices % vertex_increment_per_warp != 0);
        auto max_part = get_gs_max_object_threadgroups(
            topo, vertex_registers, encoder->geometry_mesh_instances, max_object_threadgroups, mesh_budget,
            encoder->geometry_mesh_invocations
        );
        // each part's origin (8 bytes), then each part's grid
        auto parts = indirect_geometry_parts(max_part, std::max(max_warps, 1u));
        auto dispatch = enc.allocateTempBuffer1(parts * (8 + sizeof(MULLION_DISPATCH_ARGUMENTS)), 8);
        auto grids = dispatch.offset + parts * 8;
        task.vertex_count_per_warp = vertex_increment_per_warp;
        enc.encodeGSDispatchArgumentsMarshal(
            arguments.gpu_buffer, arguments.gpu_address, arguments.offset, vertex_increment_per_warp,
            dispatch.gpu_buffer, dispatch.gpu_address, grids, max_part, parts, dispatch.gpu_address + dispatch.offset
        );
        auto draw = [&] {
          auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_geometry_draw_indirect>();
          cmd.type = WMTRenderCommandMullionGeometryDrawIndirect;
          cmd.dispatch_args_buffer = dispatch.gpu_buffer;
          cmd.dispatch_args_offset = grids;
          cmd.vertex_per_warp = vertex_per_warp;
          cmd.parts = parts;
          cmd.origins_offset = dispatch.offset;
          cmd.mesh_threads = encoder->geometry_mesh_invocations;
          cmd.indirect_args_buffer = arguments.gpu_buffer;
          cmd.indirect_args_offset = arguments.offset;
          cmd.imm_draw_arguments = enc.getFinalArgumentBuffer();
        };
        if (encoder->so_count_pso) {
          auto targets = enc.encodeStreamOutputDraw(
              std::max(max_warps, 1u), 1, vertex_per_warp * encoder->so_geometry_instances, draw
          );
          task.warps_buffer = encoder->so_targets;
          task.warps_va = targets + offsetof(SM50_STREAM_OUTPUT_TARGETS, warps);
        } else {
          draw();
        }
      } else if (status == DrawCallStatus::Tessellation) {
        auto dispatch = enc.allocateTempBuffer1(sizeof(MULLION_DISPATCH_ARGUMENTS), 4);
        auto draw = [&] {
          auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_tessellation_mesh_draw_indirect>();
          cmd.type = WMTRenderCommandMullionTessellationMeshDrawIndirect;
          cmd.dispatch_args_buffer = dispatch.gpu_buffer;
          cmd.dispatch_args_offset = dispatch.offset;
          cmd.patch_per_group = 32 / enc.tess_threads_per_patch;
          cmd.threads_per_patch = enc.tess_threads_per_patch;
          cmd.indirect_args_buffer = arguments.gpu_buffer;
          cmd.indirect_args_offset = arguments.offset;
          cmd.imm_draw_arguments = enc.getFinalArgumentBuffer();
        };
        TessellationDispatchMarshal(
            enc, arguments.gpu_buffer, arguments.gpu_address, arguments.offset, ControlPointCount, dispatch,
            max_object_threadgroups, TessellationStreamOutput(enc, 0, 0, draw)
        );
      } else {
        ordinary(enc);
      }
      enc.encodeDrawAutoArgumentsMarshal(std::move(task));
    });
    // stream output without a geometry shader rasterizes its stream as well, from the same arguments
    if (status == DrawCallStatus::Geometry && StreamOutputRasterizes<false>()) {
      SetVertexBase(0);
      EmitRasterDraw([=](ArgumentEncodingContext &enc) {
        enc.bumpVisibilityResultOffset();
        enc.resolveRenderPassBarrier();
        ordinary(enc);
      });
    }
  }

  void
  STDMETHODCALLTYPE
  Dispatch(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) override {
    // "If any of the Dispatch arguments are 0 ... nothing happens" (D3D11.3 18.6.2)
    if (!ThreadGroupCountX || !ThreadGroupCountY || !ThreadGroupCountZ)
      return;
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped || !PreDispatch())
      return;

    EmitDispatch([ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ](ArgumentEncodingContext &enc) {
      enc.resolveComputePassBarrier();
      enc.countComputePipelineStatistics({ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ});
      auto &cmd = enc.encodeComputeCommand<wmtcmd_compute_dispatch>();
      cmd.type = WMTComputeCommandDispatch;
      cmd.size = {ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ};
    });
  }

  void
  STDMETHODCALLTYPE
  DispatchIndirect(ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs) override {
    auto bindable = GetResourceCommon(pBufferForArgs);
    if (!bindable)
      return;
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped || !PreDispatch())
      return;

    UseWrappedResource(bindable, {}, false);
    pass_resources_.record(bindable, PassUse::Read);
    EmitDispatch([AlignedByteOffsetForArgs, ArgBuffer = bindable->buffer()](ArgumentEncodingContext &enc) {
      auto [buffer, buffer_offset] = enc.access(ArgBuffer, AlignedByteOffsetForArgs, 12, ResourceAccess::Read);
      enc.resolveComputePassBarrier();
      enc.countComputePipelineStatistics({}, buffer->buffer(), AlignedByteOffsetForArgs + buffer_offset);
      auto &cmd = enc.encodeComputeCommand<wmtcmd_compute_dispatch_indirect>();
      cmd.type = WMTComputeCommandDispatchIndirect;
      cmd.indirect_args_buffer = buffer->buffer();
      cmd.indirect_args_offset = AlignedByteOffsetForArgs + buffer_offset;
    });
  }
#pragma endregion

#pragma region State API

  void
  STDMETHODCALLTYPE
  GetPredication(ID3D11Predicate **ppPredicate, BOOL *pPredicateValue) override {
    std::lock_guard<mutex_t> lock(mutex);


    if (ppPredicate) {
      *ppPredicate = reinterpret_cast<ID3D11Predicate *>(ref(state_.predicate.ptr()));
    }
    if (pPredicateValue) {
      *pPredicateValue = state_.predicate_value;
    }

  }

  bool
  EmulatesD3D10() const {
    return context_state_ && context_state_->emulates_d3d10;
  }

  void
  STDMETHODCALLTYPE
  SetPredication(ID3D11Predicate *pPredicate, BOOL PredicateValue) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;


    // a predicate is a query of ours (CreatePredicate)
    state_.predicate = reinterpret_cast<MTLD3D11Query *>(pPredicate);
    state_.predicate_value = PredicateValue;
    LeavePredicatedRegion();
  }

  //-----------------------------------------------------------------------------
  // State Machine
  //-----------------------------------------------------------------------------

  void
  STDMETHODCALLTYPE
  SwapDeviceContextState(ID3DDeviceContextState *pState, ID3DDeviceContextState **ppPreviousState) override {
    std::lock_guard<mutex_t> lock(mutex);
    InitReturnPtr(ppPreviousState);
    if (!pState)
      return;
    // the state so far goes to the object that was current, which the context makes when none was set yet
    Com<MTLD3D11DeviceContextState> next = static_cast<MTLD3D11DeviceContextState *>(pState),
                                    previous = context_state_ ? context_state_.ptr() : new MTLD3D11DeviceContextState(device);
    context_state_ = next.ptr();
    if (ppPreviousState)
      *ppPreviousState = previous.ref();
    if (next == previous)
      return;
    ResetEncodingContextState();
    previous->state = std::exchange(state_, std::move(next->state));
    LeavePredicatedRegion();
    RestoreEncodingContextState();
  }

  void
  STDMETHODCALLTYPE
  ClearState() override {
    std::lock_guard<mutex_t> lock(mutex);

    ResetEncodingContextState();
    ResetD3D11ContextState();
    LeavePredicatedRegion();
  }

#pragma region InputAssembler

  void
  STDMETHODCALLTYPE
  IASetInputLayout(ID3D11InputLayout *pInputLayout) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    auto &ia = state_.InputAssembler;
    if (ia.InputLayout.ptr() == pInputLayout)
      return;
    ia.InputLayout = static_cast<IMTLD3D11InputLayout *>(pInputLayout);
    ia.layout = ia.InputLayout ? ia.InputLayout->GetManagedInputLayout() : nullptr;
    // the table packs just the layout's slots, in order
    auto slots = ia.layout ? ia.layout->input_slot_mask() : 0u;
    if (std::exchange(ia.vertex_slots, slots) != slots)
      ia.VertexBuffers.set_dirty();
    InvalidateRenderPipeline();
  }
  void
  STDMETHODCALLTYPE
  IAGetInputLayout(ID3D11InputLayout **ppInputLayout) override {
    std::lock_guard<mutex_t> lock(mutex);

    if (ppInputLayout) {
      if (state_.InputAssembler.InputLayout) {
        state_.InputAssembler.InputLayout->QueryInterface(IID_PPV_ARGS(ppInputLayout));
      } else {
        *ppInputLayout = nullptr;
      }
    }
  }

  void
  STDMETHODCALLTYPE
  IASetVertexBuffers(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppVertexBuffers, const UINT *pStrides, const UINT *pOffsets
  ) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    auto &VertexBuffers = state_.InputAssembler.VertexBuffers;
    // as Wine's wined3d: a range that starts past the slots is dropped, and one that runs past them keeps what fits
    if (!VertexBuffers.holds(StartSlot, 1))
      return;
    NumBuffers = std::min<UINT>(NumBuffers, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - StartSlot);
    for (unsigned slot = StartSlot; slot < StartSlot + NumBuffers; slot++) {
      auto pVertexBuffer = ppVertexBuffers ? GetResourceCommon(ppVertexBuffers[slot - StartSlot]) : nullptr;
      if (pVertexBuffer && (pVertexBuffer->bindFlags() & D3D11_BIND_VERTEX_BUFFER) &&
          CanBindInput<false>(pVertexBuffer)) {
        // a null array binds 0, whether the slot's buffer is new or the one bound already
        const UINT Stride = pStrides ? pStrides[slot - StartSlot] : 0;
        const UINT Offset = pOffsets ? pOffsets[slot - StartSlot] : 0;
        bool replaced = VertexBuffers.bind(slot, pVertexBuffer, pVertexBuffer->bindFlags() & OutputBindings);
        auto &entry = VertexBuffers[slot];
        if (!replaced) {
          if (Stride == entry.Stride && Offset == entry.Offset)
            continue;
          VertexBuffers.set_dirty(slot);
        }
        entry.Stride = Stride;
        entry.Offset = Offset;
      } else {
        VertexBuffers.unbind(slot);
      }
    }
  }

  void
  STDMETHODCALLTYPE
  IAGetVertexBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppVertexBuffers, UINT *pStrides, UINT *pOffsets)
      override {
    std::lock_guard<mutex_t> lock(mutex);

    auto &buffers = state_.InputAssembler.VertexBuffers;
    for (unsigned i = 0; i < NumBuffers; i++) {
      auto slot = uint64_t(StartSlot) + i;
      auto entry = buffers.test_bound(slot) ? &buffers[slot] : nullptr;
      if (ppVertexBuffers) {
        if (entry)
          entry->Buffer->QueryInterface(IID_PPV_ARGS(&ppVertexBuffers[i]));
        else
          ppVertexBuffers[i] = nullptr;
      }
      if (pStrides)
        pStrides[i] = entry ? entry->Stride : 0;
      if (pOffsets)
        pOffsets[i] = entry ? entry->Offset : 0;
    }
  }

  // the context owns the public binding. the next graphics upload takes the buffer for replay.
  Rc<Buffer> pending_index_;

  void
  UnbindIndexBuffer() {
    state_.InputAssembler.IndexBuffer = nullptr;
    pending_index_ = nullptr;
    EmitST([](ArgumentEncodingContext &enc) { enc.bindIndexBuffer({}); });
  }

  void
  STDMETHODCALLTYPE
  IASetIndexBuffer(ID3D11Buffer *pIndexBuffer, DXGI_FORMAT Format, UINT Offset) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    auto pBuffer = GetResourceCommon(pIndexBuffer);
    // the buffer, format and offset the context has are bound already
    if (pBuffer && state_.InputAssembler.IndexBuffer.ptr() == pBuffer &&
        state_.InputAssembler.IndexBufferFormat == Format && state_.InputAssembler.IndexBufferOffset == Offset)
      return;
    if (pBuffer && (pBuffer->bindFlags() & D3D11_BIND_INDEX_BUFFER) && CanBindInput<false>(pBuffer)) {
      state_.InputAssembler.IndexBuffer = pBuffer;
      pending_index_ = state_.InputAssembler.IndexBuffer->buffer();
    } else {
      UnbindIndexBuffer();
    }
    state_.InputAssembler.IndexBufferFormat = Format;
    state_.InputAssembler.IndexBufferOffset = Offset;
  }
  void
  STDMETHODCALLTYPE
  IAGetIndexBuffer(ID3D11Buffer **pIndexBuffer, DXGI_FORMAT *Format, UINT *Offset) override {
    std::lock_guard<mutex_t> lock(mutex);

    if (pIndexBuffer) {
      if (state_.InputAssembler.IndexBuffer) {
        state_.InputAssembler.IndexBuffer->QueryInterface(IID_PPV_ARGS(pIndexBuffer));
      } else {
        *pIndexBuffer = nullptr;
      }
    }
    if (Format != NULL)
      *Format = state_.InputAssembler.IndexBufferFormat;
    if (Offset != NULL)
      *Offset = state_.InputAssembler.IndexBufferOffset;
  }
  void
  STDMETHODCALLTYPE
  IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY Topology) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    if (state_.InputAssembler.Topology != Topology) {
      state_.InputAssembler.Topology = Topology;
      InvalidateRenderPipeline();
    }
  }
  void
  STDMETHODCALLTYPE
  IAGetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY *pTopology) override {
    std::lock_guard<mutex_t> lock(mutex);

    if (pTopology) {
      *pTopology = state_.InputAssembler.Topology;
    }
  }
#pragma endregion

// each stage's entry points are its case of one template
#define MULLION_STAGE_METHODS(P, Stage, Shader)                                                                       \
  void STDMETHODCALLTYPE P##SetShader(Shader *pShader, ID3D11ClassInstance *const *ppClassInstances,                  \
                                      UINT NumClassInstances) override {                                             \
    SetShader<PipelineStage::Stage, Shader>(pShader, ppClassInstances, NumClassInstances);                           \
  }                                                                                                                   \
  void STDMETHODCALLTYPE P##GetShader(Shader **ppShader, ID3D11ClassInstance **ppClassInstances,                      \
                                      UINT *pNumClassInstances) override {                                           \
    GetShader<PipelineStage::Stage, Shader>(ppShader, ppClassInstances, pNumClassInstances);                         \
  }                                                                                                                   \
  void STDMETHODCALLTYPE P##SetShaderResources(UINT StartSlot, UINT NumViews,                                         \
                                               ID3D11ShaderResourceView *const *ppViews) override {                  \
    SetShaderResource<PipelineStage::Stage>(StartSlot, NumViews, ppViews);                                            \
  }                                                                                                                   \
  void STDMETHODCALLTYPE P##GetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **ppViews)     \
      override {                                                                                                      \
    GetShaderResource<PipelineStage::Stage>(StartSlot, NumViews, ppViews);                                            \
  }                                                                                                                   \
  void STDMETHODCALLTYPE P##SetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *ppSamplers)      \
      override {                                                                                                      \
    SetSamplers<PipelineStage::Stage>(StartSlot, NumSamplers, ppSamplers);                                            \
  }                                                                                                                   \
  void STDMETHODCALLTYPE P##GetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **ppSamplers) override { \
    GetSamplers<PipelineStage::Stage>(StartSlot, NumSamplers, ppSamplers);                                            \
  }                                                                                                                   \
  void STDMETHODCALLTYPE P##SetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppBuffers)       \
      override {                                                                                                      \
    SetConstantBuffer<PipelineStage::Stage>(StartSlot, NumBuffers, ppBuffers, nullptr, nullptr);                      \
  }                                                                                                                   \
  void STDMETHODCALLTYPE P##GetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppBuffers) override {  \
    GetConstantBuffer<PipelineStage::Stage>(StartSlot, NumBuffers, ppBuffers, nullptr, nullptr);                      \
  }                                                                                                                   \
  void STDMETHODCALLTYPE P##SetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppBuffers,      \
                                                const UINT *pFirstConstant, const UINT *pNumConstants) override {    \
    SetConstantBuffer<PipelineStage::Stage>(StartSlot, NumBuffers, ppBuffers, pFirstConstant, pNumConstants);         \
  }                                                                                                                   \
  void STDMETHODCALLTYPE P##GetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppBuffers,            \
                                                UINT *pFirstConstant, UINT *pNumConstants) override {                \
    GetConstantBuffer<PipelineStage::Stage>(StartSlot, NumBuffers, ppBuffers, pFirstConstant, pNumConstants);         \
  }

  MULLION_STAGE_METHODS(VS, Vertex, ID3D11VertexShader)
  MULLION_STAGE_METHODS(PS, Pixel, ID3D11PixelShader)
  MULLION_STAGE_METHODS(GS, Geometry, ID3D11GeometryShader)
  MULLION_STAGE_METHODS(HS, Hull, ID3D11HullShader)
  MULLION_STAGE_METHODS(DS, Domain, ID3D11DomainShader)
  MULLION_STAGE_METHODS(CS, Compute, ID3D11ComputeShader)
#undef MULLION_STAGE_METHODS

#pragma region GeometryShader











  bool
  ValidateMultiSOTargets(UINT NumBuffers, ID3D11Buffer *const *ppSOTargets) {
    for (unsigned i = 0; i < NumBuffers; i++) {
      if (auto buffer = ppSOTargets[i]) {
        for (unsigned j = 0; j < i; j++) {
          if (buffer == ppSOTargets[j])
            return false;
        }
      }
    }
    return true;
  }

  void
  STDMETHODCALLTYPE
  SOSetTargets(UINT NumBuffers, ID3D11Buffer *const *ppSOTargets, const UINT *pOffsets) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    if (!ValidateMultiSOTargets(NumBuffers, ppSOTargets))
      return;

    for (unsigned slot = 0; slot < D3D11_SO_BUFFER_SLOT_COUNT; slot++) {
      auto pBuffer = slot < NumBuffers ? GetResourceCommon(ppSOTargets[slot]) : nullptr;
      if (pBuffer && (pBuffer->bindFlags() & D3D11_BIND_STREAM_OUTPUT)) {
        bool replaced = state_.StreamOutput.Targets.bind(slot, pBuffer);
        auto &entry = state_.StreamOutput.Targets[slot];
        entry.Offset = pOffsets ? pOffsets[slot] : 0;
        if (replaced)
          ResolveGraphicsInputs(pBuffer);
        // an offset starts the buffer there; -1 appends after what earlier draws filled
        EmitST([=, offset = entry.Offset, buffer = pBuffer->buffer(),
                filled = pBuffer->streamOutputFilled()](ArgumentEncodingContext &enc) mutable {
          if (offset != ~0u)
            enc.queue().counter_pool.updateCounter(filled, offset);
          enc.bindStreamOutputBuffer(slot, forward_rc(buffer), forward_rc(filled));
        });
      } else if (state_.StreamOutput.Targets.unbind(slot)) {
        // a slot with no target has none to unbind, as a shader resource slot has none
        EmitST([=](ArgumentEncodingContext &enc) mutable {
          enc.bindStreamOutputBuffer(slot, {}, {});
        });
      }
    }
  }

  void
  STDMETHODCALLTYPE
  SOGetTargets(UINT NumBuffers, ID3D11Buffer **ppSOTargets) override {
    std::lock_guard<mutex_t> lock(mutex);

    if (!ppSOTargets)
      return;
    for (unsigned i = 0; i < NumBuffers; i++) {
      if (state_.StreamOutput.Targets.test_bound(i)) {
        state_.StreamOutput.Targets[i].Buffer->QueryInterface(IID_PPV_ARGS(&ppSOTargets[i]));
      } else {
        ppSOTargets[i] = nullptr;
      }
    }
  }

  void SOGetTargetsWithOffsets(UINT NumBuffers, REFIID riid, void **ppSOTargets,
                               UINT *pOffsets) override {
    std::lock_guard<mutex_t> lock(mutex);

    for (unsigned i = 0; i < NumBuffers; i++) {
      if (state_.StreamOutput.Targets.test_bound(i)) {
        if (ppSOTargets)
          state_.StreamOutput.Targets[i].Buffer->QueryInterface(riid, &ppSOTargets[i]);
        if (pOffsets)
          pOffsets[i] = state_.StreamOutput.Targets[i].Offset;
      } else {
        if (ppSOTargets)
          ppSOTargets[i] = nullptr;
        if (pOffsets)
          pOffsets[i] = 0;
      }
    }
  }

#pragma endregion

#pragma region ComputeShader



  void
  STDMETHODCALLTYPE
  CSSetUnorderedAccessViews(
      UINT StartSlot, UINT NumUAVs, ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
      const UINT *pUAVInitialCounts
  ) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    if (!state_.ComputeStageUAV.UAVs.holds(StartSlot, NumUAVs))
      return;
    if (!ValidateMultiOutput(0, nullptr, NumUAVs, ppUnorderedAccessViews))
      return;

    auto &UAVs = state_.ComputeStageUAV.UAVs;

    for (const auto &[Slot, Bound] : UAVs) {
      if (Slot >= StartSlot && Slot < (StartSlot + NumUAVs))
        continue;
      for (uint32_t i = 0; i < NumUAVs; i++) {
        auto pUAV = static_cast<D3D11UnorderedAccessView *>(ppUnorderedAccessViews[i]);
        if (CheckOverlap(Bound.View.ptr(), pUAV) && UAVs.unbind(Slot)) {
          BindUAV<PipelineStage::Compute>(Slot, nullptr);
        }
      }
    }

    for (unsigned i = 0; i < NumUAVs; i++) {
      auto pUAV = static_cast<D3D11UnorderedAccessView *>(ppUnorderedAccessViews[i]);
      if (BindUAVSlot<PipelineStage::Compute>(UAVs, StartSlot + i, pUAV, pUAVInitialCounts ? pUAVInitialCounts[i] : ~0u))
        ResolveSRVHazard<PipelineStage::Compute>(pUAV);
    }
  }

  // binds a slot's view, or unbinds it with none, and sets the view's counter unless `initial_count` is ~0u; whether
  // the slot holds a view it did not
  template <PipelineStage Stage, typename Set>
  bool
  BindUAVSlot(Set &uavs, unsigned slot, D3D11UnorderedAccessView *uav, UINT initial_count) {
    if (!uav) {
      if (uavs.unbind(slot))
        BindUAV<Stage>(slot, nullptr);
      return false;
    }
    bool replaced = uavs.bind(slot, uav);
    if (initial_count != ~0u)
      UpdateUAVCounter(uav, initial_count);
    if (replaced)
      BindUAV<Stage>(slot, uav);
    return replaced;
  }

  void
  STDMETHODCALLTYPE
  CSGetUnorderedAccessViews(UINT StartSlot, UINT NumUAVs, ID3D11UnorderedAccessView **ppUnorderedAccessViews) override {
    std::lock_guard<mutex_t> lock(mutex);

    for (auto i = 0u; i < NumUAVs; i++) {
      if (state_.ComputeStageUAV.UAVs.test_bound(uint64_t(StartSlot) + i)) {
        state_.ComputeStageUAV.UAVs[StartSlot + i].View->QueryInterface(
            IID_PPV_ARGS(&ppUnorderedAccessViews[i])
        );
      } else {
        ppUnorderedAccessViews[i] = nullptr;
      }
    }
  }









#pragma endregion

#pragma region OutputMerger

  void
  STDMETHODCALLTYPE
  OMSetRenderTargets(
      UINT NumViews, ID3D11RenderTargetView *const *ppRenderTargetViews, ID3D11DepthStencilView *pDepthStencilView
  ) override {
    // as Wine: more views than there are slots are cut to those, UINT_MAX too, which the other call would take as
    // keeping the render targets; the UAVs from the first slot past them are none
    const UINT end = std::min<UINT>(NumViews, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
    OMSetRenderTargetsAndUnorderedAccessViews(end, ppRenderTargetViews, pDepthStencilView, end, 0, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  OMGetRenderTargets(
      UINT NumViews, ID3D11RenderTargetView **ppRenderTargetViews, ID3D11DepthStencilView **ppDepthStencilView
  ) override {
    OMGetRenderTargetsAndUnorderedAccessViews(NumViews, ppRenderTargetViews, ppDepthStencilView, 0, 0, NULL);
  }

  bool
  ValidateSetRenderTargets(
      UINT NumRTVs, ID3D11RenderTargetView *const *ppRenderTargetViews, ID3D11DepthStencilView *pDepthStencilView
  ) {
    const MTL_RENDER_PASS_ATTACHMENT_DESC *ref = nullptr, *color = nullptr;

    auto dsv = static_cast<D3D11DepthStencilView *>(pDepthStencilView);
    UINT render_target_array_length = 0, sample_count = 1, width = 0, height = 0;

    if (dsv) {
      ref = &dsv->description();
      render_target_array_length = ref->RenderTargetArrayLength;
      sample_count = ref->SampleCount;
      width = ref->Width;
      height = ref->Height;
    }

    for (unsigned i = 0; i < NumRTVs; i++) {
      auto rtv = static_cast<D3D11RenderTargetView *>(ppRenderTargetViews[i]);
      if (rtv) {
        auto &props = rtv->description();
        // the render targets are of one size (D3D11.3 17.14), which the depth stencil's may exceed
        if (color && (props.Width != color->Width || props.Height != color->Height))
          return false;
        color = &props;
        // TODO: render target type should be checked as well
        if (ref) {
          if (props.SampleCount != sample_count)
            return false;
          if (props.RenderTargetArrayLength != render_target_array_length) {
            // array length can be different only if either is 0 or 1
            if (std::max(props.RenderTargetArrayLength, render_target_array_length) != 1)
              return false;
          }
          if (width < props.Width || height < props.Height)
            return false;
          // render_target_array_length will be 1 only if all render targets are array
          render_target_array_length = std::min(render_target_array_length, props.RenderTargetArrayLength);
          width = std::min(width, props.Width);
          height = std::min(height, props.Height);
        } else {
          ref = &props;
          render_target_array_length = ref->RenderTargetArrayLength;
          sample_count = ref->SampleCount;
          width = ref->Width;
          height = ref->Height;
        }
      }
    }

    state_.OutputMerger.SampleCount = sample_count;
    state_.OutputMerger.ArrayLength = render_target_array_length;
    state_.OutputMerger.RenderTargetWidth = width;
    state_.OutputMerger.RenderTargetHeight = height;

    return true;
  };

  bool
  ValidateMultiOutput(
      UINT NumRTVs, ID3D11RenderTargetView *const *ppRTVs, UINT NumUAVs, ID3D11UnorderedAccessView *const *ppUAVs
  ) {
    if (NumRTVs == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
      NumRTVs = 0;
    if (NumUAVs == D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
      NumUAVs = 0;

    for (unsigned i = 0; i < NumRTVs; i++) {
      if (auto pRTV = static_cast<D3D11RenderTargetView *>(ppRTVs[i])) {
        for (unsigned j = 0; j < i; j++) {
          if (CheckOverlap(pRTV, static_cast<D3D11RenderTargetView *>(ppRTVs[j])))
            return false;
        }
        if (pRTV->bindFlags() & D3D11_BIND_UNORDERED_ACCESS) {
          for (uint32_t j = 0; j < NumUAVs; j++) {
            if (CheckOverlap(pRTV, static_cast<D3D11UnorderedAccessView *>(ppUAVs[j])))
              return false;
          }
        }
      }
    }

    for (unsigned i = 0; i < NumUAVs; i++) {
      if (auto pUAV = static_cast<D3D11UnorderedAccessView *>(ppUAVs[i])) {
        for (uint32_t j = 0; j < i; j++) {
          if (CheckOverlap(pUAV, static_cast<D3D11UnorderedAccessView *>(ppUAVs[j])))
            return false;
        }
      }
    }

    return true;
  }

  /**
  Resolve hazards when OM UAV is updated while RTV is kept
  Unbound RTV if a subresource conflict
  No DSV check as DSV^UAV = 1
  */
  bool
  OMResolveRTVHazard(D3D11UnorderedAccessView *pUAV) {
    if (!pUAV || (pUAV->bindFlags() & D3D11_BIND_RENDER_TARGET) == 0)
      return false;

    bool hazard = false;

    for (unsigned slot = 0; slot < state_.OutputMerger.NumRTVs; slot++) {
      if (CheckOverlap(state_.OutputMerger.RTVs[slot].ptr(), pUAV)) {
        state_.OutputMerger.RTVs[slot] = nullptr;
        hazard = true;
      }
    }

    return hazard;
  }

  template <PipelineStage Stage, typename TViewOrBuffer>
  bool
  ResolveSRVHazard(TViewOrBuffer *pViewOrBuffer) {
    if (!pViewOrBuffer || (pViewOrBuffer->bindFlags() & D3D11_BIND_SHADER_RESOURCE) == 0)
      return false;

    bool hazard = false;

    auto &SRVs = state_.ShaderStages[Stage].SRVs;

    for (auto it = SRVs.hazard_begin(); it != SRVs.hazard_end(); it++) {
      const auto & [Slot, Bound] = *it;
      if (CheckOverlap(Bound.SRV.ptr(), pViewOrBuffer)) {
        SRVs.unbind(Slot);
        hazard = true;
      }
    }

    return hazard;
  }

  template <typename TViewOrBuffer>
  bool
  ResolveIAHazard(TViewOrBuffer *pViewOrBuffer) {
    if (!pViewOrBuffer)
      return false;

    bool hazard = false;

    if (pViewOrBuffer->bindFlags() & D3D11_BIND_INDEX_BUFFER) {
      if (CheckOverlap(state_.InputAssembler.IndexBuffer.ptr(), pViewOrBuffer)) {
        UnbindIndexBuffer();
        state_.InputAssembler.IndexBufferFormat = DXGI_FORMAT_UNKNOWN;
        state_.InputAssembler.IndexBufferOffset = 0;
        hazard = true;
      }
    }

    if (pViewOrBuffer->bindFlags() & D3D11_BIND_VERTEX_BUFFER) {
      for (auto it = state_.InputAssembler.VertexBuffers.hazard_begin();
           it != state_.InputAssembler.VertexBuffers.hazard_end(); it++) {
        const auto &[Slot, Bound] = *it;
        if (CheckOverlap(Bound.Buffer.ptr(), pViewOrBuffer)) {
          state_.InputAssembler.VertexBuffers.unbind(Slot);
          hazard = true;
        }
      }
    }

    return hazard;
  }

  template <typename TView>
  void
  ResolveGraphicsInputs(TView *pOutputView) {
    ResolveIAHazard(pOutputView);
    ResolveSRVHazard<PipelineStage::Vertex>(pOutputView);
    ResolveSRVHazard<PipelineStage::Domain>(pOutputView);
    ResolveSRVHazard<PipelineStage::Hull>(pOutputView);
    ResolveSRVHazard<PipelineStage::Geometry>(pOutputView);
    ResolveSRVHazard<PipelineStage::Pixel>(pOutputView);
  }

  void
  STDMETHODCALLTYPE
  OMSetRenderTargetsAndUnorderedAccessViews(
      UINT NumRTVs, ID3D11RenderTargetView *const *ppRenderTargetViews, ID3D11DepthStencilView *pDepthStencilView,
      UINT UAVStartSlot, UINT NumUAVs, ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
      const UINT *pUAVInitialCounts
  ) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    // as Wine: more render targets than there are are cut to those, a UAV range that does not fit drops the call
    if (NumRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
      NumRTVs = std::min<UINT>(NumRTVs, std::size(state_.OutputMerger.RTVs));
    if (NumUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS && !state_.OutputMerger.UAVs.holds(UAVStartSlot, NumUAVs))
      return;
    if (!ValidateMultiOutput(NumRTVs, ppRenderTargetViews, NumUAVs, ppUnorderedAccessViews))
      return;

    bool should_invalidate_pass = false;

    if (NumRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
      if (!ValidateSetRenderTargets(NumRTVs, ppRenderTargetViews, pDepthStencilView)) {
        WARN("OMSetRenderTargets: invalid render targets");
        return;
      }
      auto &BoundRTVs = state_.OutputMerger.RTVs;
      constexpr unsigned RTVSlotCount = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
      for (unsigned i = 0; i < RTVSlotCount; i++) {
        auto rtv = i < NumRTVs ? static_cast<D3D11RenderTargetView *>(ppRenderTargetViews[i]) : nullptr;
        if (BoundRTVs[i].ptr() == rtv)
          continue;
        BoundRTVs[i] = rtv;
        should_invalidate_pass = true;
        if (rtv)
          ResolveGraphicsInputs(rtv);
      }
      state_.OutputMerger.NumRTVs = NumRTVs;
      auto dsv = static_cast<D3D11DepthStencilView *>(pDepthStencilView);
      if (state_.OutputMerger.DSV.ptr() != dsv) {
        state_.OutputMerger.DSV = dsv;
        should_invalidate_pass = true;
        if (dsv)
          ResolveGraphicsInputs(dsv);
      }
    }

    if (NumUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS) {
      if (NumRTVs == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        for (UINT slot = UAVStartSlot; slot < state_.OutputMerger.NumRTVs; slot++) {
          if (state_.OutputMerger.RTVs[slot])
            should_invalidate_pass = true;
          state_.OutputMerger.RTVs[slot] = nullptr;
        }
        state_.OutputMerger.NumRTVs = std::min(state_.OutputMerger.NumRTVs, UAVStartSlot);
      }
      auto MinUAV = NumUAVs ? UAVStartSlot : D3D11_1_UAV_SLOT_COUNT;
      auto MaxUAV = NumUAVs ? UAVStartSlot + NumUAVs : 0u;
      auto OldMinUAV = std::exchange(state_.OutputMerger.MinUAVBinding, MinUAV);
      auto OldMaxUAV = std::exchange(state_.OutputMerger.MaxUAVBinding, MaxUAV);
      auto &UAVs = state_.OutputMerger.UAVs;
      for (unsigned Slot = std::min(MinUAV, OldMinUAV); Slot < std::max(MaxUAV, OldMaxUAV); Slot++) {
        D3D11UnorderedAccessView *pUAV = nullptr;
        UINT InitialCount = ~0u;
        if (Slot >= UAVStartSlot && Slot < UAVStartSlot + NumUAVs) {
          pUAV = static_cast<D3D11UnorderedAccessView *>(ppUnorderedAccessViews[Slot - UAVStartSlot]);
          InitialCount = pUAVInitialCounts ? pUAVInitialCounts[Slot - UAVStartSlot] : ~0u;
        }
        if (pUAV && NumRTVs == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
          should_invalidate_pass |= OMResolveRTVHazard(pUAV);
        // no stream output check: a resource is not bound for both (D3D11_BIND_STREAM_OUTPUT with UNORDERED_ACCESS)
        if (BindUAVSlot<PipelineStage::Pixel>(UAVs, Slot, pUAV, InitialCount))
          ResolveGraphicsInputs(pUAV);
      }
    } else if (NumRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
      // of the UAVs kept, "All UAVs in slots < NumRTVs" and those "that conflict with any RTVs" are unbound (Microsoft
      // Learn, OMSetRenderTargetsAndUnorderedAccessViews)
      auto &UAVs = state_.OutputMerger.UAVs;
      for (UINT slot = state_.OutputMerger.MinUAVBinding; slot < state_.OutputMerger.MaxUAVBinding; slot++) {
        auto uav = UAVs[slot].View.ptr();
        if (slot < NumRTVs || std::ranges::any_of(state_.OutputMerger.RTVs, [&](auto &rtv) {
              return CheckOverlap(rtv.ptr(), uav);
            }))
          BindUAVSlot<PipelineStage::Pixel>(UAVs, slot, nullptr, ~0u);
      }
    }

    if (should_invalidate_pass) {
      InvalidateCurrentPass();
    }
  }

  void
  UnbindReleasedD3D10(D3D10UnbindKind kind) override {
    // The final public release still holds its private reservation, so clearing the last binding cannot
    // destroy the child or its private-data interfaces under this recursive context mutex.
    std::lock_guard<mutex_t> lock(mutex);
    switch (kind) {
    case D3D10UnbindKind::Sampler: {
      auto previous_emulations = PixelSamplerEmulations();
      auto unbind = [&]<PipelineStage Stage>() {
        auto &stage = state_.ShaderStages[Stage];
        for (const auto &[slot, bound] : stage.Samplers) {
          if (!bound.Sampler->HasPublicRef() && stage.Samplers.unbind(slot))
            BindSampler<Stage>(slot, nullptr);
        }
      };
      unbind.template operator()<PipelineStage::Vertex>();
      unbind.template operator()<PipelineStage::Pixel>();
      unbind.template operator()<PipelineStage::Geometry>();
      unbind.template operator()<PipelineStage::Hull>();
      unbind.template operator()<PipelineStage::Domain>();
      unbind.template operator()<PipelineStage::Compute>();
      if (previous_emulations != PixelSamplerEmulations())
        InvalidateRenderPipeline();
      break;
    }
    case D3D10UnbindKind::ShaderResourceView: {
      auto unbind = [&]<PipelineStage Stage>() {
        auto &stage = state_.ShaderStages[Stage];
        for (const auto &[slot, bound] : stage.SRVs) {
          if (!bound.SRV->HasPublicRef())
            stage.SRVs.unbind(slot);
        }
      };
      unbind.template operator()<PipelineStage::Vertex>();
      unbind.template operator()<PipelineStage::Pixel>();
      unbind.template operator()<PipelineStage::Geometry>();
      unbind.template operator()<PipelineStage::Hull>();
      unbind.template operator()<PipelineStage::Domain>();
      unbind.template operator()<PipelineStage::Compute>();
      break;
    }
    case D3D10UnbindKind::RenderTargetView: {
      bool unbound_om = false;
      for (auto &rtv : state_.OutputMerger.RTVs) {
        if (rtv && !rtv->HasPublicRef()) {
          rtv = nullptr;
          unbound_om = true;
        }
      }
      if (unbound_om)
        InvalidateCurrentPass();
      break;
    }
    case D3D10UnbindKind::Predicate:
      if (state_.predicate && !state_.predicate->HasPublicRef()) {
        state_.predicate = nullptr;
        state_.predicate_value = FALSE;
      }
      break;
    }
  }

  // the views of `pResource` bound as render targets or shader resources that the application no longer holds
  UINT
  ReleasedViews(ID3D11Resource *pResource, bool unbind) override {
    std::lock_guard<mutex_t> lock(mutex);
    std::unordered_set<const void *> views;
    auto released = [&](const auto &view) {
      return view && !view->HasPublicRef() && view->resource_.ptr() == pResource && (views.insert(view.ptr()), true);
    };
    bool drawn = false;
    for (auto &rtv : state_.OutputMerger.RTVs)
      if (released(rtv) && unbind) {
        rtv = nullptr;
        drawn = true;
      }
    for (unsigned stage = 0; stage < state_.ShaderStages.size(); stage++) {
      auto &srvs = state_.ShaderStages[PipelineStage(stage)].SRVs;
      for (const auto &[slot, bound] : srvs)
        if (released(bound.SRV) && unbind)
          srvs.unbind(slot);
    }
    if (drawn)
      InvalidateCurrentPass();
    return views.size();
  }

  void
  UnbindResource(ID3D11Resource *pResource) override {
    std::lock_guard<mutex_t> lock(mutex);
    for (auto &rtv : state_.OutputMerger.RTVs)
      if (rtv && rtv->resource_.ptr() == pResource)
        rtv = nullptr;
    auto unbind = [&]<PipelineStage Stage>(auto &uavs) {
      for (const auto &[slot, bound] : uavs) {
        if (bound.View->resource_.ptr() == pResource && uavs.unbind(slot))
          BindUAV<Stage>(slot, nullptr);
      }
    };
    unbind.template operator()<PipelineStage::Pixel>(state_.OutputMerger.UAVs);
    unbind.template operator()<PipelineStage::Compute>(state_.ComputeStageUAV.UAVs);
  }

  void
  STDMETHODCALLTYPE
  OMGetRenderTargetsAndUnorderedAccessViews(
      UINT NumRTVs, ID3D11RenderTargetView **ppRenderTargetViews, ID3D11DepthStencilView **ppDepthStencilView,
      UINT UAVStartSlot, UINT NumUAVs, ID3D11UnorderedAccessView **ppUnorderedAccessViews
  ) override {
    std::lock_guard<mutex_t> lock(mutex);

    if (ppRenderTargetViews) {
      for (unsigned i = 0; i < NumRTVs; i++) {
        if (i < state_.OutputMerger.NumRTVs && state_.OutputMerger.RTVs[i]) {
          state_.OutputMerger.RTVs[i]->QueryInterface(IID_PPV_ARGS(&ppRenderTargetViews[i]));
        } else {
          ppRenderTargetViews[i] = nullptr;
        }
      }
    }
    if (ppDepthStencilView) {
      if (state_.OutputMerger.DSV) {
        state_.OutputMerger.DSV->QueryInterface(IID_PPV_ARGS(ppDepthStencilView));
      } else {
        *ppDepthStencilView = nullptr;
      }
    }
    if (ppUnorderedAccessViews) {
      for (unsigned i = 0; i < NumUAVs; i++) {
        if (state_.OutputMerger.UAVs.test_bound(uint64_t(UAVStartSlot) + i)) {
          state_.OutputMerger.UAVs[i + UAVStartSlot].View->QueryInterface(IID_PPV_ARGS(&ppUnorderedAccessViews[i]));
        } else {
          ppUnorderedAccessViews[i] = nullptr;
        }
      }
    }
  }

  void
  STDMETHODCALLTYPE
  OMSetBlendState(ID3D11BlendState *pBlendState, const FLOAT BlendFactor[4], UINT SampleMask) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    auto &om = state_.OutputMerger;
    const float ones[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float *factor = BlendFactor ? BlendFactor : ones;
    if (memcmp(om.BlendFactor, factor, sizeof(om.BlendFactor))) {
      memcpy(om.BlendFactor, factor, sizeof(om.BlendFactor));
      dirty_state.set(DirtyState::BlendFactorAndStencilRef);
    }
    if (om.BlendState == pBlendState && om.SampleMask == SampleMask)
      return;
    if (om.BlendState != pBlendState) {
      const UINT taken = TakenRTVs();
      om.BlendState = static_cast<IMTLD3D11BlendState *>(pBlendState);
      if (TakenRTVs() != taken)
        InvalidateCurrentPass();
    }
    om.SampleMask = SampleMask;
    InvalidateRenderPipeline();
  }
  void
  STDMETHODCALLTYPE
  OMGetBlendState(ID3D11BlendState **ppBlendState, FLOAT BlendFactor[4], UINT *pSampleMask) override {
    std::lock_guard<mutex_t> lock(mutex);

    if (ppBlendState) {
      if (state_.OutputMerger.BlendState) {
        state_.OutputMerger.BlendState->QueryInterface(IID_PPV_ARGS(ppBlendState));
      } else {
        *ppBlendState = nullptr;
      }
    }
    if (BlendFactor) {
      memcpy(BlendFactor, state_.OutputMerger.BlendFactor, sizeof(float[4]));
    }
    if (pSampleMask) {
      *pSampleMask = state_.OutputMerger.SampleMask;
    }
  }

  void
  STDMETHODCALLTYPE
  OMSetDepthStencilState(ID3D11DepthStencilState *pDepthStencilState, UINT StencilRef) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    auto &om = state_.OutputMerger;
    if (om.DepthStencilState == pDepthStencilState && om.StencilRef == StencilRef)
      return;
    auto previous = DepthStencilState();
    if (om.DepthStencilState != pDepthStencilState)
      om.DepthStencilState = static_cast<IMTLD3D11DepthStencilState *>(pDepthStencilState);
    om.StencilRef = StencilRef;
    // without a pixel shader the depth and stencil tests decide whether the pipeline rasterizes
    auto next = DepthStencilState();
    if (previous != next && !GetManagedShader<PipelineStage::Pixel>() && previous->IsEnabled() != next->IsEnabled())
      InvalidateRenderPipeline();
    dirty_state.set(DirtyState::DepthStencilState);
  }

  void
  STDMETHODCALLTYPE
  OMGetDepthStencilState(ID3D11DepthStencilState **ppDepthStencilState, UINT *pStencilRef) override {
    std::lock_guard<mutex_t> lock(mutex);

    if (ppDepthStencilState) {
      if (state_.OutputMerger.DepthStencilState) {
        state_.OutputMerger.DepthStencilState->QueryInterface(IID_PPV_ARGS(ppDepthStencilState));
      } else {
        *ppDepthStencilState = nullptr;
      }
    }
    if (pStencilRef) {
      *pStencilRef = state_.OutputMerger.StencilRef;
    }
  }

#pragma endregion

#pragma region Rasterizer

  void
  STDMETHODCALLTYPE
  RSSetState(ID3D11RasterizerState *pRasterizerState) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    if (state_.Rasterizer.RasterizerState.ptr() == pRasterizerState)
      return;
    auto state = static_cast<IMTLD3D11RasterizerState *>(pRasterizerState);
    auto current = RasterizerState();
    auto next = state ? state : default_rasterizer_state;
    if (current->IsScissorEnabled() != next->IsScissorEnabled())
      dirty_state.set(DirtyState::Scissors);
    // the forced sample count is rasterized with the pass's sample count and positions
    if (current->ForcedSampleCount() != next->ForcedSampleCount())
      InvalidateCurrentPass(true);
    // and a target-independent rasterizer's only in solid fill (TargetIndependent)
    if (current->QuadrilateralLines() != next->QuadrilateralLines() || DiamondLines(current) != DiamondLines(next) ||
        BiasedTriangles(current) != BiasedTriangles(next) ||
        (next->ForcedSampleCount() > 1 && current->Wireframe() != next->Wireframe()))
      InvalidateRenderPipeline();
    state_.Rasterizer.RasterizerState = state;
    dirty_state.set(DirtyState::RasterizerState);
  }

  void
  STDMETHODCALLTYPE
  RSGetState(ID3D11RasterizerState **ppRasterizerState) override {
    std::lock_guard<mutex_t> lock(mutex);

    if (ppRasterizerState) {
      if (state_.Rasterizer.RasterizerState) {
        state_.Rasterizer.RasterizerState->QueryInterface(IID_PPV_ARGS(ppRasterizerState));
      } else {
        *ppRasterizerState = NULL;
      }
    }
  }

  void
  STDMETHODCALLTYPE
  RSSetViewports(UINT NumViewports, const D3D11_VIEWPORT *pViewports) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    if (NumViewports > std::size(state_.Rasterizer.viewports))
      return;
    const auto level = device->GetFeatureLevel();
    // feature levels 9_x use unsigned viewport origins (D3D11_VIEWPORT, Microsoft Learn).
    const auto minimum = level >= D3D_FEATURE_LEVEL_11_0   ? D3D11_VIEWPORT_BOUNDS_MIN
                         : level >= D3D_FEATURE_LEVEL_10_0 ? D3D10_VIEWPORT_BOUNDS_MIN
                                                         : 0;
    const auto maximum = level < D3D_FEATURE_LEVEL_11_0 ? D3D10_VIEWPORT_BOUNDS_MAX : D3D11_VIEWPORT_BOUNDS_MAX;
    // invalid arrays leave all viewports unchanged (D3D11.3 15.6.1).
    for (UINT i = 0; i < NumViewports; i++) {
      const auto &v = pViewports[i];
      if (!(v.Width >= 0 && v.Height >= 0 && v.TopLeftX >= minimum && v.TopLeftY >= minimum &&
            v.TopLeftX + v.Width <= maximum && v.TopLeftY + v.Height <= maximum && v.MinDepth >= 0.0f &&
            v.MaxDepth <= 1.0f && v.MinDepth <= v.MaxDepth))
        return;
    }
    if (state_.Rasterizer.NumViewports == NumViewports &&
        (!NumViewports ||
         memcmp(state_.Rasterizer.viewports, pViewports, NumViewports * sizeof(D3D11_VIEWPORT)) == 0)) {
      return;
    }
    state_.Rasterizer.NumViewports = NumViewports;
    for (auto i = 0u; i < NumViewports; i++) {
      state_.Rasterizer.viewports[i] = pViewports[i];
    }
    // there is a scissor for each viewport
    dirty_state.set(DirtyState::Viewport, DirtyState::Scissors);
  }

  void
  STDMETHODCALLTYPE
  RSGetViewports(UINT *pNumViewports, D3D11_VIEWPORT *pViewports) override {
    std::lock_guard<mutex_t> lock(mutex);

    uint32_t num_viewports_available = state_.Rasterizer.NumViewports;
    uint32_t num_viewports_requested = *pNumViewports;

    if (pViewports) {
      for (unsigned i = 0; i < num_viewports_requested; i++) {
        if (i < num_viewports_available)
          pViewports[i] = state_.Rasterizer.viewports[i];
        else
          pViewports[i] = {0, 0, 0, 0, 0, 0};
      };
    }
    *pNumViewports = num_viewports_available;
  }

  void
  STDMETHODCALLTYPE
  RSSetScissorRects(UINT NumRects, const D3D11_RECT *pRects) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    if (NumRects > 16)
      return;
    if (state_.Rasterizer.NumScissorRects == NumRects &&
        memcmp(state_.Rasterizer.scissor_rects, pRects, NumRects * sizeof(D3D11_RECT)) == 0) {
      return;
    }
    state_.Rasterizer.NumScissorRects = NumRects;
    for (unsigned i = 0; i < NumRects; i++) {
      state_.Rasterizer.scissor_rects[i] = pRects[i];
    }
    IMTLD3D11RasterizerState *current_rs = RasterizerState();
    if (current_rs->IsScissorEnabled()) {
      dirty_state.set(DirtyState::Scissors);
      // otherwise no need to update scissor because it's either already dirty
      // or duplicates viewports
    }
  }

  void
  STDMETHODCALLTYPE
  RSGetScissorRects(UINT *pNumRects, D3D11_RECT *pRects) override {
    std::lock_guard<mutex_t> lock(mutex);

    uint32_t num_rects_available = state_.Rasterizer.NumScissorRects;
    uint32_t num_rects_requested = *pNumRects;

    if (pRects) {
      for (unsigned i = 0; i < num_rects_requested; i++) {
        if (i < num_rects_available)
          pRects[i] = state_.Rasterizer.scissor_rects[i];
        else
          pRects[i] = {0, 0, 0, 0};
      };
    }
    *pNumRects = num_rects_available;
  }
#pragma endregion

#pragma region D3D11DeviceContext2

  HRESULT STDMETHODCALLTYPE UpdateTileMappings(
      ID3D11Resource *resource, UINT region_count, const D3D11_TILED_RESOURCE_COORDINATE *region_start_coordinates,
      const D3D11_TILE_REGION_SIZE *region_sizes, ID3D11Buffer *pool, UINT range_count, const UINT *range_flags,
      const UINT *pool_start_offsets, const UINT *range_tile_counts, UINT flags
  ) override {
    // no tiled resource can be created (TiledResourcesTier), so none is given to these
    return E_INVALIDARG;
  };

  HRESULT STDMETHODCALLTYPE CopyTileMappings(
      ID3D11Resource *dst_resource, const D3D11_TILED_RESOURCE_COORDINATE *dst_start_coordinate,
      ID3D11Resource *src_resource, const D3D11_TILED_RESOURCE_COORDINATE *src_start_coordinate,
      const D3D11_TILE_REGION_SIZE *region_size, UINT flags
  ) override {
    return E_INVALIDARG;
  };

  void STDMETHODCALLTYPE CopyTiles(
      ID3D11Resource *resource, const D3D11_TILED_RESOURCE_COORDINATE *start_coordinate,
      const D3D11_TILE_REGION_SIZE *size, ID3D11Buffer *buffer, UINT64 start_offset, UINT flags
  ) override {};

  void STDMETHODCALLTYPE UpdateTiles(
      ID3D11Resource *dst_resource, const D3D11_TILED_RESOURCE_COORDINATE *dst_start_coordinate,
      const D3D11_TILE_REGION_SIZE *dst_region_size, const void *src_data, UINT flags
  ) override {};

  HRESULT STDMETHODCALLTYPE ResizeTilePool(ID3D11Buffer *pool, UINT64 size) override {
    return E_INVALIDARG;
  };

  void STDMETHODCALLTYPE
  TiledResourceBarrier(ID3D11DeviceChild *before_barrier, ID3D11DeviceChild *after_barrier) override {
    // without tiled resources, none share memory
  };

  WINBOOL STDMETHODCALLTYPE
  IsAnnotationEnabled() override {
    return annotation_.GetStatus();
  };

  // a marker is an instant, which no pass is named by
  void STDMETHODCALLTYPE SetMarkerInt(const WCHAR *label, int data) override {};

  void STDMETHODCALLTYPE BeginEventInt(const WCHAR *label, int data) override {
    if (!diag::events)
      return;
    auto name = diag::EventName(0, label, label ? std::char_traits<WCHAR>::length(label) * sizeof(WCHAR) : 0);
    EmitST([name = std::move(name)](ArgumentEncodingContext &enc) { diag::PushEvent(enc.events, name); });
  };

  void STDMETHODCALLTYPE EndEvent() override {
    if (diag::events)
      EmitST([](ArgumentEncodingContext &enc) { diag::PopEvent(enc.events); });
  };

#pragma endregion

#pragma region 11.3

  void STDMETHODCALLTYPE
  SetHardwareProtectionState(WINBOOL enable) override {
    WARN("SetHardwareProtectionState: stub");
  }

  void STDMETHODCALLTYPE
  GetHardwareProtectionState(WINBOOL *enable) override {
    *enable = false;
    WARN("GetHardwareProtectionState: stub");
  }

#pragma endregion

#pragma region Internal

  // the bindings a rename of `resource` changes, each where it is bound: the next draw encodes again the tables of the
  // stages it is bound to, and only those. `bind_flags` are what it may be bound as (a constant buffer, a vertex
  // buffer, a shader resource); a stage table encodes whole when any of its slots is marked, so marking every stage's
  // had each draw after a map of one buffer encode and track every stage's constant buffers again
  void
  DirtyBindingsOf(D3D11ResourceCommon *resource, UINT bind_flags) {
    if (bind_flags & D3D11_BIND_VERTEX_BUFFER)
      for (const auto &[slot, entry] : state_.InputAssembler.VertexBuffers)
        if (entry.Buffer.ptr() == resource)
          state_.InputAssembler.VertexBuffers.set_dirty(slot);
    for (auto &stage : state_.ShaderStages) {
      if (bind_flags & D3D11_BIND_CONSTANT_BUFFER)
        for (const auto &[slot, entry] : stage.ConstantBuffers)
          if (entry.Buffer.ptr() == resource)
            stage.ConstantBuffers.set_dirty(slot);
      if (bind_flags & D3D11_BIND_SHADER_RESOURCE)
        for (const auto &[slot, entry] : stage.SRVs)
          if (entry.SRV->resource_.ptr() == resource)
            stage.SRVs.set_dirty(slot);
    }
  }

  // UpdateSubresource1 can rename DEFAULT buffers without granting CPU access (D3D11.3 5.6.9).
  virtual HRESULT MapResource(ID3D11Resource *pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags,
                              D3D11_MAPPED_SUBRESOURCE *pMappedResource) = 0;

  auto &
  Recording() {
    if constexpr (immediate)
      return *ctx_state.cmd_queue.CurrentChunk();
    else
      return *ctx_state.current_cmdlist.ptr();
  }

  template <CommandWithContext<ArgumentEncodingContext> Cmd>
  void
  EmitST(Cmd &&fn) {
    Recording().emitcc(std::forward<Cmd>(fn));
  }

  template <CommandWithContext<ArgumentEncodingContext> Cmd>
  void
  EmitOP(Cmd &&fn) {
    if constexpr (immediate) {
      EmitST(std::forward<Cmd>(fn));
      ctx_state.has_dirty_op_since_last_event = true;
    } else {
      if (!within_predicated_operation_)
        return EmitST(std::forward<Cmd>(fn));
      EmitST([fn = std::forward<Cmd>(fn)](ArgumentEncodingContext &enc) mutable {
        if (!enc.skips_predicated)
          fn(enc);
      });
    }
  }

  // an operation predication can leave out (D3D11.3 20.2): the immediate context decides as it is called, and a
  // deferred context's are left out when its list is executed
  struct PredicatedOperation {
    bool &within, outer, skipped;
    PredicatedOperation(MTLD3D11DeviceContextImplBase *context) :
        within(context->within_predicated_operation_),
        outer(within),
        skipped(context->state_.predicate != nullptr && context->SkipsPredicated()) {
      within = context->state_.predicate != nullptr;
    }
    ~PredicatedOperation() {
      within = outer;
    }
  };
  // the state object the context's state was last taken from (SwapDeviceContextState)
  Com<MTLD3D11DeviceContextState, false> context_state_;
  bool within_predicated_operation_ = false;
  // the size of the render pass being recorded
  uint32_t render_pass_width_ = 0, render_pass_height_ = 0;
  // what sizes it: its targets, or without any the viewports its pixels write UAVs through. one that only streams out
  // rasterizes nothing and is a pixel
  enum class PassExtent { Targets, Viewports, Pixel } pass_extent_ = PassExtent::Targets;
  // the list can reissue the same predicate before the next predicated draw
  void
  LeavePredicatedRegion() {
    if constexpr (!immediate) {
      auto &regions = ctx_state.current_cmdlist->regions;
      if (!state_.predicate && regions.back().predicate) {
        InvalidateCurrentPass(true);
        regions.emplace_back();
      }
    }
  }

  virtual bool SkipsPredicated() = 0;
  // whether the GPU is out of work that the application will wait for: the pass that ends is submitted at once
  virtual bool StarvesGPU() = 0;

  template <typename T>
  moveonly_list<T>
  AllocateCommandData(size_t n = 1) {
    if (!n)
      return {nullptr, 0};
    auto storage = Recording().allocate_cpu_heap(sizeof(T) * n, alignof(T));
    return {static_cast<T *>(storage), n};
  }

  UploadSlice AllocateStagingBuffer(size_t size, size_t alignment);
  void UseCopyDestination(Rc<StagingResource> &);
  void UseCopySource(Rc<StagingResource> &);
  void RecordWrappedUse(D3D11ResourceCommon *, const ResourceSubsetState &, bool write);

  void UseWrappedResource(D3D11ResourceCommon *resource, const ResourceSubsetState &subset, bool write) {
    if (resource && resource->wrapped_state && !resource->wrapped_state->uses.empty())
      RecordWrappedUse(resource, subset, write);
  }

  void UseWrappedSubresource(ID3D11Resource *resource, UINT subresource, bool write) {
    auto common = GetResourceCommon(resource);
    if (common->wrapped_state && subresource < common->wrapped_state->uses.size())
      RecordWrappedUse(common, common->wrapped_state->uses[subresource].subset, write);
  }

  template <typename View> void UseWrappedView(View *view, bool write) {
    if (view)
      UseWrappedResource(view->resource_.ptr(), view->subset_, write);
  }
  template <typename Visit>
  void
  WaitForReturnedTextures(Visit visit) {
    bool split = false;
    if constexpr (immediate) {
      if (device->FormatViewMovesPending())
        for (auto &[texture, moved] : device->TakeFormatViewMoves())
          MoveToFormatView(texture, std::move(moved));
      if (ctx_state.returned.empty())
        return;
      visit([&](Texture *texture) {
        auto found = ctx_state.returned.find(texture);
        if (found == ctx_state.returned.end())
          return;
        if (!split) {
          InvalidateCurrentPass(true);
          Commit();
          split = true;
        }
        found->second.first->wrapped_state->returned_seq = ctx_state.cmd_queue.CurrentSeqId();
        EmitST([before = std::move(found->second.second)](ArgumentEncodingContext &enc) { before(enc); });
        ctx_state.returned.erase(found);
      });
    } else if (device->shares_with_d3d12) {
      // a return can follow recording. each replay consumes its wait at the first use of the texture, aliases included.
      auto &regions = ctx_state.current_cmdlist->regions;
      visit([&](Texture *texture) {
        if (!texture || !ctx_state.recorded_textures.insert(texture).second)
          return;
        if (!split) {
          InvalidateCurrentPass(true);
          auto predicate = regions.back().predicate;
          auto value = regions.back().value;
          auto &region = regions.emplace_back();
          region.predicate = std::move(predicate);
          region.value = value;
          split = true;
        }
        regions.back().textures.emplace_back(texture);
      });
    }
  }

  void PrepareTextureUse(std::span<const Rc<Texture>> textures) {
    WaitForReturnedTextures([&](auto use) {
      for (const auto &texture : textures)
        use(texture.ptr());
    });
  }
  void PrepareTextureUse(std::initializer_list<Rc<Texture>> textures) {
    PrepareTextureUse(std::span(textures.begin(), textures.size()));
  }

  // a texture whose view casts it across layouts moves, in a pass of its own, to the allocation with Metal's format view
  // the view made (Texture::deferFormatView): every subresource is copied whole. the next pass encodes every binding
  // again (SwitchToRenderEncoder, SwitchToComputeEncoder), of the texture's new allocation
  void
  MoveToFormatView(const Rc<Texture> &texture, Rc<TextureAllocation> &&moved) {
    InvalidateCurrentPass();
    SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
    EmitOP([texture, moved = std::move(moved)](ArgumentEncodingContext &enc) mutable {
      auto subresources = [&](int flags) {
        for (unsigned slice = 0; slice < texture->arrayLength(); slice++)
          for (unsigned level = 0; level < texture->miplevelCount(); level++)
            enc.access(texture, level, slice, flags);
        return texture->current()->texture();
      };
      WMT::Texture source = subresources(ResourceAccess::Read);
      auto _ = texture->rename(std::move(moved));
      WMT::Texture destination = subresources(ResourceAccess::Write);
      auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_texture>();
      cmd.type = WMTBlitCommandCopyTexture;
      cmd.src = source;
      cmd.dst = destination;
    });
    InvalidateCurrentPass();
  }

  // the resources the pass's pixel shaders read and wrote. a draw sees what the draws before it wrote through UAVs
  // (D3D11.3 5.3.5.1), but a render pass runs every draw's vertex stages before its fragments on a tile-based GPU,
  // and Metal has no barrier from fragment to vertex work inside a pass (memoryBarrierWithScope:afterStages:
  // beforeStages:). a draw whose vertex, hull, domain or geometry shader, vertex or index buffers, arguments or
  // stream output read what a pixel shader of the pass wrote, or write what one read, starts the next pass
  // the references belong to the bindings and commands. one recording context remembers all uses of a resource
  // together, so a pixel shader read followed by a write still orders a later vertex read.
  class PassResources {
    using Generation = std::conditional_t<immediate, uint64_t, uint32_t>;
    struct Entry {
      D3D11ResourceCommon *resource = nullptr;
      Generation generation = 0;
      Flags<PassUse> uses;
    };
    std::vector<Entry> entries_;
    size_t count_ = 0;
    Generation generation_ = 1;

    // at most half full. an entry from any previous pass ends a probe.
    Entry &
    find(std::vector<Entry> &entries, D3D11ResourceCommon *resource) {
      auto index = std::hash<D3D11ResourceCommon *>{}(resource);
      for (;;) {
        auto &entry = entries[index++ & (entries.size() - 1)];
        if (entry.generation != generation_ || entry.resource == resource)
          return entry;
      }
    }

    void
    grow() {
      constexpr size_t targets = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT + 1; // and depth
      std::vector<Entry> next(entries_.empty() ? std::bit_ceil(2 * targets) : 2 * entries_.size());
      for (auto &entry : entries_)
        if (entry.generation == generation_)
          find(next, entry.resource) = entry;
      entries_.swap(next);
    }

    Flags<PassUse> &
    touch(D3D11ResourceCommon *resource) {
      if constexpr (immediate) {
        if (resource->immediate_pass_ != generation_) {
          resource->immediate_pass_ = generation_;
          resource->immediate_uses_.clrAll();
        }
        return resource->immediate_uses_;
      }
      if (unlikely(entries_.empty()))
        grow();
      auto *entry = &find(entries_, resource);
      if (entry->generation != generation_) {
        if (unlikely(count_ == entries_.size() / 2)) {
          grow();
          entry = &find(entries_, resource);
        }
        *entry = {resource, generation_, {}};
        count_++;
      }
      return entry->uses;
    }

  public:
    Flags<PassUse> combined;

    void
    record(D3D11ResourceCommon *resource, PassUse use) {
      if (!resource)
        return;
      auto &mask = touch(resource);
      if (mask.test(use))
        return;
      mask.set(use);
      combined.set(use);
    }

    Flags<PassUse>
    uses(D3D11ResourceCommon *resource) {
      if constexpr (immediate)
        return resource->immediate_pass_ == generation_ ? resource->immediate_uses_ : Flags<PassUse>{};
      if (!count_)
        return {};
      auto &entry = find(entries_, resource);
      return entry.generation == generation_ ? entry.uses : Flags<PassUse>{};
    }

    bool
    written(D3D11ResourceCommon *resource) {
      return uses(resource).any(PassUse::Write, PassUse::FragmentWrite);
    }

    void
    clear() {
      combined.clrAll();
      ++generation_;
      if constexpr (!immediate) {
        count_ = 0;
        if (!generation_) {
          entries_.clear();
          generation_ = 1;
        }
      }
    }
  } pass_resources_;

  // an upload into a resource no draw of the open render pass
  // has used (UpdateSubresource of a texture or a default buffer) is encoded in a blit pass before the render pass,
  // which keeps going: a blit ends a render pass, and the next one loads what it stored, about 40 us for a 1080p
  // target and its depth on an M6, for each texture of glyphs or of a video frame updated between draws. the draws
  // before the upload do not read the resource and the ones after it see what it wrote, as they would. the prelude is
  // run where the pass starts on the encoding thread, so encoders are numbered in the order the GPU runs them. a
  // compute pass has one too, for the uploads and copies between its dispatches
  using Prelude = CommandList<ArgumentEncodingContext>;
  struct PassRecording {
    Prelude copies;
    uint64_t argument_bytes = 0;
  };
  Prelude *pass_prelude_ = nullptr;
  D3D11ResourceCommon *pass_index_buffer_ = nullptr;

  void
  WrittenInPass(D3D11ResourceCommon *resource) {
    if (pass_prelude_)
      pass_resources_.record(resource, PassUse::Write);
  }

  static void
  EncodePrelude(ArgumentEncodingContext &enc, Prelude &prelude) {
    if (prelude.empty())
      return;
    enc.startBlitPass();
    prelude.execute(enc);
    enc.endPass();
  }

  // the prelude of the open render pass, where an upload into `resource` can go instead of ending the pass
  Prelude *
  HoistedUpdate(D3D11ResourceCommon *resource) {
    if (!pass_prelude_ || !resource || !resource->hasUniqueStorage() || pass_resources_.uses(resource).raw())
      return nullptr;
    // what the pass does with it after this is ordered after the prelude's upload too, but nothing else may go
    // before the pass now that it is written
    WrittenInPass(resource);
    return pass_prelude_;
  }

  // the prelude, for a copy on the GPU into what no draw of the pass has used from what none has written: the draws
  // before it read the source as it was before the pass too
  bool
  CanReadBeforePass(D3D11ResourceCommon *source, D3D11ResourceCommon *destination) {
    return pass_prelude_ && source && source != destination && source->hasUniqueStorage() &&
           !pass_resources_.written(source);
  }

  Prelude *
  HoistedCopy(D3D11ResourceCommon *destination, D3D11ResourceCommon *source) {
    if (!CanReadBeforePass(source, destination))
      return nullptr;
    return HoistedUpdate(destination);
  }

  // a copy on the GPU over the whole of a buffer the open render
  // pass has used, from one no draw of it writes, goes in the prelude too, into a new allocation of the buffer the
  // draws after it bind, as an UpdateSubresource of the whole buffer renames it (an engine copying each draw's
  // constants from a buffer of them, d3d11_perf_probe draws_copies). the draws before it keep the allocation they
  // read; a buffer a shader may write (kD3D11OutputBindFlags) has no other allocation to take
  struct RenamedCopy {
    Prelude *prelude;
    Rc<BufferAllocation> allocation;
    uint32_t suballocation;
  };

  std::optional<RenamedCopy>
  RenamedCopyDestination(ID3D11Resource *destination, D3D11ResourceCommon *source, uint32_t offset, uint32_t length) {
    auto target = GetResourceCommon(destination);
    if (offset || !CanReadBeforePass(source, target) || !target->hasUniqueStorage())
      return {};
    UINT buffer_length = 0, bind_flags = 0;
    auto dynamic = GetDynamicBuffer(destination, &buffer_length, &bind_flags);
    if (!dynamic || length != buffer_length)
      return {};
    auto [allocation, suballocation] = DiscardBuffer(target, dynamic, bind_flags);
    return RenamedCopy{pass_prelude_, allocation, suballocation};
  }

  // where a prelude's copy writes the renamed allocation, tracked as its suballocation's write: the draws after the
  // rename wait for it (ArgumentEncodingContext::trackBuffer), and the ones before it, encoded after the prelude, still
  // find the suballocation they read current
  static std::pair<WMT::Buffer, uint64_t>
  RenamedCopyWrite(ArgumentEncodingContext &enc, BufferAllocation *allocation, uint32_t suballocation) {
    auto current = allocation->currentSuballocation();
    allocation->useSuballocation(suballocation);
    enc.trackBuffer<PipelineStage::Compute>(allocation, ResourceAccess::Write);
    allocation->useSuballocation(current);
    return {allocation->buffer(), allocation->suballocationOffset(suballocation)};
  }

  // a copy goes into the pass's prelude where it can go before the open render pass (`hoisted`), else where the
  // context encodes
  template <typename Op>
  void
  EmitCopy(Prelude *hoisted, Op &&op) {
    if (hoisted)
      hoisted->record(Recording(), std::forward<Op>(op));
    else
      EmitOP(std::forward<Op>(op));
  }

  enum class StageAccess { All, UAVs, Writes };
  template <StageAccess Access, typename Fn>
  void
  EachStageResource(PipelineStage stage, const Shader &shader, Fn &&fn) {
    auto &bindings = state_.ShaderStages[stage];
    const auto &reflection = shader.reflection();
    if constexpr (Access == StageAccess::All) {
      bindings.SRVs.each_bound({reflection.SRVSlotMaskLo, reflection.SRVSlotMaskHi}, [&](const SRV_B &entry) {
        fn(entry.SRV->resource_.ptr(), false);
      });
      bindings.ConstantBuffers.each_bound({reflection.ConstantBufferSlotMask}, [&](const CONSTANT_BUFFER_B &entry) {
        fn(entry.Buffer.ptr(), false);
      });
    }
    auto mask = Access == StageAccess::Writes ? shader.uav_writes() : reflection.UAVSlotMask;
    if (!mask)
      return;
    auto &uavs = stage == PipelineStage::Compute ? state_.ComputeStageUAV.UAVs : state_.OutputMerger.UAVs;
    for (const auto &[slot, entry] : uavs)
      if ((mask >> slot) & 1)
        fn(entry.View->resource_.ptr(), (shader.uav_writes() >> slot) & 1);
  }

  // whether the draw uses what the pixel shaders of its pass's draws did in a way that Metal does not order within a
  // pass: the vertices of every draw run before any pixel, and a pixel can run before one of an earlier draw in another
  // tile
  template <bool IndexedDraw>
  bool
  NeedsEarlierPixels(ID3D11Buffer *pArgs) {
    if (!pass_resources_.combined.any(PassUse::FragmentRead, PassUse::FragmentWrite))
      return false;
    bool fragment_written = pass_resources_.combined.test(PassUse::FragmentWrite);
    bool after = false;
    auto check = [&](D3D11ResourceCommon *resource, bool written) {
      if (!resource || after)
        return;
      auto uses = pass_resources_.uses(resource);
      after = uses.test(PassUse::FragmentWrite) || (written && uses.test(PassUse::FragmentRead));
    };
    // until a pixel shader has written, only a new writer needs ordering. UploadBindings leaves every
    // writable UAV dirty, and a shader or binding change marks its slots dirty too.
    auto &uavs = state_.OutputMerger.UAVs;
    if (!fragment_written && (!uavs.any_bound() || !uavs.any_dirty()) && !state_.StreamOutput.Targets.any_bound())
      return false;
    for (auto stage : {PipelineStage::Vertex, PipelineStage::Hull, PipelineStage::Domain, PipelineStage::Geometry}) {
      auto shader = state_.ShaderStages[stage].managed;
      if (!shader)
        continue;
      if (fragment_written)
        EachStageResource<StageAccess::All>(stage, *shader, check);
      else
        EachStageResource<StageAccess::Writes>(stage, *shader, check);
      if (after)
        return true;
    }
    for (const auto &[slot, entry] : state_.StreamOutput.Targets)
      check(entry.Buffer.ptr(), true);
    if (!fragment_written || after)
      return after;
    // stores, atomics and counters stay in one pass: no program is known to need their order across tiles, and draws
    // that all write one UAV would take a pass each. a view set before a write it overlaps was unbound by the write's,
    // so only the views set since matter
    if (auto pixel = state_.ShaderStages[PipelineStage::Pixel].managed) {
      const auto &reflection = pixel->reflection();
      auto &views = state_.ShaderStages[PipelineStage::Pixel].SRVs;
      views.each_bound(
          views.dirty_slots({reflection.SRVSlotMaskLo, reflection.SRVSlotMaskHi}),
          [&](const SRV_B &entry) { check(entry.SRV->resource_.ptr(), false); }
      );
      uavs.each_bound({pixel->uav_loads()}, [&](const UAV_B &entry) { check(entry.View->resource_.ptr(), false); });
    }
    if (auto mask = state_.InputAssembler.vertex_slots) {
      for (const auto &[slot, entry] : state_.InputAssembler.VertexBuffers)
        if ((mask >> slot) & 1)
          check(entry.Buffer.ptr(), false);
    }
    if constexpr (IndexedDraw)
      check(state_.InputAssembler.IndexBuffer.ptr(), false);
    if (pArgs)
      check(GetResourceCommon(pArgs), false);
    return after;
  }

  // constant and SRV reads are recorded as their bindings are captured
  template <PipelineStage stage>
  void
  RecordUAVAccess(const Shader &shader) {
    EachStageResource<StageAccess::UAVs>(stage, shader, [&](D3D11ResourceCommon *resource, bool written) {
      if constexpr (stage == PipelineStage::Pixel)
        pass_resources_.record(resource, written ? PassUse::FragmentWrite : PassUse::FragmentRead);
      else
        pass_resources_.record(resource, written ? PassUse::Write : PassUse::Read);
    });
  }

  void PrepareShaderTextureUse(bool compute) {
    WaitForReturnedTextures([&](auto use) {
      auto &uavs = compute ? state_.ComputeStageUAV.UAVs : state_.OutputMerger.UAVs;
      uint64_t outputs = 0;
      for (unsigned i = 0; i < state_.ShaderStages.size(); i++) {
        auto stage = PipelineStage(i);
        auto &bindings = state_.ShaderStages[stage];
        if ((stage == PipelineStage::Compute) != compute || !bindings.managed)
          continue;
        const auto &reflection = bindings.managed->reflection();
        bindings.SRVs.each_bound({reflection.SRVSlotMaskLo, reflection.SRVSlotMaskHi},
                                 [&](const SRV_B &entry) { use(entry.SRV->texture_); });
        outputs |= reflection.UAVSlotMask;
      }
      uavs.each_bound({outputs}, [&](const UAV_B &entry) { use(entry.View->texture_); });
      if (!compute) {
        auto &om = state_.OutputMerger;
        for (unsigned i = 0; i < om.NumRTVs; ++i)
          if (om.RTVs[i])
            use(om.RTVs[i]->texture_);
        if (om.DSV)
          use(om.DSV->texture_);
      }
    });
  }

  // borrowed from the immediate name or the list recording this write
  std::pair<BufferAllocation *, uint32_t> MapDynamicBuffer(DynamicBuffer *dynamic, D3D11_MAP type);

  std::pair<BufferAllocation *, uint32_t>
  DiscardBuffer(D3D11ResourceCommon *resource, DynamicBuffer *dynamic, UINT bind_flags) {
    WrittenInPass(resource);
    DirtyBindingsOf(resource, bind_flags);
    return MapDynamicBuffer(dynamic, D3D11_MAP_WRITE_DISCARD);
  }

  uint64_t *allocated_encoder_argbuf_size_ = nullptr;

  uint64_t PreAllocateArgumentBuffer(size_t size, size_t alignment) {
    assert(allocated_encoder_argbuf_size_ && "otherwise invalid call");
    std::size_t adjustment = align_forward_adjustment((void *)*allocated_encoder_argbuf_size_, alignment);
    auto aligned = *allocated_encoder_argbuf_size_ + adjustment;
    *allocated_encoder_argbuf_size_ = aligned + size;
    return aligned;
  }

  struct StageTables {
    // every allocated table has at least one qword, and offset zero is valid
    static constexpr uint64_t Unchanged = UINT64_MAX;
    const Shader *shader = nullptr;
    uint64_t constants = Unchanged;
    uint64_t resources = Unchanged;

    template <PipelineStage stage, PipelineKind kind>
    void
    encode(ArgumentEncodingContext &enc, const ConstantBufferBinding *&buffers) const {
      if (constants != Unchanged) {
        auto n = shader->reflection().NumConstantBuffers;
        enc.encodeConstantBuffers<stage, kind>({buffers, n}, shader->constant_buffers_info(), constants);
        buffers += n;
      }
      if (resources != Unchanged)
        enc.encodeShaderResources<stage, kind>(&shader->reflection(), shader->arguments_info(), resources);
    }
  };

  template <PipelineStage stage>
  StageTables
  PrepareStageTables(UAVBindingSet &uavs, uint64_t &writes, unsigned &count, unsigned &views) {
    auto &ShaderStage = state_.ShaderStages[stage];
    auto managed_shader = ShaderStage.managed;
    if (!managed_shader)
      return {};
    const MTL_SHADER_REFLECTION *reflection = &managed_shader->reflection();

    if (device->records_uses.load(std::memory_order_relaxed)) {
      for (const auto &[slot, entry] : ShaderStage.ConstantBuffers)
        if ((uint64_t(reflection->ConstantBufferSlotMask) >> slot) & 1)
          UseWrappedResource(entry.Buffer.ptr(), {}, false);
      constexpr auto bits = std::numeric_limits<decltype(reflection->SRVSlotMaskLo)>::digits;
      for (const auto &[slot, entry] : ShaderStage.SRVs) {
        auto mask = slot < bits ? reflection->SRVSlotMaskLo : reflection->SRVSlotMaskHi;
        if ((mask >> (slot % bits)) & 1)
          UseWrappedView(entry.SRV.ptr(), false);
      }
      for (const auto &[slot, entry] : uavs)
        if ((reflection->UAVSlotMask >> slot) & 1)
          UseWrappedView(entry.View.ptr(), (managed_shader->uav_writes() >> slot) & 1);
    }

    bool dirty_cbuffer = ShaderStage.ConstantBuffers.any_dirty_masked(reflection->ConstantBufferSlotMask);
    bool dirty_sampler = ShaderStage.Samplers.any_dirty_masked(reflection->SamplerSlotMask);
    auto [lo, hi] = ShaderStage.SRVs.dirty_slots({reflection->SRVSlotMaskLo, reflection->SRVSlotMaskHi});
    bool dirty_srv = lo || hi;
    bool dirty_uav = uavs.any_dirty_masked(reflection->UAVSlotMask);
    if (!dirty_cbuffer && !dirty_sampler && !dirty_srv && !dirty_uav)
      return {};
    RecordUAVAccess<stage>(*managed_shader);

    StageTables tables{managed_shader};
    if (reflection->NumConstantBuffers && dirty_cbuffer) {
      count += reflection->NumConstantBuffers;
      tables.constants = PreAllocateArgumentBuffer(reflection->NumConstantBuffers * 2 * sizeof(uint64_t), 32);
      ShaderStage.ConstantBuffers.clear_dirty();
    }
    if (reflection->NumArguments && (dirty_sampler || dirty_srv || dirty_uav)) {
      tables.resources = PreAllocateArgumentBuffer(reflection->ArgumentTableQwords * sizeof(uint64_t), 32);
      ShaderStage.Samplers.clear_dirty();
      views += std::popcount(lo) + std::popcount(hi);
      writes |= managed_shader->uav_writes();
    }
    return tables;
  }

  template <PipelineStage stage>
  void
  SnapshotViews(const StageTables &tables, ResourceViewUpdate *&next) {
    if (tables.resources == StageTables::Unchanged)
      return;
    auto &slots = state_.ShaderStages[stage].SRVs;
    const auto &reflection = tables.shader->reflection();
    auto dirty = slots.dirty_slots({reflection.SRVSlotMaskLo, reflection.SRVSlotMaskHi});
    for (unsigned i = 0; i < dirty.size(); ++i) {
      for (auto mask = dirty[i]; mask; mask &= mask - 1, ++next) {
        auto slot = i * std::numeric_limits<decltype(mask)>::digits + std::countr_zero(mask);
        next->stage = stage;
        next->slot = slot;
        if (!slots.test_bound(slot))
          continue;
        auto view = slots[slot].SRV.ptr();
        next->binding = {view->viewId(), view->buffer(), view->texture(), view->bufferSlice()};
        pass_resources_.record(
            view->resource_.ptr(), stage == PipelineStage::Pixel ? PassUse::FragmentRead : PassUse::Read
        );
      }
    }
    slots.clear_dirty();
  }

  // a pass's commands borrow the buffers its draws read: the first one records the reference for all, so a draw leaves
  // the count alone, which the thread that retires commands writes too
  Buffer *
  HoldInPass(D3D11ResourceCommon *resource) {
    const auto &buffer = resource->buffer();
    if (!pass_resources_.uses(resource).test(PassUse::Held)) {
      pass_resources_.record(resource, PassUse::Held);
      EmitST([held = buffer](ArgumentEncodingContext &) {});
    }
    return buffer.ptr();
  }

  template <PipelineStage stage>
  void
  SnapshotConstants(const StageTables &tables, ConstantBufferBinding *&next) {
    if (tables.constants == StageTables::Unchanged)
      return;
    auto &slots = state_.ShaderStages[stage].ConstantBuffers;
    auto args = tables.shader->constant_buffers_info();
    for (unsigned i = 0; i < tables.shader->reflection().NumConstantBuffers; ++i, ++next) {
      auto slot = args[i].SM50BindingSlot;
      if (slots.test_bound(slot)) {
        auto &binding = slots[slot];
        *next = {HoldInPass(binding.Buffer.ptr()), binding.FirstConstant, binding.NumConstants};
        pass_resources_.record(
            binding.Buffer.ptr(), stage == PipelineStage::Pixel ? PassUse::FragmentRead : PassUse::Read
        );
      }
    }
  }

  template <PipelineKind kind>
  void
  UploadVertexTable(uint32_t slots, auto issue) {
    auto &buffers = state_.InputAssembler.VertexBuffers;
    buffers.clear_dirty_mask(slots);
    auto capture = [&](auto bindings) {
      auto next = bindings.data();
      for (auto mask = slots; mask; mask &= mask - 1, ++next) {
        auto slot = std::countr_zero(mask);
        if (!buffers.test_bound(slot))
          continue;
        auto &entry = buffers[slot];
        *next = {HoldInPass(entry.Buffer.ptr()), entry.Offset, entry.Stride};
        if (pass_prelude_)
          pass_resources_.record(entry.Buffer.ptr(), PassUse::Read);
      }
      auto offset = PreAllocateArgumentBuffer(VertexBufferEntry::table_size(slots), 32);
      issue([bindings = std::move(bindings), offset](ArgumentEncodingContext &enc) {
        enc.encodeVertexBuffers<kind>({bindings.data(), bindings.size()}, offset);
      });
      return offset;
    };
    if (!std::has_single_bit(slots)) {
      capture(AllocateCommandData<VertexBufferBinding>(std::popcount(slots)));
      return;
    }
    std::array<VertexBufferBinding, 1> single{};
    if constexpr (immediate && kind == PipelineKind::Ordinary) {
      auto slot = std::countr_zero(slots);
      if (buffers.test_bound(slot)) {
        auto &entry = buffers[slot];
        auto buffer = entry.Buffer.ptr();
        // the first upload owns the immutable input and makes it resident for this pass's vertex stage.
        if (auto table = buffer->immutableVertexTable(); table && !pass_resources_.written(buffer)) {
          if (pass_resources_.uses(buffer).test(PassUse::VertexTable) && table->offset == entry.Offset &&
              table->stride == entry.Stride)
            return issue([offset = table->arguments](ArgumentEncodingContext &enc) {
              enc.encodeBufferOffset<PipelineStage::Vertex, kind>(
                  offset, SM50_BINDING_INDEX_VERTEX_BUFFER, SM50_BINDING_INDEX_VERTEX_BUFFER
              );
            });
          *table = {capture(std::move(single)), entry.Offset, entry.Stride};
          pass_resources_.record(buffer, PassUse::VertexTable);
          return;
        }
      }
    }
    capture(std::move(single));
  }

  template <PipelineKind kind, PipelineStage... stages, typename Command = std::nullptr_t>
  void
  UploadBindings(UAVBindingSet &uavs, Command command = nullptr) {
    // every graphics stage sees the same OM slots. keep writes and counters in dependency tracking on
    // the next draw, even when the binding hasn't changed (D3D11.3 5.3.9).
    uint64_t writes = 0;
    unsigned count = 0, views = 0;
    std::array tables{PrepareStageTables<stages>(uavs, writes, count, views)...};
    uavs.set_dirty_bound(writes);
    constexpr bool has_command = !std::is_same_v<Command, std::nullptr_t>;
    auto submit = [&](auto upload) {
      // a skipped operation still leaves its bindings for the next one.
      if constexpr (has_command) {
        if (!within_predicated_operation_)
          return EmitOP([upload = std::move(upload),
                         command = std::move(command)](ArgumentEncodingContext &enc) mutable {
            upload(enc);
            command(enc);
          });
      }
      EmitST(std::move(upload));
      if constexpr (has_command)
        EmitOP(std::move(command));
    };
    bool shaders = std::ranges::any_of(tables, [](const auto &stage) { return stage.shader; });
    if constexpr (((stages == PipelineStage::Vertex) || ...)) {
      auto &ia = state_.InputAssembler;
      auto slots = ia.vertex_slots;
      auto inputs = [&](auto upload) {
        if (shaders)
          EmitST(std::move(upload));
        else
          submit(std::move(upload));
      };
      if (slots && ia.VertexBuffers.any_dirty_masked(uint64_t(slots))) {
        UploadVertexTable<kind>(slots, [&](auto vertices) {
          if (!pending_index_)
            return inputs(std::move(vertices));
          inputs([vertices = std::move(vertices),
                  index = std::move(pending_index_)](ArgumentEncodingContext &enc) mutable {
            enc.bindIndexBuffer(forward_rc(index));
            vertices(enc);
          });
        });
        if (!shaders)
          return;
      } else if (pending_index_) {
        inputs([index = std::move(pending_index_)](ArgumentEncodingContext &enc) mutable {
          enc.bindIndexBuffer(forward_rc(index));
        });
        if (!shaders)
          return;
      }
    }
    if (!shaders) {
      if constexpr (has_command)
        EmitOP(std::move(command));
      return;
    }
    auto capture = [&](auto bindings, auto changes) {
      auto cb = bindings.data();
      auto srv = changes.data();
      size_t stage = 0;
      ((SnapshotConstants<stages>(tables[stage], cb), SnapshotViews<stages>(tables[stage++], srv)), ...);
      assert(!count || cb == bindings.data() + count);
      assert(!views || srv == changes.data() + views);
      submit([tables, bindings = std::move(bindings), changes = std::move(changes)](ArgumentEncodingContext &enc) {
        enc.bindViews({changes.data(), changes.size()});
        const ConstantBufferBinding *next = bindings.data();
        size_t i = 0;
        (tables[i++].template encode<stages, kind>(enc, next), ...);
      });
    };
    // inline common layouts without a separate command or arena reservation per binding
    if (views <= 1 && (!count || count == tables.size())) {
      auto single = [&](auto bindings) {
        if (views)
          return capture(std::move(bindings), std::array<ResourceViewUpdate, 1>{});
        capture(std::move(bindings), std::array<ResourceViewUpdate, 0>{});
      };
      if (!count)
        return single(std::array<ConstantBufferBinding, 0>{});
      return single(std::array<ConstantBufferBinding, sizeof...(stages)>{});
    }
    capture(AllocateCommandData<ConstantBufferBinding>(count), AllocateCommandData<ResourceViewUpdate>(views));
  }

  template <typename Command>
  void
  EmitRasterDraw(Command command) {
    UploadBindings<PipelineKind::Ordinary, PipelineStage::Vertex, PipelineStage::Pixel>(
        state_.OutputMerger.UAVs, std::move(command)
    );
  }

  /**
  Valid transition:
  * -> Idle
  Idle -> RenderEncoderActive
  Idle -> ComputeEncoderActive
  Idle -> (Upload|Readback)BlitEncoderActive
  RenderEncoderActive <-> RenderPipelineReady
  ComputeEncoderActive <-> ComputePipelineReady
  */
  enum class CommandBufferState {
    Idle,
    RenderEncoderActive,
    RenderPipelineReady,
    TessellationRenderPipelineReady,
    GeometryRenderPipelineReady,
    ComputeEncoderActive,
    ComputePipelineReady,
    BlitEncoderActive,
    UpdateBlitEncoderActive,
    ReadbackBlitEncoderActive
  };

#pragma region ShaderCommon

  template <PipelineStage stage, typename IShader>
  void
  SetShader(IShader *pShader, ID3D11ClassInstance *const *ppClassInstances, UINT NumClassInstances) {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    auto &ShaderStage = state_.ShaderStages[stage];

    if (ShaderStage.interfaces.api == pShader)
      return;
    // a geometry shader may be a stream output layout, whose shader is a member
    if constexpr (stage == PipelineStage::Geometry)
      ShaderStage.Shader = com_cast<IMTLD3D11Shader>(pShader).ptr();
    else
      ShaderStage.Shader = static_cast<MTLD3D11DeviceChild<IShader, IMTLD3D11Shader> *>(pShader);
    auto shader = ShaderStage.Shader.ptr();
    auto next = shader ? shader->GetManagedShader() : nullptr;
    auto previous = std::exchange(ShaderStage.managed, next);
    ShaderStage.interfaces = shader ? shader->GetInterfaces() : IMTLD3D11Shader::Interfaces{};
    if (next) {
      // the records include each slot's offset, access, null texture type and first constant row
      const auto &layout = next->reflection();
      auto constants = layout.NumConstantBuffers;
      auto resources = layout.NumArguments;
      if (constants && (!previous || previous->reflection().NumConstantBuffers != constants ||
                        std::memcmp(
                            previous->constant_buffers_info(), next->constant_buffers_info(),
                            constants * sizeof(MTL_SM50_SHADER_ARGUMENT)
                        )))
        ShaderStage.ConstantBuffers.set_dirty();
      if (resources &&
          (!previous || previous->reflection().NumArguments != resources ||
           std::memcmp(
               previous->arguments_info(), next->arguments_info(), resources * sizeof(MTL_SM50_SHADER_ARGUMENT)
           ))) {
        ShaderStage.SRVs.set_dirty();
        ShaderStage.Samplers.set_dirty();
      }
      if (layout.UAVSlotMask)
        (stage == PipelineStage::Compute ? state_.ComputeStageUAV.UAVs : state_.OutputMerger.UAVs).set_dirty();
    }

    if (NumClassInstances)
      ERR("Class instances not supported");

    if constexpr (stage == PipelineStage::Compute) {
      InvalidateComputePipeline();
    } else {
      InvalidateRenderPipeline();
    }
  }

  template <PipelineStage Type, typename IShader>
  void
  GetShader(IShader **ppShader, ID3D11ClassInstance **ppClassInstances, UINT *pNumClassInstances) {
    std::lock_guard<mutex_t> lock(mutex);

    auto &ShaderStage = state_.ShaderStages[Type];

    if (ppShader) {
      if (ShaderStage.Shader) {
        ShaderStage.Shader->QueryInterface(IID_PPV_ARGS(ppShader));
      } else {
        *ppShader = NULL;
      }
    }
    if (ppClassInstances) {
      *ppClassInstances = NULL;
    }
    if (pNumClassInstances) {
      *pNumClassInstances = 0;
    }
  }

  template <PipelineStage Stage>
  void
  SetConstantBuffer(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers, const UINT *pFirstConstant,
      const UINT *pNumConstants
  ) {
    static_assert(SM50_CONSTANT_BUFFER_ROWS == D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT);
    // a range is a multiple of 16 constants from a multiple of 16, no more than a shader is shown, and comes with
    // both arrays or neither (Microsoft Learn, VSSetConstantBuffers1). Windows drops a call with another, whole
    // (Wine's test_constant_buffer_offset)
    if (!pFirstConstant != !pNumConstants || !ConstantBufferBindingSet::holds(StartSlot, NumBuffers))
      return;
    for (unsigned i = 0; pFirstConstant && i < NumBuffers; i++)
      if ((pFirstConstant[i] | pNumConstants[i]) % 16 || pNumConstants[i] > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT)
        return;

    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    auto &ShaderStage = state_.ShaderStages[Stage];
    for (unsigned i = 0; i < NumBuffers; i++) {
      unsigned slot = StartSlot + i;
      auto pConstantBuffer = ppConstantBuffers[i];
      if (!pConstantBuffer) {
        ShaderStage.ConstantBuffers.unbind(slot);
        continue;
      }
      // Windows reports the full default range; encoding clips it to the buffer (D3D11.3 5.3.4.3.2)
      UINT first = pFirstConstant ? pFirstConstant[i] : 0;
      UINT count = pFirstConstant ? pNumConstants[i] : D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
      bool replaced = ShaderStage.ConstantBuffers.bind(slot, GetResourceCommon(pConstantBuffer));
      auto &entry = ShaderStage.ConstantBuffers[slot];
      if (!replaced) {
        if (first == entry.FirstConstant && count == entry.NumConstants)
          continue;
        ShaderStage.ConstantBuffers.set_dirty(slot);
      }
      entry.FirstConstant = first;
      entry.NumConstants = count;
    }
  }

  template <PipelineStage Stage>
  void
  GetConstantBuffer(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers, UINT *pFirstConstant, UINT *pNumConstants
  ) {
    std::lock_guard<mutex_t> lock(mutex);

    auto &ConstantBuffers = state_.ShaderStages[Stage].ConstantBuffers;
    for (UINT i = 0; i < NumBuffers; i++) {
      auto *cb = ConstantBuffers.test_bound(uint64_t(StartSlot) + i) ? &ConstantBuffers.at(StartSlot + i) : nullptr;
      if (ppConstantBuffers && !(cb && SUCCEEDED(cb->Buffer->QueryInterface(IID_PPV_ARGS(&ppConstantBuffers[i])))))
        ppConstantBuffers[i] = nullptr;
      if (pFirstConstant)
        pFirstConstant[i] = cb ? cb->FirstConstant : 0;
      if (pNumConstants)
        pNumConstants[i] = cb ? cb->NumConstants : D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
    }
  }

  static constexpr UINT OutputBindings =
      D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL;

  // graphics and compute keep independent outputs (D3D11.3 4.1.6). the UAV range extends beyond the RTV slots.
  template <bool Compute>
  bool
  CanBindInput(auto *input) const {
    auto flags = input->bindFlags() & OutputBindings;
    if (!flags)
      return true;
    if (flags & D3D11_BIND_UNORDERED_ACCESS) {
      auto &outputs = Compute ? state_.ComputeStageUAV.UAVs : state_.OutputMerger.UAVs;
      for (const auto &[slot, bound] : outputs)
        if (CheckOverlap(bound.View.ptr(), input))
          return false;
    }
    if constexpr (!Compute) {
      auto &om = state_.OutputMerger;
      if (flags & D3D11_BIND_RENDER_TARGET)
        for (UINT slot = 0; slot < om.NumRTVs; ++slot)
          if (CheckOverlap(om.RTVs[slot].ptr(), input))
            return false;
      if ((flags & D3D11_BIND_DEPTH_STENCIL) && CheckOverlap(om.DSV.ptr(), input))
        return false;
      if (flags & D3D11_BIND_STREAM_OUTPUT)
        for (const auto &[slot, bound] : state_.StreamOutput.Targets)
          if (CheckOverlap(bound.Buffer.ptr(), input))
            return false;
    }
    return true;
  }

  template <PipelineStage Stage>
  void
  SetShaderResource(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *ppShaderResourceViews) {
    if (!SRVBindingSet::holds(StartSlot, NumViews))
      return;
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    auto &views = state_.ShaderStages[Stage].SRVs;
    for (unsigned slot = StartSlot; slot < StartSlot + NumViews; slot++) {
      auto view = static_cast<D3D11ShaderResourceView *>(ppShaderResourceViews[slot - StartSlot]);
      if (view && CanBindInput<Stage == PipelineStage::Compute>(view))
        views.bind(slot, view, view->bindFlags() & OutputBindings);
      else
        views.unbind(slot);
    }
  }

  template <PipelineStage Stage>
  void
  GetShaderResource(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **ppShaderResourceViews) {
    std::lock_guard<mutex_t> lock(mutex);

    auto &ShaderStage = state_.ShaderStages[Stage];

    if (!ppShaderResourceViews)
      return;
    for (auto i = 0u; i < NumViews; i++) {
      if (ShaderStage.SRVs.test_bound(uint64_t(StartSlot) + i)) {
        ShaderStage.SRVs[StartSlot + i].SRV->QueryInterface(IID_PPV_ARGS(&ppShaderResourceViews[i]));
      } else {
        ppShaderResourceViews[i] = nullptr;
      }
    }
  }

  template <PipelineStage Stage>
  void
  BindSampler(UINT slot, D3D11SamplerState *state) {
    EmitST([slot, sampler = state ? state->sampler().ptr() : nullptr](ArgumentEncodingContext &enc) {
      enc.bindSampler<Stage>(slot, sampler);
    });
  }

  template <PipelineStage Stage>
  void
  SetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *ppSamplers) {
    if (!SamplerBindingSet::holds(StartSlot, NumSamplers))
      return;
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    uint32_t previous_emulations = 0;
    if constexpr (Stage == PipelineStage::Pixel)
      previous_emulations = PixelSamplerEmulations();
    auto &samplers = state_.ShaderStages[Stage].Samplers;
    for (unsigned slot = StartSlot; slot < StartSlot + NumSamplers; slot++) {
      auto sampler = static_cast<D3D11SamplerState *>(ppSamplers[slot - StartSlot]);
      if (sampler ? samplers.bind(slot, sampler) : samplers.unbind(slot))
        BindSampler<Stage>(slot, sampler);
    }
    if constexpr (Stage == PipelineStage::Pixel)
      if (previous_emulations != PixelSamplerEmulations())
        InvalidateRenderPipeline();
  }

  template <PipelineStage Stage>
  void
  GetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **ppSamplers) {
    std::lock_guard<mutex_t> lock(mutex);
    if constexpr (Stage == PipelineStage::Pixel)
      if (EmulatesD3D10())
        return;

    auto &ShaderStage = state_.ShaderStages[Stage];
    if (ppSamplers) {
      for (unsigned i = 0; i < NumSamplers; i++) {
        if (ShaderStage.Samplers.test_bound(uint64_t(StartSlot) + i)) {
          ShaderStage.Samplers[StartSlot + i].Sampler->QueryInterface(IID_PPV_ARGS(&ppSamplers[i]));
        } else {
          ppSamplers[i] = nullptr;
        }
      }
    }
  }

  void
  UpdateUAVCounter(D3D11UnorderedAccessView *uav, uint32_t value) {
    if (!uav->hasCounter())
      return;
    EmitST([counter = uav->counter(), value](ArgumentEncodingContext &enc) {
      if (!counter.ptr())
        return;
      enc.queue().counter_pool.updateCounter(counter, value);
    });
  }

#pragma endregion

#pragma region CopyResource

  void
  CopyBuffer(
      ID3D11Buffer *pDstResource, uint32_t DstSubresource, uint32_t DstX, uint32_t DstY, uint32_t DstZ,
      ID3D11Buffer *pSrcResource, uint32_t SrcSubresource, const D3D11_BOX *pSrcBox
  ) {
    D3D11_BUFFER_DESC dst_desc;
    D3D11_BUFFER_DESC src_desc;
    pDstResource->GetDesc(&dst_desc);
    pSrcResource->GetDesc(&src_desc);
    D3D11_ASSERT(SrcSubresource == 0);
    D3D11_ASSERT(DstSubresource == 0);
    D3D11_BOX SrcBox;
    if (pSrcBox) {
      SrcBox = *pSrcBox;
    } else {
      SrcBox = {0, 0, 0, src_desc.ByteWidth, 1, 1};
    }
    if (SrcBox.right <= SrcBox.left || SrcBox.bottom <= SrcBox.top || SrcBox.back <= SrcBox.front)
      return;
    // D3D11.3 5.6.5 requires matching strides and complete structures on both sides.
    if ((src_desc.StructureByteStride && dst_desc.StructureByteStride &&
         src_desc.StructureByteStride != dst_desc.StructureByteStride) ||
        (src_desc.StructureByteStride &&
         (SrcBox.left % src_desc.StructureByteStride ||
          (SrcBox.right - SrcBox.left) % src_desc.StructureByteStride)) ||
        (dst_desc.StructureByteStride &&
         (DstX % dst_desc.StructureByteStride ||
          (SrcBox.right - SrcBox.left) % dst_desc.StructureByteStride)))
      return;
    uint32_t SrcX = SrcBox.left, Size = SrcBox.right - SrcBox.left;
    auto staging_dst = GetStagingResource(pDstResource, DstSubresource);
    auto staging_src = GetStagingResource(pSrcResource, SrcSubresource);
    auto dst = GetResourceCommon(pDstResource), src = GetResourceCommon(pSrcResource);
    // the copy reads its source in the encoder and writes where `write` gives
    auto copy = [source = staging_src ? staging_src->buffer() : src->buffer(), SrcX, Size](auto write) {
      return [=](ArgumentEncodingContext &enc) {
        auto [read, read_offset] = enc.access(source, SrcX, Size, ResourceAccess::Read);
        auto [target, target_offset] = write(enc);
        auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
        cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
        cmd.copy_length = Size;
        cmd.src = read->buffer();
        cmd.src_offset = SrcX + read_offset;
        cmd.dst = target;
        cmd.dst_offset = target_offset;
      };
    };
    // a copy that is not between staging buffers goes before the open render pass where it can (HoistedCopy), and
    // one into a device buffer the pass has used into a new allocation of it (RenamedCopyDestination)
    auto hoisted = staging_dst && staging_src ? nullptr : HoistedCopy(dst, src);
    if (auto renamed = staging_dst || hoisted ? std::nullopt : RenamedCopyDestination(pDstResource, src, DstX, Size)) {
      if (staging_src)
        UseCopySource(staging_src);
      renamed->prelude->record(
          Recording(),
          copy([allocation = renamed->allocation, suballocation = renamed->suballocation](ArgumentEncodingContext &enc) {
            return RenamedCopyWrite(enc, allocation.ptr(), suballocation);
          })
      );
      UseWrappedSubresource(pSrcResource, SrcSubresource, false);
      return;
    }
    if (!hoisted)
      SwitchToBlitEncoder(
          !staging_dst == !staging_src ? CommandBufferState::BlitEncoderActive
          : staging_dst                ? CommandBufferState::ReadbackBlitEncoderActive
                                       : CommandBufferState::UpdateBlitEncoderActive
      );
    if (staging_dst)
      UseCopyDestination(staging_dst);
    if (staging_src)
      UseCopySource(staging_src);
    auto op = copy([target = staging_dst ? staging_dst->buffer() : dst->buffer(), DstX, Size](ArgumentEncodingContext &enc) {
      auto [write, offset] = enc.access(target, DstX, Size, ResourceAccess::Write);
      return std::pair{write->buffer(), DstX + offset};
    });
    EmitCopy(hoisted, std::move(op));
    if (staging_dst)
      promote_flush = true;
    UseWrappedSubresource(pSrcResource, SrcSubresource, false);
    UseWrappedSubresource(pDstResource, DstSubresource, true);
  }

  void
  CopyTexture(TextureCopyCommand &&cmd) {
    if (cmd.Invalid)
      return;
    if (cmd.pSrc == cmd.pDst && cmd.SrcSubresource == cmd.DstSubresource && cmd.SrcOrigin.x == cmd.DstOrigin.x &&
        cmd.SrcOrigin.y == cmd.DstOrigin.y && cmd.SrcOrigin.z == cmd.DstOrigin.z)
      return;
    PrepareTextureUse({GetTexture(cmd.pSrc, cmd.Plane), GetTexture(cmd.pDst, cmd.Plane)});
    auto src_type = DXGIFormatType(cmd.Src.Format), dst_type = DXGIFormatType(cmd.Dst.Format);
    bool src_bc = cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_BC, dst_bc = cmd.DstFormat.Flag & MTL_DXGI_FORMAT_BC;
    auto linear_type = src_bc ? dst_type : src_type;
    // D3D10.1 reinterpret copies preserve one texel's bits as a block (CopyResource, Remarks)
    bool reinterpret = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_10_1 &&
                       cmd.SrcFormat.BytesPerTexel == cmd.DstFormat.BytesPerTexel &&
                       ((src_bc != dst_bc && (linear_type == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                                              linear_type == DXGI_FORMAT_R32G32_TYPELESS ||
                                              linear_type == DXGI_FORMAT_R32G32B32A32_TYPELESS)) ||
                        (src_type == DXGI_FORMAT_R9G9B9E5_SHAREDEXP && dst_type == DXGI_FORMAT_R32_TYPELESS) ||
                        (dst_type == DXGI_FORMAT_R9G9B9E5_SHAREDEXP && src_type == DXGI_FORMAT_R32_TYPELESS));
    if (src_type != dst_type && !reinterpret)
      return;
    if (cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
      if (!(cmd.DstFormat.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) ||
          ((cmd.SrcOrigin.x | cmd.SrcOrigin.y | cmd.SrcSize.width | cmd.SrcSize.height |
            cmd.DstOrigin.x | cmd.DstOrigin.y) & 1))
        return;
      auto chroma = cmd;
      chroma.Plane = 1;
      MTLQueryDXGIFormat(device->GetMTLDevice(), cmd.Src.Format, chroma.SrcFormat, chroma.Plane);
      MTLQueryDXGIFormat(device->GetMTLDevice(), cmd.Dst.Format, chroma.DstFormat, chroma.Plane);
      chroma.Src.Width /= chroma.SrcFormat.SubsampleWidth;
      chroma.Src.Height /= chroma.SrcFormat.SubsampleHeight;
      chroma.SrcOrigin.x /= chroma.SrcFormat.SubsampleWidth;
      chroma.SrcOrigin.y /= chroma.SrcFormat.SubsampleHeight;
      chroma.SrcSize.width /= chroma.SrcFormat.SubsampleWidth;
      chroma.SrcSize.height /= chroma.SrcFormat.SubsampleHeight;
      chroma.DstSize = chroma.SrcSize;
      chroma.DstOrigin.x /= chroma.DstFormat.SubsampleWidth;
      chroma.DstOrigin.y /= chroma.DstFormat.SubsampleHeight;
      chroma.Dst.Width /= chroma.DstFormat.SubsampleWidth;
      chroma.Dst.Height /= chroma.DstFormat.SubsampleHeight;
      CopyTextureBitcast(std::move(cmd));
      return CopyTextureBitcast(std::move(chroma));
    }
    return CopyTextureBitcast(std::move(cmd));
  }

  void
  CopyTextureBitcast(TextureCopyCommand &&cmd) {
    const bool overlap = cmd.pSrc == cmd.pDst && cmd.SrcSubresource == cmd.DstSubresource &&
                         cmd.SrcOrigin.x < cmd.DstOrigin.x + cmd.SrcSize.width &&
                         cmd.DstOrigin.x < cmd.SrcOrigin.x + cmd.SrcSize.width &&
                         cmd.SrcOrigin.y < cmd.DstOrigin.y + cmd.SrcSize.height &&
                         cmd.DstOrigin.y < cmd.SrcOrigin.y + cmd.SrcSize.height &&
                         cmd.SrcOrigin.z < cmd.DstOrigin.z + cmd.SrcSize.depth &&
                         cmd.DstOrigin.z < cmd.SrcOrigin.z + cmd.SrcSize.depth;
    // a format's unit is what a texel of the other one is copied as: a block of 4 by 4 texels, or a texel
    // (BytesPerTexel is the size of either)
    const uint32_t src_unit = cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1,
                   dst_unit = cmd.DstFormat.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
    const uint32_t units_wide = align(cmd.SrcSize.width, src_unit) / src_unit,
                   units_high = align(cmd.SrcSize.height, src_unit) / src_unit;
    // where a unit is in a staging texture's bytes
    auto unit_offset = [](const Rc<StagingResource> &staging, const MTL_DXGI_FORMAT_DESC &format, uint32_t unit,
                          WMTOrigin origin, UINT plane, UINT height) {
      return plane * height * format.SubsampleHeight * staging->bytesPerRow + origin.z * staging->bytesPerImage +
             origin.y / unit * staging->bytesPerRow + origin.x / unit * format.BytesPerTexel;
    };
    if (auto staging_dst = GetStagingResource(cmd.pDst, cmd.DstSubresource)) {
      if (auto staging_src = GetStagingResource(cmd.pSrc, cmd.SrcSubresource)) {
        SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
        UseCopyDestination(staging_dst);
        UseCopySource(staging_src);
        EmitOP([=, dst_ = std::move(staging_dst), src_ = std::move(staging_src),
                cmd = std::move(cmd)](ArgumentEncodingContext &enc) {
          auto [src, src_sub_offset] = enc.access(src_->buffer(), 0, src_->length, ResourceAccess::Read);
          auto [dst, dst_sub_offset] = enc.access(dst_->buffer(), 0, dst_->length, ResourceAccess::Write);
          auto source = src->buffer();
          if (overlap) {
            // all source rows precede any write to overlapping rows (D3D11.3 5.6.2.1)
            // Metal MTLBlitCommandEncoder::copy requires four-byte buffer offsets on macOS
            constexpr size_t blit_alignment = 4;
            auto [buffer, offset] = enc.allocateTempBuffer(src_->length, blit_alignment);
            auto &snapshot = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
            snapshot.type = WMTBlitCommandCopyFromBufferToBuffer;
            snapshot.src = source;
            snapshot.src_offset = src_sub_offset;
            snapshot.dst = buffer;
            snapshot.dst_offset = offset;
            snapshot.copy_length = src_->length;
            source = buffer;
            src_sub_offset = offset;
          }
          for (unsigned offset_z = 0; offset_z < cmd.SrcSize.depth; offset_z++) {
            for (unsigned row = 0; row < units_high; row++) {
              auto src_offset = unit_offset(src_, cmd.SrcFormat, src_unit, cmd.SrcOrigin, cmd.Plane, cmd.Src.Height) +
                                offset_z * src_->bytesPerImage + row * src_->bytesPerRow;
              auto dst_offset = unit_offset(dst_, cmd.DstFormat, dst_unit, cmd.DstOrigin, cmd.Plane, cmd.Dst.Height) +
                                offset_z * dst_->bytesPerImage + row * dst_->bytesPerRow;
              auto &cmdcp = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
              cmdcp.type = WMTBlitCommandCopyFromBufferToBuffer;
              cmdcp.copy_length = units_wide * cmd.DstFormat.BytesPerTexel;
              cmdcp.src = source;
              cmdcp.src_offset = src_sub_offset + src_offset;
              cmdcp.dst = dst->buffer();
              cmdcp.dst_offset = dst_sub_offset + dst_offset;
            }
          }
        });
        promote_flush = true;
      } else if (auto src = GetTexture(cmd.pSrc, cmd.Plane)) {
        if (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL) {
          InvalidateCurrentPass(true);
          UseWrappedSubresource(cmd.pSrc, cmd.SrcSubresource, false);
          UseCopyDestination(staging_dst);
          EmitOP([src_ = std::move(src), dst_ = std::move(staging_dst),
                  cmd = std::move(cmd)](ArgumentEncodingContext &enc) {
            enc.blit_depth_stencil_cmd.copyFromTexture(
                src_, cmd.Src.MipLevel, cmd.Src.ArraySlice, dst_->buffer(), 0, dst_->length, dst_->bytesPerRow,
                dst_->bytesPerImage, cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_D24
            );
          });
          promote_flush = true;
          return;
        }
        // before the open render pass where it can (HoistedCopy), but for a format a kernel converts after the copy
        auto hoisted = cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32
                           ? nullptr
                           : HoistedCopy(GetResourceCommon(cmd.pDst), GetResourceCommon(cmd.pSrc));
        if (!hoisted)
          SwitchToBlitEncoder(CommandBufferState::ReadbackBlitEncoderActive);
        UseWrappedSubresource(cmd.pSrc, cmd.SrcSubresource, false);
        UseCopyDestination(staging_dst);
        auto copy_op = [=, src_ = std::move(src), dst_ = std::move(staging_dst),
              cmd = std::move(cmd)](ArgumentEncodingContext &enc) {
          auto src = enc.access(src_, cmd.Src.MipLevel, cmd.Src.ArraySlice, ResourceAccess::Read);
          auto [dst, dst_offset] = enc.access(dst_->buffer(), 0, dst_->length, ResourceAccess::Write);
          auto offset = unit_offset(dst_, cmd.DstFormat, dst_unit, cmd.DstOrigin, cmd.Plane, cmd.Dst.Height);
          auto buffer = dst->buffer();
          uint64_t buffer_offset = offset + dst_offset, row_pitch = dst_->bytesPerRow,
                   image_pitch = dst_->bytesPerImage;
          bool rgb32 = cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32;
          if (rgb32) {
            row_pitch = cmd.SrcSize.width * MTLGetTexelSize(src_->pixelFormat());
            image_pitch = row_pitch * cmd.SrcSize.height;
            std::tie(buffer, buffer_offset) = enc.allocateTempBuffer(image_pitch * cmd.SrcSize.depth, 256);
          }
          auto &cmd_cpbuf = enc.encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer>();
          cmd_cpbuf.type = WMTBlitCommandCopyFromTextureToBuffer;
          cmd_cpbuf.options = WMTBlitOptionNone;
          cmd_cpbuf.src = src;
          cmd_cpbuf.slice = cmd.Src.ArraySlice;
          cmd_cpbuf.level = cmd.Src.MipLevel;
          cmd_cpbuf.origin = cmd.SrcOrigin;
          cmd_cpbuf.size = cmd.SrcSize;
          cmd_cpbuf.dst = buffer;
          cmd_cpbuf.offset = buffer_offset;
          cmd_cpbuf.bytes_per_row = row_pitch;
          cmd_cpbuf.bytes_per_image = image_pitch;
          if (rgb32) {
            enc.rgb32_copy_cmd.run(false, buffer, buffer_offset, dst->buffer(), offset + dst_offset,
                                   {row_pitch, image_pitch, dst_->bytesPerRow, dst_->bytesPerImage}, cmd.SrcSize);
            enc.access(dst_->buffer(), 0, dst_->length, ResourceAccess::Write);
          }
        };
        EmitCopy(hoisted, std::move(copy_op));
        promote_flush = true;
      } else {
        UNREACHABLE
      }
    } else if (auto dst = GetTexture(cmd.pDst, cmd.Plane)) {
      if (auto staging_src = GetStagingResource(cmd.pSrc, cmd.SrcSubresource)) {
        if (cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL) {
          InvalidateCurrentPass(true);
          UseWrappedSubresource(cmd.pDst, cmd.DstSubresource, true);
          UseCopySource(staging_src);
          EmitOP([dst_ = std::move(dst), src_ = std::move(staging_src),
                  cmd = std::move(cmd)](ArgumentEncodingContext &enc) {
            enc.blit_depth_stencil_cmd.copyFromBuffer(
                src_->buffer(), 0, src_->length, src_->bytesPerRow, src_->bytesPerImage, dst_, cmd.Dst.MipLevel,
                cmd.Dst.ArraySlice, cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_EMULATED_D24
            );
          });
          return;
        }
        // copy from staging to default: before the open render pass when no draw of it has used the destination and
        // the staging texture was not mapped for writing since it began (HoistedCopy)
        auto hoisted = cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32
                           ? nullptr
                           : HoistedCopy(GetResourceCommon(cmd.pDst), GetResourceCommon(cmd.pSrc));
        if (!hoisted)
          SwitchToBlitEncoder(CommandBufferState::UpdateBlitEncoderActive);
        UseWrappedSubresource(cmd.pDst, cmd.DstSubresource, true);
        UseCopySource(staging_src);
        auto copy_op = [=, dst_ = std::move(dst), src_ =std::move(staging_src),
              cmd = std::move(cmd)](ArgumentEncodingContext &enc) {
          auto [src, src_offset] = enc.access(src_->buffer(), 0, src_->length, ResourceAccess::Read);
          auto dst = enc.access(dst_, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
          auto offset = unit_offset(src_, cmd.SrcFormat, src_unit, cmd.SrcOrigin, cmd.Plane, cmd.Src.Height);
          auto buffer = src->buffer();
          uint64_t buffer_offset = offset + src_offset, row_pitch = src_->bytesPerRow,
                   image_pitch = src_->bytesPerImage;
          if (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32) {
            row_pitch = cmd.SrcSize.width * MTLGetTexelSize(dst_->pixelFormat());
            image_pitch = row_pitch * cmd.SrcSize.height;
            std::tie(buffer, buffer_offset) = enc.allocateTempBuffer(image_pitch * cmd.SrcSize.depth, 256);
            enc.rgb32_copy_cmd.run(true, src->buffer(), offset + src_offset, buffer, buffer_offset,
                                   {src_->bytesPerRow, src_->bytesPerImage, row_pitch, image_pitch}, cmd.SrcSize);
            enc.access(src_->buffer(), 0, src_->length, ResourceAccess::Read);
            dst = enc.access(dst_, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
          }
          auto &cmd_cptex = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture>();
          cmd_cptex.type = WMTBlitCommandCopyFromBufferToTexture;
          cmd_cptex.options = WMTBlitOptionNone;
          cmd_cptex.src = buffer;
          cmd_cptex.src_offset = buffer_offset;
          cmd_cptex.bytes_per_row = row_pitch;
          cmd_cptex.bytes_per_image = image_pitch;
          cmd_cptex.size = cmd.DstSize;
          cmd_cptex.dst = dst;
          cmd_cptex.slice = cmd.Dst.ArraySlice;
          cmd_cptex.level = cmd.Dst.MipLevel;
          cmd_cptex.origin = cmd.DstOrigin;
        };
        EmitCopy(hoisted, std::move(copy_op));
      } else if (auto src = GetTexture(cmd.pSrc, cmd.Plane)) {
        // on-device copy: before the open render pass where it can (HoistedCopy)
        auto hoisted = HoistedCopy(GetResourceCommon(cmd.pDst), GetResourceCommon(cmd.pSrc));
        if (!hoisted)
          SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
        UseWrappedSubresource(cmd.pSrc, cmd.SrcSubresource, false);
        UseWrappedSubresource(cmd.pDst, cmd.DstSubresource, true);
        auto copy_op = [dst_ = std::move(dst), src_ = std::move(src), cmd = std::move(cmd),
                overlap](ArgumentEncodingContext &enc) {
          auto src_format = src_->pixelFormat();
          auto dst_format = dst_->pixelFormat();
          auto src = enc.access(src_, cmd.Src.MipLevel, cmd.Src.ArraySlice, ResourceAccess::Read);
          auto dst = enc.access(dst_, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
          if (Forget_sRGB(dst_format) != Forget_sRGB(src_format) || overlap || cmd.SrcSize.width != cmd.DstSize.width ||
              cmd.SrcSize.height != cmd.DstSize.height) {
            // overlapping copies read a pre-copy image (D3D11.3 5.6.2.1); Metal blits may overwrite it, and take one
            // size for both ends, which a block between a mip smaller than it and a larger one has not
            size_t bytes_per_row, bytes_per_image;
            if (cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_BC) {
              bytes_per_row = (align(cmd.SrcSize.width, 4u) >> 2) * cmd.SrcFormat.BytesPerTexel;
              bytes_per_image = bytes_per_row * (align(cmd.SrcSize.height, 4u) >> 2);
            } else {
              bytes_per_row = cmd.SrcSize.width * ((cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32)
                                                         ? MTLGetTexelSize(src_format) : cmd.SrcFormat.BytesPerTexel);
              bytes_per_image = bytes_per_row * cmd.SrcSize.height;
            }
            CopyThroughBuffer(enc, cmd, src, dst, bytes_per_row, bytes_per_image);
            return;
          }
          auto &cmd_cptex = enc.encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_texture>();
          cmd_cptex.type = WMTBlitCommandCopyFromTextureToTexture;
          // Metal copies within one format: an sRGB twin copies from a view of the source in the destination's
          cmd_cptex.src = dst_format == src_format
                              ? src
                              : src_->view(src_->checkViewUseFormat(src_->fullView, dst_format), src_->current()).texture;
          cmd_cptex.src_slice = cmd.Src.ArraySlice;
          cmd_cptex.src_level = cmd.Src.MipLevel;
          cmd_cptex.src_origin = cmd.SrcOrigin;
          cmd_cptex.src_size = cmd.SrcSize;
          cmd_cptex.dst = dst;
          cmd_cptex.dst_slice = cmd.Dst.ArraySlice;
          cmd_cptex.dst_level = cmd.Dst.MipLevel;
          cmd_cptex.dst_origin = cmd.DstOrigin;
        };
        EmitCopy(hoisted, std::move(copy_op));
      } else {
        UNREACHABLE
      }
    } else {
      UNREACHABLE
    }
  }

  // copies the source region into a buffer of rows of `bytes_per_row` and images of `bytes_per_image`, then the buffer
  // to the destination: a copy between formats Metal does not blit between, or within one region
  static void
  CopyThroughBuffer(
      ArgumentEncodingContext &enc, const TextureCopyCommand &cmd, WMT::Texture src, WMT::Texture dst,
      uint64_t bytes_per_row, uint64_t bytes_per_image
  ) {
    auto [buffer, offset] = enc.allocateTempBuffer(bytes_per_image * cmd.SrcSize.depth, 256);
    auto &out = enc.encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer>();
    out.type = WMTBlitCommandCopyFromTextureToBuffer;
    out.options = WMTBlitOptionNone;
    out.src = src;
    out.slice = cmd.Src.ArraySlice;
    out.level = cmd.Src.MipLevel;
    out.origin = cmd.SrcOrigin;
    out.size = cmd.SrcSize;
    out.dst = buffer;
    out.offset = offset;
    out.bytes_per_row = bytes_per_row;
    out.bytes_per_image = bytes_per_image;
    auto &in = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture>();
    in.type = WMTBlitCommandCopyFromBufferToTexture;
    in.options = WMTBlitOptionNone;
    in.src = buffer;
    in.src_offset = offset;
    in.bytes_per_row = bytes_per_row;
    in.bytes_per_image = bytes_per_image;
    in.size = cmd.DstSize;
    in.dst = dst;
    in.slice = cmd.Dst.ArraySlice;
    in.level = cmd.Dst.MipLevel;
    in.origin = cmd.DstOrigin;
  }

  // copies rows of `src` into the update's region of `dst`; an emulated RGB32 format's through a conversion to the
  // texture's texels first, after which `again` marks the source's use in the next encoder
  template <typename Again>
  static void
  CopyRowsToTexture(
      ArgumentEncodingContext &enc, const TextureUpdateCommand &cmd, const Rc<Texture> &dst, WMT::Buffer src,
      uint64_t src_offset, uint64_t row_pitch, uint64_t image_pitch, Again &&again
  ) {
    auto texture = enc.access(dst, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
    if (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32) {
      uint64_t texel_row = cmd.DstSize.width * MTLGetTexelSize(dst->pixelFormat());
      uint64_t texel_image = texel_row * cmd.DstSize.height;
      auto [upload, upload_offset] = enc.allocateTempBuffer(texel_image * cmd.DstSize.depth, 256);
      enc.rgb32_copy_cmd.run(
          true, src, src_offset, upload, upload_offset, {row_pitch, image_pitch, texel_row, texel_image}, cmd.DstSize
      );
      again();
      texture = enc.access(dst, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
      src = upload, src_offset = upload_offset, row_pitch = texel_row, image_pitch = texel_image;
    }
    auto &copy = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture>();
    copy.type = WMTBlitCommandCopyFromBufferToTexture;
    copy.options = WMTBlitOptionNone;
    copy.src = src;
    copy.src_offset = src_offset;
    copy.bytes_per_row = row_pitch;
    copy.bytes_per_image = image_pitch;
    copy.size = cmd.DstSize;
    copy.dst = texture;
    copy.slice = cmd.Dst.ArraySlice;
    copy.level = cmd.Dst.MipLevel;
    copy.origin = cmd.DstOrigin;
  }

  static void
  CaptureTexture(void *mapped, const TextureUpdateCommand &cmd, const void *data, UINT pitch, UINT depth_pitch) {
    auto row = cmd.EffectiveBytesPerRow;
    auto size = cmd.SliceBytes();
    for (size_t z = 0; z < cmd.DstSize.depth; z++) {
      auto src = static_cast<const char *>(data) + z * depth_pitch;
      CopyTextureRows(static_cast<char *>(mapped) + z * size, row, src, pitch, row, cmd.EffectiveRows);
    }
  }

  // the recording owns this strip until the chunk retires. the immediate context can
  // extend its right edge until another copy or the end of the blit pass.
  struct UploadStrip {
    Texture *texture;
    UploadSlice source;
    size_t pitch;
    uint64_t first;
    WMTOrigin origin;
    WMTSize size;
  };
  UploadStrip *strip_ = nullptr;

  void
  UploadRectangle(Rc<Texture> dst, TextureUpdateCommand cmd, const void *data, UINT pitch) {
    auto x = cmd.DstOrigin.x, y = cmd.DstOrigin.y;
    auto width = cmd.DstSize.width, first = x;
    size_t texel = cmd.DstFormat.BytesPerTexel;
    if (strip_ && strip_->texture == dst.ptr() && strip_->size.height == cmd.DstSize.height) {
      auto &last = *strip_;
      auto end = last.origin.x + last.size.width;
      if (x == end && y == last.origin.y) {
        size_t used = last.size.width * texel;
        if (cmd.EffectiveBytesPerRow <= last.pitch - used) {
          CopyTextureRows(ptr_add(last.source.mapped, used), last.pitch, data, pitch, cmd.EffectiveBytesPerRow,
                          cmd.EffectiveRows);
          last.size.width += width;
          return;
        }
        first = last.first;
        width += x - first;
      } else if (!x && end == cmd.Dst.Width && y == last.origin.y + last.size.height) {
        width = std::max(width, end - last.first);
      }
    }

    // reserve at most the preceding run's payload, within a normal staging block
    size_t stride = std::min(width, cmd.Dst.Width - x) * texel;
    if (stride > cmd.EffectiveBytesPerRow &&
        (stride * cmd.EffectiveRows > kCommandChunkGPUHeapSize || memory::Governing()))
      stride = cmd.EffectiveBytesPerRow;
    auto source = AllocateStagingBuffer(stride * cmd.EffectiveRows, 16);
    CopyTextureRows(source.mapped, stride, data, pitch, cmd.EffectiveBytesPerRow, cmd.EffectiveRows);
    SwitchToBlitEncoder(CommandBufferState::UpdateBlitEncoderActive);
    auto strip = AllocateCommandData<UploadStrip>();
    strip_ = strip.data();
    *strip_ = {dst.ptr(), source, stride, first, cmd.DstOrigin, cmd.DstSize};
    cmd.pDst = nullptr;
    EmitOP([dst = std::move(dst), strip = std::move(strip), cmd](ArgumentEncodingContext &enc) mutable {
      auto &saved = strip[0];
      cmd.DstSize = saved.size;
      CopyRowsToTexture(enc, cmd, dst, saved.source.buffer, saved.source.offset, saved.pitch,
                        saved.pitch * cmd.EffectiveRows, [] {});
    });
  }

  // a pass with uploads between draws of the same sampled texture. snapshot i has the contents
  // before upload i. the original gets all the writes and is current again after the last upload.
  struct TextureUploads {
    struct Strip {
      UploadSlice source;
      size_t pitch, end;
    };
    struct Upload {
      TextureUpdateCommand region;
      size_t strip, column;
    };
    Rc<Texture> texture;
    std::vector<Rc<TextureAllocation>> snapshots;
    std::vector<Upload> uploads;
    std::vector<Strip> strips;
    uint64_t bytes = 0, captured = 0, strip_budget = 0;
    size_t joins = 0;
    size_t limit = 0, ready = 0;
    Rc<TextureAllocation> original; // encoding thread only

    // the last upload of a full batch can belong to the blit after this pass.
    size_t
    versions() const {
      return std::min(limit, uploads.size());
    }

    // reserve at most the preceding batch's payload for adjacent, equal-height rectangles.
    // each source row goes directly into the columns shared by the snapshot prefixes and suffixes.
    void
    capture(MTLD3D11DeviceContextImplBase &context, const TextureUpdateCommand &cmd, const void *src, size_t pitch) {
      size_t row = cmd.EffectiveBytesPerRow;
      size_t column = 0;
      if (!uploads.empty()) {
        auto &last = uploads.back();
        auto &prev = last.region;
        if (cmd.DstOrigin.x == prev.DstOrigin.x + prev.DstSize.width && cmd.DstOrigin.y == prev.DstOrigin.y &&
            cmd.DstSize.height == prev.DstSize.height) {
          ++joins;
          auto next = last.column + prev.EffectiveBytesPerRow;
          if (row <= strips.back().pitch - next)
            column = next;
        }
      }
      if (!column) {
        size_t stride = row;
        if (strip_budget >= cmd.SliceBytes()) {
          auto texel = cmd.DstFormat.BytesPerTexel;
          auto width = std::min<uint64_t>(cmd.Dst.Width - cmd.DstOrigin.x, strip_budget / cmd.EffectiveRows / texel);
          stride = width * texel;
          strip_budget -= stride * cmd.EffectiveRows;
        }
        strips.push_back({context.AllocateStagingBuffer(stride * cmd.EffectiveRows, 16), stride, uploads.size()});
      }
      auto &strip = strips.back();
      uploads.push_back({cmd, strips.size() - 1, column});
      uploads.back().region.pDst = nullptr; // the batch owns the texture, not the application resource
      strip.end = uploads.size();
      CopyTextureRows(ptr_add(strip.source.mapped, column), strip.pitch, src, pitch, row, cmd.EffectiveRows);
      captured += cmd.SliceBytes();
    }

    void
    write(ArgumentEncodingContext &enc, size_t first, size_t end) const {
      while (first < end) {
        auto &u = uploads[first];
        auto &strip = strips[u.strip];
        first = std::min(strip.end, end);
        auto &last = uploads[first - 1].region;
        auto region = u.region;
        region.DstSize.width = last.DstOrigin.x + last.DstSize.width - region.DstOrigin.x;
        CopyRowsToTexture(
            enc, region, texture, strip.source.buffer, strip.source.offset + u.column, strip.pitch,
            strip.pitch * region.EffectiveRows, [] {}
        );
      }
    }

    void
    prepare(ArgumentEncodingContext &enc) {
      if (ready < versions()) {
        auto source = enc.access(texture, 0, 0, ResourceAccess::Read);
        for (auto i = ready; i < versions(); i++) {
          auto saved = texture->rename(Rc(snapshots[i]));
          auto target = enc.access(texture, 0, 0, ResourceAccess::Write);
          auto &copy = enc.encodeBlitCommand<wmtcmd_blit_copy_texture>();
          copy.type = WMTBlitCommandCopyTexture;
          copy.src = source;
          copy.dst = target;
          texture->rename(std::move(saved));
        }
        enc.endPass();
        enc.startBlitPass();
      }
      for (size_t i = 1; i < versions(); i++) {
        auto saved = texture->rename(Rc(snapshots[i]));
        write(enc, 0, i);
        texture->rename(std::move(saved));
      }
      write(enc, 0, versions());
      original = texture->rename(Rc(snapshots[0]));
    }

    // the boundary upload starts another render pass. bring the snapshots up to date
    // in its blit, while the staging slices still belong to this chunk.
    void
    advance(ArgumentEncodingContext &enc) {
      for (size_t i = 0; i < versions(); i++) {
        auto saved = texture->rename(Rc(snapshots[i]));
        write(enc, i, uploads.size());
        texture->rename(std::move(saved));
      }
      write(enc, versions(), uploads.size());
    }
  };
  std::shared_ptr<TextureUploads> uploads_;
  uint64_t snapshot_seq_ = 0, snapshot_bytes_ = 0;

  bool
  SnapshotUpdate(const Rc<Texture> &dst, const TextureUpdateCommand &cmd, const void *src, UINT pitch) {
    auto resource = GetResourceCommon(cmd.pDst);
    if (dst->storage != Texture::Storage::PrivateSampled || !resource->hasUniqueStorage() || !immediate ||
        memory::Governing() || (uploads_ && uploads_->texture != dst))
      return false;
    auto metal = device->GetMTLDevice();
    auto batch = uploads_;
    std::shared_ptr<TextureUploads> next;
    try {
      if (!batch || batch->uploads.empty()) {
        if (pass_resources_.written(resource))
          return false;
        auto &om = state_.OutputMerger;
        uint64_t texel = om.DSV ? MTLGetTexelSize(om.DSV->pixelFormat()) : 0;
        for (unsigned i = 0; i < om.NumRTVs; i++)
          if (om.RTVs[i])
            texel += MTLGetTexelSize(om.RTVs[i]->pixelFormat());
        auto seq = device->GetMullionDevice().queue().CurrentSeqId();
        if (std::exchange(snapshot_seq_, seq) != seq)
          snapshot_bytes_ = 0;
        auto attachments = texel * render_pass_width_ * render_pass_height_;
        // count both the store and the load only when the preceding batch could combine its copies.
        if (batch && batch->strip_budget)
          attachments += attachments;
        auto budget = std::min(attachments, memory::TexturePoolLimit(metal));
        if (!batch) {
          if (budget <= snapshot_bytes_)
            return false;
          auto info = dst->info();
          info.options = WMTResourceHazardTrackingModeUntracked | WMTResourceStorageModePrivate;
          if (memory::Lossy(metal, info))
            return false;
          auto bytes = metal.heapTextureSizeAndAlign(info).size;
          if (bytes < memory::kPoolMinBytes || bytes > budget - snapshot_bytes_)
            return false;
          batch = std::make_shared<TextureUploads>();
          batch->texture = dst;
          batch->bytes = bytes;
        }
        // a shorter pass can reuse part of the set. the unused slots stay charged and need a fresh copy on growth.
        auto available = budget - std::min(budget, snapshot_bytes_);
        batch->limit = std::min<uint64_t>(batch->snapshots.size(), budget / batch->bytes) + available / batch->bytes;
        if (!batch->limit)
          return false;
      }

      // disjoint writes need no ordering within a blit. the whole set's extra blits
      // (commands and texels) must cost less than another copy of the texture.
      uint64_t copied = batch->captured + cmd.SliceBytes();
      for (auto &prior : batch->uploads) {
        auto &prev = prior.region;
        if (cmd.DstOrigin.x < prev.DstOrigin.x + prev.DstSize.width &&
            prev.DstOrigin.x < cmd.DstOrigin.x + cmd.DstSize.width &&
            cmd.DstOrigin.y < prev.DstOrigin.y + prev.DstSize.height &&
            prev.DstOrigin.y < cmd.DstOrigin.y + cmd.DstSize.height)
          return false;
      }
      auto count = batch->uploads.size() + 1;
      if ((copied + count * sizeof(wmtcmd_blit_copy_from_buffer_to_texture)) * count >= batch->bytes)
        return false;

      if (batch->uploads.size() == batch->limit) {
        next = std::make_shared<TextureUploads>();
        next->texture = dst;
        next->bytes = batch->bytes;
        next->snapshots = batch->snapshots;
        next->ready = batch->limit;
        next->uploads.reserve(count);
        next->strips.reserve(batch->strips.size());
      } else if (batch->uploads.size() == batch->snapshots.size()) {
        if (metal.currentAllocatedSize() + batch->bytes > memory::Budget(metal) ||
            !memory::Admit(metal, [&] { return batch->bytes; }))
          return false;
        auto allocation = dst->allocate({TextureAllocationFlag::GpuPrivate, TextureAllocationFlag::ShaderReadonly});
        if (!allocation->texture())
          return false;
        batch->snapshots.push_back(std::move(allocation));
        snapshot_bytes_ += batch->bytes;
      }

      batch->capture(*this, cmd, src, pitch);
      if (next && batch->joins >= count - batch->joins)
        next->strip_budget = batch->captured;
      if (batch->uploads.size() == 1) {
        WrittenInPass(resource);
        pass_prelude_->record(Recording(), [batch](ArgumentEncodingContext &enc) { batch->prepare(enc); });
        uploads_ = batch;
      }
    } catch (const std::bad_alloc &) {
      return false;
    }

    if (next) {
      SwitchToBlitEncoder(CommandBufferState::UpdateBlitEncoderActive);
      EmitOP([batch](ArgumentEncodingContext &enc) { batch->advance(enc); });
      uploads_ = std::move(next);
      return true;
    }
    DirtyBindingsOf(resource, D3D11_BIND_SHADER_RESOURCE);
    EmitOP([batch, index = batch->uploads.size()](ArgumentEncodingContext &) {
      batch->texture->rename(index == batch->versions() ? std::move(batch->original) : Rc(batch->snapshots[index]));
    });
    return true;
  }

  void
  UpdateTexture(
      TextureUpdateCommand &&cmd, const void *pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch, UINT CopyFlags
  ) {
    if (cmd.Invalid)
      return;

    if (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
      auto chroma = cmd.SplitChroma(device->GetMTLDevice());
      if (!chroma)
        return;
      auto uv = ptr_add(pSrcData, std::uintptr_t(SrcRowPitch) * cmd.DstSize.height);
      UpdateTexture(std::move(cmd), pSrcData, SrcRowPitch, SrcDepthPitch, CopyFlags);
      return UpdateTexture(std::move(*chroma), uv, SrcRowPitch, SrcDepthPitch, CopyFlags);
    }

    auto dst = GetTexture(cmd.pDst, cmd.Plane);
    PrepareTextureUse(std::span(&dst, 1));
    if (immediate && !pass_prelude_ && !CopyFlags && dst && dst->storage == Texture::Storage::PrivateSampled &&
        cmd.DstSize.width < cmd.Dst.Width && GetResourceCommon(cmd.pDst)->hasUniqueStorage())
      return UploadRectangle(std::move(dst), cmd, pSrcData, SrcRowPitch);
    auto staging_dst = GetStagingResource(cmd.pDst, cmd.DstSubresource);
    if (dst || staging_dst) {
      auto hoisted = staging_dst || (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32)
                         ? nullptr
                         : HoistedUpdate(GetResourceCommon(cmd.pDst));
      // a snapshot costs less than reloading a render pass's targets, which a compute pass has none of
      if (!hoisted && pass_prelude_ && !ComputePassOpen() && dst && !CopyFlags &&
          SnapshotUpdate(dst, cmd, pSrcData, SrcRowPitch))
        return;
      auto bytes_per_depth_slice = cmd.SliceBytes();
      auto [mapped, staging_buffer, offset] = AllocateStagingBuffer(bytes_per_depth_slice * cmd.DstSize.depth, 16);
      CaptureTexture(mapped, cmd, pSrcData, SrcRowPitch, SrcDepthPitch);
      if (!hoisted)
        SwitchToBlitEncoder(CommandBufferState::UpdateBlitEncoderActive);
      if (staging_dst) {
        // a staging texture is rows of bytes in a buffer, of blocks where its format has them
        UseCopyDestination(staging_dst);
        EmitOP([staging_buffer, offset, dst = std::move(staging_dst), cmd = std::move(cmd),
                bytes_per_depth_slice](ArgumentEncodingContext &enc) {
          auto [buffer, buffer_offset] = enc.access(dst->buffer(), 0, dst->length, ResourceAccess::Write);
          uint32_t unit = cmd.DstFormat.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
          for (unsigned slice = 0; slice < cmd.DstSize.depth; slice++)
            for (unsigned row = 0; row < cmd.EffectiveRows; row++) {
              auto &copy = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
              copy.type = WMTBlitCommandCopyFromBufferToBuffer;
              copy.copy_length = cmd.EffectiveBytesPerRow;
              copy.src = staging_buffer;
              copy.src_offset = offset + slice * bytes_per_depth_slice + row * cmd.EffectiveBytesPerRow;
              copy.dst = buffer->buffer();
              copy.dst_offset = buffer_offset + cmd.Plane * cmd.Dst.Height * dst->bytesPerRow +
                                (cmd.DstOrigin.z + slice) * dst->bytesPerImage +
                                (cmd.DstOrigin.y / unit + row) * dst->bytesPerRow +
                                cmd.DstOrigin.x / unit * cmd.DstFormat.BytesPerTexel;
            }
        });
        return;
      }
      UseWrappedSubresource(cmd.pDst, cmd.DstSubresource, true);
      auto upload_op = [staging_buffer, offset, dst = std::move(dst), cmd = std::move(cmd),
            bytes_per_depth_slice](ArgumentEncodingContext &enc) {
        CopyRowsToTexture(enc, cmd, dst, staging_buffer, offset, cmd.EffectiveBytesPerRow, bytes_per_depth_slice, [] {});
      };
      EmitCopy(hoisted, std::move(upload_op));
    } else {
      UNREACHABLE
    }
  }

  void
  UpdateTexture(
      TextureUpdateCommand &&cmd, Rc<Buffer> &&src, UINT SrcRowPitch, UINT SrcDepthPitch
  ) {
    if (cmd.Invalid)
      return;

    if (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
      auto chroma = cmd.SplitChroma(device->GetMTLDevice());
      if (!chroma)
        return;
      Rc<Buffer> uv = src;
      UpdateTexture(std::move(cmd), std::move(src), SrcRowPitch, SrcDepthPitch);
      return UpdateTexture(std::move(*chroma), std::move(uv), SrcRowPitch, SrcDepthPitch);
    }

    std::lock_guard<mutex_t> lock(mutex);

    PrepareTextureUse({GetTexture(cmd.pDst, cmd.Plane)});
    if (auto dst = GetTexture(cmd.pDst, cmd.Plane)) {
      // a staging texture's rows, which no draw of the pass can have used, into a texture none has either: before
      // the pass (pass_prelude_), as an upload from the application's memory goes
      auto hoisted = cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32 ? nullptr
                                                                          : HoistedUpdate(GetResourceCommon(cmd.pDst));
      if (!hoisted)
        SwitchToBlitEncoder(CommandBufferState::UpdateBlitEncoderActive);
      UseWrappedSubresource(cmd.pDst, cmd.DstSubresource, true);
      auto copy_op = [=, src = std::move(src), dst = std::move(dst), cmd = std::move(cmd)](ArgumentEncodingContext &enc) {
        auto [src_buffer, src_offset] = enc.access(src, 0, src->length(), ResourceAccess::Read);
        CopyRowsToTexture(
            enc, cmd, dst, src_buffer->buffer(), src_offset + cmd.Plane * cmd.Dst.Height * SrcRowPitch, SrcRowPitch,
            SrcDepthPitch, [&] { enc.access(src, 0, src->length(), ResourceAccess::Read); }
        );
      };
      EmitCopy(hoisted, std::move(copy_op));
    }
  }

#pragma endregion

#pragma region CommandEncoder Maintain State

  bool promote_flush = false;
  unsigned active_visibility_queries_ = 0;
  // of those, the occlusion ones: a pipeline statistics query reads no visibility count
  unsigned active_occlusion_queries_ = 0;
  // whether the bound pipeline rasterizes: without that the clipper counts nothing (D3D11.3 16.9.1)
  bool clips_ = true;
  // the pipeline statistics of every draw so far, but the pixel shader's, which queries count on the GPU
  D3D11_QUERY_DATA_PIPELINE_STATISTICS pipeline_counts_{};
  D3D11_QUERY_DATA_PIPELINE_STATISTICS &PipelineCounts();

  // adds a draw's input assembler, vertex shader and clipper counts to pipeline_counts_. indirect draws and what
  // geometry shaders and tessellation make are left out: the clipper counts the input's primitives
  void
  CountDraw(uint64_t vertices, uint64_t instances) {
    uint64_t primitives = topology_primitives(state_.InputAssembler.Topology, vertices) * instances;
    vertices *= instances;
    auto &counts = PipelineCounts();
    counts.IAVertices += vertices;
    counts.IAPrimitives += primitives;
    counts.VSInvocations += vertices;
    primitives = clips_ ? primitives : 0;
    counts.CInvocations += primitives;
    counts.CPrimitives += primitives;
  }

  // pipeline_counts_ since `begun`
  D3D11_QUERY_DATA_PIPELINE_STATISTICS
  PipelineCountsSince(const D3D11_QUERY_DATA_PIPELINE_STATISTICS &begun) {
    constexpr size_t kCounts = sizeof(D3D11_QUERY_DATA_PIPELINE_STATISTICS) / sizeof(UINT64);
    D3D11_QUERY_DATA_PIPELINE_STATISTICS since;
    auto now = reinterpret_cast<const UINT64 *>(&pipeline_counts_), then = reinterpret_cast<const UINT64 *>(&begun);
    auto out = reinterpret_cast<UINT64 *>(&since);
    for (size_t i = 0; i < kCounts; i++)
      out[i] = now[i] - then[i];
    return since;
  }
  uint64_t visibility_result_segments_ = 0;
  // what the pass has of WMT::kPassRectangles
  uint32_t pass_scissors_ = 0, pass_viewports_ = 0;
  // a draw of the pass has unordered access views: a tile dispatch may come before each later one
  bool pass_ordered_ = false;
  std::optional<uint32_t> pass_vertex_base_;

  void
  VisibilityQueryBoundary(bool counting) {
    if (counting && !dirty_state.any(DirtyState::VisibilityQuery) &&
        ++visibility_result_segments_ == VisibilityResultOffsetBumpState::kRecordedSegments)
      InvalidateCurrentPass(true);
    dirty_state.set(DirtyState::VisibilityQuery);
  }

  // Metal counts a segment's samples in 32 bits (tests/native/visibility_width.swift): while an occlusion query
  // counts, a draw after another in a segment takes one of its own, and only a draw of 2^32 samples alone wraps
  bool
  OcclusionCounting() {
    return active_occlusion_queries_;
  }
  void
  SplitVisibility() {
    VisibilityQueryBoundary(true);
    EmitST([](ArgumentEncodingContext &enc) { enc.splitVisibilityResult(); });
  }

  /**
  Render pass can be invalidated by reasons:
  - render target changes (including depth stencil)
  All pass can be invalidated by reasons:
  - a encoder type switch
  - flush/present
  Return value indicates if a commit happens
  */
  bool
  InvalidateCurrentPass(bool defer_commit = false) {
    strip_ = nullptr;
    uploads_.reset();
    VisibilityQueryBoundary(false);
    switch (cmdbuf_state) {
    case CommandBufferState::Idle:
      break;
    case CommandBufferState::RenderEncoderActive:
    case CommandBufferState::RenderPipelineReady:
    case CommandBufferState::TessellationRenderPipelineReady:
    case CommandBufferState::GeometryRenderPipelineReady: {
      promote_flush |= StarvesGPU();
      // EmitCommand([](CommandChunk::context &ctx) {
      //   ctx.render_encoder->endEncoding();
      //   ctx.render_encoder = nullptr;
      //   ctx.dsv_planar_flags = 0;
      // });
      // vro_state.endEncoder();
      EmitST([](ArgumentEncodingContext& enc) {
        enc.endPass();
      });
      allocated_encoder_argbuf_size_ = nullptr;
      visibility_result_segments_ = 0;
      pass_scissors_ = pass_viewports_ = 0;
      pass_ordered_ = false;
      pass_vertex_base_.reset();
      forced_pass_samples_ = 0;
      pass_extent_ = PassExtent::Targets;
      pass_resources_.clear();
      pass_prelude_ = nullptr;
      pass_index_buffer_ = nullptr;
      break;
    }
    case CommandBufferState::ComputeEncoderActive:
    case CommandBufferState::ComputePipelineReady:
      promote_flush |= StarvesGPU();
      EmitST([](ArgumentEncodingContext& enc) {
        enc.endPass();
      });
      allocated_encoder_argbuf_size_ = nullptr;
      pass_resources_.clear();
      pass_prelude_ = nullptr;
      break;
    case CommandBufferState::UpdateBlitEncoderActive:
    case CommandBufferState::ReadbackBlitEncoderActive:
    case CommandBufferState::BlitEncoderActive:
      EmitST([](ArgumentEncodingContext& enc) {
        enc.endPass();
      });
      break;
    }

    cmdbuf_state = CommandBufferState::Idle;
    if (promote_flush && !defer_commit) {
      Commit();
      return true;
    }

    return false;
  }

  /**
  Render pipeline can be invalidate by reasons:
  - shader program changes
  - input layout changes (if using metal vertex descriptor)
  - blend state changes
  - tessellation state changes (not implemented yet)
  - (when layered rendering) input primitive topology changes
  -
  */
  void
  InvalidateRenderPipeline() {
    if (cmdbuf_state != CommandBufferState::RenderPipelineReady &&
        cmdbuf_state != CommandBufferState::TessellationRenderPipelineReady&&
        cmdbuf_state != CommandBufferState::GeometryRenderPipelineReady)
      return;
    previous_render_pipeline_state = cmdbuf_state;
    cmdbuf_state = CommandBufferState::RenderEncoderActive;
  }

  /**
  Compute pipeline can be invalidate by reasons:
  - shader program changes
  TODO: maybe we don't need this, since compute shader can be pre-compiled
  */
  void
  InvalidateComputePipeline() {
    if (cmdbuf_state != CommandBufferState::ComputePipelineReady)
      return;
    cmdbuf_state = CommandBufferState::ComputeEncoderActive;
  }

  void
  ClearRenderTargetView(D3D11RenderTargetView *pRenderTargetView, const FLOAT ColorRGBA[4]) {
    PrepareTextureUse({pRenderTargetView->texture()});
    InvalidateCurrentPass();
    UseWrappedView(pRenderTargetView, true);
    auto stored = RenderTargetColor(pRenderTargetView->pixelFormat(), ColorRGBA);
    auto clear_color = WMTClearColor{stored[0], stored[1], stored[2], stored[3]};
    auto &props = pRenderTargetView->description();

    EmitOP([texture = pRenderTargetView->texture(), view = pRenderTargetView->viewId(),
          clear_color = std::move(clear_color), array_length = props.RenderTargetArrayLength,
          depth_plane = props.DepthPlane](ArgumentEncodingContext &enc) mutable {
      enc.clearColor(forward_rc(texture), view, array_length, depth_plane, clear_color);
    });
  }

  void
  ClearDepthStencilView(D3D11DepthStencilView *pDepthStencilView, UINT ClearFlags, FLOAT Depth, UINT8 Stencil) {
    PrepareTextureUse({pDepthStencilView->texture()});
    ClearFlags &= DepthStencilPlanarFlags(pDepthStencilView->pixelFormat());
    if (ClearFlags == 0)
      return;
    if (ClearFlags & D3D11_CLEAR_DEPTH)
      Depth = ClearDepth(pDepthStencilView, Depth);
    InvalidateCurrentPass();
    UseWrappedView(pDepthStencilView, true);
    auto &props = pDepthStencilView->description();

    EmitOP([texture = pDepthStencilView->texture(), view = pDepthStencilView->viewId(),
          renamable = pDepthStencilView->renamable(), array_length = props.RenderTargetArrayLength,
          ClearFlags = ClearFlags & 0b11, Depth, Stencil](ArgumentEncodingContext &enc) mutable {
      // another allocation lets passes that read this one move past the clear. with none, clearing it in place spares
      // the pass before its store (dropOverwrittenStores)
      if (renamable.ptr() && ClearFlags == DepthStencilPlanarFlags(texture->pixelFormat()) &&
          texture->current()->fenceTrackers[0].readSinceWrite())
        texture->rename(renamable->getNext(enc.currentSeqId()));
      enc.clearDepthStencil(forward_rc(texture), view, array_length, ClearFlags, Depth, Stencil);
    });
  }

  /**
  Switch to render encoder and set all states (expect for pipeline state)
  */
  bool
  SwitchToRenderEncoder() {
    // a pass without targets rasterizes one sample for a target-independent rasterizer's draws, pairs for the others
    if (forced_pass_samples_ && cmdbuf_state == CommandBufferState::RenderEncoderActive &&
        forced_pass_samples_ != ForcedPassSamples(RasterizerState()))
      InvalidateCurrentPass();
    if (cmdbuf_state == CommandBufferState::RenderPipelineReady ||
        cmdbuf_state == CommandBufferState::TessellationRenderPipelineReady ||
        cmdbuf_state == CommandBufferState::GeometryRenderPipelineReady ||
        cmdbuf_state == CommandBufferState::RenderEncoderActive)
      return true;
    // only a draw directly after the boundary upload can take its synchronized snapshots.
    auto carry = cmdbuf_state == CommandBufferState::UpdateBlitEncoderActive ? std::move(uploads_) : nullptr;
    if (!InvalidateCurrentPass())
      uploads_ = std::move(carry);

    // a new encoder binds everything again
    for (auto stage : {PipelineStage::Vertex, PipelineStage::Pixel, PipelineStage::Hull, PipelineStage::Domain,
                       PipelineStage::Geometry}) {
      state_.ShaderStages[stage].ConstantBuffers.set_dirty();
      state_.ShaderStages[stage].Samplers.set_dirty();
      state_.ShaderStages[stage].SRVs.set_dirty();
    }
    state_.InputAssembler.VertexBuffers.set_dirty();
    if (state_.StreamOutput.Targets.any_bound())
      state_.StreamOutput.Targets.set_dirty();
    state_.OutputMerger.UAVs.set_dirty();
    dirty_state.set(
        DirtyState::BlendFactorAndStencilRef, DirtyState::RasterizerState, DirtyState::DepthStencilState,
        DirtyState::Viewport, DirtyState::Scissors
    );

    // should assume: render target is properly set
    {
      /* Setup RenderCommandEncoder */
      struct RENDER_TARGET_STATE {
        Rc<Texture> Texture;
        uint64_t viewId;
        UINT RenderTargetIndex;
        UINT DepthPlane;
        WMTPixelFormat PixelFormat = WMTPixelFormatInvalid;
      };

      uint32_t effective_render_target = 0;
      // FIXME: is this value always valid?
      uint32_t render_target_array = state_.OutputMerger.ArrayLength;
      const UINT taken = TakenRTVs();
      auto rtvs = AllocateCommandData<RENDER_TARGET_STATE>(taken);
      for (unsigned i = 0; i < taken; i++) {
        auto &rtv = state_.OutputMerger.RTVs[i];
        if (rtv) {
          auto props = rtv->description();
          rtvs[i] = {rtv->texture(), rtv->viewId(), i, props.DepthPlane, rtv->pixelFormat()};
          D3D11_ASSERT(rtv->pixelFormat() != WMTPixelFormatInvalid);
          effective_render_target++;
        } else {
          rtvs[i].RenderTargetIndex = i;
        }
      }
      struct DEPTH_STENCIL_STATE {
        Rc<Texture> Texture{};
        uint64_t viewId{};
        WMTPixelFormat PixelFormat = WMTPixelFormatInvalid;
        unsigned ReadOnlyFlags{};
      };
      // auto &dsv = state_.OutputMerger.DSV;
      DEPTH_STENCIL_STATE dsv_info;
      uint32_t render_target_width = state_.OutputMerger.RenderTargetWidth;
      uint32_t render_target_height = state_.OutputMerger.RenderTargetHeight;
      bool uav_only = false;
      uint32_t sample_count = state_.OutputMerger.SampleCount;
      IMTLD3D11RasterizerState *rs = RasterizerState();
      if (state_.OutputMerger.DSV) {
        dsv_info.Texture = state_.OutputMerger.DSV->texture();
        dsv_info.viewId = state_.OutputMerger.DSV->viewId();
        dsv_info.PixelFormat = state_.OutputMerger.DSV->pixelFormat();
        dsv_info.ReadOnlyFlags =  state_.OutputMerger.DSV->readonlyFlags();
      } else if (effective_render_target == 0) {
        bool so_only = !state_.OutputMerger.UAVs.any_bound();
        if (so_only && !state_.StreamOutput.Targets.any_bound()) {
          DEBUG("No rendering attachment, uav or stream output target is bounded");
          return false;
        }
        pass_extent_ = so_only ? PassExtent::Pixel : PassExtent::Viewports;
        render_target_width = render_target_height = 1;
        sample_count = ForcedPassSamples(rs);
        uint32_t forced = rs->ForcedSampleCount();
        forced_pass_samples_ = forced > 1 ? sample_count : 0;
        // a count past the GPU's pairs (16) is a target-independent rasterizer's alone
        if (forced > 1 && sample_count == 1 && !TargetIndependent()) {
          static std::once_flag inexact;
          std::call_once(inexact, [=] {
            WARN("D3D11: forced sample count %u without targets rasterizes one sample for this draw", forced);
          });
        }
        uav_only = true;
      }

      render_pass_width_ = render_target_width;
      render_pass_height_ = render_target_height;
      pass_targets_ = BoundTargets();

      auto pass = AllocateCommandData<PassRecording>();
      allocated_encoder_argbuf_size_ = &pass[0].argument_bytes;
      pass_prelude_ = &pass[0].copies;

      bool single_raster = !uav_only && rs->ForcedSampleCount() == 1;
      for (unsigned i = 0; i < taken; i++)
        if (auto &rtv = state_.OutputMerger.RTVs[i])
          WrittenInPass(rtv->resource_.ptr());
      if (auto &dsv = state_.OutputMerger.DSV)
        WrittenInPass(dsv->resource_.ptr());
      EmitST([rtvs = std::move(rtvs), dsv = std::move(dsv_info), uav_only, single_raster,
            render_target_height, render_target_width, sample_count,
            render_target_array, pass = std::move(pass)](ArgumentEncodingContext &ctx) {
        auto pool = WMT::MakeAutoreleasePool();
        auto &record = *pass.data();
        EncodePrelude(ctx, record.copies);
        uint32_t dsv_planar_flags = DepthStencilPlanarFlags(dsv.PixelFormat);
        for (auto &rtv : rtvs.span())
          if (rtv.Texture && rtv.Texture->render_buffer)
            ctx.copyBufferRenderTarget(rtv.Texture, true);
        auto& info = *ctx.startRenderPass(dsv_planar_flags, dsv.ReadOnlyFlags, rtvs.size(), record.argument_bytes);

        for (auto &rtv : rtvs.span()) {
          if (rtv.PixelFormat == WMTPixelFormatInvalid) {
            continue;
          }
          if (rtv.Texture->centered || single_raster)
            info.center_samples = rtv.Texture->sampleCount();
          auto &color = info.colors[rtv.RenderTargetIndex];
          color.attachment = ctx.access<PipelineStage::Pixel>(
              rtv.Texture, rtv.viewId, ResourceAccess::ReadWrite | ResourceAccess::Attachment
          );
          color.depth_plane = rtv.DepthPlane;
          color.load_action = ctx.discarded(color.attachment->allocation) ? WMTLoadActionDontCare : WMTLoadActionLoad;
          color.store_action = WMTStoreActionStore;
          info.tile_barrier_pso_key.color_formats[rtv.RenderTargetIndex] = rtv.PixelFormat;
        };

        if (dsv.Texture.ptr()) {
          if (dsv.Texture->centered || single_raster)
            info.center_samples = dsv.Texture->sampleCount();
          // TODO: ...should know more about store behavior (e.g. DiscardView)
          auto attach = [&](auto &plane) {
            plane.attachment = ctx.access<PipelineStage::Pixel>(
                dsv.Texture, dsv.viewId, ResourceAccess::Read | ResourceAccess::Attachment
            );
            plane.load_action = ctx.discarded(plane.attachment->allocation) ? WMTLoadActionDontCare : WMTLoadActionLoad;
            plane.store_action = WMTStoreActionStore;
          };
          if (dsv_planar_flags & 1)
            attach(info.depth);
          if (dsv_planar_flags & 2)
            attach(info.stencil);
        }
        if (uav_only)
          info.default_raster_sample_count = sample_count;

        info.render_target_height = render_target_height;
        info.render_target_width = render_target_width;
        info.render_target_array_length = render_target_array;
        info.tile_barrier_pso_key.raster_sample_count = sample_count;
      });
    }

    cmdbuf_state = CommandBufferState::RenderEncoderActive;
    previous_render_pipeline_state = cmdbuf_state;
    return true;
  }

  /**
  Switch to blit encoder
  */
  void
  SwitchToBlitEncoder(CommandBufferState BlitKind) {
    if (cmdbuf_state == BlitKind) {
      strip_ = nullptr;
      uploads_.reset();
      return;
    }

    /**
    Don't flush if it's a readback/upload blit pass
     */
    InvalidateCurrentPass(BlitKind != CommandBufferState::BlitEncoderActive);

    EmitST([](ArgumentEncodingContext &enc) { enc.startBlitPass(); });

    cmdbuf_state = BlitKind;
  }

  bool
  ComputePassOpen() const {
    return cmdbuf_state == CommandBufferState::ComputeEncoderActive ||
           cmdbuf_state == CommandBufferState::ComputePipelineReady;
  }

  /**
  Switch to compute encoder and set all states (expect for pipeline state)
  */
  void
  SwitchToComputeEncoder() {
    if (ComputePassOpen())
      return;
    InvalidateCurrentPass();

    // set dirty state
    state_.ShaderStages[PipelineStage::Compute].ConstantBuffers.set_dirty();
    state_.ShaderStages[PipelineStage::Compute].Samplers.set_dirty();
    state_.ShaderStages[PipelineStage::Compute].SRVs.set_dirty();
    state_.ComputeStageUAV.UAVs.set_dirty();

    auto pass = AllocateCommandData<PassRecording>();
    allocated_encoder_argbuf_size_ = &pass[0].argument_bytes;
    pass_prelude_ = &pass[0].copies;
    EmitST([pass = std::move(pass)](ArgumentEncodingContext &enc) {
      auto &record = *pass.data();
      EncodePrelude(enc, record.copies);
      enc.startComputePass(record.argument_bytes);
    });

    cmdbuf_state = CommandBufferState::ComputeEncoderActive;
  }

  // copies the context's stream output statistics into the first or second half of a query's `snapshots`
  void
  SnapshotStreamOutputStatistics(const Rc<Buffer> &snapshots, unsigned which) {
    SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
    EmitOP([=](ArgumentEncodingContext &enc) {
      auto statistics = enc.streamOutputStatistics();
      auto length = statistics->length();
      auto [src, src_offset] = enc.access(statistics, 0, length, ResourceAccess::Read);
      auto [dst, dst_offset] = enc.access(snapshots, which * length, length, ResourceAccess::Write);
      auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
      cmd.copy_length = length;
      cmd.src = src->buffer();
      cmd.src_offset = src_offset;
      cmd.dst = dst->buffer();
      cmd.dst_offset = which * length + dst_offset;
    });
  }

  // the bound geometry shader's stream output, or null
  IMTLD3D11StreamOutputLayout *
  StreamOutputLayout() {
    return state_.ShaderStages[PipelineStage::Geometry].interfaces.stream_output;
  }

  // without a geometry shader or tessellation, whether the mesh stage has to pass the vertex shader's primitives on:
  // Metal has no topologies with adjacency, whose adjacent vertices only a geometry shader sees (D3D11.3 8.15), and
  // no cull distances, which discard whole primitives (15.4.2)
  bool
  PassesPrimitivesThrough() {
    if (GetManagedShader<PipelineStage::Geometry>() || state_.ShaderStages[PipelineStage::Hull].Shader)
      return false;
    auto VS = GetManagedShader<PipelineStage::Vertex>();
    auto rs = RasterizerState();
    return is_adjacency_topology(state_.InputAssembler.Topology) || (VS && VS->reflection().CullDistances) ||
           QuadLines() || DiamondLines(rs) || BiasedTriangles(rs) || TargetIndependent();
  }

  // a pass without targets can use paired raster samples even for counts no texture format supports.
  uint32_t
  ForcedPassSamples(IMTLD3D11RasterizerState *rs) {
    return TargetIndependent() ? 1 : rs->ForcedRasterSamples();
  }
  // a change of topology or shader can change a UAV-only pass's raster sample count.
  uint32_t forced_pass_samples_ = 0;

  // a pass without targets reaches as far as its draws' viewports: Metal is given its size once all are recorded
  void
  GrowPassToViewports() {
    auto pixels = [](float edge) {
      return uint32_t(std::ceil(std::clamp<float>(edge, 1, D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)));
    };
    uint32_t width = render_pass_width_, height = render_pass_height_;
    for (unsigned i = 0; i < state_.Rasterizer.NumViewports; i++) {
      auto &viewport = state_.Rasterizer.viewports[i];
      width = std::max(width, pixels(viewport.TopLeftX + viewport.Width));
      height = std::max(height, pixels(viewport.TopLeftY + viewport.Height));
    }
    if (width == render_pass_width_ && height == render_pass_height_)
      return;
    render_pass_width_ = width;
    render_pass_height_ = height;
    EmitST([=](ArgumentEncodingContext &enc) {
      auto encoder = enc.currentRenderEncoder();
      encoder->render_target_width = width;
      encoder->render_target_height = height;
    });
  }

  // the mesh stage covers each candidate pixel once. the pixel shader then tests the forced samples (D3D11.3 3.5.6).
  uint32_t
  TargetIndependent() {
    auto rs = RasterizerState();
    uint32_t forced = rs->ForcedSampleCount();
    if (forced <= 1 || rs->Wireframe() || state_.OutputMerger.DSV || state_.OutputMerger.SampleCount > 1 ||
        !state_.ShaderStages[PipelineStage::Pixel].Shader || state_.ShaderStages[PipelineStage::Geometry].Shader ||
        state_.ShaderStages[PipelineStage::Hull].Shader)
      return 0;
    auto primitive = to_input_primitive(state_.InputAssembler.Topology);
    if (primitive != D3D_PRIMITIVE_TRIANGLE && primitive != D3D_PRIMITIVE_POINT)
      return 0;
    for (unsigned i = 0; i < state_.OutputMerger.NumRTVs && i < std::size(state_.OutputMerger.RTVs); i++)
      if (state_.OutputMerger.RTVs[i])
        return forced;
    // past the guard band Metal clips a triangle into pieces. SV_Coverage needs their combined mask.
    bool coverage = primitive == D3D_PRIMITIVE_TRIANGLE &&
                    GetManagedShader<PipelineStage::Pixel>()->reflection().PixelShader.HasCoverageInput;
    return coverage || rs->ForcedRasterSamples() != forced ? forced : 0;
  }

  // the topology's lines are quadrilaterals, which the mesh stage makes (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA)
  bool
  QuadLines() {
    auto rs = RasterizerState();
    auto primitive = to_input_primitive(state_.InputAssembler.Topology);
    return MultisampledLines(rs) && (primitive == D3D_PRIMITIVE_LINE || primitive == D3D_PRIMITIVE_LINE_ADJ);
  }
  // MultisampleEnable's quadrilateral lines, on a target of more than one sample: the rasterizer description's remarks
  // give the line flags to multisampled targets, so a single sample's lines are aliased
  bool
  MultisampledLines(IMTLD3D11RasterizerState *rs) {
    return rs->QuadrilateralLines() && std::max(state_.OutputMerger.SampleCount, rs->ForcedSampleCount()) > 1;
  }
  // whether the mesh stage gets lines or triangles: a geometry shader's emitted strips where they fit its mesh
  // (`fits`, MTL_GEOMETRY_SHADER_REFLECTION), not after a tessellator nor with stream output, or the input's
  std::pair<bool, bool>
  MeshLinesOrTriangles(bool (*fits)(const MTL_GEOMETRY_SHADER_REFLECTION &)) {
    if (auto GS = GetManagedShader<PipelineStage::Geometry>()) {
      auto &gs = GS->reflection().GeometryShader;
      if (!fits(gs) || state_.ShaderStages[PipelineStage::Hull].Shader || StreamOutputLayout())
        return {false, false};
      return {gs.OutputTopology == uint32_t(D3D_PRIMITIVE_TOPOLOGY_LINESTRIP),
              gs.OutputTopology == uint32_t(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP)};
    }
    auto primitive = to_input_primitive(state_.InputAssembler.Topology);
    return {primitive == D3D_PRIMITIVE_LINE || primitive == D3D_PRIMITIVE_LINE_ADJ,
            primitive == D3D_PRIMITIVE_TRIANGLE || primitive == D3D_PRIMITIVE_TRIANGLE_ADJ};
  }
  // aliased lines, and wireframe triangles' edges, which the mesh stage passes on by the diamond rule
  // (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's diamond_lines): Metal's own lines break their ties and interpolate otherwise
  bool
  DiamondLines(IMTLD3D11RasterizerState *rs) {
    // whose pixel shader tests the rule and writes the depth: one that forces early tests keeps Metal's lines
    auto PS = GetManagedShader<PipelineStage::Pixel>();
    if (!PS || PS->reflection().PixelShader.EarlyTests)
      return false;
    auto [lines, triangles] = MeshLinesOrTriangles([](auto &gs) { return bool(gs.DiamondFits); });
    return (lines && !MultisampledLines(rs)) || (triangles && rs->Wireframe());
  }
  // a triangle's depth bias reaches the pixel shader's z only through a depth attachment in Metal: without a depth
  // stencil view the mesh stage adds it (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's depth_bias), where the pixel shader
  // reads z
  bool
  BiasedTriangles(IMTLD3D11RasterizerState *rs) {
    auto PS = GetManagedShader<PipelineStage::Pixel>();
    if (!PS || !PS->reflection().PixelShader.PositionDepth || state_.OutputMerger.DSV || !rs->Biased() || rs->Wireframe())
      return false;
    return MeshLinesOrTriangles([](auto &gs) { return bool(gs.ConservativeFits); }).second;
  }
  // what the current pipeline's mesh stage does of the rasterizer's work. it draws quadrilateral and diamond lines as
  // triangles, which the rasterizer state then takes as lines, and reads the viewports for all but the first
  // (SM50_CONSERVATIVE_VIEWPORTS)
  struct MeshRaster {
    bool quad_lines = false;
    bool forced = false; // a target-independent rasterizer's
    bool diamond_lines = false;
    bool biased_triangles = false;
    bool operator==(const MeshRaster &) const = default;
  };
  MeshRaster mesh_raster_;
  // the rasterizer state of one is not another's, nor are the viewports bound; and where the mesh stage biases, the
  // viewports take no D24 offset (ToMetalDepthBias)
  void
  SetMeshRaster(MeshRaster next) {
    auto last = std::exchange(mesh_raster_, next);
    if (last == next)
      return;
    dirty_state.set(DirtyState::RasterizerState);
    if (last.diamond_lines != next.diamond_lines || last.biased_triangles != next.biased_triangles)
      dirty_state.set(DirtyState::Viewport);
  }
  // whether it rasterizes points or lines, and the depth bias Metal was last given: D24's constant with depth clip on
  // moves the viewports' depth range (ToMetalDepthBias)
  bool unbiased_ = false;
  MetalDepthBias depth_bias_;
  // the pipeline's pixel shader blends a target itself, reading the blend factor after the depth ranges (ShaderBlend)
  bool shader_blend_ = false;
  void
  SetShaderBlend(bool blends) {
    if ((shader_blend_ = blends))
      dirty_state.set(DirtyState::BlendFactorAndStencilRef);
  }

  // after a geometry draw: whether the draw goes on as an ordinary one, which is so for stream output without a
  // geometry shader whose stream also rasterizes, unless the mesh stage already has. the ordinary pipeline is then
  // bound for that draw only
  template <bool IndexedDraw>
  bool
  StreamOutputRasterizes() {
    auto layout = StreamOutputLayout();
    if (!layout || GetManagedShader<PipelineStage::Geometry>() || layout->RasterizedStream() != 0 ||
        PassesPrimitivesThrough())
      return false;
    so_raster_pass_ = true;
    InvalidateRenderPipeline();
    auto status = PreDraw<IndexedDraw>();
    so_raster_pass_ = false;
    InvalidateRenderPipeline();
    return status == DrawCallStatus::Ordinary;
  }
  bool so_raster_pass_ = false;

  template <PipelineStage Type>
  ManagedShader
  GetManagedShader() {
    return state_.ShaderStages[Type].managed;
  };

  uint32_t
  PixelSamplerEmulations() {
    auto &pixel = state_.ShaderStages[PipelineStage::Pixel];
    uint32_t needed = 0;
    if (pixel.managed)
      pixel.Samplers.each_bound({pixel.managed->reflection().SamplerSlotMask}, [&](const SAMPLER_B &entry) {
        needed |= entry.Sampler->sampler()->emulations;
      });
    // plain anisotropy and trilinear filtering share a pipeline. SampleBias still checks the sampler at run time.
    return needed & Shader::kPixelSamplerEmulations;
  }

  template <bool IndexedDraw>
  void
  InitializeGraphicsPipelineDesc(MTL_GRAPHICS_PIPELINE_DESC &Desc) {
    // TODO: reduce branching
    auto PS = GetManagedShader<PipelineStage::Pixel>();
    auto GS = GetManagedShader<PipelineStage::Geometry>();
    Desc.VertexShader = GetManagedShader<PipelineStage::Vertex>();
    Desc.PixelShader = PS;
    Desc.PixelSamplerEmulations = PixelSamplerEmulations();
    // FIXME: ensure valid state: hull and domain shader none or both are bound
    Desc.HullShader = GetManagedShader<PipelineStage::Hull>();
    Desc.DomainShader = GetManagedShader<PipelineStage::Domain>();
    Desc.GeometryShader = GS;
    Desc.InputLayout = state_.InputAssembler.layout;
    // stream output alone that also rasterizes draws a second time, as an ordinary pipeline
    Desc.SOLayout = so_raster_pass_ ? nullptr : StreamOutputLayout();
    const auto &targets = pass_targets_;
    Desc.NumColorAttachments = targets.colors_count;
    std::ranges::copy(targets.colors, Desc.ColorAttachmentFormats);
    Desc.BlendState = state_.OutputMerger.BlendState ? state_.OutputMerger.BlendState : default_blend_state;
    Desc.DepthStencilFormat = targets.depth_stencil;
    Desc.DepthUnorm24 = targets.unorm24 && PS && PS->reflection().PixelShader.DepthOutput;
    Desc.TopologyClass = to_metal_primitive_topology(state_.InputAssembler.Topology);
    bool ds_enabled = DepthStencilState()->IsEnabled();
    // FIXME: corner case: DSV is not bound or missing planar
    Desc.RasterizationEnabled =
        (PS || ds_enabled) && (!Desc.SOLayout || Desc.SOLayout->RasterizedStream() != D3D11_SO_NO_RASTERIZED_STREAM);
    clips_ = Desc.RasterizationEnabled;
    if (!Desc.RasterizationEnabled)
      Desc.PixelShader = nullptr; // Even rasterization is disabled, Metal still checks if VS-PS signatures match.
    // the sample mask selects output samples, which rendering with UAVs alone has none of (D3D11.3 3.5.6.4)
    bool attached = targets.depth_stencil != WMTPixelFormatInvalid ||
                    std::ranges::any_of(targets.colors, [](auto format) { return format != WMTPixelFormatInvalid; });
    Desc.SampleMask = attached ? state_.OutputMerger.SampleMask : ~0u;
    IMTLD3D11RasterizerState *rs = RasterizerState();
    // its sample lies at the pixel center, and the targets' samples with it (D3D11.3 3.5.6.2)
    Desc.SingleRasterSample = attached && rs->ForcedSampleCount() == 1;
    Desc.CenteredSamples = Desc.SingleRasterSample || targets.centered;
    // the targets' samples, or a pass without targets' (ForcedPassSamples), are pairs of D3D's (RasterSampleCount)
    uint32_t pass_samples = attached ? targets.samples : ForcedPassSamples(rs);
    Desc.PairedSamples = attached ? targets.paired : pass_samples > 1 && pass_samples < rs->ForcedSampleCount();
    // a sample is kept where either of its two is
    if (Desc.PairedSamples && Desc.SampleMask != ~0u) {
      uint32_t kept = 0;
      for (uint32_t i = 0; i < 16; i++)
        kept |= (Desc.SampleMask >> 2 * i & 3 ? 1u : 0u) << i;
      Desc.SampleMask = kept;
    }
    Desc.GSPassthrough = GS && !Desc.SOLayout ? GS->reflection().GeometryShader.GSPassThrough : ~0u;
    Desc.ForcedSamples = so_raster_pass_ || Desc.SOLayout || !Desc.PixelShader ? 0 : TargetIndependent();
    // at more than one raster sample, a pixel shader whose runs are seen tests the last pre-raster stage's clip
    // distances itself (D3D11.3 15.4.1), where Metal would cut the primitive and run a pixel on the cut once for each
    // piece; at one, a pixel's center is in one piece alone, and Metal's cut spares the pixels past it. a geometry
    // shader after tessellation still clips in Metal. a target-independent rasterizer's shader clips the forced samples
    auto last = GS && Desc.GSPassthrough == ~0u ? GS : Desc.DomainShader ? Desc.DomainShader : Desc.VertexShader;
    Desc.ClipDistances = Desc.PixelShader && !(Desc.DomainShader && GS) &&
                                 (Desc.ForcedSamples ||
                                  (std::max(pass_samples, rs->ForcedSampleCount()) > 1 &&
                                   (Desc.PixelShader->reflection().UAVSlotMask ||
                                    Desc.PixelShader->reflection().PixelShader.HasCoverageInput)))
                             ? last->reflection().ClipDistances
                             : 0;
    Desc.PassThrough =
        !so_raster_pass_ && (PassesPrimitivesThrough() || (IndexedDraw && !state_.InputAssembler.IndexBuffer));
    Desc.InputPrimitive = !GS && (Desc.SOLayout || Desc.PassThrough) ? to_input_primitive(state_.InputAssembler.Topology) : 0;
    Desc.QuadLines = !GS && Desc.PassThrough && QuadLines();
    // or a geometry shader's emitted lines and wireframe triangles, and triangles to bias, but for a target-independent
    // rasterizer's, whose conservative mesh stage leaves the bias to Metal (as D3D12's conservative pipelines)
    Desc.DiamondLines = (GS || Desc.PassThrough) && DiamondLines(rs);
    Desc.DepthBias = (GS || Desc.PassThrough) && !Desc.ForcedSamples && BiasedTriangles(rs);
    // the mesh stage clips a diamond line by its distances
    if (Desc.DiamondLines)
      Desc.ClipDistances = 0;
    SetMeshRaster(
        {.quad_lines = Desc.QuadLines,
         .forced = Desc.ForcedSamples != 0,
         .diamond_lines = Desc.DiamondLines,
         .biased_triangles = Desc.DepthBias}
    );
    // which targets the pipeline's pixel shader blends itself (ShaderBlend)
    WMTRenderPipelineBlendInfo blend{};
    for (unsigned i = 0; i < Desc.NumColorAttachments; i++)
      blend.colors[i].pixel_format = Desc.ColorAttachmentFormats[i];
    auto blends = Desc.BlendState->SetupMetalPipelineDescriptor(&blend, Desc.NumColorAttachments,
                                                                PS ? PS->reflection().PSValidRenderTargets : 0);
    SetShaderBlend(std::any_of(blends.begin(), blends.end(), [](auto &b) { return b.blend; }));
    if (unlikely(Desc.GSPassthrough == ~0u && (Desc.GeometryShader != nullptr || Desc.SOLayout || Desc.PassThrough))) {
      Desc.GSStripTopology = is_strip_topology(state_.InputAssembler.Topology);
    } else {
      Desc.GSStripTopology = false;
    }
    Desc.IndexBufferFormat = IndexFormat<IndexedDraw>();
    // a pass with no targets rasterizes the forced count, and its pipeline with it
    Desc.SampleCount = pass_samples;
  }

  // how a draw's vertices are numbered: by the bound index buffer's format, or not at all. the object stage of a
  // geometry or tessellation pipeline is built for it, so a pipeline is the current one only for draws of the same
  template <bool IndexedDraw>
  SM50_INDEX_BUFFER_FORMAT
  IndexFormat() {
    // an empty index view returns 0 for every read (D3D11.3 8.20), including counts written by the GPU
    if (IndexedDraw && !state_.InputAssembler.IndexBuffer)
      return SM50_INDEX_BUFFER_FORMAT_VIEW;
    if constexpr (IndexedDraw)
      return state_.InputAssembler.IndexBufferFormat == DXGI_FORMAT_R32_UINT ? SM50_INDEX_BUFFER_FORMAT_UINT32
                                                                             : SM50_INDEX_BUFFER_FORMAT_UINT16;
    return SM50_INDEX_BUFFER_FORMAT_NONE;
  }

  // the targets of a pass as its pipelines are made for them, the same for all of its draws
  struct PassTargets {
    std::array<WMTPixelFormat, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> colors{};
    UINT colors_count = 0;
    UINT samples = 0;
    WMTPixelFormat depth_stencil = WMTPixelFormatInvalid;
    bool unorm24 = false;  // MTL_GRAPHICS_PIPELINE_DESC::DepthUnorm24
    bool centered = false; // CenteredSamples
    bool paired = false;   // PairedSamples
    bool operator==(const PassTargets &) const = default;
  };
  // all else that a draw without a geometry shader or tessellation takes its pipeline by, and by which the mesh stage
  // has nothing to do for it (PassesPrimitivesThrough). the device keeps each of these objects for as long as it lives
  struct OrdinaryDraw {
    ManagedShader vertex;
    ManagedShader pixel;
    ManagedInputLayout layout;
    IMTLD3D11BlendState *blend;
    IMTLD3D11RasterizerState *rasterizer;
    D3D11_PRIMITIVE_TOPOLOGY topology;
    UINT sample_mask;
    bool rasterizes;
    uint32_t sampler_emulations;
    bool operator==(const OrdinaryDraw &) const = default;
  };
  PassTargets pass_targets_;

  // the render targets a pass takes: dual source blending is with "the single RenderTarget at slot 0" (D3D11.3 17.6),
  // and Metal refuses a pipeline of it that has others
  UINT
  TakenRTVs() {
    auto &om = state_.OutputMerger;
    return om.NumRTVs > 1 && om.BlendState && om.BlendState->IsDualSourceBlending() ? 1 : om.NumRTVs;
  }

  PassTargets
  BoundTargets() {
    auto &om = state_.OutputMerger;
    PassTargets targets{.colors_count = TakenRTVs(), .samples = om.SampleCount};
    auto add = [&](auto &view) {
      targets.centered |= view->texture_->centered;
      targets.paired |= view->texture_->paired;
      return view->pixelFormat();
    };
    for (unsigned i = 0; i < targets.colors_count; i++)
      if (om.RTVs[i])
        targets.colors[i] = add(om.RTVs[i]);
    if (om.DSV) {
      targets.depth_stencil = add(om.DSV);
      targets.unorm24 = DepthBiasFormatOf(DepthFormat()) == DepthBiasFormat::Unorm24;
    }
    return targets;
  }

  OrdinaryDraw
  BoundOrdinaryDraw() {
    auto pixel = GetManagedShader<PipelineStage::Pixel>();
    return {
        .vertex = GetManagedShader<PipelineStage::Vertex>(),
        .pixel = pixel,
        .layout = state_.InputAssembler.layout,
        .blend = state_.OutputMerger.BlendState ? state_.OutputMerger.BlendState : default_blend_state,
        .rasterizer = RasterizerState(),
        .topology = state_.InputAssembler.Topology,
        .sample_mask = state_.OutputMerger.SampleMask,
        .rasterizes = pixel || DepthStencilState()->IsEnabled(),
        .sampler_emulations = PixelSamplerEmulations(),
    };
  }

  // the device owns the compiled pipelines and immutable state. the context only remembers its recent lookups.
  struct OrdinaryPipeline {
    OrdinaryDraw draw;
    PassTargets targets;
    MTLCompiledGraphicsPipeline *pipeline;
    bool shader_blend;
  };
  // the draws of one hash, the newest first: a direct mapped table lets two that alternate evict each other
  using RecentDraws = std::array<std::optional<OrdinaryPipeline>, 4>;
  RecentDraws &
  Recent(const OrdinaryDraw &draw) {
    HashState state;
    state.add((size_t)draw.vertex);
    state.add((size_t)draw.pixel);
    state.add((size_t)draw.layout);
    state.add((size_t)draw.blend);
    state.add((size_t)draw.rasterizer);
    state.add(draw.topology);
    state.add(draw.sample_mask);
    state.add(draw.rasterizes);
    state.add(draw.sampler_emulations);
    return (*recent_draws_)[state % recent_draws_->size()];
  }

  struct RecentPipeline {
    size_t hash = 0;
    MTLCompiledGraphicsPipeline *pipeline = nullptr;
  };
  std::array<RecentPipeline, 64> recent_pipelines_{};
  // apart from the context: inside it, the state every draw reads would lie beyond an ARM64 load's offset
  using RecentSets = std::array<RecentDraws, 256>;
  const std::unique_ptr<RecentSets> recent_draws_ = std::make_unique<RecentSets>();

  MTLCompiledGraphicsPipeline *
  RecentGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC &desc) {
    size_t hash = std::hash<MTL_GRAPHICS_PIPELINE_DESC>{}(desc);
    auto &recent = recent_pipelines_[hash % recent_pipelines_.size()];
    if (recent.pipeline && recent.hash == hash &&
        std::equal_to<MTL_GRAPHICS_PIPELINE_DESC>{}(*recent.pipeline->description, desc))
      return recent.pipeline;
    MTLCompiledGraphicsPipeline *pipeline;
    device->CreateGraphicsPipeline(&desc, &pipeline);
    recent = {hash, pipeline};
    return pipeline;
  }

  template <bool IndexedDraw>
  DrawCallStatus
  FinalizeTessellationRenderPipeline() {
    if (cmdbuf_state == CommandBufferState::TessellationRenderPipelineReady &&
        mesh_index_format == IndexFormat<IndexedDraw>())
      return DrawCallStatus::Tessellation;
    mesh_index_format = IndexFormat<IndexedDraw>();
    auto HS = GetManagedShader<PipelineStage::Hull>();
    if (!HS) {
      return DrawCallStatus::Invalid;
    }
    if (!state_.ShaderStages[PipelineStage::Domain].Shader) {
      return DrawCallStatus::Invalid;
    }

    if (!SwitchToRenderEncoder()) {
      return DrawCallStatus::Invalid;
    }

    MTLCompiledTessellationMeshPipeline *pipeline;

    MTL_GRAPHICS_PIPELINE_DESC pipelineDesc;
    InitializeGraphicsPipelineDesc<IndexedDraw>(pipelineDesc);

    if (FAILED(device->CreateTessellationMeshPipeline(&pipelineDesc, &pipeline))) {
      return DrawCallStatus::Invalid;
    }

    EmitST([pso = std::move(pipeline)](ArgumentEncodingContext &enc) {
      auto render_encoder = enc.currentRenderEncoder();
      render_encoder->use_tessellation = 1;
      MTL_COMPILED_TESSELLATION_MESH_PIPELINE GraphicsPipeline{};
      pso->GetPipeline(&GraphicsPipeline, ShadersCount(enc, *pso->description)); // may block
      if (GraphicsPipeline.PipelineState)
        enc.encodeTessellationTemplates();
      enc.tess_num_output_control_point_element = GraphicsPipeline.NumControlPointOutputElement;
      enc.tess_threads_per_patch = GraphicsPipeline.ThreadsPerPatch;
      enc.tess_parts = GraphicsPipeline.Parts;
      render_encoder->so_count_pso = GraphicsPipeline.StreamOutputCount;
      render_encoder->so_workloads = GraphicsPipeline.SOWorkloads;
      render_encoder->so_workload_invocations = GraphicsPipeline.SOInvocations;
      // a pipeline that could not be built is no pipeline: the draws with it are left out
      auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setpso>();
      cmd.type = WMTRenderCommandSetPSO;
      cmd.pso = GraphicsPipeline.PipelineState;
      render_encoder->last_pso = GraphicsPipeline.PipelineState;
    });

    cmdbuf_state = CommandBufferState::TessellationRenderPipelineReady;

    if (previous_render_pipeline_state != CommandBufferState::TessellationRenderPipelineReady) {
      state_.OutputMerger.UAVs.set_dirty();
      state_.InputAssembler.VertexBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].ConstantBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].SRVs.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].Samplers.set_dirty();
      state_.ShaderStages[PipelineStage::Hull].ConstantBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Hull].SRVs.set_dirty();
      state_.ShaderStages[PipelineStage::Hull].Samplers.set_dirty();
      state_.ShaderStages[PipelineStage::Domain].ConstantBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Domain].SRVs.set_dirty();
      state_.ShaderStages[PipelineStage::Domain].Samplers.set_dirty();
      state_.ShaderStages[PipelineStage::Geometry].ConstantBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Geometry].SRVs.set_dirty();
      state_.ShaderStages[PipelineStage::Geometry].Samplers.set_dirty();
      previous_render_pipeline_state = CommandBufferState::TessellationRenderPipelineReady;
    }

    return DrawCallStatus::Tessellation;
  }

  template <bool IndexedDraw>
  DrawCallStatus
  FinalizeGeometryRenderPipeline() {
    if (cmdbuf_state == CommandBufferState::GeometryRenderPipelineReady &&
        mesh_index_format == IndexFormat<IndexedDraw>())
      return DrawCallStatus::Geometry;
    mesh_index_format = IndexFormat<IndexedDraw>();
    if (!SwitchToRenderEncoder()) {
      return DrawCallStatus::Invalid;
    }

    MTLCompiledGeometryPipeline *pipeline;

    MTL_GRAPHICS_PIPELINE_DESC pipelineDesc;
    InitializeGraphicsPipelineDesc<IndexedDraw>(pipelineDesc);
    device->CreateGeometryPipeline(&pipelineDesc, &pipeline);
    EmitST([pso = std::move(pipeline)](ArgumentEncodingContext &enc) {
      auto render_encoder = enc.currentRenderEncoder();
      render_encoder->use_geometry = 1;
      if (enc.pipelineStatisticsActive()) {
        auto desc = pso->description;
        render_encoder->statistics_separate_rasterization =
            desc->SOLayout && !desc->GeometryShader && desc->SOLayout->RasterizedStream() == 0 && !desc->PassThrough;
      }
      MTL_COMPILED_GRAPHICS_PIPELINE GraphicsPipeline{};
      pso->GetPipeline(&GraphicsPipeline, ShadersCount(enc, *pso->description)); // may block
      render_encoder->so_count_pso = GraphicsPipeline.StreamOutputCount;
      render_encoder->so_geometry_instances = GraphicsPipeline.GeometryInstances;
      render_encoder->geometry_mesh_instances = GraphicsPipeline.MeshInstances;
      render_encoder->geometry_mesh_invocations = GraphicsPipeline.MeshInvocations ? GraphicsPipeline.MeshInvocations : 1;
      auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setpso>();
      cmd.type = WMTRenderCommandSetPSO;
      cmd.pso = GraphicsPipeline.PipelineState;
      render_encoder->last_pso = GraphicsPipeline.PipelineState;
    });

    cmdbuf_state = CommandBufferState::GeometryRenderPipelineReady;

    if (previous_render_pipeline_state != CommandBufferState::GeometryRenderPipelineReady) {
      state_.OutputMerger.UAVs.set_dirty();
      state_.InputAssembler.VertexBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].ConstantBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].SRVs.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].Samplers.set_dirty();
      state_.ShaderStages[PipelineStage::Geometry].ConstantBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Geometry].SRVs.set_dirty();
      state_.ShaderStages[PipelineStage::Geometry].Samplers.set_dirty();
      previous_render_pipeline_state = CommandBufferState::GeometryRenderPipelineReady;
    }

    return DrawCallStatus::Geometry;
  }

  // whether a pipeline statistics query needs the pipeline's shaders to count. the pixels that pass the depth and
  // stencil tests are enough of a pixel shader's invocations (D3D11.3 20.4.7), and an occlusion count has them for
  // free where a pixel is one sample and the shader keeps each it runs for. a shader that counts writes memory, for
  // which Metal gives up hidden surface removal and early tests
  static bool
  ShadersCount(ArgumentEncodingContext &enc, const MTL_GRAPHICS_PIPELINE_DESC &desc) {
    if (!enc.pipelineStatisticsActive())
      return false;
    auto encoder = enc.currentRenderEncoder();
    encoder->visible_pixels = false;
    // draws share counters only where all of them count for the clipper, or none do
    if (std::exchange(encoder->clips, desc.RasterizationEnabled) != desc.RasterizationEnabled)
      encoder->statistics_bound = false;
    if (!desc.PixelShader || desc.GeometryShader || desc.SampleCount != 1 || desc.ForcedSamples ||
        desc.BlendState->IsAlphaToCoverage() || !(desc.SampleMask & 1) ||
        encoder->visibility_result_count >= VisibilityResultOffsetBumpState::kPixelSegments - 1)
      return true;
    auto &shader = desc.PixelShader->reflection().PixelShader;
    encoder->visible_pixels = !shader.Discards && !shader.HasCoverageOutput && !shader.DepthOutput;
    return !encoder->visible_pixels;
  }

  void
  SetOrdinaryPipeline(MTLCompiledGraphicsPipeline *pipeline) {
    EmitST([pipeline](ArgumentEncodingContext &enc) {
      if (enc.pipelineStatisticsActive())
        enc.currentRenderEncoder()->statistics_separate_rasterization = false;
      MTL_COMPILED_GRAPHICS_PIPELINE GraphicsPipeline{};
      pipeline->GetPipeline(&GraphicsPipeline, ShadersCount(enc, *pipeline->description)); // may block
      auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setpso>();
      cmd.type = WMTRenderCommandSetPSO;
      cmd.pso = GraphicsPipeline.PipelineState;
      enc.currentRenderEncoder()->last_pso = GraphicsPipeline.PipelineState;
    });

    cmdbuf_state = CommandBufferState::RenderPipelineReady;

    if (previous_render_pipeline_state != CommandBufferState::RenderPipelineReady) {
      state_.OutputMerger.UAVs.set_dirty();
      state_.InputAssembler.VertexBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].ConstantBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].SRVs.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].Samplers.set_dirty();
      previous_render_pipeline_state = CommandBufferState::RenderPipelineReady;
    }
  }

  /**
  Assume we have all things needed to build PSO
  If the current encoder is not a render encoder, switch to it.
  */
  template <bool IndexedDraw>
  DrawCallStatus
  FinalizeCurrentRenderPipeline() {
    // "The vertex shader stage must always be active for the pipeline to execute" (Graphics pipeline, Microsoft
    // Learn): a draw without one runs nothing, as when an application binds the shader it failed to create
    if (!state_.ShaderStages[PipelineStage::Vertex].Shader)
      return DrawCallStatus::Invalid;
    if (state_.ShaderStages[PipelineStage::Hull].Shader) {
      return FinalizeTessellationRenderPipeline<IndexedDraw>();
    }
    if (IndexedDraw && !state_.InputAssembler.IndexBuffer)
      return FinalizeGeometryRenderPipeline<IndexedDraw>();
    if (cmdbuf_state == CommandBufferState::RenderPipelineReady)
      return DrawCallStatus::Ordinary;
    struct Miss {
      OrdinaryDraw draw;
      RecentDraws &recent;
    };
    std::optional<Miss> miss;
    if (!state_.ShaderStages[PipelineStage::Geometry].Shader && !state_.ShaderStages[PipelineStage::Domain].Shader &&
        cmdbuf_state != CommandBufferState::GeometryRenderPipelineReady) {
      if (!SwitchToRenderEncoder())
        return DrawCallStatus::Invalid;
      auto draw = BoundOrdinaryDraw();
      clips_ = draw.rasterizes;
      auto &recent = Recent(draw);
      for (const auto &known : recent) {
        if (!known || known->draw != draw || known->targets != pass_targets_)
          continue;
        SetMeshRaster({});
        SetShaderBlend(known->shader_blend);
        SetOrdinaryPipeline(known->pipeline);
        return DrawCallStatus::Ordinary;
      }
      miss.emplace(draw, recent);
    }
    auto GS = GetManagedShader<PipelineStage::Geometry>();
    if ((StreamOutputLayout() && !so_raster_pass_) || (GS && GS->reflection().GeometryShader.GSPassThrough == ~0u) ||
        PassesPrimitivesThrough()) {
      return FinalizeGeometryRenderPipeline<IndexedDraw>();
    }

    if (!SwitchToRenderEncoder()) {
      return DrawCallStatus::Invalid;
    }

    MTL_GRAPHICS_PIPELINE_DESC pipelineDesc;
    InitializeGraphicsPipelineDesc<IndexedDraw>(pipelineDesc);

    auto pipeline = RecentGraphicsPipeline(pipelineDesc);
    if (miss) {
      auto &recent = miss->recent;
      std::shift_right(recent.begin(), recent.end(), 1);
      recent.front() = OrdinaryPipeline{miss->draw, pass_targets_, pipeline, shader_blend_};
    }
    SetOrdinaryPipeline(pipeline);
    return DrawCallStatus::Ordinary;
  }

  template <bool IndexedDraw>
  DrawCallStatus
  PreDraw(ID3D11Buffer *pArgs = nullptr) {
    PrepareShaderTextureUse(false);
    // no boundary since the last draw: this one would count in its segment
    if (OcclusionCounting() && !dirty_state.any(DirtyState::VisibilityQuery))
      SplitVisibility();
    // the depth bias Metal is given. points and lines take none (D3D11.3 15.10): those of the last stage that makes
    // primitives, a geometry shader, the tessellator or the input assembler. D24's constant with depth clip on moves
    // the viewports' depth range (ToMetalDepthBias), so a change of it sets them again, before the pass is asked for
    // room. the depth target's format, which sets the bias's unit, changes only with a new pass
    auto GS = GetManagedShader<PipelineStage::Geometry>(), HS = GetManagedShader<PipelineStage::Hull>();
    uint32_t made = GS ? GS->reflection().OutputPrimitive : 0;
    if (!made && HS)
      made = HS->reflection().OutputPrimitive;
    auto topology = to_metal_primitive_topology(state_.InputAssembler.Topology);
    bool unbiased = made ? made == D3D_PRIMITIVE_POINT || made == D3D_PRIMITIVE_LINE
                         : topology == WMTPrimitiveTopologyClassPoint || topology == WMTPrimitiveTopologyClassLine;
    if (std::exchange(unbiased_, unbiased) != unbiased)
      dirty_state.set(DirtyState::RasterizerState);
    bool in_pass = cmdbuf_state == CommandBufferState::RenderEncoderActive ||
                   cmdbuf_state == CommandBufferState::RenderPipelineReady ||
                   cmdbuf_state == CommandBufferState::TessellationRenderPipelineReady ||
                   cmdbuf_state == CommandBufferState::GeometryRenderPipelineReady;
    if (!in_pass || dirty_state.any(DirtyState::RasterizerState)) {
      auto bias = RasterizerState()->DepthBias(DepthBiasFormatOf(DepthFormat()), !unbiased);
      if (std::exchange(depth_bias_, bias).offset != bias.offset)
        dirty_state.set(DirtyState::Viewport);
    }
    if (NeedsEarlierPixels<IndexedDraw>(pArgs))
      InvalidateCurrentPass(true);
    // a draw whose scissors or viewports the pass has no room for, or whose pixels write UAVs after a pass that only
    // streamed out, starts the next pass
    const UINT rectangles = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    const bool writes = state_.OutputMerger.UAVs.any_bound();
    const UINT scissors = (dirty_state.any(DirtyState::Scissors) ? rectangles : 0) +
                          (pass_ordered_ || writes ? TileBarrierContext::kScissors : 0);
    if ((pass_extent_ == PassExtent::Pixel && writes) || (scissors && pass_scissors_ + scissors > WMT::kPassRectangles) ||
        (dirty_state.any(DirtyState::Viewport) && pass_viewports_ + rectangles > WMT::kPassRectangles))
      InvalidateCurrentPass(true);
    DrawCallStatus status;
    if (status = FinalizeCurrentRenderPipeline<IndexedDraw>(); status == DrawCallStatus::Invalid) {
      return status;
    }
    pass_ordered_ |= writes;
    if (pass_ordered_)
      pass_scissors_ += TileBarrierContext::kScissors;
    if (pass_extent_ == PassExtent::Viewports && dirty_state.any(DirtyState::Viewport))
      GrowPassToViewports();
    if (pass_prelude_) {
      if constexpr (IndexedDraw)
        if (auto index = state_.InputAssembler.IndexBuffer.ptr(); index != pass_index_buffer_)
          pass_resources_.record(pass_index_buffer_ = index, PassUse::Read);
      if (pArgs)
        pass_resources_.record(GetResourceCommon(pArgs), PassUse::Read);
      if (state_.StreamOutput.Targets.any_bound())
        for (const auto &[slot, entry] : state_.StreamOutput.Targets)
          WrittenInPass(entry.Buffer.ptr());
    }
    if (device->records_uses.load(std::memory_order_relaxed)) {
      if constexpr (IndexedDraw)
        UseWrappedResource(state_.InputAssembler.IndexBuffer.ptr(), {}, false);
      if (auto mask = state_.InputAssembler.vertex_slots) {
        for (const auto &[slot, entry] : state_.InputAssembler.VertexBuffers)
          if ((mask >> slot) & 1)
            UseWrappedResource(entry.Buffer.ptr(), {}, false);
      }
      if (!so_raster_pass_ && StreamOutputLayout())
        for (const auto &[slot, entry] : state_.StreamOutput.Targets)
          UseWrappedResource(entry.Buffer.ptr(), {}, true);
      for (const auto &rtv : state_.OutputMerger.RTVs)
        UseWrappedView(rtv.ptr(), true);
      if (auto dsv = state_.OutputMerger.DSV.ptr())
        UseWrappedView(dsv, dsv->readonlyFlags() != DepthStencilPlanarFlags(dsv->pixelFormat()));
    }
    if (dirty_state.any(DirtyState::DepthStencilState)) {
      IMTLD3D11DepthStencilState *state = DepthStencilState();
      EmitST([state, stencil_ref = state_.OutputMerger.StencilRef](ArgumentEncodingContext& enc) {
        auto encoder = enc.currentRenderEncoder();
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setdsso>();
        cmd.type = WMTRenderCommandSetDSSO;
        cmd.dsso = state->GetDepthStencilState(encoder->dsv_planar_flags, encoder->dsv_readonly_flags);
        cmd.stencil_ref = cmd.back_stencil_ref = stencil_ref;
      });
    }
    if (dirty_state.any(DirtyState::RasterizerState)) {
      IMTLD3D11RasterizerState *state = RasterizerState();
      // where the mesh stage biases (diamond lines, biased triangles), Metal is given none: its bias reaches the pixel
      // shader's z without a depth attachment too
      EmitST([state, lines = mesh_raster_.quad_lines || mesh_raster_.diamond_lines,
              clamped = mesh_raster_.diamond_lines || mesh_raster_.forced,
              bias = mesh_raster_.diamond_lines || mesh_raster_.biased_triangles
                         ? MetalDepthBias{}
                         : depth_bias_](ArgumentEncodingContext &enc) {
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setrasterizerstate>();
        cmd.type = WMTRenderCommandSetRasterizerState;
        state->SetupRasterizerState(cmd);
        cmd.depth_bias = bias.bias;
        cmd.scole_scale = bias.slope;
        cmd.depth_bias_clamp = bias.clamp;
        if (lines)
          RasterizeAsLines(cmd);
        // a diamond line's or a conservative rasterizer's mesh stage clips depth itself, and its quadrilateral's or
        // hull's depth goes past the line's ends or the polygon's
        if (clamped)
          cmd.depth_clip_mode = WMTDepthClipModeClamp;
      });
    }
    if (dirty_state.any(DirtyState::BlendFactorAndStencilRef)) {
      auto factor = state_.OutputMerger.BlendFactor;
      EmitST([r = factor[0], g = factor[1], b = factor[2], a = factor[3],
            stencil_ref = state_.OutputMerger.StencilRef](ArgumentEncodingContext &enc) {
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setblendcolor>();
        cmd.type = WMTRenderCommandSetBlendFactorAndStencilRef;
        cmd.red = r;
        cmd.green = g;
        cmd.blue = b;
        cmd.alpha = a;
        cmd.stencil_ref = cmd.back_stencil_ref = stencil_ref;
      });
    }
    IMTLD3D11RasterizerState *current_rs = RasterizerState();
    bool allow_scissor = current_rs->IsScissorEnabled();
    // a primitive names one of the viewports and scissors there may be (D3D11.3 15.8.1). a viewport that is not set
    // is of no size (15.6): nothing is drawn through it, which an empty scissor says to Metal, whatever viewport it
    // has there. with no viewport set at all, Metal has its one, which covers the pass with the range 0 to 1, and
    // takes one scissor
    const UINT set_viewports = state_.Rasterizer.NumViewports;
    const UINT viewport_count = set_viewports ? D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE : 1;
    auto viewport = [&](unsigned i) {
      return set_viewports ? state_.Rasterizer.viewports[i < set_viewports ? i : 0]
                           : D3D11_VIEWPORT{0, 0, float(render_pass_width_), float(render_pass_height_), 0, 1};
    };
    bool viewports_dirty = dirty_state.any(DirtyState::Viewport);
    ViewportTransform vp_transform{};
    if (viewports_dirty && set_viewports) {
      double offset = mesh_raster_.diamond_lines || mesh_raster_.biased_triangles ? 0 : depth_bias_.offset;
      auto viewports = AllocateCommandData<WMTViewport>(viewport_count);
      for (unsigned i = 0; i < viewport_count; i++) {
        auto v = viewport(i);
        viewports[i] = {v.TopLeftX, v.TopLeftY, v.Width, v.Height, double(v.MinDepth) + offset, double(v.MaxDepth) + offset};
      }
      vp_transform = EnlargeViewports(viewports.span(), D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION);
      pass_viewports_ += viewport_count;
      EmitST([viewports = std::move(viewports)](ArgumentEncodingContext& enc) {
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setviewports>();
        cmd.type = WMTRenderCommandSetViewports;
        cmd.viewports.set(viewports.data());
        cmd.viewport_count = viewports.size();
        enc.currentRenderEncoder()->viewports += viewports.size();
      });
    }
    static_assert(SM50_VIEWPORTS == D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
    // a pixel shader that blends itself reads the blend factor after all the viewports' ranges (SM50_SHADER_BLEND)
    if (viewports_dirty || (shader_blend_ && dirty_state.any(DirtyState::BlendFactorAndStencilRef))) {
      auto &factor = state_.OutputMerger.BlendFactor;
      auto ranges = AllocateCommandData<float>(shader_blend_ ? 2 * SM50_VIEWPORTS + std::size(factor) : 2 * viewport_count);
      for (unsigned i = 0; i < viewport_count; i++) {
        auto v = viewport(i);
        ranges[2 * i] = v.MinDepth;
        ranges[2 * i + 1] = v.MaxDepth;
      }
      if (shader_blend_)
        std::copy_n(factor, std::size(factor), ranges.data() + 2 * SM50_VIEWPORTS);
      EmitST([ranges = std::move(ranges)](ArgumentEncodingContext &enc) {
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setbytes>();
        cmd.type = WMTRenderCommandSetFragmentBytes;
        cmd.bytes.set(ranges.data());
        cmd.length = ranges.size() * sizeof(float);
        cmd.index = SM50_BINDING_INDEX_DEPTH_RANGES;
      });
    }
    if (viewports_dirty) {
      auto [scale_x, scale_y, bias_x, bias_y] = vp_transform;
      auto raster_scale = AllocateCommandData<float>(SM50_RASTER_SCALE_TRANSFORM + 3);
      raster_scale[0] = scale_x;
      for (unsigned i = 0; i < SM50_VIEWPORTS; i++) {
        auto v = viewport(i);
        raster_scale[1 + 2 * i] = v.Width;
        raster_scale[2 + 2 * i] = v.Height;
      }
      raster_scale[SM50_RASTER_SCALE_TRANSFORM] = scale_y;
      raster_scale[SM50_RASTER_SCALE_TRANSFORM + 1] = bias_x;
      raster_scale[SM50_RASTER_SCALE_TRANSFORM + 2] = bias_y;
      EmitST([raster_scale = std::move(raster_scale)](ArgumentEncodingContext &enc) {
        for (auto stage : {WMTRenderCommandSetVertexBytes, WMTRenderCommandSetMeshBytes}) {
          auto &bytes = enc.encodeRenderCommand<wmtcmd_render_setbytes>();
          bytes.type = stage;
          bytes.bytes.set(raster_scale.data());
          bytes.length = raster_scale.span().size_bytes();
          bytes.index = SM50_BINDING_INDEX_RASTER_SCALE;
        }
      });
    }
    if (dirty_state.any(DirtyState::Scissors)) {
      // Metal wants scissors within the pass
      auto render_target_width = render_pass_width_, render_target_height = render_pass_height_;
      auto scissors = AllocateCommandData<WMTScissorRect>(viewport_count);
      for (unsigned i = 0; i < viewport_count; i++) {
        if (i >= state_.Rasterizer.NumViewports || (allow_scissor && i >= state_.Rasterizer.NumScissorRects)) {
          scissors[i] = {0, 0, 0, 0};
        } else {
          // a viewport scissors to the pixels its floored extents hold (D3D11.3 15.6.1), and before feature level
          // 11_0 to the pixels whose centers it holds: Windows draws the last column of a viewport at x -0.4 there and
          // not from 11_0 (Wine's test_negative_viewports)
          auto &viewport = state_.Rasterizer.viewports[i];
          auto edge = [floored = floored_viewports_](float x) { return LONG(floored ? std::floor(x) : std::ceil(x - 0.5f)); };
          D3D11_RECT d3d_rect = allow_scissor ? state_.Rasterizer.scissor_rects[i]
                                              : D3D11_RECT{0, 0, LONG(render_target_width), LONG(render_target_height)};
          LONG left = std::clamp(std::max(d3d_rect.left, edge(viewport.TopLeftX)), (LONG)0, (LONG)render_target_width);
          LONG top = std::clamp(std::max(d3d_rect.top, edge(viewport.TopLeftY)), (LONG)0, (LONG)render_target_height);
          LONG right = std::clamp(
              std::min(d3d_rect.right, edge(viewport.TopLeftX + viewport.Width)), left, (LONG)render_target_width
          );
          LONG bottom = std::clamp(
              std::min(d3d_rect.bottom, edge(viewport.TopLeftY + viewport.Height)), top, (LONG)render_target_height
          );
          scissors[i] = {uint32_t(left), uint32_t(top), uint32_t(right - left), uint32_t(bottom - top)};
        }
      }
      pass_scissors_ += viewport_count;
      EmitST([scissors = std::move(scissors)](ArgumentEncodingContext& enc) {
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setscissorrects>();
        cmd.type = WMTRenderCommandSetScissorRects;
        cmd.scissor_rects.set(scissors.data());
        cmd.rect_count = scissors.size();
        enc.currentRenderEncoder()->scissors += scissors.size();
      });
    }
    // a target-independent rasterizer's, a diamond line's or a biased triangle's mesh stage clips, snaps, faces and
    // culls its primitives in the window of the viewport each chooses, as the rasterizer state does, and biases
    // triangles as it does (SM50_CONSERVATIVE_VIEWPORTS)
    if ((mesh_raster_.forced || mesh_raster_.diamond_lines || mesh_raster_.biased_triangles) &&
        dirty_state.any(DirtyState::Viewport, DirtyState::RasterizerState)) {
      auto data = AllocateCommandData<SM50_CONSERVATIVE_VIEWPORTS>(1);
      auto &viewports = *data.data();
      viewports = {};
      for (unsigned i = 0; i < SM50_VIEWPORTS; i++) {
        auto v = viewport(i);
        std::ranges::copy(std::array{v.TopLeftX, v.TopLeftY, v.Width, v.Height}, viewports.viewports[i]);
        viewports.depths[i][0] = v.MinDepth;
        viewports.depths[i][1] = v.MaxDepth;
      }
      wmtcmd_render_setrasterizerstate rs{};
      current_rs->SetupRasterizerState(rs);
      viewports.state[0] = rs.depth_clip_mode == WMTDepthClipModeClip;
      viewports.state[1] = rs.winding == WMTWindingCounterClockwise;
      viewports.state[2] = rs.cull_mode == WMTCullModeFront ? 1 : rs.cull_mode == WMTCullModeBack ? 2 : 0;
      // Direct3D's own bias: Metal's (DepthBias) is fitted to a depth attachment's format
      D3D11_RASTERIZER_DESC desc;
      current_rs->GetDesc(&desc);
      std::ranges::copy(
          std::array{float(desc.DepthBias), desc.SlopeScaledDepthBias, desc.DepthBiasClamp, DepthBiasUnit(DepthFormat())},
          viewports.bias
      );
      EmitST([data = std::move(data)](ArgumentEncodingContext &enc) {
        auto &bytes = enc.encodeRenderCommand<wmtcmd_render_setbytes>();
        bytes.type = WMTRenderCommandSetMeshBytes;
        bytes.bytes.set(data.data());
        bytes.length = data.span().size_bytes();
        bytes.index = SM50_BINDING_INDEX_VIEWPORTS;
      });
    }
    dirty_state.clrAll();
    // pixels last: a stage tracked after them would ask for a barrier Metal has not, from fragments back to vertices
    if (cmdbuf_state == CommandBufferState::TessellationRenderPipelineReady) {
      UploadBindings<
          PipelineKind::Tessellation, PipelineStage::Vertex, PipelineStage::Hull, PipelineStage::Domain,
          PipelineStage::Geometry, PipelineStage::Pixel>(state_.OutputMerger.UAVs);
    } else if (cmdbuf_state == CommandBufferState::GeometryRenderPipelineReady) {
      UploadBindings<PipelineKind::Geometry, PipelineStage::Vertex, PipelineStage::Geometry, PipelineStage::Pixel>(
          state_.OutputMerger.UAVs
      );
    }
    return status;
  }

  /**
  Assume we have all things needed to build PSO
  If the current encoder is not a compute encoder, switch to it.
  */
  bool
  FinalizeCurrentComputePipeline() {
    if (cmdbuf_state == CommandBufferState::ComputePipelineReady)
      return true;

    // before the pass: one without work ends the open one, and samples no timestamp at its end
    auto CS = GetManagedShader<PipelineStage::Compute>();

    if (!CS) {
      ERR("Shader not found?");
      return false;
    }

    SwitchToComputeEncoder();

    MTLCompiledComputePipeline *pipeline;
    MTL_COMPUTE_PIPELINE_DESC desc{CS};
    device->CreateComputePipeline(&desc, &pipeline);

    EmitST([pso = std::move(pipeline),
            tg_size = WMTSize{CS->reflection().ThreadgroupSize[0],
                              CS->reflection().ThreadgroupSize[1],
                              CS->reflection().ThreadgroupSize[2]}](
               ArgumentEncodingContext &enc) {
      MTL_COMPILED_COMPUTE_PIPELINE ComputePipeline;
      pso->GetPipeline(&ComputePipeline); // may block
      auto encoder = static_cast<ComputeEncoderData *>(enc.currentEncoder());
      encoder->last_pso = ComputePipeline.PipelineState;
      encoder->threadgroup_size = tg_size;
      if (!ComputePipeline.PipelineState)
        return;
      auto &cmd = enc.encodeComputeCommand<wmtcmd_compute_setpso>();
      cmd.type = WMTComputeCommandSetPSO;
      cmd.pso = ComputePipeline.PipelineState;
      cmd.threadgroup_size = tg_size;
    });

    cmdbuf_state = CommandBufferState::ComputePipelineReady;
    return true;
  }

  // a pipeline that could not be built is no pipeline: the dispatches with it are left out, as such draws are
  static bool
  LacksComputePipeline(ArgumentEncodingContext &enc) {
    return !static_cast<ComputeEncoderData *>(enc.currentEncoder())->last_pso;
  }

  bool
  PreDispatch() {
    PrepareShaderTextureUse(true);
    return FinalizeCurrentComputePipeline();
  }

  template <typename Command>
  void
  EmitDispatch(Command command) {
    UploadBindings<PipelineKind::Ordinary, PipelineStage::Compute>(
        state_.ComputeStageUAV.UAVs,
        [command = std::move(command)](ArgumentEncodingContext &enc) mutable {
          if (!LacksComputePipeline(enc))
            command(enc);
        }
    );
  }

  template <PipelineStage Stage>
  void
  RestoreEncodingContextStageState() {
    auto &stage = state_.ShaderStages[Stage];
    for (const auto &[slot, entry] : stage.Samplers)
      BindSampler<Stage>(slot, entry.Sampler);
  }

  // binds `uav` at `slot` of `Stage`'s unordered access views, or unbinds the slot for none
  template <PipelineStage Stage>
  void
  BindUAV(UINT slot, D3D11UnorderedAccessView *uav) {
    if (!uav)
      EmitST([=](ArgumentEncodingContext &enc) { enc.bindOutputBuffer<Stage>(slot, {}, 0, {}, {}); });
    else if (auto buffer = uav->buffer())
      EmitST([=, buffer = std::move(buffer), viewId = uav->viewId(), counter = uav->counter(),
              slice = uav->bufferSlice()](ArgumentEncodingContext &enc) mutable {
        enc.bindOutputBuffer<Stage>(slot, forward_rc(buffer), viewId, forward_rc(counter), slice);
      });
    else
      EmitST([=, texture = uav->texture(), viewId = uav->viewId(), w_range = uav->w_range_](ArgumentEncodingContext &enc
             ) mutable { enc.bindOutputTexture<Stage>(slot, forward_rc(texture), viewId, w_range); });
  }

  void
  RestoreEncodingContextState() {
    if (state_.InputAssembler.IndexBuffer)
      pending_index_ = state_.InputAssembler.IndexBuffer->buffer();

    for (const auto &[slot, element] : state_.StreamOutput.Targets) {
      EmitST([=, buffer = element.Buffer->buffer(),
              filled = element.Buffer->streamOutputFilled()](ArgumentEncodingContext &enc) mutable {
        enc.bindStreamOutputBuffer(slot, forward_rc(buffer), forward_rc(filled));
      });
    }

    {
      RestoreEncodingContextStageState<PipelineStage::Vertex>();
      RestoreEncodingContextStageState<PipelineStage::Pixel>();
      RestoreEncodingContextStageState<PipelineStage::Geometry>();
      RestoreEncodingContextStageState<PipelineStage::Hull>();
      RestoreEncodingContextStageState<PipelineStage::Domain>();
      RestoreEncodingContextStageState<PipelineStage::Compute>();
    }

    for (const auto &[slot, entry] : state_.OutputMerger.UAVs) {
      auto pUAV = entry.View.ptr();
      BindUAV<PipelineStage::Pixel>(slot, pUAV);
    }
    for (const auto &[slot, entry] : state_.ComputeStageUAV.UAVs) {
      auto pUAV = entry.View.ptr();
      BindUAV<PipelineStage::Compute>(slot, pUAV);
    }
  }

  void ResetEncodingContextState() {
    pending_index_ = nullptr;
    InvalidateCurrentPass(true);
    // TODO: optimize by clearing only bound resource
    EmitST([](ArgumentEncodingContext& enc) {
      enc.clearState();
    });
  }

  void ResetD3D11ContextState() {
    state_ = {};
  }

protected:
  MTLD3D11Device *device;
  CommandBufferState cmdbuf_state = CommandBufferState::Idle;
  CommandBufferState previous_render_pipeline_state = CommandBufferState::Idle;
  // the index format the current geometry or tessellation pipeline was built for (IndexFormat)
  SM50_INDEX_BUFFER_FORMAT mesh_index_format = SM50_INDEX_BUFFER_FORMAT_NONE;
  ContextInternalState &ctx_state;
  ContextInternalState::device_mutex_t &mutex;

  IMTLD3D11RasterizerState *default_rasterizer_state;
  IMTLD3D11DepthStencilState *default_depth_stencil_state;

  // the states a draw takes: the ones set, or the defaults where none is
  IMTLD3D11RasterizerState *
  RasterizerState() {
    return state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
  }
  IMTLD3D11DepthStencilState *
  DepthStencilState() {
    return state_.OutputMerger.DepthStencilState ? state_.OutputMerger.DepthStencilState : default_depth_stencil_state;
  }
  DXGI_FORMAT
  DepthFormat() {
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
    if (state_.OutputMerger.DSV)
      state_.OutputMerger.DSV->GetDesc(&dsv);
    return dsv.Format;
  }
  IMTLD3D11BlendState *default_blend_state;

public:
  enum class DirtyState {
    DepthStencilState,
    RasterizerState,
    BlendFactorAndStencilRef,
    Viewport,
    Scissors,
    VisibilityQuery,
  };

  Flags<DirtyState> dirty_state = 0;

#pragma endregion

protected:
  D3D11ContextState state_;
  D3D11UserDefinedAnnotation annotation_;
  MTLD3D11ContextExt<ContextInternalState> ext_;
  uint64_t max_object_threadgroups_;
  uint64_t mesh_bytes_per_draw_;
  // whether a viewport's corners are floored for its scissor, as from feature level 11_0 (PreDraw)
  bool floored_viewports_;

public:
  MTLD3D11DeviceContextImplBase(MTLD3D11Device *pDevice, ContextInternalState &ctx_state, ContextInternalState::device_mutex_t &mutex) :
      MTLD3D11DeviceChild(pDevice),
      device(pDevice),
      ctx_state(ctx_state),
      mutex(mutex),
      state_(),
      annotation_(this),
      ext_(this) {
    default_rasterizer_state = pDevice->GetDefaultRasterizerState();
    pDevice->CreateBlendState1(&kDefaultBlendDesc, (ID3D11BlendState1 **)&default_blend_state);
    pDevice->CreateDepthStencilState(
        &kDefaultDepthStencilDesc, (ID3D11DepthStencilState **)&default_depth_stencil_state
    );
    /* we don't need the extra reference as they are always valid */
    default_blend_state->Release();
    default_depth_stencil_state->Release();

    max_object_threadgroups_ = m_parent->GetMullionDevice().maxObjectThreadgroups();
    mesh_bytes_per_draw_ = MeshBytesPerDraw(m_parent->GetMullionDevice().device());
    floored_viewports_ = pDevice->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0;
  }
};

template <typename ContextInternalState> class MTLD3D11ContextExt : public IMTLD3D11ContextExt2 {
  struct CachedTemporalScaler {
    TemporalScaler::Inputs inputs;
    uint32_t pass_width, pass_height;
    Rc<TemporalScaler::Preparation> pending;
    Rc<Texture> mv_downscaled;
  };

public:
  MTLD3D11ContextExt(MTLD3D11DeviceContextImplBase<ContextInternalState> *context) : ctx_(context){};

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    return ctx_->QueryInterface(riid, ppvObject);
  }

  ULONG STDMETHODCALLTYPE AddRef() final { return ctx_->AddRef(); }

  ULONG STDMETHODCALLTYPE Release() final { return ctx_->Release(); }

  char *STDMETHODCALLTYPE
  AcquireStream(ID3D11Buffer *buffer, StreamAccess access) final {
    std::lock_guard lock(ctx_->mutex);
    UINT length, bind;
    auto dynamic = GetDynamicBuffer(buffer, &length, &bind);
    if (!dynamic || !(bind & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)))
      return nullptr;
    if (access == StreamAccess::Current)
      return static_cast<char *>(dynamic->immediateMappedMemory());

    // a partial write outside NOOVERWRITE needs the previous bytes, even if the rename rotates the allocation.
    Rc<BufferAllocation> previous;
    auto slot = dynamic->immediateSuballocation();
    if (access == StreamAccess::Preserve)
      previous = dynamic->immediateName();
    auto [allocation, sub] = ctx_->DiscardBuffer(GetResourceCommon(buffer), dynamic, bind);
    auto mapped = static_cast<char *>(allocation->mappedMemory(sub));
    if (previous)
      memcpy(mapped, previous->mappedMemory(slot), length);
    return mapped;
  }

  void STDMETHODCALLTYPE TemporalUpscale(const MTL_TEMPORAL_UPSCALE_D3D11_DESC *pDesc) final try {
    if (!pDesc || !pDesc->Color || !pDesc->Output || !pDesc->Depth || !pDesc->MotionVector)
      return;
    std::lock_guard lock(ctx_->mutex);
    Rc<Texture> input, output, depth, motion_vector, exposure;
    if (!(input = static_cast<D3D11ResourceCommon *>(pDesc->Color)->texture()))
      return;
    if (!(output = static_cast<D3D11ResourceCommon *>(pDesc->Output)->texture()))
      return;
    if (!(depth = static_cast<D3D11ResourceCommon *>(pDesc->Depth)->texture()))
      return;
    if (!(motion_vector = static_cast<D3D11ResourceCommon *>(pDesc->MotionVector)->texture()))
      return;
    if (pDesc->ExposureTexture && !(exposure = static_cast<D3D11ResourceCommon *>(pDesc->ExposureTexture)->texture()))
      return;

    auto motion_pixel = motion_vector->pixelFormat();
    WMTPixelFormat motion_vector_format = MotionVectorFormat(motion_pixel);
    // DLSS reads motion vectors through their format ("DLSS uses formatted reads so should handle most input buffer
    // formats", DLSS Programming Guide 3.3): those in one MetalFX does not take, which a shader reads as floats, are
    // read so by the pass below, as Direct3D 12's upscale reads them
    bool formatted = motion_vector_format == WMTPixelFormatInvalid && !IsIntegerFormat(motion_pixel) &&
                     !DepthStencilPlanarFlags(motion_pixel);
    if (motion_vector_format == WMTPixelFormatInvalid && !formatted) {
      ERR("TemporalUpscale: motion vectors of format ", motion_pixel, " are not supported");
      return;
    }
    // the pass writes the scaler's motion vectors as 32-bit floats in pixels: at the input resolution from those at the
    // output's, or as many as it reads where they are at the input's already
    bool motion_pass = pDesc->MotionVectorInDisplayRes || formatted;
    WMTPixelFormat scaler_motion_format = motion_pass ? WMTPixelFormatRG32Float : motion_vector_format;
    uint32_t pass_width = !motion_pass ? 0 : pDesc->MotionVectorInDisplayRes ? input->width() : motion_vector->width(),
             pass_height = !motion_pass ? 0 : pDesc->MotionVectorInDisplayRes ? input->height() : motion_vector->height();

    // made before the textures' use, which moves a texture the view casts (Texture::deferFormatView)
    auto view_format = formatted ? motion_pixel : motion_vector_format;
    if (!ctx_->device->PrepareFormatView(motion_vector.ptr(), view_format)) {
      ERR("TemporalUpscale: out of memory for a motion vector view of ", view_format);
      return;
    }
    auto mv_view = motion_vector->createView(
        {.format = view_format,
         .type = WMTTextureType2D,
         .firstMiplevel = 0,
         .miplevelCount = 1,
         .firstArraySlice = 0,
         .arraySize = 1});

    TemporalScaler::Inputs inputs{
        input->pixelFormat(), output->pixelFormat(), depth->pixelFormat(), scaler_motion_format,
        input->width(), input->height(), output->width(), output->height(),
        bool(pDesc->AutoExposure), bool(pDesc->MotionVectorJittered)
    };
    auto &cache = scaler_cache_;
    auto found = std::find_if(cache.begin(), cache.end(), [&](const auto &entry) {
      return entry.inputs == inputs && entry.pass_width == pass_width && entry.pass_height == pass_height;
    });
    // a deferred list can run in a different order or more than once. only its caller knows when to reset history.
    bool resumed = ctx_->immediate && found != cache.end() && found != cache.begin();
    if (found == cache.end() || found->pending->failed()) {
      auto device = ctx_->device->GetMTLDevice();
      Rc<Texture> mv_downscaled;
      if (motion_pass) {
        WMTTextureInfo tex_info{};
        tex_info.width = pass_width;
        tex_info.height = pass_height;
        tex_info.depth = tex_info.array_length = tex_info.mipmap_level_count = tex_info.sample_count = 1;
        tex_info.pixel_format = scaler_motion_format;
        tex_info.type = WMTTextureType2D;
        tex_info.usage = WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
        mv_downscaled = new Texture(tex_info, device);
        auto allocation = mv_downscaled->allocate(TextureAllocationFlag::GpuPrivate);
        if (!allocation->texture()) {
          ERR("TemporalUpscale: no texture for motion vectors at ", pass_width, "x", pass_height);
          return;
        }
        mv_downscaled->rename(std::move(allocation));
      }
      if (!support_)
        support_ = device.temporalScalerSupport();
      if (found == cache.end() && cache.size() == TemporalScaler::kKept + 1) {
        // queued and deferred commands keep their own references. bound the number of workers as well as the cache.
        auto idle = std::find_if(cache.rbegin(), cache.rend(), [](const auto &entry) {
          return entry.pending->status() != E_PENDING;
        });
        if (idle == cache.rend()) {
          cache.back().pending->wait();
          found = cache.end() - 1;
        } else {
          found = idle.base() - 1;
        }
      }
      Rc<TemporalScaler::Preparation> made = new TemporalScaler::Preparation(device, inputs.describe(*support_), false);
      if (found == cache.end())
        found = cache.emplace(found);
      *found = {inputs, pass_width, pass_height, std::move(made), std::move(mv_downscaled)};
    }
    if (found != cache.begin())
      std::rotate(cache.begin(), found, found + 1);

    ctx_->PrepareTextureUse({input, output, depth, motion_vector, exposure});
    ctx_->InvalidateCurrentPass();
    ctx_->UseWrappedSubresource(pDesc->Color, 0, false);
    ctx_->UseWrappedSubresource(pDesc->Output, 0, true);
    ctx_->UseWrappedSubresource(pDesc->Depth, 0, false);
    ctx_->UseWrappedSubresource(pDesc->MotionVector, 0, false);
    if (pDesc->ExposureTexture)
      ctx_->UseWrappedSubresource(pDesc->ExposureTexture, 0, false);
    // a content size of 0 is the color's (MTL_TEMPORAL_UPSCALE_D3D11_DESC), as Direct3D 12's upscale takes it
    uint32_t content_width = pDesc->InputContentWidth ? pDesc->InputContentWidth : input->width();
    uint32_t content_height = pDesc->InputContentHeight ? pDesc->InputContentHeight : input->height();
    ctx_->EmitOP([input = std::move(input), output = std::move(output),
                  depth = std::move(depth),
                  motion_vector = std::move(motion_vector),
                  exposure = std::move(exposure), pending = cache.front().pending,
                  props =
                      WMTFXTemporalScalerProps{
                          content_width,
                          content_height,
                          resumed || bool(pDesc->InReset),
                          (bool)pDesc->DepthReversed,
                          pDesc->MotionVectorScaleX,
                          pDesc->MotionVectorScaleY,
                          pDesc->JitterOffsetX,
                          pDesc->JitterOffsetY,
                          pDesc->PreExposure,
                      },
#ifdef MULLION_DEBUG
                  display = bool(pDesc->MotionVectorInDisplayRes),
#endif
                  mv_view, mv_downscaled = cache.front().mv_downscaled
                ](ArgumentEncodingContext &enc) mutable {
      Rc<TemporalScaler> scaler;
      if (auto hr = pending->resolve(scaler); FAILED(hr)) {
        ERR("TemporalUpscale: cannot create MetalFX scaler, HRESULT ", hr);
        return;
      }
#ifdef MULLION_DEBUG
      auto &scaler_info = enc.frame.last_scaler_info;
      scaler_info.type = ScalerType::Temporal;
      scaler_info.auto_exposure = exposure == nullptr;
      scaler_info.input_width = props.input_content_width;
      scaler_info.input_height = props.input_content_height;
      scaler_info.output_width = output->width();
      scaler_info.output_height = output->height();

      scaler_info.motion_vector_highres = display;
#endif

      if (mv_downscaled) {
        enc.mv_scale_cmd.dispatch(
            motion_vector, mv_view, mv_downscaled, mv_downscaled->fullView, props.motion_vector_scale_x, props.motion_vector_scale_y
        );
        WMTFXTemporalScalerProps new_props = props;
        new_props.motion_vector_scale_x = 1.0;
        new_props.motion_vector_scale_y = 1.0;
        enc.upscaleTemporal(input, output, depth, mv_downscaled, mv_downscaled->fullView, exposure, scaler, new_props);
      } else {
        enc.upscaleTemporal(input, output, depth, motion_vector, mv_view, exposure, scaler, props);
      }
    });
  } catch (const std::exception &error) {
    ERR("TemporalUpscale: ", error.what());
  }

  void STDMETHODCALLTYPE BeginUAVOverlap() final {
    ctx_->EmitOP([](ArgumentEncodingContext &enc) {
      enc.setIntrapassBarrierControl(kIntrapassControlBitIgnoreUAVWaW);
    });
  }

  void STDMETHODCALLTYPE EndUAVOverlap() final {
    ctx_->EmitOP([](ArgumentEncodingContext &enc) {
      enc.setIntrapassBarrierControl(0);
    });
  }

  virtual HRESULT STDMETHODCALLTYPE
  CheckFeatureSupport(MTL_FEATURE Feature, void *pFeatureSupportData, UINT FeatureSupportDataSize) final {
    if (!pFeatureSupportData)
      return E_INVALIDARG;
    switch (Feature) {
    case MTL_FEATURE_METALFX_TEMPORAL_SCALER: {
      if (FeatureSupportDataSize != sizeof(BOOL))
        return E_INVALIDARG;
      *reinterpret_cast<BOOL *>(pFeatureSupportData) = ctx_->device->GetMTLDevice().supportsFXTemporalScaler();
      return S_OK;
    }
    case MTL_FEATURE_METALFX_TEMPORAL_SCALES: {
      if (FeatureSupportDataSize != sizeof(MTL_FEATURE_METALFX_TEMPORAL_SCALES_DATA))
        return E_INVALIDARG;
      auto support = ctx_->device->GetMTLDevice().temporalScalerSupport();
      *reinterpret_cast<MTL_FEATURE_METALFX_TEMPORAL_SCALES_DATA *>(pFeatureSupportData) = {
          support.input_content_min_scale, support.input_content_max_scale
      };
      return S_OK;
    }
    }
    return E_INVALIDARG;
  };

private:

  MTLD3D11DeviceContextImplBase<ContextInternalState> *ctx_;
  std::vector<CachedTemporalScaler> scaler_cache_;
  std::optional<WMTFXTemporalScalerSupport> support_;
};

struct used_dynamic_buffer {
  Rc<DynamicBuffer> buffer;
  Rc<BufferAllocation> allocation;
  uint32_t suballocation;
};

struct used_dynamic_lineartexture {
  Rc<DynamicLinearTexture> texture;
  Rc<TextureAllocation> allocation;
};

class MTLD3D11CommandList : public ManagedDeviceChild<ID3D11CommandList> {
public:
  MTLD3D11CommandList(MTLD3D11Device *pDevice, MTLD3D11CommandListPoolBase *pPool, UINT context_flag) :
      ManagedDeviceChild(pDevice),
      context_flag(context_flag),
      cmdlist_pool(pPool),
      staging_allocator(pDevice->GetMTLDevice()) {};

  ~MTLD3D11CommandList() {
    Reset();
  }

  void Recycle() final {
    Reset();
    cmdlist_pool->RecycleCommandList(this);
  }

  void
  Reset() {
    auto current_seq_id = m_parent->GetMullionDevice().queue().CurrentSeqId();

    while (!used_dynamic_buffers.empty()) {
      auto &buffer = used_dynamic_buffers.back();
      buffer.buffer->recycle(current_seq_id, std::move(buffer.allocation));
      used_dynamic_buffers.pop_back();
    }
    while (!used_dynamic_lineartextures.empty()) {
      auto &texture = used_dynamic_lineartextures.back();
      texture.texture->recycle(current_seq_id, std::move(texture.allocation));
      used_dynamic_lineartextures.pop_back();
    }
    buffer_names.clear();
    texture_names.clear();
    issued_visibility_query.clear();
    regions.clear();
    regions.emplace_back();
    staging_allocator.free_blocks(~0uLL);
    cpu_command_allocator.free_blocks(~0uLL);

    promote_flush = false;
  };

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) || riid == __uuidof(ID3D11CommandList)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D11CommandList), riid)) {
      WARN("D3D11CommandList: Unknown interface query ", str::format(riid));
    }
    return E_NOINTERFACE;
  }

  UINT
  STDMETHODCALLTYPE
  GetContextFlags() override {
    return context_flag;
  };

#pragma region DeferredContext-related

  UploadSlice
  AllocateStagingBuffer(size_t size, size_t alignment) {
    auto [block, offset] = staging_allocator.allocate(1, 0, size, alignment);
    return block.slice(offset);
  }

  void *
  allocate_cpu_heap(size_t size, size_t alignment) {
    return cpu_command_allocator.allocate(size, alignment, [] { return std::pair{1u, 0u}; });
  }

  template <CommandWithContext<ArgumentEncodingContext> Cmd>
  void
  emitcc(Cmd &&fn) {
    regions.back().list.record(*this, std::forward<Cmd>(fn));
  }

#pragma endregion

#pragma region ImmediateContext-related

  void Execute(ArgumentEncodingContext& ctx, size_t region) {
    regions[region].list.execute(ctx);
  };

#pragma endregion

  bool promote_flush = false;

  // a nested list owns and publishes its own names. only a later discard may replace them here.
  std::unordered_map<DynamicBuffer *, std::optional<size_t>> buffer_names;
  std::unordered_map<DynamicLinearTexture *, std::optional<size_t>> texture_names;
  std::vector<used_dynamic_buffer> used_dynamic_buffers;
  std::vector<used_dynamic_lineartexture> used_dynamic_lineartextures;
  // private references: a list queued on the immediate context does not keep the device alive
  std::vector<std::pair<Com<MTLD3D11OcclusionQuery, false>, bool>> issued_visibility_query;

  // a list is regions of one predication each: the immediate context decides each as it executes the list, so a
  // predicate may get its data from the regions before
  struct Region {
    CommandList<ArgumentEncodingContext> list;
    std::vector<Rc<Texture>> textures;
    std::vector<Rc<StagingResource>> read_staging_resources;
    std::vector<Rc<StagingResource>> written_staging_resources;
    std::vector<std::tuple<Com<D3D11ResourceCommon, false>, ResourceSubsetState, bool>> wrapped_uses;
    D3D11_QUERY_DATA_PIPELINE_STATISTICS pipeline_counts{};
    // a query boundary after this region's draws, including when its predicate skips them
    Com<MTLD3D11OcclusionQuery, false> pipeline_query;
    bool begins_pipeline_query = false;
    uint32_t visibility_query_count = 0;
    Com<MTLD3D11Query, false> predicate;
    BOOL value = FALSE;
    // a list that a deferred context executed here (it has no commands of its own then)
    Com<ID3D11CommandList> nested;
    std::vector<Com<MTLD3D11TimestampQuery>> issued_timestamp_query;
    // copies and draws before this boundary share the same completion signal
    std::vector<Com<MTLD3D11EventQuery, false>> ended_events;
  };
  std::deque<Region> regions = std::deque<Region>(1);

private:
  UINT context_flag;
  MTLD3D11CommandListPoolBase *cmdlist_pool;

  RingBumpState<StagingBufferBlockAllocator, kStagingBlockSizeForDeferredContext, mullion::null_mutex> staging_allocator;
  HostCommandHeap<kStagingBlockSizeForDeferredContext> cpu_command_allocator;

};

} // namespace mullion
