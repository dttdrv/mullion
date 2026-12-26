#include "d3d11_shader.hpp"
#include "Metal.hpp"
#include "airconv_public.h"
#include "config/config.hpp"
#include "mullion_info.hpp"
#include "d3d11_input_layout.hpp"
#include "sha1/sha1_util.hpp"
#include <mutex>

namespace mullion {

Shader::Shader(ShaderReflection &&info, ShaderSource &&source) : info_(std::move(info)), source_(std::move(source)) {
  if (!info_.reflection.UAVSlotMask)
    return;
  for (const auto &arg : info_.arguments) {
    if (arg.Type != SM50BindingType::UAV || arg.SM50BindingSlot >= D3D11_1_UAV_SLOT_COUNT)
      continue;
    // append and consume modify the counter even when the data is only read
    if (arg.Flags & (MTL_SM50_SHADER_ARGUMENT_WRITE_ACCESS | MTL_SM50_SHADER_ARGUMENT_UAV_COUNTER))
      uav_writes_ |= uint64_t(1) << arg.SM50BindingSlot;
    if (arg.Flags & MTL_SM50_SHADER_ARGUMENT_LOAD_ACCESS)
      uav_loads_ |= uint64_t(1) << arg.SM50BindingSlot;
  }
}

SM50_SHADER_FLAG
getGlobalShaderFlag(MTLD3D11Device *pDevice) {
  static const SM50_SHADER_FLAG shader_flag = [&] {
    auto flag = GPUShaderFlags(pDevice->GetMullionDevice().device());
    flag |= SM50_SHADER_FLAG_RESIDENT_FIRST_ROW;
    if (!Config::getInstance().getOption<bool>("d3d11.sampleNaNToZero", true))
      flag = SM50_SHADER_FLAG(flag & ~SM50_SHADER_FLAG_SAMPLE_NAN_TO_ZERO);
    if (Config::getInstance().getOption<bool>("d3d11.defuseFma", false))
      flag |= SM50_SHADER_FLAG_DEFUSE_FMA;
    return flag;
  }();
  return shader_flag;
};

using LibraryData = WMT::Reference<WMT::DispatchData>;

enum class Conversion { Variants, Compute };

template <typename Proc, Conversion kind>
class GeneralShaderCompileTask : public CompiledShader {
public:
  GeneralShaderCompileTask(MTLD3D11Device *pDevice, ManagedShader shader,
                           Proc &&proc, std::string func_name, const Sha1Digest& variant_digest)
      : CompiledShader(), proc(std::forward<Proc>(proc)), func_name(std::move(func_name)), device_(pDevice),
        shader_(shader), variant_digest_(variant_digest) {
    sm50_common.type = SM50_SHADER_COMMON;
    sm50_common.metal_version = (SM50_SHADER_METAL_VERSION)pDevice->GetMullionDevice().metalVersion();
    sm50_common.flags = getGlobalShaderFlag(pDevice);
    sm50_common.simd_width = 0; // DXBC has no wave operations
    sm50_common.next = nullptr;
  }

  bool GetShader(MTL_COMPILED_SHADER *pShaderData) final {
    if (!GetIsDone())
      return false;
    *pShaderData = {function_};
    return true;
  }

  ThreadpoolWork *
  RunThreadpoolWork() {
    auto pool = WMT::MakeAutoreleasePool();
    auto load = [&](WMT::DispatchData data) {
      WMT::Reference<WMT::Error> error;
      auto library = device_->GetMTLDevice().newLibrary(data, error);
      if (!library) {
        ERR("Failed to load ", func_name, ": ", error ? error.description().getUTF8String() : "no library");
        return false;
      }
      function_ = library.newFunction(func_name.c_str());
      if (!function_) {
        ERR("No Metal function named ", func_name);
        return false;
      }
      return true;
    };

    auto cached = shader_->find_cached_variant(variant_digest_);
    if (!cached || !load(cached)) {
      if (auto data = proc(func_name.c_str(), &sm50_common)) {
        if (load(data))
          shader_->update_cached_variant(variant_digest_, data);
        else
          shader_->dump();
      }
    }
    // compute has one variant, already installed in the device cache before submission
    if constexpr (kind == Conversion::Compute)
      shader_->retire_compute_source();
    return this;
  }

private:
  SM50_SHADER_COMMON_DATA sm50_common;
  Proc proc;
  std::string func_name;
  MTLD3D11Device *device_;
  ManagedShader shader_;
  Sha1Digest variant_digest_;
  WMT::Reference<WMT::Function> function_;
};

template <typename Compile>
static LibraryData
compile(Compile &&run) {
  SM50ShaderBitcode bitcode;
  sm50_error_t error = nullptr;
  if (!run(&bitcode, &error))
    return bitcode.take();
  ERR("Failed to compile shader: ", SM50GetErrorMessageString(error));
  SM50FreeError(error);
  return {};
}

// the task that compiles a variant of `shader`, which `h` has hashed: its function is named by the stage's prefix and
// the two digests
template <Conversion kind = Conversion::Variants, typename Proc>
static std::unique_ptr<CompiledShader>
compile_task(MTLD3D11Device *pDevice, ManagedShader shader, const char *prefix, Sha1HashState &h, Proc &&proc) {
  auto digest = h.final();
  auto name = prefix + shader->sha1().string().substr(0, 8) + "_" + digest.string();
  return std::make_unique<GeneralShaderCompileTask<Proc, kind>>(pDevice, shader, std::move(proc), std::move(name), digest);
}

template <>
std::unique_ptr<CompiledShader>
CreateVariantShader(MTLD3D11Device *pDevice, ManagedShader shader,
                    ShaderVariantVertex variant) {
  Sha1HashState h;
  h.update(getGlobalShaderFlag(pDevice));
  h.update(variant.gs_passthrough);
  h.update(variant.rasterization_disabled);
  h.update(variant.clip_distance_varyings);
  if (variant.input_layout_handle)
    h.update(variant.input_layout_handle->sha1());

  auto proc = [=](const char *func_name, SM50_SHADER_COMMON_DATA *common) -> LibraryData {
    if (shader->reflection().VertexID)
      common->flags |= SM50_SHADER_FLAG_BOUND_VERTEX_BASE;
    SM50_SHADER_IA_INPUT_LAYOUT_DATA data_ia_layout{};
    SM50_SHADER_GS_PASS_THROUGH_DATA data_gs_passthrough;
    data_gs_passthrough.type = SM50_SHADER_GS_PASS_THROUGH;
    data_gs_passthrough.DataEncoded = variant.gs_passthrough;
    data_gs_passthrough.RasterizationDisabled = variant.rasterization_disabled;
    data_gs_passthrough.ClipDistanceVaryings = variant.clip_distance_varyings;
    data_gs_passthrough.CullDistanceVaryings = false;
    data_gs_passthrough.next = common;
    if (variant.input_layout_handle) {
      data_gs_passthrough.next = &data_ia_layout;
      data_ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
      data_ia_layout.next = common;
      data_ia_layout.slot_mask = variant.input_layout_handle->input_slot_mask();
      data_ia_layout
          .num_elements = variant.input_layout_handle->input_layout_element(
          (MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC **)&data_ia_layout.elements);
    }

    auto handle = shader->handle();
    if (!handle)
      return {};
    return compile([&](auto bitcode, auto error) {
      return SM50Compile(handle, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data_gs_passthrough, func_name, bitcode, error);
    });
  };
  return compile_task(pDevice, shader, "vs_", h, std::move(proc));
};

template <>
std::unique_ptr<CompiledShader>
CreateVariantShader(MTLD3D11Device *pDevice, ManagedShader shader,
                    ShaderVariantPixel variant) {
  Sha1HashState h;
  h.update(getGlobalShaderFlag(pDevice));
  h.update(variant.sample_mask);
  h.update(variant.dual_source_blending);
  h.update(variant.disable_depth_output);
  h.update(variant.pixel_formats);
  h.update(variant.pipeline_statistics);
  h.update(variant.alpha_to_coverage);
  h.update(variant.centered_samples);
  h.update(variant.single_raster_sample);
  h.update(variant.paired_samples);
  h.update(variant.clip_distances);
  h.update(variant.forced_samples);
  h.update(variant.forced_hull);
  h.update(variant.unorm24_depth);
  h.update(variant.diamond_lines);
  h.update(variant.depth_bias);
  h.update(variant.late_tests);
  h.update(variant.blend);
  h.update(variant.omitted_sampler_emulations);

  auto proc = [=](const char *func_name, SM50_SHADER_COMMON_DATA *common) -> LibraryData {
    SM50_SHADER_PSO_PIXEL_SHADER_DATA data{};
    data.type = SM50_SHADER_PSO_PIXEL_SHADER;
    auto specialized_common = *common;
    specialized_common.flags |= static_cast<SM50_SHADER_FLAG>(variant.omitted_sampler_emulations);
    data.next = &specialized_common;
    data.sample_mask = variant.sample_mask;
    data.dual_source_blending = variant.dual_source_blending;
    data.disable_depth_output = variant.disable_depth_output;
    std::copy(variant.pixel_formats.begin(), variant.pixel_formats.end(), data.pixel_formats);
    data.pipeline_statistics = variant.pipeline_statistics;
    data.alpha_to_coverage = variant.alpha_to_coverage;
    data.centered_samples = variant.centered_samples;
    data.single_raster_sample = variant.single_raster_sample;
    data.paired_samples = variant.paired_samples;
    data.clip_distances = variant.clip_distances;
    data.cull_distances = 0;
    data.cull_depth = false;
    std::copy(variant.blend.begin(), variant.blend.end(), data.blend);
    data.depth_bounds = false;
    data.late_tests = variant.late_tests;
    data.conservative = variant.forced_samples != 0;
    data.conservative_hull = variant.forced_hull;
    data.forced_samples = variant.forced_samples;
    data.coarse_shading = false;
    data.shading_rate_varying = 0;
    data.quad_lines = false;
    data.unorm24_depth = variant.unorm24_depth;
    data.diamond_lines = variant.diamond_lines;
    data.depth_bias = variant.depth_bias;

    auto handle = shader->handle();
    if (!handle)
      return {};
    return compile([&](auto bitcode, auto error) {
      return SM50Compile(handle, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&data, func_name, bitcode, error);
    });
  };
  return compile_task(pDevice, shader, "ps_", h, std::move(proc));
};

template <>
std::unique_ptr<CompiledShader>
CreateVariantShader(MTLD3D11Device *pDevice, ManagedShader shader,
                    ShaderVariantDefault) {
  Sha1HashState h;
  h.update(getGlobalShaderFlag(pDevice));
  auto proc = [=](const char *func_name, SM50_SHADER_COMMON_DATA *common) -> LibraryData {
    auto handle = shader->handle();
    if (!handle)
      return {};
    return compile([&](auto bitcode, auto error) {
      return SM50Compile(handle, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)common, func_name, bitcode, error);
    });
  };
  return compile_task<Conversion::Compute>(pDevice, shader, "cs_", h, std::move(proc));
};

// stream output's compilation argument, in front of `next`
static void *
stream_output_argument(const ShaderVariantStreamOutput &variant, SM50_SHADER_STREAM_OUTPUT_DATA &data, void *next) {
  if (!variant.layout)
    return next;
  data = {};
  data.type = SM50_SHADER_STREAM_OUTPUT;
  data.next = next;
  data.num_elements = variant.layout->GetStreamOutputElements(&data.elements, data.strides);
  data.rasterized_stream = variant.layout->RasterizedStream();
  data.counting = variant.counting;
  return &data;
}

static void
hash_stream_output(Sha1HashState &h, const ShaderVariantStreamOutput &variant) {
  h.update(variant.input_primitive);
  h.update(variant.pass_through);
  h.update(variant.quad_lines);
  h.update(variant.diamond_lines);
  h.update(variant.depth_bias);
  if (!variant.layout)
    return;
  h.update(variant.layout->Digest());
  h.update(variant.counting);
}

template <>
std::unique_ptr<CompiledShader>
CreateVariantShader(MTLD3D11Device *pDevice, ManagedShader shader,
                    ShaderVariantTessellationVertexHull variant) {
  Sha1HashState h;
  h.update(getGlobalShaderFlag(pDevice));
  h.update(variant.vertex_shader_handle->sha1());
  h.update(variant.index_buffer_format);
  h.update(variant.max_potential_tess_factor);
  h.update(variant.mesh_vertex_size);
  if (variant.input_layout_handle)
    h.update(variant.input_layout_handle->sha1());
  h.update(variant.max_mesh_threadgroups);
  if (variant.geometry_shader_handle)
    h.update(variant.geometry_shader_handle->sha1());
  hash_stream_output(h, variant.stream_output);
  auto proc = [=](const char *func_name, SM50_SHADER_COMMON_DATA *common) -> LibraryData {
    SM50_SHADER_IA_INPUT_LAYOUT_DATA ia_layout{};
    SM50_SHADER_PSO_TESSELLATOR_DATA pso_tess{};
    SM50_SHADER_STREAM_OUTPUT_DATA stream_output;
    ia_layout.index_buffer_format = variant.index_buffer_format;
    if (variant.input_layout_handle) {
      ia_layout.slot_mask = variant.input_layout_handle->input_slot_mask();
      ia_layout.num_elements = variant.input_layout_handle->input_layout_element(
          reinterpret_cast<MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC **>(&ia_layout.elements)
      );
    }
    ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
    ia_layout.next = &pso_tess;
    pso_tess.type = SM50_SHADER_PSO_TESSELLATOR;
    pso_tess.next = stream_output_argument(variant.stream_output, stream_output, common);
    pso_tess.max_potential_tess_factor = variant.max_potential_tess_factor;
    pso_tess.mesh_vertex_size = variant.mesh_vertex_size;
    pso_tess.max_mesh_threadgroups = variant.max_mesh_threadgroups;
    if (variant.geometry_shader_handle && !(pso_tess.geometry = variant.geometry_shader_handle->handle()))
      return {};

    auto vertex = variant.vertex_shader_handle->handle(), hull = shader->handle();
    if (!vertex || !hull)
      return {};
    return compile([&](auto bitcode, auto error) {
      return SM50CompileTessellationPipelineHull(vertex, hull, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&ia_layout, func_name, bitcode, error);
    });
  };
  return compile_task(pDevice, shader, "vshs_", h, std::move(proc));
}

template <>
std::unique_ptr<CompiledShader>
CreateVariantShader(MTLD3D11Device *pDevice, ManagedShader shader,
                    ShaderVariantTessellationDomain variant) {
  Sha1HashState h;
  h.update(getGlobalShaderFlag(pDevice));
  h.update(variant.hull_shader_handle->sha1());
  h.update(variant.rasterization_disabled);
  h.update(variant.max_potential_tess_factor);
  h.update(variant.mesh_vertex_size);
  h.update(variant.max_mesh_threadgroups);
  h.update(variant.clip_distance_varyings);
  if (variant.geometry_shader_handle)
    h.update(variant.geometry_shader_handle->sha1());
  hash_stream_output(h, variant.stream_output);
  auto proc = [=](const char *func_name, SM50_SHADER_COMMON_DATA *common) -> LibraryData {
    // of this the domain stage takes only whether it rasterizes, and where its clip distances go
    SM50_SHADER_GS_PASS_THROUGH_DATA gs_passthrough{};
    SM50_SHADER_PSO_TESSELLATOR_DATA pso_tess{};
    SM50_SHADER_STREAM_OUTPUT_DATA stream_output;
    gs_passthrough.type = SM50_SHADER_GS_PASS_THROUGH;
    gs_passthrough.RasterizationDisabled = variant.rasterization_disabled;
    gs_passthrough.ClipDistanceVaryings = variant.clip_distance_varyings;
    gs_passthrough.next = &pso_tess;
    pso_tess.type = SM50_SHADER_PSO_TESSELLATOR;
    pso_tess.next = stream_output_argument(variant.stream_output, stream_output, common);
    pso_tess.max_potential_tess_factor = variant.max_potential_tess_factor;
    pso_tess.mesh_vertex_size = variant.mesh_vertex_size;
    pso_tess.max_mesh_threadgroups = variant.max_mesh_threadgroups;
    if (variant.geometry_shader_handle && !(pso_tess.geometry = variant.geometry_shader_handle->handle()))
      return {};

    auto hull = variant.hull_shader_handle->handle(), domain = shader->handle();
    if (!hull || !domain)
      return {};
    return compile([&](auto bitcode, auto error) {
      return SM50CompileTessellationPipelineDomain(hull, domain, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&gs_passthrough, func_name, bitcode, error);
    });
  };
  return compile_task(pDevice, shader, "ds_", h, std::move(proc));
}

template <>
std::unique_ptr<CompiledShader>
CreateVariantShader(MTLD3D11Device *pDevice, ManagedShader shader,
                    ShaderVariantGeometryVertex variant) {
  Sha1HashState h;
  h.update(getGlobalShaderFlag(pDevice));
  if (variant.geometry_shader_handle)
    h.update(variant.geometry_shader_handle->sha1());
  h.update(variant.index_buffer_format);
  h.update(variant.strip_topology);
  hash_stream_output(h, variant.stream_output);
  if (variant.input_layout_handle)
    h.update(variant.input_layout_handle->sha1());
  auto proc = [=](const char *func_name, SM50_SHADER_COMMON_DATA *common) -> LibraryData {
    SM50_SHADER_STREAM_OUTPUT_DATA stream_output;
    SM50_SHADER_IA_INPUT_LAYOUT_DATA ia_layout{};
    ia_layout.index_buffer_format = variant.index_buffer_format;
    if (variant.input_layout_handle) {
      ia_layout.slot_mask = variant.input_layout_handle->input_slot_mask();
      ia_layout.num_elements =
          variant.input_layout_handle->input_layout_element(
              (MTL_SHADER_INPUT_LAYOUT_ELEMENT_DESC **)&ia_layout.elements);
    }

    ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
    ia_layout.next = stream_output_argument(variant.stream_output, stream_output, common);

    SM50_SHADER_PSO_GEOMETRY_SHADER_DATA geometry{};
    geometry.type = SM50_SHADER_PSO_GEOMETRY_SHADER;
    geometry.next = &ia_layout;
    geometry.strip_topology = variant.strip_topology;
    geometry.input_primitive = variant.stream_output.input_primitive;
    geometry.pass_through = variant.stream_output.pass_through;
    // which run one geometry shader invocation a mesh threadgroup, as many as the object stage starts
    geometry.diamond_lines = variant.stream_output.diamond_lines;
    geometry.depth_bias = variant.stream_output.depth_bias;

    auto vertex = shader->handle();
    auto geometry_handle = variant.geometry_shader_handle ? variant.geometry_shader_handle->handle() : sm50_shader_t{};
    if (!vertex || (variant.geometry_shader_handle && !geometry_handle))
      return {};
    return compile([&](auto bitcode, auto error) {
      return SM50CompileGeometryPipelineVertex(vertex, geometry_handle, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&geometry, func_name, bitcode, error);
    });
  };
  return compile_task(pDevice, shader, "vsgs_", h, std::move(proc));
}

template <>
std::unique_ptr<CompiledShader>
CreateVariantShader(MTLD3D11Device *pDevice, ManagedShader shader,
                    ShaderVariantGeometry variant) {
  Sha1HashState h;
  h.update(getGlobalShaderFlag(pDevice));
  h.update(variant.vertex_shader_handle->sha1());
  h.update(variant.strip_topology);
  hash_stream_output(h, variant.stream_output);
  h.update(variant.pipeline_statistics);
  h.update(variant.clip_distance_varyings);
  h.update(variant.conservative.on);
  h.update(variant.conservative.hull);
  h.update(variant.conservative.barycentrics);
  h.update(variant.conservative.flat_inputs);
  h.update(variant.conservative.noperspective_inputs);
  auto proc = [=](const char *func_name, SM50_SHADER_COMMON_DATA *common) -> LibraryData {
    SM50_SHADER_STREAM_OUTPUT_DATA stream_output;
    SM50_SHADER_PSO_GEOMETRY_SHADER_DATA geometry{};
    geometry.type = SM50_SHADER_PSO_GEOMETRY_SHADER;
    geometry.next = stream_output_argument(variant.stream_output, stream_output, common);
    geometry.strip_topology = variant.strip_topology;
    geometry.input_primitive = variant.stream_output.input_primitive;
    geometry.pass_through = variant.stream_output.pass_through;
    geometry.quad_lines = variant.stream_output.quad_lines;
    geometry.diamond_lines = variant.stream_output.diamond_lines;
    geometry.depth_bias = variant.stream_output.depth_bias;
    geometry.pipeline_statistics = variant.pipeline_statistics;
    geometry.clip_distance_varyings = variant.clip_distance_varyings;
    // a target-independent rasterizer's hulls carry the polygon the pixel shader tests its samples against
    geometry.conservative = variant.conservative.on;
    geometry.conservative_hull = variant.conservative.hull;
    geometry.conservative_inner = variant.conservative.on;
    geometry.barycentrics = variant.conservative.barycentrics;
    geometry.flat_inputs = variant.conservative.flat_inputs;
    geometry.noperspective_inputs = variant.conservative.noperspective_inputs;

    auto vertex = variant.vertex_shader_handle->handle();
    auto geometry_handle = shader == variant.vertex_shader_handle ? sm50_shader_t{} : shader->handle();
    if (!vertex || (shader != variant.vertex_shader_handle && !geometry_handle))
      return {};
    return compile([&](auto bitcode, auto error) {
      return SM50CompileGeometryPipelineGeometry(vertex, geometry_handle, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&geometry, func_name, bitcode, error);
    });
  };
  return compile_task(pDevice, shader, "gs_", h, std::move(proc));
}

} // namespace mullion
