// the draw a game's own shaders make: the vertex declaration it reads its vertices through, the translated programs
// (d3d9_shader_translator.cpp), and the constant buffers its float, integer and boolean tables are uploaded to. the
// geometry, the render states and the targets the draw reads are d3d9_device_draw.cpp's and d3d9_device_targets.cpp's.
#include "d3d9_device.hpp"
#include <bit>
#include <cmath>
#include <limits>
#include <numbers>
#include <vector>

namespace mullion::d3d9 {

namespace {

template <typename Stages>
BumpEnvState resolve_bump_env(const Stages &stages) {
  BumpEnvState bump;
  for (UINT stage = 0; stage < BumpEnvState::kStages; stage++)
    stages[stage].bump_env(bump.matrix[stage], bump.lscale[stage], bump.loffset[stage]);
  return bump;
}

// the signed formats whose other two channels read as one (Wine visual.c test_signed_formats)
bool
two_channels(D3DFORMAT format) {
  return format == D3DFMT_V8U8 || format == D3DFMT_V16U16;
}

void
write_colour(ShaderConstants &constants, UINT index, D3DCOLOR colour) {
  const float value[] = {((colour >> 16) & 255) / 255.0f, ((colour >> 8) & 255) / 255.0f, (colour & 255) / 255.0f,
                         ((colour >> 24) & 255) / 255.0f};
  constants.floats.write(index, value, 1);
}

// a matrix by its columns, as the fixed function's programs read one
void
write_matrix(ShaderConstants &constants, UINT index, const D3DMATRIX &matrix, UINT columns) {
  float value[16];
  for (UINT column = 0; column < columns; column++)
    for (UINT row = 0; row < 4; row++)
      value[column * 4 + row] = matrix.m[row][column];
  constants.floats.write(index, value, columns);
}

D3DVECTOR
direction_through(const D3DVECTOR &v, const D3DMATRIX &m) {
  return {v.x * m.m[0][0] + v.y * m.m[1][0] + v.z * m.m[2][0], v.x * m.m[0][1] + v.y * m.m[1][1] + v.z * m.m[2][1],
          v.x * m.m[0][2] + v.y * m.m[1][2] + v.z * m.m[2][2]};
}

// a light as its registers hold it, in eye space
void
write_light(ShaderConstants &constants, UINT at, const D3DLIGHT9 &light, const D3DMATRIX &view) {
  using R = FixedVertexRegister;
  float value[R::kLightRegisters][4] = {};
  const D3DVECTOR position = direction_through(light.Position, view);
  value[R::kLightPosition][0] = position.x + view.m[3][0];
  value[R::kLightPosition][1] = position.y + view.m[3][1];
  value[R::kLightPosition][2] = position.z + view.m[3][2];
  value[R::kLightPosition][3] = light.Range;
  const D3DVECTOR direction = direction_through(light.Direction, view);
  const float length = std::hypot(direction.x, direction.y, direction.z);
  if (length > 0.0f) {
    value[R::kLightDirection][0] = -direction.x / length;
    value[R::kLightDirection][1] = -direction.y / length;
    value[R::kLightDirection][2] = -direction.z / length;
  }
  value[R::kLightAttenuation][0] = light.Attenuation0;
  value[R::kLightAttenuation][1] = light.Attenuation1;
  value[R::kLightAttenuation][2] = light.Attenuation2;
  // a direction inside Theta is lit whole and one outside Phi not at all
  const float outer = std::cos(light.Phi * 0.5f), range = std::cos(light.Theta * 0.5f) - outer;
  value[R::kLightCone][0] = outer;
  value[R::kLightCone][1] = range > 0.0f ? 1.0f / range : std::numeric_limits<float>::max();
  value[R::kLightCone][2] = light.Falloff;
  memcpy(value[R::kLightDiffuse], &light.Diffuse, sizeof(value[0]));
  memcpy(value[R::kLightAmbient], &light.Ambient, sizeof(value[0]));
  memcpy(value[R::kLightSpecular], &light.Specular, sizeof(value[0]));
  constants.floats.write(R::kLights + at * R::kLightRegisters, value[0], R::kLightRegisters);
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

HRESULT
MTLD3D9Device::white_view(ID3D11ShaderResourceView *&view) {
  if (!white_view_) {
    const DWORD white = 0xffffffff;
    const D3D11_SUBRESOURCE_DATA data{&white, sizeof(white), 0};
    const D3D11_TEXTURE2D_DESC desc{1, 1, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0},
                                    D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> texture;
    if (HRESULT hr = d3d11_device_->CreateTexture2D(&desc, &data, &texture); FAILED(hr))
      return hr;
    if (HRESULT hr = d3d11_device_->CreateShaderResourceView(texture.Get(), nullptr, &white_view_); FAILED(hr))
      return hr;
  }
  view = white_view_.Get();
  return S_OK;
}

HRESULT
MTLD3D9Device::bind_program_textures(UINT first, UINT count, UINT used) {
  const UINT stage_slots = ((1u << count) - 1) << first;
  const UINT changed = dirty_textures_ & (used << first);
  // a changed slot the program does not read is emptied, so D3D11 does not keep what the game replaced
  const UINT stale = dirty_textures_ & bound_textures_ & stage_slots & ~changed;
  if (!(changed | stale))
    return S_OK;
  ID3D11ShaderResourceView *views[kTotalTextureStages]{};
  ID3D11SamplerState *samplers[kTotalTextureStages]{};
  for (UINT mask = changed; mask; mask &= mask - 1) {
    const UINT slot = std::countr_zero(mask);
    auto &state = sampler_states_[slot];
    if (auto *texture = texture_sources_[slot])
      views[slot] = texture->view(state.srgb());
    if (!views[slot]) {
      if (HRESULT hr = white_view(views[slot]); FAILED(hr))
        return hr;
    }
    samplers[slot] = state.state(d3d11_device_.Get());
    if (!samplers[slot])
      return D3DERR_INVALIDCALL;
  }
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
  return S_OK;
}

HRESULT
MTLD3D9Device::bind_pixel_program(const PixelProgram &program, ShaderConstants &constants) {
  const auto &used = program.bindings;
  auto *device = d3d11_device_.Get();
  auto *ctx = context_.Get();
  if (used.buffers) {
    HRESULT hr = S_OK;
    if (used.reads(kFloatSlot))
      hr = constants.floats.upload(device, ctx, used.floats);
    if (SUCCEEDED(hr) && used.reads(kIntSlot))
      hr = constants.ints.upload(device, ctx, kIntConstants);
    if (SUCCEEDED(hr) && used.reads(kBoolSlot))
      hr = constants.bools.upload(device, ctx, kBoolConstants);
    if (SUCCEEDED(hr) && used.reads(kAlphaSlot)) {
      const auto &rs = state_.render();
      const DWORD colour = rs.fog_color();
      const FogCoordinate fog = rs.fog_enabled() ? state_.fog_coordinate() : FogCoordinate{};
      const float block[] = {
          float(rs.alpha_ref() & 0xffu), fog.z, fog.w, fog.offset, rs.fog_scale(), rs.fog_end(), rs.fog_density(), 0,
          ((colour >> 16) & 255) / 255.0f, ((colour >> 8) & 255) / 255.0f, (colour & 255) / 255.0f, 0};
      hr = ps_alpha_constants_.update(device, ctx, block, sizeof(block));
    }
    if (FAILED(hr))
      return hr;
    ID3D11Buffer *buffers[] = {
        constants.floats.buffer(), constants.ints.buffer(), constants.bools.buffer(),
        ps_alpha_constants_.buffer()
    };
    ctx->PSSetConstantBuffers(0, std::bit_width(used.buffers), buffers);
  }
  ctx->PSSetShader(program.shader.Get(), nullptr, 0);
  return bind_program_textures(0, kTextureStages, used.samplers);
}

HRESULT
MTLD3D9Device::bind_vertex_program(const VertexProgram &program, ShaderConstants &constants, const float *planes) {
  const auto &used = program.bindings;
  auto *device = d3d11_device_.Get();
  auto *ctx = context_.Get();
  if (used.buffers) {
    HRESULT hr = S_OK;
    if (used.reads(kFloatSlot))
      hr = constants.floats.upload(device, ctx, used.floats);
    if (SUCCEEDED(hr) && used.reads(kIntSlot))
      hr = constants.ints.upload(device, ctx, kIntConstants);
    if (SUCCEEDED(hr) && used.reads(kBoolSlot))
      hr = constants.bools.upload(device, ctx, kBoolConstants);
    if (SUCCEEDED(hr) && used.reads(kClipSlot))
      hr = vs_clip_planes_.update(device, ctx, planes, DeviceState::kClipPlanes * 4 * sizeof(float));
    if (SUCCEEDED(hr) && used.reads(kViewportSlot)) {
      const float viewport[] = {float(viewport_.X), float(viewport_.Y), float(viewport_.Width), float(viewport_.Height)};
      hr = vs_viewport_.update(device, ctx, viewport, sizeof(viewport));
    }
    if (FAILED(hr))
      return hr;
    ID3D11Buffer *buffers[] = {
        constants.floats.buffer(), constants.ints.buffer(), constants.bools.buffer(),
        vs_clip_planes_.buffer(), vs_viewport_.buffer()
    };
    ctx->VSSetConstantBuffers(0, std::bit_width(used.buffers), buffers);
  }
  ctx->IASetInputLayout(program.layout.Get());
  ctx->VSSetShader(program.shader.Get(), nullptr, 0);
  return bind_program_textures(kTextureStages, kVertexTextureStages, used.samplers);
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

UINT
MTLD3D9Device::blend_weights(const FixedInputs &inputs) const {
  const DWORD mode = state_.render().vertex_blend();
  return mode >= D3DVBF_1WEIGHTS && mode <= D3DVBF_3WEIGHTS ? std::min<UINT>(mode, inputs.weights) : 0;
}

MTLD3D9PixelShader *
MTLD3D9Device::fixed_pixel_shader(UINT &sampled) {
  using R = FixedPixelRegister;
  auto &constants = fixed_pixel_constants_;
  FixedPixelKey key;
  sampled = 0;
  key.specular = state_.render().specular_enabled();
  write_colour(constants, R::kFactor, state_.render().texture_factor());
  for (UINT at = 0; at < kFixedStages; at++) {
    const TextureStageState9 &state = texture_stages_[at];
    const DWORD op = state.colour_op();
    const UINT colour_read = texture_op_arguments(op);
    const auto *texture = texture_sources_[at];
    // a stage whose first argument is a texture it has not ends the stages (Microsoft Learn, "Texture Blending")
    if (op == D3DTOP_DISABLE || (!texture && (colour_read & 2) && state.skipped_without_texture()))
      break;
    auto &stage = key.stages[at];
    stage.colour_op = op;
    // a dot product writes the alpha as well
    stage.alpha_op = op == D3DTOP_DOTPRODUCT3 ? D3DTOP_DISABLE : state.alpha_op();
    const UINT alpha_read = texture_op_arguments(stage.alpha_op);
    const DWORD colour_args[] = {state.colour_arg0(), state.colour_arg1(), state.colour_arg2()};
    const DWORD alpha_args[] = {state.alpha_arg0(), state.alpha_arg1(), state.alpha_arg2()};
    const auto samples = [](DWORD operation) {
      return operation == D3DTOP_BLENDTEXTUREALPHA || operation == D3DTOP_BLENDTEXTUREALPHAPM ||
             operation == D3DTOP_BUMPENVMAP || operation == D3DTOP_BUMPENVMAPLUMINANCE;
    };
    bool textured = samples(op) || samples(stage.alpha_op);
    for (UINT arg = 0; arg < 3; arg++) {
      if (colour_read & (1u << arg)) {
        stage.colour_args[arg] = colour_args[arg];
        textured |= (colour_args[arg] & D3DTA_SELECTMASK) == D3DTA_TEXTURE;
      }
      if (alpha_read & (1u << arg)) {
        stage.alpha_args[arg] = alpha_args[arg];
        textured |= (alpha_args[arg] & D3DTA_SELECTMASK) == D3DTA_TEXTURE;
      }
    }
    stage.to_temp = (state.result_arg() & D3DTA_SELECTMASK) == D3DTA_TEMP;
    if (textured) {
      const auto dimension = texture ? texture->dimension() : D3DRTYPE_TEXTURE;
      stage.texture = dimension == D3DRTYPE_CUBETEXTURE     ? FixedPixelKey::Texture::Cube
                      : dimension == D3DRTYPE_VOLUMETEXTURE ? FixedPixelKey::Texture::Volume
                                                            : FixedPixelKey::Texture::Flat;
      stage.projected = state.texture_transform_flags() & D3DTTFF_PROJECTED;
      stage.two_channels = texture && two_channels(texture->d3d9_format());
      sampled |= 1u << at;
    }
    write_colour(constants, R::kStage + at, state.constant_value());
    if (op == D3DTOP_BUMPENVMAP || op == D3DTOP_BUMPENVMAPLUMINANCE) {
      float matrix[4], luminance[4] = {};
      state.bump_env(matrix, luminance[0], luminance[1]);
      constants.floats.write(R::kBump + at, matrix, 1);
      constants.floats.write(R::kLuminance + at, luminance, 1);
    }
  }
  auto &shader = fixed_pixel_shaders_[key];
  if (!shader)
    shader.Attach(new MTLD3D9PixelShader(this, {fixed_pixel_program(key), true, 2, 0}, false));
  return shader.Get();
}

MTLD3D9VertexShader *
MTLD3D9Device::fixed_vertex_shader(const FixedInputs &inputs, UINT stages, bool &fogged) {
  using R = FixedVertexRegister;
  using Generated = FixedVertexKey::Generated;
  using Fog = FixedVertexKey::Fog;
  const auto &rs = state_.render();
  auto &constants = fixed_vertex_constants_;
  FixedVertexKey key;
  key.screen = inputs.position == FixedInputs::Position::Screen;
  key.diffuse = inputs.diffuse;
  key.specular = inputs.specular;
  // a vertex in screen space is lit and transformed already
  const bool lit = !key.screen && rs.lighting_enabled();
  key.lighting.enabled = lit;

  const bool divides = !pixel_shader_ || bound_pixel_.ptr()->major() == 1;
  bool normal_read = lit, eye_read = lit;
  for (UINT mask = stages; mask; mask &= mask - 1) {
    const UINT at = std::countr_zero(mask);
    const DWORD index = texture_stages_[at].texcoord_index(), flags = texture_stages_[at].texture_transform_flags();
    const UINT set = index & 0xffff;
    auto &coordinate = key.coordinates[at];
    switch (key.screen ? D3DTSS_TCI_PASSTHRU : index & 0xffff0000u) {
    case D3DTSS_TCI_CAMERASPACENORMAL:
      coordinate.source = Generated::Normal;
      break;
    case D3DTSS_TCI_CAMERASPACEPOSITION:
      coordinate.source = Generated::Position;
      break;
    case D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR:
      coordinate.source = Generated::Reflection;
      break;
    case D3DTSS_TCI_SPHEREMAP:
      coordinate.source = Generated::SphereMap;
      break;
    default:
      if (set >= kFixedStages || !inputs.coordinates[set])
        continue;
      coordinate = {.source = Generated::Attribute, .set = uint8_t(set), .width = inputs.coordinates[set]};
      break;
    }
    const DWORD count = flags & ~DWORD(D3DTTFF_PROJECTED);
    const bool counted = count >= D3DTTFF_COUNT2 && count <= D3DTTFF_COUNT4;
    if (key.screen) {
      // no matrix applies. a stage that divides does so by the component the flags name or the vertex's last one, and a
      // ps_2_0 program reads the coordinate as the vertex has it (Wine visual.c test_texture_transform_flags)
      const UINT divisor = counted ? count : coordinate.width;
      if ((flags & D3DTTFF_PROJECTED) && divides && divisor <= coordinate.width) {
        coordinate.projected = true;
        coordinate.count = divisor;
      }
      continue;
    }
    normal_read |= coordinate.source != Generated::Attribute && coordinate.source != Generated::Position;
    eye_read |= coordinate.source != Generated::Attribute;
    coordinate.projected = flags & D3DTTFF_PROJECTED;
    if (counted) {
      coordinate.count = count;
      write_matrix(constants, R::kTexture + at * 4, state_.texture_transform(at), count);
    }
  }

  if (rs.fog_enabled() && rs.fog_table_mode() == D3DFOG_NONE) {
    const DWORD mode = key.screen ? DWORD(D3DFOG_NONE) : rs.fog_vertex_mode();
    if (mode != D3DFOG_NONE) {
      key.fog = mode == D3DFOG_LINEAR ? Fog::Linear : mode == D3DFOG_EXP ? Fog::Exp : Fog::Exp2;
      key.range_fog = rs.range_fog();
      eye_read = true;
      // 2 to the power of the distance is what the program has, and the square takes the scale's as well
      const float density = rs.fog_density();
      float fog[4] = {mode == D3DFOG_EXP ? density * std::numbers::log2e_v<float>
                                         : density * std::sqrt(std::numbers::log2e_v<float>)};
      if (mode == D3DFOG_LINEAR) {
        // a range of nothing fogs everything (Wine visual.c fog_special_test)
        const bool empty = rs.fog_start() == rs.fog_end();
        fog[0] = empty ? 0.0f : -rs.fog_scale();
        fog[1] = empty ? 0.0f : rs.fog_end() * rs.fog_scale();
      }
      constants.floats.write(R::kFog, fog, 1);
    } else if (inputs.specular && !lit) {
      // the vertex brings its factor in its specular alpha (Microsoft Learn, "Vertex Fog"; Wine visual.c test_fog)
      key.fog = Fog::SpecularAlpha;
    }
  }
  fogged = key.fog != Fog::None;

  if (!key.screen) {
    key.normal = inputs.normal && normal_read;
    key.normalize = key.normal && rs.normalize_normals();
    if (rs.vertex_blend() == D3DVBF_TWEENING) {
      key.tween = inputs.second_position;
      key.tween_normal = key.normal && inputs.second_normal;
    }
    // vertices that bring a second position or normal are tweened themselves, and others by their world matrices
    const bool tween = inputs.second_position || inputs.second_normal;
    if (key.tween || key.tween_normal) {
      const float factor[4] = {rs.tween_factor()};
      constants.floats.write(R::kTween, factor, 1);
    }
    key.weights = blend_weights(inputs);
    for (UINT at = 0; key.weights && at <= key.weights; at++) {
      const UINT base = at ? R::kBlend + (at - 1) * R::kBlendRegisters : R::kWorldView;
      const D3DMATRIX world_view = multiplied(state_.world_matrix(at), state_.view());
      write_matrix(constants, base, world_view, 4);
      if (key.normal)
        write_matrix(constants, base + 4, normal_transform(world_view), 3);
    }
    if (key.weights) {
      write_matrix(constants, R::kProjection, state_.projection(), 4);
    } else {
      write_matrix(constants, R::kWorldViewProjection, state_.world_view_projection(tween), 4);
      if (eye_read)
        write_matrix(constants, R::kWorldView, state_.world_view(tween), 4);
      if (key.normal)
        write_matrix(constants, R::kNormal, state_.eye_normal(tween), 3);
    }
  }

  if (lit) {
    auto &lighting = key.lighting;
    const auto source = [&](DWORD chosen) -> uint8_t {
      const bool supplied = chosen == D3DMCS_COLOR1 ? inputs.diffuse : chosen == D3DMCS_COLOR2 && inputs.specular;
      return rs.colour_vertex() && supplied ? chosen : D3DMCS_MATERIAL;
    };
    lighting.specular = rs.specular_enabled();
    lighting.local_viewer = lighting.specular && rs.local_viewer();
    lighting.diffuse_source = source(rs.diffuse_source());
    lighting.ambient_source = source(rs.ambient_source());
    lighting.emissive_source = source(rs.emissive_source());
    lighting.specular_source = source(rs.specular_source());
    const auto &material = state_.lights().material();
    const float power[4] = {material.Power};
    write_colour(constants, R::kAmbient, rs.ambient());
    constants.floats.write(R::kMaterialDiffuse, &material.Diffuse.r, 1);
    constants.floats.write(R::kMaterialAmbient, &material.Ambient.r, 1);
    constants.floats.write(R::kMaterialEmissive, &material.Emissive.r, 1);
    constants.floats.write(R::kMaterialSpecular, &material.Specular.r, 1);
    constants.floats.write(R::kPower, power, 1);
    UINT at = 0;
    for (const D3DLIGHT9 *light : state_.lights().active()) {
      lighting.lights[at] = light->Type;
      write_light(constants, at++, *light, state_.view());
    }
  }

  auto &shader = fixed_vertex_shaders_[key];
  if (!shader)
    shader.Attach(new MTLD3D9VertexShader(this, {fixed_vertex_program(key), false, 2, 0}, false));
  return shader.Get();
}

// a draw runs a vertex and a pixel program, and a stage the game set none for runs the fixed function's. the programs
// are translated against the declaration the first time a draw uses the pair, and the D3D11 shaders and layout the
// translation made are kept by the D3D9 shader objects
HRESULT
MTLD3D9Device::prepare_shader_draw() {
  auto *declaration = draw_declaration();
  if (!declaration) {
    ERR_ONCE("D3D9: a draw needs a vertex declaration or an FVF.");
    return D3DERR_INVALIDCALL;
  }
  const FixedInputs &inputs = declaration->fixed_inputs();
  const auto &rs = state_.render();
  using Position = FixedInputs::Position;

  UINT stages = (1u << kFixedStages) - 1;
  IMTLD3D9PixelShader *pixel = bound_pixel_.ptr();
  if (!pixel_shader_)
    pixel = fixed_pixel_shader(stages);

  IMTLD3D9VertexShader *vertex = bound_vertex_.ptr();
  ComPtr<IDirect3DVertexShader9> passthrough;
  bool transforms = false;
  bool fogged = false;
  if (!vertex_shader_) {
    if (inputs.position == Position::None) {
      ERR_ONCE("D3D9: a draw without a vertex shader needs a position.");
      return D3DERR_INVALIDCALL;
    }
    transforms = inputs.position == Position::Object;
    if (pixel_shader_ && pixel->major() == 3 && !transforms) {
      // a ps_3_0 reads any usage a vertex in screen space carries (Wine visual.c pretransformed_varying_test)
      if (HRESULT hr = ensure_declaration_passthrough_vs(*declaration, &passthrough); FAILED(hr))
        return hr;
      vertex = static_cast<MTLD3D9VertexShader *>(passthrough.Get());
    } else {
      vertex = fixed_vertex_shader(inputs, stages, fogged);
    }
  }

  PixelVariant variant;
  if (rs.alpha_test_enabled() && rs.alpha_func() != D3DCMP_ALWAYS)
    variant.alpha = {true, rs.alpha_func()};
  // a ps_3_0 program does its own fog (wined3d's ps_compile_args turns the fixed one off for it)
  if (rs.fog_enabled() && pixel->major() < 3) {
    if (rs.fog_table_mode() != D3DFOG_NONE)
      variant.fog = {FogSource::Table, rs.fog_table_mode()};
    else if (vertex_shader_)
      variant.fog = {vertex->vertex_fog()};
    else if (fogged)
      variant.fog = {FogSource::FogCoord};
  }
  variant.flat = rs.flat_shaded();
  variant.srgb = srgb_in_shader_;
  if (pixel->major() == 1) {
    auto &[project, bump] = variant.stages.emplace();
    bump = resolve_bump_env(texture_stages_);
    // ps_1.x has no sampler declarations. a shader can draw with different texture types on the same stage.
    for (UINT stage = 0; stage < kTextureStages; ++stage) {
      if (stage < kFixedStages && (texture_stages_[stage].texture_transform_flags() & D3DTTFF_PROJECTED))
        project.projected |= 1u << stage;
      const auto *texture = texture_sources_[stage];
      if (!texture)
        continue;
      const auto dimension = texture->dimension();
      if (dimension == D3DRTYPE_CUBETEXTURE)
        project.cube |= 1u << stage;
      else if (dimension == D3DRTYPE_VOLUMETEXTURE)
        project.volume |= 1u << stage;
      if (two_channels(texture->d3d9_format()))
        project.force_alpha_one |= 1u << stage;
    }
  } else if (pixel_shader_) {
    variant.shadow = depth_textures_ & kPixelTextures;
  }
  const PixelProgram *pixel_program;
  if (HRESULT hr = pixel->compiled(d3d11_device_.Get(), std::move(variant), pixel_program); FAILED(hr))
    return hr;

  // the user clip planes D3DRS_CLIPPLANEENABLE names, which a vertex shader's draw takes in clip space and the fixed
  // function's in world space. a vertex in screen space is not clipped
  float clip_planes[DeviceState::kClipPlanes * 4];
  const bool clipped = (vertex_shader_ || transforms) && state_.clip_space_planes(transforms, clip_planes);
  VertexVariant vertex_variant{declaration->interned_elements(), pixel_program->inputs, {}, clipped};
  // only declared per-instance streams affect the layout. changing the draw count must reuse it.
  const auto &layout = declaration->layout();
  for (const auto &element : layout) {
    const UINT setting = stream_freq_[element.InputSlot];
    if (setting & D3DSTREAMSOURCE_INSTANCEDATA)
      vertex_variant.instanced_streams[element.InputSlot] = setting;
  }
  const VertexProgram *vertex_program;
  if (HRESULT hr =
          vertex->compiled(d3d11_device_.Get(), vertex_variant, declaration->inputs(), layout, vertex_program);
      FAILED(hr))
    return hr;
  if (HRESULT hr = bind_vertex_program(
          *vertex_program, vertex_shader_ ? vertex_constants_ : fixed_vertex_constants_, clip_planes
      );
      FAILED(hr))
    return hr;
  return bind_pixel_program(*pixel_program, pixel_shader_ ? pixel_constants_ : fixed_pixel_constants_);
}

} // namespace mullion::d3d9
