// the geometry a Direct3D 9 draw reads, over the D3D11 device's buffers and draw path: the vertex and index buffers,
// the one stream source and the FVFs this build transforms, and the draws that read them (the render states, targets
// and viewport they are drawn under are d3d9_device_targets.cpp's, and the texture stage they sample
// d3d9_device_texture.cpp's).
#include "d3d9_device.hpp"
#include "d3d9_shader_translator.hpp"
#include "log/trace.hpp"
#include <map>
#include <tuple>
#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace mullion::d3d9 {

// the vertices (or indices, which are one per vertex of a primitive) a primitive count is made of, for every topology
// D3D9 accepts. D3DPT_TRIANGLEFAN has no D3D11 primitive and is counted like a strip -- n primitives have n + 2
// vertices -- and drawn as the triangle list it expands to (bind_fan_triangle_list below).
bool
MTLD3D9Device::topology_count(D3DPRIMITIVETYPE type, UINT primitive_count, UINT &count) {
  // the vertices (or indices) a primitive count is made of, in 64 bits: a count near UINT_MAX must be refused,
  // never narrowed into a smaller draw (Microsoft Learn, IDirect3DDevice9::DrawIndexedPrimitive)
  uint64_t vertices = 0;
  switch (type) {
  case D3DPT_POINTLIST:
    vertices = primitive_count;
    break;
  case D3DPT_LINELIST:
    vertices = (uint64_t)primitive_count * 2;
    break;
  case D3DPT_LINESTRIP:
    vertices = (uint64_t)primitive_count + 1;
    break;
  case D3DPT_TRIANGLELIST:
    vertices = (uint64_t)primitive_count * 3;
    break;
  case D3DPT_TRIANGLESTRIP:
  case D3DPT_TRIANGLEFAN:
    vertices = (uint64_t)primitive_count + 2;
    break;
  default:
    return false;
  }
  if (vertices > UINT_MAX)
    return false;
  count = (UINT)vertices;
  return true;
}

// D3D9 caps the primitives one call may draw (D3DCAPS9::MaxPrimitiveCount), and a count past it is refused rather
// than handed to the device as a count it never agreed to
bool
MTLD3D9Device::primitive_count_fits(UINT primitive_count) const {
  return primitive_count <= caps_.MaxPrimitiveCount;
}

// D3D9's DrawPrimitiveUP clears stream 0, so GetStreamSource reports NULL afterwards; the device's own stream state is
// cleared here as well, and a recording state block records the change
void
MTLD3D9Device::release_stream(UINT stream) {
  if (streams_[stream].buffer)
    streams_[stream].buffer->release_private_ref();
  streams_[stream].source = nullptr;
  streams_[stream].buffer = nullptr;
  dirty_streams_ |= 1u << stream;
}

void
MTLD3D9Device::clear_stream(UINT stream) {
  release_stream(stream);
  streams_[stream].offset = 0;
  streams_[stream].stride = 0;
}

void
MTLD3D9Device::release_indices() {
  if (index_buffer_)
    index_buffer_->release_private_ref();
  indices_ = nullptr;
  index_buffer_ = nullptr;
}

HRESULT
MTLD3D9Device::bind_streams(BufferRead vertices) {
  const auto &declared = draw_declaration()->streams();
  for (UINT mask = declared.mask; mask; mask &= mask - 1) {
    const UINT at = std::countr_zero(mask);
    const auto &stream = streams_[at];
    if (!stream.buffer)
      continue;
    // a full refresh covers instance data, overlapping vertices and constant streams.
    BufferRead bytes;
    if (stream.stride >= declared.extent[at] && !(stream_freq_[at] & D3DSTREAMSOURCE_INSTANCEDATA)) {
      bytes.first = stream.offset + vertices.first * stream.stride;
      bytes.end = stream.offset + vertices.end * stream.stride;
    }
    if (HRESULT hr = stream.buffer->consume(bytes); FAILED(hr))
      return hr;
  }
  if (!dirty_streams_)
    return S_OK;
  const UINT first = std::countr_zero(dirty_streams_);
  const UINT count = std::bit_width(dirty_streams_) - first;
  ID3D11Buffer *buffers[kMaxStreams];
  UINT strides[kMaxStreams], offsets[kMaxStreams];
  for (UINT i = 0; i < count; i++) {
    auto &stream = streams_[first + i];
    buffers[i] = stream.buffer ? stream.buffer->buffer() : nullptr;
    strides[i] = stream.stride;
    offsets[i] = stream.offset;
  }
  context_->IASetVertexBuffers(first, count, buffers, strides, offsets);
  dirty_streams_ = 0;
  return S_OK;
}

void
MTLD3D9Device::bind_ring_vertices(UINT stride) {
  // a UP draw temporarily replaces the application's stream zero.
  ID3D11Buffer *buffer = vertex_ring_.buffer();
  const UINT offset = vertex_ring_.offset();
  context_->IASetVertexBuffers(0, 1, &buffer, &stride, &offset);
  dirty_streams_ |= 1;
}

D3D11_PRIMITIVE_TOPOLOGY
MTLD3D9Device::topology_of(D3DPRIMITIVETYPE type) {
  switch (type) {
  case D3DPT_POINTLIST:
    return D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
  case D3DPT_LINELIST:
    return D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
  case D3DPT_LINESTRIP:
    return D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
  case D3DPT_TRIANGLELIST:
    return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  case D3DPT_TRIANGLESTRIP:
    return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
  default:
    return D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
  }
}

// The triangle list a D3DPT_TRIANGLEFAN draw is: D3D11 has no fan primitive, so the fan's indices are expanded into the
// list (v0,v1,v2), (v0,v2,v3), ... and drawn as a triangle list, which keeps every triangle the application asked for.
// `indices` is the application's index array, or this device's copy of its index buffer, at `index_size` bytes each;
// a non-indexed fan passes nullptr and its indices are the vertices from 0. The list is 32 bits wide whatever the
// source, so a 16-bit fan is not narrowed.
HRESULT
MTLD3D9Device::bind_fan_triangle_list(const void *indices, UINT index_size, UINT start_index, UINT primitive_count) {
  auto *list = static_cast<uint32_t *>(
      index_ring_.map(d3d11_device_.Get(), context_.Get(), (uint64_t)primitive_count * 3 * sizeof(uint32_t))
  );
  if (!list)
    return D3DERR_INVALIDCALL;
  auto index_at = [&](UINT which) -> uint32_t {
    if (!indices)
      return which;
    const auto *source = static_cast<const char *>(indices) + size_t(start_index + which) * index_size;
    if (index_size == sizeof(uint32_t)) {
      uint32_t value;
      memcpy(&value, source, sizeof(value));
      return value;
    }
    uint16_t value;
    memcpy(&value, source, sizeof(value));
    return value;
  };
  // every triangle of a fan keeps the fan's first vertex as its own first vertex: (i0,i1,i2), (i0,i2,i3), ...
  // (Microsoft Learn, D3DPRIMITIVETYPE). Advancing the first vertex with the others would draw a strip instead
  const uint32_t centre = index_at(0);
  uint32_t previous = index_at(1);
  for (UINT at = 0; at < primitive_count; at++) {
    list[at * 3 + 0] = centre;
    list[at * 3 + 1] = previous;
    previous = index_at(at + 2);
    list[at * 3 + 2] = previous;
  }
  index_ring_.unmap(context_.Get());
  context_->IASetIndexBuffer(index_ring_.buffer(), DXGI_FORMAT_R32_UINT, index_ring_.offset());
  return S_OK;
}

// D3D9's strips have no cut, and D3D11 cuts a strip at the largest index of its width: a 16-bit strip that may name
// vertex 65535 is drawn with 32-bit indices
bool
MTLD3D9Device::needs_wide_strip(D3DPRIMITIVETYPE type, UINT index_size, UINT min_vertex, UINT vertex_count) {
  return index_size == sizeof(uint16_t) && uint64_t(min_vertex) + vertex_count > UINT16_MAX &&
         (type == D3DPT_TRIANGLESTRIP || type == D3DPT_LINESTRIP);
}

HRESULT
MTLD3D9Device::bind_wide_strip(const uint16_t *indices, UINT count) {
  auto *wide = static_cast<uint32_t *>(
      index_ring_.map(d3d11_device_.Get(), context_.Get(), uint64_t(count) * sizeof(uint32_t))
  );
  if (!wide)
    return D3DERR_INVALIDCALL;
  std::copy_n(indices, count, wide);
  index_ring_.unmap(context_.Get());
  context_->IASetIndexBuffer(index_ring_.buffer(), DXGI_FORMAT_R32_UINT, index_ring_.offset());
  return S_OK;
}

// a draw's first half, which every draw shares: the target SetRenderTarget named (the back buffer until it names
// another), the depth-stencil surface it tests against, the render state and the viewport. its programs are
// d3d9_device_shader.cpp's
ID3D11RenderTargetView *
MTLD3D9Device::srgb_target_view(UINT at) {
  ID3D11RenderTargetView *plain = render_target_views_[at].Get();
  if (!plain)
    return nullptr;
  auto &view = render_target_objects_[at]->views().srgb_target;
  if (!view) {
    D3D11_RENDER_TARGET_VIEW_DESC desc{};
    plain->GetDesc(&desc);
    const UINT storage = mullion_swizzled_base(desc.Format);
    if (storage == DXGI_FORMAT_B8G8R8A8_UNORM || storage == DXGI_FORMAT_R8G8B8A8_UNORM) {
      ComPtr<ID3D11Resource> resource;
      plain->GetResource(&resource);
      desc.Format = (DXGI_FORMAT)mullion_swizzled_format(
          storage, MullionSwizzleR, MullionSwizzleG, MullionSwizzleB,
          storage == desc.Format ? MullionSwizzleA : MullionSwizzleOne, true
      );
      if (FAILED(d3d11_device_->CreateRenderTargetView(resource.Get(), &desc, &view))) {
        ERR_ONCE("D3D9: a render target has no sRGB view; D3DRS_SRGBWRITEENABLE writes it as it is.");
      }
    }
    if (!view)
      view = plain;
  }
  return view.Get();
}

HRESULT
MTLD3D9Device::prepare_draw() {
  HRESULT hr = ensure_render_target();
  if (FAILED(hr))
    return hr;
  auto &render = state_.render();
  // under D3DRS_SRGBWRITEENABLE an 8-bit target is written through its sRGB view, which encodes what the shader
  // writes and blends in linear space (DXVK binds the sRGB image view of the target). The other view of the same
  // targets ends Metal's render pass (its attachments are fixed), and every pass stores and loads the targets again. A
  // draw that writes no colour (COLORWRITEENABLE 0 for each target it has: Source's occlusion proxies, depth-only
  // passes) looks the same through either view, so it keeps the one bound. Source switches the state between its draws
  // dozens of times a frame
  bool srgb_write = render.srgb_write();
  // a game pixel program drawing into one 8-bit target encodes its colour to sRGB itself, so the draw keeps the plain
  // view and the render pass: D3D9 converts before blending on a device without D3DPMISCCAPS_POSTBLENDSRGBCONVERT,
  // which this one does not report (DXVK reports it only for 9Ex). MULLION_D3D9_SRGB_VIEWS=1 binds the sRGB view
  // instead, which blends in linear space and ends the pass at each switch
  static const bool srgb_views = [] {
    const char *value = getenv("MULLION_D3D9_SRGB_VIEWS");
    return value && *value == '1';
  }();
  srgb_in_shader_ = false;
  if (srgb_write && !srgb_views && pixel_shader_ && render_target_count_ == 1 && render_target_views_[0] &&
      srgb_target_view(0) != render_target_views_[0].Get()) {
    srgb_in_shader_ = true;
    srgb_write = false;
  }
  if (srgb_write != bound_srgb_) {
    static const D3DRENDERSTATETYPE masks[] = {
        D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1, D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3
    };
    DWORD written = 0;
    for (UINT at = 0; at < render_target_count_ && at < 4; at++) {
      DWORD mask = 0xF;
      render.get(masks[at], &mask);
      if (render_target_views_[at])
        written |= mask;
    }
    if (!written) {
      srgb_write = bound_srgb_;
    } else {
      render.invalidate(RenderState::Binding::Targets);
      if (trace::On(trace::Pass)) {
        // MULLION_TRACE_PASS: what the draws that end a pass by switching are, counted, every 4096 switches
        static std::map<std::tuple<DWORD, DWORD, DWORD, DWORD, DWORD, DWORD>, uint64_t> seen;
        DWORD blend = 0, src = 0, dst = 0, test = 0;
        render.get(D3DRS_ALPHABLENDENABLE, &blend);
        render.get(D3DRS_SRCBLEND, &src);
        render.get(D3DRS_DESTBLEND, &dst);
        render.get(D3DRS_ALPHATESTENABLE, &test);
        seen[{srgb_write, blend, blend ? src : 0, blend ? dst : 0, written, test}]++;
        if (++srgb_switches_ % 4096 == 0) {
          std::string line = "D3D9 sRGB switches (to srgb, blend, src, dst, writemask, alphatest: count):";
          for (auto &[key, count] : seen)
            line += str::format(
                " [", std::get<0>(key), ",", std::get<1>(key), ",", std::get<2>(key), ",", std::get<3>(key), ",",
                std::get<4>(key), ",", std::get<5>(key), ": ", count, "]"
            );
          trace::Write(trace::Pass, line);
          seen.clear();
        }
      }
    }
  }
  // D3D9's z clip depends on the vertex path, not on ZENABLE alone: a programmable vertex shader's clip-space z is
  // clipped, a fixed-function XYZ draw's is too, and an XYZRHW draw is clamped into the viewport's depth
  // range (Wine visual.c depth_clamp_test draws z 5 and 10 with XYZRHW and expects them drawn, while its XYZ quads are
  // clipped; zenable_test's no-depth-buffer pretransformed quad keeps z outside 0..1).
  auto *declaration = draw_declaration();
  const bool pretransformed = declaration && declaration->fixed_inputs().position == FixedInputs::Position::Screen;
  render.set_depth_clip(!pretransformed);
  if (render.changed()) {
    if (render.changed(RenderState::Binding::Targets)) {
      bound_srgb_ = srgb_write;
      bind_targets(srgb_write);
      touch_textures(kAllTextures);
      render.set_multisampled(target_samples_ > 1);
      // a D3DRS_DEPTHBIAS of 1 is one step of the bound depth buffer (DXVK's GetDepthBufferRValue)
      if (ID3D11DepthStencilView *depth_stencil = bound_depth_stencil()) {
        D3D11_DEPTH_STENCIL_VIEW_DESC view{};
        depth_stencil->GetDesc(&view);
        render.set_depth_bias_scale(view.Format == DXGI_FORMAT_D16_UNORM           ? 65536.0f
                                    : view.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ? 16777216.0f
                                                                                   : 8388608.0f);
      }
    }
    if (render.changed(RenderState::Binding::Viewport))
      bind_viewport_state();
    if (HRESULT hr = render.apply(d3d11_device_.Get(), context_.Get()); FAILED(hr))
      return hr;
  }
  if (generated_textures_)
    generate_levels();
  hr = prepare_shader_draw();
  if (attached_textures_)
    mark_attached_written();
  return hr;
}

bool
MTLD3D9Device::attached(IMTLD3D9Texture &texture) const {
  if (!texture.attachable())
    return false;
  auto *resource = texture.texture();
  return (bound_depth_stencil() && depth_stencil_->texture() == resource) ||
         std::ranges::any_of(render_target_objects_, [&](auto *target) { return target && target->texture() == resource; });
}

void
MTLD3D9Device::mark_attached_written() {
  DWORD test = 0, write = 0;
  state_.render().get(D3DRS_ZENABLE, &test);
  state_.render().get(D3DRS_ZWRITEENABLE, &write);
  auto *depth = depth_stencil_ ? depth_stencil_->texture() : nullptr;
  for (UINT mask = attached_textures_; mask; mask &= mask - 1) {
    auto *texture = texture_sources_[std::countr_zero(mask)];
    // a depth buffer that is only tested needs no copy for the next draw
    if (texture->texture() != depth || (test && write))
      texture->sampling_changed();
  }
}

void
MTLD3D9Device::generate_levels() {
  for (UINT mask = generated_textures_; mask; mask &= mask - 1) {
    auto *texture = texture_sources_[std::countr_zero(mask)];
    // a texture left bound while it is drawn to waits for the last of those draws, not for each
    const bool written = std::any_of(std::begin(render_target_objects_), std::end(render_target_objects_), [&](auto &target) {
      return target && target->texture() == texture->texture();
    });
    if (!written)
      texture->generate_levels();
  }
}

// SetVertexDeclaration(NULL) leaves the FVF, whose declaration SetFVF made
IMTLD3D9VertexDeclaration *
MTLD3D9Device::draw_declaration() const {
  if (declaration_inputs_ || !fvf_)
    return declaration_inputs_.ptr();
  return fvf_declarations_.find(fvf_)->second;
}

HRESULT
MTLD3D9Device::CreateVertexBuffer(
    UINT length, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9 **vertex_buffer, HANDLE *shared_handle
) {
  if (shared_handle)
    return extended_ ? D3DERR_NOTAVAILABLE : E_NOTIMPL;
  if (!vertex_buffer || !length)
    return D3DERR_INVALIDCALL;
  *vertex_buffer = nullptr;
  // Wine device.c test_buffer_alignment: D3DPOOL_SCRATCH vertex buffers are refused; SYSTEMMEM/MANAGED/DEFAULT work.
  // A D3D9Ex device refuses MANAGED too (Wine d3d9ex.c test_resource_access tests 14 to 16).
  if (pool == D3DPOOL_SCRATCH || (pool == D3DPOOL_MANAGED && (extended_ || (usage & D3DUSAGE_DYNAMIC))))
    return D3DERR_INVALIDCALL;
  if (pool != D3DPOOL_DEFAULT && pool != D3DPOOL_MANAGED && pool != D3DPOOL_SYSTEMMEM)
    return D3DERR_INVALIDCALL;
  if (usage & ~(DWORD)(D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY | D3DUSAGE_SOFTWAREPROCESSING | D3DUSAGE_NPATCHES))
    return D3DERR_INVALIDCALL;
  // a default-pool buffer belongs to the device the frames failed on, which a Reset replaces
  if (pool == D3DPOOL_DEFAULT) {
    if (HRESULT lost = lost_reason(); FAILED(lost))
      return lost;
  }

  // SYSTEMMEM is CPU-authored but still drawn: keep a DYNAMIC vertex buffer the IA can bind (Wine device.c
  // test_pinned_buffers draws SYSTEMMEM streams). SCRATCH vertex buffers are refused above.
  auto desc = Buffer9Storage::description(length, D3DFMT_VERTEXDATA);
  ComPtr<ID3D11Buffer> buffer;
  if (FAILED(d3d11_device_->CreateBuffer(&desc, nullptr, &buffer))) {
    ERR("D3D9: no vertex buffer of ", length, " bytes");
    return D3DERR_INVALIDCALL;
  }

  ComPtr<MTLD3D9VertexBuffer> result;
  result.Attach(new MTLD3D9VertexBuffer(
      static_cast<IDirect3DDevice9 *>(this), buffer, context_, length, usage, pool, fvf
  ));
  *vertex_buffer = result.Detach();
  return S_OK;
}

HRESULT
MTLD3D9Device::CreateIndexBuffer(
    UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DIndexBuffer9 **index_buffer,
    HANDLE *shared_handle
) {
  if (shared_handle)
    return extended_ ? D3DERR_NOTAVAILABLE : E_NOTIMPL;
  if (!index_buffer || !length)
    return D3DERR_INVALIDCALL;
  *index_buffer = nullptr;
  if (pool == D3DPOOL_SCRATCH || (pool == D3DPOOL_MANAGED && (extended_ || (usage & D3DUSAGE_DYNAMIC))))
    return D3DERR_INVALIDCALL;
  if (pool != D3DPOOL_DEFAULT && pool != D3DPOOL_MANAGED && pool != D3DPOOL_SYSTEMMEM)
    return D3DERR_INVALIDCALL;
  if (format != D3DFMT_INDEX16 && format != D3DFMT_INDEX32)
    return D3DERR_INVALIDCALL;
  if (usage & ~(DWORD)(D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY | D3DUSAGE_SOFTWAREPROCESSING))
    return D3DERR_INVALIDCALL;
  if (pool == D3DPOOL_DEFAULT) {
    if (HRESULT lost = lost_reason(); FAILED(lost))
      return lost;
  }
  const UINT index_size = format == D3DFMT_INDEX32 ? 4 : 2;
  if (length % index_size)
    return D3DERR_INVALIDCALL;

  // SYSTEMMEM index buffers are drawn the same way as managed/default ones: DYNAMIC + INDEX_BUFFER bind.
  auto desc = Buffer9Storage::description(length, format);
  ComPtr<ID3D11Buffer> buffer;
  if (FAILED(d3d11_device_->CreateBuffer(&desc, nullptr, &buffer)))
    return D3DERR_INVALIDCALL;

  ComPtr<MTLD3D9IndexBuffer> result;
  result.Attach(new MTLD3D9IndexBuffer(
      static_cast<IDirect3DDevice9 *>(this), buffer, context_, length, usage, pool, format
  ));
  *index_buffer = result.Detach();
  return S_OK;
}

// the vertex formats this build's fixed-function path draws: a vertex in screen space (D3DFVF_XYZRHW) and one the
// device transforms (D3DFVF_XYZ), each with a diffuse colour and, optionally, one set of texture coordinates and a normal
// (which makes the draw lit: d3d9_lights.cpp). A failed SetFVF leaves the device's last format, as D3D9's does
HRESULT
MTLD3D9Device::SetFVF(DWORD fvf) {
  // SetFVF stores the format, and D3D9 also makes the declaration that format implies visible through
  // GetVertexDeclaration. Whether the fixed-function draw path can render it remains a draw-time question.
  if (!fvf) {
    // SetFVF(0) clears the format but leaves the declaration where it is: Wine's device test sets an explicit
    // declaration, calls SetFVF(0) and still expects GetVertexDeclaration to return that declaration
    fvf_ = 0;
    if (recording_)
      record(StateKey{StateKey::FVF, 0, 0});
    return S_OK;
  }
  // D3D9 makes one declaration per format and keeps it: asking for the same format again hands back the same object,
  // which Wine's device test checks by pointer identity and by the reference count it has after three Get calls.
  auto cached = fvf_declarations_.find(fvf);
  if (cached == fvf_declarations_.end()) {
    std::vector<D3DVERTEXELEMENT9> elements;
    if (!elements_from_fvf(fvf, elements))
      return D3DERR_INVALIDCALL;
    auto *converted =
        new MTLD3D9VertexDeclaration(static_cast<IDirect3DDevice9 *>(this), std::move(elements), false);
    converted->hold_device_cache();
    cached = fvf_declarations_.emplace(fvf, converted).first;
  }
  if (declaration_ != cached->second) {
    declaration_ = cached->second;
    declaration_inputs_ = cached->second;
  }
  fvf_ = fvf;
  if (recording_)
    record(StateKey{StateKey::FVF, 0, 0});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetFVF(DWORD *fvf) {
  if (!fvf)
    return D3DERR_INVALIDCALL;
  *fvf = fvf_;
  // Wine device.c test_fvf_decl_conversion reports the format of a position-only declaration.
  if (!fvf_ && declaration_inputs_ && declaration_inputs_->elements().size() == 1) {
    const auto &element = declaration_inputs_->elements().front();
    if (!element.Stream && !element.Offset && !element.UsageIndex && element.Method == D3DDECLMETHOD_DEFAULT) {
      if (element.Usage == D3DDECLUSAGE_POSITION && element.Type == D3DDECLTYPE_FLOAT3)
        *fvf = D3DFVF_XYZ;
      else if (element.Usage == D3DDECLUSAGE_POSITIONT && element.Type == D3DDECLTYPE_FLOAT4)
        *fvf = D3DFVF_XYZRHW;
    }
  }
  return S_OK;
}

HRESULT
MTLD3D9Device::SetStreamSource(UINT stream, IDirect3DVertexBuffer9 *buffer, UINT offset, UINT stride) {
  if (stream >= kMaxStreams)
    return D3DERR_INVALIDCALL;
  if (!buffer) {
    // D3D9 keeps offset and stride when the buffer is cleared (Wine device.c: SetStreamSource(NULL) after offset 4
    // still reports offset 4; stateblock tests keep the captured stride on a cleared stream).
    release_stream(stream);
    if (recording_)
      record(StateKey{StateKey::Stream, stream, 0});
    return S_OK;
  }

  auto &slot = streams_[stream];
  // D3D9 accepts stride 0 on a non-null stream: it is a stream the draw does not read, not an invalid binding
  if (buffer != slot.source) {
    auto *ours = static_cast<MTLD3D9VertexBuffer *>(buffer);
    if (offset > ours->size())
      return D3DERR_INVALIDCALL;
    release_stream(stream);
    ours->add_private_ref();
    slot = {buffer, ours, offset, stride};
  } else if (offset != slot.offset || stride != slot.stride) {
    if (offset > slot.buffer->size())
      return D3DERR_INVALIDCALL;
    slot.offset = offset;
    slot.stride = stride;
    dirty_streams_ |= 1u << stream;
  }
  if (recording_)
    record(StateKey{StateKey::Stream, stream, 0});
  return S_OK;
}

HRESULT
MTLD3D9Device::restore_stream_source(UINT stream, IDirect3DVertexBuffer9 *buffer, UINT offset, UINT stride) {
  const HRESULT hr = SetStreamSource(stream, buffer, offset, stride);
  if (FAILED(hr) || buffer || stream >= kMaxStreams)
    return hr;
  streams_[stream].offset = 0;
  streams_[stream].stride = stride;
  return S_OK;
}

HRESULT
MTLD3D9Device::GetStreamSource(UINT stream, IDirect3DVertexBuffer9 **buffer, UINT *offset, UINT *stride) {
  if (stream >= kMaxStreams || !buffer || !offset || !stride)
    return D3DERR_INVALIDCALL;
  *buffer = streams_[stream].source;
  if (*buffer)
    (*buffer)->AddRef();
  *offset = streams_[stream].offset;
  *stride = streams_[stream].stride;
  return S_OK;
}

HRESULT
MTLD3D9Device::SetStreamSourceFreq(UINT stream, UINT setting) {
  const UINT flags = setting & kStreamFlags;
  if (stream >= kMaxStreams || !setting || flags == kStreamFlags ||
      (stream == 0 && flags == D3DSTREAMSOURCE_INSTANCEDATA))
    return D3DERR_INVALIDCALL;
  stream_freq_[stream] = setting;
  if (recording_)
    record(StateKey{StateKey::StreamFrequency, stream, 0});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetStreamSourceFreq(UINT stream, UINT *setting) {
  if (stream >= kMaxStreams || !setting)
    return D3DERR_INVALIDCALL;
  *setting = stream_freq_[stream];
  return S_OK;
}

HRESULT
MTLD3D9Device::SetIndices(IDirect3DIndexBuffer9 *indices) {
  if (!indices) {
    release_indices();
    if (recording_)
      record(StateKey{StateKey::Indices, 0, 0});
    return S_OK;
  }
  if (indices != indices_) {
    release_indices();
    indices_ = indices;
    index_buffer_ = static_cast<MTLD3D9IndexBuffer *>(indices);
    index_buffer_->add_private_ref();
  }
  if (recording_)
    record(StateKey{StateKey::Indices, 0, 0});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetIndices(IDirect3DIndexBuffer9 **indices) {
  if (!indices)
    return D3DERR_INVALIDCALL;
  *indices = indices_;
  if (*indices)
    (*indices)->AddRef();
  return S_OK;
}

HRESULT
MTLD3D9Device::DrawPrimitive(D3DPRIMITIVETYPE type, UINT start_vertex, UINT primitive_count) {
  if (HRESULT lost = lost_reason(); FAILED(lost))
    return lost;
  UINT count = 0;
  if (!topology_count(type, primitive_count, count))
    return D3DERR_INVALIDCALL;
  if (!primitive_count)
    return S_OK;
  if (!primitive_count_fits(primitive_count))
    return D3DERR_INVALIDCALL;
  // the declaration can read other streams. Windows also accepts a draw after UP cleared stream zero.
  if (!draw_declaration())
    return D3DERR_INVALIDCALL;
  const uint64_t end = uint64_t(start_vertex) + count;
  if (end > UINT_MAX)
    return D3DERR_INVALIDCALL;

  if (HRESULT hr = prepare_draw(); FAILED(hr))
    return hr;
  if (HRESULT hr = bind_streams({start_vertex, end}); FAILED(hr))
    return hr;
  return draw_vertices(type, primitive_count, count, start_vertex);
}

// a non-indexed draw always uses the first instance, including when stream zero carries an instance count.
HRESULT
MTLD3D9Device::draw_vertices(D3DPRIMITIVETYPE type, UINT primitive_count, UINT count, UINT start_vertex) {
  if (state_.render().point_fill())
    type = D3DPT_POINTLIST;
  if (type == D3DPT_TRIANGLEFAN) {
    if (HRESULT hr = bind_fan_triangle_list(nullptr, 0, 0, primitive_count); FAILED(hr))
      return hr;
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->DrawIndexed(primitive_count * 3, 0, start_vertex);
  } else {
    context_->IASetPrimitiveTopology(topology_of(type));
    context_->Draw(count, start_vertex);
  }
  return S_OK;
}

HRESULT
MTLD3D9Device::DrawIndexedPrimitive(
    D3DPRIMITIVETYPE type, INT base_vertex, UINT min_vertex, UINT vertex_count, UINT start_index, UINT primitive_count
) {
  if (HRESULT lost = lost_reason(); FAILED(lost))
    return lost;
  UINT count = 0;
  if (!topology_count(type, primitive_count, count))
    return D3DERR_INVALIDCALL;
  if (!primitive_count)
    return S_OK;
  // D3DPT_POINTLIST is not a valid type for the indexed method (Microsoft Learn)
  if (type == D3DPT_POINTLIST)
    return D3DERR_INVALIDCALL;
  if (!primitive_count_fits(primitive_count))
    return D3DERR_INVALIDCALL;
  // Windows accepts DrawIndexedPrimitive with a null stream 0 after DrawPrimitiveUP cleared it, and draws nothing
  // without an index buffer (Wine device.c test_draw_primitive); a vertex format is still required.
  if (!vertex_count || !draw_declaration())
    return D3DERR_INVALIDCALL;
  if (!index_buffer_)
    return S_OK;
  const UINT index_size = index_buffer_->format() == D3DFMT_INDEX32 ? 4 : 2;
  const uint64_t start = uint64_t(start_index) * index_size;
  const uint64_t end = start + uint64_t(count) * index_size;
  if (end > index_buffer_->size())
    return D3DERR_INVALIDCALL;

  // MinVertexIndex is relative to the signed base. NumVertices is a length, not an end index.
  const int64_t first = int64_t(base_vertex) + min_vertex;
  if (streams_[0].buffer && first < 0)
    return D3DERR_INVALIDCALL;

  BufferRead vertices;
  if (first >= 0 && first + vertex_count <= UINT_MAX)
    vertices = {uint64_t(first), uint64_t(first) + vertex_count};
  HRESULT hr = prepare_draw();
  if (FAILED(hr))
    return hr;
  if (FAILED(hr = bind_streams(vertices)))
    return hr;
  if (state_.render().point_fill())
    type = D3DPT_POINTLIST;
  if (type == D3DPT_TRIANGLEFAN) {
    if (FAILED(hr = bind_fan_triangle_list(index_buffer_->contents(), index_size, start_index, primitive_count)))
      return hr;
    type = D3DPT_TRIANGLELIST;
    count = primitive_count * 3;
    start_index = 0;
  } else if (needs_wide_strip(type, index_size, min_vertex, vertex_count)) {
    const auto *indices = reinterpret_cast<const uint16_t *>(index_buffer_->contents()) + start_index;
    if (FAILED(hr = bind_wide_strip(indices, count)))
      return hr;
    start_index = 0;
  } else {
    if (FAILED(hr = index_buffer_->consume({start, end})))
      return hr;
    context_->IASetIndexBuffer(index_buffer_->buffer(), index_size == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, 0);
  }
  context_->IASetPrimitiveTopology(topology_of(type));

  // stream zero carries the draw count even when the declaration does not use it.
  const UINT setting = stream_freq_[0];
  const UINT instances = (setting & D3DSTREAMSOURCE_INDEXEDDATA) ? std::max(1u, setting & ~kStreamFlags) : 1;
  context_->DrawIndexedInstanced(count, instances, start_index, base_vertex, 0);
  return S_OK;
}

HRESULT
MTLD3D9Device::upload_up_vertices(const void *data, UINT first, UINT count, UINT stride) {
  // the fixed function reads the whole of each vertex the format describes
  if (!count || (!drawn_vertex_ && !pixel_shader_ && stride < draw_declaration()->streams().extent[0]))
    return D3DERR_INVALIDCALL;
  const uint64_t offset = uint64_t(first) * stride;
  const uint64_t bytes = uint64_t(count) * stride;
  if (offset > SIZE_MAX || bytes > SIZE_MAX - offset)
    return D3DERR_INVALIDCALL;
  void *staged = vertex_ring_.map(d3d11_device_.Get(), context_.Get(), bytes);
  if (!staged)
    return D3DERR_INVALIDCALL;
  memcpy(staged, static_cast<const char *>(data) + offset, bytes);
  vertex_ring_.unmap(context_.Get());
  return S_OK;
}

HRESULT
MTLD3D9Device::DrawPrimitiveUP(
    D3DPRIMITIVETYPE type, UINT primitive_count, const void *vertices, UINT stride
) {
  if (HRESULT lost = lost_reason(); FAILED(lost))
    return lost;
  UINT count = 0;
  if (!topology_count(type, primitive_count, count))
    return D3DERR_INVALIDCALL;
  if (!primitive_count)
    return S_OK;
  if (!primitive_count_fits(primitive_count))
    return D3DERR_INVALIDCALL;
  if (!vertices || !stride)
    return D3DERR_INVALIDCALL;
  // the call takes stream 0 away even where it is refused for having no vertex format (Wine device.c
  // test_draw_primitive)
  if (!draw_declaration()) {
    release_stream(0);
    return D3DERR_INVALIDCALL;
  }
  HRESULT hr = upload_up_vertices(vertices, 0, count, stride);
  if (FAILED(hr))
    return hr;
  hr = prepare_draw();
  if (FAILED(hr))
    return hr;
  bind_ring_vertices(stride);
  // Following any DrawPrimitiveUP call, the stream 0 settings GetStreamSource reports are NULL (Microsoft Learn). it is
  // not recorded: a BeginStateBlock around a UP draw still leaves GetStreamSource NULL afterwards (Wine device.c
  // test_draw_primitive)
  clear_stream(0);
  return draw_vertices(type, primitive_count, count, 0);
}

HRESULT
MTLD3D9Device::DrawIndexedPrimitiveUP(
    D3DPRIMITIVETYPE type, UINT min_vertex_idx, UINT vertex_count, UINT primitive_count, const void *index_data,
    D3DFORMAT index_format, const void *data, UINT stride
) {
  if (HRESULT lost = lost_reason(); FAILED(lost))
    return lost;
  UINT count = 0;
  if (!topology_count(type, primitive_count, count))
    return D3DERR_INVALIDCALL;
  if (!primitive_count)
    return S_OK;
  if (!primitive_count_fits(primitive_count))
    return D3DERR_INVALIDCALL;
  if (!index_data || (index_format != D3DFMT_INDEX16 && index_format != D3DFMT_INDEX32) || min_vertex_idx > INT_MAX)
    return D3DERR_INVALIDCALL;
  if (!data || !stride)
    return D3DERR_INVALIDCALL;
  if (!draw_declaration()) {
    release_stream(0);
    release_indices();
    return D3DERR_INVALIDCALL;
  }
  // the indices address the original array. rebase them onto the uploaded range.
  HRESULT hr = upload_up_vertices(data, min_vertex_idx, vertex_count, stride);
  if (FAILED(hr))
    return hr;
  if (state_.render().point_fill())
    type = D3DPT_POINTLIST;
  const UINT index_size = index_format == D3DFMT_INDEX32 ? 4 : 2;
  const bool wide_strip = needs_wide_strip(type, index_size, min_vertex_idx, vertex_count);
  if (type != D3DPT_TRIANGLEFAN && !wide_strip) {
    const uint64_t bytes = uint64_t(count) * index_size;
    void *staged = index_ring_.map(d3d11_device_.Get(), context_.Get(), bytes);
    if (!staged)
      return D3DERR_INVALIDCALL;
    memcpy(staged, index_data, bytes);
    index_ring_.unmap(context_.Get());
  }

  hr = prepare_draw();
  if (FAILED(hr))
    return hr;
  bind_ring_vertices(stride);
  if (type == D3DPT_TRIANGLEFAN) {
    hr = bind_fan_triangle_list(index_data, index_size, 0, primitive_count);
    type = D3DPT_TRIANGLELIST;
    count = primitive_count * 3;
  } else if (wide_strip) {
    hr = bind_wide_strip(static_cast<const uint16_t *>(index_data), count);
  } else {
    context_->IASetIndexBuffer(index_ring_.buffer(), index_size == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT,
                               index_ring_.offset());
  }
  if (SUCCEEDED(hr)) {
    context_->IASetPrimitiveTopology(topology_of(type));
    context_->DrawIndexed(count, 0, -INT(min_vertex_idx));
  }
  // Following any DrawIndexedPrimitiveUP call, stream 0 and the index buffer are NULL (Microsoft Learn)
  clear_stream(0);
  release_indices();
  return hr;
}

namespace {

// where ProcessVertices writes a screen-space vertex: the byte offsets of its position (four floats, x y z and rhw),
// its diffuse colour and its first texture coordinate set with that set's float count, and the vertex's size. an
// offset of UINT_MAX is an element the destination does not carry
struct ProcessedLayout {
  UINT position = UINT_MAX;
  UINT colour = UINT_MAX;
  UINT texcoord = UINT_MAX;
  UINT texcoord_floats = 0;
  UINT stride = 0;
};

// a destination FVF's layout: D3DFVF_XYZRHW, then the point size, the two colours and the texture coordinate sets
// with the sizes D3DFVF_TEXCOORDSIZEn gives them, in the order D3D9 packs an FVF's elements
bool
layout_of_fvf(DWORD fvf, ProcessedLayout &out) {
  if ((fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW || (fvf & D3DFVF_NORMAL))
    return false;
  UINT offset = 0;
  out.position = offset;
  offset += 16;
  if (fvf & D3DFVF_PSIZE)
    offset += 4;
  if (fvf & D3DFVF_DIFFUSE) {
    out.colour = offset;
    offset += 4;
  }
  if (fvf & D3DFVF_SPECULAR)
    offset += 4;
  const UINT sets = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
  if (sets > kMaxTexcoords)
    return false;
  if (sets) {
    out.texcoord = offset;
    out.texcoord_floats = fvf_texcoord_width(fvf);
  }
  for (UINT set = 0; set < sets; ++set)
    offset += sizeof(float) * fvf_texcoord_width(fvf, set);
  out.stride = offset;
  return true;
}

// a destination declaration's layout: stream 0's D3DDECLUSAGE_POSITIONT as four floats, COLOR0 as a D3DCOLOR and
// TEXCOORD0 as one to four floats, and the vertex as long as the last of its elements reaches
bool
layout_of_declaration(const std::vector<D3DVERTEXELEMENT9> &elements, ProcessedLayout &out) {
  for (const D3DVERTEXELEMENT9 &element : elements) {
    if (element.Stream != 0 || element.Method != D3DDECLMETHOD_DEFAULT || element.Usage > D3DDECLUSAGE_SAMPLE ||
        (element.Usage == D3DDECLUSAGE_POSITIONT && element.Type != D3DDECLTYPE_FLOAT4))
      return false;
    const UINT bytes = declaration_element_size(element.Type);
    out.stride = std::max<UINT>(out.stride, element.Offset + bytes);
    if (element.Usage == D3DDECLUSAGE_POSITIONT && element.UsageIndex == 0 && element.Type == D3DDECLTYPE_FLOAT4)
      out.position = element.Offset;
    else if (element.Usage == D3DDECLUSAGE_COLOR && element.UsageIndex == 0 && element.Type == D3DDECLTYPE_D3DCOLOR)
      out.colour = element.Offset;
    else if (element.Usage == D3DDECLUSAGE_TEXCOORD && element.UsageIndex == 0 && element.Type >= D3DDECLTYPE_FLOAT1 &&
             element.Type <= D3DDECLTYPE_FLOAT4) {
      out.texcoord = element.Offset;
      out.texcoord_floats = (UINT)element.Type - D3DDECLTYPE_FLOAT1 + 1;
    }
  }
  return out.position != UINT_MAX && out.stride;
}

// one element of the vertices ProcessVertices reads, from the first of them
struct VertexColumn {
  const char *data = nullptr;
  UINT stride = 0;
  BYTE type = D3DDECLTYPE_UNUSED;

  static bool
  reads(BYTE type) {
    return type <= D3DDECLTYPE_FLOAT4 || type == D3DDECLTYPE_D3DCOLOR || type == D3DDECLTYPE_UBYTE4;
  }
  std::array<float, 4>
  read(UINT at) const {
    std::array<float, 4> value = {0.0f, 0.0f, 0.0f, 1.0f};
    const char *from = data + size_t(at) * stride;
    if (type <= D3DDECLTYPE_FLOAT4)
      memcpy(value.data(), from, declaration_element_size(type));
    else if (type == D3DDECLTYPE_D3DCOLOR)
      for (UINT channel = 0; channel < 4; channel++)
        value[channel] = static_cast<BYTE>(from[channel < 3 ? 2 - channel : 3]) / 255.0f;
    return value;
  }
};

D3DCOLOR
pack_colour(const float rgba[4]) {
  auto byte = [](float value) -> DWORD {
    if (!(value > 0.0f))
      return 0;
    return DWORD(std::min(value, 1.0f) * 255.0f + 0.5f);
  };
  return D3DCOLOR_ARGB(byte(rgba[3]), byte(rgba[0]), byte(rgba[1]), byte(rgba[2]));
}

void
write_position(char *out, const float clip[4], const D3DVIEWPORT9 &viewport, bool clipping) {
  const float w = clip[3];
  if (clipping && (clip[0] < -w || clip[0] > w || clip[1] < -w || clip[1] > w || clip[2] < 0 || clip[2] > w)) {
    memcpy(out, clip, 4 * sizeof(float));
    return;
  }
  const float rhw = w != 0.0f ? 1.0f / w : 0.0f;
  const float screen[4] = {
      float(viewport.X) + (1.0f + clip[0] * rhw) * 0.5f * float(viewport.Width),
      float(viewport.Y) + (1.0f - clip[1] * rhw) * 0.5f * float(viewport.Height),
      viewport.MinZ + clip[2] * rhw * (viewport.MaxZ - viewport.MinZ),
      rhw,
  };
  memcpy(out, screen, sizeof(screen));
}

// the shader writes a float4 per register, in signature order. a destination may reorder them or omit other fields.
struct VertexPacking {
  std::array<const D3DVERTEXELEMENT9 *, D3D11_VS_OUTPUT_REGISTER_COUNT> columns;
  UINT count = 0;

  bool
  match(const CapturedVertexProgram &program, const std::vector<D3DVERTEXELEMENT9> &elements) {
    for (const auto &[name, index] : program.outputs) {
      auto column = std::find_if(elements.begin(), elements.end(), [&](const auto &element) {
        return element.UsageIndex == index &&
               name == (element.Usage == D3DDECLUSAGE_POSITIONT ? "SV_Position" : usage_name(element.Usage));
      });
      if (column == elements.end() || (column->Type > D3DDECLTYPE_FLOAT4 && column->Type != D3DDECLTYPE_D3DCOLOR))
        return false;
      columns[count++] = &*column;
    }
    return true;
  }

  void
  write(const float *data, char *out, UINT vertices, UINT stride, const D3DVIEWPORT9 &viewport,
        bool clipping) const {
    for (UINT at = 0; at < vertices; ++at, out += stride) {
      for (UINT i = 0; i < count; ++i, data += 4) {
        const auto &column = *columns[i];
        auto *dest = out + column.Offset;
        if (column.Usage == D3DDECLUSAGE_POSITIONT) {
          write_position(dest, data, viewport, clipping);
        } else if (column.Type == D3DDECLTYPE_D3DCOLOR) {
          const auto rgba = pack_colour(data);
          memcpy(dest, &rgba, sizeof(rgba));
        } else {
          memcpy(dest, data, declaration_element_size(column.Type));
        }
      }
    }
  }
};

} // namespace

HRESULT
MTLD3D9Device::VertexReadback::reserve(ID3D11Device *device, UINT bytes) {
  if (bytes <= capacity)
    return S_OK;
  VertexReadback next;
  D3D11_BUFFER_DESC desc{bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT};
  HRESULT hr = device->CreateBuffer(&desc, nullptr, &next.output);
  if (FAILED(hr))
    return hr;
  desc = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
  if (FAILED(hr = device->CreateBuffer(&desc, nullptr, &next.staging)))
    return hr;
  next.capacity = bytes;
  *this = std::move(next);
  return S_OK;
}

// IDirect3DDevice9::ProcessVertices: the vertices the streams hold from `source_start`, in the format the device draws
// with, processed by the bound shader or the fixed-function transform and lighting, and written as screen-space
// vertices into `destination` from `destination_index` (Microsoft Learn, IDirect3DDevice9::ProcessVertices). A vertex
// is multiplied by World * View * Projection, divided by its w and mapped through the viewport, x and y into its
// rectangle, z into MinZ..MaxZ, and its rhw is 1 / w; a lit format's colour is the lighting's (d3d9_lights.cpp), and
// another format's is its own. The destination's layout is the declaration the call names, or the FVF the buffer was
// made with, and it carries D3DFVF_XYZRHW's position. D3DPV_DONOTCOPYDATA writes only what the processing made: the
// position, and the colour of a lit vertex.
HRESULT
MTLD3D9Device::ProcessVertices(UINT source_start, UINT destination_index, UINT vertex_count,
                               IDirect3DVertexBuffer9 *destination, IDirect3DVertexDeclaration9 *destination_declaration,
                               DWORD flags) {
  if (!destination || !vertex_count)
    return D3DERR_INVALIDCALL;
  auto *declaration = draw_declaration();
  if (!declaration || (!vertex_shader_ && declaration->fixed_inputs().position != FixedInputs::Position::Object) ||
      uint64_t(source_start) + vertex_count > UINT_MAX) {
    ERR_ONCE("D3D9: ProcessVertices reads vertices with a position to transform.");
    return D3DERR_INVALIDCALL;
  }
  ProcessedLayout layout{};
  ComPtr<IMTLD3D9VertexDeclaration> output;
  std::vector<D3DVERTEXELEMENT9> implicit;
  if (destination_declaration) {
    if (FAILED(destination_declaration->QueryInterface(
            IID_IMTLD3D9VertexDeclaration, reinterpret_cast<void **>(output.GetAddressOf())
        )) ||
        !layout_of_declaration(output->elements(), layout)) {
      ERR_ONCE("D3D9: ProcessVertices writes a declaration whose stream 0 has a D3DDECLUSAGE_POSITIONT of four floats.");
      return D3DERR_INVALIDCALL;
    }
  } else {
    D3DVERTEXBUFFER_DESC desc{};
    if (FAILED(destination->GetDesc(&desc)) || !layout_of_fvf(desc.FVF, layout) ||
        (vertex_shader_ && !elements_from_fvf(desc.FVF, implicit))) {
      ERR_ONCE("D3D9: ProcessVertices writes a buffer made with an FVF of D3DFVF_XYZRHW, or the declaration it is given.");
      return D3DERR_INVALIDCALL;
    }
  }

  ComPtr<IMTLD3D9Buffer> target;
  if (FAILED(destination->QueryInterface(IID_IMTLD3D9Buffer, reinterpret_cast<void **>(target.GetAddressOf()))))
    return D3DERR_INVALIDCALL;
  const uint64_t destination_first = (uint64_t)destination_index * layout.stride;
  const uint64_t destination_bytes = (uint64_t)vertex_count * layout.stride;
  if (destination_first > target->size() || destination_bytes > target->size() - destination_first)
    return D3DERR_INVALIDCALL;

  DWORD clipping;
  state_.render().get(D3DRS_CLIPPING, &clipping);
  if (vertex_shader_) {
    auto *shader = drawn_vertex_;
    if (!shader || (shader->major() >= 3 && !output))
      return D3DERR_INVALIDCALL;
    for (const auto &element : declaration->elements()) {
      const auto &stream = streams_[element.Stream];
      const uint64_t end = uint64_t(stream.offset) + element.Offset + declaration_element_size(element.Type);
      if (!stream.buffer || end > stream.buffer->size() ||
          uint64_t(source_start + vertex_count - 1) * stream.stride > stream.buffer->size() - end)
        return D3DERR_INVALIDCALL;
    }
    const bool software = processes_in_software() && vertex_constants_.floats.written() > kFloatConstants;
    const CapturedVertexProgram *program;
    auto *device = d3d11_device_.Get();
    HRESULT hr = shader->capture(device, *declaration, software, program);
    if (FAILED(hr))
      return hr;
    VertexPacking packing;
    if (!packing.match(*program, output ? output->elements() : implicit) || vertex_count > UINT_MAX / program->stride())
      return D3DERR_INVALIDCALL;
    const UINT bytes = vertex_count * program->stride();
    if (FAILED(hr = vertex_readback_.reserve(device, bytes)) ||
        FAILED(hr = bind_vertex_program(program->vertex, vertex_constants_, nullptr)) ||
        FAILED(hr = bind_streams({source_start, uint64_t(source_start) + vertex_count})))
      return hr;

    auto *ctx = context_.Get();
    const UINT offset = 0;
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    ctx->PSSetShader(nullptr, nullptr, 0);
    ctx->GSSetShader(program->stream_output.Get(), nullptr, 0);
    ctx->SOSetTargets(1, vertex_readback_.output.GetAddressOf(), &offset);
    ctx->Draw(vertex_count, source_start);
    ctx->SOSetTargets(0, nullptr, nullptr);
    ctx->GSSetShader(nullptr, nullptr, 0);

    // finish reading all inputs before locking a destination which may alias one of them.
    const D3D11_BOX range{0, 0, 0, bytes, 1, 1};
    auto *staging = vertex_readback_.staging.Get();
    ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, vertex_readback_.output.Get(), 0, &range);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)))
      return hr;
    void *out;
    hr = destination->Lock(UINT(destination_first), UINT(destination_bytes), &out, flags & ~D3DPV_DONOTCOPYDATA);
    if (SUCCEEDED(hr)) {
      packing.write(static_cast<const float *>(mapped.pData), static_cast<char *>(out), vertex_count, layout.stride,
                    viewport_, clipping);
      hr = destination->Unlock();
    }
    ctx->Unmap(staging, 0);
    return hr;
  }

  // a source that is the destination as well is copied before it is written
  std::vector<char> alias;
  bool readable = true;
  const auto column = [&](UINT usage, UINT index) -> VertexColumn {
    for (const D3DVERTEXELEMENT9 &element : declaration->elements()) {
      if (element.Usage != usage || element.UsageIndex != index)
        continue;
      const StreamSlot &stream = streams_[element.Stream];
      const uint64_t base = uint64_t(stream.offset) + element.Offset;
      const uint64_t last = base + uint64_t(source_start + vertex_count - 1) * stream.stride;
      if (!stream.buffer || last + declaration_element_size(element.Type) > stream.buffer->size() ||
          !VertexColumn::reads(element.Type)) {
        readable = false;
        break;
      }
      const char *contents = stream.buffer->contents();
      if (stream.buffer == target.Get()) {
        if (alias.empty())
          alias.assign(contents, contents + target->size());
        contents = alias.data();
      }
      return {contents + base + uint64_t(source_start) * stream.stride, stream.stride, element.Type};
    }
    return {};
  };
  const bool copy_data = !(flags & D3DPV_DONOTCOPYDATA);

  const FixedInputs &inputs = declaration->fixed_inputs();
  const bool lit = state_.render().lighting_enabled();
  const bool write_colour = layout.colour != UINT_MAX && (copy_data || lit);
  using Blend = FixedVertexKey::Blend;
  const Blend blend = vertex_blend(inputs);
  const UINT weights = blend_weights(inputs);
  const VertexWorld by = vertex_world(inputs);
  const bool tweening = state_.render().vertex_blend() == D3DVBF_TWEENING;
  const bool has_normal = lit && inputs.normal;
  // ProcessVertices preserves any destination components the input does not supply.
  const UINT texcoord_bytes =
      copy_data ? sizeof(float) * std::min<UINT>(layout.texcoord_floats, inputs.coordinates[0]) : 0;

  const VertexColumn positions[] = {
      column(D3DDECLUSAGE_POSITION, 0), tweening ? column(D3DDECLUSAGE_POSITION, 1) : VertexColumn{}
  };
  const VertexColumn normals[] = {
      has_normal ? column(D3DDECLUSAGE_NORMAL, 0) : VertexColumn{},
      has_normal && tweening ? column(D3DDECLUSAGE_NORMAL, 1) : VertexColumn{}
  };
  const VertexColumn blend_weight = weights ? column(D3DDECLUSAGE_BLENDWEIGHT, 0) : VertexColumn{};
  const VertexColumn blend_index = blend >= Blend::ByteIndices ? column(D3DDECLUSAGE_BLENDINDICES, 0) : VertexColumn{};
  const VertexColumn diffuse = write_colour ? column(D3DDECLUSAGE_COLOR, 0) : VertexColumn{};
  const VertexColumn specular = lit ? column(D3DDECLUSAGE_COLOR, 1) : VertexColumn{};
  const VertexColumn coordinate = texcoord_bytes ? column(D3DDECLUSAGE_TEXCOORD, 0) : VertexColumn{};
  if (!readable) {
    ERR_ONCE("D3D9: ProcessVertices reads floats, colours and byte indices that are inside their stream.");
    return D3DERR_INVALIDCALL;
  }

  const D3DMATRIX &matrix = state_.world_view_projection(by);
  std::span<const D3DMATRIX> turns;
  if (has_normal && blend != Blend::None)
    turns = state_.normal_matrices(blend == Blend::Weights ? weights + 1 : std::size(state_.world_matrices()));
  LightConstants lighting{};
  if (lit)
    state_.lighting_constants(inputs, by, lighting);
  const auto tweened = [&](const VertexColumn (&pair)[2], UINT at) {
    auto value = pair[0].read(at);
    if (pair[1].data) {
      const auto second = pair[1].read(at);
      for (int column = 0; column < 3; column++)
        value[column] += (second[column] - value[column]) * state_.render().tween_factor();
    }
    return value;
  };

  void *bytes = nullptr;
  if (FAILED(destination->Lock((UINT)destination_first, (UINT)destination_bytes, &bytes, 0)) || !bytes)
    return D3DERR_INVALIDCALL;
  for (UINT at = 0; at < vertex_count; at++) {
    char *out = static_cast<char *>(bytes) + (size_t)at * layout.stride;

    auto position = tweened(positions, at);
    position[3] = 1.0f;
    std::array<float, 4> normal = {};
    if (has_normal)
      normal = tweened(normals, at);
    if (blend != Blend::None) {
      // like the vertex program, the last world matrix takes what the weights leave of one
      std::array<float, 4> placed = {}, turned = {};
      const auto weight_of = blend_weight.read(at);
      float remaining = 1.0f;
      for (UINT index = 0; index <= weights; ++index) {
        const float weight = index < weights ? weight_of[index] : remaining;
        remaining -= weight;
        const UINT slot =
            blend_index.data ? static_cast<BYTE>(blend_index.data[size_t(at) * blend_index.stride + index]) : index;
        const auto &world = state_.world_matrices()[slot].m;
        for (int column = 0; column < 4; ++column)
          for (int row = 0; row < 4; ++row)
            placed[column] += weight * position[row] * world[row][column];
        if (!turns.empty())
          for (int column = 0; column < 3; ++column)
            for (int row = 0; row < 3; ++row)
              turned[column] += weight * normal[row] * turns[slot].m[row][column];
      }
      position = placed;
      normal = turned;
    }
    float clip[4];
    for (int column = 0; column < 4; column++)
      clip[column] = position[0] * matrix.m[0][column] + position[1] * matrix.m[1][column] +
                     position[2] * matrix.m[2][column] + position[3] * matrix.m[3][column];
    write_position(out + layout.position, clip, viewport_, clipping);

    if (write_colour) {
      D3DCOLOR colour = diffuse.data ? pack_colour(diffuse.read(at).data()) : 0xFFFFFFFF;
      if (lit) {
        const D3DCOLOR second = specular.data ? pack_colour(specular.read(at).data()) : 0;
        float shaded[4];
        light_vertex(lighting, position.data(), normal.data(), colour, second, shaded);
        colour = pack_colour(shaded);
      }
      memcpy(out + layout.colour, &colour, sizeof(colour));
    }
    if (texcoord_bytes)
      memcpy(out + layout.texcoord, coordinate.read(at).data(), texcoord_bytes);
  }
  return destination->Unlock();
}

} // namespace mullion::d3d9
