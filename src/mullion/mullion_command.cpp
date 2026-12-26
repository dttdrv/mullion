#include "mullion_command.hpp"
#include "mullion_command_constants.hpp"
#include "Metal.hpp"
#include "mullion_context.hpp"
#include "mullion_format.hpp"
#include "mullion_tessellation_templates.hpp"

#include "mullion_command.h"

#define CREATE_PIPELINE(name)                                                                                          \
  auto name##_function = library.newFunction(#name);           \
  name##_pipeline = device.newComputePipelineState(name##_function, error);

namespace mullion {

WMT::Reference<WMT::Buffer>
NewTessellationTemplates(WMT::Device device) {
  // a 32-bit guest can pass Metal the words, but cannot address the contents of a Metal allocation
  auto words = std::span(TessellationTemplates());
  WMT::Reference<WMT::Buffer> buffer(MTLDevice_newSharedBufferWithBytes(device.handle, words.data(), words.size_bytes()));
  if (!buffer)
    ERR("Failed to create the tessellation templates");
  return buffer;
}

InternalCommandLibrary::InternalCommandLibrary(WMT::Device device) : device_(device) {
  WMT::Reference<WMT::Error> error;
  library_ = device.newLibrary(mullion_command, mullion_command_len, error);

  if (error) {
    ERR("Failed to create internal command library: ", error.description().getUTF8String());
    abort();
  }
};

EmulatedCommandContext::EmulatedCommandContext(WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx): ctx(ctx) {
  auto pool = WMT::MakeAutoreleasePool();

  auto library = lib.getLibrary();

  WMT::Reference<WMT::Error> error;

  CREATE_PIPELINE(clear_texture_1d_uint);
  CREATE_PIPELINE(clear_texture_1d_array_uint);
  CREATE_PIPELINE(clear_texture_2d_uint);
  CREATE_PIPELINE(clear_texture_2d_array_uint);
  CREATE_PIPELINE(clear_texture_3d_uint);
  CREATE_PIPELINE(clear_texture_buffer_uint);
  CREATE_PIPELINE(clear_buffer_uint);
  CREATE_PIPELINE(clear_texture_1d_float);
  CREATE_PIPELINE(clear_texture_1d_array_float);
  CREATE_PIPELINE(clear_texture_2d_float);
  CREATE_PIPELINE(clear_texture_2d_array_float);
  CREATE_PIPELINE(clear_texture_3d_float);
  CREATE_PIPELINE(clear_texture_buffer_float);


  auto gs_draw_arguments_marshal_vs = library.newFunction("gs_draw_arguments_marshal");
  {
    WMTRenderPipelineInfo gs_marshal_pipeline;
    WMT::InitializeRenderPipelineInfo(gs_marshal_pipeline);
    gs_marshal_pipeline.vertex_function = gs_draw_arguments_marshal_vs;
    gs_marshal_pipeline.rasterization_enabled = false;
    gs_draw_arguments_marshal = device.newRenderPipelineState(gs_marshal_pipeline, error);
  }

  auto draw_auto_arguments_marshal_vs = library.newFunction("draw_auto_arguments_marshal");
  {
    WMTRenderPipelineInfo draw_auto_marshal_pipeline;
    WMT::InitializeRenderPipelineInfo(draw_auto_marshal_pipeline);
    draw_auto_marshal_pipeline.vertex_function = draw_auto_arguments_marshal_vs;
    draw_auto_marshal_pipeline.rasterization_enabled = false;
    draw_auto_arguments_marshal = device.newRenderPipelineState(draw_auto_marshal_pipeline, error);
  }

  auto ts_draw_arguments_marshal_vs = library.newFunction("ts_draw_arguments_marshal");
  {
    WMTRenderPipelineInfo ts_marshal_pipeline;
    WMT::InitializeRenderPipelineInfo(ts_marshal_pipeline);
    ts_marshal_pipeline.vertex_function = ts_draw_arguments_marshal_vs;
    ts_marshal_pipeline.rasterization_enabled = false;
    ts_draw_arguments_marshal = device.newRenderPipelineState(ts_marshal_pipeline, error);
  }
}

WMT::RenderPipelineState InternalCommandLibrary::PipelineStatistics(bool scan) {
  return VertexPipeline(pipeline_statistics_draw_[scan], scan ? "pipeline_statistics_strip" : "pipeline_statistics_draw");
}

WMT::RenderPipelineState InternalCommandLibrary::ZeroWords() {
  return VertexPipeline(zero_words_, "zero_words");
}

WMT::RenderPipelineState InternalCommandLibrary::StreamOutputSnapshot() {
  return VertexPipeline(stream_output_snapshot_, "stream_output_snapshot");
}

WMT::RenderPipelineState
InternalCommandLibrary::VertexPipeline(WMT::Reference<WMT::RenderPipelineState> &pipeline, const char *name) {
  std::lock_guard lock(pipelines_mutex_);
  if (!pipeline) {
    WMTRenderPipelineInfo info;
    WMT::InitializeRenderPipelineInfo(info);
    auto function = library_.newFunction(name);
    info.vertex_function = function;
    info.rasterization_enabled = false;
    WMT::Reference<WMT::Error> error;
    pipeline = device_.newRenderPipelineState(info, error);
    if (!pipeline) {
      ERR("Failed to create pipeline ", name, ": ", error.description().getUTF8String());
      abort();
    }
  }
  return pipeline;
}

WMT::Reference<WMT::ComputePipelineState>
InternalCommandLibrary::ComputePipeline(const std::string &name) {
  std::lock_guard lock(pipelines_mutex_);
  auto &pipeline = compute_pipelines_[name];
  if (!pipeline) {
    auto function = library_.newFunction(name.c_str());
    if (!function)
      return {};
    WMT::Reference<WMT::Error> err;
    pipeline = device_.newComputePipelineState(function, err);
    if (err)
      ERR("Failed to create compute PSO: ", err.description().getUTF8String());
  }
  return pipeline;
}

WMT::RenderPipelineState
InternalCommandLibrary::ClearPipeline(WMTPixelFormat format, uint32_t sample_count, uint32_t dsv_flag, bool resolve) {
  uint64_t key = uint64_t(format) << 32 | uint64_t(sample_count) << 3 | uint64_t(resolve) << 2 | dsv_flag;
  std::lock_guard lock(clear_mutex_);
  auto [at, fresh] = clear_pipelines_.try_emplace(key);
  if (!fresh)
    return at->second;
  // a stencil clear alone has no fragment function: the stencil reference is what it writes
  const char *fragment = nullptr;
  WMTRenderPipelineInfo info;
  WMT::InitializeRenderPipelineInfo(info);
  info.raster_sample_count = sample_count;
  if (dsv_flag) {
    if (resolve)
      fragment = dsv_flag & 1 ? "fs_resolve_depth" : "fs_resolve_stencil";
    else if (dsv_flag & 1)
      fragment = "fs_clear_rt_depth";
    info.depth_pixel_format = dsv_flag & 1 ? format : WMTPixelFormatInvalid;
    info.stencil_pixel_format = dsv_flag & 2 ? format : WMTPixelFormatInvalid;
  } else {
    info.colors[0].pixel_format = format;
    if (!IsIntegerFormat(format))
      fragment = resolve ? "fs_resolve_float" : "fs_clear_rt_float";
    else if (MTLGetUnsignedIntegerFormat(format) == format)
      fragment = resolve ? "fs_resolve_uint" : "fs_clear_rt_uint";
    else
      fragment = resolve ? "fs_resolve_sint" : "fs_clear_rt_sint";
  }
  auto vertex_function = library_.newFunction("vs_clear_rt");
  WMT::Reference<WMT::Function> fragment_function;
  if (fragment)
    fragment_function = library_.newFunction(fragment);
  info.vertex_function = vertex_function;
  info.fragment_function = fragment_function;
  info.rasterization_enabled = true;
  info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
  WMT::Reference<WMT::Error> error;
  at->second = device_.newRenderPipelineState(info, error);
  if (!at->second)
    ERR("Failed to create the clear pipeline of format ", format, ", ", sample_count, " samples, planes ", dsv_flag,
        resolve ? ", resolving: " : ": ", error.description().getUTF8String());
  return at->second;
}

WMT::RenderPipelineState
InternalCommandLibrary::PlanesPipeline(WMTPixelFormat format, uint32_t sample_count) {
  // beside the clear pipelines' keys, which keep bit 31 clear
  uint64_t key = uint64_t(format) << 32 | 1ull << 31 | sample_count;
  std::lock_guard lock(clear_mutex_);
  auto [at, fresh] = clear_pipelines_.try_emplace(key);
  if (!fresh)
    return at->second;
  WMTRenderPipelineInfo info;
  WMT::InitializeRenderPipelineInfo(info);
  info.raster_sample_count = sample_count;
  info.colors[0].pixel_format = format;
  auto vertex_function = library_.newFunction("vs_clear_rt");
  auto fragment_function = library_.newFunction("fs_planes_to_samples");
  info.vertex_function = vertex_function;
  info.fragment_function = fragment_function;
  info.rasterization_enabled = true;
  info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
  WMT::Reference<WMT::Error> error;
  at->second = device_.newRenderPipelineState(info, error);
  if (!at->second)
    ERR("Failed to create the planes pipeline of format ", format, ", ", sample_count, " samples: ",
        error.description().getUTF8String());
  return at->second;
}

WMT::RenderPipelineState
InternalCommandLibrary::InPassStencilClearPipeline(
    const std::array<WMTPixelFormat, 8> &color_formats, WMTPixelFormat depth_format, WMTPixelFormat stencil_format,
    uint32_t sample_count
) {
  InPassStencilClearKey key{color_formats, depth_format, stencil_format, sample_count};
  std::lock_guard lock(clear_mutex_);
  auto [at, fresh] = in_pass_stencil_clear_pipelines_.try_emplace(key);
  if (!fresh)
    return at->second;
  WMTRenderPipelineInfo info;
  WMT::InitializeRenderPipelineInfo(info);
  info.raster_sample_count = sample_count;
  for (unsigned i = 0; i < 8; i++) {
    info.colors[i].pixel_format = color_formats[i];
    info.colors[i].write_mask = WMTColorWriteMaskNone;
  }
  info.depth_pixel_format = depth_format;
  info.stencil_pixel_format = stencil_format;
  // This clear draws one full-screen triangle on a single slice. vs_clear_rt also writes the array
  // index, which Metal rejects on a non-layered render pass (renderTargetArrayLength == 0).
  auto vertex_function = library_.newFunction("vs_present_quad");
  info.vertex_function = vertex_function;
  info.fragment_function = {};
  info.rasterization_enabled = true;
  info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
  WMT::Reference<WMT::Error> error;
  at->second = device_.newRenderPipelineState(info, error);
  if (!at->second)
    ERR("Failed to create in-pass stencil clear pipeline: ", error.description().getUTF8String());
  return at->second;
}

WMT::DepthStencilState
InternalCommandLibrary::ClearDepthStencilState(uint32_t dsv_flag) {
  std::lock_guard lock(clear_mutex_);
  auto &state = clear_depth_stencil_states_[dsv_flag & 3];
  if (!state) {
    WMTDepthStencilInfo info{};
    info.depth_compare_function = WMTCompareFunctionAlways;
    info.depth_write_enabled = dsv_flag & 1;
    if (dsv_flag & 2) {
      info.front_stencil.enabled = true;
      info.front_stencil.depth_stencil_pass_op = WMTStencilOperationReplace;
      info.front_stencil.depth_fail_op = WMTStencilOperationReplace;
      info.front_stencil.stencil_fail_op = WMTStencilOperationReplace;
      info.front_stencil.stencil_compare_function = WMTCompareFunctionAlways;
      info.front_stencil.read_mask = 0xff;
      info.front_stencil.write_mask = 0xff;
      info.back_stencil = info.front_stencil;
    }
    state = device_.newDepthStencilState(info);
  }
  return state;
}

InternalCommandLibrary::StandIn
InternalCommandLibrary::UnboundTexture(WMTTextureType type, SM50_SAMPLE_TYPE sample, bool write) {
  std::lock_guard lock(pipelines_mutex_);
  auto [at, fresh] = unbound_textures_.try_emplace(type | sample << 4 | write << 6);
  auto &unbound = at->second;
  if (fresh) {
    bool ms = type == WMTTextureType2DMultisample || type == WMTTextureType2DMultisampleArray;
    // a float texture a shader only reads may be a depth texture it compares with: Metal has depth textures of the
    // 2D and cube types, and a shader reads them as colors too
    bool depth = sample == SM50_SAMPLE_FLOAT && !write &&
                 (ms || type == WMTTextureType2D || type == WMTTextureType2DArray || type == WMTTextureTypeCube ||
                  type == WMTTextureTypeCubeArray);
    WMTTextureInfo info{};
    info.pixel_format = depth                        ? WMTPixelFormatDepth32Float
                        : sample == SM50_SAMPLE_UINT ? WMTPixelFormatR32Uint
                        : sample == SM50_SAMPLE_INT  ? WMTPixelFormatR32Sint
                                                     : WMTPixelFormatRGBA16Float;
    info.width = info.height = info.depth = info.array_length = info.mipmap_level_count = 1;
    info.type = type;
    info.sample_count = ms ? 4 : 1;
    info.usage = WMTTextureUsageShaderRead;
    if (write)
      info.usage = WMTTextureUsage(
          info.usage | WMTTextureUsageShaderWrite | (sample != SM50_SAMPLE_FLOAT ? WMTTextureUsageShaderAtomic : 0)
      );
    info.options = WMTResourceStorageModePrivate | WMTResourceHazardTrackingModeUntracked;
    if (type == WMTTextureTypeTextureBuffer) {
      auto bytes = device_.minimumLinearTextureAlignmentForPixelFormat(info.pixel_format);
      WMTBufferInfo backing{bytes, info.options};
      unbound.backing = device_.newBuffer(backing);
      unbound.texture = unbound.backing.newTexture(info, 0, bytes);
    } else {
      unbound.texture = device_.newTexture(info);
    }
    if (!unbound.texture)
      ERR("Failed to create the stand-in of an unbound texture of type ", type);
    unbound.id = info.gpu_resource_id;
    unbound.kept.Keep(unbound.backing ? WMT::Allocation(unbound.backing) : WMT::Allocation(unbound.texture));
  }
  return {unbound.texture, unbound.id, unbound.backing, fresh, bool(unbound.kept)};
}

void
EmulatedCommandContext::setComputePipelineState(WMT::ComputePipelineState state, const WMTSize &threadgroup_size) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_setpso>();
  cmd.type = WMTComputeCommandSetPSO;
  cmd.pso = state;
  cmd.threadgroup_size = threadgroup_size;
}

void
EmulatedCommandContext::CopyUint(WMT::Buffer src, uint64_t src_offset, WMT::Buffer dst, uint64_t dst_offset) {
  setComputePipelineState(ctx.lib.ComputePipeline("copy_uint"), {1, 1, 1});
  setComputeBuffer(src, src_offset, kCustomBufferArgumentIndex0);
  setComputeBuffer(dst, dst_offset, kCustomBufferArgumentIndex1);
  dispatchThreads({1, 1, 1});
}

void EmulatedCommandContext::dispatchThreads(const WMTSize &grid_size) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_dispatch>();
  cmd.type = WMTComputeCommandDispatchThreads;
  cmd.size = grid_size;
}

void
EmulatedCommandContext::setComputeBuffer(WMT::Buffer buffer, uint64_t offset, uint8_t index) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_setbuffer>();
  cmd.type = WMTComputeCommandSetBuffer;
  cmd.buffer = buffer;
  cmd.offset = offset;
  cmd.index = index;
}

void
EmulatedCommandContext::setComputeTexture(WMT::Texture texture, uint8_t index) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_settexture>();
  cmd.type = WMTComputeCommandSetTexture;
  cmd.texture = texture;
  cmd.index = index;
}

void
EmulatedCommandContext::setComputeBytes(const void *buf, uint64_t length, uint8_t index) {
  auto &cmd = ctx.encodeComputeCommand<wmtcmd_compute_setbytes>();
  cmd.type = WMTComputeCommandSetBytes;
  void *temp = ctx.AllocateCPUHeap(length, 8);
  memcpy(temp, buf, length);
  cmd.bytes.set(temp);
  cmd.length = length;
  cmd.index = index;
}

DepthStencilBlitContext::DepthStencilBlitContext(
    WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx
) :
    ctx_(ctx),
    device_(device) {
  WMT::Reference<WMT::Error> err;

  auto library = lib.getLibrary();

  auto vs_copy = library.newFunction("vs_present_quad");
  auto fs_copy_d24s8 = library.newFunction("fs_copy_from_buffer_d24s8");
  auto fs_copy_d32s8 = library.newFunction("fs_copy_from_buffer_d32s8");
  auto cs_copy_d24s8 = library.newFunction("cs_copy_to_buffer_d24s8");
  auto cs_copy_d32s8 = library.newFunction("cs_copy_to_buffer_d32s8");

  WMTRenderPipelineInfo pipeline_info;
  WMT::InitializeRenderPipelineInfo(pipeline_info);
  pipeline_info.vertex_function = vs_copy;
  pipeline_info.depth_pixel_format = WMTPixelFormatDepth32Float_Stencil8;
  pipeline_info.stencil_pixel_format = WMTPixelFormatDepth32Float_Stencil8;
  pipeline_info.rasterization_enabled = true;
  pipeline_info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;

  pipeline_info.fragment_function = fs_copy_d24s8;
  pso_copy_d24s8_ = device_.newRenderPipelineState(pipeline_info, err);

  pipeline_info.fragment_function = fs_copy_d32s8;
  pso_copy_d32s8_ = device_.newRenderPipelineState(pipeline_info, err);

  WMTDepthStencilInfo ds_info;
  ds_info.front_stencil.enabled = true;
  ds_info.front_stencil.stencil_compare_function = WMTCompareFunctionAlways;
  ds_info.front_stencil.depth_stencil_pass_op = WMTStencilOperationReplace;
  ds_info.front_stencil.depth_fail_op = WMTStencilOperationReplace;
  ds_info.front_stencil.stencil_fail_op = WMTStencilOperationReplace;
  ds_info.front_stencil.write_mask = 0xFF;
  ds_info.front_stencil.read_mask = 0;
  ds_info.back_stencil.enabled = true;
  ds_info.back_stencil.stencil_compare_function = WMTCompareFunctionAlways;
  ds_info.back_stencil.depth_stencil_pass_op = WMTStencilOperationReplace;
  ds_info.back_stencil.depth_fail_op = WMTStencilOperationReplace;
  ds_info.back_stencil.stencil_fail_op = WMTStencilOperationReplace;
  ds_info.back_stencil.write_mask = 0xFF;
  ds_info.back_stencil.read_mask = 0;
  ds_info.depth_compare_function = WMTCompareFunctionAlways;
  ds_info.depth_write_enabled = true;

  depth_stencil_state_ = device.newDepthStencilState(ds_info);

  pso_copy_to_buffer_d24s8_ = device_.newComputePipelineState(cs_copy_d24s8, err);
  pso_copy_to_buffer_d32s8_ = device_.newComputePipelineState(cs_copy_d32s8, err);
}

struct linear_texture_desc {
  uint32_t bytes_per_row;
  uint32_t bytes_per_image;
};

void
DepthStencilBlitContext::copyFromBuffer(
    const Rc<Buffer> &src, uint64_t src_offset, uint64_t src_length, uint32_t bytes_per_row, uint32_t bytes_per_image,
    const Rc<Texture> &depth_stencil, uint32_t level, uint32_t slice, bool from_d24s8
) {

  TextureViewDescriptor view_desc;
  switch (depth_stencil->textureType()) {
  case WMTTextureType2D:
  case WMTTextureType2DArray:
  case WMTTextureTypeCube:
  case WMTTextureTypeCubeArray:
    view_desc.type = WMTTextureType2D;
    break;
  /*
  - 1d is already mapped to 2d
  - staging texture cannot be multisampled
  */
  default:
    return;
  }
  view_desc.format = depth_stencil->pixelFormat();
  view_desc.firstMiplevel = level;
  view_desc.miplevelCount = 1;
  view_desc.firstArraySlice = slice;
  view_desc.arraySize = 1;

  auto view = depth_stencil->createView(view_desc);

  auto width = depth_stencil->width(view);
  auto height = depth_stencil->height(view);
  auto &pass_info = *ctx_.startRenderPass(0b11, 0, 0, 0);
  auto &depth = pass_info.depth;
  depth.attachment =
      ctx_.access<PipelineStage::Pixel>(depth_stencil, view, ResourceAccess::Write | ResourceAccess::Attachment);
  depth.depth_plane = 0;
  depth.load_action = WMTLoadActionLoad;
  depth.store_action = WMTStoreActionStore;

  auto &stencil = pass_info.stencil;
  stencil.attachment =
      ctx_.access<PipelineStage::Pixel>(depth_stencil, view, ResourceAccess::Write | ResourceAccess::Attachment);
  stencil.depth_plane = 0;
  stencil.load_action = WMTLoadActionLoad;
  stencil.store_action = WMTStoreActionStore;

  auto [src_, src_sub_offset] =
      ctx_.access<PipelineStage::Pixel>(src, src_offset, src_length, ResourceAccess::Read);

  pass_info.render_target_width = width;
  pass_info.render_target_height = height;
  pass_info.render_target_array_length = 0;
  pass_info.default_raster_sample_count = depth_stencil->sampleCount();

  auto &setpso = ctx_.encodeRenderCommand<wmtcmd_render_setpso>();
  setpso.type = WMTRenderCommandSetPSO;
  setpso.pso = from_d24s8 ? pso_copy_d24s8_: pso_copy_d32s8_;

  auto &setvp = ctx_.encodeRenderCommand<wmtcmd_render_setviewport>();
  setvp.type = WMTRenderCommandSetViewport;
  setvp.viewport = {0.0, 0.0, (double)width, (double)height, 0.0, 1.0};

  auto &setdsso = ctx_.encodeRenderCommand<wmtcmd_render_setdsso>();
  setdsso.type = WMTRenderCommandSetDSSO;
  setdsso.dsso = depth_stencil_state_.handle;
  setdsso.stencil_ref = setdsso.back_stencil_ref = 0;

  auto &setbuf = ctx_.encodeRenderCommand<wmtcmd_render_setbuffer>();
  setbuf.type = WMTRenderCommandSetFragmentBuffer;
  setbuf.buffer = src_->buffer();
  setbuf.index = kCustomBufferArgumentIndex0;
  setbuf.offset = src_offset + src_sub_offset;

  linear_texture_desc desc{bytes_per_row, bytes_per_image};
  auto &setdesc = ctx_.encodeRenderCommand<wmtcmd_render_setbytes>();
  setdesc.type = WMTRenderCommandSetFragmentBytes;
  void *temp = ctx_.AllocateCPUHeap(sizeof(desc), 16);
  memcpy(temp, &desc, sizeof(desc));
  setdesc.bytes.set(temp);
  setdesc.length = sizeof(desc);
  setdesc.index = kCustomBufferArgumentIndex1;

  auto &draw = ctx_.encodeRenderCommand<wmtcmd_render_draw>();
  draw.type = WMTRenderCommandDraw;
  draw.primitive_type = WMTPrimitiveTypeTriangle;
  draw.vertex_start = 0;
  draw.vertex_count = 3;
  draw.base_instance = 0;
  draw.instance_count = 1;

  ctx_.endPass();
}

void
DepthStencilBlitContext::copyFromTexture(
    const Rc<Texture> &depth_stencil, uint32_t level, uint32_t slice, const Rc<Buffer> &dst, uint64_t dst_offset,
    uint64_t dst_length, uint32_t bytes_per_row, uint32_t bytes_per_image, bool to_d24s8
) {
  TextureViewDescriptor view_desc;
  switch (depth_stencil->textureType()) {
  case WMTTextureType2D:
  case WMTTextureType2DArray:
  case WMTTextureTypeCube:
  case WMTTextureTypeCubeArray:
    view_desc.type = WMTTextureType2D;
    break;
  /*
  - 1d is already mapped to 2d
  - staging texture cannot be multisampled
  */
  default:
    return;
  }
  view_desc.format = WMTPixelFormatDepth32Float_Stencil8;
  view_desc.firstMiplevel = level;
  view_desc.miplevelCount = 1;
  view_desc.firstArraySlice = slice;
  view_desc.arraySize = 1;
  auto depth_view = depth_stencil->createView(view_desc);

  view_desc.format = WMTPixelFormatX32_Stencil8;
  auto stencil_view = depth_stencil->createView(view_desc);

  ctx_.startComputePass(0);
  auto tex_depth = ctx_.access(depth_stencil, depth_view, ResourceAccess::Read).texture;
  auto tex_stencil = ctx_.access(depth_stencil, stencil_view, ResourceAccess::Read).texture;
  auto [dst_, dst_sub_offset] = ctx_.access(dst, dst_offset, dst_length, ResourceAccess::Write);

  auto &setpso = ctx_.encodeComputeCommand<wmtcmd_compute_setpso>();
  setpso.type = WMTComputeCommandSetPSO;
  setpso.pso = to_d24s8 ? pso_copy_to_buffer_d24s8_ : pso_copy_to_buffer_d32s8_;
  setpso.threadgroup_size = {
      kDepthReadbackThreadgroup[0],
      kDepthReadbackThreadgroup[1],
      kDepthReadbackThreadgroup[2],
  };

  auto &setdepth = ctx_.encodeComputeCommand<wmtcmd_compute_settexture>();
  setdepth.type = WMTComputeCommandSetTexture;
  setdepth.texture = tex_depth;
  setdepth.index = 0;

  auto &setstencil = ctx_.encodeComputeCommand<wmtcmd_compute_settexture>();
  setstencil.type = WMTComputeCommandSetTexture;
  setstencil.texture = tex_stencil;
  setstencil.index = 1;

  auto &setbuf = ctx_.encodeComputeCommand<wmtcmd_compute_setbuffer>();
  setbuf.type = WMTComputeCommandSetBuffer;
  setbuf.buffer = dst_->buffer();
  setbuf.index = 0;
  setbuf.offset = dst_offset + dst_sub_offset;

  linear_texture_desc desc{bytes_per_row, bytes_per_image};
  auto &setdesc = ctx_.encodeComputeCommand<wmtcmd_compute_setbytes>();
  setdesc.type = WMTComputeCommandSetBytes;
  void *temp = ctx_.AllocateCPUHeap(sizeof(desc), 16);
  memcpy(temp, &desc, sizeof(desc));
  setdesc.bytes.set(temp);
  setdesc.length = sizeof(desc);
  setdesc.index = 1;

  auto width = depth_stencil->width(depth_view);
  auto height = depth_stencil->height(depth_view);
  auto &dispatch = ctx_.encodeComputeCommand<wmtcmd_compute_dispatch>();
  dispatch.type = WMTComputeCommandDispatchThreads;
  dispatch.size = {width, height, 1};

  ctx_.endPass();
}

MTLFXMVScaleContext::MTLFXMVScaleContext(
    WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx
) :
    ctx_(ctx),
    device_(device) {
  WMT::Reference<WMT::Error> err;

  auto library = lib.getLibrary();

  auto cs_ = library.newFunction("cs_downscale_dilated_mv");

  pso_downscale_dilated_mv_ = device_.newComputePipelineState(cs_, err);
}

struct downscale_dilated_mv_desc {
  float scale_x;
  float scale_y;
};

void
MTLFXMVScaleContext::dispatch(
    const Rc<Texture> &dilated, TextureViewKey view_dilated, const Rc<Texture> &downscaled,
    TextureViewKey view_downscaled, float mv_scale_x, float mv_scale_y
) {
  ctx_.startComputePass(0);
  auto tex_dilated = ctx_.access(dilated, view_dilated, ResourceAccess::Read).texture;
  auto tex_downscaled = ctx_.access(downscaled, view_downscaled, ResourceAccess::Write).texture;

  auto &setpso = ctx_.encodeComputeCommand<wmtcmd_compute_setpso>();
  setpso.type = WMTComputeCommandSetPSO;
  setpso.pso = pso_downscale_dilated_mv_;
  setpso.threadgroup_size = {8, 4, 1};

  auto &setdepth = ctx_.encodeComputeCommand<wmtcmd_compute_settexture>();
  setdepth.type = WMTComputeCommandSetTexture;
  setdepth.texture = tex_dilated;
  setdepth.index = 0;

  auto &setstencil = ctx_.encodeComputeCommand<wmtcmd_compute_settexture>();
  setstencil.type = WMTComputeCommandSetTexture;
  setstencil.texture = tex_downscaled;
  setstencil.index = 1;

  downscale_dilated_mv_desc desc{mv_scale_x, mv_scale_y};
  auto &setdesc = ctx_.encodeComputeCommand<wmtcmd_compute_setbytes>();
  setdesc.type = WMTComputeCommandSetBytes;
  void *temp = ctx_.AllocateCPUHeap(sizeof(desc), 16);
  memcpy(temp, &desc, sizeof(desc));
  setdesc.bytes.set(temp);
  setdesc.length = sizeof(desc);
  setdesc.index = 0;

  auto width = downscaled->width(view_downscaled);
  auto height = downscaled->height(view_downscaled);
  auto &dispatch = ctx_.encodeComputeCommand<wmtcmd_compute_dispatch>();
  dispatch.type = WMTComputeCommandDispatchThreads;
  dispatch.size = {width, height, 1};

  ctx_.endPass();
}

TileBarrierContext::TileBarrierContext(WMT::Device device, InternalCommandLibrary &lib, ArgumentEncodingContext &ctx) :
    ctx_(ctx),
    device_(device) {
  tile_function_ = lib.getLibrary().newFunction("tile_barrier");
}

void
TileBarrierContext::dispatch() {
  if (auto tile_pso = getPSO(ctx_.currentRenderEncoder()->tile_barrier_pso_key)) {
    auto &cmd_pso = ctx_.encodeRenderCommand<wmtcmd_render_setpso>();
    cmd_pso.type = WMTRenderCommandSetPSO;
    cmd_pso.pso = tile_pso;

    auto &cmd_dispatch = ctx_.encodeRenderCommand<wmtcmd_render_dispatch_threads_per_tile>();
    cmd_dispatch.type = WMTRenderCommandDispatchThreadsPerTile;
    cmd_dispatch.width = kBarrierTileSize;
    cmd_dispatch.height = kBarrierTileSize;
    ctx_.currentRenderEncoder()->scissors += kScissors;

    // the pass's pipeline again, also when it is none
    auto &cmd_recover = ctx_.encodeRenderCommand<wmtcmd_render_setpso>();
    cmd_recover.type = WMTRenderCommandSetPSO;
    cmd_recover.pso = ctx_.currentRenderEncoder()->last_pso;
  }
}

WMT::RenderPipelineState
TileBarrierContext::getPSO(TileBarrierPSOKey &key) {
  auto it = psos_.find(key);
  if (it != psos_.end())
    return it->second;

  WMTTileRenderPipelineInfo info;
  WMT::InitializeTileRenderPipelineInfo(info);
  memcpy(&info.color_formats, key.color_formats, sizeof(key.color_formats));
  info.raster_sample_count = key.raster_sample_count;
  info.tile_function = tile_function_;

  WMT::Reference<WMT::Error> err;
  auto pso = device_.newRenderPipelineState(info, err);

  if (!pso) {
    ERR("Failed to create tile PSO: ", err.description().getUTF8String());
    return {};
  }

  return psos_.emplace(key, std::move(pso)).first->second;
}

} // namespace mullion