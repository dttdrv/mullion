// the draw a game's own shaders make: the vertex declaration it reads its vertices through, the translated programs
// (d3d9_shader_translator.cpp), and the constant buffers its float, integer and boolean tables are uploaded to. the
// geometry, the render states and the targets the draw reads are d3d9_device_draw.cpp's and d3d9_device_targets.cpp's.
#include "d3d9_device.hpp"
#include <bit>
#include <vector>

namespace mullion::d3d9 {

namespace {

// what fogs a vertex shader's draw: FOGTABLEMODE, or the oFog it may write (Wine visual.c fog_with_shader_test).
// With a vs_1_1 program that does not write oFog, FOGVERTEXMODE is ignored and the pixel is fully fogged when
// FOGTABLEMODE is NONE (the "fog coord isn't available" rows in that test). A vs_2_0 or later program that omits
// oFog leaves the coordinate unavailable without that quirk, so it does not fog (tests/d3d9/d3d9_extra.cpp).
FogState resolve_fog_state(bool enabled, DWORD table_mode, bool writes_fog, UINT vertex_shader_major) {
  FogState fog;
  if (!enabled)
    return fog;
  if (table_mode != D3DFOG_NONE) {
    fog.source = FogSource::Table;
    fog.mode = table_mode;
  } else if (writes_fog) {
    fog.source = FogSource::FogCoord;
  } else if (vertex_shader_major < 2) {
    // the old vs_1_1 reference fogs fully when oFog is absent; vs_2_0+ leaves it unavailable and unfogged
    fog.source = FogSource::Full;
  }
  return fog;
}

// D3DTSS_TEXTURETRANSFORMFLAGS with PROJECTED: which texcoord component divides .xy for ps_1.x `tex`
template <typename Stages>
BumpEnvState resolve_bump_env(const Stages &stages) {
  BumpEnvState bump;
  for (UINT stage = 0; stage < BumpEnvState::kStages; stage++)
    stages[stage].bump_env(bump.matrix[stage], bump.lscale[stage], bump.loffset[stage]);
  return bump;
}

// which component of the stage's coordinate divides its x and y, for a D3DTTFF_PROJECTED stage. The rule is the one
// Wine's own fixed-function pipeline encodes (wined3d glsl_shader.c: COUNT3 samples .xyz through a projected sampler,
// everything else .xy) and the one visual.c projected_textures_test records:
//  - a game's own vertex shader writes oT0 whole, and D3D9 divides by its w whatever the flags name (the test's
//    programmable runs are all labelled "like COUNT4 | PROJECTED");
//  - a fixed-function vertex's COUNT3 divides by z and COUNT4 by w;
//  - PROJECTED alone, or an invalid count, means the count the coordinate carries: z for a three-component coordinate
//    and w for a four-component one;
//  - a count the declaration cannot supply leaves the stage unprojected (COUNT3|PROJECTED over a FLOAT2 coordinate),
//    as does COUNT1 and COUNT2, whose projected sample is a two-component one.
TexProjectState resolve_tex_project(DWORD flags, UINT declared_width, bool game_vertex) {
  TexProjectState project;
  if ((flags & D3DTTFF_PROJECTED) || flags == 0xffffffffu) {
    if (game_vertex) {
      project.divide_component = 3;
    } else {
      const UINT width = declared_width ? std::min<UINT>(declared_width, 4u) : 4u;
      const UINT named = flags & 0xFu;
      UINT count;
      if (flags == 0xffffffffu || named == 0 || named > 4)
        count = width;   // the coordinate's own last component
      else
        count = named;
      if (count > width || count < 3)
        count = 0;       // a component the vertex does not carry, or a two-component projected sample: no divide
      project.divide_component = count ? count - 1 : 0;   // COUNT3→2 (.z), COUNT4→3 (.w)
    }
  }
  return project;
}

// the components the declaration's first texture coordinate set carries, 0 when it declares none
UINT declaration_texcoord_width(const std::vector<D3DVERTEXELEMENT9> &elements) {
  for (const auto &element : elements) {
    if (element.Usage == D3DDECLUSAGE_TEXCOORD && element.UsageIndex == 0) {
      const UINT mask = declaration_type_mask(element.Type);
      UINT width = 0;
      for (UINT bit = 0; bit < 4; bit++)
        if (mask & (1u << bit))
          width++;
      return width;
    }
  }
  return 0;
}

} // namespace

HRESULT
MTLD3D9Device::CreateVertexDeclaration(
    const D3DVERTEXELEMENT9 *elements, IDirect3DVertexDeclaration9 **declaration
) {
  if (!elements || !declaration)
    return D3DERR_INVALIDCALL;
  *declaration = nullptr;

  std::vector<D3DVERTEXELEMENT9> list;
  bool terminated = false;
  // D3D9's declarations have at most 64 elements; the shader inputs this build places are the first sixteen registers
  for (UINT at = 0; at < 64; at++) {
    const D3DVERTEXELEMENT9 &element = elements[at];
    if (element.Stream == 0xFF) {
      terminated = true;
      break;
    }
    if (element.Stream >= MTLD3D9Device::kMaxStreams) {
      ERR_ONCE("D3D9: a vertex declaration that reads stream ", (unsigned)element.Stream, " is past MaxStreams (",
               MTLD3D9Device::kMaxStreams, ").");
      return D3DERR_INVALIDCALL;
    }
    if (element.Type == D3DDECLTYPE_UNUSED || !to_dxgi_declaration_format(element.Type) ||
        !declaration_type_mask(element.Type)) {
      // D3DDECLTYPE_UNUSED is only the terminator; an element that carries it is refused with E_FAIL, as D3D9 does
      ERR_ONCE("D3D9: a vertex declaration element of a type this build has no input layout format for: ",
               (uint32_t)element.Type);
      return E_FAIL;
    }
    // every element starts on a DWORD boundary: D3D9 refuses offset 17 to 19 and accepts 16 and 20
    if (element.Offset % 4) {
      ERR_ONCE("D3D9: a vertex declaration element is not DWORD aligned: ", (unsigned)element.Offset);
      return E_FAIL;
    }
    list.push_back(element);
  }
  // An empty declaration (only D3DDECL_END) is valid state: it is what a declaration with no FVF mapping can be, and
  // Wine's device conformance test creates one and expects SetVertexDeclaration/GetFVF to round-trip it.
  if (!terminated) {
    ERR_ONCE("D3D9: a vertex declaration without a D3DDECL_END terminator was refused.");
    return D3DERR_INVALIDCALL;
  }
  if (list.size() > 16) {
    ERR_ONCE("D3D9: a vertex declaration of more than sixteen elements is not placed by this build's shaders.");
    return D3DERR_INVALIDCALL;
  }

  ComPtr<MTLD3D9VertexDeclaration> result;
  result.Attach(new MTLD3D9VertexDeclaration(static_cast<IDirect3DDevice9 *>(this), std::move(list), true));
  *declaration = result.Detach();
  return S_OK;
}

HRESULT
MTLD3D9Device::SetVertexDeclaration(IDirect3DVertexDeclaration9 *declaration) {
  if (!declaration) {
    declaration_ = nullptr;
    declaration_inputs_ = nullptr;
    if (recording_)
      record(StateKey{StateKey::Declaration, 0, 0});
    return S_OK;
  }
  ComPtr<IMTLD3D9VertexDeclaration> ours;
  if (FAILED(declaration->QueryInterface(
          IID_IMTLD3D9VertexDeclaration, reinterpret_cast<void **>(ours.GetAddressOf())
      )))
    return D3DERR_INVALIDCALL;
  // An explicit declaration is the application's object: D3D9 does not take a COM reference here (Wine's device test
  // checks the count is unchanged). The device keeps the pointer and the private interface, and GetVertexDeclaration
  // is what AddRefs it.
  declaration_ = declaration;
  declaration_inputs_ = ours.Get();
  // a declaration and an FVF are exclusive, as D3D9's are: the last one set is the draw's
  fvf_ = 0;
  if (recording_)
    record(StateKey{StateKey::Declaration, 0, 0});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetVertexDeclaration(IDirect3DVertexDeclaration9 **declaration) {
  if (!declaration)
    return D3DERR_INVALIDCALL;
  *declaration = declaration_;
  if (*declaration)
    (*declaration)->AddRef();
  return S_OK;
}

// a program's sampler with no texture set reads opaque black (Wine visual.c unbound_sampler_test), through a view of the
// dimension the program declares
HRESULT
MTLD3D9Device::black_view(D3D11_SRV_DIMENSION dimension, ID3D11ShaderResourceView *&view) {
  const bool cube = dimension == D3D11_SRV_DIMENSION_TEXTURECUBE, volume = dimension == D3D11_SRV_DIMENSION_TEXTURE3D;
  auto &made = black_views_[cube ? 1 : volume ? 2 : 0];
  if (!made) {
    const DWORD black = 0xff000000;
    const D3D11_SUBRESOURCE_DATA texel{&black, sizeof(black), sizeof(black)};
    const D3D11_SUBRESOURCE_DATA faces[] = {texel, texel, texel, texel, texel, texel};
    ComPtr<ID3D11Resource> texture;
    HRESULT hr;
    if (volume) {
      const D3D11_TEXTURE3D_DESC desc{1, 1, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_IMMUTABLE,
                                      D3D11_BIND_SHADER_RESOURCE, 0, 0};
      hr = d3d11_device_->CreateTexture3D(&desc, faces, reinterpret_cast<ID3D11Texture3D **>(texture.GetAddressOf()));
    } else {
      const D3D11_TEXTURE2D_DESC desc{1, 1, 1, cube ? 6u : 1u, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0},
                                      D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0,
                                      cube ? UINT(D3D11_RESOURCE_MISC_TEXTURECUBE) : 0u};
      hr = d3d11_device_->CreateTexture2D(&desc, faces, reinterpret_cast<ID3D11Texture2D **>(texture.GetAddressOf()));
    }
    if (SUCCEEDED(hr))
      hr = d3d11_device_->CreateShaderResourceView(texture.Get(), nullptr, &made);
    if (FAILED(hr))
      return hr;
  }
  view = made.Get();
  return S_OK;
}

HRESULT
MTLD3D9Device::bind_program_textures(UINT first, UINT count, const ShaderBindings &program) {
  const UINT used = program.samplers << first, cubes = program.cubes << first, volumes = program.volumes << first;
  const UINT stage_slots = ((1u << count) - 1) << first;
  // a black view of another dimension than this program's is bound again
  const UINT changed = used & (dirty_textures_ | (black_textures_ & ((black_cubes_ ^ cubes) | (black_volumes_ ^ volumes))));
  // a changed slot the program does not read is emptied, so D3D11 does not keep what the game replaced
  const UINT stale = dirty_textures_ & bound_textures_ & stage_slots & ~changed;
  if (!(changed | stale))
    return S_OK;
  ID3D11ShaderResourceView *views[kTotalTextureStages]{};
  ID3D11SamplerState *samplers[kTotalTextureStages]{};
  UINT black = 0;
  for (UINT mask = changed; mask; mask &= mask - 1) {
    const UINT slot = std::countr_zero(mask);
    auto &state = sampler_states_[slot];
    if (auto *texture = texture_sources_[slot])
      views[slot] = texture->view(state.srgb());
    if (!views[slot]) {
      const auto dimension = cubes & (1u << slot)     ? D3D11_SRV_DIMENSION_TEXTURECUBE
                             : volumes & (1u << slot) ? D3D11_SRV_DIMENSION_TEXTURE3D
                                                      : D3D11_SRV_DIMENSION_TEXTURE2D;
      if (HRESULT hr = black_view(dimension, views[slot]); FAILED(hr))
        return hr;
      black |= 1u << slot;
    }
    samplers[slot] = state.state(d3d11_device_.Get());
    if (!samplers[slot])
      return D3DERR_INVALIDCALL;
  }
  if (first == 0)
    fixed_function_.forget_textures();
  for (UINT mask = changed | stale; mask;) {
    const UINT slot = std::countr_zero(mask);
    const UINT run = std::countr_one(mask >> slot);
    if (first == 0) {
      context_->PSSetShaderResources(slot, run, views + slot);
      context_->PSSetSamplers(slot, run, samplers + slot);
    } else {
      context_->VSSetShaderResources(slot - first, run, views + slot);
      context_->VSSetSamplers(slot - first, run, samplers + slot);
    }
    mask &= ~(((1u << run) - 1) << slot);
  }
  dirty_textures_ &= ~changed;
  bound_textures_ = (bound_textures_ & ~stale) | changed;
  black_textures_ = (black_textures_ & ~(stale | changed)) | black;
  black_cubes_ = (black_cubes_ & ~changed) | (cubes & changed);
  black_volumes_ = (black_volumes_ & ~changed) | (volumes & changed);
  return S_OK;
}

HRESULT
MTLD3D9Device::bind_pixel_program(const PixelProgram &program) {
  const auto &used = program.bindings;
  auto *device = d3d11_device_.Get();
  auto *ctx = context_.Get();
  if (used.buffers) {
    HRESULT hr = S_OK;
    if (used.reads(kFloatSlot))
      hr = pixel_constants_.floats.upload(device, ctx, used.floats);
    if (SUCCEEDED(hr) && used.reads(kIntSlot))
      hr = pixel_constants_.ints.upload(device, ctx, kIntConstants);
    if (SUCCEEDED(hr) && used.reads(kBoolSlot))
      hr = pixel_constants_.bools.upload(device, ctx, kBoolConstants);
    if (SUCCEEDED(hr) && used.reads(kAlphaSlot)) {
      const auto &rs = state_.render();
      const DWORD colour = rs.fog_color();
      const FogCoordinate fog = rs.fog_enabled() ? state_.fog_coordinate(viewport_) : FogCoordinate{};
      const float block[] = {
          float(rs.alpha_ref() & 0xffu), fog.z, fog.w, fog.offset, rs.fog_scale(), rs.fog_end(), rs.fog_density(), 0,
          ((colour >> 16) & 255) / 255.0f, ((colour >> 8) & 255) / 255.0f, (colour & 255) / 255.0f, 0};
      hr = ps_alpha_constants_.update(device, ctx, block, sizeof(block));
    }
    if (FAILED(hr))
      return hr;
    ID3D11Buffer *buffers[] = {
        pixel_constants_.floats.buffer(), pixel_constants_.ints.buffer(), pixel_constants_.bools.buffer(),
        ps_alpha_constants_.buffer()
    };
    ctx->PSSetConstantBuffers(0, std::bit_width(used.buffers), buffers);
  }
  ctx->PSSetShader(program.shader.Get(), nullptr, 0);
  return bind_program_textures(0, kTextureStages, used);
}

HRESULT
MTLD3D9Device::bind_vertex_program(const VertexProgram &program, const float *planes) {
  const auto &used = program.bindings;
  auto *device = d3d11_device_.Get();
  auto *ctx = context_.Get();
  if (used.buffers) {
    HRESULT hr = S_OK;
    if (used.reads(kFloatSlot))
      hr = vertex_constants_.floats.upload(device, ctx, used.floats);
    if (SUCCEEDED(hr) && used.reads(kIntSlot))
      hr = vertex_constants_.ints.upload(device, ctx, kIntConstants);
    if (SUCCEEDED(hr) && used.reads(kBoolSlot))
      hr = vertex_constants_.bools.upload(device, ctx, kBoolConstants);
    if (SUCCEEDED(hr) && used.reads(kClipSlot))
      hr = vs_clip_planes_.update(device, ctx, planes, DeviceState::kClipPlanes * 4 * sizeof(float));
    if (SUCCEEDED(hr) && used.reads(kViewportSlot)) {
      const float viewport[] = {float(viewport_.X), float(viewport_.Y), float(viewport_.Width), float(viewport_.Height)};
      hr = vs_viewport_.update(device, ctx, viewport, sizeof(viewport));
    }
    if (FAILED(hr))
      return hr;
    ID3D11Buffer *buffers[] = {
        vertex_constants_.floats.buffer(), vertex_constants_.ints.buffer(), vertex_constants_.bools.buffer(),
        vs_clip_planes_.buffer(), vs_viewport_.buffer()
    };
    ctx->VSSetConstantBuffers(0, std::bit_width(used.buffers), buffers);
  }
  ctx->IASetInputLayout(program.layout.Get());
  ctx->VSSetShader(program.shader.Get(), nullptr, 0);
  return bind_program_textures(kTextureStages, kVertexTextureStages, used);
}

// the viewport a draw is placed in and the clip rectangle it is cut by, which every draw of D3D9's runs under
void
MTLD3D9Device::bind_viewport_state() {
  // the half pixel D3D9's integer pixel centers need on a rasterizer that samples at half-integer ones, and the
  // depth range's degenerate-range rule (d3d9_common.hpp, to_d3d11_viewport)
  D3D11_VIEWPORT viewport = to_d3d11_viewport(viewport_, viewport_.MinZ, viewport_.MaxZ);
  context_->RSSetViewports(1, &viewport);
  // the viewport clips the draw, narrowed by the scissor rectangle while the scissor test is on (d3d9_device_targets.cpp)
  const RECT rect = clip_rect();
  const D3D11_RECT clip{rect.left, rect.top, rect.right, rect.bottom};
  context_->RSSetScissorRects(1, &clip);
}

// a draw of a game's own shaders: both stages are the game's, and the inputs come from the vertex declaration the draw
// reads. the programs are translated against that declaration the first time a draw uses the pair, and the D3D11
// shaders and layout the translation made are kept by the D3D9 shader objects.
HRESULT
MTLD3D9Device::ensure_fog_passthrough_ps() {
  if (fog_passthrough_ps_)
    return S_OK;
  // Wine visual.c fog_with_shader_test pixel_shader_code: ps_1_1 mov r0, v0
  static const DWORD kPassthrough[] = {
      0xffff0101u, 0x00000001u, 0x800f0000u, 0x90e40000u, 0x0000ffffu,
  };
  return create_pixel_shader(kPassthrough, &fog_passthrough_ps_, false);
}

HRESULT
MTLD3D9Device::ensure_pos_tex_passthrough_vs() {
  if (pos_tex_passthrough_vs_)
    return S_OK;
  // Wine visual.c projected_textures_test vertex_shader: vs_1_1 mov oPos,v0; mov oT0,v1
  static const DWORD kPassthrough[] = {
      0xfffe0101u, 0x0000001fu, 0x80000000u, 0x900f0000u, 0x0000001fu, 0x80000005u, 0x900f0001u,
      0x00000001u, 0xc00f0000u, 0x90e40000u, 0x00000001u, 0xe00f0000u, 0x90e40001u, 0x0000ffffu,
  };
  return create_vertex_shader(kPassthrough, &pos_tex_passthrough_vs_, false);
}

HRESULT
MTLD3D9Device::ensure_declaration_passthrough_vs(IMTLD3D9VertexDeclaration &declaration,
                                                 IDirect3DVertexShader9 **shader) {
  const std::vector<D3DVERTEXELEMENT9> &elements = declaration.elements();
  const auto cached = declaration_passthroughs_.find(declaration.interned_elements());
  if (cached != declaration_passthroughs_.end()) {
    *shader = cached->second.Get();
    (*shader)->AddRef();
    return S_OK;
  }
  // the position and every colour, coordinate and other usage the declaration supplies, as a vs_3_0 the translator
  // writes: each input declares the element's usage at the element's register, the position passes through as
  // SV_Position (a transformed vertex's POSITIONT is already screen-space), and every other element is handed to the
  // pixel stage under the semantic its usage spells. A usage the pixel stage reads none of is still written, at the
  // free slot the translator picks (read_slot's fallback), so the program is one per declaration and not per draw
  std::vector<DWORD> program;
  const auto push = [&program](std::initializer_list<DWORD> tokens) { program.insert(program.end(), tokens); };
  push({0xfffe0300u});
  // the input declarations: one per element, the usage the element carries at the register the element sits at
  for (UINT at = 0; at < elements.size(); at++)
    push({0x0200001fu, 0x80000000u | elements[at].Usage | (elements[at].UsageIndex << 16),
          0x900f0000u | at});
  // the outputs, in the order the elements carry them: the position first, then what the other usages name
  struct Out {
    UINT usage, index, reg; // the o# the mov writes
  };
  std::vector<Out> outputs;
  UINT next_reg = 0;
  for (UINT at = 0; at < elements.size(); at++) {
    const D3DVERTEXELEMENT9 &element = elements[at];
    if (element.Stream == 0xFF)
      break;
    // both positions pass through as the output the rasteriser reads: a POSITIONT the program maps through the
    // viewport (d3d9_shader_translator.cpp), and a POSITION whose fixed-function transform is the identity the
    // default matrices make, so the clip-space value the vertex carries is what the rasteriser takes (Wine
    // visual.c projected_textures_test's D3DFVF_XYZ draws with wide coordinates)
    UINT usage = element.Usage == D3DDECLUSAGE_POSITIONT ? UINT{D3DDECLUSAGE_POSITION} : element.Usage;
    if (std::any_of(outputs.begin(), outputs.end(), [&](const Out &out) {
          return out.usage == usage && out.index == element.UsageIndex;
        }))
      continue; // two elements of one usage (two streams' worth of the same semantic) read at the first
    if (next_reg > 10)
      break; // vs_3_0's output register file is o0..o10
    outputs.push_back({usage, element.UsageIndex, next_reg++});
  }
  for (const Out &out : outputs)
    push({0x0200001fu, 0x80000000u | out.usage | (out.index << 16), 0xe00f0000u | out.reg});
  // the moves: each output reads the element it was named from, whole (the translator completes a partial one)
  UINT at_element = 0;
  for (UINT at = 0; at < elements.size(); at++) {
    const D3DVERTEXELEMENT9 &element = elements[at];
    if (element.Stream == 0xFF)
      break;
    UINT usage = element.Usage == D3DDECLUSAGE_POSITIONT ? UINT{D3DDECLUSAGE_POSITION} : element.Usage;
    auto named = std::find_if(outputs.begin(), outputs.end(), [&](const Out &out) {
      return out.usage == usage && out.index == element.UsageIndex;
    });
    if (named == outputs.end())
      continue;
    push({0x02000001u, 0xe00f0000u | named->reg, 0x90e40000u | at});
    (void)at_element;
  }
  push({0x0000ffffu});

  ComPtr<IDirect3DVertexShader9> made;
  HRESULT hr = create_vertex_shader(program.data(), &made, false);
  if (FAILED(hr)) {
    ERR_ONCE("D3D9: the passthrough a declaration-driven draw needs could not be made: its translator refused it.");
    return hr;
  }
  auto [entry, inserted] = declaration_passthroughs_.try_emplace(declaration.interned_elements(), std::move(made));
  *shader = entry->second.Get();
  (*shader)->AddRef();
  return S_OK;
}

HRESULT
MTLD3D9Device::prepare_shader_draw() {
  IMTLD3D9VertexDeclaration *declaration = declaration_inputs_;
  ComPtr<MTLD3D9VertexDeclaration> fvf_declaration;
  if (!declaration) {
    std::vector<D3DVERTEXELEMENT9> elements;
    if (!elements_from_fvf(fvf_, elements)) {
      ERR_ONCE("D3D9: a draw with a game's shader needs the vertex declaration it reads, or an FVF this build places.");
      return D3DERR_INVALIDCALL;
    }
    fvf_declaration.Attach(new MTLD3D9VertexDeclaration(this, std::move(elements), false));
    declaration = fvf_declaration.Get();
  }

  const PixelProgram *pixel = nullptr;
  ComPtr<IMTLD3D9PixelShader> queried_pixel;
  auto select_pixel = [&](IDirect3DPixelShader9 *shader, const FogState &fog, UINT texcoord_slot) -> HRESULT {
    auto *impl = shader == pixel_shader_ ? bound_pixel_.ptr() : nullptr;
    if (!impl) {
      if (FAILED(shader->QueryInterface(IID_IMTLD3D9PixelShader, reinterpret_cast<void **>(queried_pixel.GetAddressOf()))))
        return D3DERR_INVALIDCALL;
      impl = queried_pixel.Get();
    }
    const auto &rs = state_.render();
    PixelVariant variant;
    if (rs.alpha_test_enabled() && rs.alpha_func() != D3DCMP_ALWAYS)
      variant.alpha = {true, rs.alpha_func()};
    // a ps_3_0 program does its own fog (wined3d's ps_compile_args turns the fixed one off for it)
    if (impl->major() < 3)
      variant.fog = fog;
    variant.texcoord_slot = texcoord_slot;
    variant.flat = rs.flat_shaded();
    variant.srgb = shader == pixel_shader_ && srgb_in_shader_;
    if (impl->major() == 1) {
      auto &[project, bump] = variant.stages.emplace();
      project = resolve_tex_project(texture_stages_[0].texture_transform_flags(),
                                    declaration_texcoord_width(declaration->elements()), vertex_shader_ != nullptr);
      bump = resolve_bump_env(texture_stages_);
      // ps_1.x has no sampler declarations. a shader can draw with different texture types on the same stage.
      for (UINT stage = 0; stage < kTextureStages; ++stage) {
        const auto *texture = texture_sources_[stage];
        if (!texture)
          continue;
        const auto dimension = texture->dimension();
        if (dimension == D3DRTYPE_CUBETEXTURE)
          project.cube |= 1u << stage;
        else if (dimension == D3DRTYPE_VOLUMETEXTURE)
          project.volume |= 1u << stage;
        const auto format = texture->d3d9_format();
        if (format == D3DFMT_V8U8 || format == D3DFMT_V16U16)
          project.force_alpha_one |= 1u << stage;
      }
    }
    variant.shadow = depth_textures_ & kPixelTextures;
    return impl->compiled(d3d11_device_.Get(), std::move(variant), pixel);
  };

  // When no VS is bound, FF handles common FVFs; declarations FF cannot express (FLOAT3/4 texcoords for projected
  // textures) use a position+texcoord passthrough VS instead (Wine visual.c projected_textures_test).
  ComPtr<IDirect3DVertexShader9> passthrough_hold;
  IDirect3DVertexShader9 *effective_vs = vertex_shader_;
  if (!vertex_shader_) {
    if (!pixel_shader_) {
      ERR_ONCE("D3D9: a programmable draw needs a vertex or pixel shader.");
      return D3DERR_INVALIDCALL;
    }
    // a declaration whose texture coordinate is three or four components wide carries the q a projected transform
    // divides by; the fixed-function vertex shaders read a two-component coordinate, so a projected draw of such a
    // declaration takes the position-and-texcoord passthrough the game's own shaders use (Wine visual.c
    // projected_textures_test draws D3DTTFF_COUNT3/COUNT4 | PROJECTED through decl3's FLOAT4 texcoord)
    const DWORD candidate_fvf = fixed_function_fvf();
    const UINT encoded_width = (candidate_fvf >> 16) & 3u;
    const UINT coordinate_width = encoded_width == 3 ? 1u : encoded_width + 2u;
    const DWORD transform_flags = texture_stages_[0].texture_transform_flags();
    const bool needs_wide_coordinate =
        coordinate_width >= 3 &&
        ((transform_flags & D3DTTFF_PROJECTED) != 0 || (transform_flags & 0xFu) >= D3DTTFF_COUNT3);
    if (!needs_wide_coordinate && FixedFunctionPipeline::supports(candidate_fvf)) {
      HRESULT hr = prepare_fixed_function_draw();
      if (FAILED(hr))
        return hr;
      hr = select_pixel(pixel_shader_, fixed_function_fog(candidate_fvf), fixed_function_.texcoord_slot());
      return FAILED(hr) ? hr : bind_pixel_program(*pixel);
    }
    // the declaration's own shapes decide the passthrough: its dcls match the elements it carries, so a declaration
    // whose first element is a POSITIONT (a transformed monster declaration) or whose elements sit at their own
    // offsets draws the same way a game's shaders would read it (Wine pretransformed_varying_test, projected test)
    HRESULT hr = ensure_declaration_passthrough_vs(*declaration, &passthrough_hold);
    if (FAILED(hr))
      return hr;
    effective_vs = passthrough_hold.Get();
  }

  auto *vertex = bound_vertex_.ptr();
  ComPtr<IMTLD3D9VertexShader> queried_vertex;
  if (!vertex) {
    if (FAILED(effective_vs->QueryInterface(
            IID_IMTLD3D9VertexShader, reinterpret_cast<void **>(queried_vertex.GetAddressOf())
        )))
      return D3DERR_INVALIDCALL;
    vertex = queried_vertex.Get();
  }

  ID3D11PixelShader *fixed_pixel = nullptr;
  // COLOR0 is interpolator 1, where oD0 is written, and the coordinate is where the fixed-function vertex puts it. the
  // shaders with the coordinate at 2 read no COLOR1, so an oD1 goes after it
  static const PixelInputs kColour({{"COLOR", 0, 1}});
  static const PixelInputs kTextured[] = {
      PixelInputs({{"COLOR", 0, 1}, {"TEXCOORD", 0, 2}, {"COLOR", 1, 3}}),
      PixelInputs({{"COLOR", 0, 1}, {"COLOR", 1, 2}, {"TEXCOORD", 0, 3}})
  };
  const PixelInputs *pixel_inputs = &kColour;
  const FogState fog = resolve_fog_state(
      state_.render().fog_enabled(), state_.render().fog_table_mode(), vertex->writes_fog(), vertex->major()
  );
  if (pixel_shader_) {
    if (HRESULT hr = select_pixel(pixel_shader_, fog, 3); FAILED(hr))
      return hr;
  } else {
    // mixed: a game's vertex shader, the fixed-function pixel shader.
    // fog and the alpha test are the extended colour shader's (Microsoft Learn, D3DRS_ALPHATESTENABLE / FOG*)
    const bool alpha = state_.render().alpha_test_enabled() && state_.render().alpha_func() != D3DCMP_ALWAYS;
    const DWORD mixed_fvf = fixed_function_fvf();
    const bool mixed_textured = FixedFunctionPipeline::textured(mixed_fvf) &&
                                (texture_sources_[0] || !texture_stages_[0].skipped_without_texture());
    if (mixed_textured) {
      // the draw samples a fixed-function texture stage, which the colour-only shader below ignores: the pipeline
      // assembles that stage (its operations, matrix, D3DTTFF flags, samplers, fog and alpha state) and binds its own
      // pixel shader, and the game's vertex shader is bound over the vertex stage it set. D3D11 links the two stages by
      // semantic, so the coordinate's slot is only what this output signature names.
      HRESULT hr = prepare_fixed_function_draw();
      if (FAILED(hr))
        return hr;
      pixel_inputs = &kTextured[fixed_function_.texcoord_slot() == 3];
    } else if (fog.source == FogSource::FogCoord) {
      // oFog is the blend factor; the FF colour shader only knows fog by the pixel's position, so a passthrough
      // pixel program carries the fog epilogue instead (Wine fog_with_shader_test foggy vs + no ps)
      HRESULT hr = ensure_fog_passthrough_ps();
      if (FAILED(hr))
        return hr;
      if (HRESULT selected = select_pixel(fog_passthrough_ps_.Get(), fog, 3); FAILED(selected))
        return selected;
    } else {
      // Table / Full via the extended colour shader. Full uses start=end=0 linear (factor → 0).
      const bool full_fog = fog.source == FogSource::Full;
      const bool fog_ff = fog.enabled();
      if (HRESULT hr = fixed_function_.colour_pixel_shader(
              d3d11_device_.Get(), state_.render().flat_shaded(), alpha || fog_ff, fixed_pixel); FAILED(hr))
        return hr;
      if (alpha || fog_ff) {
        FixedFunctionDraw extras{};
        extras.fog_enabled = fog_ff;
        if (full_fog) {
          extras.fog_start = 0.0f;
          extras.fog_end = 0.0f;
          extras.fog_density = 1.0f;
          extras.fog_table_mode = D3DFOG_LINEAR;
        } else {
          extras.fog_start = state_.render().fog_start();
          extras.fog_end = state_.render().fog_end();
          extras.fog_density = state_.render().fog_density();
          extras.fog_table_mode = fog.mode;
          if (fog_ff)
            extras.fog_coordinate = state_.fog_coordinate(viewport_);
        }
        const DWORD fog_color = state_.render().fog_color();
        extras.fog_color[0] = ((fog_color >> 16) & 0xFF) / 255.0f;
        extras.fog_color[1] = ((fog_color >> 8) & 0xFF) / 255.0f;
        extras.fog_color[2] = (fog_color & 0xFF) / 255.0f;
        extras.fog_color[3] = ((fog_color >> 24) & 0xFF) / 255.0f;
        extras.alpha_test = alpha;
        extras.alpha_func = state_.render().alpha_func();
        extras.alpha_ref = state_.render().alpha_ref() & 0xffu;
        HRESULT hr = fixed_function_.bind_stage_constants(d3d11_device_.Get(), context_.Get(), extras);
        if (FAILED(hr))
          return hr;
      }
    }
  }
  // the user clip planes D3DRS_CLIPPLANEENABLE names, which a vertex shader's draw takes in clip space
  float clip_planes[DeviceState::kClipPlanes * 4];
  const bool clipped = state_.clip_space_planes(false, clip_planes);
  VertexVariant variant{declaration->interned_elements(), pixel ? pixel->inputs : *pixel_inputs, {}, clipped};
  // only declared per-instance streams affect the layout. changing the draw count must reuse it.
  const auto &layout = declaration->layout();
  for (const auto &element : layout) {
    const UINT setting = stream_freq_[element.InputSlot];
    if (setting & D3DSTREAMSOURCE_INSTANCEDATA)
      variant.instanced_streams[element.InputSlot] = setting;
  }
  const VertexProgram *program;
  HRESULT hr = vertex->compiled(d3d11_device_.Get(), variant, declaration->inputs(), layout, program);
  if (FAILED(hr))
    return hr;
  if (HRESULT bound = bind_vertex_program(*program, clip_planes); FAILED(bound))
    return bound;
  if (pixel)
    return bind_pixel_program(*pixel);
  if (fixed_pixel)
    context_->PSSetShader(fixed_pixel, nullptr, 0);
  return S_OK;
}

} // namespace mullion::d3d9
