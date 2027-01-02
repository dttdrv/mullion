/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once

#include "mullion_clear_regions.hpp"
#include "mullion_command.hpp"
#include "mullion_command_constants.hpp"
#include "mullion_command_context.hpp"
#include "mullion_format.hpp"
#include <bit>
#include <cmath>
#include <limits>

namespace mullion {

struct VolumeSlices {
  uint32_t first, count;
};

template <typename Context> class ClearUAV {
  struct TextureKernels {
    ComputeKernel plane, array, volume;
  };

  PassRecorder<Context> ctx_;
  ComputeKernel words_{"cs_clear_buffer_uint"}, uint_texels_{"cs_clear_tbuffer_uint"},
      float_texels_{"cs_clear_tbuffer_float"};
  TextureKernels uints_{{"cs_clear_texture2d_uint"}, {"cs_clear_texture2d_array_uint"}, {"cs_clear_texture3d_uint"}};
  TextureKernels floats_{{"cs_clear_texture2d_float"}, {"cs_clear_texture2d_array_float"}, {"cs_clear_texture3d_float"}};
  TextureKernels halves_{{"cs_clear_texture2d_half"}, {"cs_clear_texture2d_array_half"}, {"cs_clear_texture3d_half"}};

  static WMTPixelFormat
  integerView(WMTPixelFormat format) {
    if (format == WMTPixelFormatRG11B10Float || format == WMTPixelFormatRGB9E5Float)
      return WMTPixelFormatR32Uint;
    return MTLGetUnsignedIntegerFormat(format);
  }

  template <typename T>
  void
  dispatch(const std::array<T, 4> &color, uint32_t x, uint32_t y, uint32_t first_slice, WMTSize grid) {
    UAVClearArguments<T> args{color[0], color[1], color[2], color[3], x, y, first_slice};
    memcpy(ctx_.setComputeBytes(1, sizeof(args)), &args, sizeof(args));
    ctx_.dispatch(grid);
  }

public:
  explicit ClearUAV(Context &ctx) : ctx_(ctx) {}

  template <typename T>
  void
  buffer(const std::array<T, 4> &color, const Rc<Buffer> &buffer, BufferClearRange range,
         std::span<const RECT> rects) {
    if (!ctx_.startComputePass(words_, {32, 1, 1}))
      return;
    memcpy(ctx_.setComputeBytes(1, sizeof(uint32_t)), color.data(), sizeof(uint32_t));
    range.forEach(rects, [&](ClearBytes bytes) {
      ctx_.setComputeBuffer(0, buffer, bytes.offset, bytes.length, ResourceAccess::Write);
      ctx_.dispatch({bytes.length / sizeof(uint32_t), 1, 1});
    });
    ctx_.endPass();
  }

  template <typename T>
  void
  texels(std::array<T, 4> color, const Rc<Buffer> &buffer, BufferViewKey view, TexelClearRange range,
         std::span<const RECT> rects) {
    auto format = buffer->pixelFormat(view);
    if constexpr (std::is_same_v<T, float>) {
      if (IsIntegerFormat(format))
        return texels(clearColor(color, format), buffer, view, range, rects);
    } else {
      auto target = integerView(format);
      if (format != target)
        view = buffer->createView({.format = target, .write = true});
      color = clearColor(color, format);
    }

    auto &kernel = std::is_same_v<T, float> ? float_texels_ : uint_texels_;
    if (!ctx_.startComputePass(kernel, {32, 1, 1}))
      return;
    range.forEach(rects, [&](TexelClearRange region) {
      ctx_.setComputeTexelBuffer(0, buffer, view, ResourceAccess::Write, region.first);
      assert(region.first <= UINT32_MAX);
      dispatch(color, uint32_t(region.first), 0, 0, {region.count, 1, 1});
    });
    ctx_.endPass();
  }

  template <typename T>
  void
  texture(const std::array<T, 4> &color, const Rc<Texture> &texture, TextureViewKey view, VolumeSlices slices,
          std::span<const RECT> rects) {
    auto encode = [&](TextureKernels &kernels, const auto &value) {
      ComputeKernel *kernel;
      uint32_t depth;
      switch (texture->textureType(view)) {
      case WMTTextureType1D:
      case WMTTextureType2D:
        kernel = &kernels.plane;
        depth = 1;
        break;
      case WMTTextureType1DArray:
      case WMTTextureType2DArray:
        kernel = &kernels.array;
        depth = texture->arrayLength(view);
        break;
      case WMTTextureType3D:
        kernel = &kernels.volume;
        depth = slices.count ? slices.count : texture->depth(view);
        break;
      default:
        return;
      }

      constexpr WMTSize group =
          PassRecorder<Context>::command_model == CommandModel::Implicit ? WMTSize{8, 4, 1} : WMTSize{32, 1, 1};
      if (!ctx_.startComputePass(*kernel, group))
        return;
      ctx_.setComputeTexture(0, texture, view, ResourceAccess::Write);
      ForEachClearRect(rects, texture->width(view), texture->height(view), [&](ClearRect area) {
        dispatch(value, area.x, area.y, slices.first, {area.width, area.height, depth});
      });
      ctx_.endPass();
    };

    auto format = texture->pixelFormat(view);
    if constexpr (std::is_same_v<T, float>) {
      if (!IsIntegerFormat(format))
        return encode(floats_, color);
      return this->texture(clearColor(color, format), texture, view, slices, rects);
    } else {
      auto target = integerView(format);
      auto write = format == target || (texture->usage() & WMTTextureUsagePixelFormatView)
                       ? UIntClearWrite::IntegerView : GetUIntClearWrite(format);
      switch (write) {
      case UIntClearWrite::IntegerView:
        if (format != target)
          view = texture->checkViewUseFormat(view, target);
        return encode(uints_, clearColor(color, format));
      case UIntClearWrite::Half:
        return encode(halves_, clearColor(color, format));
      case UIntClearWrite::Unorm:
      case UIntClearWrite::Float: {
        auto ones = clearColor(std::array<uint32_t, 4>{~0u, ~0u, ~0u, ~0u}, format);
        std::array<float, 4> values;
        for (unsigned i = 0; i < 4; i++)
          values[i] = write == UIntClearWrite::Float ? std::bit_cast<float>(color[i]) : float(color[i] & ones[i]) / ones[i];
        return encode(floats_, values);
      }
      case UIntClearWrite::SmallFloat: {
        // the unsigned channels of RG11B10 use half's exponent. D12 blits NaNs to preserve their payloads.
        auto decode = [](uint32_t bits, int m) {
          uint32_t e = bits >> m, mantissa = bits & ((1u << m) - 1);
          if (e == 31)
            return mantissa ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
          return e ? std::ldexp(float(mantissa | 1u << m), int(e) - 15 - m) : std::ldexp(float(mantissa), -14 - m);
        };
        return encode(floats_, std::array<float, 4>{
            decode(color[0] & 0x7ff, 6), decode(color[1] & 0x7ff, 6), decode(color[2] & 0x3ff, 5), 1.0f
        });
      }
      }
    }
  }

  // integer clears copy channel bits without conversion (D3D11.3 5.2.3.2).
  static std::array<uint32_t, 4>
  clearColor(const std::array<uint32_t, 4> &color, WMTPixelFormat source_format) {
    std::array<uint32_t, 4> packed{};
    switch (source_format) {
    case WMTPixelFormatA8Unorm:
      packed[0] = color[3] & 0xff;
      break;
    case WMTPixelFormatR8Unorm:
    case WMTPixelFormatR8Unorm_sRGB:
    case WMTPixelFormatR8Snorm:
    case WMTPixelFormatR8Uint:
    case WMTPixelFormatR8Sint:
    case WMTPixelFormatRG8Unorm_sRGB:
    case WMTPixelFormatRG8Snorm:
    case WMTPixelFormatRG8Unorm:
    case WMTPixelFormatRG8Uint:
    case WMTPixelFormatRG8Sint:
    case WMTPixelFormatRGBA8Unorm:
    case WMTPixelFormatRGBA8Unorm_sRGB:
    case WMTPixelFormatRGBA8Snorm:
    case WMTPixelFormatRGBA8Uint:
    case WMTPixelFormatRGBA8Sint:
      packed[0] = color[0] & 0xff;
      packed[1] = color[1] & 0xff;
      packed[2] = color[2] & 0xff;
      packed[3] = color[3] & 0xff;
      break;
    case WMTPixelFormatBGRA8Unorm:
    case WMTPixelFormatBGRA8Unorm_sRGB:
    case WMTPixelFormatBGRX8Unorm:
    case WMTPixelFormatBGRX8Unorm_sRGB:
      packed[0] = color[2] & 0xff;
      packed[1] = color[1] & 0xff;
      packed[2] = color[0] & 0xff;
      packed[3] = color[3] & 0xff;
      break;
    case WMTPixelFormatR16Unorm:
    case WMTPixelFormatR16Snorm:
    case WMTPixelFormatR16Uint:
    case WMTPixelFormatR16Sint:
    case WMTPixelFormatR16Float:
    case WMTPixelFormatRG16Unorm:
    case WMTPixelFormatRG16Snorm:
    case WMTPixelFormatRG16Uint:
    case WMTPixelFormatRG16Sint:
    case WMTPixelFormatRG16Float:
    case WMTPixelFormatRGBA16Unorm:
    case WMTPixelFormatRGBA16Snorm:
    case WMTPixelFormatRGBA16Uint:
    case WMTPixelFormatRGBA16Sint:
    case WMTPixelFormatRGBA16Float:
      packed[0] = color[0] & 0xffff;
      packed[1] = color[1] & 0xffff;
      packed[2] = color[2] & 0xffff;
      packed[3] = color[3] & 0xffff;
      break;
    case WMTPixelFormatRGB10A2Unorm:
    case WMTPixelFormatRGB10A2Uint:
      packed[0] = color[0] & 0x3ff;
      packed[1] = color[1] & 0x3ff;
      packed[2] = color[2] & 0x3ff;
      packed[3] = color[3] & 0x3;
      break;
    case WMTPixelFormatBGR10A2Unorm:
    case WMTPixelFormatBGR10_XR:
    case WMTPixelFormatBGR10_XR_sRGB:
      packed[0] = color[2] & 0x3ff;
      packed[1] = color[1] & 0x3ff;
      packed[2] = color[0] & 0x3ff;
      packed[3] = color[3] & 0x3;
      break;
    case WMTPixelFormatRG11B10Float:
      // interpreted as R32Uint
      packed[0] = ((color[0] & 0x7FF) << 0) | ((color[1] & 0x7FF) << 11) | ((color[2] & 0x3FF) << 22);
      break;
    // interpreted as R16Uint, in DXGI_FORMAT's order of fields from the low bit
    case WMTPixelFormatB5G6R5Unorm:
      packed[0] = (color[2] & 0x1f) | (color[1] & 0x3f) << 5 | (color[0] & 0x1f) << 11;
      break;
    case WMTPixelFormatBGR5A1Unorm:
      packed[0] = (color[2] & 0x1f) | (color[1] & 0x1f) << 5 | (color[0] & 0x1f) << 10 | (color[3] & 1) << 15;
      break;
    case WMTPixelFormatBGRA4Unorm:
      packed[0] = (color[2] & 0xf) | (color[1] & 0xf) << 4 | (color[0] & 0xf) << 8 | (color[3] & 0xf) << 12;
      break;
    case WMTPixelFormatRGB9E5Float:
      // interpreted as R32Uint
      packed[0] = ((color[0] & 0x1FF) << 0) | ((color[1] & 0x1FF) << 9) | ((color[2] & 0x1FF) << 18) |
                  ((color[3] & 0b11111) << 27);
      break;
    default:
      packed = color;
      break;
    }
    return packed;
  };

  static std::array<uint32_t, 4>
  clearColor(const std::array<float, 4> &color, WMTPixelFormat format) {
    // ClearView clamps integer inputs, then rounds toward zero (D3D11.3 5.2.3.3).
    WMTClearColor converted{color[0], color[1], color[2], color[3]};
    SanitizeRTVClearColor(format, converted);
    return {uint32_t(int64_t(converted.r)), uint32_t(int64_t(converted.g)),
            uint32_t(int64_t(converted.b)), uint32_t(int64_t(converted.a))};
  }

};

template <typename Context> class ClearRTV {
public:
  // `lib` has the pipelines and depth stencil states, which every context of the device shares
  ClearRTV(InternalCommandLibrary &lib, Context &ctx) : lib_(lib), ctx_(ctx) {}

  // `resolve`: the rectangles are resolved into, one plane at a time, instead of cleared
  void
  begin(Rc<Texture> texture, TextureViewKey view, uint32_t depth_plane, uint32_t dsv_flag = 0, bool resolve = false) {
    assert(!clearing_texture_);

    auto pso = lib_.ClearPipeline(texture->pixelFormat(view), texture->sampleCount(), dsv_flag, resolve);

    if (!pso)
      return;

    auto width = texture->width(view);
    auto height = texture->height(view);

    ctx_.startRenderPass();
    if (dsv_flag)
      ctx_.setDepthStencilAttachment(texture, view, dsv_flag);
    else
      ctx_.setColorAttachment(0, texture, view, depth_plane);
    ctx_.setRenderPSO(pso);
    ctx_.setViewport({0.0, 0.0, (double)width, (double)height, 0.0, 1.0});

    ctx_.setDepthStencilState(lib_.ClearDepthStencilState(dsv_flag));

    clearing_texture_ = std::move(texture);
    clearing_texture_view_ = view;
  }

  void
  clear(
      uint32_t offset_x, uint32_t offset_y, uint32_t width, uint32_t height, uint32_t array_length,
      const std::array<float, 4> &color
  ) {
    if (!clearing_texture_)
      return;
    ctx_.setScissorRect({offset_x, offset_y, width, height});
    auto temp = ctx_.setFragmentBytes(kCustomBufferArgumentIndex0, sizeof(color));
    memcpy(temp, color.data(), sizeof(color));
    ctx_.draw(WMTPrimitiveTypeTriangle, 0, 3, 0, std::max(array_length, 1u));
  }

  void
  clear(uint32_t offset_x, uint32_t offset_y, uint32_t width, uint32_t height, float depth, uint8_t stencil) {
    if (!clearing_texture_)
      return;
    ctx_.setScissorRect({offset_x, offset_y, width, height});
    const std::array<float, 4> color = {depth, depth, depth, depth};
    auto temp = ctx_.setFragmentBytes(kCustomBufferArgumentIndex0, sizeof(color));
    memcpy(temp, color.data(), sizeof(color));
    ctx_.setStencilReference(stencil, stencil);
    ctx_.draw(WMTPrimitiveTypeTriangle, 0, 3, 0, std::max(clearing_texture_->arrayLength(clearing_texture_view_), 1u));
  }

  // a rectangle from the samples of a multisampled source `offset` away, by a D3D12_RESOLVE_MODE (fs_resolve_*)
  void
  resolve(
      uint32_t offset_x, uint32_t offset_y, uint32_t width, uint32_t height, const Rc<Texture> &src, uint64_t src_view,
      int32_t src_x, int32_t src_y, uint32_t mode
  ) {
    if (!clearing_texture_)
      return;
    ctx_.setScissorRect({offset_x, offset_y, width, height});
    ctx_.setFragmentTexture(0, src, src_view);
    const int32_t args[4] = {src_x - (int32_t)offset_x, src_y - (int32_t)offset_y, (int32_t)mode};
    memcpy(ctx_.setFragmentBytes(kCustomBufferArgumentIndex0, sizeof(args)), args, sizeof(args));
    ctx_.draw(WMTPrimitiveTypeTriangle, 0, 3, 0, 1);
  }

  void
  end() {
    if (!clearing_texture_)
      return;
    ctx_.endPass();
    clearing_texture_ = nullptr;
    clearing_texture_view_ = 0;
  }

  InternalCommandLibrary &lib_;
  PassRecorder<Context> ctx_;
  Rc<Texture> clearing_texture_;
  TextureViewKey clearing_texture_view_;
};

} // namespace mullion