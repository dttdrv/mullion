// a game's vertex or pixel shader: the d3dbc program it was made from and the version its first token names. the
// D3D11 shader it draws through is made at the draw, not here, because its input signature is the vertex format the
// draw reads (D3D9 gives a shader its inputs by register; which semantics those registers carry is the FVF's or the
// declaration's, which the device does not know when the shader is made).
#pragma once
#include "d3d9_common.hpp"
#include "d3d9_constants.hpp"
#include "util_hash.hpp"
#include <array>
#include <compare>
#include <map>
#include <mutex>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace mullion::d3d9 {

using StreamFrequencies = std::array<UINT, 16>;
inline constexpr UINT kStreamFlags = D3DSTREAMSOURCE_INSTANCEDATA | D3DSTREAMSOURCE_INDEXEDDATA;

// declarations and cached programs share each live value. a draw borrows it without taking the pool lock.
template <typename T, typename Less = std::less<T>> class Interned {
  using Values = std::map<T, size_t, Less>;
  struct Pool {
    std::mutex mutex;
    Values values;
  };
  static Pool &
  pool() {
    static Pool shared;
    return shared;
  }
  typename Values::iterator entry_;

public:
  Interned() : Interned(T{}) {}
  explicit Interned(T value) {
    auto &shared = pool();
    std::lock_guard lock(shared.mutex);
    entry_ = shared.values.try_emplace(std::move(value), 0).first;
    ++entry_->second;
  }
  Interned(const Interned &other) : entry_(other.entry_) {
    std::lock_guard lock(pool().mutex);
    ++entry_->second;
  }
  Interned &
  operator=(Interned other) {
    std::swap(entry_, other.entry_);
    return *this;
  }
  ~Interned() {
    auto &shared = pool();
    std::lock_guard lock(shared.mutex);
    if (--entry_->second == 0)
      shared.values.erase(entry_);
  }
  const T &
  operator*() const {
    return entry_->first;
  }
  const T *
  operator->() const {
    return &entry_->first;
  }
  size_t
  hash() const {
    return std::hash<const T *>{}(&entry_->first);
  }
  bool operator==(const Interned &) const = default;

  struct Hash {
    size_t
    operator()(const Interned &value) const {
      return value.hash();
    }
  };
};

struct VertexElementsLess {
  static_assert(std::has_unique_object_representations_v<D3DVERTEXELEMENT9>);
  bool
  operator()(const std::vector<D3DVERTEXELEMENT9> &a, const std::vector<D3DVERTEXELEMENT9> &b) const {
    if (a.size() != b.size())
      return a.size() < b.size();
    return !a.empty() && memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) < 0;
  }
};
using VertexElements = Interned<std::vector<D3DVERTEXELEMENT9>, VertexElementsLess>;

// the parameter count a shader model 1 instruction's opcode carries (d3d9_shader_translator.cpp's own table)
UINT sm1_instruction_tokens(UINT opcode, UINT minor);

// a d3dbc program of D3D9's: its tokens, whether it is a pixel shader's, and the version that names it
struct ShaderCode {
  std::vector<DWORD> tokens;
  bool pixel = false;
  UINT major = 0;
  UINT minor = 0;

  bool operator==(const ShaderCode &other) const {
    return pixel == other.pixel && major == other.major && minor == other.minor && tokens == other.tokens;
  }
};

// reads the version a d3dbc program starts with and checks that the program is one this build reads: a version token
// of a vertex or pixel shader, and a stream whose instructions end at D3DSIO_END. false for a program that is not,
// which CreateVertexShader and CreatePixelShader refuse as D3D9 does
bool read_shader_code(const DWORD *code, ShaderCode &out);

// D3D9's alpha test as a pixel shader carries it: whether D3DRS_ALPHATESTENABLE is on, and the comparison
// D3DRS_ALPHAFUNC names. Direct3D 11 has no alpha test of its own, so a program translated with one enabled ends every
// pixel with the comparison and a discard; the reference (D3DRS_ALPHAREF) is a per-draw value, so the program reads it
// from a constant buffer of its own (register b3) rather than carrying it
struct AlphaTest {
  bool enabled = false;
  DWORD func = D3DCMP_ALWAYS;

  bool operator==(const AlphaTest &) const = default;
};

// D3D9 fog applied after a pixel program (Microsoft Learn, D3DRS_FOGENABLE / FOGTABLEMODE / FOGVERTEXMODE). Metal and
// D3D11 have no fixed fog, so a translated pixel program with fog ends by blending the fog colour. Table fog and
// vertex-Z fog read the coordinate DeviceState::fog_coordinate decides, which is constants and not part of the
// program; a foggy vertex shader's oFog, or a fixed-function vertex's specular alpha, is the blend factor itself;
// FOGENABLE with no mode and no fog output fully fogs the pixel (Wine visual.c fog_with_shader_test)
enum class FogSource : UINT { None = 0, Table = 1, VertexZ = 2, FogCoord = 3, Full = 4, Specular = 5 };

struct FogState {
  FogSource source = FogSource::None;
  DWORD mode = D3DFOG_NONE; // D3DFOG_EXP / EXP2 / LINEAR for Table and VertexZ
  UINT specular_slot = 0;   // the interpolator COLOR1 arrives in, for Specular

  bool operator==(const FogState &) const = default;
  bool enabled() const { return source != FogSource::None; }
};

// D3DTSS_TEXTURETRANSFORMFLAGS PROJECTED: ps_1.x `tex` divides by the Nth texcoord component before sampling
// (COUNT2→.y, COUNT3→.z, COUNT4 / PROJECTED-alone / 0xffffffff→.w). 0 means no divide.
// force_alpha_one: Metal/D3D11 two-channel SNORM views return B=A=0; D3D9 V8U8/V16U16 sample with B=A=1.
struct TexProjectState {
  UINT divide_component = 0; // 0 = off, else 1..3 selecting y/z/w
  UINT force_alpha_one = 0;
  UINT cube = 0;
  UINT volume = 0;

  bool operator==(const TexProjectState &) const = default;
};

// the bump-environment matrix of each texture stage (D3DTSS_BUMPENVMAT00/01/10/11) and the luminance scale and offset
// D3DTSS_BUMPENVLSCALE / LOFFSET carry. ps_1.x `bem` and `texbem` offset a coordinate by the matrix times a source's
// red and green, so a stage's values are part of what the translated program means and of its variant
struct BumpEnvState {
  static constexpr UINT kStages = 8;
  float matrix[kStages][4] = {}; // m00, m01, m10, m11
  float lscale[kStages] = {};
  float loffset[kStages] = {};

  // by its bytes, so a NaN a game sets equals itself
  bool operator==(const BumpEnvState &other) const {
    return !memcmp(this, &other, sizeof(*this));
  }
};

// what a pixel shader is translated for besides its program: each combination a draw uses is a program of its own
struct PixelVariant {
  AlphaTest alpha; // off for D3DCMP_ALWAYS, which never fails
  FogState fog;
  UINT texcoord_slot = 3;
  bool flat = false;
  // D3DRS_SRGBWRITEENABLE done by the program (d3d9_device_draw.cpp prepare_draw)
  bool srgb = false;
  // the stages whose bound texture is a depth-stencil one (D3DFMT_D16, D24S8, D32, ...), a bit each: Direct3D 9
  // comparison-samples a depth texture, and a pixel shader's tex, texld and texldp answer the comparison, not the texel
  // (Microsoft Learn, "Shadow maps and depth buffers"; Wine wined3d ps_compile_args sets the shadow bit for every
  // sampler a depth format is bound to, and its GLSL backend samples it through sampler2DShadow, whose LEQUAL test
  // answers 1.0 when the reference is at most the texel's depth). the reference is the coordinate's third component,
  // divided by the fourth for a projected sample
  UINT shadow = 0;
  // the texture stage state a ps_1.x program is translated with; a later model reads none of it
  struct Stages {
    TexProjectState project;
    BumpEnvState bump;
    bool operator==(const Stages &) const = default;
  };
  std::optional<Stages> stages;

  bool operator==(const PixelVariant &) const = default;

  // drops what names a stage the program does not sample
  void
  keep_sampled(UINT sampled) {
    shadow &= sampled;
    if (stages) {
      stages->project.force_alpha_one &= sampled;
      stages->project.cube &= sampled;
      stages->project.volume &= sampled;
    }
  }

  struct Hash {
    size_t operator()(const PixelVariant &variant) const;
  };
};

// the register a pixel shader reads one of its inputs at: the compiled programs link the two stages by register (a
// varying is named after its register and component), so a vertex shader has to write each output where the pixel
// shader it draws with reads it
struct PixelInputSlot {
  std::string semantic;
  UINT index = 0;
  UINT reg = 0;

  auto operator<=>(const PixelInputSlot &) const = default;
};
using PixelInputs = Interned<std::vector<PixelInputSlot>>;

inline constexpr UINT kFloatSlot = 0, kIntSlot = 1, kBoolSlot = 2;
inline constexpr UINT kAlphaSlot = 3, kClipSlot = 3, kViewportSlot = 4;

struct ShaderBindings {
  UINT samplers = 0;
  UINT buffers = 0;
  // one past the highest float register the program reads, every register when it indexes them by a0 or aL
  UINT floats = 0;
  // the samplers declared as cubes and as volumes: every other one is 2D
  UINT cubes = 0;
  UINT volumes = 0;

  bool reads(UINT slot) const { return (buffers & (1u << slot)) != 0; }
};

// a draw borrows the selected program from the shader's variant cache until it binds the D3D11 objects.
struct VertexProgram {
  ComPtr<ID3D11VertexShader> shader;
  ComPtr<ID3D11InputLayout> layout;
  ShaderBindings bindings;
};

struct PixelProgram {
  ComPtr<ID3D11PixelShader> shader;
  PixelInputs inputs;
  ShaderBindings bindings;
};

// what a vertex shader is translated for besides its program
template <typename Layout, typename Inputs> struct VertexSignature {
  Layout declaration;
  Inputs pixel_inputs;
  // the setting of each per-instance stream the declaration reads, 0 for any other
  StreamFrequencies instanced_streams{};
  bool clip_planes = false;

  template <typename L, typename I>
  bool
  operator==(const VertexSignature<L, I> &other) const {
    return declaration == other.declaration && pixel_inputs == other.pixel_inputs &&
           instanced_streams == other.instanced_streams && clip_planes == other.clip_planes;
  }
};
using VertexVariant = VertexSignature<const VertexElements &, const PixelInputs &>;
using VertexKey = VertexSignature<VertexElements, PixelInputs>;

struct VertexHash {
  using is_transparent = void;
  template <typename L, typename I>
  size_t
  operator()(const VertexSignature<L, I> &variant) const {
    HashState state;
    state.add(variant.declaration.hash());
    state.add(variant.pixel_inputs.hash());
    for (const UINT setting : variant.instanced_streams)
      state.add(setting);
    state.add(variant.clip_planes);
    return state;
  }
};

// one vertex declaration element, as the vertex shader sees it: the input register it feeds and what it means
struct VertexInput {
  UINT reg = 0;
  UINT usage = 0; // D3DDECLUSAGE_*
  UINT usage_index = 0;
  UINT mask = 0xF; // the components the element carries
  UINT type = 0;   // the element's D3DDECLTYPE: the integer ones are read as floats (d3d9_shader_translator.cpp)
};

// what the device asks a vertex shader of this build for: the D3D11 pipeline it draws with through a declaration, and
// with or without the user clip planes' distances (a draw under D3DRS_CLIPPLANEENABLE binds the planes at b3)
struct IMTLD3D9VertexShader {
  virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
  virtual ULONG STDMETHODCALLTYPE Release() = 0;
  virtual HRESULT compiled(
      ID3D11Device *device, const VertexVariant &variant, const std::vector<VertexInput> &inputs,
      const std::vector<D3D11_INPUT_ELEMENT_DESC> &layout, const VertexProgram *&result
  ) = 0;
  // whether the program writes oFog, which selects FogSource::FogCoord when FOGTABLEMODE is NONE
  virtual bool writes_fog() = 0;
  // the program's shader model: the vs_1_1 no-oFog reference quirk differs from vs_2_0 and above
  virtual UINT major() = 0;
  // SetVertexShader holds a private reference so the public count is unchanged (Wine device.c) while the object
  // survives a public Release that leaves it bound (Wine visual.c alphatest_test Releases then draws)
  virtual void incRef() = 0;
  virtual void decRef() = 0;
  // the def instructions the program carries, in the constant register file binding it sets (wined3d applies a
  // shader's def constants when it is bound, so a relative address reads them from the constant buffer it reads)
  virtual void apply_def_constants(ShaderConstants &constants) = 0;
};

// and what it asks a pixel shader for: the D3D11 pixel shader its program is translated to, for the alpha test and fog
// the draw is made under (each combination is a different program, and all are kept)
struct IMTLD3D9PixelShader {
  virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
  virtual ULONG STDMETHODCALLTYPE Release() = 0;
  virtual UINT major() = 0;
  virtual HRESULT compiled(ID3D11Device *device, PixelVariant variant, const PixelProgram *&result) = 0;
  virtual void incRef() = 0;
  virtual void decRef() = 0;
};

// Set*Shader must recognise a Mullion shader without calling through its public vtbl (Wine device.c replaces lpVtbl
// with 0xdeadbeef and still expects SetPixelShader to succeed)
void register_vertex_shader(IDirect3DVertexShader9 *iface, IMTLD3D9VertexShader *impl);
void unregister_vertex_shader(IDirect3DVertexShader9 *iface);
void register_pixel_shader(IDirect3DPixelShader9 *iface, IMTLD3D9PixelShader *impl);
void unregister_pixel_shader(IDirect3DPixelShader9 *iface);

extern const IID IID_IMTLD3D9VertexShader;
extern const IID IID_IMTLD3D9PixelShader;

class MTLD3D9VertexShader final : private Object9, public IDirect3DVertexShader9, public IMTLD3D9VertexShader {
public:
  MTLD3D9VertexShader(IDirect3DDevice9 *device, ShaderCode code, bool counted_device = true);
  ~MTLD3D9VertexShader() override {
    unregister_vertex_shader(static_cast<IDirect3DVertexShader9 *>(this));
  }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  // Wine d3d9 shader: public 0→1 takes the device reference again; 1→0 gives it back while the object may still be
  // bound (wined3d / our private Set*Shader hold)
  ULONG STDMETHODCALLTYPE AddRef() override {
    const ULONG previous = public_references();
    const ULONG now = Object9::AddRef();
    if (previous == 0 && now == 1)
      device_ref_.attach(device_, counted_device_);
    return now;
  }
  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }
  void on_last_reference() override { device_ref_.detach(); }
  void incRef() override { Object9::AddRefPrivate(); }
  void decRef() override { Object9::ReleasePrivate(); }

  // IDirect3DVertexShader9
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE GetFunction(void *data, UINT *size) override;

  // IMTLD3D9VertexShader: the D3D11 vertex shader and input layout this program draws with through a declaration,
  // translated the first time a draw uses the pair and kept for every draw after it
  HRESULT compiled(
      ID3D11Device *device, const VertexVariant &variant, const std::vector<VertexInput> &inputs,
      const std::vector<D3D11_INPUT_ELEMENT_DESC> &layout, const VertexProgram *&result
  ) override;
  bool writes_fog() override {
    return writes_fog_;
  }
  UINT major() override {
    return code_.major;
  }
  // the def instructions the program carries, in the constant register file binding it sets (wined3d applies a
  // shader's def constants when it is bound, so a relative address reads them from the constant buffer it reads)
  void
  apply_def_constants(ShaderConstants &constants) override {
    // D3DSIO_DEF, D3DSIO_DEFI, D3DSIO_DEFB, D3DSIO_END, D3DSIO_COMMENT (d3d9types.h)
    constexpr UINT kDef = 81, kDefi = 48, kDefb = 47, kEnd = 0xFFFF, kComment = 0xFFFE;
    const DWORD *tokens = code_.tokens.data();
    const UINT count = (UINT)code_.tokens.size();
    for (UINT at = 1; at < count;) {
      const DWORD token = tokens[at];
      const UINT opcode = token & 0xFFFF;
      if (opcode == kEnd)
        break;
      if (opcode == kComment) {
        at += 1 + ((token >> 16) & 0x7FFF);
        continue;
      }
      // shader model 1 counts no length: the opcode's own count is what its instruction carries
      const UINT length = (token >> 24) & 0xF ? (token >> 24) & 0xF : sm1_instruction_tokens(opcode, code_.minor);
      if (at + 1 + length > count)
        break;
      if (length >= 5) {
        const UINT reg = tokens[at + 1] & D3DSP_REGNUM_MASK;
        if (opcode == kDef) { // c# with the four floats the program carries
          float value[4];
          memcpy(value, &tokens[at + 2], sizeof(value));
          constants.floats.write(reg, value, 1);
        } else if (opcode == kDefi) {
          int32_t value[4];
          memcpy(value, &tokens[at + 2], sizeof(value));
          constants.ints.write(reg, value, 1);
        } else if (opcode == kDefb) {
          const WINBOOL value = tokens[at + 2] ? TRUE : FALSE;
          constants.bools.write(reg, &value, 1);
        }
      }
      at += 1 + (opcode == kComment ? 0 : length);
    }
  }

private:
  // the device that made the shader is held through a private reference (DeviceChildRef), so a shader kept after the
  // application released its device still has one to answer GetDevice with
  IDirect3DDevice9 *device_ = nullptr;
  DeviceChildRef device_ref_;
  ShaderCode code_;
  // false for the device's own passthrough shader: the device holds that object, so it must not count the device
  bool counted_device_ = true;

  // a refused variant is kept without a shader. a game draws it every frame, and translating it each time made the
  // frames slow as well as wrong
  std::unordered_map<VertexKey, VertexProgram, VertexHash, std::equal_to<>> variants_;
  VertexProgram translate(
      ID3D11Device *device, const VertexVariant &variant, const std::vector<VertexInput> &inputs,
      const std::vector<D3D11_INPUT_ELEMENT_DESC> &layout
  );
  DeviceResourceRef resources_{counted_device_ ? device_ : nullptr, this};

public:
  void discard_device() { variants_.clear(); }
  bool writes_fog_ = false;
};

class MTLD3D9PixelShader final : private Object9, public IDirect3DPixelShader9, public IMTLD3D9PixelShader {
public:
  MTLD3D9PixelShader(IDirect3DDevice9 *device, ShaderCode code, bool counted_device = true)
      : device_(device), device_ref_(device, counted_device),
        code_(std::move(code)), counted_device_(counted_device) {
    register_pixel_shader(static_cast<IDirect3DPixelShader9 *>(this), this);
  }
  ~MTLD3D9PixelShader() override {
    unregister_pixel_shader(static_cast<IDirect3DPixelShader9 *>(this));
  }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  ULONG STDMETHODCALLTYPE AddRef() override {
    const ULONG previous = public_references();
    const ULONG now = Object9::AddRef();
    if (previous == 0 && now == 1)
      device_ref_.attach(device_, counted_device_);
    return now;
  }
  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }
  void on_last_reference() override { device_ref_.detach(); }
  void incRef() override { Object9::AddRefPrivate(); }
  void decRef() override { Object9::ReleasePrivate(); }

  // IDirect3DPixelShader9
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE GetFunction(void *data, UINT *size) override;

  UINT major() override {
    return code_.major;
  }

  // IMTLD3D9PixelShader: the D3D11 pixel shader this program draws through, translated the first time a draw uses it
  // with that variant, and kept for every draw after it
  HRESULT compiled(ID3D11Device *device, PixelVariant variant, const PixelProgram *&result) override;

private:
  IDirect3DDevice9 *device_ = nullptr;
  DeviceChildRef device_ref_;
  ShaderCode code_;
  // false for the device's own passthrough shader: the device holds that object, so it must not count the device
  bool counted_device_ = true;
  // a refused variant is kept without a shader, as a vertex shader's is
  std::unordered_map<PixelVariant, PixelProgram, PixelVariant::Hash> variants_;
  // the stages the program samples: every stage until a translation has read it
  UINT sampled_ = ~0u;
  PixelProgram translate(ID3D11Device *device, const PixelVariant &variant);
  DeviceResourceRef resources_{counted_device_ ? device_ : nullptr, this};

public:
  void discard_device() { variants_.clear(); }
};

} // namespace mullion::d3d9
