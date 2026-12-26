#pragma once

#import <Metal/Metal.h>
#include "../winemetal.h"

static inline void
wmt_set_color_attachment(MTLRenderPassColorAttachmentDescriptor *att, const struct WMTColorAttachmentInfo *color) {
  att.texture = (id<MTLTexture>)color->texture;
  att.level = color->level;
  att.slice = color->slice;
  att.depthPlane = color->depth_plane;
  att.loadAction = (MTLLoadAction)color->load_action;
  att.storeAction = (MTLStoreAction)color->store_action;
  if (color->load_action == WMTLoadActionClear) {
    att.clearColor = MTLClearColorMake(
        color->clear_color.r, color->clear_color.g, color->clear_color.b, color->clear_color.a
    );
  }
  if (color->resolve_texture) {
    att.resolveTexture = (id<MTLTexture>)color->resolve_texture;
    att.resolveLevel = color->resolve_level;
    att.resolveSlice = color->resolve_slice;
    att.resolveDepthPlane = color->resolve_depth_plane;
  }
}

static inline void
wmt_fill_render_pass_color_attachments(MTLRenderPassDescriptor *descriptor, const struct WMTRenderPassInfo *info) {
  MTLRenderPassColorAttachmentDescriptorArray *colors = descriptor.colorAttachments;
  for (unsigned i = 0; i < sizeof(info->colors) / sizeof(info->colors[0]); i++) {
    if (info->colors[i].texture)
      wmt_set_color_attachment(colors[i], &info->colors[i]);
  }
}
