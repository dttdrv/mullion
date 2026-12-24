// the d3dbc programs a game makes and the objects it holds them in: D3D9's shader binary is its own token stream
// (not DXBC), so this reads the version and the instruction stream here, and the draw that uses one translates it to
// the DXBC an airconv pipeline takes (d3d9_shader_translator.hpp).
#include "d3d9_shader.hpp"
#include "d3d9_device.hpp"
#include "d3d9_shader_translator.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>

namespace mullion::d3d9 {

const IID IID_IMTLD3D9VertexShader = {0x2b6f1c94, 0x4a3d, 0x4f8e, {0x8c, 0x51, 0x9e, 0x62, 0x3a, 0x77, 0x0d, 0x41}};
const IID IID_IMTLD3D9PixelShader = {0x5d1b8e42, 0x7c96, 0x4a0f, {0x8b, 0x24, 0x6d, 0x51, 0x0c, 0x9f, 0x3e, 0x72}};

namespace {

std::mutex g_vs_registry_lock;
std::unordered_map<IDirect3DVertexShader9 *, IMTLD3D9VertexShader *> g_vs_registry;
std::mutex g_ps_registry_lock;
std::unordered_map<IDirect3DPixelShader9 *, IMTLD3D9PixelShader *> g_ps_registry;

} // namespace

void
register_vertex_shader(IDirect3DVertexShader9 *iface, IMTLD3D9VertexShader *impl) {
  if (!iface || !impl)
    return;
  std::lock_guard<std::mutex> lock(g_vs_registry_lock);
  g_vs_registry[iface] = impl;
}

void
unregister_vertex_shader(IDirect3DVertexShader9 *iface) {
  if (!iface)
    return;
  std::lock_guard<std::mutex> lock(g_vs_registry_lock);
  g_vs_registry.erase(iface);
}

static Rc<IMTLD3D9VertexShader>
lookup_vertex_shader(IDirect3DVertexShader9 *iface) {
  if (!iface)
    return nullptr;
  std::lock_guard<std::mutex> lock(g_vs_registry_lock);
  auto found = g_vs_registry.find(iface);
  return found == g_vs_registry.end() ? nullptr : found->second;
}

void
register_pixel_shader(IDirect3DPixelShader9 *iface, IMTLD3D9PixelShader *impl) {
  if (!iface || !impl)
    return;
  std::lock_guard<std::mutex> lock(g_ps_registry_lock);
  g_ps_registry[iface] = impl;
}

void
unregister_pixel_shader(IDirect3DPixelShader9 *iface) {
  if (!iface)
    return;
  std::lock_guard<std::mutex> lock(g_ps_registry_lock);
  g_ps_registry.erase(iface);
}

static Rc<IMTLD3D9PixelShader>
lookup_pixel_shader(IDirect3DPixelShader9 *iface) {
  if (!iface)
    return nullptr;
  std::lock_guard<std::mutex> lock(g_ps_registry_lock);
  auto found = g_ps_registry.find(iface);
  return found == g_ps_registry.end() ? nullptr : found->second;
}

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

// how many tokens a program is, 0 for one this build does not read. D3D9 hands CreateVertexShader and CreatePixelShader
// a pointer and no length, so the stream's own END token is where it ends; the walk is bounded, so a corrupt stream
// without one is refused rather than followed
UINT
program_tokens(const DWORD *code) {
  constexpr UINT kMost = 1u << 16;
  if (!code)
    return 0;
  if (!valid_version(code[0]))
    return 0;
  if (D3DSHADER_VERSION_MAJOR(code[0]) >= 2) {
    for (UINT at = 1; at < kMost;) {
      const DWORD token = code[at];
      const DWORD opcode = token & D3DSI_OPCODE_MASK;
      if (opcode == D3DSIO_END)
        return at + 1;
      const UINT length = parameter_count(token);
      if (at + 1 + length > kMost)
        return 0;
      at += 1 + length;
    }
    return 0;
  }
  for (UINT at = 1; at < kMost; at++)
    if ((code[at] & 0xFFFF) == D3DSIO_END && !(code[at] & 0x80000000))
      return at + 1;
  return 0;
}

namespace {

UINT
shader_register_type(DWORD token) {
  return ((token & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) | ((token & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
}

// Profile constant limits Create*Shader enforces (Wine device.c test_shader_inputs / constant index fixtures).
bool
constants_within_profile(const ShaderCode &code) {
  const UINT float_limit = !code.pixel ? 256u : code.major >= 3 ? 224u : code.major >= 2 ? 32u : 8u;
  const bool allow_int_bool = !code.pixel || code.major >= 3;
  const DWORD *tokens = code.tokens.data();
  const UINT count = (UINT)code.tokens.size();
  auto check_reg = [&](DWORD token) -> bool {
    const UINT type = shader_register_type(token);
    const UINT num = token & D3DSP_REGNUM_MASK;
    if (type == D3DSPR_CONST || type == D3DSPR_CONST2 || type == D3DSPR_CONST3 || type == D3DSPR_CONST4)
      return num < float_limit;
    if (type == D3DSPR_CONSTINT || type == D3DSPR_CONSTBOOL)
      return allow_int_bool && num < 16u;
    return true;
  };
  if (code.major >= 2) {
    for (UINT at = 1; at < count;) {
      const DWORD token = tokens[at];
      const DWORD opcode = token & D3DSI_OPCODE_MASK;
      if (opcode == D3DSIO_END)
        break;
      const UINT length = parameter_count(token);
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
  for (UINT at = 1; at < count;) {
    const DWORD token = tokens[at];
    if ((token & D3DSI_OPCODE_MASK) == D3DSIO_END && !(token & 0x80000000))
      break;
    // Skip comment chunks (e.g. the CTAB d3dcompiler embeds): their body words are arbitrary data
    // that must not be scanned as register or instruction tokens.
    if ((token & D3DSI_OPCODE_MASK) == D3DSIO_COMMENT) {
      at += 1 + parameter_count(token);
      continue;
    }
    if ((token & 0x80000000) && !check_reg(token))
      return false;
    at++;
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
  if (code.major >= 2) {
    for (UINT at = 1; at < count;) {
      const DWORD token = tokens[at];
      const DWORD opcode = token & D3DSI_OPCODE_MASK;
      if (opcode == D3DSIO_END)
        return true;
      const UINT length = parameter_count(token);
      if (at + 1 + length > count)
        return false;
      if (opcode != D3DSIO_COMMENT && !mullion::d3d9::opcode_readable(opcode)) {
        ERR_ONCE("D3D9: a shader naming instruction ", opcode, " was refused.");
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
  for (UINT at = 1; at < count; at++) {
    const DWORD token = tokens[at];
    if ((token & D3DSI_OPCODE_MASK) == D3DSIO_END && !(token & 0x80000000))
      return true;
    // shader model 1 has no instruction length in its tokens: an instruction is a word without the register bit, and a
    // comment's payload is skipped by the length field its own token carries
    if (token & 0x80000000)
      continue;
    if ((token & D3DSI_OPCODE_MASK) == D3DSIO_COMMENT) {
      at += (token >> 16) & 0x7FFF;
      continue;
    }
    if (!mullion::d3d9::opcode_readable(token & D3DSI_OPCODE_MASK))
      return false;
  }
  return false;
}

bool
shader_writes_fog(const ShaderCode &code) {
  if (code.pixel)
    return false;
  const DWORD *tokens = code.tokens.data();
  const UINT count = (UINT)code.tokens.size();
  if (code.major >= 2) {
    for (UINT at = 1; at < count;) {
      const DWORD token = tokens[at];
      const DWORD opcode = token & D3DSI_OPCODE_MASK;
      if (opcode == D3DSIO_END)
        break;
      const UINT length = parameter_count(token);
      if (opcode != D3DSIO_COMMENT && length >= 1) {
        const DWORD dest = tokens[at + 1];
        if (shader_register_type(dest) == D3DSPR_RASTOUT && (dest & D3DSP_REGNUM_MASK) == 1)
          return true;
        // shader model 3 declares its outputs: dcl_fog o# names the fog interpolator, which is not RASTOUT there
        // (Wine visual.c fog_with_shader_test's vs_3_0).
        if (opcode == D3DSIO_DCL && length >= 2 && (tokens[at + 1] & D3DSP_DCL_USAGE_MASK) == D3DDECLUSAGE_FOG) {
          const UINT type = shader_register_type(tokens[at + 2]);
          if (type == D3DSPR_OUTPUT || type == D3DSPR_RASTOUT)
            return true;
        }
      }
      at += 1 + length;
    }
    return false;
  }
  for (UINT at = 1; at < count;) {
    const DWORD token = tokens[at];
    if ((token & D3DSI_OPCODE_MASK) == D3DSIO_END && !(token & 0x80000000))
      break;
    // Skip comment chunks (e.g. the CTAB d3dcompiler embeds): their body words are arbitrary data.
    if ((token & D3DSI_OPCODE_MASK) == D3DSIO_COMMENT) {
      at += 1 + parameter_count(token);
      continue;
    }
    if ((token & 0x80000000) && shader_register_type(token) == D3DSPR_RASTOUT && (token & D3DSP_REGNUM_MASK) == 1)
      return true;
    at++;
  }
  return false;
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
  if (!constants_within_profile(out))
    return false;
  if (!instructions_readable(out)) {
    ERR_ONCE("D3D9: a shader naming an instruction this build does not read was refused.");
    return false;
  }
  return true;
}

MTLD3D9VertexShader::MTLD3D9VertexShader(IDirect3DDevice9 *device, ShaderCode code, bool counted_device)
    : device_(device), device_ref_(device, counted_device),
      code_(std::move(code)), counted_device_(counted_device) {
  // oFog is RASTOUT register 1 (Microsoft Learn, vs_1_1 / vs_2_0). Detect before the first draw so fog source
  // selection does not wait on a translated variant.
  writes_fog_ = shader_writes_fog(code_);
  register_vertex_shader(static_cast<IDirect3DVertexShader9 *>(this), this);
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

// the D3D11 vertex shader and input layout this program draws with through `declaration`: the program is translated
// against the declaration the first time a draw uses the pair, and the pair is kept for every draw after it
HRESULT
MTLD3D9VertexShader::compiled(
    ID3D11Device *device, const std::vector<D3DVERTEXELEMENT9> &declaration, const std::vector<VertexInput> &inputs,
    const std::vector<PixelInputSlot> &pixel_inputs, const std::vector<D3D11_INPUT_ELEMENT_DESC> &layout,
    DWORD instanced_streams, bool clip_planes, const VertexProgram *&result
) {
  auto same_slot = [](const PixelInputSlot &a, const PixelInputSlot &b) {
    return a.index == b.index && a.reg == b.reg && a.semantic == b.semantic;
  };
  for (auto &variant : variants_) {
    if (variant.clip_planes == clip_planes && variant.instanced_streams == instanced_streams &&
        variant.declaration.size() == declaration.size() &&
        memcmp(variant.declaration.data(), declaration.data(), declaration.size() * sizeof(D3DVERTEXELEMENT9)) == 0 &&
        variant.pixel_inputs.size() == pixel_inputs.size() &&
        std::equal(variant.pixel_inputs.begin(), variant.pixel_inputs.end(), pixel_inputs.begin(), same_slot)) {
      // a pairing this build refused once is refused again without translating the program each draw: a game draws
      // it every frame, and translating it each time made the frames slow as well as wrong
      if (!variant.program.shader)
        return D3DERR_INVALIDCALL;
      result = &variant.program;
      return S_OK;
    }
  }

  // the pixel shader's inputs, as the registers the two stages link through
  std::vector<dxbc::SignatureElement> slots;
  slots.reserve(pixel_inputs.size());
  for (const auto &input : pixel_inputs) {
    dxbc::SignatureElement element;
    element.semantic = input.semantic;
    element.index = input.index;
    element.reg = input.reg;
    slots.push_back(element);
  }

  // a refusal is kept as a variant without a shader, so the next draw with the same pairing is refused at once
  auto refuse = [&]() {
    Variant refused;
    refused.declaration = declaration;
    refused.pixel_inputs = pixel_inputs;
    refused.clip_planes = clip_planes;
    refused.instanced_streams = instanced_streams;
    variants_.push_back(std::move(refused));
    return D3DERR_INVALIDCALL;
  };

  TranslatedProgram program;
  std::string reason;
  if (!translate_shader(code_, &inputs, &slots, nullptr, nullptr, nullptr, nullptr, clip_planes, program, reason)) {
    D3D9_REFUSED("D3D9: a draw with this vertex shader is refused: ", reason);
    return refuse();
  }

  if (const char *dump = getenv("MULLION_DXBC_DUMP")) {
    static unsigned dumped_vs = 0;
    std::string path = std::string(dump) + "\\vs" + std::to_string(++dumped_vs) + ".bin";
    if (FILE *file = fopen(path.c_str(), "wb")) {
      fwrite(program.dxbc.data(), 1, program.dxbc.size() * sizeof(DWORD), file);
      fclose(file);
    }
  }

  writes_fog_ = writes_fog_ || program.writes_fog;

  Variant variant;
  variant.program.bindings = program.bindings;
  variant.declaration = declaration;
  variant.pixel_inputs = pixel_inputs;
  variant.clip_planes = clip_planes;
  variant.instanced_streams = instanced_streams;
  HRESULT hr = device->CreateVertexShader(
      program.dxbc.data(), program.dxbc.size() * sizeof(DWORD), nullptr, &variant.program.shader
  );
  // a stream D3D9's SetStreamSourceFreq marks D3DSTREAMSOURCE_INSTANCEDATA advances once per instance, not once per
  // vertex: Direct3D 11 says so on the input layout's slot class, so the layout the declaration made is staged with
  // the class each of its streams has now (Wine visual.c stream_test draws the same declaration with the per-instance
  // data on a different stream from case to case)
  std::vector<D3D11_INPUT_ELEMENT_DESC> staged = layout;
  for (auto &element : staged) {
    if (element.InputSlot < 32 && (instanced_streams & (1u << element.InputSlot))) {
      element.InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
      element.InstanceDataStepRate = 1;
    }
  }
  if (SUCCEEDED(hr) && !staged.empty())
    hr = device->CreateInputLayout(
        staged.data(), (UINT)staged.size(), program.dxbc.data(), program.dxbc.size() * sizeof(DWORD), &variant.program.layout
    );
  if (FAILED(hr)) {
    D3D9_REFUSED("D3D9: the D3D11 device did not take the translated vertex shader: 0x", std::hex, hr);
    return refuse();
  }

  result = &variants_.emplace_back(std::move(variant)).program;
  return S_OK;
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

// the D3D11 pixel shader this program draws through with `alpha` and `fog`, translated the first time a draw uses that
// pair (a test that always passes is no test at all, so it is the same program as one translated with none)
HRESULT
MTLD3D9PixelShader::compiled(
    ID3D11Device *device, const AlphaTest &alpha, const FogState &fog, const TexProjectState &project,
    const BumpEnvState &bump, const ShadowState &shadow, UINT texcoord_slot, bool flat, const PixelProgram *&result,
    bool srgb
) {
  // D3DCMP_ALWAYS never fails, so a test with it is the program without one
  AlphaTest wanted = alpha;
  if (wanted.func == D3DCMP_ALWAYS)
    wanted.enabled = false;
  FogState wanted_fog = fog;
  TexProjectState wanted_project = project;
  const BumpEnvState &wanted_bump = bump;
  const ShadowState wanted_shadow{code_.major < 2 ? 0u : shadow.mask};
  for (const Variant &variant : variants_) {
    if (variant.alpha == wanted && variant.fog == wanted_fog && variant.project == wanted_project &&
        variant.bump == wanted_bump && variant.texcoord_slot == texcoord_slot && variant.flat == flat &&
        variant.srgb == srgb && variant.shadow.mask == (wanted_shadow.mask & variant.program.bindings.samplers)) {
      if (!variant.program.shader)
        return D3DERR_INVALIDCALL;
      result = &variant.program;
      return S_OK;
    }
  }

  // a refusal is kept as a variant without a shader. it names every sampler as read, so its shadow mask is matched
  // whole and a draw with other shadow samplers is translated on its own
  auto refuse = [&]() {
    Variant refused;
    refused.alpha = wanted;
    refused.fog = wanted_fog;
    refused.project = wanted_project;
    refused.bump = wanted_bump;
    refused.shadow.mask = wanted_shadow.mask;
    refused.program.bindings.samplers = ~0u;
    refused.texcoord_slot = texcoord_slot;
    refused.flat = flat;
    refused.srgb = srgb;
    variants_.push_back(std::move(refused));
    return D3DERR_INVALIDCALL;
  };

  TranslatedProgram program;
  std::string reason;
  if (!translate_shader(
          code_, nullptr, nullptr, &wanted, &wanted_fog, &wanted_project, &wanted_bump, false, program, reason,
          texcoord_slot, flat, wanted_shadow.mask, srgb
      )) {
    D3D9_REFUSED("D3D9: a draw with this pixel shader is refused: ", reason);
    return refuse();
  }
  if (const char *dump = getenv("MULLION_DXBC_DUMP")) {
    static unsigned dumped_ps = 0;
    std::string path = std::string(dump) + "\\ps" + std::to_string(++dumped_ps) + ".bin";
    if (FILE *file = fopen(path.c_str(), "wb")) {
      fwrite(program.dxbc.data(), 1, program.dxbc.size() * sizeof(DWORD), file);
      fclose(file);
    }
  }
  Variant variant;
  variant.program.bindings = program.bindings;
  variant.program.inputs.reserve(program.inputs.size());
  for (const auto &element : program.inputs)
    variant.program.inputs.push_back({element.semantic, element.index, element.reg});
  variant.alpha = wanted;
  variant.fog = wanted_fog;
  variant.project = wanted_project;
  variant.bump = wanted_bump;
  variant.shadow.mask = wanted_shadow.mask & program.bindings.samplers;
  variant.texcoord_slot = texcoord_slot;
  variant.flat = flat;
  variant.srgb = srgb;
  HRESULT hr = device->CreatePixelShader(
      program.dxbc.data(), program.dxbc.size() * sizeof(DWORD), nullptr, &variant.program.shader
  );
  if (FAILED(hr)) {
    D3D9_REFUSED("D3D9: the D3D11 device did not take the translated pixel shader: 0x", std::hex, hr);
    return refuse();
  }
  result = &variants_.emplace_back(std::move(variant)).program;
  return S_OK;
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
MTLD3D9Device::SetVertexShader(IDirect3DVertexShader9 *shader) {
  if (shader != vertex_shader_) {
    vertex_shader_ = shader;
    bound_vertex_ = lookup_vertex_shader(shader);
    if (bound_vertex_) {
      // the def instructions a program carries set the constant registers when it is bound, which an application
      // can overwrite with a later SetVertexShaderConstantF (wined3d's shader_apply_def_constants). the translated
      // program reads a def'd constant directly as the immediate, but a relative address reads the constant buffer,
      // which only has the registers' contents (Wine visual.c test_mova's c[a0.x + 3] over the def'd c0 to c6)
      if (bound_vertex_->apply_def_constants(vertex_constants_f_.data(), vertex_constants_i_.data(),
                                    vertex_constants_b_.data()))
        vs_f_dirty_ = vs_i_dirty_ = vs_b_dirty_ = true;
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
  if (count > 256 || start > 256 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(&vertex_constants_f_[start * 4], data, (size_t)count * 4 * sizeof(float));
  if (count)
    vs_f_dirty_ = true;
  if (count && recording_)
    record(StateKey{StateKey::VertexConstantF, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetVertexShaderConstantF(UINT start, float *data, UINT count) {
  if (count > 256 || start > 256 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, &vertex_constants_f_[start * 4], (size_t)count * 4 * sizeof(float));
  return S_OK;
}

HRESULT
MTLD3D9Device::SetVertexShaderConstantI(UINT start, const int *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(&vertex_constants_i_[start * 4], data, (size_t)count * 4 * sizeof(int));
  if (count)
    vs_i_dirty_ = true;
  if (count && recording_)
    record(StateKey{StateKey::VertexConstantI, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetVertexShaderConstantI(UINT start, int *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, &vertex_constants_i_[start * 4], (size_t)count * 4 * sizeof(int));
  return S_OK;
}

HRESULT
MTLD3D9Device::SetVertexShaderConstantB(UINT start, const WINBOOL *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  for (UINT at = 0; at < count; at++)
    vertex_constants_b_[start + at] = data[at] ? TRUE : FALSE;
  if (count)
    vs_b_dirty_ = true;
  if (count && recording_)
    record(StateKey{StateKey::VertexConstantB, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetVertexShaderConstantB(UINT start, WINBOOL *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  for (UINT at = 0; at < count; at++)
    data[at] = vertex_constants_b_[start + at];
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
    bound_pixel_ = lookup_pixel_shader(shader);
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
    memcpy(&pixel_constants_f_[start * 4], data, (size_t)count * 4 * sizeof(float));
  if (count)
    ps_f_dirty_ = true;
  if (count && recording_)
    record(StateKey{StateKey::PixelConstantF, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetPixelShaderConstantF(UINT start, float *data, UINT count) {
  if (count > 256 || start > 256 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, &pixel_constants_f_[start * 4], (size_t)count * 4 * sizeof(float));
  return S_OK;
}

HRESULT
MTLD3D9Device::SetPixelShaderConstantI(UINT start, const int *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(&pixel_constants_i_[start * 4], data, (size_t)count * 4 * sizeof(int));
  if (count)
    ps_i_dirty_ = true;
  if (count && recording_)
    record(StateKey{StateKey::PixelConstantI, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetPixelShaderConstantI(UINT start, int *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  if (count)
    memcpy(data, &pixel_constants_i_[start * 4], (size_t)count * 4 * sizeof(int));
  return S_OK;
}

HRESULT
MTLD3D9Device::SetPixelShaderConstantB(UINT start, const WINBOOL *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  for (UINT at = 0; at < count; at++)
    pixel_constants_b_[start + at] = data[at] ? TRUE : FALSE;
  if (count)
    ps_b_dirty_ = true;
  if (count && recording_)
    record(StateKey{StateKey::PixelConstantB, start, count});
  return S_OK;
}

HRESULT
MTLD3D9Device::GetPixelShaderConstantB(UINT start, WINBOOL *data, UINT count) {
  if (count > 16 || start > 16 - count || (count && !data))
    return D3DERR_INVALIDCALL;
  for (UINT at = 0; at < count; at++)
    data[at] = pixel_constants_b_[start + at];
  return S_OK;
}

} // namespace mullion::d3d9
