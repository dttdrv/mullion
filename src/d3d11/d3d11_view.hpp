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
#include "com/com_pointer.hpp"
#include "d3d11_3.h"
#include "mullion_buffer.hpp"
#include "mullion_counter.hpp"
#include "mullion_subresource.hpp"
#include "mullion_texture.hpp"
#include <algorithm>

struct MTL_RENDER_PASS_ATTACHMENT_DESC {
  uint32_t RenderTargetArrayLength;
  uint32_t SampleCount;
  uint32_t DepthPlane;
  uint32_t Width;
  uint32_t Height;
};

namespace mullion {

struct D3D11ResourceCommon;

// what every view holds: its resource, the texture it reads or writes and the subresources it covers
template <typename Interface> struct D3D11View : Interface {
  Com<D3D11ResourceCommon, false> resource_{};
  Texture *texture_{};
  uint64_t view_id_{};
  ResourceSubsetState subset_;
  uint32_t bind_flags_{};

  Rc<Texture>
  texture() const {
    return texture_;
  }
  uint64_t
  viewId() const {
    return view_id_;
  }
  uint32_t
  bindFlags() const {
    return bind_flags_;
  }

  // views `texture` as `descriptor` says, covering its subresources but the `readonly` planes
  void
  ViewTexture(Texture *texture, const TextureViewDescriptor &descriptor, uint32_t readonly = 0) {
    texture_ = texture;
    view_id_ = texture->createView(descriptor);
    subset_ = ResourceSubsetState(&descriptor, texture->miplevelCount(), texture->arrayLength(), readonly);
  }

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
  virtual bool HasPublicRef() const = 0;
};

// a buffer view also has its buffer and range
template <typename Interface> struct D3D11BufferableView : D3D11View<Interface> {
  Buffer *buffer_{};
  BufferSlice slice_{};

  Rc<Buffer>
  buffer() const {
    return buffer_;
  }
  BufferSlice
  bufferSlice() const {
    return slice_;
  }
};

struct D3D11ShaderResourceView : D3D11BufferableView<ID3D11ShaderResourceView1> {};

struct D3D11UnorderedAccessView : D3D11BufferableView<ID3D11UnorderedAccessView1> {
  uint64_t w_range_{};
  Rc<Counter> counter_;

  Rc<Counter>
  counter() const {
    return counter_;
  }
  bool
  hasCounter() const {
    return buffer_ && counter_;
  }
};

// an attachment's view has the render pass's description of it
template <typename Interface> struct D3D11AttachmentView : D3D11View<Interface> {
  MTL_RENDER_PASS_ATTACHMENT_DESC pass_desc_;
  WMTPixelFormat format_{};

  WMTPixelFormat
  pixelFormat() const {
    return format_;
  }
  const MTL_RENDER_PASS_ATTACHMENT_DESC &
  description() const {
    return pass_desc_;
  }
};

struct D3D11RenderTargetView : D3D11AttachmentView<ID3D11RenderTargetView1> {};

struct D3D11DepthStencilView : D3D11AttachmentView<ID3D11DepthStencilView> {
  uint32_t readonly_flags_{};
  RenamableTexturePool *renamable_{};

  UINT
  readonlyFlags() {
    return readonly_flags_;
  }
  Rc<RenamableTexturePool>
  renamable() {
    return renamable_;
  }
};

template <typename A, typename B>
inline bool
CheckOverlap(const A *pViewA, const B *pViewB) {
  return pViewA && pViewB && pViewA->resource_ == pViewB->resource_ && pViewA->subset_.overlapWith(pViewB->subset_);
}

// the first and the number of a volume's slices that a view writes; those of any other resource are all the same
inline std::pair<UINT, UINT>
WrittenSlices(const D3D11RenderTargetView &view) {
  return {view.pass_desc_.DepthPlane, std::max(view.pass_desc_.RenderTargetArrayLength, 1u)};
}

inline std::pair<UINT, UINT>
WrittenSlices(const D3D11UnorderedAccessView &view) {
  return {UINT(view.w_range_ >> 32), std::max(UINT(view.w_range_), 1u)};
}

// views that write a volume write its slices (D3D11.3 5.3.7.2), which their one subresource does not tell apart
template <typename A, typename B>
  requires requires(const A &a, const B &b) { WrittenSlices(a), WrittenSlices(b); }
inline bool
CheckOverlap(const A *pViewA, const B *pViewB) {
  if (!pViewA || !pViewB || pViewA->resource_ != pViewB->resource_ || !pViewA->subset_.overlapWith(pViewB->subset_))
    return false;
  auto [first_a, count_a] = WrittenSlices(*pViewA);
  auto [first_b, count_b] = WrittenSlices(*pViewB);
  return first_a < first_b + count_b && first_b < first_a + count_a;
}

template <typename View>
inline bool
CheckOverlap(D3D11ResourceCommon *pBuffer, const View *pView) {
  return pBuffer && pView && pBuffer == pView->resource_.ptr();
}

template <typename View>
inline bool
CheckOverlap(const View *pView, D3D11ResourceCommon *pBuffer) {
  return pBuffer && pView && pBuffer == pView->resource_.ptr();
}

inline bool
CheckOverlap(D3D11ResourceCommon *pBufferA, D3D11ResourceCommon *pBufferB) {
  return pBufferA && pBufferB && pBufferA == pBufferB;
}

}
