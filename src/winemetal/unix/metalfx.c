#include <string.h>
#include <simd/simd.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#include "objc/objc-runtime.h"
#include "bridge_internal.h"
#include "metal3_internal.h"

bool
unix_MTLDevice_supportsFXSpatialScaler(obj_handle_t device) {
  id<MTLDevice> metal_device = (id<MTLDevice>)device;
  if (@available(macOS 26.0, *)) {
    return [MTLFXSpatialScalerDescriptor supportsMetal4FX:metal_device];
  } else {
    return [MTLFXSpatialScalerDescriptor supportsDevice:metal_device];
  }
}
bool
unix_MTLDevice_supportsFXTemporalScaler(obj_handle_t device) {
  id<MTLDevice> metal_device = (id<MTLDevice>)device;
  if (@available(macOS 26.0, *)) {
    return [MTLFXTemporalScalerDescriptor supportsMetal4FX:metal_device];
  } else {
    return [MTLFXTemporalScalerDescriptor supportsDevice:metal_device];
  }
}

// whether the descriptor takes what the info asks of the motion vectors
static bool
temporal_scaler_motion(MTLFXTemporalScalerDescriptor *desc, const struct WMTFXTemporalScalerInfo *info) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
  if (@available(macOS 27.0, *)) {
    desc.jitteredMotionVectorsEnabled = info->jittered_motion_vectors;
    if (info->output_resolution_motion_vectors) {
      if (![desc respondsToSelector:@selector(setOutputResolutionMotionVectorsEnabled:)])
        return false;
      desc.outputResolutionMotionVectorsEnabled = YES;
    }
    return true;
  }
#endif
  return !info->jittered_motion_vectors && !info->output_resolution_motion_vectors;
}

// a mask of how much each pixel takes of its current color, where the info has one (macOS 14.4)
static void
temporal_scaler_reactive(MTLFXTemporalScalerDescriptor *desc, const struct WMTFXTemporalScalerInfo *info) {
  if (info->reactive_mask_format == WMTPixelFormatInvalid)
    return;
  desc.reactiveMaskTextureEnabled = YES;
  desc.reactiveMaskTextureFormat = to_metal_pixel_format(info->reactive_mask_format);
}

// A texture of a scaler's warm-up frame: one MetalFX reads or writes, whose content is never looked at
static id<MTLTexture>
warm_texture(id<MTLDevice> device, enum WMTPixelFormat format, uint32_t width, uint32_t height, MTLTextureUsage usage) {
  MTLTextureDescriptor *desc;
  if (format == WMTPixelFormatInvalid)
    return nil;
  desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:to_metal_pixel_format(format)
                                                            width:width
                                                           height:height
                                                        mipmapped:NO];
  desc.usage = usage;
  desc.storageMode = MTLStorageModePrivate;
  return [device newTextureWithDescriptor:desc];
}

static bool
temporal_scaler_warm_inputs3(
    id<MTLDevice> device, id<MTLFXTemporalScaler> scaler, const struct WMTFXTemporalScalerInfo *info,
    id<MTLTexture> textures[5]
) {
  bool output_motion = info->output_resolution_motion_vectors;
  textures[0] =
      warm_texture(device, info->color_format, info->input_width, info->input_height, scaler.colorTextureUsage);
  textures[1] =
      warm_texture(device, info->depth_format, info->input_width, info->input_height, scaler.depthTextureUsage);
  textures[2] = warm_texture(device, info->motion_format, output_motion ? info->output_width : info->input_width,
                             output_motion ? info->output_height : info->input_height, scaler.motionTextureUsage);
  textures[3] =
      warm_texture(device, info->output_format, info->output_width, info->output_height, scaler.outputTextureUsage);
  textures[4] = warm_texture(device, info->reactive_mask_format, info->input_width, info->input_height,
                             scaler.reactiveTextureUsage);
  if (!textures[0] || !textures[1] || !textures[2] || !textures[3])
    return false;
  scaler.colorTexture = textures[0];
  scaler.depthTexture = textures[1];
  scaler.motionTexture = textures[2];
  scaler.outputTexture = textures[3];
  if (textures[4])
    scaler.reactiveMaskTexture = textures[4];
  scaler.inputContentWidth = info->warm_content_width;
  scaler.inputContentHeight = info->warm_content_height;
  scaler.reset = YES;
  scaler.motionVectorScaleX = 1.0f;
  scaler.motionVectorScaleY = 1.0f;
  return true;
}

static void
temporal_scaler_warm3(id<MTLDevice> device, id<MTLFXTemporalScaler> scaler, const struct WMTFXTemporalScalerInfo *info) {
  @autoreleasepool {
    id<MTLTexture> textures[5] = {nil, nil, nil, nil, nil};
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (queue && temporal_scaler_warm_inputs3(device, scaler, info, textures)) {
      id<MTLCommandBuffer> cmdbuf = [queue commandBuffer];
      if (cmdbuf) {
        [scaler encodeToCommandBuffer:cmdbuf];
        [cmdbuf commit];
        [cmdbuf waitUntilCompleted];
      }
    }
    for (unsigned i = 0; i < 5; i++)
      [textures[i] release];
    [queue release];
  }
}

// The textures of a temporal scaler's warm-up frame, set on the scaler. They stay the scaler's until its first frame
// names others. false without one of them
API_AVAILABLE(macos(26.0))
static bool
temporal_scaler_warm_inputs(
    id<MTLDevice> device, id<MTL4FXTemporalScaler> scaler, const struct WMTFXTemporalScalerInfo *info,
    id<MTLTexture> textures[5]
) {
  bool output_motion = info->output_resolution_motion_vectors;
  textures[0] =
      warm_texture(device, info->color_format, info->input_width, info->input_height, scaler.colorTextureUsage);
  textures[1] =
      warm_texture(device, info->depth_format, info->input_width, info->input_height, scaler.depthTextureUsage);
  textures[2] = warm_texture(device, info->motion_format, output_motion ? info->output_width : info->input_width,
                             output_motion ? info->output_height : info->input_height, scaler.motionTextureUsage);
  textures[3] =
      warm_texture(device, info->output_format, info->output_width, info->output_height, scaler.outputTextureUsage);
  textures[4] = warm_texture(device, info->reactive_mask_format, info->input_width, info->input_height,
                             scaler.reactiveTextureUsage);
  if (!textures[0] || !textures[1] || !textures[2] || !textures[3])
    return false;
  scaler.colorTexture = textures[0];
  scaler.depthTexture = textures[1];
  scaler.motionTexture = textures[2];
  scaler.outputTexture = textures[3];
  if (textures[4])
    scaler.reactiveMaskTexture = textures[4];
  scaler.inputContentWidth = info->warm_content_width;
  scaler.inputContentHeight = info->warm_content_height;
  scaler.reset = YES;
  scaler.motionVectorScaleX = 1.0f;
  scaler.motionVectorScaleY = 1.0f;
  return true;
}

#if __MAC_OS_X_VERSION_MAX_ALLOWED < 270000
// the public MTLFXTemporalScalerBase properties are available at runtime even when built with an older SDK.
@protocol WMTTemporalOffsets <NSObject>
@property(nonatomic) NSUInteger colorContentOffsetX, colorContentOffsetY;
@property(nonatomic) NSUInteger depthContentOffsetX, depthContentOffsetY;
@property(nonatomic) NSUInteger motionContentOffsetX, motionContentOffsetY;
@property(nonatomic) NSUInteger reactiveMaskContentOffsetX, reactiveMaskContentOffsetY;
@end
#endif

static void
temporal_scaler_offsets(id<MTLFXTemporalScalerBase> scaler, const struct WMTFXTemporalScalerProps *props) {
  if (@available(macOS 27.0, *)) {
    if (![scaler respondsToSelector:@selector(setColorContentOffsetX:)])
      return;
#if __MAC_OS_X_VERSION_MAX_ALLOWED < 270000
    id<WMTTemporalOffsets> offsets = (id)scaler;
#else
    id<MTLFXTemporalScalerBase> offsets = scaler;
#endif
    offsets.colorContentOffsetX = props->color_offset_x;
    offsets.colorContentOffsetY = props->color_offset_y;
    offsets.depthContentOffsetX = props->depth_offset_x;
    offsets.depthContentOffsetY = props->depth_offset_y;
    offsets.motionContentOffsetX = props->motion_offset_x;
    offsets.motionContentOffsetY = props->motion_offset_y;
    offsets.reactiveMaskContentOffsetX = props->reactive_offset_x;
    offsets.reactiveMaskContentOffsetY = props->reactive_offset_y;
  }
}

// the scaler scales one frame of its own and the call waits for it
API_AVAILABLE(macos(26.0))
static void
temporal_scaler_warm(
    id<MTLDevice> device, id<MTL4FXTemporalScaler> scaler, const struct WMTFXTemporalScalerInfo *info
) {
  @autoreleasepool {
    id<MTLTexture> textures[5] = {nil, nil, nil, nil, nil};
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> cmdbuf = [device newCommandBuffer];
    MTLResidencySetDescriptor *set_desc = [[MTLResidencySetDescriptor alloc] init];
    id<MTLResidencySet> set = [device newResidencySetWithDescriptor:set_desc error:nil];
    MTL4CommitOptions *options = [[MTL4CommitOptions alloc] init];
    id<MTLFence> fence = [device newFence];
    if (queue && allocator && cmdbuf && set && options && fence &&
        temporal_scaler_warm_inputs(device, scaler, info, textures)) {
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      for (unsigned i = 0; i < 5; i++)
        if (textures[i])
          [set addAllocation:textures[i]];
      [set commit];
      [queue addResidencySet:set];
      scaler.fence = fence;
      [cmdbuf beginCommandBufferWithAllocator:allocator];
      [scaler encodeToCommandBuffer:cmdbuf];
      [cmdbuf endCommandBuffer];
      [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        dispatch_semaphore_signal(done);
      }];
      [queue commit:&cmdbuf count:1 options:options];
      // a frame that never completes (a GPU that stopped) does not hold the scaler back for ever
      dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_SEC));
      [queue removeResidencySet:set];
      dispatch_release(done);
    }
    for (unsigned i = 0; i < 5; i++)
      [textures[i] release];
    [fence release];
    [options release];
    [set release];
    [set_desc release];
    [cmdbuf release];
    [allocator release];
    [queue release];
  }
}

obj_handle_t
unix_MTLDevice_newSpatialScaler(obj_handle_t device_handle, const struct WMTFXSpatialScalerInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    MTLFXSpatialScalerDescriptor *desc = [[[MTLFXSpatialScalerDescriptor alloc] init] autorelease];
    desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
    desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
    desc.inputWidth = info->input_width;
    desc.inputHeight = info->input_height;
    desc.outputWidth = info->output_width;
    desc.outputHeight = info->output_height;
    if (info->hdr)
      desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModeHDR;
    if (@available(macOS 26.0, *)) {
      id<MTL4Compiler> compiler;
      if (![MTLFXSpatialScalerDescriptor supportsMetal4FX:device] || !(compiler = device_compiler(device)))
        return NULL_OBJECT_HANDLE;
      return (obj_handle_t)[desc newSpatialScalerWithDevice:device compiler:compiler];
    } else {
      return (obj_handle_t)[desc newSpatialScalerWithDevice:device];
    }
  }
}

obj_handle_t
unix_MTLDevice_newTemporalScaler(obj_handle_t device_handle, const struct WMTFXTemporalScalerInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    MTLFXTemporalScalerDescriptor *desc = [[[MTLFXTemporalScalerDescriptor alloc] init] autorelease];
    if (!temporal_scaler_motion(desc, info))
      return NULL_OBJECT_HANDLE;
    desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
    desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
    desc.depthTextureFormat = to_metal_pixel_format(info->depth_format);
    desc.motionTextureFormat = to_metal_pixel_format(info->motion_format);
    desc.inputWidth = info->input_width;
    desc.inputHeight = info->input_height;
    desc.outputWidth = info->output_width;
    desc.outputHeight = info->output_height;
    desc.inputContentMaxScale = info->input_content_max_scale;
    desc.inputContentMinScale = info->input_content_min_scale;
    desc.inputContentPropertiesEnabled = info->input_content_properties_enabled;
    desc.requiresSynchronousInitialization = info->requires_synchronous_initialization;
    desc.autoExposureEnabled = info->auto_exposure;
    temporal_scaler_reactive(desc, info);

    if (@available(macOS 26.0, *)) {
      id<MTL4Compiler> compiler;
      if (![MTLFXTemporalScalerDescriptor supportsMetal4FX:device] || !(compiler = device_compiler(device)))
        return NULL_OBJECT_HANDLE;
      id<MTL4FXTemporalScaler> scaler = [desc newTemporalScalerWithDevice:device compiler:compiler];
      if (scaler && info->warm_content_width && info->warm_content_height)
        temporal_scaler_warm(device, scaler, info);
      return (obj_handle_t)scaler;
    } else {
      id<MTLFXTemporalScaler> scaler = [desc newTemporalScalerWithDevice:device];
      if (scaler && info->warm_content_width && info->warm_content_height)
        temporal_scaler_warm3(device, scaler, info);
      return (obj_handle_t)scaler;
    }
  }
}

obj_handle_t
unix_MTLDevice_newDenoisedScaler(obj_handle_t device_handle, const struct WMTFXDenoisedScalerInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    if (@available(macOS 26.0, *)) {
      MTLFXTemporalDenoisedScalerDescriptor *desc;
      id<MTL4Compiler> compiler;
      if (![MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:device] || !(compiler = device_compiler(device)))
        return NULL_OBJECT_HANDLE;
      desc = [[MTLFXTemporalDenoisedScalerDescriptor alloc] init];
      desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
      desc.depthTextureFormat = to_metal_pixel_format(info->depth_format);
      desc.motionTextureFormat = to_metal_pixel_format(info->motion_format);
      desc.diffuseAlbedoTextureFormat = to_metal_pixel_format(info->diffuse_albedo_format);
      desc.specularAlbedoTextureFormat = to_metal_pixel_format(info->specular_albedo_format);
      desc.normalTextureFormat = to_metal_pixel_format(info->normal_format);
      desc.roughnessTextureFormat = to_metal_pixel_format(info->roughness_format);
      desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
      if (info->specular_hit_distance_format != WMTPixelFormatInvalid) {
        desc.specularHitDistanceTextureEnabled = YES;
        desc.specularHitDistanceTextureFormat = to_metal_pixel_format(info->specular_hit_distance_format);
      }
      desc.inputWidth = info->input_width;
      desc.inputHeight = info->input_height;
      desc.outputWidth = info->output_width;
      desc.outputHeight = info->output_height;
      desc.autoExposureEnabled = info->auto_exposure;
      desc.requiresSynchronousInitialization = info->requires_synchronous_initialization;
      obj_handle_t ret = (obj_handle_t)[desc newTemporalDenoisedScalerWithDevice:device compiler:compiler];
      [desc release];
      return ret;
    } else {
      return NULL_OBJECT_HANDLE;
    }
  }
}

/* the interpolator keeps the last frame's color itself (requiresPrevColorTexture, macOS 27) */
obj_handle_t
unix_MTLDevice_newFrameInterpolator(obj_handle_t device_handle, const struct WMTFXFrameInterpolatorInfo *info) {
  @autoreleasepool {
    if (wmt_legacy_host())
      return NULL_OBJECT_HANDLE;
    if (@available(macOS 27.0, *)) {
      id<MTLDevice> device = (id<MTLDevice>)device_handle;
      MTLFXFrameInterpolatorDescriptor *desc;
      id<MTL4Compiler> compiler;
      if (![MTLFXFrameInterpolatorDescriptor supportsMetal4FX:device] || !(compiler = device_compiler(device)))
        return NULL_OBJECT_HANDLE;
      desc = [[MTLFXFrameInterpolatorDescriptor alloc] init];
      desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
      desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
      desc.depthTextureFormat = to_metal_pixel_format(info->depth_format);
      desc.motionTextureFormat = to_metal_pixel_format(info->motion_format);
      if (info->ui_format != WMTPixelFormatInvalid)
        desc.uiTextureFormat = to_metal_pixel_format(info->ui_format);
      desc.inputWidth = info->input_width;
      desc.inputHeight = info->input_height;
      desc.outputWidth = info->output_width;
      desc.outputHeight = info->output_height;
      // by name: the property came with the macOS 27 SDK, and a build with an earlier one still makes interpolators
      // where the system has it. a descriptor without it would want the last frame's color from us, so makes none
      SEL keeps_color = sel_registerName("setRequiresPrevColorTexture:");
      if (![desc respondsToSelector:keeps_color]) {
        [desc release];
        return NULL_OBJECT_HANDLE;
      }
      ((void (*)(id, SEL, BOOL))objc_msgSend)(desc, keeps_color, NO);
      obj_handle_t ret = (obj_handle_t)[desc newFrameInterpolatorWithDevice:device compiler:compiler];
      [desc release];
      return ret;
    }
    return NULL_OBJECT_HANDLE;
  }
}

static void
wmt3_metalfx_fail(obj_handle_t cmdbuf, NSString *message) {
  if (!wmt3_is_buffer(cmdbuf))
    return;
  WMT3Buffer *buffer = (WMT3Buffer *)cmdbuf;
  if (buffer->feedback.error)
    return;
  NSError *error = [[NSError alloc] initWithDomain:WMT3_ERROR_DOMAIN
                                              code:1
                                          userInfo:@{NSLocalizedDescriptionKey : message}];
  [buffer failWithError:error];
  [error release];
}

bool
unix_MTLDevice_supportsFXDenoisedScaler(obj_handle_t device) {
  // "MetalFX denoised upscaling", Apple9
  if (@available(macOS 26.0, *)) {
    return [MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:(id<MTLDevice>)device];
  } else {
    return false;
  }
}

void
unix_MTLDevice_temporalScalerSupport(obj_handle_t device_handle, struct WMTFXTemporalScalerSupport *support) {
  id<MTLDevice> device = (id<MTLDevice>)device_handle;
  if (wmt_legacy_host()) {
    support->input_content_min_scale = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:device];
    support->input_content_max_scale = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:device];
    support->content_offsets = false;
    support->output_resolution_motion_vectors = false;
    return;
  }
  support->input_content_min_scale = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:device];
  support->input_content_max_scale = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:device];
  support->content_offsets = support->output_resolution_motion_vectors = false;
  if (@available(macOS 27.0, *)) {
    support->content_offsets = true;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    support->output_resolution_motion_vectors =
        [MTLFXTemporalScalerDescriptor instancesRespondToSelector:@selector(setOutputResolutionMotionVectorsEnabled:)];
#endif
  }
}

void
unix_MTL4CommandBuffer_encodeSpatialScale(
    obj_handle_t cmdbuf, obj_handle_t scaler_handle, obj_handle_t color, obj_handle_t output, obj_handle_t fence,
    uint32_t content_width, uint32_t content_height
) {
  if (@available(macOS 26.0, *)) {
    id<MTL4FXSpatialScaler> scaler = (id<MTL4FXSpatialScaler>)scaler_handle;
    scaler.inputContentWidth = content_width ? content_width : scaler.inputWidth;
    scaler.inputContentHeight = content_height ? content_height : scaler.inputHeight;
    scaler.colorTexture = (id<MTLTexture>)color;
    scaler.outputTexture = (id<MTLTexture>)output;
    scaler.fence = (id<MTLFence>)fence;
    [scaler encodeToCommandBuffer:scaling_commands(cmdbuf, (const obj_handle_t[]){color, output}, 2)];
  } else {
    if (!scaler_handle) {
      wmt3_metalfx_fail(cmdbuf, @"spatial scaler is missing");
      return;
    }
    id<MTLFXSpatialScaler> scaler = (id<MTLFXSpatialScaler>)scaler_handle;
    scaler.inputContentWidth = content_width ? content_width : scaler.inputWidth;
    scaler.inputContentHeight = content_height ? content_height : scaler.inputHeight;
    scaler.colorTexture = (id<MTLTexture>)color;
    scaler.outputTexture = (id<MTLTexture>)output;
    scaler.fence = (id<MTLFence>)fence;
    id<MTLCommandBuffer> commands = wmt3_scaling_commands(cmdbuf, (const obj_handle_t[]){color, output}, 2);
    if (!commands) {
      wmt3_metalfx_fail(cmdbuf, @"spatial scaler has no command buffer");
      return;
    }
    [scaler encodeToCommandBuffer:commands];
  }
}

void
unix_MTL4CommandBuffer_encodeTemporalScale(
    obj_handle_t cmdbuf, obj_handle_t scaler_handle, obj_handle_t color, obj_handle_t output, obj_handle_t depth,
    obj_handle_t motion, obj_handle_t exposure, obj_handle_t reactive, obj_handle_t fence,
    const struct WMTFXTemporalScalerProps *props
) {
  if (@available(macOS 26.0, *)) {
    id<MTL4FXTemporalScaler> scaler = (id<MTL4FXTemporalScaler>)scaler_handle;
    const obj_handle_t textures[] = {color, output, depth, motion, exposure, reactive};
    scaler.colorTexture = (id<MTLTexture>)color;
    scaler.outputTexture = (id<MTLTexture>)output;
    scaler.depthTexture = (id<MTLTexture>)depth;
    scaler.motionTexture = (id<MTLTexture>)motion;
    scaler.exposureTexture = (id<MTLTexture>)exposure;
    scaler.reactiveMaskTexture = (id<MTLTexture>)reactive;
    scaler.fence = (id<MTLFence>)fence;
    scaler.inputContentWidth = props->input_content_width;
    scaler.inputContentHeight = props->input_content_height;
    scaler.reset = props->reset;
    scaler.depthReversed = props->depth_reversed;
    scaler.motionVectorScaleX = props->motion_vector_scale_x;
    scaler.motionVectorScaleY = props->motion_vector_scale_y;
    scaler.jitterOffsetX = props->jitter_offset_x;
    scaler.jitterOffsetY = props->jitter_offset_y;
    scaler.preExposure = props->pre_exposure;
    temporal_scaler_offsets(scaler, props);
    [scaler encodeToCommandBuffer:scaling_commands(cmdbuf, textures, sizeof(textures) / sizeof(textures[0]))];
  } else {
    if (!scaler_handle) {
      wmt3_metalfx_fail(cmdbuf, @"temporal scaler is missing");
      return;
    }
    id<MTLFXTemporalScaler> scaler = (id<MTLFXTemporalScaler>)scaler_handle;
    const obj_handle_t textures[] = {color, output, depth, motion, exposure, reactive};
    scaler.colorTexture = (id<MTLTexture>)color;
    scaler.outputTexture = (id<MTLTexture>)output;
    scaler.depthTexture = (id<MTLTexture>)depth;
    scaler.motionTexture = (id<MTLTexture>)motion;
    scaler.exposureTexture = (id<MTLTexture>)exposure;
    scaler.reactiveMaskTexture = (id<MTLTexture>)reactive;
    scaler.fence = (id<MTLFence>)fence;
    scaler.inputContentWidth = props->input_content_width;
    scaler.inputContentHeight = props->input_content_height;
    scaler.reset = props->reset;
    scaler.depthReversed = props->depth_reversed;
    scaler.motionVectorScaleX = props->motion_vector_scale_x;
    scaler.motionVectorScaleY = props->motion_vector_scale_y;
    scaler.jitterOffsetX = props->jitter_offset_x;
    scaler.jitterOffsetY = props->jitter_offset_y;
    scaler.preExposure = props->pre_exposure;
    temporal_scaler_offsets(scaler, props);
    id<MTLCommandBuffer> commands =
        wmt3_scaling_commands(cmdbuf, textures, sizeof(textures) / sizeof(textures[0]));
    if (!commands) {
      wmt3_metalfx_fail(cmdbuf, @"temporal scaler has no command buffer");
      return;
    }
    [scaler encodeToCommandBuffer:commands];
  }
}

void
unix_MTL4CommandBuffer_encodeDenoisedScale(
    obj_handle_t cmdbuf, obj_handle_t scaler_handle, const struct WMTFXDenoisedScaleArgs *args
) {
  if (@available(macOS 26.0, *)) {
    id<MTL4FXTemporalDenoisedScaler> scaler = (id<MTL4FXTemporalDenoisedScaler>)scaler_handle;
    const obj_handle_t textures[] = {args->color,           args->depth,  args->motion,    args->diffuse_albedo,
                                     args->specular_albedo, args->normal, args->roughness, args->specular_hit_distance,
                                     args->exposure,        args->output};
    simd_float4x4 world_to_view, view_to_clip;
    memcpy(&world_to_view, args->world_to_view, sizeof(world_to_view));
    memcpy(&view_to_clip, args->view_to_clip, sizeof(view_to_clip));
    scaler.colorTexture = (id<MTLTexture>)args->color;
    scaler.depthTexture = (id<MTLTexture>)args->depth;
    scaler.motionTexture = (id<MTLTexture>)args->motion;
    scaler.diffuseAlbedoTexture = (id<MTLTexture>)args->diffuse_albedo;
    scaler.specularAlbedoTexture = (id<MTLTexture>)args->specular_albedo;
    scaler.normalTexture = (id<MTLTexture>)args->normal;
    scaler.roughnessTexture = (id<MTLTexture>)args->roughness;
    scaler.specularHitDistanceTexture = (id<MTLTexture>)args->specular_hit_distance;
    scaler.exposureTexture = (id<MTLTexture>)args->exposure;
    scaler.outputTexture = (id<MTLTexture>)args->output;
    scaler.fence = (id<MTLFence>)args->fence;
    scaler.preExposure = args->pre_exposure;
    scaler.jitterOffsetX = args->jitter_offset_x;
    scaler.jitterOffsetY = args->jitter_offset_y;
    scaler.motionVectorScaleX = args->motion_vector_scale_x;
    scaler.motionVectorScaleY = args->motion_vector_scale_y;
    scaler.shouldResetHistory = args->reset;
    scaler.depthReversed = args->depth_reversed;
    scaler.worldToViewMatrix = world_to_view;
    scaler.viewToClipMatrix = view_to_clip;
    [scaler encodeToCommandBuffer:scaling_commands(cmdbuf, textures, sizeof(textures) / sizeof(textures[0]))];
  } else {
    wmt3_metalfx_fail(cmdbuf, @"denoised upscaling requires Metal 4 and macOS 26");
  }
}

/* the camera the frame was rendered with, from which MetalFX derives camera motion (macOS 27; by name, as the
 * properties came with the macOS 27 SDK). the args' matrices are row-major of row vectors, so as simd's column-major
 * matrices they are the same ones of column vectors */
static void
frame_interpolator_camera(id interpolator, const struct WMTFXFrameInterpolateArgs *args) {
  SEL world_to_view = sel_registerName("setWorldToViewMatrix:"), view_to_clip = sel_registerName("setViewToClipMatrix:");
  simd_float4x4 matrix;
  if (![interpolator respondsToSelector:world_to_view] || ![interpolator respondsToSelector:view_to_clip])
    return;
  memcpy(&matrix, args->world_to_view, sizeof(matrix));
  ((void (*)(id, SEL, simd_float4x4))objc_msgSend)(interpolator, world_to_view, matrix);
  memcpy(&matrix, args->view_to_clip, sizeof(matrix));
  ((void (*)(id, SEL, simd_float4x4))objc_msgSend)(interpolator, view_to_clip, matrix);
}

/* the part of the depth and motion textures their content fills (macOS 27; by name, as the properties came with the
 * macOS 27 SDK): contentWidth and contentHeight are in their pixels */
static void
frame_interpolator_content(id interpolator, const struct WMTFXFrameInterpolateArgs *args) {
  static const char *names[] = {"setContentWidth:",       "setContentHeight:",      "setDepthContentOffsetX:",
                                "setDepthContentOffsetY:", "setMotionContentOffsetX:", "setMotionContentOffsetY:"};
  const NSUInteger values[] = {args->content_width,  args->content_height,  args->depth_offset_x,
                               args->depth_offset_y, args->motion_offset_x, args->motion_offset_y};
  for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    SEL set = sel_registerName(names[i]);
    if ([interpolator respondsToSelector:set])
      ((void (*)(id, SEL, NSUInteger))objc_msgSend)(interpolator, set, values[i]);
  }
}

void
unix_MTL4CommandBuffer_encodeFrameInterpolation(
    obj_handle_t cmdbuf, obj_handle_t interpolator_handle, const struct WMTFXFrameInterpolateArgs *args
) {
  if (wmt_legacy_host()) {
    wmt3_metalfx_fail(cmdbuf, @"frame interpolation requires Metal 4 and macOS 26");
    return;
  }
  if (@available(macOS 27.0, *)) {
    id<MTL4FXFrameInterpolator> interpolator = (id<MTL4FXFrameInterpolator>)interpolator_handle;
    const obj_handle_t textures[] = {args->color, args->depth, args->motion, args->ui, args->output};
    interpolator.colorTexture = (id<MTLTexture>)args->color;
    interpolator.prevColorTexture = nil;
    interpolator.depthTexture = (id<MTLTexture>)args->depth;
    interpolator.motionTexture = (id<MTLTexture>)args->motion;
    interpolator.uiTexture = (id<MTLTexture>)args->ui;
    interpolator.outputTexture = (id<MTLTexture>)args->output;
    interpolator.fence = (id<MTLFence>)args->fence;
    interpolator.motionVectorScaleX = args->motion_vector_scale_x;
    interpolator.motionVectorScaleY = args->motion_vector_scale_y;
    interpolator.deltaTime = args->delta_time;
    interpolator.nearPlane = args->near_plane;
    interpolator.farPlane = args->far_plane;
    interpolator.fieldOfView = args->field_of_view;
    interpolator.aspectRatio = args->aspect_ratio;
    interpolator.jitterOffsetX = args->jitter_offset_x;
    interpolator.jitterOffsetY = args->jitter_offset_y;
    interpolator.shouldResetHistory = args->reset;
    interpolator.depthReversed = args->depth_reversed;
    interpolator.uiTextureComposited = args->ui_composited;
    frame_interpolator_camera(interpolator, args);
    frame_interpolator_content(interpolator, args);
    [interpolator encodeToCommandBuffer:scaling_commands(cmdbuf, textures, sizeof(textures) / sizeof(textures[0]))];
  }
}
