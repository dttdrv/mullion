// the geometry a Direct3D 9 draw reads, over the D3D11 device's buffers and draw path: the vertex and index buffers,
// the one stream source and the FVFs this build transforms, and the draws that read them (the render states, targets
// and viewport they are drawn under are d3d9_device_targets.cpp's, and the texture stage they sample
// d3d9_device_texture.cpp's).
#include "d3d9_device.hpp"
#include "log/trace.hpp"
#include <map>
#include <tuple>
#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <variant>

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

// D3D9 draws from a buffer that is still locked (Wine visual.c test_draw_mapped_buffer)
HRESULT
MTLD3D9Device::upload_open_buffers() {
  if (!Buffer9Storage::open_shadows.load(std::memory_order_relaxed))
    return S_OK;
  for (auto &stream : streams_)
    if (stream.buffer)
      if (HRESULT hr = stream.buffer->upload_open(); FAILED(hr))
        return hr;
  return index_buffer_ ? index_buffer_->upload_open() : S_OK;
}

void
MTLD3D9Device::bind_streams() {
  if (!dirty_streams_)
    return;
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
}

void
MTLD3D9Device::bind_ring_vertices(UINT stride) {
  // a gathered or UP draw temporarily replaces the application's stream zero.
  ID3D11Buffer *buffer = vertex_ring_.buffer();
  const UINT offset = vertex_ring_.offset();
  context_->IASetVertexBuffers(0, 1, &buffer, &stride, &offset);
  dirty_streams_ |= 1;
}

DWORD
MTLD3D9Device::packed_fixed_function_fvf(DWORD fvf) const {
  // the gather pads a single coordinate with D3D9's zero for the two-component shader input.
  if ((fvf & ~D3DFVF_DIFFUSE) == (D3DFVF_XYZ | D3DFVF_TEX1 | (D3DFVF_TEXTUREFORMAT1 << 16)))
    return fvf & ~(D3DFVF_TEXTUREFORMAT1 << 16);
  return fvf;
}

namespace {

struct VertexColumn {
  const char *data = nullptr;
  UINT stride = 0;
  // the vertices the source holds. the ones past them read zero
  size_t count = 0;
};

// resolve the declaration and bounds once per column, before reading any of its vertices.
template <typename ReadColumn>
HRESULT
gather_vertices(
    const std::vector<D3DVERTEXELEMENT9> &elements, DWORD packed_fvf, UINT count, void *destination, float factor,
    ReadColumn read
) {
  std::vector<D3DVERTEXELEMENT9> wanted;
  const UINT stride = FixedFunctionPipeline::stride(packed_fvf);
  if (!stride || !elements_from_fvf(packed_fvf, wanted))
    return D3DERR_INVALIDCALL;
  memset(destination, 0, (size_t)count * stride);
  for (const auto &element : wanted) {
    auto *out = static_cast<char *>(destination) + element.Offset;
    const auto find = [&](BYTE index) {
      return std::find_if(elements.begin(), elements.end(), [&](const auto &e) {
        return e.Usage == element.Usage && e.UsageIndex == index;
      });
    };
    const auto primary = find(element.UsageIndex);
    if (primary == elements.end())
      return D3DERR_INVALIDCALL;
    const UINT size = declaration_element_size(primary->Type);
    const UINT target = declaration_element_size(element.Type);
    if (!size || !target || (element.Usage != D3DDECLUSAGE_TEXCOORD && size != target))
      return D3DERR_INVALIDCALL;
    const UINT copied = std::min(size, target);
    const VertexColumn from = read(*primary, copied);
    if (!from.data)
      return D3DERR_INVALIDCALL;
    if (element.Usage == D3DDECLUSAGE_POSITION || element.Usage == D3DDECLUSAGE_NORMAL) {
      const auto secondary = find(1);
      if (secondary != elements.end()) {
        const VertexColumn to = read(*secondary, copied);
        if (!to.data)
          return D3DERR_INVALIDCALL;
        for (size_t v = 0; v < std::min(from.count, to.count); ++v) {
          float a[3], b[3];
          memcpy(a, from.data + v * from.stride, sizeof(a));
          memcpy(b, to.data + v * to.stride, sizeof(b));
          for (size_t i = 0; i < 3; ++i)
            a[i] = std::lerp(a[i], b[i], factor);
          memcpy(out + v * stride, a, sizeof(a));
        }
        continue;
      }
    }
    for (size_t v = 0; v < from.count; ++v)
      memcpy(out + v * stride, from.data + v * from.stride, copied);
  }
  return S_OK;
}

} // namespace

HRESULT
MTLD3D9Device::bind_gathered_declaration_stream(
    const std::vector<D3DVERTEXELEMENT9> &elements, UINT first, UINT vertex_count, DWORD packed_fvf, InstanceRun &run
) {
  packed_fvf = packed_fixed_function_fvf(packed_fvf);
  const UINT stride = FixedFunctionPipeline::stride(packed_fvf);
  if (!vertex_count || !stride)
    return D3DERR_INVALIDCALL;
  void *vertices = vertex_ring_.map(d3d11_device_.Get(), context_.Get(), (uint64_t)vertex_count * stride);
  if (!vertices)
    return D3DERR_INVALIDCALL;
  const HRESULT hr = pack_stream_vertices(elements, first, vertex_count, packed_fvf, run, vertices);
  vertex_ring_.unmap(context_.Get());
  if (FAILED(hr))
    return hr;
  bind_ring_vertices(stride);
  return S_OK;
}

HRESULT
MTLD3D9Device::pack_stream_vertices(
    const std::vector<D3DVERTEXELEMENT9> &elements, UINT first, UINT count, DWORD fvf, InstanceRun &run, void *destination
) {
  auto read = [&](const D3DVERTEXELEMENT9 &element, UINT size) -> VertexColumn {
    if (element.Stream >= kMaxStreams)
      return {};
    const StreamSlot &stream = streams_[element.Stream];
    const char *contents = stream.buffer ? stream.buffer->contents() : nullptr;
    if (!contents)
      return {};
    const UINT setting = stream_freq_[element.Stream];
    UINT row = first;
    UINT stride = stream.stride;
    if (setting & D3DSTREAMSOURCE_INSTANCEDATA) {
      // the same packed vertices cover every instance until one of their source rows changes.
      row = 0;
      stride = 0;
      const UINT divider = setting & ~kStreamFlags;
      if (divider && stream.stride) {
        row = run.first / divider;
        run.count = std::min(run.count, divider - run.first % divider);
      }
    }
    const uint64_t start = (uint64_t)stream.offset + element.Offset + (uint64_t)row * stream.stride;
    // a draw may name more vertices than the buffer holds (Wine visual.c test_sysmem_draw)
    const uint64_t end = start + size, bytes = stream.buffer->size();
    const uint64_t held = end > bytes ? 0 : stride ? (bytes - end) / stride + 1 : count;
    return {contents + start, stride, size_t(std::min<uint64_t>(held, count))};
  };
  return gather_vertices(elements, fvf, count, destination, state_.render().tween_factor(), read);
}

// The same gathering for the vertices DrawPrimitiveUP and DrawIndexedPrimitiveUP carry on the CPU: one array with one
// stride, read through the elements the declared format's layout names.
HRESULT
MTLD3D9Device::pack_up_vertices(
    const void *vertices, UINT stride, UINT vertex_count, DWORD declared_fvf, DWORD packed_fvf, void *destination
) {
  std::vector<D3DVERTEXELEMENT9> generated;
  const auto *elements = &generated;
  if (declaration_inputs_)
    elements = &declaration_inputs_->elements();
  else if (!elements_from_fvf(declared_fvf, generated))
    return D3DERR_INVALIDCALL;
  auto read = [&](const D3DVERTEXELEMENT9 &element, UINT size) -> VertexColumn {
    if (element.Stream || element.Offset + size > stride || (uint64_t)vertex_count * stride > UINT_MAX)
      return {};
    return {static_cast<const char *>(vertices) + element.Offset, stride, vertex_count};
  };
  return gather_vertices(*elements, packed_fvf, vertex_count, destination, state_.render().tween_factor(), read);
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

// a draw's first half, which every draw shares: the target SetRenderTarget named (the back buffer until it names
// another), the depth-stencil surface it tests against, the render state and the viewport. The pipeline that draws it is
// chosen next: a game's own programs when either stage is one (d3d9_device_shader.cpp), the fixed-function pipeline
// otherwise
ID3D11RenderTargetView *
MTLD3D9Device::srgb_target_view(UINT at) {
  ID3D11RenderTargetView *plain = render_target_views_[at].Get();
  if (!plain)
    return nullptr;
  if (srgb_target_sources_[at].Get() != plain) {
    srgb_target_sources_[at] = plain;
    srgb_target_views_[at].Reset();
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
      if (FAILED(d3d11_device_->CreateRenderTargetView(resource.Get(), &desc, &srgb_target_views_[at]))) {
        ERR_ONCE("D3D9: a render target has no sRGB view; D3DRS_SRGBWRITEENABLE writes it as it is.");
      }
    }
  }
  return srgb_target_views_[at] ? srgb_target_views_[at].Get() : plain;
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
  // clipped, a fixed-function XYZ draw's is too, and a fixed-function XYZRHW draw is clamped into the viewport's depth
  // range (Wine visual.c depth_clamp_test draws z 5 and 10 with XYZRHW and expects them drawn, while its XYZ quads are
  // clipped; zenable_test's no-depth-buffer pretransformed quad keeps z outside 0..1).
  const DWORD fixed_fvf = vertex_shader_ ? 0 : fixed_function_fvf();
  const bool pretransformed = fixed_fvf && (fixed_fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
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
  if (vertex_shader_ || pixel_shader_)
    return prepare_shader_draw();
  return prepare_fixed_function_draw();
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

// what a fixed-function draw is, from the device state: the format (which picks the shaders and the input layout), the
// texture stage it samples, the transform a transformed vertex is multiplied by, and the lights and material a lit
// vertex's colour comes from. Working that out is the draw path's job; turning it into the D3D11 shaders, layouts and
// constant buffers a draw binds is the pipeline's (d3d9_fixed_function.hpp), which is the only place that touches them
DWORD
MTLD3D9Device::tween_fvf() const {
  if (!vertex_shader_ && !fvf_ && declaration_inputs_ && state_.render().vertex_blend() == D3DVBF_TWEENING)
    return declaration_inputs_->tween_fvf();
  return 0;
}

DWORD
MTLD3D9Device::fixed_function_fvf() const {
  if (fvf_)
    return fvf_;
  if (!declaration_inputs_)
    return 0;
  if (const DWORD tween = tween_fvf())
    return tween;
  return declaration_inputs_->fixed_layout().fvf;
}

bool
MTLD3D9Device::uses_fixed_vertex(DWORD fvf) const {
  if (vertex_shader_ || !FixedFunctionPipeline::supports(fvf))
    return false;
  if (!pixel_shader_ || fvf_texcoord_width(fvf) < 3)
    return true;
  // the passthrough shader preserves the divisor of wide projected coordinates (Wine projected_textures_test).
  const DWORD flags = texture_stages_[0].texture_transform_flags();
  return !(flags & D3DTTFF_PROJECTED) && (flags & 0xF) < D3DTTFF_COUNT3;
}

BlendWeights
MTLD3D9Device::fixed_blend_weights(DWORD fvf, UINT words) const {
  if (!fvf_ && words)
    return {declaration_inputs_->fixed_layout().weights};
  return FixedFunctionPipeline::blend_weights(fvf, words);
}

namespace {

// what a stage's texture is, as the fixed-function pixel shaders' dims array reads it: 0 a 2D texture, 1 a cube, 2 a
// volume. a stage with no texture bound is 0, which samples the device's white texel.
UINT32
fixed_function_dimension(const IMTLD3D9Texture *texture) {
  if (!texture)
    return 0;
  switch (texture->dimension()) {
  case D3DRTYPE_CUBETEXTURE:
    return 1;
  case D3DRTYPE_VOLUMETEXTURE:
    return 2;
  default:
    return 0;
  }
}

void
fixed_colour(DWORD colour, float (&rgba)[4]) {
  rgba[0] = ((colour >> 16) & 0xFF) / 255.0f;
  rgba[1] = ((colour >> 8) & 0xFF) / 255.0f;
  rgba[2] = (colour & 0xFF) / 255.0f;
  rgba[3] = ((colour >> 24) & 0xFF) / 255.0f;
}

UINT
active_blend_weights(DWORD mode, UINT supplied) {
  return mode >= D3DVBF_1WEIGHTS && mode <= D3DVBF_3WEIGHTS ? std::min<UINT>(mode, supplied) : 0;
}

} // namespace

bool
MTLD3D9Device::generates_coordinates(DWORD fvf) {
  if ((fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZ && !FixedFunctionPipeline::blend_slots(fvf))
    return false;
  if (active_texgen_)
    return *active_texgen_;
  for (const auto &stage : texture_stages_) {
    if (stage.colour_op() == D3DTOP_DISABLE)
      break;
    switch (stage.texcoord_index() & 0xffff0000u) {
    case D3DTSS_TCI_CAMERASPACEPOSITION:
    case D3DTSS_TCI_CAMERASPACENORMAL:
    case D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR:
    case D3DTSS_TCI_SPHEREMAP:
      return active_texgen_.emplace(true);
    }
  }
  return active_texgen_.emplace(false);
}

FogState
MTLD3D9Device::fixed_function_fog(DWORD fvf) const {
  const auto &rs = state_.render();
  if (!rs.fog_enabled())
    return {};
  if (rs.fog_table_mode() != D3DFOG_NONE)
    return {FogSource::Table, rs.fog_table_mode()};
  // vertex fog is worked out as the device transforms a vertex. one already in screen space, or drawn with
  // FOGVERTEXMODE NONE, brings its factor in specular alpha (Microsoft Learn, "Vertex Fog"; Wine visual.c test_fog)
  if ((fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW && rs.fog_vertex_mode() != D3DFOG_NONE)
    return {FogSource::VertexZ, rs.fog_vertex_mode()};
  // a vertex shader's specular, or the lighting's, is not the vertex's own
  if (vertex_shader_ || !(fvf & D3DFVF_SPECULAR) || (FixedFunctionPipeline::lit(fvf) && rs.lighting_enabled()))
    return {};
  return {FogSource::Specular};
}

void
MTLD3D9Device::fixed_pixel_state(FixedFunctionDraw &draw) const {
  draw.flat_shaded = state_.render().flat_shaded();
  if (const FogState fog = fixed_function_fog(draw.fvf); fog.enabled()) {
    draw.fog_enabled = true;
    draw.fog_table_mode = fog.mode;
    if (fog.mode != D3DFOG_NONE)
      draw.fog_coordinate = state_.fog_coordinate(viewport_);
    draw.fog_start = state_.render().fog_start();
    draw.fog_end = state_.render().fog_end();
    draw.fog_density = state_.render().fog_density();
    fixed_colour(state_.render().fog_color(), draw.fog_color);
  }
  draw.alpha_test = state_.render().alpha_test_enabled() && state_.render().alpha_func() != D3DCMP_ALWAYS;
  draw.alpha_func = state_.render().alpha_func();
  draw.alpha_ref = state_.render().alpha_ref() & 0xffu;
  draw.spec_add =
      FixedFunctionPipeline::lit(draw.fvf) && state_.render().lighting_enabled() && state_.render().specular_enabled();
}

bool
MTLD3D9Device::requires_combiner(DWORD fvf) const {
  auto two_stage_colour_op = [](DWORD op) {
    return op == D3DTOP_DISABLE || op == D3DTOP_SELECTARG1 || op == D3DTOP_SELECTARG2 || op == D3DTOP_MODULATE ||
           op == D3DTOP_ADD || op == D3DTOP_SUBTRACT;
  };
  auto two_stage_arg = [](DWORD arg) {
    return !(arg & (D3DTA_COMPLEMENT | D3DTA_ALPHAREPLICATE)) && (arg & D3DTA_SELECTMASK) <= D3DTA_TFACTOR;
  };
  if ((fvf & D3DFVF_SPECULAR) && !(FixedFunctionPipeline::lit(fvf) && state_.render().lighting_enabled()))
    return true;
  // the programmable pixel shader can read all components of a wide coordinate.
  if (pixel_shader_ && fvf_texcoord_width(fvf) >= 3)
    return true;
  for (UINT stage = 0; stage < kMaxBlendStages; ++stage) {
    const auto &one = texture_stages_[stage];
    if (stage >= 2) {
      if (one.colour_op() != D3DTOP_DISABLE)
        return true;
      continue;
    }
    if (!two_stage_colour_op(one.colour_op()) || !two_stage_colour_op(one.alpha_op()) ||
        !two_stage_arg(one.colour_arg1()) || !two_stage_arg(one.colour_arg2()) || !two_stage_arg(one.alpha_arg1()) ||
        !two_stage_arg(one.alpha_arg2()) || !two_stage_arg(one.colour_arg0()) || !two_stage_arg(one.alpha_arg0()) ||
        (one.result_arg() & D3DTA_SELECTMASK) == D3DTA_TEMP || one.texture_transform_flags() > D3DTTFF_COUNT2)
      return true;
    // untextured draws still combine active stages unless a missing texture skips the stage.
    if (!FixedFunctionPipeline::textured(fvf) && (texture_sources_[stage] || !one.skipped_without_texture()) &&
        (one.colour_op() != D3DTOP_DISABLE || one.alpha_op() != D3DTOP_DISABLE))
      return true;
  }
  return false;
}

HRESULT
MTLD3D9Device::prepare_combiner(const FixedFunctionDraw &draw, FixedFunctionEightStage &eight) {
  for (UINT stage = 0; stage < kMaxBlendStages; stage++) {
    const TextureStageState9 &one = texture_stages_[stage];
    one.eight_board(eight.board.ops[stage], eight.board.args[stage], eight.board.args0[stage]);
    if (draw.coordinates)
      eight.board.args0[stage][3] = fvf_texcoord_width(draw.fvf, one.texcoord_index());
    // projected_textures_test divides by the last supplied component unless the requested width exceeds it.
    const DWORD raw_flags = one.texture_transform_flags();
    if ((raw_flags & D3DTTFF_PROJECTED) || raw_flags == 0xffffffffu) {
      const DWORD mode = one.texcoord_index() & 0xffff0000u;
      const UINT generated_width = mode == D3DTSS_TCI_SPHEREMAP ? 2 : 3;
      const UINT width = mode ? generated_width : fvf_texcoord_width(draw.fvf, one.texcoord_index());
      const UINT named = raw_flags & 0xFu;
      UINT count = (raw_flags == 0xffffffffu || named == 0 || named > 4) ? width : named;
      if (count > width || count < 3)
        count = 0;
      eight.board.args[stage][3] = count ? (D3DTTFF_PROJECTED | count) : (raw_flags & 0xFu);
    }
    if (FixedFunctionPipeline::transformed(draw.fvf))
      memcpy(eight.board.tex[stage], &state_.texture_transform(stage), sizeof(eight.board.tex[stage]));
    if (draw.user_pixel)
      continue;
    if (one.skipped_without_texture() && !texture_sources_[stage])
      eight.board.ops[stage][0] = D3DTOP_DISABLE;
    fixed_colour(one.constant_value(), eight.board.constants8[stage]);
    eight.samplers[stage] = sampler_states_[stage].state(d3d11_device_.Get());
    if (!eight.samplers[stage])
      return D3DERR_INVALIDCALL;
    if (texture_sources_[stage])
      eight.views[stage] = texture_sources_[stage]->view(sampler_states_[stage].srgb());
    eight.board.dims[stage][0] = fixed_function_dimension(texture_sources_[stage]);
  }
  if (draw.user_pixel)
    return S_OK;
  fixed_colour(state_.render().texture_factor(), eight.board.factor);
  eight.board.fog[0] = draw.fog_enabled ? 1.0f : 0.0f;
  eight.board.fog[1] = draw.fog_start;
  eight.board.fog[2] = draw.fog_end;
  eight.board.fog[3] = draw.fog_density;
  memcpy(eight.board.fogcolor, draw.fog_color, sizeof(eight.board.fogcolor));
  eight.board.fog_coordinate = draw.fog_coordinate;
  eight.board.alpha[0] = draw.alpha_test ? 1u : 0u;
  eight.board.alpha[1] = draw.alpha_func;
  eight.board.alpha[2] = draw.alpha_ref;
  eight.board.alpha[3] = draw.fog_table_mode;
  // D3DRS_SPECULARENABLE adds COLOR1 to the colour after the last stage (tests/d3d9/fixed_function_shaders.cpp)
  eight.board.misc[0] = state_.render().specular_enabled() ? 1u : 0u;
  return S_OK;
}

HRESULT
MTLD3D9Device::prepare_sampling(DWORD fvf, FixedFunctionSampling &sampling) {
  sampling.texture = texture_sources_[0] ? texture_sources_[0]->view(sampler_states_[0].srgb()) : nullptr;
  sampling.sampler = sampler_states_[0].state(d3d11_device_.Get());
  if (!sampling.sampler)
    return D3DERR_INVALIDCALL;
  texture_stages_[0].constants(sampling.ops, sampling.args);
  if (texture_stages_[1].colour_op() != D3DTOP_DISABLE &&
      (texture_sources_[1] || !texture_stages_[1].skipped_without_texture())) {
    sampling.stage1 = true;
    sampling.texture1 = texture_sources_[1] ? texture_sources_[1]->view(sampler_states_[1].srgb()) : nullptr;
    sampling.dims[1][0] = fixed_function_dimension(texture_sources_[1]);
    sampling.sampler1 = sampler_states_[1].state(d3d11_device_.Get());
    if (!sampling.sampler1)
      return D3DERR_INVALIDCALL;
    texture_stages_[1].constants(sampling.ops1, sampling.args1, true);
    // stage 1's own texture transform: its matrix and flags are not stage 0's (Wine visual.c test_texcoordindex's
    // D3DTTFF_COUNT2 stage 1 pass). D3DTTFF_PROJECTED alone behaves like COUNT4 | PROJECTED.
    DWORD flags1 = texture_stages_[1].texture_transform_flags();
    if (flags1 == D3DTTFF_PROJECTED)
      flags1 = D3DTTFF_COUNT4 | D3DTTFF_PROJECTED;
    const DWORD count1 = flags1 & 0xFu;
    if (FixedFunctionPipeline::transformed(fvf) && count1 >= 2 && count1 <= 4) {
      sampling.transform1 = flags1;
      memcpy(sampling.tex1, &state_.texture_transform(1), sizeof(sampling.tex1));
    }
  }
  // COUNT1 and pre-transformed coordinates pass through unchanged (texture_transform_flags_test).
  const DWORD transform_flags = texture_stages_[0].texture_transform_flags() & ~D3DTTFF_PROJECTED;
  if (FixedFunctionPipeline::transformed(fvf) && transform_flags >= D3DTTFF_COUNT2 &&
      transform_flags <= D3DTTFF_COUNT4) {
    sampling.transform0 = true;
    memcpy(sampling.tex0, &state_.texture_transform(0), sizeof(sampling.tex0));
  }
  fixed_colour(state_.render().texture_factor(), sampling.factor);
  return S_OK;
}

HRESULT
MTLD3D9Device::prepare_fixed_function_draw(FixedInputs *inputs) {
  const DWORD fvf = fixed_function_fvf();
  if (!FixedFunctionPipeline::supports(fvf))
    return D3DERR_INVALIDCALL;

  FixedFunctionDraw draw{};
  draw.viewport = viewport_;
  draw.diffuse = (fvf & D3DFVF_DIFFUSE) != 0;
  draw.fvf = fvf;
  draw.user_pixel = pixel_shader_ && !vertex_shader_;
  if (!draw.user_pixel)
    fixed_pixel_state(draw);
  const UINT blend_slots = FixedFunctionPipeline::blend_slots(fvf);
  const bool lighting_on = state_.render().lighting_enabled();
  const bool blend_attributes = blend_slots && ((fvf & (D3DFVF_NORMAL | D3DFVF_SPECULAR | D3DFVF_TEXCOUNT_MASK)) ||
                                                state_.render().clip_plane_enable());
  bool generated = blend_attributes || generates_coordinates(fvf);
  bool needs_eight = generated || (!blend_slots && requires_combiner(fvf));
  if (FixedFunctionPipeline::pair_format(fvf)) {
    if (needs_eight || state_.render().clip_plane_enable()) {
      generated = true;
      needs_eight = true;
    } else {
      auto &sets = draw.uv_pair.emplace();
      const UINT count = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
      for (UINT stage = 0; stage < sets.size(); ++stage) {
        const UINT set = texture_stages_[stage].texcoord_index();
        sets[stage] = set < count ? set : kMaxTexcoords;
      }
    }
  }
  std::variant<std::monostate, FixedFunctionSampling, FixedFunctionEightStage> stages;
  TextureCoordinates coordinates;
  if (generated)
    draw.coordinates = &coordinates;
  if (needs_eight) {
    auto &eight = stages.emplace<FixedFunctionEightStage>();
    eight.textured = FixedFunctionPipeline::textured(fvf);
    eight.vertex_specular = (fvf & D3DFVF_SPECULAR) != 0;
    eight.lit = FixedFunctionPipeline::lit(fvf) && lighting_on;
    draw.eight_stage = &eight;
    // generated coordinates read the texture transforms in the same board as the combiner.
    if (draw.user_pixel && !generated)
      eight.board.dims[0][0] = fixed_function_dimension(texture_sources_[0]);
    else if (HRESULT hr = prepare_combiner(draw, eight); FAILED(hr))
      return hr;
  } else if (
      FixedFunctionPipeline::textured(fvf) &&
      (draw.user_pixel || texture_sources_[0] || !texture_stages_[0].skipped_without_texture())
  ) {
    // volume texture dimensions select a matching vertex input even with a programmable pixel shader.
    auto &sampling = stages.emplace<FixedFunctionSampling>();
    sampling.dims[0][0] = fixed_function_dimension(texture_sources_[0]);
    draw.sampling = &sampling;
    if (!draw.user_pixel) {
      if (HRESULT hr = prepare_sampling(fvf, sampling); FAILED(hr))
        return hr;
    }
  }
  draw.lit = draw.eight_stage ? draw.eight_stage->lit
                              : FixedFunctionPipeline::lit(fvf) && (lighting_on || (fvf & D3DFVF_NORMAL));
  // what a programmable stage has to link to
  if (inputs) {
    const bool specular = draw.lit || (draw.eight_stage && draw.eight_stage->vertex_specular);
    *inputs = generated      ? FixedInputs::Generated
              : specular     ? FixedInputs::Specular
              : draw.uv_pair ? FixedInputs::CoordinatePair
                             : FixedInputs::Coordinate;
  }
  if (!draw.user_pixel) {
    dirty_textures_ |= kPixelTextures;
    bound_textures_ |= kPixelTextures;
    if (vertex_shader_)
      return fixed_function_.bind_pixel(d3d11_device_.Get(), context_.Get(), draw);
  }
  return bind_fixed_stages(draw, blend_slots);
}

HRESULT
MTLD3D9Device::bind_fixed_stages(FixedFunctionDraw &draw, UINT blend_slots) {
  const auto fvf = draw.fvf;
  D3DMATRIX tweened, tweened_normal;
  float blend_view_projection[16];
  if (blend_slots) {
    using Blend = FixedFunctionDraw::Blend;
    const bool indices = FixedFunctionPipeline::blend_indices(fvf);
    if (indices)
      draw.blend = state_.render().indexed_blending() ? Blend::Indexed : Blend::SkipIndices;
    draw.blend_weights = fixed_blend_weights(fvf, blend_slots - indices);
    const DWORD mode = state_.render().vertex_blend();
    draw.blend_active = active_blend_weights(mode, draw.blend_weights.count());
    draw.blend_worlds = state_.world_matrices();
    if (mode == D3DVBF_TWEENING) {
      tweened = state_.blended_world();
      draw.blend_worlds = {&tweened, 1};
      if (draw.coordinates) {
        tweened_normal = normal_transform(tweened);
        draw.blend_normals = {&tweened_normal, 1};
      }
    } else {
      if (draw.blend != Blend::Indexed)
        draw.blend_worlds = draw.blend_worlds.first(draw.blend_active + 1);
      if (draw.coordinates)
        draw.blend_normals = state_.normal_matrices(draw.blend_worlds.size());
    }
    state_.view_projection(blend_view_projection);
    draw.projection = blend_view_projection;
  }
  float clip_planes[DeviceState::kClipPlanes * 4];
  const bool vertex_tween = tween_fvf() != 0;
  if (FixedFunctionPipeline::transformed(fvf)) {
    if (!draw.projection)
      draw.projection = state_.world_view_projection(vertex_tween);
    if (state_.clip_space_planes(true, clip_planes))
      draw.clip_planes = clip_planes;
    else if (draw.coordinates) {
      std::fill_n(clip_planes, std::size(clip_planes), 0.0f);
      draw.clip_planes = clip_planes;
    }
  }
  LightConstants lighting{};
  if (draw.coordinates || draw.lit) {
    auto world = draw.blend_worlds.empty() ? state_.blended_world(vertex_tween) : identity_matrix();
    state_.lighting_constants(fvf, lighting, world, draw.coordinates);
    draw.lighting = &lighting;
  }
  return fixed_function_.bind(d3d11_device_.Get(), context_.Get(), draw);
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
  declaration_ = cached->second;
  declaration_inputs_ = cached->second;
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

  ComPtr<IMTLD3D9Buffer> ours;
  // D3D9 accepts stride 0 on a non-null stream: it is a stream the draw does not read, not an invalid binding
  if (FAILED(buffer->QueryInterface(IID_IMTLD3D9Buffer, reinterpret_cast<void **>(ours.GetAddressOf()))) ||
      offset > ours->size())
    return D3DERR_INVALIDCALL;
  release_stream(stream);
  ours->add_private_ref();
  streams_[stream].source = buffer;
  streams_[stream].buffer = ours.Get();
  streams_[stream].offset = offset;
  streams_[stream].stride = stride;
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
  ComPtr<IMTLD3D9Buffer> ours;
  if (FAILED(indices->QueryInterface(IID_IMTLD3D9Buffer, reinterpret_cast<void **>(ours.GetAddressOf()))))
    return D3DERR_INVALIDCALL;
  release_indices();
  ours->add_private_ref();
  indices_ = indices;
  index_buffer_ = ours.Get();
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
  const DWORD ff_fvf = vertex_shader_ ? 0 : fixed_function_fvf();
  // a declaration the pipeline's static layouts cannot read as it is (its elements split over streams, or placed at
  // offsets of its own) is gathered into the format it names
  bool gathered = false;
  // a fixed-function draw's stream is the FVF's size; a shader draw reads the stride the stream was set with
  if (!streams_[0].buffer)
    return D3DERR_INVALIDCALL;
  if (uses_fixed_vertex(ff_fvf)) {
    if (declaration_inputs_ && !fvf_)
      gathered = packed_fixed_function_fvf(ff_fvf) != ff_fvf ||
                 declaration_inputs_->fixed_layout().packing == FixedLayout::Packing::Gather;
    if (!gathered && streams_[0].stride < FixedFunctionPipeline::stride(ff_fvf))
      return D3DERR_INVALIDCALL;
  } else if ((!vertex_shader_ && !pixel_shader_) || (!declaration_inputs_ && !fvf_)) {
    return D3DERR_INVALIDCALL;
  }
  // a UINT vertex bound times a UINT stride plus a UINT offset always fits in uint64_t.
  // Windows allows short buffers, so only reject actual wrap on direct draws.
  const uint64_t end = uint64_t(start_vertex) + count;
  if (end > UINT_MAX) {
    if (gathered)
      return D3DERR_INVALIDCALL;
    for (const auto &stream : streams_) {
      uint64_t bytes;
      if (stream.buffer && (__builtin_mul_overflow(end, stream.stride, &bytes) || bytes > UINT64_MAX - stream.offset))
        return D3DERR_INVALIDCALL;
    }
  }

  HRESULT hr = prepare_draw();
  if (FAILED(hr))
    return hr;
  if (FAILED(hr = upload_open_buffers()))
    return hr;
  if (gathered) {
    InstanceRun run;
    if (FAILED(hr = bind_gathered_declaration_stream(declaration_inputs_->elements(), start_vertex, count, ff_fvf, run)))
      return hr;
    start_vertex = 0;
  } else {
    bind_streams();
  }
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
  const DWORD ff_fvf = vertex_shader_ ? 0 : fixed_function_fvf();
  // Windows accepts DrawIndexedPrimitive with a null stream 0 after DrawPrimitiveUP cleared it, and draws nothing
  // without an index buffer (Wine device.c test_draw_primitive); a vertex format is still required.
  if (!vertex_count || (!declaration_inputs_ && !fvf_))
    return D3DERR_INVALIDCALL;
  if (!index_buffer_)
    return S_OK;
  // a declaration split over streams (or laid out at its own offsets) is gathered into the format it names
  bool gathered = false;
  if (uses_fixed_vertex(ff_fvf)) {
    if (declaration_inputs_ && !fvf_)
      gathered = packed_fixed_function_fvf(ff_fvf) != ff_fvf ||
                 declaration_inputs_->fixed_layout().packing == FixedLayout::Packing::Gather;
    if (!gathered && streams_[0].buffer && streams_[0].stride < FixedFunctionPipeline::stride(ff_fvf))
      return D3DERR_INVALIDCALL;
  } else if (!vertex_shader_ && !pixel_shader_) {
    return D3DERR_INVALIDCALL;
  }
  const UINT index_size = index_buffer_->format() == D3DFMT_INDEX32 ? 4 : 2;
  if (((uint64_t)start_index + count) * index_size > index_buffer_->size())
    return D3DERR_INVALIDCALL;

  // MinVertexIndex is relative to the signed base. NumVertices is a length, not an end index.
  const int64_t first = int64_t(base_vertex) + min_vertex;
  const int64_t end = first + vertex_count;
  if ((gathered || streams_[0].buffer) && first < 0)
    return D3DERR_INVALIDCALL;
  if (gathered && end > UINT_MAX)
    return D3DERR_INVALIDCALL;

  HRESULT hr = prepare_draw();
  if (FAILED(hr))
    return hr;
  if (FAILED(hr = upload_open_buffers()))
    return hr;
  if (!gathered)
    bind_streams();
  if (state_.render().point_fill())
    type = D3DPT_POINTLIST;
  if (type == D3DPT_TRIANGLEFAN) {
    if (FAILED(hr = bind_fan_triangle_list(index_buffer_->contents(), index_size, start_index, primitive_count)))
      return hr;
    type = D3DPT_TRIANGLELIST;
    count = primitive_count * 3;
    start_index = 0;
  } else {
    context_->IASetIndexBuffer(index_buffer_->buffer(), index_size == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, 0);
  }
  context_->IASetPrimitiveTopology(topology_of(type));

  // stream zero carries the draw count even when the declaration does not use it.
  const UINT setting = stream_freq_[0];
  const UINT instances = (setting & D3DSTREAMSOURCE_INDEXEDDATA) ? std::max(1u, setting & ~kStreamFlags) : 1;
  if (!gathered) {
    context_->DrawIndexedInstanced(count, instances, start_index, base_vertex, 0);
    return S_OK;
  }
  // skip the unreferenced prefix, keeping the rebased D3D11 draw within its signed base range.
  const UINT skip = std::min(first, int64_t(base_vertex) - INT_MIN);
  base_vertex = INT(int64_t(base_vertex) - skip);
  const UINT gathered_count = end - skip;
  const auto &elements = declaration_inputs_->elements();
  for (UINT instance = 0; instance < instances;) {
    InstanceRun run{instance, instances - instance};
    if (FAILED(hr = bind_gathered_declaration_stream(elements, skip, gathered_count, ff_fvf, run)))
      return hr;
    context_->DrawIndexedInstanced(count, run.count, start_index, base_vertex, 0);
    instance += run.count;
  }
  return S_OK;
}

HRESULT
MTLD3D9Device::upload_up_vertices(const void *data, UINT first, UINT count, UINT stride, UINT &bind_stride) {
  if (!count)
    return D3DERR_INVALIDCALL;
  const uint64_t offset = uint64_t(first) * stride;
  const uint64_t bytes = uint64_t(count) * stride;
  if (offset > SIZE_MAX || bytes > SIZE_MAX - offset)
    return D3DERR_INVALIDCALL;

  const DWORD fvf = vertex_shader_ ? 0 : fixed_function_fvf();
  DWORD packed = 0;
  if (uses_fixed_vertex(fvf)) {
    if (stride < FixedFunctionPipeline::stride(fvf))
      return D3DERR_INVALIDCALL;
    const DWORD layout = packed_fixed_function_fvf(fvf);
    if (layout != fvf || (!fvf_ && declaration_inputs_->fixed_layout().packing == FixedLayout::Packing::Gather))
      packed = layout;
  } else if (!vertex_shader_ && !pixel_shader_) {
    return D3DERR_INVALIDCALL;
  }
  bind_stride = packed ? FixedFunctionPipeline::stride(packed) : stride;
  void *staged = vertex_ring_.map(d3d11_device_.Get(), context_.Get(), uint64_t(count) * bind_stride);
  if (!staged)
    return D3DERR_INVALIDCALL;
  const auto *vertices = static_cast<const char *>(data) + offset;
  HRESULT hr = S_OK;
  if (packed)
    hr = pack_up_vertices(vertices, stride, count, fvf, packed, staged);
  else
    memcpy(staged, vertices, bytes);
  vertex_ring_.unmap(context_.Get());
  return hr;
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
  if (!declaration_inputs_ && !fvf_) {
    release_stream(0);
    return D3DERR_INVALIDCALL;
  }
  UINT bind_stride;
  HRESULT hr = upload_up_vertices(vertices, 0, count, stride, bind_stride);
  if (FAILED(hr))
    return hr;
  hr = prepare_draw();
  if (FAILED(hr))
    return hr;
  bind_ring_vertices(bind_stride);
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
  if (!declaration_inputs_ && !fvf_) {
    release_stream(0);
    release_indices();
    return D3DERR_INVALIDCALL;
  }
  // the indices address the original array. rebase them onto the uploaded range.
  UINT bind_stride;
  HRESULT hr = upload_up_vertices(data, min_vertex_idx, vertex_count, stride, bind_stride);
  if (FAILED(hr))
    return hr;
  if (state_.render().point_fill())
    type = D3DPT_POINTLIST;
  const UINT index_size = index_format == D3DFMT_INDEX32 ? 4 : 2;
  if (type != D3DPT_TRIANGLEFAN) {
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
  bind_ring_vertices(bind_stride);
  if (type == D3DPT_TRIANGLEFAN) {
    hr = bind_fan_triangle_list(index_data, index_size, 0, primitive_count);
    type = D3DPT_TRIANGLELIST;
    count = primitive_count * 3;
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
    if (element.Stream == 0xFF)
      break;
    if (element.Stream != 0)
      continue;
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

D3DCOLOR
pack_colour(const float rgba[4]) {
  auto byte = [](float value) -> DWORD {
    const float clamped = value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value;
    return (DWORD)(clamped * 255.0f + 0.5f);
  };
  return D3DCOLOR_ARGB(byte(rgba[3]), byte(rgba[0]), byte(rgba[1]), byte(rgba[2]));
}

} // namespace

// IDirect3DDevice9::ProcessVertices: the vertices stream 0 holds from `source_start`, in the FVF the device draws with,
// put through the fixed-function transform and lighting a draw would put them through, and written as screen-space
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
  if (vertex_shader_) {
    ERR_ONCE("D3D9: ProcessVertices runs the fixed-function vertex pipeline; this call was made with a vertex shader "
             "bound.");
    return D3DERR_INVALIDCALL;
  }
  const DWORD fvf = fixed_function_fvf();
  if (!FixedFunctionPipeline::supports(fvf) || !FixedFunctionPipeline::transformed(fvf)) {
    ERR_ONCE("D3D9: ProcessVertices requires a transformable vertex format, got FVF 0x", std::hex, fvf, ".");
    return D3DERR_INVALIDCALL;
  }

  ProcessedLayout layout{};
  if (destination_declaration) {
    ComPtr<IMTLD3D9VertexDeclaration> declaration;
    if (FAILED(destination_declaration->QueryInterface(
            IID_IMTLD3D9VertexDeclaration, reinterpret_cast<void **>(declaration.GetAddressOf())
        )) ||
        !layout_of_declaration(declaration->elements(), layout)) {
      ERR_ONCE("D3D9: ProcessVertices writes a declaration whose stream 0 has a D3DDECLUSAGE_POSITIONT of four floats.");
      return D3DERR_INVALIDCALL;
    }
  } else {
    D3DVERTEXBUFFER_DESC desc{};
    if (FAILED(destination->GetDesc(&desc)) || !layout_of_fvf(desc.FVF, layout)) {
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

  // keep a direct source locked while reading it. only an alias has to be copied before the destination lock.
  const UINT source_size = FixedFunctionPipeline::stride(fvf);
  UINT source_stride = source_size;
  const char *source = nullptr;
  std::unique_ptr<char[]> packed;
  struct ReadLock {
    IDirect3DVertexBuffer9 *buffer = nullptr;
    ~ReadLock() {
      if (buffer)
        buffer->Unlock();
    }
  } read;
  const bool tween = tween_fvf() != 0;
  if (tween || (!fvf_ && declaration_inputs_->fixed_layout().packing == FixedLayout::Packing::Gather)) {
    size_t size;
    if (__builtin_mul_overflow(source_size, vertex_count, &size))
      return D3DERR_INVALIDCALL;
    packed = std::make_unique_for_overwrite<char[]>(size);
    InstanceRun run;
    if (FAILED(pack_stream_vertices(declaration_inputs_->elements(), source_start, vertex_count, fvf, run, packed.get())))
      return D3DERR_INVALIDCALL;
    source = packed.get();
  } else {
    const StreamSlot &stream = streams_[0];
    source_stride = stream.stride;
    if (!stream.source || source_stride < source_size)
      return D3DERR_INVALIDCALL;
    const uint64_t first = (uint64_t)stream.offset + (uint64_t)source_start * source_stride;
    const uint64_t size = (uint64_t)(vertex_count - 1) * source_stride + source_size;
    if (first > stream.buffer->size() || size > stream.buffer->size() - first)
      return D3DERR_INVALIDCALL;
    void *bytes = nullptr;
    if (FAILED(stream.source->Lock((UINT)first, (UINT)size, &bytes, D3DLOCK_READONLY)) || !bytes)
      return D3DERR_INVALIDCALL;
    read.buffer = stream.source;
    source = static_cast<const char *>(bytes);
    if (target.Get() == stream.buffer) {
      packed = std::make_unique_for_overwrite<char[]>(size);
      memcpy(packed.get(), bytes, size);
      read.buffer->Unlock();
      read.buffer = nullptr;
      source = packed.get();
    }
  }

  const bool lit_format = FixedFunctionPipeline::lit(fvf);
  // a format that can be lit is still the vertex's own colour while D3DRS_LIGHTING is off
  const bool lit = lit_format && state_.render().lighting_enabled();
  // all declared weights precede the colour even if fewer are active for this draw.
  const UINT slots = FixedFunctionPipeline::blend_slots(fvf);
  const bool indices = FixedFunctionPipeline::blend_indices(fvf);
  const auto weights = fixed_blend_weights(fvf, slots - indices);
  const bool indexed = indices && state_.render().indexed_blending();
  const UINT active = active_blend_weights(state_.render().vertex_blend(), weights.count());
  const bool has_normal = (fvf & D3DFVF_NORMAL) != 0;
  const bool has_colour = (fvf & D3DFVF_DIFFUSE) != 0;
  const UINT normal_offset = (3 + slots) * sizeof(float);
  const UINT index_offset = normal_offset - sizeof(DWORD);
  const UINT colour_offset = normal_offset + (has_normal ? 3 * sizeof(float) : 0);
  const bool has_specular = (fvf & D3DFVF_SPECULAR) != 0;
  const UINT specular_offset = colour_offset + (has_colour ? sizeof(D3DCOLOR) : 0);
  const UINT texcoord_offset = specular_offset + (has_specular ? sizeof(D3DCOLOR) : 0);
  const bool copy_data = !(flags & D3DPV_DONOTCOPYDATA);
  const bool write_colour = layout.colour != UINT_MAX && (copy_data || lit);
  // ProcessVertices preserves any destination components the input does not supply.
  const UINT texcoord_bytes = copy_data ? sizeof(float) * std::min(layout.texcoord_floats, fvf_texcoord_width(fvf)) : 0;

  float view_projection[16];
  if (active || indexed)
    state_.view_projection(view_projection);
  const float *matrix = active || indexed ? view_projection : state_.world_view_projection(tween);
  std::span<const D3DMATRIX> normals;
  if (lit && has_normal && (active || indexed))
    normals = state_.normal_matrices(indexed ? std::size(state_.world_matrices()) : active + 1);
  LightConstants lighting{};
  if (lit)
    state_.lighting_constants(fvf, lighting, active || indexed ? identity_matrix() : state_.blended_world(tween));

  void *bytes = nullptr;
  if (FAILED(destination->Lock((UINT)destination_first, (UINT)destination_bytes, &bytes, 0)) || !bytes)
    return D3DERR_INVALIDCALL;
  for (UINT at = 0; at < vertex_count; at++) {
    const char *in = source + (size_t)at * source_stride;
    char *out = static_cast<char *>(bytes) + (size_t)at * layout.stride;

    float position[4] = {0, 0, 0, 1};
    memcpy(position, in, 3 * sizeof(float));
    float normal[3] = {};
    if (lit && has_normal)
      memcpy(normal, in + normal_offset, sizeof(normal));
    if (active || indexed) {
      // like the blend shader, apply the implicit remainder to the next world matrix.
      float blended[4] = {};
      float blended_normal[3] = {};
      float remaining = 1.0f;
      for (UINT index = 0; index <= active; ++index) {
        float weight = remaining;
        if (index < active) {
          if (weights.type == D3DDECLTYPE_D3DCOLOR)
            weight = static_cast<BYTE>(in[3 * sizeof(float) + 2 - index]) / 255.0f;
          else
            memcpy(&weight, in + (3 + index) * sizeof(float), sizeof(weight));
          remaining -= weight;
        }
        const UINT slot = indexed ? static_cast<BYTE>(in[index_offset + index]) : index;
        const auto &world = state_.world_matrices()[slot];
        for (int column = 0; column < 4; ++column)
          blended[column] += weight * (position[0] * world.m[0][column] + position[1] * world.m[1][column] +
                                       position[2] * world.m[2][column] + world.m[3][column]);
        if (!normals.empty()) {
          const auto &n = normals[slot].m;
          for (int column = 0; column < 3; ++column)
            blended_normal[column] +=
                weight * (normal[0] * n[0][column] + normal[1] * n[1][column] + normal[2] * n[2][column]);
        }
      }
      memcpy(position, blended, sizeof(position));
      if (!normals.empty())
        memcpy(normal, blended_normal, sizeof(normal));
    }
    float clip[4];
    for (int column = 0; column < 4; column++)
      clip[column] = position[0] * matrix[column] + position[1] * matrix[4 + column] +
                     position[2] * matrix[8 + column] + position[3] * matrix[12 + column];
    const float rhw = clip[3] != 0.0f ? 1.0f / clip[3] : 0.0f;
    const float screen[4] = {
        (float)viewport_.X + (1.0f + clip[0] * rhw) * 0.5f * (float)viewport_.Width,
        (float)viewport_.Y + (1.0f - clip[1] * rhw) * 0.5f * (float)viewport_.Height,
        viewport_.MinZ + clip[2] * rhw * (viewport_.MaxZ - viewport_.MinZ),
        rhw,
    };
    memcpy(out + layout.position, screen, sizeof(screen));

    if (write_colour) {
      D3DCOLOR colour = has_colour ? 0 : 0xFFFFFFFF;
      if (has_colour)
        memcpy(&colour, in + colour_offset, sizeof(colour));
      if (lit) {
        D3DCOLOR specular = 0;
        if (has_specular)
          memcpy(&specular, in + specular_offset, sizeof(specular));
        float shaded[4];
        light_vertex(lighting, position, normal, colour, specular, shaded);
        colour = pack_colour(shaded);
      }
      memcpy(out + layout.colour, &colour, sizeof(colour));
    }
    if (texcoord_bytes)
      memcpy(out + layout.texcoord, in + texcoord_offset, texcoord_bytes);
  }
  return destination->Unlock();
}

} // namespace mullion::d3d9
