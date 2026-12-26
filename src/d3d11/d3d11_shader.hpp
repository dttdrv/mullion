#pragma once

#include "airconv_public.h"
#include "com/com_guid.hpp"
#include "d3d11_device.hpp"
#include "d3d11_device_child.hpp"
#include "d3d11_input_layout.hpp"
#include "d3d11_state_object.hpp"
#include "sha1/sha1_util.hpp"
#include "log/log.hpp"
#include "mullion_tasks.hpp"
#include "mullion_shader_cache.hpp"
#include <variant>

struct MTL_COMPILED_SHADER {
  /**
  NOTE: it's not retained by design
  */
  WMT::Function Function;
};

// a shader blend is its bytes, which have no padding
inline bool
operator==(const SM50_SHADER_BLEND &a, const SM50_SHADER_BLEND &b) {
  return !memcmp(&a, &b, sizeof(a));
}

namespace mullion {
class Shader;
};
typedef mullion::Shader *ManagedShader;

DEFINE_COM_INTERFACE("e95ba1c7-e43f-49c3-a907-4ac669c9fb42", IMTLD3D11Shader)
    : public IUnknown {
  virtual ManagedShader GetManagedShader() = 0;
  // the context's hold on what is bound: without the application's count, which holds the device
  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
  // borrowed through the context's private reference, including a stream-output layout with no program
  struct Interfaces {
    const ID3D11DeviceChild *api;
    IMTLD3D11StreamOutputLayout *stream_output;
  };
  virtual Interfaces GetInterfaces() const = 0;
};

namespace mullion {

class NullD3D10Shader {
public:
  NullD3D10Shader(IUnknown *discard) {}
};

template <typename Interface, typename D3D10Interface = NullD3D10Shader>
class TShaderBase : public MTLD3D11DeviceChild<Interface, IMTLD3D11Shader> {
private:
  ManagedShader shader;
  D3D10Interface d3d10;

public:
  TShaderBase(MTLD3D11Device *device, ManagedShader shader)
      : MTLD3D11DeviceChild<Interface, IMTLD3D11Shader>(device),
        shader(shader),
        d3d10(static_cast<Interface *>(this)) {}

  ~TShaderBase() {}

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) || riid == __uuidof(Interface)) {
      *ppvObject = ref_and_cast<Interface>(this);
      return S_OK;
    }

    if constexpr (!std::is_same<D3D10Interface, NullD3D10Shader>::value) {
      if (riid == __uuidof(ID3D10DeviceChild)
          || riid == __uuidof(typename D3D10Interface::ImplementedInterface)) {
        *ppvObject = ref_and_cast<D3D10Interface>(&d3d10);
        return S_OK;
      }
    }

    if (riid == __uuidof(IMTLD3D11Shader)) {
      *ppvObject = ref_and_cast<IMTLD3D11Shader>(this);
      return S_OK;
    }

    // FIXME: should it really be here?
    if (riid == __uuidof(IMTLD3D11StreamOutputLayout)) {
      return E_NOINTERFACE;
    }

    if (logQueryInterfaceError(__uuidof(Interface), riid)) {
      WARN("D3D11Shader: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  ManagedShader
  GetManagedShader() override {
    return shader;
  }
  IMTLD3D11Shader::Interfaces
  GetInterfaces() const override {
    return {this, nullptr};
  }
};

struct ShaderVariantVertex {
  using this_type = ShaderVariantVertex;
  ManagedInputLayout input_layout_handle;
  uint32_t gs_passthrough;
  bool rasterization_disabled;
  bool clip_distance_varyings;
  bool operator==(const this_type &rhs) const {
    return input_layout_handle == rhs.input_layout_handle &&
           gs_passthrough == rhs.gs_passthrough &&
           rasterization_disabled == rhs.rasterization_disabled &&
           clip_distance_varyings == rhs.clip_distance_varyings;
  }
};

struct ShaderVariantPixel {
  using this_type = ShaderVariantPixel;
  uint32_t sample_mask;
  bool dual_source_blending;
  bool disable_depth_output;
  bool pipeline_statistics = false;
  bool alpha_to_coverage = false;
  bool centered_samples = false;
  bool single_raster_sample = false;
  uint8_t paired_samples = 0;
  uint32_t clip_distances = 0;
  // a target-independent rasterizer's samples, and whether it rasterizes hulls (SM50_SHADER_PSO_PIXEL_SHADER_DATA)
  uint32_t forced_samples = 0;
  bool forced_hull = false;
  bool unorm24_depth = false;
  // its lines are SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's diamond_lines, its triangles' depth bias its depth_bias
  bool diamond_lines = false;
  bool depth_bias = false;
  bool late_tests = false;
  std::array<uint32_t, std::size(SM50_SHADER_PSO_PIXEL_SHADER_DATA{}.pixel_formats)> pixel_formats{};
  std::array<SM50_SHADER_BLEND, std::size(SM50_SHADER_PSO_PIXEL_SHADER_DATA{}.blend)> blend{};
  uint32_t omitted_sampler_emulations = 0;
  bool operator==(const this_type &rhs) const = default;
};

// what stream output adds to a geometry pipeline's two stages: its layout (null for none) and whether this is the
// pass that only counts. and what a pipeline without a geometry shader needs: the input primitive
// (D3D10_SB_PRIMITIVE), and whether its mesh stage passes the primitives on to the rasterizer, lines as quadrilaterals
// or by the diamond rule, and triangles with the depth bias (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA)
struct ShaderVariantStreamOutput {
  using this_type = ShaderVariantStreamOutput;
  IMTLD3D11StreamOutputLayout *layout;
  bool counting;
  uint32_t input_primitive;
  bool pass_through;
  bool quad_lines;
  bool diamond_lines;
  bool depth_bias;
  bool operator==(const this_type &rhs) const = default;
};

struct ShaderVariantTessellationVertexHull {
  using this_type = ShaderVariantTessellationVertexHull;
  ManagedInputLayout input_layout_handle;
  ManagedShader vertex_shader_handle;
  SM50_INDEX_BUFFER_FORMAT index_buffer_format;
  uint32_t max_potential_tess_factor;
  uint32_t mesh_vertex_size;
  // the geometry shader that runs after the domain shader, in its mesh stage (null for none), and the most
  // threadgroups a mesh grid may have (0 when the device tells none)
  ManagedShader geometry_shader_handle;
  uint32_t max_mesh_threadgroups;
  // stream output's layout and pass, which the geometry shader or its place has (dxbc::tessellation_geometry)
  ShaderVariantStreamOutput stream_output;
  bool operator==(const this_type &rhs) const = default;
};

struct ShaderVariantTessellationDomain {
  using this_type = ShaderVariantTessellationDomain;
  ManagedShader hull_shader_handle;
  uint32_t max_potential_tess_factor;
  uint32_t mesh_vertex_size;
  bool rasterization_disabled;
  ManagedShader geometry_shader_handle;
  uint32_t max_mesh_threadgroups;
  bool clip_distance_varyings;
  ShaderVariantStreamOutput stream_output;
  bool operator==(const this_type &rhs) const = default;
};

struct ShaderVariantGeometryVertex {
  using this_type = ShaderVariantGeometryVertex;
  ManagedInputLayout input_layout_handle;
  ManagedShader geometry_shader_handle; // null for stream output alone
  SM50_INDEX_BUFFER_FORMAT index_buffer_format;
  bool strip_topology;
  ShaderVariantStreamOutput stream_output;
  bool operator==(const this_type &rhs) const = default;
};

// what a target-independent rasterizer's mesh stage takes of the pixel shader (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's
// conservative members): it passes the vertex shader's primitives on conservatively, as hulls or not, and blends the
// shader's inputs as it interpolates them
struct ShaderVariantConservative {
  using this_type = ShaderVariantConservative;
  bool on = false;
  bool hull = false;
  bool barycentrics = false;
  uint32_t flat_inputs = 0;
  uint32_t noperspective_inputs = 0;
  bool operator==(const this_type &rhs) const = default;
};

// a variant of the geometry shader, or of the vertex shader itself for stream output alone
struct ShaderVariantGeometry {
  using this_type = ShaderVariantGeometry;
  ManagedShader vertex_shader_handle;
  bool strip_topology;
  ShaderVariantStreamOutput stream_output;
  bool pipeline_statistics;
  bool clip_distance_varyings;
  ShaderVariantConservative conservative{};
  bool operator==(const this_type &rhs) const = default;
};

struct ShaderVariantDefault {
  using this_type = ShaderVariantDefault;
  bool operator==(const this_type &rhs) const { return true; }
};

using ShaderVariant =
    std::variant<ShaderVariantDefault, ShaderVariantVertex, ShaderVariantPixel,
                 ShaderVariantTessellationVertexHull,
                 ShaderVariantTessellationDomain,
                 ShaderVariantGeometryVertex, ShaderVariantGeometry>;

class CompiledShader : public ThreadpoolWork {
public:
  virtual ~CompiledShader() {};
  /**
  return false if it's not ready
   */
  virtual bool GetShader(MTL_COMPILED_SHADER *pShaderData) = 0;
};

// the converter handle stays 64 bits even in a 32-bit guest
struct ShaderSource {
  sm50_shader_t parsed{};
  std::string bytes;

  ShaderSource() = default;
  ShaderSource(const ShaderSource &) = delete;
  ShaderSource(ShaderSource &&other) noexcept
      : parsed(std::exchange(other.parsed, sm50_shader_t{})), bytes(std::move(other.bytes)) {}
  ~ShaderSource() {
    if (parsed)
      SM50Destroy(parsed);
  }
};

class Shader {
  ShaderReflection info_;
  uint64_t uav_writes_ = 0;
  uint64_t uav_loads_ = 0;

protected:
  ShaderSource source_;
  Shader(ShaderReflection &&info, ShaderSource &&source);

public:
  virtual ~Shader() = default;
  virtual sm50_shader_t handle() = 0;

  void
  retire_compute_source() {
    ShaderSource retired(std::move(source_));
  }

  const MTL_SHADER_REFLECTION &
  reflection() const {
    return info_.reflection;
  }
  uint64_t
  uav_writes() const {
    return uav_writes_;
  }
  uint64_t
  uav_loads() const {
    return uav_loads_;
  }
  const MTL_SM50_SHADER_ARGUMENT *
  constant_buffers_info() const {
    return info_.arguments.data();
  }
  const MTL_SM50_SHADER_ARGUMENT *
  arguments_info() const {
    return info_.arguments.data() + info_.reflection.NumConstantBuffers;
  }
  virtual CompiledShader *get_shader(ShaderVariant variant) = 0;
  static constexpr uint32_t kPixelSamplerEmulations = SM50_SHADER_FLAG_NO_MINMAX_FILTER |
                                                      SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO |
                                                      SM50_SHADER_FLAG_NO_BIASED_ANISO;

  CompiledShader *
  get_pixel_shader(ShaderVariantPixel variant, std::span<const WMTPixelFormat> formats, IMTLD3D11BlendState *blend,
                   uint32_t sampler_emulations) {
    variant.omitted_sampler_emulations = kPixelSamplerEmulations & ~sampler_emulations;
    variant.pixel_formats = PixelShaderOutputFormats(reflection().PixelShader, formats, variant.dual_source_blending);
    WMTRenderPipelineBlendInfo targets{};
    for (unsigned i = 0; i < formats.size(); i++)
      targets.colors[i].pixel_format = formats[i];
    variant.blend = blend->SetupMetalPipelineDescriptor(&targets, formats.size(), reflection().PSValidRenderTargets);
    // the pixel shader makes the coverage where Metal does not (IMTLD3D11BlendState::SetupMetalPipelineDescriptor)
    variant.alpha_to_coverage &= !reflection().PixelShader.HasCoverageOutput && !formats.empty() &&
                                 (IsIntegerFormat(WMTPixelFormat(ORIGINAL_FORMAT(formats[0]))) || variant.blend[0].blend);
    return get_shader(variant);
  }
  virtual const Sha1Digest& sha1() = 0;
  virtual void dump() = 0;

  virtual WMT::Reference<WMT::DispatchData> find_cached_variant(Sha1Digest &key) = 0;
  virtual void update_cached_variant(Sha1Digest &key, WMT::DispatchData data) = 0;
};

template <typename Variant>
std::unique_ptr<CompiledShader>
CreateVariantShader(MTLD3D11Device *, ManagedShader, Variant);

} // namespace mullion

namespace std {
template <> struct hash<mullion::ShaderVariant> {
  size_t operator()(const mullion::ShaderVariant &v) const noexcept {
    return v.index(); // FIXME:
  };
};
} // namespace std
