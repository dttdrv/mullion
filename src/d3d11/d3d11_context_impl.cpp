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
#include <deque>
#include <span>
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
#include "util_env.hpp"
#include "d3d11_query.hpp"
#include "mullion_buffer.hpp"
#include "mullion_context.hpp"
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

/* MULLION_ASYNC_PSO=1: don't block command encoding on pipelines that are still
 * compiling in the thread pool; skip the affected draws instead (they show
 * up a frame or two later). Avoids frame-time spikes on first use. Ported from DXMT owfix patch 01. */
static inline bool AsyncPipelinesEnabled() {
  static const bool enabled = env::getEnvVar("MULLION_ASYNC_PSO") == "1";
  return enabled;
}

template<typename Object> Rc<Object> forward_rc(Rc<Object>& obj);

inline bool
to_metal_primitive_type(D3D11_PRIMITIVE_TOPOLOGY topo, WMTPrimitiveType& primitive, uint32_t& control_point_num) {
  control_point_num = 0;
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    primitive = WMTPrimitiveTypePoint;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    primitive = WMTPrimitiveTypeLine;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    primitive = WMTPrimitiveTypeLineStrip;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    primitive = WMTPrimitiveTypeTriangle;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    primitive = WMTPrimitiveTypeTriangleStrip;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    // geometry
    primitive = WMTPrimitiveTypePoint;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_5_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_6_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_7_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_8_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_9_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_10_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_11_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_12_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_13_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_14_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_15_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_16_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_17_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_18_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_19_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_20_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_21_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_22_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_23_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_24_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_25_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_26_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_27_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_28_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_29_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_30_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_31_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST:
    primitive = WMTPrimitiveTypePoint;
    control_point_num = topo - 32;
    break;
  default:
    return false;
  }
  return true;
}

inline std::pair<uint32_t, uint32_t> get_primitive_vertex_count(WMTPrimitiveType topology) {
  switch (topology) {
  case WMTPrimitiveTypePoint: return get_primitive_vertex_count(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  case WMTPrimitiveTypeLine: return get_primitive_vertex_count(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
  case WMTPrimitiveTypeLineStrip: return get_primitive_vertex_count(D3D_PRIMITIVE_TOPOLOGY_LINESTRIP);
  case WMTPrimitiveTypeTriangle: return get_primitive_vertex_count(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  case WMTPrimitiveTypeTriangleStrip: return get_primitive_vertex_count(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  }
  __builtin_unreachable();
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
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    break;
  case D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_5_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_6_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_7_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_8_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_9_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_10_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_11_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_12_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_13_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_14_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_15_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_16_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_17_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_18_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_19_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_20_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_21_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_22_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_23_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_24_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_25_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_26_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_27_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_28_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_29_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_30_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_31_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST:
    break;
  case D3D_PRIMITIVE_TOPOLOGY_UNDEFINED:
    D3D11_ASSERT(0 && "Invalid topology");
  }
  return WMTPrimitiveTopologyClassUnspecified;
}

inline bool
is_adjacency_topology(D3D11_PRIMITIVE_TOPOLOGY topo) {
  return topo >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ && topo <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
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
    if (topo >= D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST && topo <= D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)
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
    if (SrcFormat.PixelFormat == WMTPixelFormatInvalid)
      return;
    if (DstFormat.PixelFormat == WMTPixelFormatInvalid)
      return;

    switch (Dst_.Dimension) {
    default: {
      return;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
      D3D11_TEXTURE1D_DESC &dst_desc = Dst_.Texture1DDesc;

      Dst.Format = dst_desc.Format;
      Dst.MipLevel = DstSubresource % dst_desc.MipLevels;
      Dst.ArraySlice = DstSubresource / dst_desc.MipLevels;
      Dst.Width = std::max(1u, dst_desc.Width >> Dst.MipLevel);
      Dst.Height = 1;
      Dst.Depth = 1;
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
      D3D11_TEXTURE2D_DESC1 &dst_desc = Dst_.Texture2DDesc;

      Dst.Format = dst_desc.Format;
      Dst.MipLevel = DstSubresource % dst_desc.MipLevels;
      Dst.ArraySlice = DstSubresource / dst_desc.MipLevels;
      Dst.Width = std::max(1u, dst_desc.Width >> Dst.MipLevel);
      Dst.Height = std::max(1u, dst_desc.Height >> Dst.MipLevel);
      Dst.Depth = 1;
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
      D3D11_TEXTURE3D_DESC1 &dst_desc = Dst_.Texture3DDesc;

      Dst.Format = dst_desc.Format;
      Dst.MipLevel = DstSubresource;
      Dst.ArraySlice = 0;
      Dst.Width = std::max(1u, dst_desc.Width >> Dst.MipLevel);
      Dst.Height = std::max(1u, dst_desc.Height >> Dst.MipLevel);
      Dst.Depth = std::max(1u, dst_desc.Depth >> Dst.MipLevel);
      break;
    }
    }

    switch (Src_.Dimension) {
    default: {
      return;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
      D3D11_TEXTURE1D_DESC &src_desc = Src_.Texture1DDesc;

      Src.Format = src_desc.Format;
      Src.MipLevel = SrcSubresource % src_desc.MipLevels;
      Src.ArraySlice = SrcSubresource / src_desc.MipLevels;
      Src.Width = std::max(1u, src_desc.Width >> Src.MipLevel);
      Src.Height = 1;
      Src.Depth = 1;
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
      D3D11_TEXTURE2D_DESC1 &src_desc = Src_.Texture2DDesc;

      Src.Format = src_desc.Format;
      Src.MipLevel = SrcSubresource % src_desc.MipLevels;
      Src.ArraySlice = SrcSubresource / src_desc.MipLevels;
      Src.Width = std::max(1u, src_desc.Width >> Src.MipLevel);
      Src.Height = std::max(1u, src_desc.Height >> Src.MipLevel);
      Src.Depth = 1;
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
      D3D11_TEXTURE3D_DESC1 &src_desc = Src_.Texture3DDesc;

      Src.Format = src_desc.Format;
      Src.MipLevel = SrcSubresource;
      Src.ArraySlice = 0;
      Src.Width = std::max(1u, src_desc.Width >> Src.MipLevel);
      Src.Height = std::max(1u, src_desc.Height >> Src.MipLevel);
      Src.Depth = std::max(1u, src_desc.Depth >> Src.MipLevel);
      break;
    }
    }

    D3D11_BOX SrcBox;

    if (pSrcBox) {
      if (pSrcBox->left >= pSrcBox->right)
        return;
      if (pSrcBox->top >= pSrcBox->bottom)
        return;
      if (pSrcBox->front >= pSrcBox->back)
        return;
      SrcBox = *pSrcBox;
    } else {
      SrcBox = {0, 0, 0, Src.Width, Src.Height, Src.Depth};
    }

    // Discard, if source box does't overlap with source size at all
    if (SrcBox.left >= Src.Width)
      return;
    if (SrcBox.top >= Src.Height)
      return;
    if (SrcBox.front >= Src.Depth)
      return;

    // Discard, if dest origin is not even within dest
    if (DstX >= Dst.Width)
      return;
    if (DstY >= Dst.Height)
      return;
    if (DstZ >= Dst.Depth)
      return;

    // Clip source box, if it's larger than source size
    // It is useful for copying between BC textures
    // since Metal takes virtual size
    // while D3D11 requires block size aligned (typically 4x)
    SrcBox.right = std::min(SrcBox.right, Src.Width);
    SrcBox.bottom = std::min(SrcBox.bottom, Src.Height);
    SrcBox.back = std::min(SrcBox.back, Src.Depth);

    if ((DstFormat.Flag & MTL_DXGI_FORMAT_BC) == (SrcFormat.Flag & MTL_DXGI_FORMAT_BC)) {
      // Discard, if the copy overflow
      if ((DstX + SrcBox.right - SrcBox.left) > Dst.Width)
        return;
      if ((DstY + SrcBox.bottom - SrcBox.top) > Dst.Height)
        return;
      if ((DstZ + SrcBox.back - SrcBox.front) > Dst.Depth)
        return;
    }

    DstOrigin = {DstX, DstY, DstZ};
    SrcOrigin = {SrcBox.left, SrcBox.top, SrcBox.front};
    SrcSize = {SrcBox.right - SrcBox.left, SrcBox.bottom - SrcBox.top, SrcBox.back - SrcBox.front};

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

  TextureUpdateCommand(BlitObject &Dst_, UINT DstSubresource, const D3D11_BOX *pDstBox) :
      pDst(Dst_.pResource),
      DstSubresource(DstSubresource),
      DstFormat(Dst_.FormatDescription) {

    if (DstFormat.PixelFormat == WMTPixelFormatInvalid || DstFormat.BytesPerTexel == 0)
      return;

    switch (Dst_.Dimension) {
    default: {
      return;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
      D3D11_TEXTURE1D_DESC &dst_desc = Dst_.Texture1DDesc;

      if (DstSubresource >= dst_desc.MipLevels * dst_desc.ArraySize)
        return;

      Dst.Format = dst_desc.Format;
      Dst.MipLevel = DstSubresource % dst_desc.MipLevels;
      Dst.ArraySlice = DstSubresource / dst_desc.MipLevels;
      Dst.Width = std::max(1u, dst_desc.Width >> Dst.MipLevel);
      Dst.Height = 1;
      Dst.Depth = 1;
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
      D3D11_TEXTURE2D_DESC1 dst_desc = Dst_.Texture2DDesc;

      if (DstSubresource >= dst_desc.MipLevels * dst_desc.ArraySize)
        return;

      Dst.Format = dst_desc.Format;
      Dst.MipLevel = DstSubresource % dst_desc.MipLevels;
      Dst.ArraySlice = DstSubresource / dst_desc.MipLevels;
      Dst.Width = std::max(1u, dst_desc.Width >> Dst.MipLevel);
      Dst.Height = std::max(1u, dst_desc.Height >> Dst.MipLevel);
      Dst.Depth = 1;
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
      D3D11_TEXTURE3D_DESC1 dst_desc = Dst_.Texture3DDesc;

      if (DstSubresource >= dst_desc.MipLevels)
        return;

      Dst.Format = dst_desc.Format;
      Dst.MipLevel = DstSubresource;
      Dst.ArraySlice = 0;
      Dst.Width = std::max(1u, dst_desc.Width >> Dst.MipLevel);
      Dst.Height = std::max(1u, dst_desc.Height >> Dst.MipLevel);
      Dst.Depth = std::max(1u, dst_desc.Depth >> Dst.MipLevel);
      break;
    }
    }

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
public:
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

    if (riid == __uuidof(IMTLD3D11ContextExt) || riid == __uuidof(IMTLD3D11ContextExt1)) {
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
    if (auto expected = com_cast<IMTLMinLODClampable>(pResource)) {
      std::lock_guard<mutex_t> lock(mutex);
      expected->SetMinLOD(MinLOD);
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
    if (auto expected = com_cast<IMTLMinLODClampable>(pResource)) {
      return expected->GetMinLOD();
    }
    return 0.0f;
  }

#pragma region Resource Manipulation

  HRESULT
  STDMETHODCALLTYPE
  Map(ID3D11Resource *pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags,
      D3D11_MAPPED_SUBRESOURCE *pMappedResource) final {
    std::lock_guard<mutex_t> lock(mutex);
    if (unlikely(!pResource))
      return E_INVALIDARG;
    // a failed Map leaves the pitches as they were and only the pointer null, as Windows does (Wine's
    // test_resource_map and test_deferred_context_map); every Map that succeeds writes all three
    if (pMappedResource)
      pMappedResource->pData = nullptr;
    else if (!GetResourceCommon(pResource)->wrapped_resource || !GetTexture(pResource))
      return E_INVALIDARG;
    if (!GetResourceCommon(pResource)->CanMap(Subresource, MapType, MapFlags, GetType()))
      return E_INVALIDARG;
    return MapResource(pResource, Subresource, MapType, MapFlags, pMappedResource);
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
        if (is_raw) {
          auto [buffer_alloc, offset] = enc.access(buffer, slice.byteOffset, slice.byteLength, ResourceAccess::Write);
          enc.emulated_cmd.ClearBufferUint(buffer_alloc->buffer(), slice.byteOffset + offset, slice.byteLength >> 2, value);
        } else {
          if (format == DXGI_FORMAT_UNKNOWN) {
            auto [buffer_alloc, offset] = enc.access(buffer, slice.byteOffset, slice.byteLength, ResourceAccess::Write);
            enc.emulated_cmd.ClearBufferUint(buffer_alloc->buffer(), slice.byteOffset + offset, slice.byteLength >> 2, value);
          } else {
            auto [view, first] = enc.accessView(buffer, viewId, ResourceAccess::Write, slice.firstElement);
            enc.emulated_cmd.ClearTextureBufferUint(
                view.texture, first, slice.elementCount, ClearUAV<ArgumentEncodingContext>::clearColor(value, typed)
            );
          }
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
          WMT::Texture handle = enc.access(texture, viewId, ResourceAccess::Write).texture;
          switch (desc.ViewDimension) {
          default:
            break;
          case D3D11_UAV_DIMENSION_TEXTURE1D:
          case D3D11_UAV_DIMENSION_TEXTURE2D:
            enc.emulated_cmd.ClearTexture2DFloat(handle, values);
            break;
          case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
          case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
            enc.emulated_cmd.ClearTexture2DArrayFloat(handle, values);
            break;
          case D3D11_UAV_DIMENSION_TEXTURE3D:
            enc.emulated_cmd.ClearTexture3DFloat(handle, values, desc.Texture3D.FirstWSlice, desc.Texture3D.WSize);
            break;
          }
          return;
        }
        if (uint_format == WMTPixelFormatInvalid) {
          WARN("ClearUnorderedAccessViewUint: unhandled format ", view_format);
          return;
        }
        auto clear_value = ClearUAV<ArgumentEncodingContext>::clearColor(value, view_format);
        auto viewChecked = texture->checkViewUseFormat(viewId, uint_format);
        WMT::Texture texture_handle = enc.access(texture, viewChecked, ResourceAccess::Write).texture;
        switch (desc.ViewDimension) {
        default:
          break;
        case D3D11_UAV_DIMENSION_TEXTURE1D:
        case D3D11_UAV_DIMENSION_TEXTURE2D:
          enc.emulated_cmd.ClearTexture2DUint(texture_handle, clear_value);
          break;
        case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
        case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
          enc.emulated_cmd.ClearTexture2DArrayUint(texture_handle, clear_value);
          break;
        case D3D11_UAV_DIMENSION_TEXTURE3D:
          enc.emulated_cmd.ClearTexture3DUint(texture_handle, clear_value, desc.Texture3D.FirstWSlice, desc.Texture3D.WSize);
          break;
        }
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
        if (is_raw) {
          auto [buffer_alloc, offset] = enc.access(buffer, slice.byteOffset, slice.byteLength, ResourceAccess::Write);
          enc.emulated_cmd.ClearBufferFloat(buffer_alloc->buffer(), slice.byteOffset + offset, slice.byteLength >> 2, value);
        } else {
          if (format == DXGI_FORMAT_UNKNOWN) {
            auto [buffer_alloc, offset] = enc.access(buffer, slice.byteOffset, slice.byteLength, ResourceAccess::Write);
            enc.emulated_cmd.ClearBufferFloat(buffer_alloc->buffer(), slice.byteOffset + offset, slice.byteLength >> 2, value);
          } else {
            auto [view, first] = enc.accessView(buffer, viewId, ResourceAccess::Write, slice.firstElement);
            enc.emulated_cmd.ClearTextureBufferFloat(view.texture, first, slice.elementCount, value);
          }
        }
      });
    else
      EmitOP([=, texture = pUAV->texture(), viewId = pUAV->viewId(),
            value = std::array<float, 4>({Values[0], Values[1], Values[2], Values[3]})](ArgumentEncodingContext &enc) {
        WMT::Texture texture_handle = enc.access(texture, viewId, ResourceAccess::Write).texture;
        switch (desc.ViewDimension) {
        default:
          break;
        case D3D11_UAV_DIMENSION_TEXTURE1D:
        case D3D11_UAV_DIMENSION_TEXTURE2D:
          enc.emulated_cmd.ClearTexture2DFloat(texture_handle, value);
          break;
        case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
        case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
          enc.emulated_cmd.ClearTexture2DArrayFloat(texture_handle, value);
          break;
        case D3D11_UAV_DIMENSION_TEXTURE3D:
          enc.emulated_cmd.ClearTexture3DFloat(texture_handle, value, desc.Texture3D.FirstWSlice, desc.Texture3D.WSize);
          break;
        }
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

    while (auto expected = com_cast<ID3D11RenderTargetView>(pView)) {
      auto rtv = static_cast<D3D11RenderTargetView *>(expected.ptr());
      // d3d11 spec: ClearView doesn’t support 3D textures.
      if (rtv->texture()->textureType(rtv->viewId()) == WMTTextureType3D)
        return;
      // check if rtv is fully cleared (which can be potentially optimized as a LoadActionClear)
      while (NumRects <= 1) {
        if (pRect) {
          if (pRect[0].top != 0 || pRect[0].left != 0)
            break;
          if (pRect[0].bottom < 0 || pRect[0].right < 0)
            break;
          if (uint32_t(pRect[0].right) != rtv->description().Width)
            break;
          if (uint32_t(pRect[0].bottom) != rtv->description().Height)
            break;
        }
        return ClearRenderTargetView(rtv, Color);
      }
      color = RenderTargetColor(rtv->pixelFormat(), Color);
      InvalidateCurrentPass(true);
      UseWrappedView(rtv, true);
      EmitST([texture = rtv->texture(), view = rtv->viewId(),
              plane = rtv->description().DepthPlane](ArgumentEncodingContext &enc) {
        if (texture->render_buffer)
          enc.copyBufferRenderTarget(texture, true);
        enc.clear_rt_cmd.begin(texture, view, plane);
      });
      for (unsigned i = 0; i < NumRects; i++) {
        auto rect = pRect[i];
        auto rect_offset_x = std::max<int64_t>(rect.left, 0);
        auto rect_offset_y = std::max<int64_t>(rect.top, 0);
        auto rect_width = std::min<int64_t>(rect.right, rtv->description().Width) - rect_offset_x;
        auto rect_height = std::min<int64_t>(rect.bottom, rtv->description().Height) - rect_offset_y;
        if (rect_height <= 0 || rect_width <= 0)
          continue;
        EmitOP([=, array_length = rtv->description().RenderTargetArrayLength](ArgumentEncodingContext &enc) {
          enc.clear_rt_cmd.clear(rect_offset_x, rect_offset_y, rect_width, rect_height, array_length, color);
        });
      }
      EmitST([](ArgumentEncodingContext &enc) { 
        enc.clear_rt_cmd.end();
      });
      return;
    }

    while (auto expected = com_cast<ID3D11DepthStencilView>(pView)) {
      auto dsv = static_cast<D3D11DepthStencilView *>(expected.ptr());
      // d3d11 spec: ClearView doesn’t support 3D textures.
      if (dsv->texture()->textureType(dsv->viewId()) == WMTTextureType3D)
        return;
      // check if rtv is fully cleared (which can be potentially optimized as a LoadActionClear)
      while (NumRects <= 1) {
        if (pRect) {
          if (pRect[0].top != 0 || pRect[0].left != 0)
            break;
          if (pRect[0].bottom < 0 || pRect[0].right < 0)
            break;
          if (uint32_t(pRect[0].right) != dsv->description().Width)
            break;
          if (uint32_t(pRect[0].bottom) != dsv->description().Height)
            break;
        }
        return ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, color[0], 0);
      }
      InvalidateCurrentPass(true);
      UseWrappedView(dsv, true);
      EmitST([texture = dsv->texture(), view = dsv->viewId()](ArgumentEncodingContext &enc) {
        enc.clear_rt_cmd.begin(texture, view, 0, D3D11_CLEAR_DEPTH);
      });
      for (unsigned i = 0; i < NumRects; i++) {
        auto rect = pRect[i];
        auto rect_offset_x = std::max<int64_t>(rect.left, 0);
        auto rect_offset_y = std::max<int64_t>(rect.top, 0);
        auto rect_width = std::min<int64_t>(rect.right, dsv->description().Width) - rect_offset_x;
        auto rect_height = std::min<int64_t>(rect.bottom, dsv->description().Height) - rect_offset_y;
        if (rect_height <= 0 || rect_width <= 0)
          continue;
        EmitOP([=, depth = color[0]](ArgumentEncodingContext &enc) {
          enc.clear_rt_cmd.clear(rect_offset_x, rect_offset_y, rect_width, rect_height, depth, 0);
        });
      }
      EmitST([](ArgumentEncodingContext &enc) { 
        enc.clear_rt_cmd.end();
      });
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
      if (!NumRects) {
        EmitOP([=](ArgumentEncodingContext &enc) {
          enc.clear_uav_cmd.clear(first_element, 0, width * element_stride, height);
        });
      }
      for (unsigned i = 0; i < NumRects; i++) {
        auto rect = pRect[i];
        auto rect_offset_x = std::max<int64_t>(rect.left, 0);
        auto rect_offset_y = std::max<int64_t>(rect.top, 0);
        auto rect_width = std::min<int64_t>(rect.right, width) - rect_offset_x;
        auto rect_height = std::min<int64_t>(rect.bottom, height) - rect_offset_y;
        if (rect_height <= 0 || rect_width <= 0)
          continue;
        EmitOP([=](ArgumentEncodingContext &enc) {
          enc.clear_uav_cmd.clear(
              first_element + rect_offset_x * element_stride, rect_offset_y, rect_width * element_stride, rect_height
          );
        });
      }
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
    InvalidateCurrentPass();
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

    switch (Dst.Dimension) {
    case D3D11_RESOURCE_DIMENSION_UNKNOWN:
      break;
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
      if (Src.Dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
        return;
      CopyBuffer((ID3D11Buffer *)pDstResource, 0, 0, 0, 0, (ID3D11Buffer *)pSrcResource, 0, nullptr);
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
      D3D11_TEXTURE1D_DESC desc;
      ((ID3D11Texture1D *)pSrcResource)->GetDesc(&desc);
      for (auto sub : EnumerateSubresources(desc)) {
        CopyTexture(TextureCopyCommand(Dst, sub.SubresourceId, 0, 0, 0, Src, sub.SubresourceId, nullptr));
      }
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
      D3D11_TEXTURE2D_DESC1 desc;
      ((ID3D11Texture2D1 *)pSrcResource)->GetDesc1(&desc);
      for (auto sub : EnumerateSubresources(desc)) {
        CopyTexture(TextureCopyCommand(Dst, sub.SubresourceId, 0, 0, 0, Src, sub.SubresourceId, nullptr));
      }
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
      D3D11_TEXTURE3D_DESC1 desc;
      ((ID3D11Texture3D1 *)pSrcResource)->GetDesc1(&desc);
      for (auto sub : EnumerateSubresources(desc)) {
        CopyTexture(TextureCopyCommand(Dst, sub.SubresourceId, 0, 0, 0, Src, sub.SubresourceId, nullptr));
      }
      break;
    }
    }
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
      if (auto staging_dst = GetStagingResource(pDstBuffer, 0)) {
        SwitchToBlitEncoder(CommandBufferState::ReadbackBlitEncoderActive);
        UseCopyDestination(staging_dst);
        EmitOP([=, dst_ = std::move(staging_dst), counter = uav->counter(),
                uav_buffer = uav->buffer()](ArgumentEncodingContext &enc) {
          auto [dst_buffer, dst_offset] = enc.access(dst_->buffer(), DstAlignedByteOffset, 4, ResourceAccess::Write);
          auto [counter_buffer, counter_offset] = enc.access(counter, uav_buffer);
          auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
          cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
          cmd.copy_length = 4;
          cmd.src = counter_buffer->buffer();
          cmd.src_offset = counter_offset;
          cmd.dst = dst_buffer->buffer();
          cmd.dst_offset = DstAlignedByteOffset + dst_offset;
        });
      } else if (auto dst_bind = GetResourceCommon(pDstBuffer)) {
        SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
        UseWrappedResource(dst_bind, {}, true);
        EmitOP([=, dst = dst_bind->buffer(), counter = uav->counter(),
                uav_buffer = uav->buffer()](ArgumentEncodingContext &enc) {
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
        if (pDstBox->right <= pDstBox->left) {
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
      UINT buffer_len = 0;
      UINT unused_bind_flag = 0;
      if (auto dynamic = GetDynamicBuffer(pDstResource, &buffer_len, &unused_bind_flag)) {
        // renamed or written in order with the commands: nothing on it goes before the open render pass after this
        WrittenInPass(GetResourceCommon(pDstResource));
        D3D11_MAPPED_SUBRESOURCE mapped;
        if ((CopyFlags & D3D11_COPY_DISCARD) || (copy_len == buffer_len && copy_offset == 0)) {
          MapResource(pDstResource, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
          auto [allocation, sub] = GetDynamicBufferAllocation(dynamic);
          allocation->updateContents(copy_offset, pSrcData, copy_len, sub);
          return;
        }
        if (CopyFlags & D3D11_COPY_NO_OVERWRITE) {
          MapResource(pDstResource, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped);
          auto [allocation, sub] = GetDynamicBufferAllocation(dynamic);
          allocation->updateContents(copy_offset, pSrcData, copy_len, sub);
          return;
        }
      }
      Rc<Buffer> dst;
      if (auto bindable = GetResourceCommon(pDstResource))
        dst = bindable->buffer();
      if (dst) {
        auto [staging_buffer, offset] = AllocateStagingBuffer(copy_len, 16);
        staging_buffer.updateContents(offset, pSrcData, copy_len);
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
        if (hoisted)
          AddPrelude(hoisted, std::move(upload_op));
        else
          EmitOP(std::move(upload_op));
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

  // MULLION_D3D11_DISCARDS (on unless 0, read once): DiscardResource and DiscardView store and load nothing of the
  // textures they discard whole (ArgumentEncodingContext::discardTexture); a buffer's discard does nothing, as before
  static bool
  DiscardsTextures() {
    static const bool discards = env::getEnvVar("MULLION_D3D11_DISCARDS") != "0";
    return discards;
  }

  void
  DiscardTexture(Rc<Texture> texture) {
    if (!DiscardsTextures())
      return;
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
    if (unlikely(!VertexCount))
      return;
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    WMTPrimitiveType Primitive;
    uint32_t ControlPointCount;
    if(!to_metal_primitive_type(state_.InputAssembler.Topology, Primitive, ControlPointCount))
      return;
    DrawCallStatus status = PreDraw<false>();
    if (status == DrawCallStatus::Invalid)
      return;
    CountDraw(VertexCount, 1);
    if (status == DrawCallStatus::Geometry) {
      GeometryDraw(VertexCount, 1, StartVertexLocation, 0);
      if (!StreamOutputRasterizes<false>())
        return;
    }
    if (status == DrawCallStatus::Tessellation) {
      return TessellationDraw(ControlPointCount, VertexCount, 1, StartVertexLocation, 0);
    }
    EmitOP([Primitive, StartVertexLocation, VertexCount](ArgumentEncodingContext& enc) {
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(VertexCount, 1, get_primitive_vertex_count(Primitive));
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      if (enc.currentRenderEncoder()->pso_pending) return;
      auto &cmd = enc.encodeRenderCommand<wmtcmd_render_draw>();
      cmd.type = WMTRenderCommandDraw;
      cmd.primitive_type = Primitive;
      cmd.vertex_start = StartVertexLocation;
      cmd.vertex_count = VertexCount;
      cmd.base_instance = 0;
      cmd.instance_count = 1;
    });
  }

  void
  STDMETHODCALLTYPE
  DrawIndexed(UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation) override {
    if (unlikely(!IndexCount))
      return;
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    WMTPrimitiveType Primitive;
    uint32_t ControlPointCount;
    if(!to_metal_primitive_type(state_.InputAssembler.Topology, Primitive, ControlPointCount))
      return;
    DrawCallStatus status = PreDraw<true>();
    if (status == DrawCallStatus::Invalid)
      return;
    CountDraw(IndexCount, 1);
    if (status == DrawCallStatus::Geometry) {
      GeometryDrawIndexed(IndexCount, StartIndexLocation, BaseVertexLocation, 1, 0);
      if (!StreamOutputRasterizes<true>())
        return;
    }
    if (status == DrawCallStatus::Tessellation) {
      return TessellationDrawIndexed(ControlPointCount, IndexCount, StartIndexLocation, BaseVertexLocation, 1, 0);
    };
    auto IndexType =
        state_.InputAssembler.IndexBufferFormat == DXGI_FORMAT_R32_UINT ? WMTIndexTypeUInt32 : WMTIndexTypeUInt16;
    auto IndexBufferOffset =
        state_.InputAssembler.IndexBufferOffset +
        StartIndexLocation * (state_.InputAssembler.IndexBufferFormat == DXGI_FORMAT_R32_UINT ? 4 : 2);
    EmitOP([IndexType, IndexBufferOffset, Primitive, IndexCount, BaseVertexLocation](ArgumentEncodingContext &enc) {
      auto [index_buffer, index_sub_offset] = enc.currentIndexBuffer();
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(IndexCount, 1, get_primitive_vertex_count(Primitive),
                                    IndexType == WMTIndexTypeUInt32 ? sizeof(uint32_t) : sizeof(uint16_t),
                                    IndexBufferOffset + index_sub_offset);
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      if (enc.currentRenderEncoder()->pso_pending) return;
      auto &cmd = enc.encodeRenderCommand<wmtcmd_render_draw_indexed>();
      cmd.type = WMTRenderCommandDrawIndexed;
      cmd.primitive_type = Primitive;
      cmd.index_count = IndexCount;
      cmd.index_type = IndexType;
      cmd.index_buffer = index_buffer;
      cmd.index_buffer_offset = IndexBufferOffset + index_sub_offset;
      cmd.base_vertex = BaseVertexLocation;
      cmd.base_instance = 0;
      cmd.instance_count = 1;
    });
  }

  void
  STDMETHODCALLTYPE
  DrawInstanced(UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation)
      override {
    if (unlikely(!VertexCountPerInstance || !InstanceCount))
      return;
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    WMTPrimitiveType Primitive;
    uint32_t ControlPointCount;
    if (!to_metal_primitive_type(state_.InputAssembler.Topology, Primitive, ControlPointCount))
      return;
    DrawCallStatus status = PreDraw<false>();
    if (status == DrawCallStatus::Invalid)
      return;
    CountDraw(VertexCountPerInstance, InstanceCount);
    if (status == DrawCallStatus::Geometry) {
      GeometryDraw(VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
      if (!StreamOutputRasterizes<false>())
        return;
    }
    if (status == DrawCallStatus::Tessellation) {
      return TessellationDraw(
          ControlPointCount, VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation
      );
    }
    EmitOP([Primitive, StartVertexLocation, VertexCountPerInstance, InstanceCount,
          StartInstanceLocation](ArgumentEncodingContext &enc) {
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(VertexCountPerInstance, InstanceCount, get_primitive_vertex_count(Primitive));
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      if (enc.currentRenderEncoder()->pso_pending) return;
      auto &cmd = enc.encodeRenderCommand<wmtcmd_render_draw>();
      cmd.type = WMTRenderCommandDraw;
      cmd.primitive_type = Primitive;
      cmd.vertex_start = StartVertexLocation;
      cmd.vertex_count = VertexCountPerInstance;
      cmd.instance_count = InstanceCount;
      cmd.base_instance = StartInstanceLocation;
    });
  }

  void
  STDMETHODCALLTYPE
  DrawIndexedInstanced(
      UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation,
      UINT StartInstanceLocation
  ) override {
    if (unlikely(!IndexCountPerInstance || !InstanceCount))
      return;
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    WMTPrimitiveType Primitive;
    uint32_t ControlPointCount;
    if(!to_metal_primitive_type(state_.InputAssembler.Topology, Primitive, ControlPointCount))
      return;
    DrawCallStatus status = PreDraw<true>();
    if (status == DrawCallStatus::Invalid)
      return;
    CountDraw(IndexCountPerInstance, InstanceCount);
    if (status == DrawCallStatus::Geometry) {
      GeometryDrawIndexed(
          IndexCountPerInstance, StartIndexLocation, BaseVertexLocation, InstanceCount, StartInstanceLocation
      );
      if (!StreamOutputRasterizes<true>())
        return;
    }
    if (status == DrawCallStatus::Tessellation) {
      return TessellationDrawIndexed(
          ControlPointCount, IndexCountPerInstance, StartIndexLocation, BaseVertexLocation, InstanceCount,
          StartInstanceLocation
      );
    }
    auto IndexType =
        state_.InputAssembler.IndexBufferFormat == DXGI_FORMAT_R32_UINT ? WMTIndexTypeUInt32 : WMTIndexTypeUInt16;
    auto IndexBufferOffset =
        state_.InputAssembler.IndexBufferOffset +
        StartIndexLocation * (state_.InputAssembler.IndexBufferFormat == DXGI_FORMAT_R32_UINT ? 4 : 2);
    EmitOP([IndexType, IndexBufferOffset, Primitive, InstanceCount, BaseVertexLocation, StartInstanceLocation,
          IndexCountPerInstance](ArgumentEncodingContext &enc) {
      auto [index_buffer, index_sub_offset] = enc.currentIndexBuffer();
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(IndexCountPerInstance, InstanceCount, get_primitive_vertex_count(Primitive),
                                    IndexType == WMTIndexTypeUInt32 ? sizeof(uint32_t) : sizeof(uint16_t),
                                    IndexBufferOffset + index_sub_offset);
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      if (enc.currentRenderEncoder()->pso_pending) return;
      auto &cmd = enc.encodeRenderCommand<wmtcmd_render_draw_indexed>();
      cmd.type = WMTRenderCommandDrawIndexed;
      cmd.primitive_type = Primitive;
      cmd.index_count = IndexCountPerInstance;
      cmd.index_type = IndexType;
      cmd.index_buffer = index_buffer;
      cmd.index_buffer_offset = IndexBufferOffset + index_sub_offset;
      cmd.base_vertex = BaseVertexLocation;
      cmd.base_instance = StartInstanceLocation;
      cmd.instance_count = InstanceCount;
    });
  }

  void
  TessellationDraw(
      UINT NumControlPoint, UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation,
      UINT StartInstanceLocation
  ) {
    auto draw_arguments_offset = PreAllocateArgumentBuffer(sizeof(MULLION_DRAW_ARGUMENTS), 32);
    auto max_object_threadgroups = max_object_threadgroups_;
    EmitOP([=](ArgumentEncodingContext &enc) {
      MULLION_DRAW_ARGUMENTS *draw_argument = enc.getMappedArgumentBuffer<MULLION_DRAW_ARGUMENTS>(draw_arguments_offset);
      draw_argument->StartVertex = StartVertexLocation;
      draw_argument->VertexCount = VertexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstance = StartInstanceLocation;

      auto PatchCountPerInstance = VertexCountPerInstance / NumControlPoint;
      if (!PatchCountPerInstance)
        return;
      auto PatchPerGroup = 32 / (enc.tess_threads_per_patch ? enc.tess_threads_per_patch : 32); // 0 while PSO compiling (async)
      auto ThreadsPerPatch = enc.tess_threads_per_patch;
      auto PatchPerObjectInstance = (PatchCountPerInstance - 1) / PatchPerGroup + 1;

      if (uint64_t(PatchPerObjectInstance) * InstanceCount * enc.tess_parts > max_object_threadgroups) {
        WARN(
            "Omitted mesh draw (TS) because of too many object threadgroups (", PatchPerObjectInstance, "x",
            InstanceCount, ")"
        );
        return;
      }

      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(VertexCountPerInstance, InstanceCount, std::pair{NumControlPoint, NumControlPoint});
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      enc.encodeTessellationTemplates();
      auto draw = [&] {
        if (enc.currentRenderEncoder()->pso_pending) return;
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_tessellation_mesh_draw>();
        cmd.type = WMTRenderCommandMullionTessellationMeshDraw;
        cmd.draw_arguments_offset = enc.getFinalArgumentBufferOffset(draw_arguments_offset);
        cmd.instance_count = InstanceCount;
        cmd.threads_per_patch = ThreadsPerPatch;
        cmd.patch_per_group = PatchPerGroup;
        cmd.patch_per_mesh_instance = PatchPerObjectInstance;
        cmd.parts = enc.tess_parts;
      };
      TessellationStreamOutput(enc, PatchPerObjectInstance, InstanceCount, draw);
    });
  }

  auto
  MeshIndexBuffer() {
    const auto format = IndexFormat<true>();
    auto IndexBufferOffset = state_.InputAssembler.IndexBufferOffset;
    auto index_view_offset =
        format == SM50_INDEX_BUFFER_FORMAT_VIEW
            ? PreAllocateArgumentBuffer(sizeof(D3D12_INDEX_BUFFER_VIEW), alignof(D3D12_INDEX_BUFFER_VIEW))
            : 0;
    return [=](ArgumentEncodingContext &enc) -> std::tuple<WMT::Buffer, uint64_t, uint32_t> {
      if (format == SM50_INDEX_BUFFER_FORMAT_VIEW) {
        *enc.getMappedArgumentBuffer<D3D12_INDEX_BUFFER_VIEW>(index_view_offset) = {0, 0, DXGI_FORMAT_R16_UINT};
        return {enc.getFinalArgumentBuffer(), enc.getFinalArgumentBufferOffset(index_view_offset), 0};
      }
      auto [buffer, offset] = enc.currentIndexBuffer();
      return {buffer, IndexBufferOffset + offset,
              format == SM50_INDEX_BUFFER_FORMAT_UINT32 ? sizeof(uint32_t) : sizeof(uint16_t)};
    };
  }

  void
  TessellationDrawIndexed(
      UINT NumControlPoint, UINT IndexCountPerInstance, UINT StartIndexLocation, INT BaseVertexLocation,
      UINT InstanceCount, UINT BaseInstance
  ) {
    auto IndexBuffer = MeshIndexBuffer();
    auto draw_arguments_offset = PreAllocateArgumentBuffer(sizeof(MULLION_DRAW_INDEXED_ARGUMENTS), 32);
    auto max_object_threadgroups = max_object_threadgroups_;
    EmitOP([=](ArgumentEncodingContext &enc) {
      MULLION_DRAW_INDEXED_ARGUMENTS *draw_argument = enc.getMappedArgumentBuffer<MULLION_DRAW_INDEXED_ARGUMENTS>(draw_arguments_offset);
      draw_argument->BaseVertex = BaseVertexLocation;
      draw_argument->IndexCount = IndexCountPerInstance;
      draw_argument->StartIndex = StartIndexLocation;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstance = BaseInstance;

      auto PatchCountPerInstance = IndexCountPerInstance / NumControlPoint;
      if (!PatchCountPerInstance)
        return;
      auto PatchPerGroup = 32 / (enc.tess_threads_per_patch ? enc.tess_threads_per_patch : 32); // 0 while PSO compiling (async)
      auto ThreadsPerPatch = enc.tess_threads_per_patch;
      auto PatchPerObjectInstance = (PatchCountPerInstance - 1) / PatchPerGroup + 1;

      if (uint64_t(PatchPerObjectInstance) * InstanceCount * enc.tess_parts > max_object_threadgroups) {
        WARN(
            "Omitted mesh draw (TS) because of too many object threadgroups (", PatchPerObjectInstance, "x",
            InstanceCount, ")"
        );
        return;
      }

      auto [index_buffer, index_buffer_offset, index_stride] = IndexBuffer(enc);
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(IndexCountPerInstance, InstanceCount, std::pair{NumControlPoint, NumControlPoint},
                                    index_stride, index_buffer_offset, StartIndexLocation);
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      enc.encodeTessellationTemplates();
      auto draw = [&] {
        if (enc.currentRenderEncoder()->pso_pending) return;
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_tessellation_mesh_draw_indexed>();
        cmd.type = WMTRenderCommandMullionTessellationMeshDrawIndexed;
        cmd.draw_arguments_offset = enc.getFinalArgumentBufferOffset(draw_arguments_offset);
        cmd.instance_count = InstanceCount;
        cmd.threads_per_patch = ThreadsPerPatch;
        cmd.patch_per_group = PatchPerGroup;
        cmd.patch_per_mesh_instance = PatchPerObjectInstance;
        cmd.parts = enc.tess_parts;
        cmd.index_buffer = index_buffer;
        cmd.index_buffer_offset = index_buffer_offset;
      };
      TessellationStreamOutput(enc, PatchPerObjectInstance, InstanceCount, draw);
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

  void
  GeometryDraw(
      UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation,
      UINT StartInstanceLocation
  ) {
    auto draw_arguments_offset = PreAllocateArgumentBuffer(sizeof(MULLION_DRAW_ARGUMENTS), 32);
    auto max_object_threadgroups = max_object_threadgroups_;
    auto mesh_budget = mesh_bytes_per_draw_;
    auto vertex_registers = GetManagedShader<PipelineStage::Vertex>()->reflection().NumOutputElement;
    EmitOP([=, topo = state_.InputAssembler.Topology](ArgumentEncodingContext &enc) {
      MULLION_DRAW_ARGUMENTS *draw_argument = enc.getMappedArgumentBuffer<MULLION_DRAW_ARGUMENTS>(draw_arguments_offset);
      draw_argument->StartVertex = StartVertexLocation;
      draw_argument->VertexCount = VertexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstance = StartInstanceLocation;

      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topo, vertex_registers);
      // not one primitive fits an object threadgroup's payload
      if (!vertex_increment_per_wrap)
        return;
      auto warp_count = (VertexCountPerInstance - 1) / vertex_increment_per_wrap + 1;

      auto parts = geometry_draw_parts(
          warp_count, InstanceCount,
          get_gs_max_object_threadgroups(
              topo, vertex_registers, enc.currentRenderEncoder()->geometry_mesh_instances, max_object_threadgroups,
              mesh_budget, enc.currentRenderEncoder()->geometry_mesh_invocations
          )
      );
      if (!parts)
        return;

      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(VertexCountPerInstance, InstanceCount, get_primitive_vertex_count(topo));
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      auto draw = [&] {
        if (enc.currentRenderEncoder()->pso_pending) return;
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_geometry_draw>();
        cmd.type = WMTRenderCommandMullionGeometryDraw;
        cmd.draw_arguments_offset = enc.getFinalArgumentBufferOffset(draw_arguments_offset);
        cmd.instance_count = InstanceCount;
        cmd.warp_count = warp_count;
        cmd.vertex_per_warp = vertex_per_warp;
        cmd.max_object_threadgroups = *parts;
        // a geometry shader invocation a thread
        cmd.mesh_threads = enc.currentRenderEncoder()->geometry_mesh_invocations;
      };
      auto encoder = enc.currentRenderEncoder();
      if (encoder->so_count_pso)
        enc.encodeStreamOutputDraw(warp_count, InstanceCount, vertex_per_warp * encoder->so_geometry_instances, draw);
      else
        draw();
    });
  }

  void
  GeometryDrawIndexed(
      UINT IndexCountPerInstance, UINT StartIndexLocation, INT BaseVertexLocation,
      UINT InstanceCount, UINT BaseInstance
  ) {
    auto IndexBuffer = MeshIndexBuffer();
    auto draw_arguments_offset = PreAllocateArgumentBuffer(sizeof(MULLION_DRAW_INDEXED_ARGUMENTS), 32);
    auto max_object_threadgroups = max_object_threadgroups_;
    auto mesh_budget = mesh_bytes_per_draw_;
    auto vertex_registers = GetManagedShader<PipelineStage::Vertex>()->reflection().NumOutputElement;
    EmitOP([=, topo = state_.InputAssembler.Topology](ArgumentEncodingContext &enc) {
      MULLION_DRAW_INDEXED_ARGUMENTS *draw_argument = enc.getMappedArgumentBuffer<MULLION_DRAW_INDEXED_ARGUMENTS>(draw_arguments_offset);
      draw_argument->BaseVertex = BaseVertexLocation;
      draw_argument->IndexCount = IndexCountPerInstance;
      draw_argument->StartIndex = StartIndexLocation;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstance = BaseInstance;

      auto [index_buffer, index_buffer_offset, index_stride] = IndexBuffer(enc);
      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topo, vertex_registers);
      // not one primitive fits an object threadgroup's payload
      if (!vertex_increment_per_wrap)
        return;
      auto warp_count = (IndexCountPerInstance - 1) / vertex_increment_per_wrap + 1;

      auto parts = geometry_draw_parts(
          warp_count, InstanceCount,
          get_gs_max_object_threadgroups(
              topo, vertex_registers, enc.currentRenderEncoder()->geometry_mesh_instances, max_object_threadgroups,
              mesh_budget, enc.currentRenderEncoder()->geometry_mesh_invocations
          )
      );
      if (!parts)
        return;

      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(IndexCountPerInstance, InstanceCount, get_primitive_vertex_count(topo),
                                    index_stride, index_buffer_offset, StartIndexLocation);
      enc.bumpVisibilityResultOffset();
      enc.resolveRenderPassBarrier();
      auto draw = [&] {
        if (enc.currentRenderEncoder()->pso_pending) return;
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_geometry_draw_indexed>();
        cmd.type = WMTRenderCommandMullionGeometryDrawIndexed;
        cmd.draw_arguments_offset = enc.getFinalArgumentBufferOffset(draw_arguments_offset);
        cmd.instance_count = InstanceCount;
        cmd.warp_count = warp_count;
        cmd.vertex_per_warp = vertex_per_warp;
        cmd.max_object_threadgroups = *parts;
        // a geometry shader invocation a thread
        cmd.mesh_threads = enc.currentRenderEncoder()->geometry_mesh_invocations;
        cmd.index_buffer = index_buffer;
        cmd.index_buffer_offset = index_buffer_offset;
      };
      auto encoder = enc.currentRenderEncoder();
      if (encoder->so_count_pso)
        enc.encodeStreamOutputDraw(warp_count, InstanceCount, vertex_per_warp * encoder->so_geometry_instances, draw);
      else
        draw();
    });
  }

  void
  STDMETHODCALLTYPE
  DrawIndexedInstancedIndirect(ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    WMTPrimitiveType Primitive;
    uint32_t ControlPointCount;
    if(!to_metal_primitive_type(state_.InputAssembler.Topology, Primitive, ControlPointCount))
      return;
    DrawCallStatus status = PreDraw<true>(pBufferForArgs);
    if (status == DrawCallStatus::Invalid)
      return;
    if (status == DrawCallStatus::Geometry) {
      GeometryDrawIndexedIndirect(pBufferForArgs, AlignedByteOffsetForArgs);
      if (!StreamOutputRasterizes<true>())
        return;
    }
    if (status == DrawCallStatus::Tessellation) {
      return TessellationDrawIndexedIndirect(ControlPointCount ,pBufferForArgs, AlignedByteOffsetForArgs);
    }
    auto IndexType =
        state_.InputAssembler.IndexBufferFormat == DXGI_FORMAT_R32_UINT ? WMTIndexTypeUInt32 : WMTIndexTypeUInt16;
    auto IndexBufferOffset = state_.InputAssembler.IndexBufferOffset;
    if (auto bindable = GetResourceCommon(pBufferForArgs)) {
      UseWrappedResource(bindable, {}, false);
      EmitOP([IndexType, IndexBufferOffset, Primitive, ArgBuffer = bindable->buffer(),
              AlignedByteOffsetForArgs](ArgumentEncodingContext &enc) {
        auto [buffer, buffer_offset] = enc.access<PipelineStage::Vertex>(
            ArgBuffer, AlignedByteOffsetForArgs, sizeof(MULLION_DRAW_INDEXED_ARGUMENTS), ResourceAccess::Read
        );
        auto [index_buffer, index_sub_offset] = enc.currentIndexBuffer();
        if (enc.pipelineStatisticsActive()) {
          // the count's vertex function reads the arguments by address
          enc.makeResident<PipelineStage::Vertex, PipelineKind::Ordinary>(ArgBuffer.ptr());
          enc.countPipelineStatistics(0, 0, get_primitive_vertex_count(Primitive),
                                      IndexType == WMTIndexTypeUInt32 ? sizeof(uint32_t) : sizeof(uint16_t),
                                      IndexBufferOffset + index_sub_offset, 0,
                                     buffer->gpuAddress() + buffer_offset + AlignedByteOffsetForArgs);
        }
        enc.bumpVisibilityResultOffset();
        enc.resolveRenderPassBarrier();
        if (enc.currentRenderEncoder()->pso_pending) return;
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_draw_indexed_indirect>();
        cmd.type = WMTRenderCommandDrawIndexedIndirect;
        cmd.primitive_type = Primitive;
        cmd.index_type = IndexType;
        cmd.indirect_args_buffer = buffer->buffer();
        cmd.indirect_args_offset = AlignedByteOffsetForArgs + buffer_offset;
        cmd.index_buffer = index_buffer;
        cmd.index_buffer_offset = IndexBufferOffset + index_sub_offset;
      });
    }
  }

  void
  STDMETHODCALLTYPE
  DrawInstancedIndirect(ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    WMTPrimitiveType Primitive;
    uint32_t ControlPointCount;
    if(!to_metal_primitive_type(state_.InputAssembler.Topology, Primitive, ControlPointCount))
      return;
    DrawCallStatus status = PreDraw<false>(pBufferForArgs);
    if (status == DrawCallStatus::Invalid)
      return;
    if (status == DrawCallStatus::Geometry) {
      GeometryDrawIndirect(pBufferForArgs, AlignedByteOffsetForArgs);
      if (!StreamOutputRasterizes<false>())
        return;
    }
    if (status == DrawCallStatus::Tessellation) {
      return TessellationDrawIndirect(ControlPointCount, pBufferForArgs, AlignedByteOffsetForArgs);
    }
    if (auto bindable = GetResourceCommon(pBufferForArgs)) {
      UseWrappedResource(bindable, {}, false);
      EmitOP([Primitive, ArgBuffer = bindable->buffer(), AlignedByteOffsetForArgs](ArgumentEncodingContext &enc) {
        auto [buffer, buffer_offset] = enc.access<PipelineStage::Vertex>(
            ArgBuffer, AlignedByteOffsetForArgs, sizeof(MULLION_DRAW_ARGUMENTS), ResourceAccess::Read
        );
        if (enc.pipelineStatisticsActive()) {
          enc.makeResident<PipelineStage::Vertex, PipelineKind::Ordinary>(ArgBuffer.ptr());
          enc.countPipelineStatistics(0, 0, get_primitive_vertex_count(Primitive), 0, 0, 0,
                                     buffer->gpuAddress() + buffer_offset + AlignedByteOffsetForArgs);
        }
        enc.bumpVisibilityResultOffset();
        enc.resolveRenderPassBarrier();
        if (enc.currentRenderEncoder()->pso_pending) return;
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_draw_indirect>();
        cmd.type = WMTRenderCommandDrawIndirect;
        cmd.primitive_type = Primitive;
        cmd.indirect_args_buffer = buffer->buffer();
        cmd.indirect_args_offset = AlignedByteOffsetForArgs + buffer_offset;
      });
    }
  }

  void
  GeometryDrawIndirect(
    ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs
  ) {
    auto max_object_threadgroups = max_object_threadgroups_;
    auto mesh_budget = mesh_bytes_per_draw_;
    auto vertex_registers = GetManagedShader<PipelineStage::Vertex>()->reflection().NumOutputElement;
    if (auto bindable = GetResourceCommon(pBufferForArgs)) {
      UseWrappedResource(bindable, {}, false);
      EmitOP([=, topo = state_.InputAssembler.Topology, ArgBuffer = bindable->buffer()](ArgumentEncodingContext &enc) {
        auto [buffer, buffer_offset] = enc.access<PipelineStage::Vertex>(
            ArgBuffer, AlignedByteOffsetForArgs, sizeof(MULLION_DRAW_ARGUMENTS), ResourceAccess::Read
        );
        auto encoder = enc.currentRenderEncoder();
        auto max_part = get_gs_max_object_threadgroups(
            topo, vertex_registers, encoder->geometry_mesh_instances, max_object_threadgroups, mesh_budget,
            encoder->geometry_mesh_invocations
        );
        auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topo, vertex_registers);
        uint32_t invocations = vertex_per_warp * encoder->so_geometry_instances;
        // each part's origin (8 bytes), then each part's grid
        auto parts = indirect_geometry_parts(max_part, enc.indirectGeometryBound(encoder->so_count_pso ? invocations : 0));
        auto dispatch_arg = enc.allocateTempBuffer1(parts * (8 + sizeof(MULLION_DISPATCH_ARGUMENTS)), 8);
        auto grids = dispatch_arg.offset + parts * 8;

        // not one primitive fits an object threadgroup's payload
        if (!vertex_increment_per_wrap)
          return;

        if (enc.pipelineStatisticsActive())
          enc.countPipelineStatistics(0, 0, get_primitive_vertex_count(topo), 0, 0, 0,
                                     buffer->gpuAddress() + buffer_offset + AlignedByteOffsetForArgs);
        enc.bumpVisibilityResultOffset();
        enc.resolveRenderPassBarrier();
        auto draw = [&] {
          if (enc.currentRenderEncoder()->pso_pending) return;
          auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_geometry_draw_indirect>();
          cmd.type = WMTRenderCommandMullionGeometryDrawIndirect;
          cmd.dispatch_args_buffer = dispatch_arg.gpu_buffer;
          cmd.dispatch_args_offset = grids;
          cmd.vertex_per_warp = vertex_per_warp;
          cmd.parts = parts;
          cmd.origins_offset = dispatch_arg.offset;
          cmd.mesh_threads = encoder->geometry_mesh_invocations;
          cmd.indirect_args_buffer = buffer->buffer();
          cmd.indirect_args_offset = buffer_offset + AlignedByteOffsetForArgs;
          cmd.imm_draw_arguments = enc.getFinalArgumentBuffer();
        };
        // with stream output, the marshal sizes the draw's scratch from the arguments it reads
        uint64_t targets = 0;
        if (encoder->so_count_pso)
          targets = enc.encodeStreamOutputDraw(0, 0, invocations, draw);
        else
          draw();
        enc.encodeGSDispatchArgumentsMarshal(
          buffer->buffer(), buffer->gpuAddress() + buffer_offset, AlignedByteOffsetForArgs, vertex_increment_per_wrap,
          dispatch_arg.gpu_buffer, dispatch_arg.gpu_address, grids, max_part, parts,
          dispatch_arg.gpu_address + dispatch_arg.offset, targets, invocations
        );
      });
    }
  }

  void
  GeometryDrawIndexedIndirect(
    ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs
  ) {
    auto IndexBuffer = MeshIndexBuffer();
    auto max_object_threadgroups = max_object_threadgroups_;
    auto mesh_budget = mesh_bytes_per_draw_;
    auto vertex_registers = GetManagedShader<PipelineStage::Vertex>()->reflection().NumOutputElement;

    if (auto bindable = GetResourceCommon(pBufferForArgs)) {
      UseWrappedResource(bindable, {}, false);
      EmitOP([=, topo = state_.InputAssembler.Topology, ArgBuffer = bindable->buffer()](ArgumentEncodingContext &enc) {
        auto [buffer, buffer_offset] = enc.access<PipelineStage::Vertex>(
            ArgBuffer, AlignedByteOffsetForArgs, sizeof(MULLION_DRAW_INDEXED_ARGUMENTS), ResourceAccess::Read
        );
        auto encoder = enc.currentRenderEncoder();
        auto max_part = get_gs_max_object_threadgroups(
            topo, vertex_registers, encoder->geometry_mesh_instances, max_object_threadgroups, mesh_budget,
            encoder->geometry_mesh_invocations
        );
        auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topo, vertex_registers);
        uint32_t invocations = vertex_per_warp * encoder->so_geometry_instances;
        // each part's origin (8 bytes), then each part's grid
        auto parts = indirect_geometry_parts(max_part, enc.indirectGeometryBound(encoder->so_count_pso ? invocations : 0));
        auto dispatch_arg = enc.allocateTempBuffer1(parts * (8 + sizeof(MULLION_DISPATCH_ARGUMENTS)), 8);
        auto grids = dispatch_arg.offset + parts * 8;

        // not one primitive fits an object threadgroup's payload
        if (!vertex_increment_per_wrap)
          return;
        auto [index_buffer, index_buffer_offset, index_stride] = IndexBuffer(enc);

        if (enc.pipelineStatisticsActive())
          enc.countPipelineStatistics(0, 0, get_primitive_vertex_count(topo), index_stride, index_buffer_offset, 0,
                                     buffer->gpuAddress() + buffer_offset + AlignedByteOffsetForArgs);
        enc.bumpVisibilityResultOffset();
        enc.resolveRenderPassBarrier();
        auto draw = [&] {
          if (enc.currentRenderEncoder()->pso_pending) return;
          auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_geometry_draw_indexed_indirect>();
          cmd.type = WMTRenderCommandMullionGeometryDrawIndexedIndirect;
          cmd.dispatch_args_buffer = dispatch_arg.gpu_buffer;
          cmd.dispatch_args_offset = grids;
          cmd.vertex_per_warp = vertex_per_warp;
          cmd.parts = parts;
          cmd.origins_offset = dispatch_arg.offset;
          cmd.mesh_threads = encoder->geometry_mesh_invocations;
          cmd.indirect_args_buffer = buffer->buffer();
          cmd.indirect_args_offset = AlignedByteOffsetForArgs + buffer_offset;
          cmd.index_buffer = index_buffer;
          cmd.index_buffer_offset = index_buffer_offset;
          cmd.imm_draw_arguments = enc.getFinalArgumentBuffer();
        };
        // with stream output, the marshal sizes the draw's scratch from the arguments it reads
        uint64_t targets = 0;
        if (encoder->so_count_pso)
          targets = enc.encodeStreamOutputDraw(0, 0, invocations, draw);
        else
          draw();
        enc.encodeGSDispatchArgumentsMarshal(
          buffer->buffer(), buffer->gpuAddress() + buffer_offset, AlignedByteOffsetForArgs, vertex_increment_per_wrap,
          dispatch_arg.gpu_buffer, dispatch_arg.gpu_address, grids, max_part, parts,
          dispatch_arg.gpu_address + dispatch_arg.offset, targets, invocations
        );
      });
    }
  }

  void
  TessellationDrawIndirect(
    UINT NumControlPoint, ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs
  ) {
    auto max_object_threadgroups = max_object_threadgroups_;
    if (auto bindable = GetResourceCommon(pBufferForArgs)) {
      UseWrappedResource(bindable, {}, false);
      EmitOP([=, ArgBuffer = bindable->buffer()](ArgumentEncodingContext &enc) {
        auto [buffer, buffer_offset] = enc.access<PipelineStage::Vertex>(
            ArgBuffer, AlignedByteOffsetForArgs, sizeof(MULLION_DRAW_ARGUMENTS), ResourceAccess::Read
        );
        auto dispatch_arg = enc.allocateTempBuffer1(sizeof(MULLION_DISPATCH_ARGUMENTS), 4);

        auto PatchPerGroup = 32 / (enc.tess_threads_per_patch ? enc.tess_threads_per_patch : 32); // 0 while PSO compiling (async)
        auto ThreadsPerPatch = enc.tess_threads_per_patch;
  
        if (enc.pipelineStatisticsActive())
          enc.countPipelineStatistics(0, 0, std::pair{NumControlPoint, NumControlPoint}, 0, 0, 0,
                                     buffer->gpuAddress() + buffer_offset + AlignedByteOffsetForArgs);
        enc.bumpVisibilityResultOffset();
        enc.resolveRenderPassBarrier();
        enc.encodeTessellationTemplates();
        auto draw = [&] {
        if (enc.currentRenderEncoder()->pso_pending) return;
          auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_tessellation_mesh_draw_indirect>();
          cmd.type = WMTRenderCommandMullionTessellationMeshDrawIndirect;
          cmd.dispatch_args_buffer = dispatch_arg.gpu_buffer;
          cmd.dispatch_args_offset = dispatch_arg.offset;
          cmd.patch_per_group = PatchPerGroup;
          cmd.threads_per_patch = ThreadsPerPatch;
          cmd.indirect_args_buffer = buffer->buffer();
          cmd.indirect_args_offset = buffer_offset + AlignedByteOffsetForArgs;
          cmd.imm_draw_arguments = enc.getFinalArgumentBuffer();
        };
        TessellationDispatchMarshal(
            enc, buffer->buffer(), buffer->gpuAddress() + buffer_offset, AlignedByteOffsetForArgs, NumControlPoint,
            dispatch_arg, max_object_threadgroups, TessellationStreamOutput(enc, 0, 0, draw)
        );
      });
    }
  }

  void
  TessellationDrawIndexedIndirect(
    UINT NumControlPoint, ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs
  ) {
    auto IndexBuffer = MeshIndexBuffer();
    auto max_object_threadgroups = max_object_threadgroups_;

    if (auto bindable = GetResourceCommon(pBufferForArgs)) {
      UseWrappedResource(bindable, {}, false);
      EmitOP([=, ArgBuffer = bindable->buffer()](ArgumentEncodingContext &enc) {
        auto [buffer, buffer_offset] = enc.access<PipelineStage::Vertex>(
            ArgBuffer, AlignedByteOffsetForArgs, sizeof(MULLION_DRAW_INDEXED_ARGUMENTS), ResourceAccess::Read
        );
        auto dispatch_arg = enc.allocateTempBuffer1(sizeof(MULLION_DISPATCH_ARGUMENTS), 4);

        auto PatchPerGroup = 32 / (enc.tess_threads_per_patch ? enc.tess_threads_per_patch : 32); // 0 while PSO compiling (async)
        auto ThreadsPerPatch = enc.tess_threads_per_patch;
        auto [index_buffer, index_buffer_offset, index_stride] = IndexBuffer(enc);
  
        if (enc.pipelineStatisticsActive())
          enc.countPipelineStatistics(0, 0, std::pair{NumControlPoint, NumControlPoint},
                                      index_stride, index_buffer_offset, 0,
                                     buffer->gpuAddress() + buffer_offset + AlignedByteOffsetForArgs);
        enc.bumpVisibilityResultOffset();
        enc.resolveRenderPassBarrier();
        enc.encodeTessellationTemplates();
        auto draw = [&] {
        if (enc.currentRenderEncoder()->pso_pending) return;
          auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect>();
          cmd.type = WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect;
          cmd.dispatch_args_buffer = dispatch_arg.gpu_buffer;
          cmd.dispatch_args_offset = dispatch_arg.offset;
          cmd.patch_per_group = PatchPerGroup;
          cmd.threads_per_patch = ThreadsPerPatch;
          cmd.indirect_args_buffer = buffer->buffer();
          cmd.indirect_args_offset = AlignedByteOffsetForArgs + buffer_offset;
          cmd.index_buffer = index_buffer;
          cmd.index_buffer_offset = index_buffer_offset;
          cmd.imm_draw_arguments = enc.getFinalArgumentBuffer();
        };
        TessellationDispatchMarshal(
            enc, buffer->buffer(), buffer->gpuAddress() + buffer_offset, AlignedByteOffsetForArgs, NumControlPoint,
            dispatch_arg, max_object_threadgroups, TessellationStreamOutput(enc, 0, 0, draw)
        );
      });
    }
  }

  // the marshal that makes an indirect tessellated draw's grid from its arguments (`args_va`, `args_offset` past it):
  // with stream output at `targets`, the one that also gives the targets their scratch
  static void
  TessellationDispatchMarshal(
      ArgumentEncodingContext &enc, WMT::Buffer args, uint64_t args_va, uint32_t args_offset, uint32_t control_points,
      const auto &dispatch, uint64_t max_object_threadgroups, uint64_t targets
  ) {
    auto patch_per_group = 32 / (enc.tess_threads_per_patch ? enc.tess_threads_per_patch : 32); // 0 while PSO compiling (async)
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
    auto max_object_threadgroups = max_object_threadgroups_;
    auto mesh_budget = mesh_bytes_per_draw_;
    auto vertex_registers = GetManagedShader<PipelineStage::Vertex>()->reflection().NumOutputElement;
    auto ordinary = [Primitive](ArgumentEncodingContext &enc) {
      if (enc.pipelineStatisticsActive())
        enc.countPipelineStatistics(0, 0, get_primitive_vertex_count(Primitive), 0, 0, 0,
                                    enc.draw_auto_arguments.gpu_address + enc.draw_auto_arguments.offset);
      if (enc.currentRenderEncoder()->pso_pending) return;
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
        auto [vertex_per_warp, vertex_increment_per_warp] = get_gs_vertex_count(topo, vertex_registers);
        // not one primitive fits an object threadgroup's payload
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
          if (enc.currentRenderEncoder()->pso_pending) return;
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
        enc.encodeTessellationTemplates();
        auto draw = [&] {
          if (enc.currentRenderEncoder()->pso_pending) return;
          auto &cmd = enc.encodeRenderCommand<wmtcmd_render_mullion_tessellation_mesh_draw_indirect>();
          cmd.type = WMTRenderCommandMullionTessellationMeshDrawIndirect;
          cmd.dispatch_args_buffer = dispatch.gpu_buffer;
          cmd.dispatch_args_offset = dispatch.offset;
          cmd.patch_per_group = 32 / (enc.tess_threads_per_patch ? enc.tess_threads_per_patch : 32); // 0 while PSO compiling (async)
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
    if (status == DrawCallStatus::Geometry && StreamOutputRasterizes<false>())
      EmitOP([=](ArgumentEncodingContext &enc) {
        enc.bumpVisibilityResultOffset();
        enc.resolveRenderPassBarrier();
        ordinary(enc);
      });
  }

  void
  STDMETHODCALLTYPE
  Dispatch(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) override {
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (!PreDispatch())
      return;
    EmitOP([ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ](ArgumentEncodingContext &enc) {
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
    std::lock_guard<mutex_t> lock(mutex);
    PredicatedOperation operation(this);
    if (operation.skipped)
      return;

    if (!PreDispatch())
      return;
    if (auto bindable = GetResourceCommon(pBufferForArgs)) {
      UseWrappedResource(bindable, {}, false);
      EmitOP([AlignedByteOffsetForArgs, ArgBuffer = bindable->buffer()](ArgumentEncodingContext &enc) {
        auto [buffer, buffer_offset] = enc.access(ArgBuffer, AlignedByteOffsetForArgs, 12, ResourceAccess::Read);
        enc.resolveComputePassBarrier();
        enc.countComputePipelineStatistics({}, buffer->buffer(), AlignedByteOffsetForArgs + buffer_offset);
        auto &cmd = enc.encodeComputeCommand<wmtcmd_compute_dispatch_indirect>();
        cmd.type = WMTComputeCommandDispatchIndirect;
        cmd.indirect_args_buffer = buffer->buffer();;
        cmd.indirect_args_offset = AlignedByteOffsetForArgs + buffer_offset;
      });
    }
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
    RestoreEncodingContextState();
  }

  void
  STDMETHODCALLTYPE
  ClearState() override {
    std::lock_guard<mutex_t> lock(mutex);

    ResetEncodingContextState();
    ResetD3D11ContextState();
  }

#pragma region InputAssembler

  void
  STDMETHODCALLTYPE
  IASetInputLayout(ID3D11InputLayout *pInputLayout) override {
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    auto expected = com_cast<IMTLD3D11InputLayout>(pInputLayout);
    // the layout the context has changes no pipeline
    if (state_.InputAssembler.InputLayout.ptr() == expected.ptr())
      return;
    state_.InputAssembler.InputLayout = expected.ptr();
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

    SetVertexBuffers(StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);
  }

  void
  STDMETHODCALLTYPE
  IAGetVertexBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppVertexBuffers, UINT *pStrides, UINT *pOffsets)
      override {
    std::lock_guard<mutex_t> lock(mutex);

    GetVertexBuffers(StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);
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
    if (pBuffer && (pBuffer->bindFlags() & D3D11_BIND_INDEX_BUFFER) && ValidateIAHazard(pBuffer)) {
      state_.InputAssembler.IndexBuffer = pBuffer;
      EmitST([buffer = state_.InputAssembler.IndexBuffer->buffer()](ArgumentEncodingContext &enc) mutable {
        enc.bindIndexBuffer(forward_rc(buffer));
      });
    } else {
      state_.InputAssembler.IndexBuffer = nullptr;
      EmitST([](ArgumentEncodingContext &enc) { enc.bindIndexBuffer({}); });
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

#pragma region VertexShader

  void
  STDMETHODCALLTYPE
  VSSetShader(ID3D11VertexShader *pVertexShader, ID3D11ClassInstance *const *ppClassInstances, UINT NumClassInstances)
      override {
    SetShader<PipelineStage::Vertex, ID3D11VertexShader>(pVertexShader, ppClassInstances, NumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  VSGetShader(ID3D11VertexShader **ppVertexShader, ID3D11ClassInstance **ppClassInstances, UINT *pNumClassInstances)
      override {
    GetShader<PipelineStage::Vertex, ID3D11VertexShader>(ppVertexShader, ppClassInstances, pNumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  VSSetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *ppShaderResourceViews) override {
    SetShaderResource<PipelineStage::Vertex>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  VSGetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **ppShaderResourceViews) override {
    GetShaderResource<PipelineStage::Vertex>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  VSSetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *ppSamplers) override {
    SetSamplers<PipelineStage::Vertex>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  VSGetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **ppSamplers) override {
    GetSamplers<PipelineStage::Vertex>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  VSSetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers) override {
    VSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  VSGetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers) override {
    VSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  VSSetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers, const UINT *pFirstConstant,
      const UINT *pNumConstants
  ) override {
    SetConstantBuffer<PipelineStage::Vertex>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

  void
  STDMETHODCALLTYPE
  VSGetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers, UINT *pFirstConstant, UINT *pNumConstants
  ) override {
    GetConstantBuffer<PipelineStage::Vertex>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

#pragma endregion

#pragma region PixelShader

  void
  STDMETHODCALLTYPE
  PSSetShader(ID3D11PixelShader *pPixelShader, ID3D11ClassInstance *const *ppClassInstances, UINT NumClassInstances)
      override {
    SetShader<PipelineStage::Pixel, ID3D11PixelShader>(pPixelShader, ppClassInstances, NumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  PSGetShader(ID3D11PixelShader **ppPixelShader, ID3D11ClassInstance **ppClassInstances, UINT *pNumClassInstances)
      override {
    GetShader<PipelineStage::Pixel, ID3D11PixelShader>(ppPixelShader, ppClassInstances, pNumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  PSSetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *ppShaderResourceViews) override {
    SetShaderResource<PipelineStage::Pixel>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  PSGetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **ppShaderResourceViews) override {
    GetShaderResource<PipelineStage::Pixel>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  PSSetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *ppSamplers) override {
    SetSamplers<PipelineStage::Pixel>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  PSGetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **ppSamplers) override {

    GetSamplers<PipelineStage::Pixel>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  PSSetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers) override {
    PSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, 0, 0);
  }

  void
  STDMETHODCALLTYPE
  PSGetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers) override {
    PSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, 0, 0);
  }

  void
  STDMETHODCALLTYPE
  PSSetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers, const UINT *pFirstConstant,
      const UINT *pNumConstants
  ) override {
    SetConstantBuffer<PipelineStage::Pixel>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

  void
  STDMETHODCALLTYPE
  PSGetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers, UINT *pFirstConstant, UINT *pNumConstants
  ) override {
    GetConstantBuffer<PipelineStage::Pixel>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

#pragma endregion

#pragma region GeometryShader

  void
  STDMETHODCALLTYPE
  GSSetShader(ID3D11GeometryShader *pShader, ID3D11ClassInstance *const *ppClassInstances, UINT NumClassInstances)
      override {
    SetShader<PipelineStage::Geometry>(pShader, ppClassInstances, NumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  GSGetShader(ID3D11GeometryShader **ppGeometryShader, ID3D11ClassInstance **ppClassInstances, UINT *pNumClassInstances)
      override {
    GetShader<PipelineStage::Geometry>(ppGeometryShader, ppClassInstances, pNumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  GSSetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers) override {
    GSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  GSSetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers, const UINT *pFirstConstant,
      const UINT *pNumConstants
  ) override {
    SetConstantBuffer<PipelineStage::Geometry>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

  void
  STDMETHODCALLTYPE
  GSGetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers) override {
    GSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  GSGetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers, UINT *pFirstConstant, UINT *pNumConstants
  ) override {
    GetConstantBuffer<PipelineStage::Geometry>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

  void
  STDMETHODCALLTYPE
  GSSetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *ppShaderResourceViews) override {
    SetShaderResource<PipelineStage::Geometry>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  GSGetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **ppShaderResourceViews) override {
    GetShaderResource<PipelineStage::Geometry>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  GSSetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *ppSamplers) override {
    SetSamplers<PipelineStage::Geometry>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  GSGetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **ppSamplers) override {
    GetSamplers<PipelineStage::Geometry>(StartSlot, NumSamplers, ppSamplers);
  }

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

  template <typename TView>
  void
  SOResolveSRVHazard(TView *pOutputView) {
    // well, they do the same thing
    OMResolveSRVHazard<TView>(pOutputView);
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
        bool replaced = false;
        auto &entry = state_.StreamOutput.Targets.bind(slot, {pBuffer}, replaced);
        entry.Buffer = pBuffer;
        entry.Offset = pOffsets ? pOffsets[slot] : 0;
        if (replaced) {
          SOResolveSRVHazard(pBuffer);
          ResolveIAHazard(pBuffer);
          /**
           * We should also unbind output of hazard, but
           * - `ValidateMultiSOTargets` checks all SO hazard-free
           * - UAV resource cannot be SO at the same time
           * - DSV can't even be a buffer
           * - RTV is questionable: we don't support buffer-backed RTV at the moment
           */
        }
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

#pragma region HullShader

  void
  STDMETHODCALLTYPE
  HSGetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **ppShaderResourceViews) override {
    GetShaderResource<PipelineStage::Hull>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  HSGetShader(ID3D11HullShader **ppHullShader, ID3D11ClassInstance **ppClassInstances, UINT *pNumClassInstances)
      override {
    GetShader<PipelineStage::Hull>(ppHullShader, ppClassInstances, pNumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  HSGetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **ppSamplers) override {
    GetSamplers<PipelineStage::Hull>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  HSGetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers) override {
    HSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  HSSetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *ppShaderResourceViews) override {
    SetShaderResource<PipelineStage::Hull>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  HSSetShader(ID3D11HullShader *pHullShader, ID3D11ClassInstance *const *ppClassInstances, UINT NumClassInstances)
      override {
    SetShader<PipelineStage::Hull>(pHullShader, ppClassInstances, NumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  HSSetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *ppSamplers) override {
    SetSamplers<PipelineStage::Hull>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  HSSetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers) override {
    HSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  HSSetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers, const UINT *pFirstConstant,
      const UINT *pNumConstants
  ) override {
    SetConstantBuffer<PipelineStage::Hull>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

  void
  STDMETHODCALLTYPE
  HSGetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers, UINT *pFirstConstant, UINT *pNumConstants
  ) override {
    GetConstantBuffer<PipelineStage::Hull>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

#pragma endregion

#pragma region DomainShader

  void
  STDMETHODCALLTYPE
  DSSetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *ppShaderResourceViews) override {
    SetShaderResource<PipelineStage::Domain>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  DSGetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **ppShaderResourceViews) override {
    GetShaderResource<PipelineStage::Domain>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  DSSetShader(ID3D11DomainShader *pDomainShader, ID3D11ClassInstance *const *ppClassInstances, UINT NumClassInstances)
      override {
    SetShader<PipelineStage::Domain, ID3D11DomainShader>(pDomainShader, ppClassInstances, NumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  DSGetShader(ID3D11DomainShader **ppDomainShader, ID3D11ClassInstance **ppClassInstances, UINT *pNumClassInstances)
      override {
    GetShader<PipelineStage::Domain, ID3D11DomainShader>(ppDomainShader, ppClassInstances, pNumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  DSGetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **ppSamplers) override {
    GetSamplers<PipelineStage::Domain>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  DSSetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *ppSamplers) override {
    SetSamplers<PipelineStage::Domain>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  DSSetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers) override {
    return DSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  DSSetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers, const UINT *pFirstConstant,
      const UINT *pNumConstants
  ) override {
    SetConstantBuffer<PipelineStage::Domain>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

  void
  STDMETHODCALLTYPE
  DSGetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers) override {
    UINT *pFirstConstant = 0, *pNumConstants = 0;
    return DSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

  void
  STDMETHODCALLTYPE
  DSGetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers, UINT *pFirstConstant, UINT *pNumConstants
  ) override {
    GetConstantBuffer<PipelineStage::Domain>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

#pragma endregion

#pragma region ComputeShader

  void
  STDMETHODCALLTYPE
  CSGetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **ppShaderResourceViews) override {
    GetShaderResource<PipelineStage::Compute>(StartSlot, NumViews, ppShaderResourceViews);
  }

  void
  STDMETHODCALLTYPE
  CSSetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *ppShaderResourceViews) override {
    SetShaderResource<PipelineStage::Compute>(StartSlot, NumViews, ppShaderResourceViews);
  }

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
          EmitST([=](ArgumentEncodingContext &enc) {
            enc.bindOutputBuffer<PipelineStage::Compute>(Slot, {}, 0, {}, {});
          });
        }
      }
    }

    for (unsigned Slot = StartSlot; Slot < StartSlot + NumUAVs; Slot++) {
      auto pUAV = static_cast<D3D11UnorderedAccessView *>(ppUnorderedAccessViews[Slot - StartSlot]);
      auto InitialCount = pUAVInitialCounts ? pUAVInitialCounts[Slot - StartSlot] : ~0u;
      if (pUAV) {
        bool replaced = false;
        auto &entry = UAVs.bind(Slot, {pUAV}, replaced);
        if (InitialCount != ~0u) {
          UpdateUAVCounter(pUAV, InitialCount);
        }
        if (!replaced)
          continue;
        entry.View = pUAV;
        if (auto buffer = pUAV->buffer()) {
          EmitST([=, buffer = std::move(buffer), viewId = pUAV->viewId(), counter = pUAV->counter(),
                  slice = pUAV->bufferSlice()](ArgumentEncodingContext &enc) mutable {
            enc.bindOutputBuffer<PipelineStage::Compute>(Slot, forward_rc(buffer), viewId, forward_rc(counter), slice);
          });
        } else {
          EmitST([=, texture = pUAV->texture(), viewId = pUAV->viewId(),
                  w_range = pUAV->w_range_](ArgumentEncodingContext &enc) mutable {
            enc.bindOutputTexture<PipelineStage::Compute>(Slot, forward_rc(texture), viewId, w_range);
          });
        }
        ResolveSRVHazard<PipelineStage::Compute>(pUAV);
      } else {
        if (UAVs.unbind(Slot)) {
          EmitST([=](ArgumentEncodingContext &enc) {
            enc.bindOutputBuffer<PipelineStage::Compute>(Slot, {}, 0, {}, {});
          });
        }
      }
    }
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

  void
  STDMETHODCALLTYPE
  CSSetShader(ID3D11ComputeShader *pComputeShader, ID3D11ClassInstance *const *ppClassInstances, UINT NumClassInstances)
      override {
    SetShader<PipelineStage::Compute>(pComputeShader, ppClassInstances, NumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  CSGetShader(ID3D11ComputeShader **ppComputeShader, ID3D11ClassInstance **ppClassInstances, UINT *pNumClassInstances)
      override {
    GetShader<PipelineStage::Compute>(ppComputeShader, ppClassInstances, pNumClassInstances);
  }

  void
  STDMETHODCALLTYPE
  CSSetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *ppSamplers) override {
    SetSamplers<PipelineStage::Compute>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  CSGetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **ppSamplers) override {
    GetSamplers<PipelineStage::Compute>(StartSlot, NumSamplers, ppSamplers);
  }

  void
  STDMETHODCALLTYPE
  CSSetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers) override {
    CSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  CSGetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers) override {
    CSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, NULL, NULL);
  }

  void
  STDMETHODCALLTYPE
  CSSetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppConstantBuffers, const UINT *pFirstConstant,
      const UINT *pNumConstants
  ) override {
    SetConstantBuffer<PipelineStage::Compute>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
  }

  void
  STDMETHODCALLTYPE
  CSGetConstantBuffers1(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers, UINT *pFirstConstant, UINT *pNumConstants
  ) override {
    GetConstantBuffer<PipelineStage::Compute>(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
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
    const MTL_RENDER_PASS_ATTACHMENT_DESC *ref = nullptr;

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
        // TODO: render target type should be checked as well
        if (ref) {
          auto &props = rtv->description();
          if (props.SampleCount != sample_count)
            return false;
          if (props.RenderTargetArrayLength != render_target_array_length) {
            // array length can be different only if either is 0 or 1
            if (std::max(props.RenderTargetArrayLength, render_target_array_length) != 1)
              return false;
          }
          // TODO: check all RTVs have the same size
          if (width < props.Width || height < props.Height)
            return false;
          // render_target_array_length will be 1 only if all render targets are array
          render_target_array_length = std::min(render_target_array_length, props.RenderTargetArrayLength);
          width = std::min(width, props.Width);
          height = std::min(height, props.Height);
        } else {
          ref = &rtv->description();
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
        if (SRVs.unbind(Slot)) {
          EmitST([=](ArgumentEncodingContext& enc) {
            enc.bindBuffer<Stage>(Slot, {}, 0, {});
          });
        }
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
        state_.InputAssembler.IndexBuffer = nullptr;
        state_.InputAssembler.IndexBufferFormat = DXGI_FORMAT_UNKNOWN;
        state_.InputAssembler.IndexBufferOffset = 0;
        EmitST([](ArgumentEncodingContext &enc) { enc.bindIndexBuffer({}); });
        hazard = true;
      }
    }

    if (pViewOrBuffer->bindFlags() & D3D11_BIND_VERTEX_BUFFER) {
      for (auto it = state_.InputAssembler.VertexBuffers.hazard_begin();
           it != state_.InputAssembler.VertexBuffers.hazard_end(); it++) {
        const auto &[Slot, Bound] = *it;
        if (CheckOverlap(Bound.Buffer.ptr(), pViewOrBuffer)) {
          if (state_.InputAssembler.VertexBuffers.unbind(Slot)) {
            EmitST([=](ArgumentEncodingContext &enc) { enc.bindVertexBuffer(Slot, 0, 0, {}); });
          }
          hazard = true;
        }
      }
    }

    return hazard;
  }

  template <typename TView>
  void
  OMResolveSRVHazard(TView *pOutputView) {
    // FIXME: should compute stage be resolved?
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
      for (unsigned rtv_index = 0; rtv_index < RTVSlotCount; rtv_index++) {
        if (rtv_index < NumRTVs && ppRenderTargetViews[rtv_index]) {
          auto rtv = static_cast<D3D11RenderTargetView *>(ppRenderTargetViews[rtv_index]);
          if (BoundRTVs[rtv_index].ptr() == rtv)
            continue;
          BoundRTVs[rtv_index] = rtv;
          should_invalidate_pass = true;
          OMResolveSRVHazard(rtv);
        } else {
          if (BoundRTVs[rtv_index]) {
            should_invalidate_pass = true;
          }
          BoundRTVs[rtv_index] = nullptr;
        }
      }
      state_.OutputMerger.NumRTVs = NumRTVs;

      if (auto dsv = static_cast<D3D11DepthStencilView *>(pDepthStencilView)) {
        if (state_.OutputMerger.DSV.ptr() != dsv) {
          state_.OutputMerger.DSV = dsv;
          should_invalidate_pass = true;
          OMResolveSRVHazard(dsv);
        }
      } else {
        if (state_.OutputMerger.DSV) {
          should_invalidate_pass = true;
        }
        state_.OutputMerger.DSV = nullptr;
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
        if (pUAV) {
          if (NumRTVs == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
            should_invalidate_pass |= OMResolveRTVHazard(pUAV);
          bool replaced = false;
          auto &entry = UAVs.bind(Slot, {pUAV}, replaced);
          if (InitialCount != ~0u) {
            UpdateUAVCounter(pUAV, InitialCount);
          }
          if (!replaced)
            continue;
          entry.View = pUAV;
          if (auto buffer = pUAV->buffer()) {
            EmitST([=, buffer = std::move(buffer), viewId = pUAV->viewId(), counter = pUAV->counter(),
                    slice = pUAV->bufferSlice()](ArgumentEncodingContext &enc) mutable {
              enc.bindOutputBuffer<PipelineStage::Pixel>(Slot, forward_rc(buffer), viewId, forward_rc(counter), slice);
            });
          } else {
            EmitST([=, texture = pUAV->texture(), viewId = pUAV->viewId(),
                    w_range = pUAV->w_range_](ArgumentEncodingContext &enc) mutable {
              enc.bindOutputTexture<PipelineStage::Pixel>(Slot, forward_rc(texture), viewId, w_range);
            });
          }

          OMResolveSRVHazard(pUAV);
          ResolveIAHazard(pUAV);
        } else {
          if (UAVs.unbind(Slot)) {
            EmitST([=](ArgumentEncodingContext &enc) {
              enc.bindOutputBuffer<PipelineStage::Pixel>(Slot, {}, 0, {}, {});
            });
          }
        }

        // No check on SO as SO^UAV = 1
      }
    }

    if (should_invalidate_pass) {
      InvalidateCurrentPass();
    }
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
          EmitST([=](ArgumentEncodingContext &enc) { enc.bindOutputBuffer<Stage>(slot, {}, 0, {}, {}); });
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

    bool should_invalidate_pipeline = false;
    if (auto expected = com_cast<IMTLD3D11BlendState>(pBlendState)) {
      if (expected.ptr() != state_.OutputMerger.BlendState) {
        state_.OutputMerger.BlendState = expected.ptr();
        should_invalidate_pipeline = true;
      }
    } else {
      if (state_.OutputMerger.BlendState) {
        state_.OutputMerger.BlendState = nullptr;
        should_invalidate_pipeline = true;
      }
    }
    // the factor is encoded again only when it changes: a state set with the factor it had sets no blend color, and
    // the stencil reference goes with the depth-stencil state, which OMSetDepthStencilState marks
    const float ones[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float *factor = BlendFactor ? BlendFactor : ones;
    if (memcmp(state_.OutputMerger.BlendFactor, factor, sizeof(float[4]))) {
      memcpy(state_.OutputMerger.BlendFactor, factor, sizeof(float[4]));
      dirty_state.set(DirtyState::BlendFactorAndStencilRef);
    }
    if (state_.OutputMerger.SampleMask != SampleMask) {
      state_.OutputMerger.SampleMask = SampleMask;
      should_invalidate_pipeline = true;
    }
    if (should_invalidate_pipeline) {
      InvalidateRenderPipeline();
    }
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

    auto expected = com_cast<IMTLD3D11DepthStencilState>(pDepthStencilState);
    // the state and reference the context has are encoded already, as RSSetState's are: every pass starts with them
    // marked
    if (state_.OutputMerger.DepthStencilState == expected.ptr() && state_.OutputMerger.StencilRef == StencilRef)
      return;
    state_.OutputMerger.DepthStencilState = expected.ptr();
    state_.OutputMerger.StencilRef = StencilRef;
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

    if (pRasterizerState) {
      if (auto expected = com_cast<IMTLD3D11RasterizerState>(pRasterizerState)) {
        if (state_.Rasterizer.RasterizerState == expected.ptr())
          return;
        auto current_rs =
            state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
        if (current_rs->IsScissorEnabled() != expected->IsScissorEnabled()) {
          dirty_state.set(DirtyState::Scissors);
        }
        // the forced sample count is rasterized with the pass's sample count and positions
        if (current_rs->ForcedSampleCount() != expected->ForcedSampleCount())
          InvalidateCurrentPass(true);
        // and a target-independent rasterizer's only in solid fill (TargetIndependent)
        if (current_rs->QuadrilateralLines() != expected->QuadrilateralLines() ||
            DiamondLines(current_rs) != DiamondLines(expected.ptr()) ||
            BiasedTriangles(current_rs) != BiasedTriangles(expected.ptr()) ||
            (expected->ForcedSampleCount() > 1 && current_rs->Wireframe() != expected->Wireframe()))
          InvalidateRenderPipeline();
        state_.Rasterizer.RasterizerState = expected.ptr();
        dirty_state.set(DirtyState::RasterizerState);
      } else {
        ERR("RSSetState: invalid ID3D11RasterizerState object.");
      }
    } else {
      // the default state the context has is encoded already, as a state it was set to is
      if (!state_.Rasterizer.RasterizerState)
        return;
      {
        if (state_.Rasterizer.RasterizerState->IsScissorEnabled() != default_rasterizer_state->IsScissorEnabled()) {
          dirty_state.set(DirtyState::Scissors);
        }
        if (state_.Rasterizer.RasterizerState->ForcedSampleCount() != default_rasterizer_state->ForcedSampleCount())
          InvalidateCurrentPass(true);
        auto current_rs = state_.Rasterizer.RasterizerState.ptr();
        if (current_rs->QuadrilateralLines() != default_rasterizer_state->QuadrilateralLines() ||
            DiamondLines(current_rs) != DiamondLines(default_rasterizer_state) ||
            BiasedTriangles(current_rs) != BiasedTriangles(default_rasterizer_state) ||
            (default_rasterizer_state->ForcedSampleCount() > 1 &&
             current_rs->Wireframe() != default_rasterizer_state->Wireframe()))
          InvalidateRenderPipeline();
      }
      state_.Rasterizer.RasterizerState = nullptr;
      dirty_state.set(DirtyState::RasterizerState);
    }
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
    IMTLD3D11RasterizerState *current_rs =
        state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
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

  template <CommandWithContext<ArgumentEncodingContext> cmd> void EmitST(cmd &&fn);
  template <CommandWithContext<ArgumentEncodingContext> cmd> void EmitOP(cmd &&fn);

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
  // with a predicate set
  virtual bool SkipsPredicated() = 0;

  template <typename T> moveonly_list<T> AllocateCommandData(size_t n = 1);

  std::tuple<WMT::Buffer, uint64_t> AllocateStagingBuffer(size_t size, size_t alignment);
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
  void PrepareTextureUse(std::span<const Rc<Texture>> textures);
  // the immediate context moves the textures of its device a view made an allocation with Metal's format view
  // (MTLD3D11Device::PrepareFormatView). every record-time use of a texture comes after it: PrepareShaderTextureUse,
  // and PrepareTextureUse, which ExecuteCommandList calls for each region of the list before the region's commands
  void MoveToFormatViews();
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
  struct FragmentAccess {
    D3D11ResourceCommon *resource;
    bool written;
  };
  std::vector<FragmentAccess> pass_fragment_access_;
  // whether a pixel shader of the pass wrote any of them: until one has, only what a pre-raster stage writes orders
  bool pass_fragment_written_ = false;
  // their places in the list, once it is long: a pass of a G-buffer samples hundreds of textures, and every draw
  // looks up each resource its stages use
  std::unordered_map<D3D11ResourceCommon *, uint32_t> pass_fragment_index_;
  static constexpr size_t kFragmentAccessLinear = 32;

  FragmentAccess *
  FindFragmentAccess(D3D11ResourceCommon *resource) {
    if (pass_fragment_access_.size() <= kFragmentAccessLinear) {
      for (auto &access : pass_fragment_access_)
        if (access.resource == resource)
          return &access;
      return nullptr;
    }
    auto found = pass_fragment_index_.find(resource);
    return found == pass_fragment_index_.end() ? nullptr : &pass_fragment_access_[found->second];
  }

  void
  ClearFragmentAccess() {
    pass_fragment_access_.clear();
    pass_fragment_index_.clear();
    pass_fragment_written_ = false;
    fragment_recent_ = {};
  }

  // MULLION_D3D11_HOIST_UPDATES (on unless 0, read once): an upload into a resource no draw of the open render pass
  // has used (UpdateSubresource of a texture or a default buffer) is encoded in a blit pass before the render pass,
  // which keeps going: a blit ends a render pass, and the next one loads what it stored, about 40 us for a 1080p
  // target and its depth on an M6, for each texture of glyphs or of a video frame updated between draws. the draws
  // before the upload do not read the resource and the ones after it see what it wrote, as they would. the prelude is
  // run where the pass starts on the encoding thread, so encoders are numbered in the order the GPU runs them
  using Prelude = std::vector<std::function<void(ArgumentEncodingContext &)>>;
  std::shared_ptr<Prelude> pass_prelude_;
  // what the open render pass's draws have used: its targets, and each binding of a stage, vertex and index buffer,
  // stream output target and argument buffer as a draw takes it (recorded when bindings change, not every draw)
  std::unordered_set<D3D11ResourceCommon *> pass_used_;
  // of those, the ones its draws may write: its targets, UAVs and stream output targets
  std::unordered_set<D3D11ResourceCommon *> pass_written_;
  D3D11ResourceCommon *pass_index_buffer_ = nullptr;

  static bool
  HoistsUpdates() {
    static const bool hoists = env::getEnvVar("MULLION_D3D11_HOIST_UPDATES") != "0";
    return hoists;
  }

  // the resources recorded last, by a few bits of their address, in front of the sets: a draw binds the same ones
  // again and again, and maps the same constant buffer every time (d3d11_perf_probe draws_map)
  static constexpr size_t kPassRecent = 16;
  std::array<D3D11ResourceCommon *, kPassRecent> pass_used_recent_{}, pass_written_recent_{};

  static size_t
  RecentSlot(D3D11ResourceCommon *resource) {
    return (reinterpret_cast<uintptr_t>(resource) >> 6) % kPassRecent;
  }

  void
  UsedInPass(D3D11ResourceCommon *resource) {
    if (!pass_prelude_ || !resource)
      return;
    auto &recent = pass_used_recent_[RecentSlot(resource)];
    if (recent == resource)
      return;
    recent = resource;
    pass_used_.insert(resource);
  }

  void
  WrittenInPass(D3D11ResourceCommon *resource) {
    if (!pass_prelude_ || !resource)
      return;
    auto &recent = pass_written_recent_[RecentSlot(resource)];
    if (recent == resource)
      return;
    recent = resource;
    UsedInPass(resource);
    pass_written_.insert(resource);
  }

  // the prelude of the open render pass, where an upload into `resource` can go instead of ending the pass
  Prelude *
  HoistedUpdate(D3D11ResourceCommon *resource) {
    if (!pass_prelude_ || !resource || pass_used_.contains(resource))
      return nullptr;
    // what the pass does with it after this is ordered after the prelude's upload too, but nothing else may go
    // before the pass now that it is written
    WrittenInPass(resource);
    return pass_prelude_.get();
  }

  // the prelude, for a copy on the GPU into what no draw of the pass has used from what none has written: the draws
  // before it read the source as it was before the pass too
  Prelude *
  HoistedCopy(D3D11ResourceCommon *destination, D3D11ResourceCommon *source) {
    if (!source || source == destination || pass_written_.contains(source))
      return nullptr;
    return HoistedUpdate(destination);
  }

  // MULLION_D3D11_RENAME_COPIES (on unless 0, read once): a copy on the GPU over the whole of a buffer the open render
  // pass has used, from one no draw of it writes, goes in the prelude too, into a new allocation of the buffer the
  // draws after it bind, as an UpdateSubresource of the whole buffer renames it (an engine copying each draw's
  // constants from a buffer of them, d3d11_perf_probe draws_copies). the draws before it keep the allocation they
  // read; a buffer a shader may write (kD3D11OutputBindFlags) has no other allocation to take
  struct RenamedCopy {
    Prelude *prelude;
    Rc<BufferAllocation> allocation;
    uint32_t suballocation;
  };

  static bool
  RenamesCopies() {
    static const bool renames = env::getEnvVar("MULLION_D3D11_RENAME_COPIES") != "0";
    return renames;
  }

  std::optional<RenamedCopy>
  RenamedCopyDestination(ID3D11Resource *destination, D3D11ResourceCommon *source, uint32_t offset, uint32_t length) {
    if (!pass_prelude_ || !RenamesCopies() || !source || offset || pass_written_.contains(source) ||
        source == GetResourceCommon(destination))
      return {};
    UINT buffer_length = 0, bind_flags = 0;
    auto dynamic = GetDynamicBuffer(destination, &buffer_length, &bind_flags);
    if (!dynamic || length != buffer_length)
      return {};
    // renamed in order with the commands (MapResource marks it written in the pass)
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(MapResource(destination, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      return {};
    auto [allocation, suballocation] = GetDynamicBufferAllocation(dynamic);
    return RenamedCopy{pass_prelude_.get(), allocation, suballocation};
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

  template <typename Fn>
  static void
  AddPrelude(Prelude *prelude, Fn &&fn) {
    auto shared = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));
    prelude->push_back([shared](ArgumentEncodingContext &enc) { (*shared)(enc); });
  }

  // the resources a stage's shader uses, each with whether it writes it; with Reads false, only those it writes
  template <bool Reads = true, typename Fn>
  void
  EachStageResource(PipelineStage stage, Fn &&fn) {
    auto &bindings = state_.ShaderStages[stage];
    auto shader = bindings.Shader ? bindings.Shader->GetManagedShader() : nullptr;
    if (!shader)
      return;
    const auto &reflection = shader->reflection();
    constexpr auto bits = std::numeric_limits<decltype(reflection.SRVSlotMaskLo)>::digits;
    if constexpr (Reads) {
      for (const auto &[slot, entry] : bindings.SRVs) {
        auto mask = slot < bits ? reflection.SRVSlotMaskLo : reflection.SRVSlotMaskHi;
        if ((mask >> (slot % bits)) & 1)
          fn(entry.SRV->resource_.ptr(), false);
      }
      for (const auto &[slot, entry] : bindings.ConstantBuffers)
        if ((reflection.ConstantBufferSlotMask >> slot) & 1)
          fn(entry.Buffer.ptr(), false);
    }
    if (!reflection.UAVSlotMask)
      return;
    for (const auto &[slot, entry] : state_.OutputMerger.UAVs)
      if ((reflection.UAVSlotMask >> slot) & 1)
        fn(entry.View->resource_.ptr(), true);
  }

  template <bool IndexedDraw>
  bool
  PreRasterAfterFragment(ID3D11Buffer *pArgs) {
    if (pass_fragment_access_.empty())
      return false;
    bool after = false;
    auto check = [&](D3D11ResourceCommon *resource, bool written) {
      if (!resource || after)
        return;
      if (auto access = FindFragmentAccess(resource); access && (written || access->written))
        after = true;
    };
    // a read orders nothing until a pixel shader of the pass has written, and a stage writes only through the
    // output merger's UAVs or stream output: without them bound, nothing is looked at
    if (!pass_fragment_written_) {
      if (!state_.OutputMerger.UAVs.any_bound() && !state_.StreamOutput.Targets.any_bound())
        return false;
      for (auto stage : {PipelineStage::Vertex, PipelineStage::Hull, PipelineStage::Domain, PipelineStage::Geometry})
        EachStageResource<false>(stage, check);
      for (const auto &[slot, entry] : state_.StreamOutput.Targets)
        check(entry.Buffer.ptr(), true);
      return after;
    }
    for (auto stage : {PipelineStage::Vertex, PipelineStage::Hull, PipelineStage::Domain, PipelineStage::Geometry})
      EachStageResource(stage, check);
    if (auto layout = state_.InputAssembler.InputLayout.ptr()) {
      auto mask = layout->GetManagedInputLayout()->input_slot_mask();
      for (const auto &[slot, entry] : state_.InputAssembler.VertexBuffers)
        if ((mask >> slot) & 1)
          check(entry.Buffer.ptr(), false);
    }
    if constexpr (IndexedDraw)
      check(state_.InputAssembler.IndexBuffer.ptr(), false);
    if (pArgs)
      check(GetResourceCommon(pArgs), false);
    for (const auto &[slot, entry] : state_.StreamOutput.Targets)
      check(entry.Buffer.ptr(), true);
    return after;
  }

  // the accesses recorded last, by a few bits of their resource's address: a draw's pixel shader reads what the one
  // before it read (RecentSlot)
  struct RecentFragmentAccess {
    D3D11ResourceCommon *resource = nullptr;
    bool written = false;
  };
  std::array<RecentFragmentAccess, kPassRecent> fragment_recent_{};

  void
  RecordFragmentAccess() {
    EachStageResource(PipelineStage::Pixel, [&](D3D11ResourceCommon *resource, bool written) {
      if (!resource)
        return;
      auto &recent = fragment_recent_[RecentSlot(resource)];
      if (recent.resource == resource && (recent.written || !written))
        return;
      recent = {resource, written};
      pass_fragment_written_ |= written;
      if (auto access = FindFragmentAccess(resource)) {
        access->written |= written;
        return;
      }
      pass_fragment_access_.push_back({resource, written});
      if (pass_fragment_access_.size() == kFragmentAccessLinear + 1)
        for (uint32_t i = 0; i < pass_fragment_access_.size(); i++)
          pass_fragment_index_[pass_fragment_access_[i].resource] = i;
      else if (pass_fragment_access_.size() > kFragmentAccessLinear + 1)
        pass_fragment_index_[resource] = uint32_t(pass_fragment_access_.size() - 1);
    });
  }

  void PrepareShaderTextureUse(bool compute) {
    MoveToFormatViews();
    if (!device->shares_with_d3d12)
      return;
    std::vector<Rc<Texture>> textures;
    for (unsigned i = 0; i < state_.ShaderStages.size(); i++) {
      auto stage = PipelineStage(i);
      if ((stage == PipelineStage::Compute) != compute)
        continue;
      auto &bindings = state_.ShaderStages[stage];
      auto shader = bindings.Shader ? bindings.Shader->GetManagedShader() : nullptr;
      if (!shader)
        continue;
      const auto &reflection = shader->reflection();
      constexpr auto bits = std::numeric_limits<decltype(reflection.SRVSlotMaskLo)>::digits;
      for (const auto &[slot, entry] : bindings.SRVs) {
        auto mask = slot < bits ? reflection.SRVSlotMaskLo : reflection.SRVSlotMaskHi;
        if ((mask >> (slot % bits)) & 1)
          if (auto texture = entry.SRV->texture())
            textures.push_back(std::move(texture));
      }
      auto &uavs = compute ? state_.ComputeStageUAV.UAVs : state_.OutputMerger.UAVs;
      for (const auto &[slot, entry] : uavs)
        if (reflection.UAVSlotMask & (uint64_t(1) << slot))
          if (auto texture = entry.View->texture())
            textures.push_back(std::move(texture));
    }
    if (!compute) {
      for (unsigned i = 0; i < state_.OutputMerger.NumRTVs; i++)
        if (auto &rtv = state_.OutputMerger.RTVs[i])
          textures.push_back(rtv->texture());
      if (auto &dsv = state_.OutputMerger.DSV)
        textures.push_back(dsv->texture());
    }
    PrepareTextureUse(textures);
  }

  std::pair<BufferAllocation *, uint32_t>
  GetDynamicBufferAllocation(Rc<DynamicBuffer> &dynamic);

  uint64_t *allocated_encoder_argbuf_size_ = nullptr;

  uint64_t PreAllocateArgumentBuffer(size_t size, size_t alignment) {
    assert(allocated_encoder_argbuf_size_ && "otherwise invalid call");
    std::size_t adjustment = align_forward_adjustment((void *)*allocated_encoder_argbuf_size_, alignment);
    auto aligned = *allocated_encoder_argbuf_size_ + adjustment;
    *allocated_encoder_argbuf_size_ = aligned + size;
    return aligned;
  }

  template <PipelineStage stage, PipelineKind kind>
  void
  UploadShaderStageResourceBinding() {
    auto &ShaderStage = state_.ShaderStages[stage];
    if (!ShaderStage.Shader) {
      return;
    }
    auto &UAVBindingSet = stage == PipelineStage::Compute ? state_.ComputeStageUAV.UAVs : state_.OutputMerger.UAVs;

    auto managed_shader = ShaderStage.Shader->GetManagedShader();
    // stream output alone is a geometry shader object without a shader
    if (!managed_shader)
      return;
    const MTL_SHADER_REFLECTION *reflection = &managed_shader->reflection();

    if (device->shares_with_d3d12) {
      for (const auto &[slot, entry] : ShaderStage.ConstantBuffers)
        if ((uint64_t(reflection->ConstantBufferSlotMask) >> slot) & 1)
          UseWrappedResource(entry.Buffer.ptr(), {}, false);
      constexpr auto bits = std::numeric_limits<decltype(reflection->SRVSlotMaskLo)>::digits;
      for (const auto &[slot, entry] : ShaderStage.SRVs) {
        auto mask = slot < bits ? reflection->SRVSlotMaskLo : reflection->SRVSlotMaskHi;
        if ((mask >> (slot % bits)) & 1)
          UseWrappedView(entry.SRV.ptr(), false);
      }
      for (const auto &[slot, entry] : UAVBindingSet)
        if ((reflection->UAVSlotMask >> slot) & 1)
          UseWrappedView(entry.View.ptr(), true);
    }

    bool dirty_cbuffer = ShaderStage.ConstantBuffers.any_dirty_masked(reflection->ConstantBufferSlotMask);
    bool dirty_sampler = ShaderStage.Samplers.any_dirty_masked(reflection->SamplerSlotMask);
    bool dirty_srv = ShaderStage.SRVs.any_dirty_masked(reflection->SRVSlotMaskHi, reflection->SRVSlotMaskLo);
    bool uav_bound = UAVBindingSet.any_bound_masked(reflection->UAVSlotMask);
    if (!dirty_cbuffer && !dirty_sampler && !dirty_srv && !uav_bound)
      return;
    if (pass_prelude_ && stage != PipelineStage::Compute) {
      for (const auto &[slot, entry] : ShaderStage.ConstantBuffers)
        UsedInPass(entry.Buffer.ptr());
      for (const auto &[slot, entry] : ShaderStage.SRVs)
        UsedInPass(entry.SRV->resource_.ptr());
      for (const auto &[slot, entry] : UAVBindingSet)
        WrittenInPass(entry.View->resource_.ptr());
    }

    if (reflection->NumConstantBuffers && dirty_cbuffer) {
      // a pointer and a size for each
      auto ConstantBufferCount = reflection->NumConstantBuffers;
      auto offset = PreAllocateArgumentBuffer(ConstantBufferCount * 2 * sizeof(uint64_t), 32);
      EmitST([=, cb = managed_shader->constant_buffers_info()](ArgumentEncodingContext &enc) {
        enc.encodeConstantBuffers<stage, kind>(reflection, cb, offset);
      });
      ShaderStage.ConstantBuffers.clear_dirty();
    }

    if (reflection->NumArguments && (dirty_sampler || dirty_srv || uav_bound)) {
      auto ArgumentTableQwords = reflection->ArgumentTableQwords;
      auto offset = PreAllocateArgumentBuffer(ArgumentTableQwords << 3, 32);
      EmitST([=, arg = managed_shader->arguments_info()](ArgumentEncodingContext &enc) {
        enc.encodeShaderResources<stage, kind>(reflection, arg, offset);
      });
      ShaderStage.Samplers.clear_dirty();
      ShaderStage.SRVs.clear_dirty();
      if (stage == PipelineStage::Pixel || stage == PipelineStage::Compute) {
        UAVBindingSet.clear_dirty();
      }
    }
  }

  void
  UpdateVertexBuffer() {
    if (!state_.InputAssembler.InputLayout)
      return;

    uint32_t slot_mask = state_.InputAssembler.InputLayout->GetManagedInputLayout()->input_slot_mask();
    if (slot_mask == 0) // effectively empty input layout
      return;

    auto &VertexBuffers = state_.InputAssembler.VertexBuffers;
    if (!VertexBuffers.any_dirty_masked((uint64_t)slot_mask))
      return;
    if (pass_prelude_)
      for (const auto &[slot, entry] : VertexBuffers)
        UsedInPass(entry.Buffer.ptr());

    uint32_t num_slots = __builtin_popcount(slot_mask);
    auto offset = PreAllocateArgumentBuffer(16 * num_slots, 32);

    if (cmdbuf_state == CommandBufferState::TessellationRenderPipelineReady) {
      EmitST([=](ArgumentEncodingContext &enc) { enc.encodeVertexBuffers<PipelineKind::Tessellation>(slot_mask, offset); });
    }
    if (cmdbuf_state == CommandBufferState::GeometryRenderPipelineReady) {
      EmitST([=](ArgumentEncodingContext &enc) { enc.encodeVertexBuffers<PipelineKind::Geometry>(slot_mask, offset); });
    }
    if (cmdbuf_state == CommandBufferState::RenderPipelineReady) {
      EmitST([=](ArgumentEncodingContext &enc) { enc.encodeVertexBuffers<PipelineKind::Ordinary>(slot_mask, offset); });
    }

    VertexBuffers.clear_dirty_mask(slot_mask);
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

    if (pShader) {
      if (auto expected = com_cast<IMTLD3D11Shader>(pShader)) {
        if (ShaderStage.Shader.ptr() == expected.ptr()) {
          return;
        }
        ShaderStage.Shader = expected.ptr();
        ShaderStage.ConstantBuffers.set_dirty();
        ShaderStage.SRVs.set_dirty();
        ShaderStage.Samplers.set_dirty();
        if constexpr (stage == PipelineStage::Vertex) {
          state_.InputAssembler.VertexBuffers.set_dirty();
        }
        if constexpr (stage == PipelineStage::Compute) {
          state_.ComputeStageUAV.UAVs.set_dirty();
        } else {
          state_.OutputMerger.UAVs.set_dirty();
        }
      } else {
        D3D11_ASSERT(0 && "unexpected shader object");
      }
    } else {
      // a stage cleared that has no shader changes no pipeline: a state manager clears the hull, domain and
      // geometry stages before every draw
      if (!ShaderStage.Shader)
        return;
      ShaderStage.Shader = nullptr;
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

    for (unsigned slot = StartSlot; slot < StartSlot + NumBuffers; slot++) {
      auto pConstantBuffer = ppConstantBuffers[slot - StartSlot];
      if (pConstantBuffer) {
        // Windows reports the full default range; encoding clips it to the buffer (D3D11.3 5.3.4.3.2)
        UINT FirstConstant = pFirstConstant ? pFirstConstant[slot - StartSlot] : 0;
        UINT NumConstants = pNumConstants ? pNumConstants[slot - StartSlot]
                                          : D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
        bool replaced = false;
        auto &entry = ShaderStage.ConstantBuffers.bind(slot, {pConstantBuffer}, replaced);
        if (!replaced) {
          if (FirstConstant != entry.FirstConstant || NumConstants != entry.NumConstants) {
            ShaderStage.ConstantBuffers.set_dirty(slot);
            entry.FirstConstant = FirstConstant;
            entry.NumConstants = NumConstants;
            EmitST([=, offset = FirstConstant << 4, length = NumConstants << 4](ArgumentEncodingContext &enc) {
              enc.bindConstantBufferOffset<Stage>(slot, offset, length);
            });
          }
          continue;
        }
        entry.FirstConstant = FirstConstant;
        entry.NumConstants = NumConstants;
        entry.Buffer = GetResourceCommon(pConstantBuffer);
        EmitST([=, buffer = entry.Buffer->buffer(), offset = entry.FirstConstant << 4,
                length = entry.NumConstants << 4](ArgumentEncodingContext &enc) mutable {
          enc.bindConstantBuffer<Stage>(slot, offset, length, forward_rc(buffer));
        });
      } else {
        // BIND NULL
        if (ShaderStage.ConstantBuffers.unbind(slot)) {
          EmitST([=](ArgumentEncodingContext &enc) { enc.bindConstantBuffer<Stage>(slot, 0, 0, {}); });
        }
      }
    }
  }

  template <PipelineStage Stage>
  void
  GetConstantBuffer(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppConstantBuffers, UINT *pFirstConstant, UINT *pNumConstants
  ) {
    std::lock_guard<mutex_t> lock(mutex);

    auto &ShaderStage = state_.ShaderStages[Stage];

    for (auto i = 0u; i < NumBuffers; i++) {
      if (ShaderStage.ConstantBuffers.test_bound(uint64_t(StartSlot) + i)) {
        auto &cb = ShaderStage.ConstantBuffers.at(StartSlot + i);
        if (ppConstantBuffers) {
          cb.Buffer->QueryInterface(IID_PPV_ARGS(&ppConstantBuffers[i]));
        }
        if (pFirstConstant) {
          pFirstConstant[i] = cb.FirstConstant;
        }
        if (pNumConstants) {
          pNumConstants[i] = cb.NumConstants;
        }
      } else {
        if (ppConstantBuffers) {
          ppConstantBuffers[i] = nullptr;
        }
        if (pFirstConstant) {
          pFirstConstant[i] = 0;
        }
        if (pNumConstants) {
          pNumConstants[i] = D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
        }
      }
    }
  }

  template <PipelineStage Stage>
  bool
  ValidateSRVHazard(D3D11ShaderResourceView *pView) {
    if (pView->hazardsFree())
      return true;

    /**
    At the moment, Graphics and Compute handles hazard tracking separately
    This might be not enough per D3D11 spec
    */

    if constexpr (Stage == PipelineStage::Compute) {
      for (const auto &[Slot, Bound] : state_.ComputeStageUAV.UAVs) {
        if (CheckOverlap(Bound.View.ptr(), pView))
          return false;
      }
      return true;
    } else {
      // RTV
      for (unsigned Slot = 0; Slot < state_.OutputMerger.NumRTVs; Slot++) {
        if (state_.OutputMerger.RTVs[Slot] && CheckOverlap(state_.OutputMerger.RTVs[Slot].ptr(), pView))
          return false;
      }

      // DSV
      if (state_.OutputMerger.DSV && CheckOverlap(state_.OutputMerger.DSV.ptr(), pView))
        return false;

      if (pView->bindFlags() & D3D11_BIND_UNORDERED_ACCESS) {
        // UAV
        for (unsigned Slot = state_.OutputMerger.NumRTVs; Slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; Slot++) {
          if (state_.OutputMerger.UAVs.test_bound(Slot) &&
              CheckOverlap(state_.OutputMerger.UAVs[Slot].View.ptr(), pView)) {
            return false;
          }
        }
      } else if (pView->bindFlags() & D3D11_BIND_STREAM_OUTPUT) {
        // SO
        for (unsigned Slot = 0; Slot < 4; Slot++) {
          if (state_.StreamOutput.Targets.test_bound(Slot) &&
              CheckOverlap(state_.StreamOutput.Targets[Slot].Buffer.ptr(), pView))
            return false;
        }
      }

      return true;
    }
  }

  template <PipelineStage Stage>
  void
  SetShaderResource(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *ppShaderResourceViews) {
    if (!SRVBindingSet::holds(StartSlot, NumViews))
      return;
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;


    auto &ShaderStage = state_.ShaderStages[Stage];
    for (unsigned slot = StartSlot; slot < StartSlot + NumViews; slot++) {
      auto pView = static_cast<D3D11ShaderResourceView *>(ppShaderResourceViews[slot - StartSlot]);
      if (pView && ValidateSRVHazard<Stage>(pView)) {
        bool replaced = false;
        auto &entry = ShaderStage.SRVs.bind(slot, {pView}, replaced, !pView->hazardsFree());
        if (!replaced)
          continue;
        entry.SRV = pView;
        if (auto buffer = entry.SRV->buffer()) {
          EmitST([=, buffer = std::move(buffer), viewId = pView->viewId(),
                slice = pView->bufferSlice()](ArgumentEncodingContext &enc) mutable {
            enc.bindBuffer<Stage>(slot, forward_rc(buffer), viewId, slice);
          });
        } else {
          EmitST([=, texture = pView->texture(), viewId = pView->viewId()](ArgumentEncodingContext &enc) mutable {
            enc.bindTexture<Stage>(slot, forward_rc(texture), viewId);
          });
        }
      } else {
        // BIND NULL
        if (ShaderStage.SRVs.unbind(slot)) {
          EmitST([=](ArgumentEncodingContext& enc) {
            enc.bindBuffer<Stage>(slot, {}, 0, {});
          });
        }
      }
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
  SetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *ppSamplers) {
    if (!SamplerBindingSet::holds(StartSlot, NumSamplers))
      return;
    std::lock_guard<mutex_t> lock(mutex);
    if (EmulatesD3D10())
      return;

    bool was_minmax = false;
    if constexpr (Stage == PipelineStage::Pixel)
      was_minmax = PixelMinMaxFiltering();
    auto &ShaderStage = state_.ShaderStages[Stage];
    for (unsigned Slot = StartSlot; Slot < StartSlot + NumSamplers; Slot++) {
      auto pSampler = static_cast<D3D11SamplerState *>(ppSamplers[Slot - StartSlot]);
      if (pSampler) {
        bool replaced = false;
        auto &entry = ShaderStage.Samplers.bind(Slot, {pSampler}, replaced);
        if (!replaced)
          continue;
        entry.Sampler = pSampler;
        EmitST([=, sampler = pSampler->sampler()](ArgumentEncodingContext &enc) mutable {
          enc.bindSampler<Stage>(Slot, forward_rc(sampler));
        });
      } else {
        // BIND NULL
        if (ShaderStage.Samplers.unbind(Slot)) {
          EmitST([=](ArgumentEncodingContext& enc) {
            enc.bindSampler<Stage>(Slot, {});
          });
        }
      }
    }
    if constexpr (Stage == PipelineStage::Pixel)
      if (was_minmax != PixelMinMaxFiltering())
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

#pragma region InputAssembler

  bool
  ValidateIAHazard(D3D11ResourceCommon *pBuffer) {
    if (pBuffer->hazardsFree())
      return true;

    /**
    At the moment, Graphics and Compute handles hazard tracking separately
    This might be not enough per D3D11 spec

    RTV and DSV unchecked because they can't be buffer
    */

    if (pBuffer->bindFlags() & D3D11_BIND_UNORDERED_ACCESS) {
      // UAV
      for (unsigned Slot = state_.OutputMerger.MinUAVBinding; Slot < state_.OutputMerger.MaxUAVBinding; Slot++) {
        if (state_.OutputMerger.UAVs.test_bound(Slot) &&
            CheckOverlap(state_.OutputMerger.UAVs[Slot].View.ptr(), pBuffer)) {
          return false;
        }
      }
    } else if (pBuffer->bindFlags() & D3D11_BIND_STREAM_OUTPUT) {
      // SO
      for (unsigned Slot = 0; Slot < 4; Slot++) {
        if (state_.StreamOutput.Targets.test_bound(Slot) &&
            CheckOverlap(state_.StreamOutput.Targets[Slot].Buffer.ptr(), pBuffer))
          return false;
      }
    }

    return true;
  }

  void
  SetVertexBuffers(
      UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppVertexBuffers, const UINT *pStrides, const UINT *pOffsets
  ) {
    std::lock_guard<mutex_t> lock(mutex);

    auto &VertexBuffers = state_.InputAssembler.VertexBuffers;
    // as Wine's wined3d: a range that starts past the slots is dropped, and one that runs past them keeps what fits
    if (!VertexBuffers.holds(StartSlot, 1))
      return;
    NumBuffers = std::min<UINT>(NumBuffers, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - StartSlot);
    for (unsigned slot = StartSlot; slot < StartSlot + NumBuffers; slot++) {
      auto pVertexBuffer = GetResourceCommon(ppVertexBuffers[slot - StartSlot]);
      // a null array binds 0, whether the slot's buffer is new or the one bound already
      const UINT Stride = pStrides ? pStrides[slot - StartSlot] : 0;
      const UINT Offset = pOffsets ? pOffsets[slot - StartSlot] : 0;
      if (pVertexBuffer && (pVertexBuffer->bindFlags() & D3D11_BIND_VERTEX_BUFFER) && ValidateIAHazard(pVertexBuffer)) {
        bool replaced = false;
        auto &entry = VertexBuffers.bind(slot, {pVertexBuffer}, replaced, !pVertexBuffer->hazardsFree());
        if (!replaced) {
          // the buffer at the offset and stride it has is bound already
          if (Stride == entry.Stride && Offset == entry.Offset)
            continue;
          VertexBuffers.set_dirty(slot);
          entry.Stride = Stride;
          entry.Offset = Offset;
          EmitST([=, offset = entry.Offset,
                stride = entry.Stride](ArgumentEncodingContext &enc) mutable {
            enc.bindVertexBufferOffset(slot, offset, stride);
          });
          continue;
        }
        entry.Stride = Stride;
        entry.Offset = Offset;
        entry.Buffer = pVertexBuffer;
          EmitST([=, buffer = entry.Buffer->buffer(), offset = entry.Offset,
                stride = entry.Stride](ArgumentEncodingContext &enc) mutable {
            enc.bindVertexBuffer(slot, offset, stride, forward_rc(buffer));
        });
      } else {
        if (VertexBuffers.unbind(slot)) {
          EmitST([=](ArgumentEncodingContext& enc) {
            enc.bindVertexBuffer(slot, 0, 0, {});
          });
        }
      }
    }
  }

  void
  GetVertexBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppVertexBuffers, UINT *pStrides, UINT *pOffsets) {
    std::lock_guard<mutex_t> lock(mutex);

    auto &VertexBuffers = state_.InputAssembler.VertexBuffers;
    for (unsigned i = 0; i < NumBuffers; i++) {
      if (!VertexBuffers.test_bound(uint64_t(StartSlot) + i)) {
        if (ppVertexBuffers != NULL)
          ppVertexBuffers[i] = nullptr;
        if (pStrides != NULL)
          pStrides[i] = 0;
        if (pOffsets != NULL)
          pOffsets[i] = 0;
        continue;
      }
      auto &VertexBuffer = state_.InputAssembler.VertexBuffers[i + StartSlot];
      if (ppVertexBuffers != NULL) {
        VertexBuffer.Buffer->QueryInterface(IID_PPV_ARGS(&ppVertexBuffers[i]));
      }
      if (pStrides != NULL)
        pStrides[i] = VertexBuffer.Stride;
      if (pOffsets != NULL)
        pOffsets[i] = VertexBuffer.Offset;
    }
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
    if (auto staging_dst = GetStagingResource(pDstResource, DstSubresource)) {
      if (auto staging_src = GetStagingResource(pSrcResource, SrcSubresource)) {
        SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
        UseCopyDestination(staging_dst);
        UseCopySource(staging_src);
        EmitOP([dst_ = std::move(staging_dst), src_ = std::move(staging_src), DstX,
                SrcX = SrcBox.left, Size = SrcBox.right - SrcBox.left](ArgumentEncodingContext& enc) {
          auto [src, src_offset] = enc.access(src_->buffer(), SrcX, Size, ResourceAccess::Read);
          auto [dst, dst_offset] = enc.access(dst_->buffer(), DstX, Size, ResourceAccess::Write);
          auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
          cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
          cmd.copy_length = Size;
          cmd.src = src->buffer();
          cmd.src_offset = SrcX + src_offset;
          cmd.dst = dst->buffer();
          cmd.dst_offset = DstX + dst_offset;
        });
        promote_flush = true;
      } else if (auto src = GetResourceCommon(pSrcResource)) {
        // copy from device to staging: before the open render pass where it can (HoistedCopy), as a readback of what
        // the pass's draws have not written
        auto hoisted = HoistedCopy(GetResourceCommon(pDstResource), src);
        if (!hoisted)
          SwitchToBlitEncoder(CommandBufferState::ReadbackBlitEncoderActive);
        UseCopyDestination(staging_dst);
        auto copy_op = [src_ = src->buffer(), dst_ = std::move(staging_dst), DstX, SrcBox](ArgumentEncodingContext &enc) {
          auto [src, src_offset] = enc.access(src_, SrcBox.left, SrcBox.right - SrcBox.left, ResourceAccess::Read);
          auto [dst, dst_offset] = enc.access(dst_->buffer(), DstX, SrcBox.right - SrcBox.left, ResourceAccess::Write);
          auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
          cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
          cmd.copy_length = SrcBox.right - SrcBox.left;
          cmd.src = src->buffer();;
          cmd.src_offset = SrcBox.left + src_offset;
          cmd.dst = dst->buffer();
          cmd.dst_offset = DstX + dst_offset;
        };
        if (hoisted)
          AddPrelude(hoisted, std::move(copy_op));
        else
          EmitOP(std::move(copy_op));
        promote_flush = true;
      } else {
        UNREACHABLE
      }
    } else if (auto dst = GetResourceCommon(pDstResource)) {
      if (auto staging_src = GetStagingResource(pSrcResource, SrcSubresource)) {
        auto hoisted = HoistedCopy(dst, GetResourceCommon(pSrcResource));
        auto renamed = hoisted ? std::nullopt
                               : RenamedCopyDestination(pDstResource, GetResourceCommon(pSrcResource), DstX,
                                                        SrcBox.right - SrcBox.left);
        if (renamed) {
          UseCopySource(staging_src);
          AddPrelude(renamed->prelude, [src_ = std::move(staging_src), SrcBox, allocation = renamed->allocation,
                                        suballocation = renamed->suballocation](ArgumentEncodingContext &enc) {
            auto [src, src_offset] =
                enc.access(src_->buffer(), SrcBox.left, SrcBox.right - SrcBox.left, ResourceAccess::Read);
            auto [dst, dst_offset] = RenamedCopyWrite(enc, allocation.ptr(), suballocation);
            auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
            cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
            cmd.copy_length = SrcBox.right - SrcBox.left;
            cmd.src = src->buffer();
            cmd.src_offset = SrcBox.left + src_offset;
            cmd.dst = dst;
            cmd.dst_offset = dst_offset;
          });
          UseWrappedSubresource(pSrcResource, SrcSubresource, false);
          return;
        }
        if (!hoisted)
          SwitchToBlitEncoder(CommandBufferState::UpdateBlitEncoderActive);
        UseCopySource(staging_src);
        auto copy_op = [dst_ = dst->buffer(), src_ = std::move(staging_src), DstX, SrcBox](ArgumentEncodingContext &enc) {
          auto [src, src_offset] = enc.access(src_->buffer(), SrcBox.left, SrcBox.right - SrcBox.left, ResourceAccess::Read);
          auto [dst, dst_offset] = enc.access(dst_, DstX, SrcBox.right - SrcBox.left, ResourceAccess::Write);
          auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
          cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
          cmd.copy_length = SrcBox.right - SrcBox.left;
          cmd.src = src->buffer();
          cmd.src_offset = SrcBox.left + src_offset;
          cmd.dst = dst->buffer();;
          cmd.dst_offset = DstX + dst_offset;
        };
        if (hoisted)
          AddPrelude(hoisted, std::move(copy_op));
        else
          EmitOP(std::move(copy_op));
      } else if (auto src = GetResourceCommon(pSrcResource)) {
        // on-device copy: before the open render pass where it can (HoistedCopy, RenamedCopyDestination)
        auto hoisted = HoistedCopy(dst, src);
        auto renamed =
            hoisted ? std::nullopt : RenamedCopyDestination(pDstResource, src, DstX, SrcBox.right - SrcBox.left);
        if (renamed) {
          AddPrelude(renamed->prelude, [src_ = src->buffer(), SrcBox, allocation = renamed->allocation,
                                        suballocation = renamed->suballocation](ArgumentEncodingContext &enc) {
            auto [src, src_offset] = enc.access(src_, SrcBox.left, SrcBox.right - SrcBox.left, ResourceAccess::Read);
            auto [dst, dst_offset] = RenamedCopyWrite(enc, allocation.ptr(), suballocation);
            auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
            cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
            cmd.copy_length = SrcBox.right - SrcBox.left;
            cmd.src = src->buffer();
            cmd.src_offset = SrcBox.left + src_offset;
            cmd.dst = dst;
            cmd.dst_offset = dst_offset;
          });
          UseWrappedSubresource(pSrcResource, SrcSubresource, false);
          return;
        }
        if (!hoisted)
          SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
        auto copy_op = [dst_ = dst->buffer(), src_ = src->buffer(), DstX,
                               SrcBox](ArgumentEncodingContext& enc) {
          auto [src, src_offset] = enc.access(src_, SrcBox.left, SrcBox.right - SrcBox.left, ResourceAccess::Read);
          auto [dst, dst_offset] = enc.access(dst_, DstX, SrcBox.right - SrcBox.left, ResourceAccess::Write);
          auto &cmd = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
          cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
          cmd.copy_length = SrcBox.right - SrcBox.left;
          cmd.src = src->buffer();;
          cmd.src_offset = SrcBox.left + src_offset;
          cmd.dst = dst->buffer();;
          cmd.dst_offset = DstX + dst_offset;
        };
        if (hoisted)
          AddPrelude(hoisted, std::move(copy_op));
        else
          EmitOP(std::move(copy_op));
      } else {
        UNREACHABLE
      }
    } else {
      UNREACHABLE
    }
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
      chroma.DstOrigin.x /= chroma.DstFormat.SubsampleWidth;
      chroma.DstOrigin.y /= chroma.DstFormat.SubsampleHeight;
      chroma.Dst.Width /= chroma.DstFormat.SubsampleWidth;
      chroma.Dst.Height /= chroma.DstFormat.SubsampleHeight;
      CopyTextureBitcast(std::move(cmd));
      return CopyTextureBitcast(std::move(chroma));
    }
    // a staging texture is rows of bytes, a block or a texel after another: a copy with one goes by those, which the
    // two formats' compression does not change
    bool staging = GetStagingResource(cmd.pDst, cmd.DstSubresource) || GetStagingResource(cmd.pSrc, cmd.SrcSubresource);
    if (!staging && (cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_BC) != (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_BC)) {
      if (cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_BC) {
        return CopyTextureFromCompressed(std::move(cmd));
      } else {
        return CopyTextureToCompressed(std::move(cmd));
      }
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
        if (hoisted)
          AddPrelude(hoisted, std::move(copy_op));
        else
          EmitOP(std::move(copy_op));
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
          cmd_cptex.src = buffer;
          cmd_cptex.src_offset = buffer_offset;
          cmd_cptex.bytes_per_row = row_pitch;
          cmd_cptex.bytes_per_image = image_pitch;
          // the units in the destination's texels, which a mip smaller than a block does not have all of
          cmd_cptex.size = {std::min<uint64_t>(units_wide * dst_unit, cmd.Dst.Width - cmd.DstOrigin.x),
                            std::min<uint64_t>(units_high * dst_unit, cmd.Dst.Height - cmd.DstOrigin.y),
                            cmd.SrcSize.depth};
          cmd_cptex.dst = dst;
          cmd_cptex.slice = cmd.Dst.ArraySlice;
          cmd_cptex.level = cmd.Dst.MipLevel;
          cmd_cptex.origin = cmd.DstOrigin;
        };
        if (hoisted)
          AddPrelude(hoisted, std::move(copy_op));
        else
          EmitOP(std::move(copy_op));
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
          if (Forget_sRGB(dst_format) != Forget_sRGB(src_format) || overlap) {
            // overlapping copies read a pre-copy image (D3D11.3 5.6.2.1); Metal blits may overwrite it
            size_t bytes_per_row, bytes_per_image, bytes_total;
            if (cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_BC) {
              bytes_per_row = (align(cmd.SrcSize.width, 4u) >> 2) * cmd.SrcFormat.BytesPerTexel;
              bytes_per_image = bytes_per_row * (align(cmd.SrcSize.height, 4u) >> 2);
            } else {
              bytes_per_row = cmd.SrcSize.width * ((cmd.SrcFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32)
                                                         ? MTLGetTexelSize(src_format) : cmd.SrcFormat.BytesPerTexel);
              bytes_per_image = bytes_per_row * cmd.SrcSize.height;
            }
            bytes_total = bytes_per_image * cmd.SrcSize.depth;

            auto [buffer, offset] = enc.allocateTempBuffer(bytes_total, 256);
            auto &cmd_cpbuf = enc.encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer>();
            cmd_cpbuf.type = WMTBlitCommandCopyFromTextureToBuffer;
            cmd_cpbuf.src = src;
            cmd_cpbuf.slice = cmd.Src.ArraySlice;
            cmd_cpbuf.level = cmd.Src.MipLevel;
            cmd_cpbuf.origin = cmd.SrcOrigin;
            cmd_cpbuf.size = cmd.SrcSize;
            cmd_cpbuf.dst = buffer;
            cmd_cpbuf.offset = offset;
            cmd_cpbuf.bytes_per_row = bytes_per_row;
            cmd_cpbuf.bytes_per_image = bytes_per_image;
  
            auto &cmd_cptex = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture>();
            cmd_cptex.type = WMTBlitCommandCopyFromBufferToTexture;
            cmd_cptex.src = buffer;
            cmd_cptex.src_offset = offset;
            cmd_cptex.bytes_per_row = bytes_per_row;
            cmd_cptex.bytes_per_image = bytes_per_image;
            cmd_cptex.size = cmd.SrcSize;
            cmd_cptex.dst = dst;
            cmd_cptex.slice = cmd.Dst.ArraySlice;
            cmd_cptex.level = cmd.Dst.MipLevel;
            cmd_cptex.origin = cmd.DstOrigin;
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
        if (hoisted)
          AddPrelude(hoisted, std::move(copy_op));
        else
          EmitOP(std::move(copy_op));
      } else {
        UNREACHABLE
      }
    } else {
      UNREACHABLE
    }
  }

  void
  CopyTextureFromCompressed(TextureCopyCommand &&cmd) {
    if (auto dst = GetTexture(cmd.pDst)) {
      if (auto src = GetTexture(cmd.pSrc)) {
        // on-device copy
        SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
        UseWrappedSubresource(cmd.pSrc, cmd.SrcSubresource, false);
        UseWrappedSubresource(cmd.pDst, cmd.DstSubresource, true);
        EmitOP([dst_ = std::move(dst), src_ = std::move(src), cmd = std::move(cmd)](ArgumentEncodingContext &enc) {
          auto src = enc.access(src_, cmd.Src.MipLevel, cmd.Src.ArraySlice, ResourceAccess::Read);
          auto dst = enc.access(dst_, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
          auto block_w = (align(cmd.SrcSize.width, 4u) >> 2);
          auto block_h = (align(cmd.SrcSize.height, 4u) >> 2);
          auto bytes_per_row = block_w * cmd.SrcFormat.BytesPerTexel;
          auto bytes_per_image = bytes_per_row * block_h;
          auto [buffer, offset] = enc.allocateTempBuffer(bytes_per_image * cmd.SrcSize.depth, 256);
          auto &cmd_cpbuf = enc.encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer>();
          cmd_cpbuf.type = WMTBlitCommandCopyFromTextureToBuffer;
          cmd_cpbuf.src = src;
          cmd_cpbuf.slice = cmd.Src.ArraySlice;
          cmd_cpbuf.level = cmd.Src.MipLevel;
          cmd_cpbuf.origin = cmd.SrcOrigin;
          cmd_cpbuf.size = cmd.SrcSize;
          cmd_cpbuf.dst = buffer;
          cmd_cpbuf.offset = offset;
          cmd_cpbuf.bytes_per_row = bytes_per_row;
          cmd_cpbuf.bytes_per_image = bytes_per_image;

          auto &cmd_cptex = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture>();
          cmd_cptex.type = WMTBlitCommandCopyFromBufferToTexture;
          cmd_cptex.src = buffer;
          cmd_cptex.src_offset = offset;
          cmd_cptex.bytes_per_row = bytes_per_row;
          cmd_cptex.bytes_per_image = bytes_per_image;
          cmd_cptex.size = {block_w, block_h, cmd.SrcSize.depth};
          cmd_cptex.dst = dst;
          cmd_cptex.slice = cmd.Dst.ArraySlice;
          cmd_cptex.level = cmd.Dst.MipLevel;
          cmd_cptex.origin = cmd.DstOrigin;
        });
      } else {
        UNREACHABLE
      }
    } else {
      UNREACHABLE
    }
  }

  void
  CopyTextureToCompressed(TextureCopyCommand &&cmd) {
    if (auto dst = GetTexture(cmd.pDst)) {
      if (auto src = GetTexture(cmd.pSrc)) {
        // on-device copy
        SwitchToBlitEncoder(CommandBufferState::BlitEncoderActive);
        UseWrappedSubresource(cmd.pSrc, cmd.SrcSubresource, false);
        UseWrappedSubresource(cmd.pDst, cmd.DstSubresource, true);
        EmitOP([dst_ = std::move(dst), src_ = std::move(src), cmd = std::move(cmd)](ArgumentEncodingContext &enc) {
          auto src = enc.access(src_, cmd.Src.MipLevel, cmd.Src.ArraySlice, ResourceAccess::Read);
          auto dst = enc.access(dst_, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
          auto bytes_per_row = cmd.SrcSize.width * cmd.SrcFormat.BytesPerTexel;
          auto bytes_per_image = cmd.SrcSize.height * bytes_per_row;
          auto [buffer, offset] = enc.allocateTempBuffer(bytes_per_image * cmd.SrcSize.depth, 256);
          auto clamped_src_width = std::min(
              cmd.SrcSize.width << 2, std::max<uint32_t>(dst.width() >> cmd.Dst.MipLevel, 1u) - cmd.DstOrigin.x
          );
          auto clamped_src_height = std::min(
              cmd.SrcSize.height << 2, std::max<uint32_t>(dst.height() >> cmd.Dst.MipLevel, 1u) - cmd.DstOrigin.y
          );
          auto &cmd_cpbuf = enc.encodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer>();
          cmd_cpbuf.type = WMTBlitCommandCopyFromTextureToBuffer;
          cmd_cpbuf.src = src;
          cmd_cpbuf.slice = cmd.Src.ArraySlice;
          cmd_cpbuf.level = cmd.Src.MipLevel;
          cmd_cpbuf.origin = cmd.SrcOrigin;
          cmd_cpbuf.size = cmd.SrcSize;
          cmd_cpbuf.dst = buffer;
          cmd_cpbuf.offset = offset;
          cmd_cpbuf.bytes_per_row = bytes_per_row;
          cmd_cpbuf.bytes_per_image = bytes_per_image;

          auto &cmd_cptex = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture>();
          cmd_cptex.type = WMTBlitCommandCopyFromBufferToTexture;
          cmd_cptex.src = buffer;
          cmd_cptex.src_offset = offset;
          cmd_cptex.bytes_per_row = bytes_per_row;
          cmd_cptex.bytes_per_image = bytes_per_image;
          cmd_cptex.size = {clamped_src_width, clamped_src_height, cmd.SrcSize.depth};
          cmd_cptex.dst = dst;
          cmd_cptex.slice = cmd.Dst.ArraySlice;
          cmd_cptex.level = cmd.Dst.MipLevel;
          cmd_cptex.origin = cmd.DstOrigin;
        });
      } else {
        UNREACHABLE
      }
    } else {
      UNREACHABLE
    }
  }

  void
  UpdateTexture(
      TextureUpdateCommand &&cmd, const void *pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch, UINT CopyFlags
  ) {
    if (cmd.Invalid)
      return;

    if (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
      if ((cmd.DstOrigin.x | cmd.DstOrigin.y | cmd.DstSize.width | cmd.DstSize.height) & 1)
        return;
      auto chroma = cmd;
      chroma.Plane = 1;
      MTLQueryDXGIFormat(device->GetMTLDevice(), cmd.Dst.Format, chroma.DstFormat, chroma.Plane);
      chroma.DstOrigin.x /= chroma.DstFormat.SubsampleWidth;
      chroma.DstOrigin.y /= chroma.DstFormat.SubsampleHeight;
      chroma.DstSize.width /= chroma.DstFormat.SubsampleWidth;
      chroma.DstSize.height /= chroma.DstFormat.SubsampleHeight;
      chroma.EffectiveRows = chroma.DstSize.height;
      chroma.EffectiveBytesPerRow = chroma.DstSize.width * chroma.DstFormat.BytesPerTexel;
      cmd.DstFormat.Flag &= ~MTL_DXGI_FORMAT_VIDEO_PLANAR;
      auto uv = ptr_add(pSrcData, std::uintptr_t(SrcRowPitch) * cmd.DstSize.height);
      UpdateTexture(std::move(cmd), pSrcData, SrcRowPitch, SrcDepthPitch, CopyFlags);
      return UpdateTexture(std::move(chroma), uv, SrcRowPitch, SrcDepthPitch, CopyFlags);
    }

    std::lock_guard<mutex_t> lock(mutex);

    PrepareTextureUse({GetTexture(cmd.pDst, cmd.Plane)});
    auto staging_dst = GetStagingResource(cmd.pDst, cmd.DstSubresource);
    if (auto dst = GetTexture(cmd.pDst, cmd.Plane); dst || staging_dst) {
      auto bytes_per_depth_slice = cmd.EffectiveRows * cmd.EffectiveBytesPerRow;
      auto [staging_buffer, offset] = AllocateStagingBuffer(bytes_per_depth_slice * cmd.DstSize.depth, 16);
      if (cmd.EffectiveBytesPerRow == SrcRowPitch) {
        for (unsigned depthSlice = 0; depthSlice < cmd.DstSize.depth; depthSlice++) {
          auto dst_offset = offset + depthSlice * bytes_per_depth_slice;
          const char *src = ((const char *)pSrcData) + std::uintptr_t(depthSlice) * SrcDepthPitch;
          staging_buffer.updateContents(dst_offset, src, bytes_per_depth_slice);
        }
      } else {
        for (unsigned depthSlice = 0; depthSlice < cmd.DstSize.depth; depthSlice++) {
          for (unsigned row = 0; row < cmd.EffectiveRows; row++) {
            auto dst_offset = offset + row * cmd.EffectiveBytesPerRow + depthSlice * bytes_per_depth_slice;
            const char *src = ((const char *)pSrcData) + std::uintptr_t(row) * SrcRowPitch +
                              std::uintptr_t(depthSlice) * SrcDepthPitch;
            staging_buffer.updateContents(dst_offset, src,  cmd.EffectiveBytesPerRow);
          }
        }
      }
      auto hoisted = staging_dst || (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32)
                         ? nullptr
                         : HoistedUpdate(GetResourceCommon(cmd.pDst));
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
        auto texture = enc.access(dst, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
        auto upload = staging_buffer;
        uint64_t upload_offset = offset, row_pitch = cmd.EffectiveBytesPerRow, image_pitch = bytes_per_depth_slice;
        if (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32) {
          row_pitch = cmd.DstSize.width * MTLGetTexelSize(dst->pixelFormat());
          image_pitch = row_pitch * cmd.DstSize.height;
          std::tie(upload, upload_offset) = enc.allocateTempBuffer(image_pitch * cmd.DstSize.depth, 256);
          enc.rgb32_copy_cmd.run(true, staging_buffer, offset, upload, upload_offset,
                                 {cmd.EffectiveBytesPerRow, bytes_per_depth_slice, row_pitch, image_pitch},
                                 cmd.DstSize);
          texture = enc.access(dst, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
        }
        auto &cmd_cptex = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture>();
        cmd_cptex.type = WMTBlitCommandCopyFromBufferToTexture;
        cmd_cptex.src = upload;
        cmd_cptex.src_offset = upload_offset;
        cmd_cptex.bytes_per_row = row_pitch;
        cmd_cptex.bytes_per_image = image_pitch;
        cmd_cptex.size = cmd.DstSize;
        cmd_cptex.dst = texture;
        cmd_cptex.slice = cmd.Dst.ArraySlice;
        cmd_cptex.level = cmd.Dst.MipLevel;
        cmd_cptex.origin = cmd.DstOrigin;
      };
      if (hoisted)
        AddPrelude(hoisted, std::move(upload_op));
      else
        EmitOP(std::move(upload_op));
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
      if ((cmd.DstOrigin.x | cmd.DstOrigin.y | cmd.DstSize.width | cmd.DstSize.height) & 1)
        return;
      auto chroma = cmd;
      chroma.Plane = 1;
      MTLQueryDXGIFormat(device->GetMTLDevice(), cmd.Dst.Format, chroma.DstFormat, chroma.Plane);
      chroma.DstOrigin.x /= chroma.DstFormat.SubsampleWidth;
      chroma.DstOrigin.y /= chroma.DstFormat.SubsampleHeight;
      chroma.DstSize.width /= chroma.DstFormat.SubsampleWidth;
      chroma.DstSize.height /= chroma.DstFormat.SubsampleHeight;
      chroma.EffectiveRows = chroma.DstSize.height;
      chroma.EffectiveBytesPerRow = chroma.DstSize.width * chroma.DstFormat.BytesPerTexel;
      cmd.DstFormat.Flag &= ~MTL_DXGI_FORMAT_VIDEO_PLANAR;
      Rc<Buffer> uv = src;
      UpdateTexture(std::move(cmd), std::move(src), SrcRowPitch, SrcDepthPitch);
      return UpdateTexture(std::move(chroma), std::move(uv), SrcRowPitch, SrcDepthPitch);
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
        auto texture = enc.access(dst, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
        auto upload = src_buffer->buffer();
        uint64_t upload_offset = src_offset + cmd.Plane * cmd.Dst.Height * SrcRowPitch;
        uint64_t row_pitch = SrcRowPitch, image_pitch = SrcDepthPitch;
        if (cmd.DstFormat.Flag & MTL_DXGI_FORMAT_EMULATED_RGB32) {
          row_pitch = cmd.DstSize.width * MTLGetTexelSize(dst->pixelFormat());
          image_pitch = row_pitch * cmd.DstSize.height;
          std::tie(upload, upload_offset) = enc.allocateTempBuffer(image_pitch * cmd.DstSize.depth, 256);
          enc.rgb32_copy_cmd.run(true, src_buffer->buffer(), src_offset, upload, upload_offset,
                                 {SrcRowPitch, SrcDepthPitch, row_pitch, image_pitch}, cmd.DstSize);
          enc.access(src, 0, src->length(), ResourceAccess::Read);
          texture = enc.access(dst, cmd.Dst.MipLevel, cmd.Dst.ArraySlice, ResourceAccess::Write);
        }
        auto &cmd_cptex = enc.encodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture>();
        cmd_cptex.type = WMTBlitCommandCopyFromBufferToTexture;
        cmd_cptex.src = upload;
        cmd_cptex.src_offset = upload_offset;
        cmd_cptex.bytes_per_row = row_pitch;
        cmd_cptex.bytes_per_image = image_pitch;
        cmd_cptex.size = cmd.DstSize;
        cmd_cptex.dst = texture;
        cmd_cptex.slice = cmd.Dst.ArraySlice;
        cmd_cptex.level = cmd.Dst.MipLevel;
        cmd_cptex.origin = cmd.DstOrigin;
      };
      if (hoisted)
        AddPrelude(hoisted, std::move(copy_op));
      else
        EmitOP(std::move(copy_op));
    }
  }

#pragma endregion

#pragma region CommandEncoder Maintain State

  bool promote_flush = false;
  unsigned active_visibility_queries_ = 0;
  // of those, the occlusion ones: a pipeline statistics query reads no visibility count
  unsigned active_occlusion_queries_ = 0;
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

  void
  VisibilityQueryBoundary(bool counting) {
    if (counting && !dirty_state.any(DirtyState::VisibilityQuery) &&
        ++visibility_result_segments_ == VisibilityResultOffsetBumpState::kVisibilitySegments)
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
    VisibilityQueryBoundary(false);
    switch (cmdbuf_state) {
    case CommandBufferState::Idle:
      break;
    case CommandBufferState::RenderEncoderActive:
    case CommandBufferState::RenderPipelineReady:
    case CommandBufferState::TessellationRenderPipelineReady:
    case CommandBufferState::GeometryRenderPipelineReady: {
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
      unrasterized_pass_samples_ = 0;
      ClearFragmentAccess();
      pass_prelude_ = nullptr;
      pass_used_.clear();
      pass_written_.clear();
      pass_used_recent_ = {};
      pass_written_recent_ = {};
      pass_index_buffer_ = nullptr;
      break;
    }
    case CommandBufferState::ComputeEncoderActive:
    case CommandBufferState::ComputePipelineReady:
      EmitST([](ArgumentEncodingContext& enc) {
        enc.endPass();
      });
      allocated_encoder_argbuf_size_ = nullptr;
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
    InvalidateCurrentPass();
    UseWrappedView(pDepthStencilView, true);
    auto &props = pDepthStencilView->description();

    EmitOP([texture = pDepthStencilView->texture(), view = pDepthStencilView->viewId(),
          renamable = pDepthStencilView->renamable(), array_length = props.RenderTargetArrayLength,
          ClearFlags = ClearFlags & 0b11, Depth, Stencil](ArgumentEncodingContext &enc) mutable {
      if (renamable.ptr() && ClearFlags == DepthStencilPlanarFlags(texture->pixelFormat())) {
        texture->rename(renamable->getNext(enc.currentSeqId()));
      }
      enc.clearDepthStencil(forward_rc(texture), view, array_length, ClearFlags, Depth, Stencil);
    });
  }

  /**
  Switch to render encoder and set all states (expect for pipeline state)
  */
  bool
  SwitchToRenderEncoder() {
    // a pass without targets rasterizes one sample for a target-independent rasterizer's draws, pairs for the others
    if (unrasterized_pass_samples_ && cmdbuf_state == CommandBufferState::RenderEncoderActive &&
        unrasterized_pass_samples_ !=
            ForcedPassSamples(state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr()
                                                                : default_rasterizer_state))
      InvalidateCurrentPass();
    if (cmdbuf_state == CommandBufferState::RenderPipelineReady)
      return true;
    if (cmdbuf_state == CommandBufferState::TessellationRenderPipelineReady)
      return true;
    if (cmdbuf_state == CommandBufferState::GeometryRenderPipelineReady)
      return true;
    if (cmdbuf_state == CommandBufferState::RenderEncoderActive)
      return true;
    InvalidateCurrentPass();

    // set dirty state
    state_.ShaderStages[PipelineStage::Vertex].ConstantBuffers.set_dirty();
    state_.ShaderStages[PipelineStage::Vertex].Samplers.set_dirty();
    state_.ShaderStages[PipelineStage::Vertex].SRVs.set_dirty();
    state_.ShaderStages[PipelineStage::Pixel].ConstantBuffers.set_dirty();
    state_.ShaderStages[PipelineStage::Pixel].Samplers.set_dirty();
    state_.ShaderStages[PipelineStage::Pixel].SRVs.set_dirty();
    state_.ShaderStages[PipelineStage::Hull].ConstantBuffers.set_dirty();
    state_.ShaderStages[PipelineStage::Hull].Samplers.set_dirty();
    state_.ShaderStages[PipelineStage::Hull].SRVs.set_dirty();
    state_.ShaderStages[PipelineStage::Domain].ConstantBuffers.set_dirty();
    state_.ShaderStages[PipelineStage::Domain].Samplers.set_dirty();
    state_.ShaderStages[PipelineStage::Domain].SRVs.set_dirty();
    state_.ShaderStages[PipelineStage::Geometry].ConstantBuffers.set_dirty();
    state_.ShaderStages[PipelineStage::Geometry].Samplers.set_dirty();
    state_.ShaderStages[PipelineStage::Geometry].SRVs.set_dirty();
    state_.InputAssembler.VertexBuffers.set_dirty();
    {
      if (state_.StreamOutput.Targets.any_bound())
        state_.StreamOutput.Targets.set_dirty();
    }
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
      auto rtvs = AllocateCommandData<RENDER_TARGET_STATE>(state_.OutputMerger.NumRTVs);
      for (unsigned i = 0; i < state_.OutputMerger.NumRTVs; i++) {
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
      IMTLD3D11RasterizerState *rs =
          state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
      if (state_.OutputMerger.DSV) {
        dsv_info.Texture = state_.OutputMerger.DSV->texture();
        dsv_info.viewId = state_.OutputMerger.DSV->viewId();
        dsv_info.PixelFormat = state_.OutputMerger.DSV->pixelFormat();
        dsv_info.ReadOnlyFlags =  state_.OutputMerger.DSV->readonlyFlags();
      } else if (effective_render_target == 0) {
        // stream output alone rasterizes nothing, so its pass can have any size
        bool so_only = !state_.OutputMerger.UAVs.any_bound();
        if (so_only && !state_.StreamOutput.Targets.any_bound()) {
          DEBUG("No rendering attachment, uav or stream output target is bounded");
          return false;
        }
        D3D11_ASSERT(so_only || state_.Rasterizer.NumViewports);
        auto &viewport = state_.Rasterizer.viewports[0];
        render_target_width = so_only ? 1 : viewport.Width;
        render_target_height = so_only ? 1 : viewport.Height;
        sample_count = ForcedPassSamples(rs);
        uint32_t forced = rs->ForcedSampleCount();
        unrasterized_pass_samples_ =
            forced > 1 && RasterSampleCount(device->GetMTLDevice(), forced) < forced ? sample_count : 0;
        // a count past the GPU's pairs (16) is a target-independent rasterizer's alone
        if (forced > 1 && sample_count == 1 && !TargetIndependent()) {
          static std::once_flag inexact;
          std::call_once(inexact, [=] {
            WARN("D3D11: forced sample count %u without targets rasterizes one sample for this draw", forced);
          });
        }
        if (!(render_target_width && render_target_height)) {
          ERR("uav only rendering is enabled but viewport is empty");
          return false;
        }
        uav_only = true;
      }

      render_pass_width_ = render_target_width;
      render_pass_height_ = render_target_height;

      auto allocated_encoder_argbuf_size = std::make_unique<uint64_t>(0);
      allocated_encoder_argbuf_size_ = allocated_encoder_argbuf_size.get();

      bool single_raster = !uav_only && rs->ForcedSampleCount() == 1;
      std::shared_ptr<Prelude> prelude;
      if (HoistsUpdates()) {
        prelude = pass_prelude_ = std::make_shared<Prelude>();
        for (unsigned i = 0; i < state_.OutputMerger.NumRTVs; i++)
          if (auto &rtv = state_.OutputMerger.RTVs[i])
            WrittenInPass(rtv->resource_.ptr());
        if (auto &dsv = state_.OutputMerger.DSV)
          WrittenInPass(dsv->resource_.ptr());
      }
      EmitST([rtvs = std::move(rtvs), dsv = std::move(dsv_info), effective_render_target, uav_only, single_raster,
            render_target_height, render_target_width, sample_count,
            render_target_array, encoder_argbuf_size = std::move(allocated_encoder_argbuf_size),
            prelude = std::move(prelude)](ArgumentEncodingContext &ctx) {
        auto pool = WMT::MakeAutoreleasePool();
        if (prelude && !prelude->empty()) {
          ctx.startBlitPass();
          for (auto &hoisted : *prelude)
            hoisted(ctx);
          ctx.endPass();
        }
        uint32_t dsv_planar_flags = DepthStencilPlanarFlags(dsv.PixelFormat);
        for (auto &rtv : rtvs.span())
          if (rtv.Texture && rtv.Texture->render_buffer)
            ctx.copyBufferRenderTarget(rtv.Texture, true);
        auto& info = *ctx.startRenderPass(dsv_planar_flags, dsv.ReadOnlyFlags, rtvs.size(), *encoder_argbuf_size.get());

        for (auto &rtv : rtvs.span()) {
          if (rtv.PixelFormat == WMTPixelFormatInvalid) {
            continue;
          }
          if (rtv.Texture->centered || single_raster)
            info.center_samples = rtv.Texture->sampleCount();
          auto &color = info.colors[rtv.RenderTargetIndex];
          color.attachment = ctx.access<PipelineStage::Pixel>(rtv.Texture, rtv.viewId, ResourceAccess::ReadWrite);
          color.depth_plane = rtv.DepthPlane;
          color.load_action = ctx.discarded(color.attachment->allocation) ? WMTLoadActionDontCare : WMTLoadActionLoad;
          color.store_action = WMTStoreActionStore;
          info.tile_barrier_pso_key.color_formats[rtv.RenderTargetIndex] = rtv.PixelFormat;
        };

        if (dsv.Texture.ptr()) {
          if (dsv.Texture->centered || single_raster)
            info.center_samples = dsv.Texture->sampleCount();
          auto access_flag = ResourceAccess::Read;
          // TODO: ...should know more about store behavior (e.g. DiscardView)
          if (dsv_planar_flags & 1) {
            auto &depth = info.depth;
            depth.attachment = ctx.access<PipelineStage::Pixel>(dsv.Texture, dsv.viewId, access_flag);
            depth.load_action = ctx.discarded(depth.attachment->allocation) ? WMTLoadActionDontCare : WMTLoadActionLoad;
            depth.store_action = WMTStoreActionStore;
          }

          if (dsv_planar_flags & 2) {
            auto &stencil = info.stencil;
            stencil.attachment = ctx.access<PipelineStage::Pixel>(dsv.Texture, dsv.viewId, access_flag);
            stencil.load_action = ctx.discarded(stencil.attachment->allocation) ? WMTLoadActionDontCare : WMTLoadActionLoad;
            stencil.store_action = WMTStoreActionStore;
          }
        }
        if (effective_render_target == 0) {
          if (uav_only) {
            info.default_raster_sample_count = sample_count;
          }
        }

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
    if (cmdbuf_state == BlitKind)
      return;

    /**
    Don't flush if it's a readback/upload blit pass
     */
    InvalidateCurrentPass(BlitKind != CommandBufferState::BlitEncoderActive);

    EmitST([](ArgumentEncodingContext &enc) { enc.startBlitPass(); });

    cmdbuf_state = BlitKind;
  }

  /**
  Switch to compute encoder and set all states (expect for pipeline state)
  */
  void
  SwitchToComputeEncoder() {
    if (cmdbuf_state == CommandBufferState::ComputePipelineReady)
      return;
    if (cmdbuf_state == CommandBufferState::ComputeEncoderActive)
      return;
    InvalidateCurrentPass();

    // set dirty state
    state_.ShaderStages[PipelineStage::Compute].ConstantBuffers.set_dirty();
    state_.ShaderStages[PipelineStage::Compute].Samplers.set_dirty();
    state_.ShaderStages[PipelineStage::Compute].SRVs.set_dirty();
    state_.ComputeStageUAV.UAVs.set_dirty();

    auto allocated_encoder_argbuf_size = std::make_unique<uint64_t>(0);
    allocated_encoder_argbuf_size_ = allocated_encoder_argbuf_size.get();

    EmitST([encoder_argbuf_size = std::move(allocated_encoder_argbuf_size)](
               ArgumentEncodingContext &enc) {
      enc.startComputePass(*encoder_argbuf_size.get());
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
    return com_cast<IMTLD3D11StreamOutputLayout>(state_.ShaderStages[PipelineStage::Geometry].Shader.ptr()).ptr();
  }

  // without a geometry shader or tessellation, whether the mesh stage has to pass the vertex shader's primitives on:
  // Metal has no topologies with adjacency, whose adjacent vertices only a geometry shader sees (D3D11.3 8.15), and
  // no cull distances, which discard whole primitives (15.4.2)
  bool
  PassesPrimitivesThrough() {
    if (GetManagedShader<PipelineStage::Geometry>() || state_.ShaderStages[PipelineStage::Hull].Shader)
      return false;
    auto VS = GetManagedShader<PipelineStage::Vertex>();
    auto rs = state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
    return is_adjacency_topology(state_.InputAssembler.Topology) || (VS && VS->reflection().CullDistances) ||
           QuadLines() || DiamondLines(rs) || BiasedTriangles(rs) || TargetIndependent();
  }

  // the samples a pass without targets rasterizes: the forced count; where this GPU does not rasterize that, one for a
  // target-independent rasterizer's draws (TargetIndependent), and for the others the GPU's pairs of D3D's
  // (RasterSampleCount), or one past them (16)
  uint32_t
  ForcedPassSamples(IMTLD3D11RasterizerState *rs) {
    uint32_t forced = std::max(1u, rs->ForcedSampleCount());
    uint32_t raster = RasterSampleCount(device->GetMTLDevice(), forced);
    return raster == forced ? forced : TargetIndependent() ? 1 : std::max(1u, raster);
  }
  // a pass without targets whose forced count this GPU does not rasterize: the samples it was begun with, 0 for any
  // other pass (SwitchToRenderEncoder ends it for a draw that needs others)
  uint32_t unrasterized_pass_samples_ = 0;

  // a target-independent rasterizer's forced sample count (D3D11.3 3.5.6.2), 0 for none: over one, with render targets
  // of one sample and no depth view, which Metal cannot rasterize, its pipelines rasterizing their targets' count, and
  // without targets (3.5.6.4) one the GPU does not rasterize. Mullion has it for a vertex shader's triangles and points
  // drawn by a pixel shader in solid fill, conservatively passed on by the mesh stage at one raster sample
  // (SM50_SHADER_PSO_PIXEL_SHADER_DATA's forced_samples)
  uint32_t
  TargetIndependent() {
    auto rs = state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
    uint32_t forced = rs->ForcedSampleCount();
    if (forced <= 1 || rs->Wireframe() || state_.OutputMerger.DSV || state_.OutputMerger.SampleCount > 1 ||
        !state_.ShaderStages[PipelineStage::Pixel].Shader || state_.ShaderStages[PipelineStage::Geometry].Shader ||
        state_.ShaderStages[PipelineStage::Hull].Shader)
      return 0;
    bool targets = false;
    for (unsigned i = 0; i < state_.OutputMerger.NumRTVs && i < std::size(state_.OutputMerger.RTVs); i++)
      targets |= bool(state_.OutputMerger.RTVs[i]);
    auto primitive = to_input_primitive(state_.InputAssembler.Topology);
    bool unrasterized = RasterSampleCount(device->GetMTLDevice(), forced) < forced;
    return (targets || unrasterized) && (primitive == D3D_PRIMITIVE_TRIANGLE || primitive == D3D_PRIMITIVE_POINT)
               ? forced
               : 0;
  }
  // whether the current pipeline is a target-independent rasterizer's, whose mesh stage reads the viewports
  bool forced_ = false;

  // the topology's lines are quadrilaterals, which the mesh stage makes (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA)
  bool
  QuadLines() {
    auto rs = state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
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
  // whether the current pipeline draws lines as triangles, which the rasterizer state then takes as lines, and
  // whether those are diamond lines, whose mesh stage reads the viewports (SM50_CONSERVATIVE_VIEWPORTS)
  bool quad_lines_ = false;
  bool diamond_lines_ = false;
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
  bool biased_triangles_ = false;
  // whether it rasterizes points or lines, and the depth bias Metal was last given: D24's constant with depth clip on
  // moves the viewports' depth range (ToMetalDepthBias)
  bool unbiased_ = false;
  MetalDepthBias depth_bias_;
  // the pipeline's pixel shader blends a target itself, reading the blend factor after the depth ranges (ShaderBlend)
  bool shader_blend_ = false;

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
    auto ptr = state_.ShaderStages[Type].Shader.ptr();
    return ptr ? ptr->GetManagedShader() : nullptr;
  };

  bool
  PixelMinMaxFiltering() {
    auto shader = GetManagedShader<PipelineStage::Pixel>();
    if (!shader)
      return false;
    for (const auto &[slot, entry] : state_.ShaderStages[PipelineStage::Pixel].Samplers) {
      if (!(shader->reflection().SamplerSlotMask & (1u << slot)))
        continue;
      auto metadata = entry.Sampler->sampler()->metadata;
      if ((metadata >> SM50_SAMPLER_METADATA_REDUCTION) & ((1u << SM50_SAMPLER_METADATA_REDUCTION_BITS) - 1))
        return true;
    }
    return false;
  }

  template <bool IndexedDraw>
  void
  InitializeGraphicsPipelineDesc(MTL_GRAPHICS_PIPELINE_DESC &Desc) {
    // TODO: reduce branching
    auto PS = GetManagedShader<PipelineStage::Pixel>();
    auto GS = GetManagedShader<PipelineStage::Geometry>();
    Desc.VertexShader = GetManagedShader<PipelineStage::Vertex>();
    Desc.PixelShader = PS;
    Desc.PixelMinMaxFiltering = PixelMinMaxFiltering();
    // FIXME: ensure valid state: hull and domain shader none or both are bound
    Desc.HullShader = GetManagedShader<PipelineStage::Hull>();
    Desc.DomainShader = GetManagedShader<PipelineStage::Domain>();
    Desc.GeometryShader = GetManagedShader<PipelineStage::Geometry>();
    if (state_.InputAssembler.InputLayout) {
      Desc.InputLayout = state_.InputAssembler.InputLayout->GetManagedInputLayout();
    } else {
      Desc.InputLayout = nullptr;
    }
    auto so_layout = com_cast<IMTLD3D11StreamOutputLayout>(state_.ShaderStages[PipelineStage::Geometry].Shader.ptr());
    // stream output alone that also rasterizes draws a second time, as an ordinary pipeline
    Desc.SOLayout = so_raster_pass_ ? nullptr : so_layout.ptr();
    Desc.NumColorAttachments = state_.OutputMerger.NumRTVs;
    for (unsigned i = 0; i < ARRAYSIZE(state_.OutputMerger.RTVs); i++) {
      auto &rtv = state_.OutputMerger.RTVs[i];
      if (rtv && i < Desc.NumColorAttachments) {
        Desc.ColorAttachmentFormats[i] = state_.OutputMerger.RTVs[i]->pixelFormat();
      } else {
        Desc.ColorAttachmentFormats[i] = WMTPixelFormatInvalid;
      }
    }
    Desc.BlendState = state_.OutputMerger.BlendState ? state_.OutputMerger.BlendState : default_blend_state;
    Desc.DepthStencilFormat =
        state_.OutputMerger.DSV ? state_.OutputMerger.DSV->pixelFormat() : WMTPixelFormatInvalid;
    Desc.DepthUnorm24 = false;
    if (PS && PS->reflection().PixelShader.DepthOutput && state_.OutputMerger.DSV) {
      D3D11_DEPTH_STENCIL_VIEW_DESC dsv;
      state_.OutputMerger.DSV->GetDesc(&dsv);
      Desc.DepthUnorm24 = DepthBiasFormatOf(dsv.Format) == DepthBiasFormat::Unorm24;
    }
    Desc.TopologyClass = to_metal_primitive_topology(state_.InputAssembler.Topology);
    bool ds_enabled =
        (state_.OutputMerger.DepthStencilState ? state_.OutputMerger.DepthStencilState : default_depth_stencil_state)
            ->IsEnabled();
    // FIXME: corner case: DSV is not bound or missing planar
    Desc.RasterizationEnabled =
        (PS || ds_enabled) && (!Desc.SOLayout || Desc.SOLayout->RasterizedStream() != D3D11_SO_NO_RASTERIZED_STREAM);
    if (!Desc.RasterizationEnabled)
      Desc.PixelShader = nullptr; // Even rasterization is disabled, Metal still checks if VS-PS signatures match.
    // the sample mask selects output samples, which rendering with UAVs alone has none of (D3D11.3 3.5.6.4)
    bool attached = Desc.DepthStencilFormat != WMTPixelFormatInvalid ||
                    std::any_of(Desc.ColorAttachmentFormats, Desc.ColorAttachmentFormats + Desc.NumColorAttachments,
                                [](auto format) { return format != WMTPixelFormatInvalid; });
    Desc.SampleMask = attached ? state_.OutputMerger.SampleMask : ~0u;
    IMTLD3D11RasterizerState *rs =
        state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
    // its sample lies at the pixel center, and the targets' samples with it (D3D11.3 3.5.6.2)
    Desc.SingleRasterSample = attached && rs->ForcedSampleCount() == 1;
    auto centered = [](auto &view) { return view && view->texture_->centered; };
    Desc.CenteredSamples = Desc.SingleRasterSample || centered(state_.OutputMerger.DSV) ||
                           std::any_of(state_.OutputMerger.RTVs, state_.OutputMerger.RTVs + Desc.NumColorAttachments, centered);
    // the targets' samples, or a pass without targets' (ForcedPassSamples), are pairs of D3D's (RasterSampleCount)
    auto paired = [](auto &view) { return view && view->texture_->paired; };
    uint32_t pass_samples = attached ? state_.OutputMerger.SampleCount : ForcedPassSamples(rs);
    Desc.PairedSamples = attached ? paired(state_.OutputMerger.DSV) ||
                                        std::any_of(state_.OutputMerger.RTVs,
                                                    state_.OutputMerger.RTVs + Desc.NumColorAttachments, paired)
                                  : pass_samples > 1 && pass_samples < rs->ForcedSampleCount();
    // a sample is kept where either of its two is
    if (Desc.PairedSamples && Desc.SampleMask != ~0u) {
      uint32_t kept = 0;
      for (uint32_t i = 0; i < 16; i++)
        kept |= (Desc.SampleMask >> 2 * i & 3 ? 1u : 0u) << i;
      Desc.SampleMask = kept;
    }
    Desc.GSPassthrough = GS && !Desc.SOLayout ? GS->reflection().GeometryShader.GSPassThrough : ~0u;
    Desc.ForcedSamples = so_raster_pass_ || Desc.SOLayout || !Desc.PixelShader ? 0 : TargetIndependent();
    // a pixel shader whose runs are seen tests the last pre-raster stage's clip distances itself (D3D11.3 15.4.1),
    // where Metal would cut the primitive and run a pixel on the cut once for each piece. a geometry shader after
    // tessellation still clips in Metal. a target-independent rasterizer's shader clips the forced samples
    auto last = GS && Desc.GSPassthrough == ~0u ? GS : Desc.DomainShader ? Desc.DomainShader : Desc.VertexShader;
    Desc.ClipDistances = Desc.PixelShader && !(Desc.DomainShader && GS) &&
                                 (Desc.ForcedSamples || Desc.PixelShader->reflection().UAVSlotMask ||
                                  Desc.PixelShader->reflection().PixelShader.HasCoverageInput)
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
    bool quads_changed = std::exchange(quad_lines_, Desc.QuadLines) != Desc.QuadLines;
    bool forced_changed = std::exchange(forced_, Desc.ForcedSamples != 0) != (Desc.ForcedSamples != 0);
    bool diamonds_changed = std::exchange(diamond_lines_, Desc.DiamondLines) != Desc.DiamondLines;
    bool bias_changed = std::exchange(biased_triangles_, Desc.DepthBias) != Desc.DepthBias;
    // the rasterizer state of either is not the other's, nor are the viewports bound; and where the mesh stage biases,
    // the viewports take no D24 offset (ToMetalDepthBias)
    if (diamonds_changed || bias_changed)
      dirty_state.set(DirtyState::Viewport);
    if (quads_changed || forced_changed || diamonds_changed || bias_changed)
      dirty_state.set(DirtyState::RasterizerState);
    // which targets the pipeline's pixel shader blends itself (ShaderBlend)
    WMTRenderPipelineBlendInfo blend{};
    for (unsigned i = 0; i < Desc.NumColorAttachments; i++)
      blend.colors[i].pixel_format = Desc.ColorAttachmentFormats[i];
    auto blends = Desc.BlendState->SetupMetalPipelineDescriptor(&blend, Desc.NumColorAttachments,
                                                                PS ? PS->reflection().PSValidRenderTargets : 0);
    if ((shader_blend_ = std::any_of(blends.begin(), blends.end(), [](auto &b) { return b.blend; })))
      dirty_state.set(DirtyState::BlendFactorAndStencilRef);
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

  // the pipelines the context took last, by their description's hash, in front of the device's cache: a draw that
  // changes shaders or states among a few finds its pipeline without the cache's lock and table. the device keeps
  // every pipeline it makes, and its description, for as long as it lives
  struct RecentPipeline {
    size_t hash = 0;
    MTLCompiledGraphicsPipeline *pipeline = nullptr;
  };
  std::array<RecentPipeline, 64> recent_pipelines_{};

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
      if (AsyncPipelinesEnabled() && !pso->GetIsDone()) {
        render_encoder->pso_pending = true;
        return;
      }
      render_encoder->pso_pending = false;
      pso->GetPipeline(&GraphicsPipeline, enc.pipelineStatisticsActive()); // may block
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
      if (AsyncPipelinesEnabled() && !pso->GetIsDone()) {
        render_encoder->pso_pending = true;
        return;
      }
      render_encoder->pso_pending = false;
      pso->GetPipeline(&GraphicsPipeline, enc.pipelineStatisticsActive()); // may block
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

    MTLCompiledGraphicsPipeline *pipeline = RecentGraphicsPipeline(pipelineDesc);
    EmitST([pso = std::move(pipeline)](ArgumentEncodingContext &enc) {
      if (enc.pipelineStatisticsActive())
        enc.currentRenderEncoder()->statistics_separate_rasterization = false;
      MTL_COMPILED_GRAPHICS_PIPELINE GraphicsPipeline{};
      if (AsyncPipelinesEnabled() && !pso->GetIsDone()) {
        enc.currentRenderEncoder()->pso_pending = true;
        return;
      }
      enc.currentRenderEncoder()->pso_pending = false;
      pso->GetPipeline(&GraphicsPipeline, enc.pipelineStatisticsActive()); // may block
      auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setpso>();
      cmd.type = WMTRenderCommandSetPSO;
      cmd.pso = GraphicsPipeline.PipelineState;
      enc.currentRenderEncoder()->last_pso = GraphicsPipeline.PipelineState;
    });

    cmdbuf_state = CommandBufferState::RenderPipelineReady;

    if (previous_render_pipeline_state != CommandBufferState::RenderPipelineReady) {
      state_.InputAssembler.VertexBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].ConstantBuffers.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].SRVs.set_dirty();
      state_.ShaderStages[PipelineStage::Vertex].Samplers.set_dirty();
      previous_render_pipeline_state = CommandBufferState::RenderPipelineReady;
    }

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
      auto state = state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
      D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
      if (state_.OutputMerger.DSV)
        state_.OutputMerger.DSV->GetDesc(&dsv);
      auto bias = state->DepthBias(DepthBiasFormatOf(dsv.Format), !unbiased);
      if (std::exchange(depth_bias_, bias).offset != bias.offset)
        dirty_state.set(DirtyState::Viewport);
    }
    if (PreRasterAfterFragment<IndexedDraw>(pArgs))
      InvalidateCurrentPass(true);
    RecordFragmentAccess();
    // a draw whose scissors or viewports the pass has no room for starts the next pass
    const UINT rectangles = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    if ((dirty_state.any(DirtyState::Scissors) && pass_scissors_ + rectangles > WMT::kPassRectangles) ||
        (dirty_state.any(DirtyState::Viewport) && pass_viewports_ + rectangles > WMT::kPassRectangles))
      InvalidateCurrentPass(true);
    DrawCallStatus status;
    if (status = FinalizeCurrentRenderPipeline<IndexedDraw>(); status == DrawCallStatus::Invalid) {
      return status;
    }
    if (pass_prelude_) {
      if constexpr (IndexedDraw)
        if (auto index = state_.InputAssembler.IndexBuffer.ptr(); index != pass_index_buffer_)
          UsedInPass(pass_index_buffer_ = index);
      if (pArgs)
        UsedInPass(GetResourceCommon(pArgs));
      if (state_.StreamOutput.Targets.any_bound())
        for (const auto &[slot, entry] : state_.StreamOutput.Targets)
          WrittenInPass(entry.Buffer.ptr());
    }
    if (device->shares_with_d3d12) {
      if constexpr (IndexedDraw)
        UseWrappedResource(state_.InputAssembler.IndexBuffer.ptr(), {}, false);
      if (state_.InputAssembler.InputLayout) {
        auto mask = state_.InputAssembler.InputLayout->GetManagedInputLayout()->input_slot_mask();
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
    UpdateVertexBuffer();
    if (dirty_state.any(DirtyState::DepthStencilState)) {
      IMTLD3D11DepthStencilState *state =
          state_.OutputMerger.DepthStencilState ? state_.OutputMerger.DepthStencilState : default_depth_stencil_state;
      EmitST([state, stencil_ref = state_.OutputMerger.StencilRef](ArgumentEncodingContext& enc) {
        auto encoder = enc.currentRenderEncoder();
        auto &cmd = enc.encodeRenderCommand<wmtcmd_render_setdsso>();
        cmd.type = WMTRenderCommandSetDSSO;
        cmd.dsso = state->GetDepthStencilState(encoder->dsv_planar_flags, encoder->dsv_readonly_flags);
        cmd.stencil_ref = cmd.back_stencil_ref = stencil_ref;
      });
    }
    if (dirty_state.any(DirtyState::RasterizerState)) {
      IMTLD3D11RasterizerState *state =
          state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
      // where the mesh stage biases (diamond lines, biased triangles), Metal is given none: its bias reaches the pixel
      // shader's z without a depth attachment too
      EmitST([state, lines = quad_lines_ || diamond_lines_, clamped = diamond_lines_ || forced_,
              bias =
                  diamond_lines_ || biased_triangles_ ? MetalDepthBias{} : depth_bias_](ArgumentEncodingContext &enc) {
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
    IMTLD3D11RasterizerState *current_rs =
        state_.Rasterizer.RasterizerState ? state_.Rasterizer.RasterizerState.ptr() : default_rasterizer_state;
    bool allow_scissor = current_rs->IsScissorEnabled();
    // a primitive names one of the viewports and scissors there may be (D3D11.3 15.8.1). a viewport that is not set
    // is of no size (15.6): nothing is drawn through it, which an empty scissor says to Metal, whatever viewport it
    // has there. with no viewport set at all, Metal has its one, and takes one scissor
    const UINT viewport_count =
        state_.Rasterizer.NumViewports ? D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE : 1;
    float scale = 1;
    if (dirty_state.any(DirtyState::Viewport) && state_.Rasterizer.NumViewports) {
      double offset = diamond_lines_ || biased_triangles_ ? 0 : depth_bias_.offset;
      auto viewports = AllocateCommandData<WMTViewport>(viewport_count);
      for (unsigned i = 0; i < viewport_count; i++) {
        auto &d3dViewport = state_.Rasterizer.viewports[i < state_.Rasterizer.NumViewports ? i : 0];
        viewports[i] = {d3dViewport.TopLeftX, d3dViewport.TopLeftY, d3dViewport.Width,
                        d3dViewport.Height,   double(d3dViewport.MinDepth) + offset,
                        double(d3dViewport.MaxDepth) + offset};
      }
      scale = EnlargeViewports(viewports.span(), D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION);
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
    // with no viewport set, Metal's own has the range 0 to 1. a pixel shader that blends itself reads the blend factor
    // after all the viewports' ranges (SM50_SHADER_BLEND)
    if (dirty_state.any(DirtyState::Viewport) || (shader_blend_ && dirty_state.any(DirtyState::BlendFactorAndStencilRef))) {
      auto &factor = state_.OutputMerger.BlendFactor;
      auto ranges = AllocateCommandData<float>(shader_blend_ ? 2 * SM50_VIEWPORTS + std::size(factor) : 2 * viewport_count);
      for (unsigned i = 0; i < viewport_count; i++) {
        auto &d3dViewport = state_.Rasterizer.viewports[i < state_.Rasterizer.NumViewports ? i : 0];
        ranges[2 * i] = state_.Rasterizer.NumViewports ? d3dViewport.MinDepth : 0;
        ranges[2 * i + 1] = state_.Rasterizer.NumViewports ? d3dViewport.MaxDepth : 1;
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
    if (dirty_state.any(DirtyState::Viewport)) {
      auto raster_scale = AllocateCommandData<float>(1 + 2 * SM50_VIEWPORTS);
      raster_scale[0] = scale;
      for (unsigned i = 0; i < SM50_VIEWPORTS; i++) {
        auto &d3dViewport = state_.Rasterizer.viewports[i < state_.Rasterizer.NumViewports ? i : 0];
        // with no viewport set, Metal's covers the pass
        raster_scale[1 + 2 * i] = state_.Rasterizer.NumViewports ? d3dViewport.Width : render_pass_width_;
        raster_scale[2 + 2 * i] = state_.Rasterizer.NumViewports ? d3dViewport.Height : render_pass_height_;
      }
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
    // a target-independent rasterizer's mesh stage grows primitives by pixels of the viewport each chooses, clipping
    // depth as the rasterizer state does and facing as it does (SM50_CONSERVATIVE_VIEWPORTS)
    if (forced_ && dirty_state.any(DirtyState::Viewport, DirtyState::RasterizerState)) {
      auto data = AllocateCommandData<SM50_CONSERVATIVE_VIEWPORTS>(1);
      *data.data() = {};
      for (unsigned i = 0; i < SM50_VIEWPORTS; i++) {
        auto &d3dViewport = state_.Rasterizer.viewports[i < state_.Rasterizer.NumViewports ? i : 0];
        auto &viewport = data.data()->viewports[i];
        // with no viewport set, Metal's covers the pass
        if (state_.Rasterizer.NumViewports)
          viewport[0] = d3dViewport.TopLeftX, viewport[1] = d3dViewport.TopLeftY, viewport[2] = d3dViewport.Width,
          viewport[3] = d3dViewport.Height;
        else
          viewport[2] = render_pass_width_, viewport[3] = render_pass_height_;
      }
      wmtcmd_render_setrasterizerstate rasterizer{};
      current_rs->SetupRasterizerState(rasterizer);
      data.data()->state[0] = rasterizer.depth_clip_mode == WMTDepthClipModeClip;
      data.data()->state[1] = rasterizer.winding == WMTWindingCounterClockwise;
      EmitST([data = std::move(data)](ArgumentEncodingContext &enc) {
        auto &bytes = enc.encodeRenderCommand<wmtcmd_render_setbytes>();
        bytes.type = WMTRenderCommandSetMeshBytes;
        bytes.bytes.set(data.data());
        bytes.length = data.span().size_bytes();
        bytes.index = SM50_BINDING_INDEX_VIEWPORTS;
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
    // a diamond line's mesh stage clips, snaps and faces its lines in the window of the viewport each chooses, as the
    // rasterizer state clips depth, faces and culls, and biases triangles as it does (SM50_CONSERVATIVE_VIEWPORTS)
    if ((diamond_lines_ || biased_triangles_) &&
        (dirty_state.any(DirtyState::Viewport) || dirty_state.any(DirtyState::RasterizerState))) {
      constexpr size_t words = sizeof(SM50_CONSERVATIVE_VIEWPORTS) / sizeof(float);
      auto data = AllocateCommandData<float>(words);
      SM50_CONSERVATIVE_VIEWPORTS viewports{};
      for (unsigned i = 0; i < SM50_VIEWPORTS; i++) {
        auto &v = state_.Rasterizer.viewports[i < state_.Rasterizer.NumViewports ? i : 0];
        // with no viewport set, Metal's covers the pass
        viewports.viewports[i][0] = state_.Rasterizer.NumViewports ? v.TopLeftX : 0;
        viewports.viewports[i][1] = state_.Rasterizer.NumViewports ? v.TopLeftY : 0;
        viewports.viewports[i][2] = state_.Rasterizer.NumViewports ? v.Width : render_pass_width_;
        viewports.viewports[i][3] = state_.Rasterizer.NumViewports ? v.Height : render_pass_height_;
        viewports.depths[i][0] = state_.Rasterizer.NumViewports ? v.MinDepth : 0;
        viewports.depths[i][1] = state_.Rasterizer.NumViewports ? v.MaxDepth : 1;
      }
      wmtcmd_render_setrasterizerstate rs{};
      current_rs->SetupRasterizerState(rs);
      viewports.state[0] = rs.depth_clip_mode == WMTDepthClipModeClip;
      viewports.state[1] = rs.winding == WMTWindingCounterClockwise;
      viewports.state[2] = rs.cull_mode == WMTCullModeFront ? 1 : rs.cull_mode == WMTCullModeBack ? 2 : 0;
      D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
      if (state_.OutputMerger.DSV)
        state_.OutputMerger.DSV->GetDesc(&dsv);
      // Direct3D's own bias: Metal's (DepthBias) is fitted to a depth attachment's format
      D3D11_RASTERIZER_DESC desc;
      current_rs->GetDesc(&desc);
      viewports.bias[0] = float(desc.DepthBias), viewports.bias[1] = desc.SlopeScaledDepthBias;
      viewports.bias[2] = desc.DepthBiasClamp;
      viewports.bias[3] = DepthBiasUnit(dsv.Format);
      memcpy(data.data(), &viewports, sizeof(viewports));
      EmitST([data = std::move(data)](ArgumentEncodingContext &enc) {
        auto &bytes = enc.encodeRenderCommand<wmtcmd_render_setbytes>();
        bytes.type = WMTRenderCommandSetMeshBytes;
        bytes.bytes.set(data.data());
        bytes.length = data.span().size_bytes();
        bytes.index = SM50_BINDING_INDEX_VIEWPORTS;
      });
    }
    dirty_state.clrAll();
    if (cmdbuf_state == CommandBufferState::TessellationRenderPipelineReady) {
      UploadShaderStageResourceBinding<PipelineStage::Vertex, PipelineKind::Tessellation>();
      UploadShaderStageResourceBinding<PipelineStage::Pixel, PipelineKind::Tessellation>();
      UploadShaderStageResourceBinding<PipelineStage::Hull, PipelineKind::Tessellation>();
      UploadShaderStageResourceBinding<PipelineStage::Domain, PipelineKind::Tessellation>();
      UploadShaderStageResourceBinding<PipelineStage::Geometry, PipelineKind::Tessellation>();
    } else if (cmdbuf_state == CommandBufferState::GeometryRenderPipelineReady) {
      UploadShaderStageResourceBinding<PipelineStage::Vertex, PipelineKind::Geometry>();
      UploadShaderStageResourceBinding<PipelineStage::Pixel, PipelineKind::Geometry>();
      UploadShaderStageResourceBinding<PipelineStage::Geometry, PipelineKind::Geometry>();
    } else {
      UploadShaderStageResourceBinding<PipelineStage::Vertex, PipelineKind::Ordinary>();
      UploadShaderStageResourceBinding<PipelineStage::Pixel, PipelineKind::Ordinary>();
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

    SwitchToComputeEncoder();

    auto CS = GetManagedShader<PipelineStage::Compute>();

    if (!CS) {
      ERR("Shader not found?");
      return false;
    }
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
      if (!ComputePipeline.PipelineState)
        return;
      auto &cmd = enc.encodeComputeCommand<wmtcmd_compute_setpso>();
      cmd.type = WMTComputeCommandSetPSO;
      cmd.pso = ComputePipeline.PipelineState;
      cmd.threadgroup_size = tg_size;
      auto encoder = static_cast<ComputeEncoderData *>(enc.currentEncoder());
      encoder->last_pso = ComputePipeline.PipelineState;
      encoder->threadgroup_size = tg_size;
    });

    cmdbuf_state = CommandBufferState::ComputePipelineReady;
    return true;
  }

  bool
  PreDispatch() {
    PrepareShaderTextureUse(true);
    if (!FinalizeCurrentComputePipeline()) {
      return false;
    }
    UploadShaderStageResourceBinding<PipelineStage::Compute, PipelineKind::Ordinary>();
    return true;
  }

  template <PipelineStage Stage>
  void RestoreEncodingContextStageState() {
      auto &ShaderStage = state_.ShaderStages[Stage];
      for (const auto &[slot, entry] : ShaderStage.ConstantBuffers) {
        EmitST([=, buffer = entry.Buffer->buffer(), offset = entry.FirstConstant << 4,
                length = entry.NumConstants << 4](ArgumentEncodingContext &enc) mutable {
          enc.bindConstantBuffer<Stage>(slot, offset, length, forward_rc(buffer));
        });
      }
      for (const auto &[slot, entry] : ShaderStage.Samplers) {
        EmitST([=, sampler = entry.Sampler->sampler()](ArgumentEncodingContext &enc) mutable {
          enc.bindSampler<Stage>(slot, forward_rc(sampler));
        });
      }
      for (const auto &[slot, entry] : ShaderStage.SRVs) {
        auto pView = entry.SRV.ptr();
        if (auto buffer = pView->buffer()) {
          EmitST([=, buffer = std::move(buffer), viewId = pView->viewId(),
                slice = pView->bufferSlice()](ArgumentEncodingContext &enc) mutable {
            enc.bindBuffer<Stage>(slot, forward_rc(buffer), viewId, slice);
          });
        } else {
          EmitST([=, texture = pView->texture(), viewId = pView->viewId()](ArgumentEncodingContext &enc) mutable {
            enc.bindTexture<Stage>(slot, forward_rc(texture), viewId);
          });
        }
      }
  }

  void
  RestoreEncodingContextState() {
    for (const auto &[slot, element] : state_.InputAssembler.VertexBuffers) {
      EmitST([=, buffer = element.Buffer->buffer(), offset = element.Offset,
            stride = element.Stride](ArgumentEncodingContext &enc) mutable {
        enc.bindVertexBuffer(slot, offset, stride, forward_rc(buffer));
      });
    }

    if (state_.InputAssembler.IndexBuffer) {
      EmitST([buffer = state_.InputAssembler.IndexBuffer->buffer()](ArgumentEncodingContext &enc) mutable {
        enc.bindIndexBuffer(forward_rc(buffer));
      });
    }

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
      if (auto buffer = pUAV->buffer()) {
        EmitST([=, buffer = std::move(buffer), viewId = pUAV->viewId(), counter = pUAV->counter(),
              slice = pUAV->bufferSlice()](ArgumentEncodingContext &enc) mutable {
          enc.bindOutputBuffer<PipelineStage::Pixel>(slot, forward_rc(buffer), viewId, forward_rc(counter), slice);
        });
      } else {
        EmitST([=, texture = pUAV->texture(), viewId = pUAV->viewId(),
                w_range = pUAV->w_range_](ArgumentEncodingContext &enc) mutable {
          enc.bindOutputTexture<PipelineStage::Pixel>(slot, forward_rc(texture), viewId, w_range);
        });
      }
    }
    for (const auto &[slot, entry] : state_.ComputeStageUAV.UAVs) {
      auto pUAV = entry.View.ptr();
      if (auto buffer = pUAV->buffer()) {
        EmitST([=, buffer = std::move(buffer), viewId = pUAV->viewId(), counter = pUAV->counter(),
              slice = pUAV->bufferSlice()](ArgumentEncodingContext &enc) mutable {
          enc.bindOutputBuffer<PipelineStage::Compute>(slot, forward_rc(buffer), viewId, forward_rc(counter), slice);
        });
      } else {
        EmitST([=, texture = pUAV->texture(), viewId = pUAV->viewId(),
                w_range = pUAV->w_range_](ArgumentEncodingContext &enc) mutable {
          enc.bindOutputTexture<PipelineStage::Compute>(slot, forward_rc(texture), viewId, w_range);
        });
      }
    }
  }

  void ResetEncodingContextState() {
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

template <typename ContextInternalState>
class MTLD3D11ContextExt : public IMTLD3D11ContextExt1 {
  class CachedTemporalScaler {
  public:
    WMTPixelFormat color_pixel_format;
    WMTPixelFormat output_pixel_format;
    WMTPixelFormat depth_pixel_format;
    WMTPixelFormat motion_vector_pixel_format;
    bool auto_exposure;
    bool jittered;
    uint32_t input_width;
    uint32_t input_height;
    uint32_t output_width;
    uint32_t output_height;
    uint32_t pass_width;
    uint32_t pass_height;
    Rc<TemporalScaler> scaler;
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

  void STDMETHODCALLTYPE TemporalUpscale(const MTL_TEMPORAL_UPSCALE_D3D11_DESC *pDesc) final {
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

    Rc<TemporalScaler> scaler;
    Rc<Texture> mv_downscaled;

    for(CachedTemporalScaler& entry: scaler_cache_) {
      if(pDesc->AutoExposure != entry.auto_exposure) continue;
      if(bool(pDesc->MotionVectorJittered) != entry.jittered) continue;
      if(input->width() != entry.input_width) continue;
      if(input->height() != entry.input_height) continue;
      if(output->width() != entry.output_width) continue;
      if(output->height() != entry.output_height) continue;
      if(input->pixelFormat() != entry.color_pixel_format) continue;
      if(output->pixelFormat() != entry.output_pixel_format) continue;
      if(depth->pixelFormat() != entry.depth_pixel_format) continue;
      if(scaler_motion_format != entry.motion_vector_pixel_format) continue;
      if(pass_width != entry.pass_width || pass_height != entry.pass_height) continue;

      scaler = entry.scaler;
      mv_downscaled = entry.mv_downscaled;
      break;
    }

    if (!scaler) {
      CachedTemporalScaler scaler_entry;
      scaler_entry.color_pixel_format = input->pixelFormat();
      scaler_entry.output_pixel_format = output->pixelFormat();
      scaler_entry.depth_pixel_format = depth->pixelFormat();
      scaler_entry.motion_vector_pixel_format = scaler_motion_format;
      scaler_entry.pass_width = pass_width;
      scaler_entry.pass_height = pass_height;
      WMTFXTemporalScalerInfo info{};
      info.color_format = scaler_entry.color_pixel_format;
      info.output_format = scaler_entry.output_pixel_format;
      info.depth_format = scaler_entry.depth_pixel_format;
      info.motion_format = scaler_motion_format;
      scaler_entry.auto_exposure = pDesc->AutoExposure;
      scaler_entry.jittered = pDesc->MotionVectorJittered;
      info.jittered_motion_vectors = scaler_entry.jittered;
      scaler_entry.input_width = input->width();
      scaler_entry.input_height = input->height();
      scaler_entry.output_width = output->width();
      scaler_entry.output_height = output->height();
      info.auto_exposure = scaler_entry.auto_exposure;
      info.input_width = scaler_entry.input_width;
      info.input_height = scaler_entry.input_height;
      info.output_width = scaler_entry.output_width;
      info.output_height = scaler_entry.output_height;
      info.input_content_properties_enabled = true;
      // the scales MetalFX takes on the device, of which DLSS's optimal settings choose the render size (nvngx)
      auto support = ctx_->device->GetMTLDevice().temporalScalerSupport();
      info.input_content_min_scale = support.input_content_min_scale;
      info.input_content_max_scale = support.input_content_max_scale;
      // the scaler is returned before MetalFX has compiled its pipelines, and upscales more slowly until it has, to
      // the same image (MTLFXTemporalScalerDescriptor, requiresSynchronousInitialization)
      info.requires_synchronous_initialization = false;
      scaler_entry.scaler = new TemporalScaler(ctx_->device->GetMTLDevice(), info);
      if (motion_pass) {
        WMTTextureInfo tex_info{};
        tex_info.width = pass_width;
        tex_info.height = pass_height;
        tex_info.depth = 1;
        tex_info.array_length = 1;
        tex_info.mipmap_level_count = 1;
        tex_info.pixel_format = WMTPixelFormatRG32Float;
        tex_info.sample_count = 1;
        tex_info.type = WMTTextureType2D;
        tex_info.usage = WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
        tex_info.options = WMTResourceStorageModePrivate;
        scaler_entry.mv_downscaled = new Texture(tex_info, this->ctx_->device->GetMTLDevice());
        mv_downscaled = scaler_entry.mv_downscaled;
        Flags<TextureAllocationFlag> flags;
        flags.set(TextureAllocationFlag::GpuPrivate);
        mv_downscaled->rename(mv_downscaled->allocate(flags));
      }
      scaler = scaler_entry.scaler;
      scaler_cache_.push_back(std::move(scaler_entry));
      // to simplify implementation, the created scalers are never destroyed
      // as they are not expected to be created frequently
    }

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
                  exposure = std::move(exposure), scaler = std::move(scaler),
                  props =
                      WMTFXTemporalScalerProps{
                          content_width,
                          content_height,
                          (bool)pDesc->InReset,
                          (bool)pDesc->DepthReversed,
                          pDesc->MotionVectorScaleX,
                          pDesc->MotionVectorScaleY,
                          pDesc->JitterOffsetX,
                          pDesc->JitterOffsetY,
                          pDesc->PreExposure,
                      },
                  mv_view, mv_downscaled = std::move(mv_downscaled), display = bool(pDesc->MotionVectorInDisplayRes)
                ](ArgumentEncodingContext &enc) mutable {
      auto &scaler_info = enc.currentFrameStatistics().last_scaler_info;
      scaler_info.type = ScalerType::Temporal;
      scaler_info.auto_exposure = exposure == nullptr;
      scaler_info.input_width = props.input_content_width;
      scaler_info.input_height = props.input_content_height;
      scaler_info.output_width = output->width();
      scaler_info.output_height = output->height();

      scaler_info.motion_vector_highres = display;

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
};

struct used_dynamic_buffer {
  Rc<DynamicBuffer> buffer;
  Rc<BufferAllocation> allocation;
  uint32_t suballocation;
  bool latest;
};

struct used_dynamic_lineartexture {
  Rc<DynamicLinearTexture> texture;
  Rc<TextureAllocation> allocation;
  bool latest;
};

class MTLD3D11CommandList : public ManagedDeviceChild<ID3D11CommandList> {
public:
  MTLD3D11CommandList(MTLD3D11Device *pDevice, MTLD3D11CommandListPoolBase *pPool, UINT context_flag) :
      ManagedDeviceChild(pDevice),
      context_flag(context_flag),
      cmdlist_pool(pPool),
      staging_allocator({pDevice->GetMTLDevice(), WMTResourceOptionCPUCacheModeWriteCombined |
                                       WMTResourceHazardTrackingModeUntracked | WMTResourceStorageModeManaged, false
      }),
      cpu_command_allocator({}) {};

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
    issued_visibility_query.clear();
    ended_queries.clear();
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

  template <typename T>
  moveonly_list<T>
  AllocateCommandData(size_t n) {
    return moveonly_list<T>((T *)allocate_cpu_heap(sizeof(T) * n, alignof(T)), n);
  }

  std::tuple<WMT::Buffer, uint64_t>
  AllocateStagingBuffer(size_t size, size_t alignment) {
    auto [block, offset] = staging_allocator.allocate(1, 0, size, alignment);
    return {block.buffer, offset};
  }

  void *
  allocate_cpu_heap(size_t size, size_t alignment) {
    auto [block, offset] = cpu_command_allocator.allocate(1, 0, size, alignment);
    return ptr_add(block.ptr, offset);
  }

  template <typename T>
  T *
  allocate_cpu_heap() {
    return (T *)allocate_cpu_heap(sizeof(T), alignof(T));
  }

  template <CommandWithContext<ArgumentEncodingContext> cmd>
  void Emit(cmd &&fn) {
    auto &list = regions.back().list;
    list.emit(std::forward<cmd>(fn),
              allocate_cpu_heap(list.calculateCommandSize<cmd>(), 16));
  }

#pragma endregion

#pragma region ImmediateContext-related

  void Execute(ArgumentEncodingContext& ctx, size_t region) {
    regions[region].list.execute(ctx);
  };

#pragma endregion

  bool promote_flush = false;

  std::vector<used_dynamic_buffer> used_dynamic_buffers;
  std::vector<used_dynamic_lineartexture> used_dynamic_lineartextures;
  // private references: a list queued on the immediate context does not keep the device alive
  std::vector<std::pair<Com<MTLD3D11OcclusionQuery, false>, bool>> issued_visibility_query;
  // the queries the immediate context ends as it executes the list
  std::vector<Com<MTLD3D11Query>> ended_queries;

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
    Com<MTLD3D11Query, false> predicate;
    BOOL value = FALSE;
    // a list that a deferred context executed here (it has no commands of its own then)
    Com<ID3D11CommandList> nested;
    std::vector<Com<MTLD3D11TimestampQuery>> issued_timestamp_query;
    // the stream output queries that end here: their statistics are there once the region has run
    std::vector<Com<MTLD3D11StreamOutputQuery>> ended_stream_output_queries;
  };
  std::deque<Region> regions = std::deque<Region>(1);

private:
  UINT context_flag;
  MTLD3D11CommandListPoolBase *cmdlist_pool;

  RingBumpState<StagingBufferBlockAllocator, kStagingBlockSizeForDeferredContext> staging_allocator;
  RingBumpState<HostBufferBlockAllocator, kStagingBlockSizeForDeferredContext, mullion::null_mutex> cpu_command_allocator; 

};

} // namespace mullion
