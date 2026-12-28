// the d3dbc programs a game makes and the objects it holds them in: D3D9's shader binary is its own token stream
// (not DXBC), so this reads the version and the instruction stream here, and the draw that uses one translates it to
// the DXBC an airconv pipeline takes (d3d9_shader_translator.hpp).
#include "d3d9_shader.hpp"
#include "d3d9_device.hpp"
#include "d3d9_shader_translator.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>

namespace mullion::d3d9 {

const IID IID_IMTLD3D9VertexShader = {0x2b6f1c94, 0x4a3d, 0x4f8e, {0x8c, 0x51, 0x9e, 0x62, 0x3a, 0x77, 0x0d, 0x41}};
const IID IID_IMTLD3D9PixelShader = {0x5d1b8e42, 0x7c96, 0x4a0f, {0x8b, 0x24, 0x6d, 0x51, 0x0c, 0x9f, 0x3e, 0x72}};

namespace {

constexpr DWORD kVertexVersion = D3DVS_VERSION(0, 0);
constexpr DWORD kPixelVersion = D3DPS_VERSION(0, 0);
constexpr DWORD kShaderVersionMask = 0xFFFF0000;

bool valid_version(DWORD token) {
  const DWORD stage = token & kShaderVersionMask;
  if (stage != kVertexVersion && stage != kPixelVersion)
    return false;
  const UINT major = D3DSHADER_VERSION_MAJOR(token);
  const UINT minor = D3DSHADER_VERSION_MINOR(token);
  if (major == 1)
    return minor >= 1 && minor <= (stage == kPixelVersion ? 4u : 1u);
  // vs_2_sw and vs_3_sw
  if (minor == 0xff)
    return stage == kVertexVersion && (major == 2 || major == 3);
  // 2.1 is vs_2_x and ps_2_x, which ps_2_a and ps_2_b compile to (D3DPS_VERSION(2, 1)): shader model 2 with the
  // extended instructions the translator already reads for 3.0 (predicates, dsx/dsy, texldd, more temporaries).
  // Source games ship their ps20b programs this way
  if (major == 2)
    return minor <= 1;
  return major == 3 && minor == 0;
}

UINT parameter_count(DWORD token) {
  if ((token & D3DSI_OPCODE_MASK) == D3DSIO_COMMENT)
    return (token & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
  return (token & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
}

} // namespace

UINT
constant_register(DWORD token) {
  const UINT type =
      ((token & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) | ((token & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
  const UINT file = type >= D3DSPR_CONST2 && type <= D3DSPR_CONST4 ? type - D3DSPR_CONST2 + 1 : 0;
  return file * (D3DSP_REGNUM_MASK + 1) + (token & D3DSP_REGNUM_MASK);
}

UINT
instruction_length(const DWORD *tokens, UINT at, UINT count, UINT major) {
  const DWORD opcode = tokens[at] & D3DSI_OPCODE_MASK;
  if (major >= 2 || opcode == D3DSIO_COMMENT)
    return parameter_count(tokens[at]);
  if (opcode == D3DSIO_DEF)
    return 5;
  UINT length = 0;
  while (at + 1 + length < count && (tokens[at + 1 + length] & 0x80000000))
    length++;
  return length;
}

// how many tokens a program is, 0 for one this build does not read. D3D9 hands CreateVertexShader and CreatePixelShader
// a pointer and no length, so the stream's own END token is where it ends; the walk is bounded, so a corrupt stream
// without one is refused rather than followed
UINT
program_tokens(const DWORD *code) {
  constexpr UINT kMost = 1u << 16;
  if (!code || !valid_version(code[0]))
    return 0;
  const UINT major = D3DSHADER_VERSION_MAJOR(code[0]);
  for (UINT at = 1; at < kMost; at += 1 + instruction_length(code, at, kMost, major))
    if ((code[at] & D3DSI_OPCODE_MASK) == D3DSIO_END)
      return at + 1;
  return 0;
}

namespace {

UINT
shader_register_type(DWORD token) {
  return ((token & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) | ((token & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
}

// Profile constant limits Create*Shader enforces (Wine device.c test_shader_inputs / constant index fixtures). a vertex
// program past the hardware's is one for software vertex processing
bool
constants_within_profile(ShaderCode &code) {
  const UINT float_limit = !code.pixel ? kFloatConstants : code.major >= 3 ? 224u : code.major >= 2 ? 32u : 8u;
  const bool allow_int_bool = !code.pixel || code.major >= 3;
  const DWORD *tokens = code.tokens.data();
  const UINT count = (UINT)code.tokens.size();
  auto check_reg = [&](DWORD token) -> bool {
    const UINT type = shader_register_type(token);
    const UINT num = constant_register(token);
    const auto within = [&](UINT limit) {
      code.software |= !code.pixel && num >= limit;
      return !code.pixel || num < limit;
    };
    if (type == D3DSPR_CONST || type == D3DSPR_CONST2 || type == D3DSPR_CONST3 || type == D3DSPR_CONST4)
      return within(float_limit);
    if (type == D3DSPR_CONSTINT || type == D3DSPR_CONSTBOOL)
      return allow_int_bool && within(kIntConstants);
    return true;
  };
  for (UINT at = 1; at < count;) {
    const DWORD opcode = tokens[at] & D3DSI_OPCODE_MASK;
    if (opcode == D3DSIO_END)
      break;
    const UINT length = instruction_length(tokens, at, count, code.major);
    if (at + 1 + length > count)
      return false;
    if (opcode != D3DSIO_COMMENT) {
      // def/defi/defb: only the destination is a register; the following words are the immediate value
      // (Wine visual.c sincos_test embeds D3DSIO_DEF with float payloads that must not be read as registers)
      const UINT reg_words = (opcode == D3DSIO_DEF || opcode == D3DSIO_DEFI || opcode == D3DSIO_DEFB) ? 1u : length;
      for (UINT i = 0; i < reg_words && i < length; i++) {
        if (!check_reg(tokens[at + 1 + i]))
          return false;
      }
    }
    at += 1 + length;
  }
  return true;
}

// a sampler register a program names: a pixel shader samples s0..s15, a vs_3_0 its four vertex samplers s0..s3. the caps'
// MaxSimultaneousTextures is the pixel count and does not extend a vertex shader's registers, so the two limits are told
// apart here, where the program's profile is known, rather than at the first draw
bool
sampler_within_profile(const ShaderCode &code, DWORD token) {
  if (shader_register_type(token) != D3DSPR_SAMPLER)
    return true;
  const UINT limit = code.pixel ? 16 : 4;
  return (token & D3DSP_REGNUM_MASK) < limit;
}

// whether every instruction in the program is one the translator reads. D3D9 refuses a shader naming an opcode it does
// not know when the shader is created, and this build does the same rather than at the first draw that translates it
bool
instructions_readable(const ShaderCode &code) {
  const DWORD *tokens = code.tokens.data();
  const UINT count = (UINT)code.tokens.size();
  for (UINT at = 1; at < count;) {
    const DWORD opcode = tokens[at] & D3DSI_OPCODE_MASK;
    if (opcode == D3DSIO_END)
      return true;
    const UINT length = instruction_length(tokens, at, count, code.major);
    if (at + 1 + length > count)
      return false;
    if (opcode != D3DSIO_COMMENT && !mullion::d3d9::opcode_readable(opcode)) {
      ERR_ONCE("D3D9: a shader naming instruction ", opcode, " was refused.");
      return false;
    }
    // ps_3_0 has no position input: the position is vPos (Wine visual.c test_position_index)
    if (opcode == D3DSIO_DCL && length >= 2 && code.pixel && code.major == 3 &&
        shader_register_type(tokens[at + 2]) == D3DSPR_INPUT &&
        (tokens[at + 1] & (D3DSP_DCL_USAGE_MASK | D3DSP_DCL_USAGEINDEX_MASK)) == D3DDECLUSAGE_POSITION) {
      ERR_ONCE("D3D9: a pixel shader declaring POSITION0 as an input was refused.");
      return false;
    }
    if (opcode == D3DSIO_DCL && length >= 2 && !sampler_within_profile(code, tokens[at + 2])) {
      ERR_ONCE("D3D9: a shader declaring a sampler past its profile's registers was refused.");
      return false;
    }
    if ((opcode == D3DSIO_TEX || opcode == D3DSIO_TEXLDL || opcode == D3DSIO_TEXLDD) && length >= 3 &&
        !sampler_within_profile(code, tokens[at + 3])) {
      ERR_ONCE("D3D9: a shader sampling a sampler past its profile's registers was refused.");
      return false;
    }
    at += 1 + length;
  }
  return false;
}

// whether a vertex program writes an output: the register shader models 1 and 2 have for it, or a vs_3_0's o# declared
// with its usage (Wine visual.c fog_with_shader_test's vs_3_0)
bool
shader_writes(const ShaderCode &code, UINT type, UINT index, UINT usage, UINT usage_index) {
  const DWORD *tokens = code.tokens.data();
  const UINT count = (UINT)code.tokens.size();
  const auto named = [&](DWORD dest) {
    return shader_register_type(dest) == type && (dest & D3DSP_REGNUM_MASK) == index;
  };
  for (UINT at = 1; at < count;) {
    const DWORD opcode = tokens[at] & D3DSI_OPCODE_MASK;
    if (opcode == D3DSIO_END)
      break;
    const UINT length = instruction_length(tokens, at, count, code.major);
    if (opcode == D3DSIO_COMMENT) {
      at += 1 + length;
      continue;
    }
    if (code.major < 3) {
      if (length && opcode != D3DSIO_DCL && named(tokens[at + 1]))
        return true;
    } else if (opcode == D3DSIO_DCL && length >= 2 && shader_register_type(tokens[at + 2]) == D3DSPR_OUTPUT &&
               (tokens[at + 1] & D3DSP_DCL_USAGE_MASK) == usage &&
               (tokens[at + 1] & D3DSP_DCL_USAGEINDEX_MASK) >> D3DSP_DCL_USAGEINDEX_SHIFT == usage_index) {
      return true;
    }
    at += 1 + length;
  }
  return false;
}

FogSource
fog_of(const ShaderCode &code) {
  if (shader_writes(code, D3DSPR_RASTOUT, D3DSRO_FOG, D3DDECLUSAGE_FOG, 0))
    return FogSource::FogCoord;
  if (shader_writes(code, D3DSPR_ATTROUT, 1, D3DDECLUSAGE_COLOR, 1))
    return FogSource::Specular;
  return code.major < 2 ? FogSource::Full : FogSource::None;
}

// Direct3DShaderValidatorCreate9 exposes these slots immediately after IUnknown.
// a bad stream ends validation. input errors accumulate until End and allow reuse.
using ValidatorCallback = HRESULT(WINAPI *)(const char *, int, DWORD_PTR, DWORD_PTR, const char *, void *);

struct IDirect3DShaderValidator9 : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE Begin(ValidatorCallback, void *, DWORD_PTR) = 0;
  virtual HRESULT STDMETHODCALLTYPE Instruction(const char *, int, const DWORD *, UINT) = 0;
  virtual HRESULT STDMETHODCALLTYPE End() = 0;
};

class ShaderValidator9 final : public IDirect3DShaderValidator9, private Object9 {
public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override {
    if (!object)
      return E_POINTER;
    *object = nullptr;
    if (riid == IID_IUnknown) {
      *object = static_cast<IUnknown *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return Object9::AddRef(); }
  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }

  HRESULT STDMETHODCALLTYPE Begin(ValidatorCallback callback, void *context, DWORD_PTR) override {
    callback_ = callback;
    context_ = context;
    if (phase_ != Phase::idle)
      return fail(0xeb, "Begin called before validation finished.");
    phase_ = Phase::version;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Instruction(const char *file, int line, const DWORD *tokens, UINT count) override {
    if (phase_ == Phase::failed)
      return E_FAIL;
    if (phase_ == Phase::idle)
      return fail(0xec, "Instruction before Begin.", file, line);
    if (phase_ == Phase::complete || phase_ == Phase::rejected)
      return fail(0xed, "Instruction follows the end token.", file, line);
    if (!tokens || !count)
      return fail(0xee, "Missing instruction.", file, line);

    const DWORD token = tokens[0];
    if (phase_ == Phase::version) {
      if (count != 1)
        fail(0xef, "Expected one version token.", nullptr, -1, 6);
      if (!valid_version(token))
        return fail(0xf0, "Invalid shader version.", nullptr, 0, 6);
      if (phase_ == Phase::failed)
        return E_FAIL;
      version_ = token;
      phase_ = Phase::body;
      return S_OK;
    }

    const DWORD opcode = token & D3DSI_OPCODE_MASK;
    if (opcode == D3DSIO_END) {
      if (count != 1 || token != D3DSIO_END)
        return fail(0xf1, "Invalid end token.", file, line, 6);
      phase_ = phase_ == Phase::invalid ? Phase::rejected : Phase::complete;
      return S_OK;
    }
    const UINT major = D3DSHADER_VERSION_MAJOR(version_);
    if ((major >= 2 || opcode == D3DSIO_COMMENT) && count - 1 != parameter_count(token))
      return fail(0x21e, "Instruction length differs from its token.", file, line, 2);
    if (opcode == D3DSIO_COMMENT || opcode == D3DSIO_DEF || opcode == D3DSIO_DEFI || opcode == D3DSIO_DEFB)
      return S_OK;

    const bool declaration = opcode == D3DSIO_DCL;
    const UINT pixel_inputs = major == 3 ? 10 : 2;
    const UINT inputs = (version_ & kShaderVersionMask) == kVertexVersion ? 16 : pixel_inputs;
    // dcl's usage index and the input register number are independent.
    for (UINT i = declaration ? 2 : 1; i < count; ++i) {
      if (shader_register_type(tokens[i]) == D3DSPR_INPUT && (tokens[i] & D3DSP_REGNUM_MASK) >= inputs) {
        phase_ = Phase::invalid;
        if (callback_)
          callback_(file, line, 2, declaration ? 0x12c : 0x167, "Input register outside the shader profile.", context_);
      }
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE End() override {
    if (phase_ == Phase::idle)
      return fail(0xf2, "End before Begin.");
    if (phase_ == Phase::failed)
      return E_FAIL;
    if (phase_ != Phase::complete && phase_ != Phase::rejected)
      return fail(0xf3, "Missing end token.");
    const HRESULT result = phase_ == Phase::complete ? S_OK : E_FAIL;
    phase_ = Phase::idle;
    callback_ = nullptr;
    context_ = nullptr;
    return result;
  }

private:
  HRESULT fail(DWORD_PTR id, const char *message, const char *file = nullptr, int line = 0, DWORD_PTR flags = 0) {
    phase_ = Phase::failed;
    if (callback_)
      callback_(file, line, flags, id, message, context_);
    return E_FAIL;
  }

  enum class Phase { idle, version, body, invalid, complete, rejected, failed };
  Phase phase_ = Phase::idle;
  ValidatorCallback callback_ = nullptr;
  void *context_ = nullptr;
  DWORD version_ = 0;
};

} // namespace

extern "C" void *WINAPI Direct3DShaderValidatorCreate9(void) {
  return static_cast<IUnknown *>(new (std::nothrow) ShaderValidator9());
}

bool read_shader_code(const DWORD *code, ShaderCode &out) {
  const UINT count = program_tokens(code);
  if (!count)
    return false;
  const DWORD version = code[0];
  const bool pixel = (version & kShaderVersionMask) == kPixelVersion;

  out.tokens.assign(code, code + count);
  out.pixel = pixel;
  out.major = D3DSHADER_VERSION_MAJOR(version);
  out.minor = D3DSHADER_VERSION_MINOR(version);
  out.software = out.minor == 0xff;
  if (!constants_within_profile(out))
    return false;
  if (!instructions_readable(out)) {
    ERR_ONCE("D3D9: a shader naming an instruction this build does not read was refused.");
    return false;
  }
  return true;
}

MTLD3D9VertexShader::MTLD3D9VertexShader(IDirect3DDevice9 *device, ShaderCode code, bool counted_device)
    : device_(device), device_ref_(counted_device ? device : nullptr, true),
      code_(std::move(code)), counted_device_(counted_device) {
  // oFog is RASTOUT register 1 (Microsoft Learn, vs_1_1 / vs_2_0). Detect before the first draw so fog source
  // selection does not wait on a translated variant.
  vertex_fog_ = fog_of(code_);
}

HRESULT
MTLD3D9VertexShader::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DVertexShader9)) {
    *object = static_cast<IDirect3DVertexShader9 *>(this);
  } else if (riid == IID_IMTLD3D9VertexShader) {
    *object = static_cast<IMTLD3D9VertexShader *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

namespace {

// MULLION_D3D9_REFUSALS=1 logs every draw a shader is refused for, with its reason, where the default logs the first:
// a game's shaders fail for more than one reason, and the first alone hides the rest
bool
log_every_refusal() {
  static const bool every = [] {
    const char *value = getenv("MULLION_D3D9_REFUSALS");
    return value && *value && strcmp(value, "0") != 0;
  }();
  return every;
}

} // namespace

#define D3D9_REFUSED(...)                                                                                              \
  do {                                                                                                                 \
    if (log_every_refusal())                                                                                           \
      Logger::err(str::format(__VA_ARGS__));                                                                           \
    else                                                                                                               \
      ERR_ONCE(__VA_ARGS__);                                                                                           \
  } while (0)

size_t
PixelVariant::Hash::operator()(const PixelVariant &variant) const {
  HashState state;
  state.add(variant.alpha.enabled);
  state.add(variant.alpha.func);
  state.add(UINT(variant.fog.source));
  state.add(variant.fog.mode);
  state.add(variant.flat);
  state.add(variant.srgb);
  state.add(variant.shadow);
  state.add(variant.fetch4.stages);
  state.add(variant.fetch4.alpha);
  if (variant.stages) {
    static_assert(std::has_unique_object_representations_v<TexProjectState>);
    state.add(std::hash<std::string_view>{}(
        {reinterpret_cast<const char *>(&*variant.stages), sizeof(*variant.stages)}
    ));
  }
  return state;
}

// the D3D11 vertex shader and input layout this program draws with through a declaration: the program is translated
// against the declaration the first time a draw uses the pair, and the pair is kept for every draw after it
HRESULT
MTLD3D9VertexShader::compiled(
    ID3D11Device *device, const VertexVariant &variant, const std::vector<VertexInput> &inputs,
    const std::vector<D3D11_INPUT_ELEMENT_DESC> &layout, const VertexProgram *&result
) {
  if (!recent_ || !(recent_->first == variant)) {
    auto found = variants_.find(variant);
    if (found == variants_.end()) {
      auto key = std::tie(variant.declaration, variant.pixel_inputs, variant.instanced_streams, variant.clip_planes,
                          variant.software);
      TranslatedProgram translated;
      auto program = translate(device, variant, inputs, layout, translated);
      found = variants_.emplace(std::piecewise_construct, key, std::forward_as_tuple(std::move(program))).first;
    }
    recent_ = &*found;
  }
  result = &recent_->second;
  return result->shader ? S_OK : D3DERR_INVALIDCALL;
}

// capture every register written by the vertex shader. destination offsets and formats affect only the final pack.
HRESULT
MTLD3D9VertexShader::capture(
    ID3D11Device *device, IMTLD3D9VertexDeclaration &declaration, bool software, const CapturedVertexProgram *&result
) {
  const auto &input = declaration.interned_elements();
  if (!capture_ || capture_->declaration != input || capture_->software != software) {
    PixelInputs none;
    const VertexVariant variant{input, none, {}, false, software};
    TranslatedProgram translated;
    auto vertex = translate(device, variant, declaration.inputs(), declaration.layout(), translated);
    if (!vertex.shader || translated.outputs.empty() || translated.outputs.size() > D3D11_VS_OUTPUT_REGISTER_COUNT)
      return D3DERR_INVALIDCALL;

    auto program = std::make_unique<CapturedVertexProgram>(input, software, std::move(vertex));
    std::array<D3D11_SO_DECLARATION_ENTRY, D3D11_VS_OUTPUT_REGISTER_COUNT> entries;
    program->outputs.reserve(translated.outputs.size());
    for (const auto &output : translated.outputs) {
      entries[program->outputs.size()] = {0, output.semantic.c_str(), output.index, 0, 4, 0};
      program->outputs.emplace_back(output.semantic, output.index);
    }
    const UINT stride = program->stride();
    HRESULT hr = device->CreateGeometryShaderWithStreamOutput(
        translated.dxbc.data(), translated.dxbc.size() * sizeof(DWORD), entries.data(), UINT(translated.outputs.size()),
        &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &program->stream_output
    );
    if (FAILED(hr))
      return hr;
    capture_ = std::move(program);
  }
  result = capture_.get();
  return S_OK;
}

VertexProgram
MTLD3D9VertexShader::translate(
    ID3D11Device *device, const VertexVariant &variant, const std::vector<VertexInput> &inputs,
    const std::vector<D3D11_INPUT_ELEMENT_DESC> &layout, TranslatedProgram &program
) {
  // the pixel shader's inputs, as the registers the two stages link through
  std::vector<dxbc::SignatureElement> slots;
  slots.reserve(variant.pixel_inputs->size());
  for (const auto &input : *variant.pixel_inputs) {
    dxbc::SignatureElement element;
    element.semantic = input.semantic;
    element.index = input.index;
    element.reg = input.reg;
    slots.push_back(element);
  }

  std::string reason;
  if (!translate_shader(
          code_, &inputs, &slots, nullptr, nullptr, nullptr, variant.clip_planes, program, reason, false, 0, false,
          variant.software
      )) {
    D3D9_REFUSED("D3D9: a draw with this vertex shader is refused: ", reason);
    return {};
  }

  if (const char *dump = getenv("MULLION_DXBC_DUMP")) {
    static unsigned dumped_vs = 0;
    std::string path = std::string(dump) + "\\vs" + std::to_string(++dumped_vs) + ".bin";
    if (FILE *file = fopen(path.c_str(), "wb")) {
      fwrite(program.dxbc.data(), 1, program.dxbc.size() * sizeof(DWORD), file);
      fclose(file);
    }
  }

  VertexProgram made;
  made.bindings = program.bindings;
  HRESULT hr =
      device->CreateVertexShader(program.dxbc.data(), program.dxbc.size() * sizeof(DWORD), nullptr, &made.shader);
  std::vector<D3D11_INPUT_ELEMENT_DESC> staged = layout;
  for (auto &element : staged) {
    if (const UINT setting = variant.instanced_streams[element.InputSlot]) {
      element.InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
      element.InstanceDataStepRate = setting & ~kStreamFlags;
    }
  }
  if (SUCCEEDED(hr) && !staged.empty())
    hr = device->CreateInputLayout(
        staged.data(), (UINT)staged.size(), program.dxbc.data(), program.dxbc.size() * sizeof(DWORD), &made.layout
    );
  if (FAILED(hr)) {
    D3D9_REFUSED("D3D9: the D3D11 device did not take the translated vertex shader: 0x", std::hex, hr);
    return {};
  }
  return made;
}

HRESULT
MTLD3D9VertexShader::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  if (*device)
    (*device)->AddRef();
  return S_OK;
}

HRESULT
MTLD3D9VertexShader::GetFunction(void *data, UINT *size) {
  if (!size)
    return D3DERR_INVALIDCALL;
  const UINT bytes = (UINT)code_.tokens.size() * 4;
  if (!data) {
    *size = bytes;
    return S_OK;
  }
  if (*size < bytes)
    return D3DERR_INVALIDCALL;
  memcpy(data, code_.tokens.data(), bytes);
  *size = bytes;
  return S_OK;
}

HRESULT
MTLD3D9PixelShader::QueryInterface(REFIID riid, void **object) {
  if (!object)
    return E_POINTER;
  *object = nullptr;
  if (riid == IID_IUnknown || riid == __uuidof(IDirect3DPixelShader9)) {
    *object = static_cast<IDirect3DPixelShader9 *>(this);
  } else if (riid == IID_IMTLD3D9PixelShader) {
    *object = static_cast<IMTLD3D9PixelShader *>(this);
  } else {
    return E_NOINTERFACE;
  }
  AddRef();
  return S_OK;
}

// the D3D11 pixel shader this program draws through under a draw's state, translated the first time a draw uses it
HRESULT
MTLD3D9PixelShader::compiled(ID3D11Device *device, PixelVariant variant, const PixelProgram *&result) {
  variant.keep_sampled(sampled_);
  if (!recent_ || !(recent_->first == variant)) {
    auto found = variants_.find(variant);
    if (found == variants_.end()) {
      PixelProgram program = translate(device, variant);
      variant.keep_sampled(sampled_);
      found = variants_.insert_or_assign(variant, std::move(program)).first;
    }
    recent_ = &*found;
  }
  result = &recent_->second;
  return result->shader ? S_OK : D3DERR_INVALIDCALL;
}

PixelProgram
MTLD3D9PixelShader::translate(ID3D11Device *device, const PixelVariant &variant) {
  TranslatedProgram program;
  std::string reason;
  if (!translate_shader(
          code_, nullptr, nullptr, &variant.alpha, &variant.fog, variant.stages ? &*variant.stages : nullptr, false,
          program, reason, variant.flat, variant.shadow, variant.srgb, false, variant.fetch4
      )) {
    D3D9_REFUSED("D3D9: a draw with this pixel shader is refused: ", reason);
    return {};
  }
  sampled_ = program.bindings.samplers;
  if (const char *dump = getenv("MULLION_DXBC_DUMP")) {
    static unsigned dumped_ps = 0;
    std::string path = std::string(dump) + "\\ps" + std::to_string(++dumped_ps) + ".bin";
    if (FILE *file = fopen(path.c_str(), "wb")) {
      fwrite(program.dxbc.data(), 1, program.dxbc.size() * sizeof(DWORD), file);
      fclose(file);
    }
  }
  std::vector<PixelInputSlot> inputs;
  inputs.reserve(program.inputs.size());
  // the rasterizer makes the face itself. a vertex shader writes nothing for it
  for (const auto &element : program.inputs)
    if (element.system_value != D3D_NAME_IS_FRONT_FACE)
      inputs.push_back({element.semantic, element.index, element.reg});
  PixelProgram made{.inputs = PixelInputs(std::move(inputs)), .bindings = program.bindings};
  const HRESULT hr =
      device->CreatePixelShader(program.dxbc.data(), program.dxbc.size() * sizeof(DWORD), nullptr, &made.shader);
  if (FAILED(hr)) {
    D3D9_REFUSED("D3D9: the D3D11 device did not take the translated pixel shader: 0x", std::hex, hr);
    return {};
  }
  return made;
}

HRESULT
MTLD3D9PixelShader::GetDevice(IDirect3DDevice9 **device) {
  if (!device)
    return D3DERR_INVALIDCALL;
  *device = device_;
  if (*device)
    (*device)->AddRef();
  return S_OK;
}

HRESULT
MTLD3D9PixelShader::GetFunction(void *data, UINT *size) {
  if (!size)
    return D3DERR_INVALIDCALL;
  const UINT bytes = (UINT)code_.tokens.size() * 4;
  if (!data) {
    *size = bytes;
    return S_OK;
  }
  if (*size < bytes)
    return D3DERR_INVALIDCALL;
  memcpy(data, code_.tokens.data(), bytes);
  *size = bytes;
  return S_OK;
}

// a game's shader is made from the program it is given, as D3D9 makes one: the bytecode is the shader's (a draw
// translates it), and a program of a stage or version this build does not read is refused
HRESULT
MTLD3D9Device::create_vertex_shader(const DWORD *byte_code, IDirect3DVertexShader9 **shader, bool counted_device) {
  if (!shader)
    return D3DERR_INVALIDCALL;
  *shader = nullptr;
  ShaderCode code;
  if (!read_shader_code(byte_code, code) || code.pixel) {
    ERR_ONCE("D3D9: a vertex shader whose program this build does not read was refused: it reads vs_1_1, vs_2_0 and "
             "vs_3_0 (the versions its caps name).");
    return D3DERR_INVALIDCALL;
  }
  if (code.software && !(behavior_flags_ & kSoftwareProcessing)) {
    ERR_ONCE("D3D9: a vertex shader for software vertex processing was refused on a device without it.");
    return D3DERR_INVALIDCALL;
  }
  ComPtr<MTLD3D9VertexShader> result;
  result.Attach(new MTLD3D9VertexShader(static_cast<IDirect3DDevice9 *>(this), std::move(code), counted_device));
  *shader = result.Detach();
  return S_OK;
}

HRESULT
MTLD3D9Device::CreateVertexShader(const DWORD *byte_code, IDirect3DVertexShader9 **shader) {
  return create_vertex_shader(byte_code, shader, true);
}

HRESULT
MTLD3D9Device::SetSoftwareVertexProcessing(WINBOOL software) {
  // MIXED devices accept the switch (Wine device.c CREATE_DEVICE_MIXED_ONLY); HW/SW-only refuse it.
  if (!(behavior_flags_ & D3DCREATE_MIXED_VERTEXPROCESSING))
    return D3DERR_INVALIDCALL;
  software_vertex_processing_ = software ? TRUE : FALSE;
  select_vertex_shader();
  return D3D_OK;
}

void
MTLD3D9Device::select_vertex_shader() {
  refused_vertex_ = bound_vertex_ && bound_vertex_->software() && !processes_in_software();
  drawn_vertex_ = refused_vertex_ ? nullptr : bound_vertex_.ptr();
}

HRESULT
MTLD3D9Device::SetVertexShader(IDirect3DVertexShader9 *shader) {
  if (shader != vertex_shader_) {
    vertex_shader_ = shader;
    bound_vertex_ = static_cast<MTLD3D9VertexShader *>(shader);
    select_vertex_shader();
    if (bound_vertex_) {
      // the def instructions a program carries set the constant registers when it is bound, which an application
      // can overwrite with a later SetVertexShaderConstantF (wined3d's shader_apply_def_constants). the translated
      // program reads a def'd constant directly as the immediate, but a relative address reads the constant buffer,
      // which only has the registers' contents (Wine visual.c test_mova's c[a0.x + 3] over the def'd c0 to c6)
      bound_vertex_->apply_def_constants(vertex_constants_);
    }
  }
  if (recording_)
    record(StateKey{StateKey::VertexShader, 0, 0});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetVertexShader(IDirect3DVertexShader9 **shader) {
  if (!shader)
    return D3DERR_INVALIDCALL;
  *shader = vertex_shader_;
  if (*shader)
    (*shader)->AddRef();
  return S_OK;
}

HRESULT
MTLD3D9Device::SetVertexShaderConstantF(UINT start, const float *data, UINT count) {
  if (!vertex_constants_.floats.holds(start, count) || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    vertex_constants_.floats.write(start, data, count);
  if (count && recording_)
    record(StateKey{StateKey::VertexConstantF, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetVertexShaderConstantF(UINT start, float *data, UINT count) {
  if (!vertex_constants_.floats.holds(start, count) || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, vertex_constants_.floats.read(start), (size_t)count * 4 * sizeof(float));
  return S_OK;
}

HRESULT
MTLD3D9Device::SetVertexShaderConstantI(UINT start, const int *data, UINT count) {
  if (!vertex_constants_.ints.holds(start, count) || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    vertex_constants_.ints.write(start, data, count);
  if (count && recording_)
    record(StateKey{StateKey::VertexConstantI, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetVertexShaderConstantI(UINT start, int *data, UINT count) {
  if (!vertex_constants_.ints.holds(start, count) || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, vertex_constants_.ints.read(start), (size_t)count * 4 * sizeof(int));
  return S_OK;
}

HRESULT
MTLD3D9Device::SetVertexShaderConstantB(UINT start, const WINBOOL *data, UINT count) {
  if (!vertex_constants_.bools.holds(start, count) || (count && !data))
    return D3DERR_INVALIDCALL;
  WINBOOL values[kSoftwareBoolConstants];
  std::transform(data, data + count, values, [](WINBOOL value) { return value ? TRUE : FALSE; });
  if (count)
    vertex_constants_.bools.write(start, values, count);
  if (count && recording_)
    record(StateKey{StateKey::VertexConstantB, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetVertexShaderConstantB(UINT start, WINBOOL *data, UINT count) {
  if (!vertex_constants_.bools.holds(start, count) || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, vertex_constants_.bools.read(start), count * sizeof(WINBOOL));
  return S_OK;
}

HRESULT
MTLD3D9Device::create_pixel_shader(const DWORD *byte_code, IDirect3DPixelShader9 **shader, bool counted_device) {
  if (!shader)
    return D3DERR_INVALIDCALL;
  *shader = nullptr;
  ShaderCode code;
  if (!read_shader_code(byte_code, code) || !code.pixel) {
    ERR_ONCE("D3D9: a pixel shader whose program this build does not read was refused: it reads ps_1_1 through ps_1_4, "
             "ps_2_0 and ps_3_0 (the versions its caps name).");
    return D3DERR_INVALIDCALL;
  }
  ComPtr<MTLD3D9PixelShader> result;
  result.Attach(new MTLD3D9PixelShader(static_cast<IDirect3DDevice9 *>(this), std::move(code), counted_device));
  *shader = result.Detach();
  return S_OK;
}

HRESULT
MTLD3D9Device::CreatePixelShader(const DWORD *byte_code, IDirect3DPixelShader9 **shader) {
  return create_pixel_shader(byte_code, shader, true);
}

HRESULT
MTLD3D9Device::SetPixelShader(IDirect3DPixelShader9 *shader) {
  if (shader != pixel_shader_) {
    pixel_shader_ = shader;
    bound_pixel_ = static_cast<MTLD3D9PixelShader *>(shader);
  }
  if (recording_)
    record(StateKey{StateKey::PixelShader, 0, 0});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetPixelShader(IDirect3DPixelShader9 **shader) {
  if (!shader)
    return D3DERR_INVALIDCALL;
  *shader = pixel_shader_;
  if (*shader)
    (*shader)->AddRef();
  return S_OK;
}

HRESULT
MTLD3D9Device::SetPixelShaderConstantF(UINT start, const float *data, UINT count) {
  if (count > 256 || start > 256 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    pixel_constants_.floats.write(start, data, count);
  if (count && recording_)
    record(StateKey{StateKey::PixelConstantF, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetPixelShaderConstantF(UINT start, float *data, UINT count) {
  if (count > 256 || start > 256 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, pixel_constants_.floats.read(start), (size_t)count * 4 * sizeof(float));
  return S_OK;
}

HRESULT
MTLD3D9Device::SetPixelShaderConstantI(UINT start, const int *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    pixel_constants_.ints.write(start, data, count);
  if (count && recording_)
    record(StateKey{StateKey::PixelConstantI, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetPixelShaderConstantI(UINT start, int *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, pixel_constants_.ints.read(start), (size_t)count * 4 * sizeof(int));
  return S_OK;
}

HRESULT
MTLD3D9Device::SetPixelShaderConstantB(UINT start, const WINBOOL *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  WINBOOL values[kBoolConstants];
  std::transform(data, data + count, values, [](WINBOOL value) { return value ? TRUE : FALSE; });
  if (count)
    pixel_constants_.bools.write(start, values, count);
  if (count && recording_)
    record(StateKey{StateKey::PixelConstantB, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetPixelShaderConstantB(UINT start, WINBOOL *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, pixel_constants_.bools.read(start), count * sizeof(WINBOOL));
  return S_OK;
}

} // namespace mullion::d3d9
