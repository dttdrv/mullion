#pragma once

#include "mullion_pass.hpp"

namespace mullion {

inline WMTRenderPassInfo
BuildRenderPassInfo(const RenderEncoderData &pass) {
  WMTRenderPassInfo info;
  WMT::InitializeRenderPassInfo(info);
  auto attach = [](const auto &source, auto &target) {
    target.texture = source.attachment.texture();
    target.load_action = source.load_action;
    target.store_action = source.store_action;
    target.level = source.level;
    target.slice = source.slice;
    target.depth_plane = source.depth_plane;
  };
  for (unsigned i = 0; i < pass.colors.size(); ++i) {
    const auto &color = pass.colors[i];
    if (!color.attachment)
      continue;
    auto &target = info.colors[i];
    attach(color, target);
    target.clear_color = color.clear_color;
    target.resolve_texture = color.resolve_attachment.texture();
    target.resolve_level = color.resolve_level;
    target.resolve_slice = color.resolve_slice;
    target.resolve_depth_plane = color.resolve_depth_plane;
  }
  if (pass.depth.attachment) {
    attach(pass.depth, info.depth);
    info.depth.clear_depth = pass.depth.clear_depth;
  }
  if (pass.stencil.attachment) {
    attach(pass.stencil, info.stencil);
    info.stencil.clear_stencil = pass.stencil.clear_stencil;
  }
  info.default_raster_sample_count = pass.default_raster_sample_count;
  info.render_target_array_length = pass.render_target_array_length;
  info.render_target_width = pass.render_target_width;
  info.render_target_height = pass.render_target_height;
  return info;
}

inline WMTRenderPassInfo
BuildRenderPassInfo(const ResolveEncoderData &pass) {
  WMTRenderPassInfo info;
  WMT::InitializeRenderPassInfo(info);
  auto &color = info.colors[0];
  color.texture = pass.src.texture();
  color.load_action = WMTLoadActionLoad;
  color.store_action = pass.discards_src ? WMTStoreActionMultisampleResolve : WMTStoreActionStoreAndMultisampleResolve;
  color.resolve_texture = pass.dst.texture();
  return info;
}

} // namespace mullion
