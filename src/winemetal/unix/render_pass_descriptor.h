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

// a reused descriptor owns only the textures still attached to it
struct WMTRenderAttachments {
  uint8_t colors, resolves;
  bool depth, stencil;
};

static inline struct WMTRenderAttachments
wmt_set_attachments(id descriptor, const struct WMTRenderPassInfo *info, struct WMTRenderAttachments old) {
  struct WMTRenderAttachments live = {};
  MTLRenderPassColorAttachmentDescriptorArray *colors = [descriptor colorAttachments];
  for (unsigned i = 0; i < sizeof(info->colors) / sizeof(info->colors[0]); i++) {
    const struct WMTColorAttachmentInfo *color = &info->colors[i];
    uint8_t bit = (uint8_t)(1u << i);
    if (color->texture) {
      live.colors |= bit;
      if (color->resolve_texture)
        live.resolves |= bit;
      wmt_set_color_attachment(colors[i], color);
    } else if (old.colors & bit) {
      colors[i].texture = nil;
    }
  }
  for (unsigned drop = old.resolves & ~live.resolves; drop; drop &= drop - 1)
    colors[__builtin_ctz(drop)].resolveTexture = nil;

  if (info->depth.texture) {
    live.depth = true;
    MTLRenderPassDepthAttachmentDescriptor *att = [descriptor depthAttachment];
    att.clearDepth = info->depth.clear_depth;
    att.depthPlane = info->depth.depth_plane;
    att.level = info->depth.level;
    att.slice = info->depth.slice;
    att.texture = (id<MTLTexture>)info->depth.texture;
    att.loadAction = (MTLLoadAction)info->depth.load_action;
    att.storeAction = (MTLStoreAction)info->depth.store_action;
  } else if (old.depth) {
    [descriptor depthAttachment].texture = nil;
  }
  if (info->stencil.texture) {
    live.stencil = true;
    MTLRenderPassStencilAttachmentDescriptor *att = [descriptor stencilAttachment];
    att.clearStencil = info->stencil.clear_stencil;
    att.depthPlane = info->stencil.depth_plane;
    att.level = info->stencil.level;
    att.slice = info->stencil.slice;
    att.texture = (id<MTLTexture>)info->stencil.texture;
    att.loadAction = (MTLLoadAction)info->stencil.load_action;
    att.storeAction = (MTLStoreAction)info->stencil.store_action;
  } else if (old.stencil) {
    [descriptor stencilAttachment].texture = nil;
  }
  return live;
}
