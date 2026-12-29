
#include <algorithm>
#include <cmath>
#include "Metal.hpp"
#include "mullion_format.hpp"
#include "mullion_presenter.hpp"
#include "mullion_diag.hpp"
#include "util_likely.hpp"
#include "util_math.hpp"


namespace mullion {

Presenter::Presenter(WMT::Device device, WMT::MetalLayer layer, InternalCommandLibrary &lib, float scale_factor, uint8_t sample_count, HWND window) :
    device_(device),
    layer_(layer),
    lib_(lib),
    sample_count_(sample_count),
    window_(window) {
  layer_.getProps(layer_props_);
  native_contents_scale_ = layer_props_.contents_scale;
  layer_props_.device = device;
  layer_props_.opaque = true;
  layer_props_.display_sync_enabled = false;
  layer_props_.framebuffer_only = true;
  layer_props_.contents_scale = layer_props_.contents_scale * scale_factor;
}

bool
Presenter::upscaleOutputSize(uint32_t input_width, uint32_t input_height, uint32_t &width, uint32_t &height) {
  WMTLayerProps props{};
  if (!layer_)
    return false;
  layer_.getProps(props);
  double scale = native_contents_scale_ > 0 ? native_contents_scale_ : 1.0;
  uint32_t native_width = uint32_t(props.bounds_width * scale + 0.5);
  uint32_t native_height = uint32_t(props.bounds_height * scale + 0.5);
  if (native_width < input_width || native_height < input_height)
    return false;
  width = native_width;
  height = native_height;
  return true;
}

bool
Presenter::changeLayerProperties(
    DXGI_FORMAT format, WMTColorSpace colorspace, double width, double height, uint8_t sample_count, WMTSize shown
) {
  bool should_invalidated = colorspace_ != colorspace;
  should_invalidated |= source_format_ != format;
  source_format_ = format;
  should_invalidated |= sample_count_ != sample_count;
  sample_count_ = sample_count;
  // a 32-bit GDI bitmap is BGRA
  layer_props_.pixel_format = layer_ ? Forget_sRGB(ConvertSwapChainFormat(format)) : WMTPixelFormatBGRA8Unorm;
  size_matched_ = std::trunc(width) == shown.width && std::trunc(height) == shown.height;
  layer_props_.drawable_height = height;
  layer_props_.drawable_width = width;
  colorspace_ = colorspace;
  if (should_invalidated)
    pso_valid.clear(); // defer changes
  return should_invalidated;
}

bool
Presenter::changeLayerColorSpace(WMTColorSpace colorspace) {
  bool should_invalidated = colorspace_ != colorspace;
  colorspace_ = colorspace;
  if (should_invalidated)
    pso_valid.clear();
  return should_invalidated;
}

void
Presenter::changeGammaRamp(const MullionGammaRamp *gamma_ramp) {
  if (!gamma_ramp && gamma_version_ != 0) {
    gamma_version_ = 0;
    pso_valid.clear();
    return;
  }
  if (gamma_ramp && gamma_version_ != gamma_ramp->version) {
    gamma_version_ = gamma_ramp->version;
    for (uint32_t i = 0; i < MULLION_GAMMA_CP_COUNT; i++) {
      gamma_lut_rgba_[i * 4 + 0] = std::clamp(gamma_ramp->red[i], 0.f, 1.f);
      gamma_lut_rgba_[i * 4 + 1] = std::clamp(gamma_ramp->green[i], 0.f, 1.f);
      gamma_lut_rgba_[i * 4 + 2] = std::clamp(gamma_ramp->blue[i], 0.f, 1.f);
      gamma_lut_rgba_[i * 4 + 3] = 1.0f;
    }
    WMTTextureInfo texture_info{};
    texture_info.type = WMTTextureType2D;
    texture_info.pixel_format = WMTPixelFormatRGBA32Float;
    texture_info.usage = WMTTextureUsageShaderRead;
    texture_info.options = WMTResourceStorageModeShared;
    texture_info.width = MULLION_GAMMA_CP_COUNT;
    texture_info.height = 1;
    texture_info.depth = 1;
    texture_info.mipmap_level_count = 1;
    texture_info.sample_count = 1;
    texture_info.array_length = 1;
    gamma_lut_texture_ = device_.newTexture(texture_info);
    gamma_lut_texture_.replaceRegion(
          {0, 0, 0}, {MULLION_GAMMA_CP_COUNT, 1, 1}, 0, 0,
          gamma_lut_rgba_.data(),
          MULLION_GAMMA_CP_COUNT * sizeof(float) * 4,
          0);
    pso_valid.clear();
  }
}

Presenter::PresentState
Presenter::synchronizeLayerProperties(uint64_t present_id) {
  uint64_t display_setting_version = 0;

  WMTQueryDisplaySettingForLayer(
      layer_.handle, &display_setting_version, &display_colorspace_, &display_hdr_metadata_, &display_edr_value_
  );

  auto final_colorspace = display_setting_version > 0 ? display_colorspace_ : colorspace_;
  // Microsoft Learn, Use DirectX with Advanced Color: scRGB's 1.0 is 80 nits on an HDR display, and an SDR display's
  // own white. the window may have moved to the other kind since the last frame
  if (final_colorspace == WMTColorSpaceHDR_scRGB && display_edr_value_.maximum_potential_edr_color_component_value <= 1)
    final_colorspace = WMTColorSpaceSRGBLinear;

  if (display_setting_version != display_setting_version_ || final_colorspace != presented_colorspace_) {
    display_setting_version_ = display_setting_version;
    presented_colorspace_ = final_colorspace;
    pso_valid.clear();
  }

  auto is_hdr = WMT_COLORSPACE_IS_HDR(final_colorspace);
  auto hdr_metadata = display_setting_version_ > 0 ? &display_hdr_metadata_ : nullptr;
  if (unlikely(!pso_valid.test_and_set()))
    buildRenderPipelineState(
        final_colorspace == WMTColorSpaceHDR_PQ, is_hdr && hdr_metadata != nullptr, sample_count_ > 1,
        !is_hdr && gamma_version_ != 0
    );

  MullionPresentMetadata metadata;

  metadata.presentation = presentation_;
  metadata.edr_scale = 1.0;
  metadata.max_content_luminance = 10000;
  metadata.max_display_luminance = display_edr_value_.maximum_potential_edr_color_component_value * 100;

  if (is_hdr) {
    metadata.edr_scale = display_edr_value_.maximum_edr_color_component_value /
                display_edr_value_.maximum_potential_edr_color_component_value;

    if (hdr_metadata) {
      metadata.max_content_luminance = std::max<uint32_t>(
          {(uint32_t)metadata.max_display_luminance, hdr_metadata->max_content_light_level,
           hdr_metadata->max_mastering_luminance, hdr_metadata->max_frame_average_light_level}
      );
    }
  }

  if (final_colorspace == WMTColorSpaceHDR_scRGB)
    metadata.edr_scale *= 0.8;

  auto &pipeline = size_matched_ && presentation_.plain() ? present_blit_ : present_scale_;
  return {present_id, metadata, layer_props_, final_colorspace, gamma_lut_texture_, pipeline};
}

WMT::MetalDrawable
Presenter::acquireDrawable(const PresentState &state) {
  if (!layer_)
    return {};
  auto began = diag::profile ? diag::Now() : 0;
  layer_.setProps(state.layer_props);
  layer_.setColorSpace(state.colorspace);
  auto drawable = layer_.nextDrawable();
  if (diag::profile)
    diag::Write(diag::Line("span", "drawable", "", GetCurrentThreadId(), began, diag::Now() - began));
  return drawable;
}

WMT::Texture
Presenter::dropWindow(const char *reason) {
  Logger::err(reason);
  // this frame's completion must not consume the next frame's pixels
  std::lock_guard lock(window_mutex_);
  window_frames_.emplace_back();
  return {};
}

WMT::Texture
Presenter::renderTarget(WMT::MetalDrawable drawable, const PresentState &state, bool metal4) {
  if (layer_) {
    if (!drawable)
      return {};
    return drawable.texture();
  }
  if (!window_)
    return {};

  const auto &props = state.layer_props;
  // the GDI copy records bytes per image in 32 bits. the layer can have fractional dimensions.
  if (!(props.drawable_width >= 1 && props.drawable_height >= 1 &&
        props.drawable_width * props.drawable_height <= UINT32_MAX / sizeof(uint32_t)))
    return dropWindow("window dimensions outside readback limits");
  const auto width = uint32_t(props.drawable_width), height = uint32_t(props.drawable_height);
  if (window_target_.texture && window_target_.width == width && window_target_.height == height)
    return window_target_.texture;
  if (metal4 && !window_fence_ && !(window_fence_ = device_.newFence()))
    return dropWindow("out of memory for window readback fence");
  WMTTextureInfo info{
      .pixel_format = props.pixel_format,
      .width = width,
      .height = height,
      .depth = 1,
      .array_length = 1,
      .type = WMTTextureType2D,
      .mipmap_level_count = 1,
      .sample_count = 1,
      .usage = WMTTextureUsageRenderTarget,
      .options = WMTResourceStorageModePrivate
  };
  window_target_ = {device_.newTexture(info), width, height};
  if (!window_target_.texture)
    return dropWindow("out of memory for window render target");
  return window_target_.texture;
}

template <typename CommandBuffer>
void
Presenter::readToWindow(CommandBuffer cmdbuf, const PresentState &state, unsigned *encoder_count) {
  WindowFrame frame{.width = window_target_.width, .height = window_target_.height, .number = state.present_id};
  WMTBufferInfo buffer_info{
      .length = uint64_t(frame.width) * frame.height * sizeof(uint32_t), .options = WMTResourceStorageModeShared
  };
  frame.pixels = AllocateBufferPages(buffer_info);
  if (frame.pixels)
    frame.buffer = device_.newBuffer(buffer_info);
  if (!frame.buffer) {
    Logger::err("out of memory for window readback");
  } else {
    wmtcmd_blit_copy_from_texture_to_buffer copy{.type = WMTBlitCommandCopyFromTextureToBuffer};
    copy.next.set(nullptr);
    copy.src = window_target_.texture.handle;
    copy.size = {frame.width, frame.height, 1};
    copy.dst = frame.buffer.handle;
    copy.bytes_per_row = frame.width * 4;
    copy.bytes_per_image = frame.width * frame.height * 4;
    auto blit = cmdbuf.blitCommandEncoder();
    if (!blit) {
      dropWindow("could not create the window readback encoder");
      return;
    }
    if constexpr (std::same_as<CommandBuffer, WMT::Metal4CommandBuffer>) {
      if (cmdbuf.error()) {
        blit.endEncoding();
        dropWindow("could not encode the window readback");
        return;
      }
    }
    if (encoder_count)
      (*encoder_count)++;
    if constexpr (std::is_same_v<CommandBuffer, WMT::Metal4CommandBuffer>)
      blit.waitForFence(window_fence_);
    blit.encodeCommands((const wmtcmd_blit_nop *)&copy);
    if constexpr (std::is_same_v<CommandBuffer, WMT::Metal4CommandBuffer>)
      blit.updateFence(window_fence_);
    blit.endEncoding();
  }
  std::lock_guard lock(window_mutex_);
  window_frames_.push_back(std::move(frame));
}

template void Presenter::readToWindow(WMT::CommandBuffer, const PresentState &, unsigned *);
template void Presenter::readToWindow(WMT::Metal4CommandBuffer, const PresentState &, unsigned *);

WMT::String
Presenter::presentLabel(uint64_t seq_id, unsigned index, WMT::Texture target) {
  if (!diag::errors && !diag::trace_encoders)
    return {};
  auto label = str::format(
      "present ", seq_id, ".", index, ": ", target.width(), "x", target.height(),
      ", 1 draws (0 geometry, 0 tessellation)"
  );
  if (diag::trace_encoders)
    Logger::info("encoder " + label);
  return diag::errors ? WMT::String::string(label.c_str(), WMTUTF8StringEncoding) : WMT::String{};
}

void
Presenter::drawToWindow(double after) {
  // from when the last frame was due, not from the end of its copy, which would add to every interval
  window_due_ = std::max(
      std::chrono::steady_clock::now(),
      window_due_ + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(after))
  );
  std::this_thread::sleep_until(window_due_);
  WindowFrame frame;
  {
    std::lock_guard lock(window_mutex_);
    // with no window nothing was encoded, and the sync interval is waited out all the same (IDXGISwapChain::Present)
    if (window_frames_.empty())
      return;
    frame = std::move(window_frames_.front());
    window_frames_.pop_front();
  }
  if (!frame.buffer)
    return;
  // a top-down bitmap: negative height
  BITMAPINFO bitmap{{sizeof(BITMAPINFOHEADER), (LONG)frame.width, -(LONG)frame.height, 1, 32, BI_RGB}};
  // the window may be gone, and its own DC may be in use on its thread (CS_OWNDC): a cache DC, or no frame
  RECT client;
  HDC dc;
  if (!GetClientRect(window_, &client) || !(dc = GetDCEx(window_, nullptr, DCX_CACHE)))
    return;
  SetStretchBltMode(dc, COLORONCOLOR);
  StretchDIBits(
      dc, 0, 0, client.right, client.bottom, 0, 0, frame.width, frame.height, frame.pixels.get(), &bitmap, DIB_RGB_COLORS,
      SRCCOPY
  );
  ReleaseDC(window_, dc);
  WMT::MetalDrawable{}.countPresent(statistics_, frame.number);
}

HRESULT
Presenter::frameStatistics(DXGI_FRAME_STATISTICS *stats, double refresh_rate) {
  LARGE_INTEGER before, after, frequency;
  QueryPerformanceCounter(&before);
  auto shown = statistics_.get();
  QueryPerformanceCounter(&after);
  QueryPerformanceFrequency(&frequency);
  if (!shown.shown)
    return DXGI_ERROR_FRAME_STATISTICS_DISJOINT;
  // the host's clock was read between the two QPC reads
  auto qpc = (before.QuadPart + after.QuadPart) / 2 - LONGLONG((shown.now - shown.shown_time) * frequency.QuadPart);
  // the scheduler's last sample is the refresh the frame was shown at
  UINT refresh = UINT(std::llround((shown.shown_time - shown.since) * refresh_rate));
  *stats = {UINT(shown.shown), refresh, refresh, {.QuadPart = qpc}, {}};
  return S_OK;
}

void
Presenter::buildRenderPipelineState(bool is_pq, bool with_hdr_metadata, bool is_ms, bool gamma_enable) {
  auto pool = WMT::MakeAutoreleasePool();

  auto library = lib_.getLibrary();

  uint32_t true_data = true, false_data = false;
  WMTFunctionConstant constants[] = {
      {{&true_data}, WMTDataTypeBool, kPresentFCIndex_BackbufferSizeMatched},
      {{is_pq ? &true_data : &false_data}, WMTDataTypeBool, kPresentFCIndex_HDRPQ},
      {{with_hdr_metadata ? &true_data : &false_data}, WMTDataTypeBool, kPresentFCIndex_WithHDRMetadata},
      // linear values the target takes as sRGB bytes: an sRGB back buffer's, one said to be linear, or a linear color
      // space's in a GDI bitmap, where an sRGB target's own encoding misses D3D11.3 3.2.3.8 by up to 0.8 of a code
      {{Is_sRGBVariant(ConvertSwapChainFormat(source_format_)) || linear_content_ ||
                (!layer_ && colorspace_ & WMTColorSpaceSRGBLinear)
            ? &true_data
            : &false_data},
       WMTDataTypeBool, kPresentFCIndex_BackbufferIsSRGB},
      {{is_ms ? &true_data : &false_data}, WMTDataTypeBool, kPresentFCIndex_BackbufferIsMS},
      {{gamma_enable ? &true_data : &false_data}, WMTDataTypeBool, kPresentFCIndex_GammaEnabled},
      {{source_format_ == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM ? &true_data : &false_data}, WMTDataTypeBool,
       kPresentFCIndex_BackbufferIsXRBias},
  };

  WMT::Reference<WMT::Error> error;
  auto vs_present_quad = library.newFunction("vs_present_quad");
  auto fs_present_quad = library.newFunctionWithConstants("fs_present_quad", constants, std::size(constants), error);

  constants[0].data.set(&false_data);
  auto fs_present_quad_scaled =
      library.newFunctionWithConstants("fs_present_quad", constants, std::size(constants), error);
  {
    WMTRenderPipelineInfo present_pipeline;
    WMT::InitializeRenderPipelineInfo(present_pipeline);
    present_pipeline.colors[0].pixel_format = layer_props_.pixel_format;
    present_pipeline.vertex_function = vs_present_quad;
    present_pipeline.fragment_function = fs_present_quad;
    present_blit_ = device_.newRenderPipelineState(present_pipeline, error);
    present_pipeline.fragment_function = fs_present_quad_scaled;
    present_scale_ = device_.newRenderPipelineState(present_pipeline, error);
  }
}

} // namespace mullion
