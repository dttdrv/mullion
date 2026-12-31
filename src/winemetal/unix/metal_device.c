#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include "objc/objc-runtime.h"
#include "bridge_internal.h"
#include "airconv_ray.h"

@protocol MTLDeviceSPI <MTLDevice>
#if __MAC_OS_X_VERSION_MAX_ALLOWED < 260400
- (BOOL)supportsPlacementSparse API_AVAILABLE(macos(26.4));
#endif
@end



static void
set_immutable_buffers(MTLPipelineBufferDescriptorArray *buffers, uint32_t mask) {
  for (mask &= 0x7fffffffu; mask; mask &= mask - 1)
    buffers[__builtin_ctz(mask)].mutability = MTLMutabilityImmutable;
}


void
unix_NSObject_retain(obj_handle_t obj) {
  [(NSObject *)obj retain];
}

void
unix_NSObject_release(obj_handle_t obj) {
  [(NSObject *)obj release];
}

// MULLION_D3D12_GPU_ERRORS, or MULLION_TRACE_GPU=heavy as the process's trace calls say (unix_WMTTraceWrite): the error of
// a command buffer the GPU failed lists its encoders and what became of each
bool encoder_errors;

__attribute__((constructor)) static void
init_encoder_errors(void) {
  encoder_errors = getenv("MULLION_D3D12_GPU_ERRORS") || getenv("DXMT_D3D12_GPU_ERRORS");
}

NTSTATUS
_MTLCopyAllDevices(void *obj) {
  struct unixcall_copy_all_devices *params = obj;
  params->ret = (obj_handle_t)MTLCopyAllDevices();
  return STATUS_SUCCESS;
}

bool
unix_NSString_getCString(obj_handle_t str, char *buffer, uint64_t maxLength, enum WMTStringEncoding encoding) {
  return [(NSString *)str getCString:buffer maxLength:maxLength encoding:(NSStringEncoding)encoding];
}

// MULLION_SHADER_LOG=1: what the GPU logs while it runs shaders (os_log in a shader, and shader validation's reports
// under MTL_SHADER_VALIDATION=1) goes to Mullion's stderr as it comes ("mullion: shader log: <message>"). one state of
// 1 MB, which Metal fills between command buffers
id<MTLLogState>
shader_log_state(id<MTLDevice> device) {
  static dispatch_once_t once;
  static id<MTLLogState> state;
  dispatch_once(&once, ^{
    const char *given = getenv("MULLION_SHADER_LOG");
    if (!given || strcmp(given, "1"))
      return;
    MTLLogStateDescriptor *desc = [[MTLLogStateDescriptor alloc] init];
    desc.level = MTLLogLevelDebug;
    desc.bufferSize = 1 << 20;
    NSError *error = nil;
    state = [device newLogStateWithDescriptor:desc error:&error];
    [desc release];
    if (state)
      [state addLogHandler:^(NSString *subsystem, NSString *category, MTLLogLevel level, NSString *message) {
        fprintf(stderr, "mullion: shader log: %s\n", message.UTF8String);
      }];
    else
      fprintf(
          stderr, "mullion: MULLION_SHADER_LOG: no log state: %s\n",
          error.localizedDescription.UTF8String ?: "unknown error"
      );
  });
  return state;
}

obj_handle_t
unix_MTLDevice_newCommandQueue(obj_handle_t device_handle, uint64_t maxCommandBufferCount) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    id<MTLLogState> log = shader_log_state(device);
    if (log) {
      MTLCommandQueueDescriptor *desc = [[MTLCommandQueueDescriptor alloc] init];
      desc.maxCommandBufferCount = maxCommandBufferCount;
      desc.logState = log;
      obj_handle_t ret = (obj_handle_t)[device newCommandQueueWithDescriptor:desc];
      [desc release];
      return ret;
    }
    return (obj_handle_t)[device newCommandQueueWithMaxCommandBufferCount:maxCommandBufferCount];
  }
}

obj_handle_t
unix_MTLCommandQueue_commandBuffer(obj_handle_t queue) {
  if (__atomic_load_n(&encoder_errors, __ATOMIC_RELAXED)) {
    MTLCommandBufferDescriptor *descriptor = [[[MTLCommandBufferDescriptor alloc] init] autorelease];
    descriptor.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
    return (obj_handle_t)[(id<MTLCommandQueue>)queue commandBufferWithDescriptor:descriptor];
  }
  return (obj_handle_t)[(id<MTLCommandQueue>)queue commandBuffer];
}


obj_handle_t
unix_MTLDevice_newSharedEvent(obj_handle_t device) {
  @autoreleasepool {
    return (obj_handle_t)[(id<MTLDevice>)device newSharedEvent];
  }
}

// the last Metal view can die on any thread. only the guest may call the backing allocator.
static void
return_buffer_pages(struct WMTBufferBacking *backing) {
  uint64_t *completed = backing->completed.ptr;
  uint64_t head = __atomic_load_n(completed, __ATOMIC_RELAXED);
  do {
    backing->next = head;
  } while (
      !__atomic_compare_exchange_n(completed, &head, (uintptr_t)backing, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

obj_handle_t
unix_MTLDevice_newBufferWithMemory(
    obj_handle_t device_handle, struct WMTBufferInfo *info, struct WMTBufferBacking *backing
) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    __block struct WMTBufferBacking *owned = NULL;
    id<MTLBuffer> buffer = [device newBufferWithBytesNoCopy:info->memory.ptr
                                                     length:info->length
                                                    options:(enum MTLResourceOptions)info->options
                                                deallocator:^(void *p, NSUInteger n) {
                                                  if (owned)
                                                    return_buffer_pages(owned);
                                                }];
    if (buffer)
      owned = backing;
    else
      info->memory.ptr = NULL;
    info->gpu_address = [buffer gpuAddress];
    return (obj_handle_t)buffer;
  }
}

obj_handle_t
unix_MTLDevice_newBuffer(obj_handle_t device_handle, struct WMTBufferInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    id<MTLBuffer> buffer = [device newBufferWithLength:info->length options:(enum MTLResourceOptions)info->options];
    info->memory.ptr = [buffer storageMode] == MTLStorageModePrivate ? NULL : [buffer contents];
    info->gpu_address = [buffer gpuAddress];
    return (obj_handle_t)buffer;
  }
}

obj_handle_t
unix_MTLDevice_newSamplerState(obj_handle_t device_handle, struct WMTSamplerInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;

    MTLSamplerDescriptor *sampler_desc = [[MTLSamplerDescriptor alloc] init];
    sampler_desc.borderColor = (MTLSamplerBorderColor)info->border_color;
    sampler_desc.rAddressMode = (MTLSamplerAddressMode)info->r_address_mode;
    sampler_desc.sAddressMode = (MTLSamplerAddressMode)info->s_address_mode;
    sampler_desc.tAddressMode = (MTLSamplerAddressMode)info->t_address_mode;
    sampler_desc.magFilter = (MTLSamplerMinMagFilter)info->mag_filter;
    sampler_desc.minFilter = (MTLSamplerMinMagFilter)info->min_filter;
    sampler_desc.mipFilter = (MTLSamplerMipFilter)info->mip_filter;
    sampler_desc.compareFunction = (MTLCompareFunction)info->compare_function;
    sampler_desc.lodMaxClamp = info->lod_max_clamp;
    sampler_desc.lodMinClamp = info->lod_min_clamp;
    sampler_desc.maxAnisotropy = info->max_anisotroy;
    sampler_desc.lodAverage = info->lod_average;
    sampler_desc.normalizedCoordinates = info->normalized_coords;
    sampler_desc.supportArgumentBuffers = info->support_argument_buffers;
    if (info->reduction_mode != WMTSamplerReductionModeWeightedAverage) {
      sampler_desc.reductionMode = (MTLSamplerReductionMode)info->reduction_mode;
    }
    // the property MoltenVK sets for VK_EXT_non_seamless_cube_map (MTLSamplerDescriptor+MoltenVK.m); a device without it
    // filters across the faces as before
    if (info->force_cube_seams) {
      SEL force_seams = @selector(setForceSeamsOnCubemapFiltering:);
      if ([sampler_desc respondsToSelector:force_seams])
        ((void (*)(id, SEL, BOOL))objc_msgSend)(sampler_desc, force_seams, YES);
    }

    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sampler_desc];
    info->gpu_resource_id = info->support_argument_buffers ? [sampler gpuResourceID]._impl : 0;
    [sampler_desc release];
    return (obj_handle_t)sampler;
  }
}

obj_handle_t
unix_MTLDevice_newDepthStencilState(obj_handle_t device_handle, const struct WMTDepthStencilInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;

    MTLDepthStencilDescriptor *desc = [[MTLDepthStencilDescriptor alloc] init];
    desc.depthCompareFunction = (MTLCompareFunction)info->depth_compare_function;
    desc.depthWriteEnabled = info->depth_write_enabled;

    if (info->front_stencil.enabled) {
      desc.frontFaceStencil.depthStencilPassOperation = (MTLStencilOperation)info->front_stencil.depth_stencil_pass_op;
      desc.frontFaceStencil.depthFailureOperation = (MTLStencilOperation)info->front_stencil.depth_fail_op;
      desc.frontFaceStencil.stencilFailureOperation = (MTLStencilOperation)info->front_stencil.stencil_fail_op;
      desc.frontFaceStencil.stencilCompareFunction = (MTLCompareFunction)info->front_stencil.stencil_compare_function;
      desc.frontFaceStencil.writeMask = info->front_stencil.write_mask;
      desc.frontFaceStencil.readMask = info->front_stencil.read_mask;
    }

    if (info->back_stencil.enabled) {
      desc.backFaceStencil.depthStencilPassOperation = (MTLStencilOperation)info->back_stencil.depth_stencil_pass_op;
      desc.backFaceStencil.depthFailureOperation = (MTLStencilOperation)info->back_stencil.depth_fail_op;
      desc.backFaceStencil.stencilFailureOperation = (MTLStencilOperation)info->back_stencil.stencil_fail_op;
      desc.backFaceStencil.stencilCompareFunction = (MTLCompareFunction)info->back_stencil.stencil_compare_function;
      desc.backFaceStencil.writeMask = info->back_stencil.write_mask;
      desc.backFaceStencil.readMask = info->back_stencil.read_mask;
    }

    obj_handle_t ret = (obj_handle_t)[device newDepthStencilStateWithDescriptor:desc];
    [desc release];
    return ret;
  }
}


obj_handle_t unix_NSArray_object(obj_handle_t array, uint64_t index) { return (obj_handle_t)[(NSArray *)array objectAtIndex:index]; }
uint64_t unix_NSArray_count(obj_handle_t array) { return [(NSArray *)array count]; }
uint64_t unix_MTLDevice_recommendedMaxWorkingSetSize(obj_handle_t device) { return [(id<MTLDevice>)device recommendedMaxWorkingSetSize]; }
uint64_t unix_MTLDevice_currentAllocatedSize(obj_handle_t device) { return [(id<MTLDevice>)device currentAllocatedSize]; }
obj_handle_t unix_MTLDevice_name(obj_handle_t device) { return (obj_handle_t)[(id<MTLDevice>)device name]; }
obj_handle_t unix_NSAutoreleasePool_alloc_init(void) { return (obj_handle_t)[[NSAutoreleasePool alloc] init]; }
uint64_t unix_MTLSharedEvent_signaledValue(obj_handle_t event) { return [(id<MTLSharedEvent>)event signaledValue]; }
uint64_t unix_MTLDevice_minimumLinearTextureAlignmentForPixelFormat(obj_handle_t device, enum WMTPixelFormat format) { return [(id<MTLDevice>)device minimumLinearTextureAlignmentForPixelFormat:to_metal_pixel_format(format)]; }
uint64_t unix_NSString_lengthOfBytesUsingEncoding(obj_handle_t str, enum WMTStringEncoding encoding) { return (uint64_t)[(NSString *)str lengthOfBytesUsingEncoding:(NSStringEncoding)encoding]; }
obj_handle_t unix_NSObject_description(obj_handle_t nserror) { return (obj_handle_t)[(NSObject *)nserror description]; }
enum WMTPixelFormat unix_MTLTexture_pixelFormat(obj_handle_t texture) { return (enum WMTPixelFormat)[(id<MTLTexture>)texture pixelFormat]; }
uint64_t unix_MTLTexture_width(obj_handle_t texture) { return [(id<MTLTexture>)texture width]; }
uint64_t unix_MTLTexture_height(obj_handle_t texture) { return [(id<MTLTexture>)texture height]; }
uint64_t unix_MTLTexture_depth(obj_handle_t texture) { return [(id<MTLTexture>)texture depth]; }
uint64_t unix_MTLTexture_arrayLength(obj_handle_t texture) { return [(id<MTLTexture>)texture arrayLength]; }
uint64_t unix_MTLTexture_mipmapLevelCount(obj_handle_t texture) { return [(id<MTLTexture>)texture mipmapLevelCount]; }
bool unix_MTLDevice_supportsFamily(obj_handle_t device, enum WMTGPUFamily gpu_family) { return [(id<MTLDevice>)device supportsFamily:(MTLGPUFamily)gpu_family]; }
bool unix_MTLDevice_supportsBCTextureCompression(obj_handle_t device) { return [(id<MTLDevice>)device supportsBCTextureCompression]; }
bool unix_MTLDevice_supportsTextureSampleCount(obj_handle_t device, uint8_t sample_count) { return [(id<MTLDevice>)device supportsTextureSampleCount:sample_count]; }
void unix_MTLDevice_setShouldMaximizeConcurrentCompilation(obj_handle_t device, bool value) { [(id<MTLDevice>)device setShouldMaximizeConcurrentCompilation:(BOOL)value]; }
void unix_MTLSharedEvent_signalValue(obj_handle_t event, uint64_t value) { [(id<MTLSharedEvent>)event setSignaledValue:value]; }
uint64_t unix_MTLDevice_registryID(obj_handle_t device) { return [(id<MTLDevice>)device registryID]; }
uint64_t unix_MTLComputePipelineState_threadExecutionWidth(obj_handle_t pipeline) { return [(id<MTLComputePipelineState>)pipeline threadExecutionWidth]; }
uint64_t unix_MTLDevice_sparseTileSizeInBytes(obj_handle_t device, enum WMTSparsePageSize page_size) { return [(id<MTLDevice>)device sparseTileSizeInBytesForSparsePageSize:(MTLSparsePageSize)page_size]; }
uint64_t unix_MTLComputePipelineState_maxTotalThreadsPerThreadgroup(obj_handle_t pipeline) { return [(id<MTLComputePipelineState>)pipeline maxTotalThreadsPerThreadgroup]; }
bool unix_MTLDevice_supports32BitFloatFiltering(obj_handle_t device) { return [(id<MTLDevice>)device supports32BitFloatFiltering]; }
uint64_t unix_MTLDevice_maxArgumentBufferSamplerCount(obj_handle_t device) { return [(id<MTLDevice>)device maxArgumentBufferSamplerCount]; }
bool unix_MTLDevice_supports32BitMSAA(obj_handle_t device) { return [(id<MTLDevice>)device supports32BitMSAA]; }
uint64_t unix_MTLComputePipelineState_staticThreadgroupMemoryLength(obj_handle_t pipeline) { return [(id<MTLComputePipelineState>)pipeline staticThreadgroupMemoryLength]; }
uint64_t unix_MTLDevice_maxThreadgroupMemoryLength(obj_handle_t device) { return [(id<MTLDevice>)device maxThreadgroupMemoryLength]; }
uint64_t unix_MTLDevice_maxThreadsPerThreadgroup(obj_handle_t device) { return [(id<MTLDevice>)device maxThreadsPerThreadgroup].width; }
uint64_t unix_MTLDevice_maxBufferLength(obj_handle_t device) { return [(id<MTLDevice>)device maxBufferLength]; }
obj_handle_t unix_MTLDevice_newSharedBufferWithBytes(obj_handle_t device, const void *bytes, uint64_t length) { return (obj_handle_t)[(id<MTLDevice>)device newBufferWithBytes:bytes length:length options:MTLResourceStorageModeShared]; }
uint64_t unix_MTLResource_allocatedSize(obj_handle_t resource) { return [(id<MTLResource>)resource allocatedSize]; }
void unix_MTLCommandQueue_removeResidencySet(obj_handle_t queue, obj_handle_t set) { [(id<MTLCommandQueue>)queue removeResidencySet:(id<MTLResidencySet>)set]; }

void
fill_texture_descriptor(MTLTextureDescriptor *desc, struct WMTTextureInfo *info) {
  desc.textureType = (MTLTextureType)info->type;
  desc.pixelFormat = to_metal_pixel_format(info->pixel_format);
  desc.width = info->width;
  desc.height = info->height;
  desc.depth = info->depth;
  desc.arrayLength = info->array_length;
  desc.mipmapLevelCount = info->mipmap_level_count;
  desc.sampleCount = info->sample_count;
  desc.usage = (MTLTextureUsage)(info->usage & ~WMTTextureUsageLossyCompression);
  if (info->usage & WMTTextureUsageLossyCompression)
    desc.compressionType = MTLTextureCompressionTypeLossy;
  desc.resourceOptions = (MTLResourceOptions)info->options;
  desc.placementSparsePageSize = (MTLSparsePageSize)info->placement_sparse_page_size;
};

void
extract_texture_descriptor(id<MTLTexture> desc, struct WMTTextureInfo *info) {
  info->type = desc.textureType;
  info->pixel_format = desc.pixelFormat;
  info->width = desc.width;
  info->height = desc.height;
  info->depth = desc.depth;
  info->array_length = desc.arrayLength;
  info->mipmap_level_count = desc.mipmapLevelCount;
  info->sample_count = desc.sampleCount;
  info->usage = desc.usage;
  info->options = (enum WMTResourceOptions)desc.resourceOptions;
  info->placement_sparse_page_size = 0;
};

obj_handle_t
unix_MTLDevice_newTexture(obj_handle_t device_handle, struct WMTTextureInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    fill_texture_descriptor(desc, info);

    id<MTLTexture> ret = [device newTextureWithDescriptor:desc];
    info->gpu_resource_id = [ret gpuResourceID]._impl;
    info->mach_port = 0;

    [desc release];
    return (obj_handle_t)ret;
  }
}

obj_handle_t
unix_MTLBuffer_newTexture(obj_handle_t buffer_handle, struct WMTTextureInfo *info, uint64_t offset, uint64_t bytes_per_row) {
  @autoreleasepool {
    id<MTLBuffer> buffer = (id<MTLBuffer>)buffer_handle;
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    fill_texture_descriptor(desc, info);

    id<MTLTexture> ret = [buffer newTextureWithDescriptor:desc offset:offset bytesPerRow:bytes_per_row];
    info->gpu_resource_id = [ret gpuResourceID]._impl;
    info->mach_port = 0;

    [desc release];
    return (obj_handle_t)ret;
  }
}

static inline MTLTextureSwizzleChannels
to_metal_swizzle(struct WMTTextureSwizzleChannels swizzle, enum WMTPixelFormat format) {
  return MTLTextureSwizzleChannelsMake(
      (MTLTextureSwizzle)DECODE_FORMAT_COMPONENT_SWIZZLE(format, 0, swizzle.r),
      (MTLTextureSwizzle)DECODE_FORMAT_COMPONENT_SWIZZLE(format, 1, swizzle.g),
      (MTLTextureSwizzle)DECODE_FORMAT_COMPONENT_SWIZZLE(format, 2, swizzle.b),
      (MTLTextureSwizzle)DECODE_FORMAT_COMPONENT_SWIZZLE(format, 3, swizzle.a)
  );
}

obj_handle_t
unix_MTLTexture_newTextureView(
    obj_handle_t texture_handle, enum WMTPixelFormat format, enum WMTTextureType texture_type, uint16_t level_start,
    uint16_t level_count, uint16_t slice_start, uint16_t slice_count, struct WMTTextureSwizzleChannels swizzle,
    uint64_t *out_gpu_resource_id
) {
  @autoreleasepool {
    id<MTLTexture> texture = (id<MTLTexture>)texture_handle;

    id<MTLTexture> ret = [texture
        newTextureViewWithPixelFormat:to_metal_pixel_format(format)
                          textureType:(MTLTextureType)texture_type
                               levels:NSMakeRange(level_start, level_count)
                               slices:NSMakeRange(slice_start, slice_count)
                              swizzle:to_metal_swizzle(swizzle, format)];
    *out_gpu_resource_id = [ret gpuResourceID]._impl;
    return (obj_handle_t)ret;
  }
}

obj_handle_t
unix_MTLDevice_newLibrary(obj_handle_t device_handle, obj_handle_t data, obj_handle_t *err_out) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    NSError *err = NULL;
    obj_handle_t ret = (obj_handle_t)[device newLibraryWithData:(dispatch_data_t)data error:&err];
    if (err_out)
      *err_out = (obj_handle_t)[err retain];
    return ret;
  }
}

obj_handle_t
unix_MTLLibrary_newFunction(obj_handle_t library_handle, const char *name_str) {
  @autoreleasepool {
    id<MTLLibrary> library = (id<MTLLibrary>)library_handle;
    NSString *name = [[NSString alloc] initWithCString:name_str encoding:NSUTF8StringEncoding];
    obj_handle_t ret = (obj_handle_t)[library newFunctionWithName:name];
    [name release];
    return ret;
  }
}

// what a pipeline made with keep_for_binary_archive is made of, kept on it until it is added to an archive
// (unix_MTLBinaryArchive_add)
static char archive_descriptor;

// sets the archives a pipeline is looked up in, `count` of them, on its descriptor of any kind
static MTLPipelineOption
look_up_in_archives(id descriptor, struct WMTConstMemoryPointer archives, uint16_t count, bool fail_on_miss) {
  if (count)
    [descriptor setBinaryArchives:[NSArray arrayWithObjects:(id<MTLBinaryArchive> *)archives.ptr count:count]];
  return fail_on_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
}

// a pipeline made of `descriptor`, which it keeps with it if it is to be added to an archive later, or its error
static obj_handle_t
finish_pipeline(id pipeline, id descriptor, bool keep, NSError *err, obj_handle_t *err_out) {
  if (err_out)
    *err_out = (obj_handle_t)[err retain];
  if (pipeline && keep)
    objc_setAssociatedObject(pipeline, &archive_descriptor, descriptor, OBJC_ASSOCIATION_RETAIN);
  [descriptor release];
  return (obj_handle_t)pipeline;
}

obj_handle_t
unix_MTLDevice_newComputePipelineState(
    obj_handle_t device_handle, const struct WMTComputePipelineInfo *info, obj_handle_t *err_out
) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    MTLComputePipelineDescriptor *descriptor = [[MTLComputePipelineDescriptor alloc] init];
    NSError *err = NULL;
    descriptor.computeFunction = (id<MTLFunction>)info->compute_function;
    descriptor.threadGroupSizeIsMultipleOfThreadExecutionWidth = info->tgsize_is_multiple_of_sgwidth;
    if (info->max_total_threads_per_threadgroup)
      descriptor.maxTotalThreadsPerThreadgroup = info->max_total_threads_per_threadgroup;
    descriptor.supportIndirectCommandBuffers = info->support_indirect_command_buffers;
    set_immutable_buffers(descriptor.buffers, info->immutable_buffers);
    MTLPipelineOption options = look_up_in_archives(
        descriptor, info->binary_archives_for_lookup, info->num_binary_archives_for_lookup, info->fail_on_binary_archive_miss
    );
    id pipeline = [device newComputePipelineStateWithDescriptor:descriptor options:options reflection:nil error:&err];
    return finish_pipeline(pipeline, descriptor, info->keep_for_binary_archive, err, err_out);
  }
}


#ifndef MULLION_NO_PRIVATE_API

typedef NS_ENUM(NSUInteger, MTLLogicOperation) {
  MTLLogicOperationClear,
  MTLLogicOperationSet,
  MTLLogicOperationCopy,
  MTLLogicOperationCopyInverted,
  MTLLogicOperationNoop,
  MTLLogicOperationInvert,
  MTLLogicOperationAnd,
  MTLLogicOperationNand,
  MTLLogicOperationOr,
  MTLLogicOperationNor,
  MTLLogicOperationXor,
  MTLLogicOperationEquivalence,
  MTLLogicOperationAndReverse,
  MTLLogicOperationAndInverted,
  MTLLogicOperationOrReverse,
  MTLLogicOperationOrInverted,
};

@interface
MTLRenderPipelineDescriptor ()

- (void)setLogicOperationEnabled:(BOOL)enable;
- (void)setLogicOperation:(MTLLogicOperation)op;

@end

@interface
MTLMeshRenderPipelineDescriptor ()

- (void)setLogicOperationEnabled:(BOOL)enable;
- (void)setLogicOperation:(MTLLogicOperation)op;

@end

#endif

static void
set_color_attachments(
    MTLRenderPipelineColorAttachmentDescriptorArray *attachments, const struct WMTColorAttachmentBlendInfo *colors
) {
  for (unsigned i = 0; i < 8; i++) {
    attachments[i].pixelFormat = to_metal_pixel_format(colors[i].pixel_format);
    attachments[i].blendingEnabled = colors[i].blending_enabled;
    attachments[i].writeMask = (MTLColorWriteMask)colors[i].write_mask;

    attachments[i].alphaBlendOperation = (MTLBlendOperation)colors[i].alpha_blend_operation;
    attachments[i].rgbBlendOperation = (MTLBlendOperation)colors[i].rgb_blend_operation;

    attachments[i].sourceRGBBlendFactor = (MTLBlendFactor)colors[i].src_rgb_blend_factor;
    attachments[i].sourceAlphaBlendFactor = (MTLBlendFactor)colors[i].src_alpha_blend_factor;
    attachments[i].destinationRGBBlendFactor = (MTLBlendFactor)colors[i].dst_rgb_blend_factor;
    attachments[i].destinationAlphaBlendFactor = (MTLBlendFactor)colors[i].dst_alpha_blend_factor;
  }
}

obj_handle_t
unix_MTLDevice_newRenderPipelineState(
    obj_handle_t device, const struct WMTRenderPipelineInfo *info, obj_handle_t *err_out
) {
  @autoreleasepool {
    MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];

  set_color_attachments(descriptor.colorAttachments, info->colors);

  set_immutable_buffers(descriptor.fragmentBuffers, info->immutable_fragment_buffers);
  set_immutable_buffers(descriptor.vertexBuffers, info->immutable_vertex_buffers);

#ifndef MULLION_NO_PRIVATE_API
  [descriptor setLogicOperationEnabled:info->logic_operation_enabled];
  [descriptor setLogicOperation:(MTLLogicOperation)info->logic_operation];
#endif
  descriptor.depthAttachmentPixelFormat = to_metal_pixel_format(info->depth_pixel_format);
  descriptor.stencilAttachmentPixelFormat = to_metal_pixel_format(info->stencil_pixel_format);
  descriptor.alphaToCoverageEnabled = info->alpha_to_coverage_enabled;
  descriptor.rasterizationEnabled = info->rasterization_enabled;
  descriptor.rasterSampleCount = info->raster_sample_count;
  descriptor.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)info->input_primitive_topology;

  descriptor.vertexFunction = (id<MTLFunction>)info->vertex_function;
  descriptor.fragmentFunction = (id<MTLFunction>)info->fragment_function;
  descriptor.supportIndirectCommandBuffers = info->support_indirect_command_buffers;

  MTLPipelineOption options = look_up_in_archives(
      descriptor, info->binary_archives_for_lookup, info->num_binary_archives_for_lookup, info->fail_on_binary_archive_miss
  );
  NSError *err = nil;
  id pipeline = [(id<MTLDevice>)device newRenderPipelineStateWithDescriptor:descriptor options:options reflection:nil error:&err];
  return finish_pipeline(pipeline, descriptor, info->keep_for_binary_archive, err, err_out);
  }
}

// the device's Metal 4 compiler, made once
id<MTL4Compiler>
device_compiler(id<MTLDevice> device) {
  static char key;
  @synchronized(device) {
    id<MTL4Compiler> compiler = objc_getAssociatedObject(device, &key);
    if (!compiler) {
      MTL4CompilerDescriptor *desc = [[MTL4CompilerDescriptor alloc] init];
      compiler = [device newCompilerWithDescriptor:desc error:nil];
      objc_setAssociatedObject(device, &key, compiler, OBJC_ASSOCIATION_RETAIN);
      [compiler release];
      [desc release];
    }
    return compiler;
  }
}

// the device's fragment function that writes nothing, made once
static id<MTLFunction>
empty_fragment_function(id<MTLDevice> device) {
  static char key;
  @synchronized(device) {
    id<MTLFunction> function = objc_getAssociatedObject(device, &key);
    if (!function) {
      id<MTLLibrary> library = [device newLibraryWithSource:@"[[fragment]] void empty() {}" options:nil error:nil];
      function = [library newFunctionWithName:@"empty"];
      objc_setAssociatedObject(device, &key, function, OBJC_ASSOCIATION_RETAIN);
      [function release];
      [library release];
    }
    return function;
  }
}

obj_handle_t
unix_MTLDevice_newMeshRenderPipelineState(
    obj_handle_t device, const struct WMTMeshRenderPipelineInfo *info, obj_handle_t *err_out
) {
  @autoreleasepool {
    MTLMeshRenderPipelineDescriptor *descriptor = [[MTLMeshRenderPipelineDescriptor alloc] init];

  set_color_attachments(descriptor.colorAttachments, info->colors);

  set_immutable_buffers(descriptor.fragmentBuffers, info->immutable_fragment_buffers);
  set_immutable_buffers(descriptor.meshBuffers, info->immutable_mesh_buffers);
  set_immutable_buffers(descriptor.objectBuffers, info->immutable_object_buffers);

#ifndef MULLION_NO_PRIVATE_API
  [descriptor setLogicOperationEnabled:info->logic_operation_enabled];
  [descriptor setLogicOperation:(MTLLogicOperation)info->logic_operation];
#endif
  descriptor.depthAttachmentPixelFormat = to_metal_pixel_format(info->depth_pixel_format);
  descriptor.stencilAttachmentPixelFormat = to_metal_pixel_format(info->stencil_pixel_format);
  descriptor.alphaToCoverageEnabled = info->alpha_to_coverage_enabled;
  descriptor.rasterizationEnabled = info->rasterization_enabled;
  descriptor.rasterSampleCount = info->raster_sample_count;

  descriptor.objectFunction = (id<MTLFunction>)info->object_function;
  descriptor.meshFunction = (id<MTLFunction>)info->mesh_function;
  descriptor.fragmentFunction = (id<MTLFunction>)info->fragment_function;
  // Metal aborts on a mesh pipeline that rasterizes to a color attachment without a fragment function, which an
  // ordinary pipeline may: one that does nothing stands in, and depth is written as without
  if (info->rasterization_enabled && !info->fragment_function)
    descriptor.fragmentFunction = empty_fragment_function((id<MTLDevice>)device);
  descriptor.payloadMemoryLength = info->payload_memory_length;

  descriptor.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->mesh_tgsize_is_multiple_of_sgwidth;
  descriptor.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->object_tgsize_is_multiple_of_sgwidth;
  descriptor.supportIndirectCommandBuffers = info->support_indirect_command_buffers;

  MTLPipelineOption options = look_up_in_archives(
      descriptor, info->binary_archives_for_lookup, info->num_binary_archives_for_lookup, info->fail_on_binary_archive_miss
  );
  NSError *err = nil;
  id pipeline = [(id<MTLDevice>)device newRenderPipelineStateWithMeshDescriptor:descriptor
                                                                options:options
                                                             reflection:nil
                                                                  error:&err];
  return finish_pipeline(pipeline, descriptor, info->keep_for_binary_archive, err, err_out);
  }
}

void
unix_MTLTexture_replaceRegion(
    obj_handle_t texture, struct WMTOrigin origin, struct WMTSize size, uint64_t level, uint64_t slice,
    struct WMTMemoryPointer data, uint64_t bytes_per_row, uint64_t bytes_per_image
) {
  [(id<MTLTexture>)texture replaceRegion:MTLRegionMake3D(origin.x, origin.y, origin.z, size.width, size.height, size.depth)
                             mipmapLevel:level
                                   slice:slice
                               withBytes:data.ptr
                             bytesPerRow:bytes_per_row
                           bytesPerImage:bytes_per_image];
}

/* runs what `encode` encodes and waits for it: how a device is asked what its documentation leaves out. `map` first
 * maps sparse memory on the same queue, or is nil. `used` is all the work reaches. false when any of it failed */
static bool
ask_gpu(
    id<MTLDevice> device, NSArray<id<MTLAllocation>> *used, void (^map)(id<MTL4CommandQueue>),
    void (^encode)(id<MTL4CommandBuffer>)
) {
  id<MTL4CommandQueue> queue = [[device newMTL4CommandQueue] autorelease];
  id<MTL4CommandAllocator> allocator = [[device newCommandAllocator] autorelease];
  id<MTL4CommandBuffer> commands = [[device newCommandBuffer] autorelease];
  MTLResidencySetDescriptor *desc = [[[MTLResidencySetDescriptor alloc] init] autorelease];
  id<MTLResidencySet> resident = [[device newResidencySetWithDescriptor:desc error:nil] autorelease];
  if (!queue || !allocator || !commands || !resident)
    return false;
  for (id<MTLAllocation> allocation in used)
    [resident addAllocation:allocation];
  [resident commit];
  if (map)
    map(queue);
  [commands beginCommandBufferWithAllocator:allocator];
  [commands useResidencySet:resident];
  encode(commands);
  [commands endCommandBuffer];
  __block bool completed = false;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  MTL4CommitOptions *options = [[[MTL4CommitOptions alloc] init] autorelease];
  [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
    completed = !feedback.error;
    dispatch_semaphore_signal(done);
  }];
  [queue commit:&commands count:1 options:options];
  dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
  dispatch_release(done);
  return completed;
}

/* whether a fragment function reads its inputs at each vertex of the triangle (MSL 4's vertex_value<T>, which
 * GetAttributeAtVertex is built on): one triangle whose vertices output 1, 3 and 5 is drawn, and the pixel's shader
 * returns what it reads. macOS 27.2 on an Apple M4 returns other values (1, 1, 0 as bits; tests/native/vertex_value),
 * and a device that does reports no barycentrics */
static bool
vertex_values_work(id<MTLDevice> device) {
  bool works = false;
  @autoreleasepool {
    NSString *source = @"#include <metal_stdlib>\n"
                        "using namespace metal;\n"
                        "struct V { float4 p [[position]]; float a [[user(a), flat]]; };\n"
                        "vertex V vs(uint id [[vertex_id]]) {\n"
                        "  float2 q = float2((id << 1) & 2, id & 2);\n"
                        "  V v; v.p = float4(q * float2(4, -4) + float2(-1, 1), 0.5, 1); v.a = 1 + id * 2; return v;\n"
                        "}\n"
                        "struct In { float4 p [[position]]; vertex_value<float> a [[user(a)]]; };\n"
                        "fragment float4 ps(In in [[stage_in]]) {\n"
                        "  return float4(in.a.get(vertex_index::first), in.a.get(vertex_index::second),\n"
                        "                in.a.get(vertex_index::third), 1);\n"
                        "}\n";
    MTLCompileOptions *options = [[MTLCompileOptions new] autorelease];
    options.languageVersion = MTLLanguageVersion4_0;
    id<MTLLibrary> library = [[device newLibraryWithSource:source options:options error:nil] autorelease];
    MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor new] autorelease];
    desc.vertexFunction = [[library newFunctionWithName:@"vs"] autorelease];
    desc.fragmentFunction = [[library newFunctionWithName:@"ps"] autorelease];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> state =
        library ? [[device newRenderPipelineStateWithDescriptor:desc error:nil] autorelease] : nil;
    MTLTextureDescriptor *target = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                      width:4
                                                                                     height:4
                                                                                  mipmapped:NO];
    target.usage = MTLTextureUsageRenderTarget;
    target.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [[device newTextureWithDescriptor:target] autorelease];
    if (state && texture) {
      works = ask_gpu(device, @[ state, texture ], nil, ^(id<MTL4CommandBuffer> commands) {
        MTL4RenderPassDescriptor *pass = [[[MTL4RenderPassDescriptor alloc] init] autorelease];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
      });
      float pixel[4] = {0};
      [texture getBytes:pixel bytesPerRow:4 * 16 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
      works = works && pixel[0] == 1 && pixel[1] == 3 && pixel[2] == 5;
    }
  }
  return works;
}

/* barycentrics, and the inputs at each vertex D3D12 has with them (BarycentricsSupported): the triangle is drawn the
 * first time a process asks, on the device it asks of (one GPU), and never again */
bool
unix_MTLDevice_supportsShaderBarycentricCoordinates(obj_handle_t device_handle) {
  static dispatch_once_t once;
  static bool works;
  id<MTLDevice> device = (id<MTLDevice>)device_handle;
  // what is asked is whether a pixel reads its inputs at each vertex: "Access to pre-raster per-vertex values", Apple10
  if (![device supportsShaderBarycentricCoordinates])
    return false;
  dispatch_once(&once, ^{
    works = vertex_values_work(device);
  });
  return works;
}

// a 2x1 texture of 0 and 1, sampled at its middle with every filter linear, as reductionMode needs: a sampler that
// reduces reads 0 for the minimum and 1 for the maximum, one that averages 0.5 for both. an M4 (Apple9, macOS 27.2)
// averages, whatever the mode, filter or format
static bool
probe_sampler_reduction(id<MTLDevice> device) {
  bool honoured = false;
  @autoreleasepool {
    NSString *source = @"#include <metal_stdlib>\n"
                        "using namespace metal;\n"
                        "kernel void probe(texture2d<float> t [[texture(0)]], sampler lo [[sampler(0)]],\n"
                        "                  sampler hi [[sampler(1)]], device float *out [[buffer(0)]]) {\n"
                        "  out[0] = t.sample(lo, float2(0.5, 0.5), level(0)).r;\n"
                        "  out[1] = t.sample(hi, float2(0.5, 0.5), level(0)).r;\n"
                        "}\n";
    NSError *error = nil;
    id<MTLLibrary> library = [[device newLibraryWithSource:source options:nil error:&error] autorelease];
    id<MTLFunction> function = [[library newFunctionWithName:@"probe"] autorelease];
    id<MTLComputePipelineState> pipeline =
        function ? [[device newComputePipelineStateWithFunction:function error:&error] autorelease] : nil;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:2
                                                                                   height:1
                                                                                mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [[device newTextureWithDescriptor:desc] autorelease];
    const uint8_t texels[] = {0, 0, 0, 0, 255, 255, 255, 255};
    [texture replaceRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0 withBytes:texels bytesPerRow:sizeof(texels)];
    id<MTLSamplerState> samplers[2];
    for (unsigned i = 0; i < 2; i++) {
      MTLSamplerDescriptor *sampler_desc = [[MTLSamplerDescriptor alloc] init];
      sampler_desc.minFilter = sampler_desc.magFilter = MTLSamplerMinMagFilterLinear;
      sampler_desc.mipFilter = MTLSamplerMipFilterLinear;
      sampler_desc.supportArgumentBuffers = YES;
      sampler_desc.reductionMode = i ? MTLSamplerReductionModeMaximum : MTLSamplerReductionModeMinimum;
      samplers[i] = [[device newSamplerStateWithDescriptor:sampler_desc] autorelease];
      [sampler_desc release];
    }
    id<MTLBuffer> out =
        [[device newBufferWithLength:2 * sizeof(float) options:MTLResourceStorageModeShared] autorelease];
    MTL4ArgumentTableDescriptor *table_desc = [[[MTL4ArgumentTableDescriptor alloc] init] autorelease];
    table_desc.maxBufferBindCount = 1;
    table_desc.maxTextureBindCount = 1;
    table_desc.maxSamplerStateBindCount = 2;
    id<MTL4ArgumentTable> table = [[device newArgumentTableWithDescriptor:table_desc error:nil] autorelease];
    if (pipeline && texture && samplers[0] && samplers[1] && out && table) {
      [table setTexture:texture.gpuResourceID atIndex:0];
      [table setSamplerState:samplers[0].gpuResourceID atIndex:0];
      [table setSamplerState:samplers[1].gpuResourceID atIndex:1];
      [table setAddress:out.gpuAddress atIndex:0];
      honoured = ask_gpu(device, @[ pipeline, texture, out ], nil, ^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setArgumentTable:table];
        [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
      });
      const float *read = out.contents;
      honoured = honoured && read[0] == 0.0f && read[1] == 1.0f;
    }
  }
  return honoured;
}

bool
unix_MTLDevice_supportsSamplerReduction(obj_handle_t device_handle) {
  // the devices measured so far, by their registry IDs
  static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
  static struct {
    uint64_t id;
    bool honoured;
  } measured[16];
  static unsigned count;
  id<MTLDevice> device = (id<MTLDevice>)device_handle;
  uint64_t registry = device.registryID;
  // "Sampler minimum and maximum reduction", Apple10
  if (![device supportsFamily:MTLGPUFamilyApple10])
    return false;
  pthread_mutex_lock(&mutex);
  unsigned i = 0;
  while (i < count && measured[i].id != registry)
    i++;
  bool ret;
  if (i == count) {
    ret = probe_sampler_reduction(device);
    if (count < sizeof(measured) / sizeof(measured[0]))
      measured[count++] = (typeof(measured[0])){registry, ret};
  } else {
    ret = measured[i].honoured;
  }
  pthread_mutex_unlock(&mutex);
  return ret;
}


obj_handle_t
unix_NSString_string(const char *data, enum WMTStringEncoding encoding) {
  return (obj_handle_t)[NSString stringWithCString:data encoding:(NSStringEncoding)encoding];
}

obj_handle_t
unix_NSString_alloc_init(const char *data, enum WMTStringEncoding encoding) {
  return (obj_handle_t)[[NSString alloc] initWithCString:data encoding:(NSStringEncoding)encoding];
}


obj_handle_t
unix_MTLLibrary_newFunctionWithConstants(
    obj_handle_t library_handle, const char *name_str, const struct WMTFunctionConstant *constants,
    uint32_t num_constants, obj_handle_t *err_out
) {
  @autoreleasepool {
    id<MTLLibrary> library = (id<MTLLibrary>)library_handle;
    NSString *name = [[NSString alloc] initWithCString:name_str encoding:NSUTF8StringEncoding];
    NSError *err = NULL;
    MTLFunctionConstantValues *values = [[MTLFunctionConstantValues alloc] init];
    for (uint32_t i = 0; i < num_constants; i++)
      [values setConstantValue:constants[i].data.ptr type:(MTLDataType)constants[i].type atIndex:constants[i].index];

    obj_handle_t ret = (obj_handle_t)[library newFunctionWithName:name constantValues:values error:&err];
    if (err_out)
      *err_out = (obj_handle_t)[err retain];
    [name release];
    [values release];
    return ret;
  }
}


obj_handle_t
unix_MTLDevice_newFence(obj_handle_t device) {
  @autoreleasepool {
    return (obj_handle_t)[(id<MTLDevice>)device newFence];
  }
}

void
unix_MTLBuffer_updateContents(
    obj_handle_t buffer, uint64_t offset, struct WMTConstMemoryPointer data, uint64_t length
) {
  memcpy((void *)((char *)[(id<MTLBuffer>)buffer contents] + offset), data.ptr, length);
  if ([(id<MTLBuffer>)buffer storageMode] == MTLStorageModeManaged)
    [(id<MTLBuffer>)buffer didModifyRange:NSMakeRange(offset, length)];
}

// maps the pages that hold a buffer's contents again at `target`, over `size` bytes its caller has there. returns where
// in them the contents start, or ~0. the view keeps the memory whether or not the buffer lives
uint64_t
unix_MTLBuffer_mapContents(obj_handle_t buffer, void *target, uint64_t size) {
  uint64_t contents = (uint64_t)[(id<MTLBuffer>)buffer contents];
  uint64_t first = contents & ~(uint64_t)vm_page_mask;
  uint64_t length = ((contents + [(id<MTLBuffer>)buffer length] + vm_page_mask) & ~(uint64_t)vm_page_mask) - first;
  if (!contents || length > size)
    return ~0ull;
  mach_vm_address_t view = (mach_vm_address_t)target;
  vm_prot_t current, most;
  kern_return_t ret = mach_vm_remap(
      mach_task_self(), &view, length, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), first, false,
      &current, &most, VM_INHERIT_DEFAULT
  );
  return ret == KERN_SUCCESS ? contents - first : ~0ull;
}



obj_handle_t
unix_MTLDevice_newBinaryArchive(obj_handle_t device, const char *url_str, obj_handle_t *err_out) {
  @autoreleasepool {
    NSString *path_str = NULL;
    NSURL *url = NULL;
    MTLBinaryArchiveDescriptor *desc = [[MTLBinaryArchiveDescriptor alloc] init];
    if (url_str != NULL) {
      path_str = [[NSString alloc] initWithCString:url_str encoding:NSUTF8StringEncoding];
      url = [[NSURL alloc] initFileURLWithPath:resolve_cache_dir(path_str, true)];
      desc.url = url;
    }
    NSError *err = NULL;
    obj_handle_t ret = (obj_handle_t)[(id<MTLDevice>)device newBinaryArchiveWithDescriptor:desc error:&err];
    if (err_out)
      *err_out = (obj_handle_t)[err retain];
    [desc release];
    if (url)
      [url release];
    if (path_str)
      [path_str release];
    return ret;
  }
}

// the archive's calls run on its own thread, which has no pool: what they autorelease is drained here, or it lives as
// long as the thread (the descriptor its getter returns, with the pipeline's functions and compiled variants)
NTSTATUS
_MTLBinaryArchive_serialize(void *obj) {
  struct unixcall_mtlbinaryarchive_serialize *params = obj;
  @autoreleasepool {
    NSString *path_str = [[NSString alloc] initWithCString:(const char *)(uintptr_t)params->url
                                                  encoding:NSUTF8StringEncoding];
    NSString *path = resolve_cache_dir(path_str, true);
    NSURL *url = [[NSURL alloc] initFileURLWithPath:path];
    NSError *err = NULL;
    // straight to the archive's file: Metal writes a new file in its place (a new inode) when the archive gained
    // pipelines, and writes nothing and succeeds when it gained none, so a file of our own renamed over the
    // archive's was not there to rename then, and the rename's failure read as a failed write
    if (![(id<MTLBinaryArchive>)params->archive serializeToURL:url error:&err])
      params->ret_error = (obj_handle_t)[err retain];
    [url release];
    [path_str release];
  }
  return STATUS_SUCCESS;
}

bool
unix_MTLBinaryArchive_add(obj_handle_t archive_handle, obj_handle_t pipeline_handle) {
  @autoreleasepool {
    id<MTLBinaryArchive> archive = (id<MTLBinaryArchive>)archive_handle;
    id pipeline = (id)pipeline_handle, descriptor = objc_getAssociatedObject(pipeline, &archive_descriptor);
    NSError *err = nil;
    // the archives the pipeline was looked up in are not asked again: one of them may have been lost to a fault in
    // Metal since, and holds whoever asks it
    [descriptor setBinaryArchives:nil];
    BOOL added = NO;
    if ([descriptor isKindOfClass:MTLRenderPipelineDescriptor.class])
      added = [archive addRenderPipelineFunctionsWithDescriptor:descriptor error:&err];
    else if ([descriptor isKindOfClass:MTLComputePipelineDescriptor.class])
      added = [archive addComputePipelineFunctionsWithDescriptor:descriptor error:&err];
    else if ([descriptor isKindOfClass:MTLMeshRenderPipelineDescriptor.class])
      added = [archive addMeshRenderPipelineFunctionsWithDescriptor:descriptor error:&err];
    else if ([descriptor isKindOfClass:MTLTileRenderPipelineDescriptor.class])
      added = [archive addTileRenderPipelineFunctionsWithDescriptor:descriptor error:&err];
    objc_setAssociatedObject(pipeline, &archive_descriptor, nil, OBJC_ASSOCIATION_RETAIN);
    if (!added) {
      fprintf(
          stderr, "mullion: could not archive pipeline: %s\n",
          err ? err.localizedDescription.UTF8String : "unsupported pipeline descriptor"
      );
      return false;
    }
  }
  return true;
}


uint64_t
unix_MTLRenderPipelineState_maxTotalThreadgroupsPerMeshGrid(obj_handle_t pipeline) {
  uint64_t ret = [(id<MTLRenderPipelineState>)pipeline maxTotalThreadgroupsPerMeshGrid];
  // an M4 reports 2^20, yet a grid of 2^20 threadgroups runs none of them: the Metal feature set tables'
  // 1048575 ("Maximum threadgroups per mesh shader grid") is the limit the GPU honours
  if (ret > 1048575)
    ret = 1048575;
  return ret;
}

bool
unix_MTLDevice_supportsPlacementSparse(obj_handle_t device_handle) {
  id<MTLDeviceSPI> device = (id<MTLDeviceSPI>)device_handle;
  if (@available(macOS 26.4, *))
    return [device supportsPlacementSparse];
  return false;
}

struct WMTSize
unix_MTLDevice_sparseTileSize(
    obj_handle_t device, enum WMTTextureType type, enum WMTPixelFormat format, uint32_t sample_count,
    enum WMTSparsePageSize page_size
) {
  MTLSize size = [(id<MTLDevice>)device sparseTileSizeWithTextureType:(MTLTextureType)type
                                                          pixelFormat:to_metal_pixel_format(format)
                                                          sampleCount:sample_count
                                                       sparsePageSize:(MTLSparsePageSize)page_size];
  return (struct WMTSize){size.width, size.height, size.depth};
}

obj_handle_t
unix_MTLDevice_newPlacementSparseBuffer(
    obj_handle_t device, uint64_t length, enum WMTResourceOptions options, enum WMTSparsePageSize page_size,
    uint64_t *gpu_address
) {
  @autoreleasepool {
    id<MTLBuffer> buffer = [(id<MTLDevice>)device newBufferWithLength:length
                                                              options:(MTLResourceOptions)options
                                              placementSparsePageSize:(MTLSparsePageSize)page_size];
    *gpu_address = [buffer gpuAddress];
    return (obj_handle_t)buffer;
  }
}

void
unix_MTLTexture_sparseTail(obj_handle_t texture_handle, uint64_t *first_mip, uint64_t *bytes) {
  id<MTLTexture> texture = (id<MTLTexture>)texture_handle;
  *first_mip = [texture firstMipmapInTail];
  *bytes = [texture tailSizeInBytes];
}

bool
unix_MTLDevice_sparseTailHolds(
    obj_handle_t device_handle, const struct WMTTextureInfo *info_in, uint32_t block_width, uint32_t block_height,
    uint32_t block_bytes, uint64_t *first_mip, uint64_t *bytes_out
) {
  bool holds = true;
  *first_mip = 0;
  *bytes_out = 0;
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    struct WMTTextureInfo info = *info_in;
    MTLSparsePageSize page_size = (MTLSparsePageSize)info.placement_sparse_page_size;
    if (!page_size || info.sample_count > 1 || !block_bytes || !block_width || !block_height)
      return holds;
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    fill_texture_descriptor(desc, &info);
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
    [desc release];
    if (!texture)
      return holds;
    NSUInteger first = texture.firstMipmapInTail, mips = texture.mipmapLevelCount;
    *first_mip = first;
    *bytes_out = texture.tailSizeInBytes;
    NSUInteger page = [device sparseTileSizeInBytesForSparsePageSize:page_size];
    if (first >= mips || !*bytes_out || !page) {
      [texture release];
      return holds;
    }
    // the tail's pages, along x, as the queue maps a texture's packed tiles (Tiling::place)
    NSUInteger pages = (*bytes_out + page - 1) / page;
    MTLHeapDescriptor *heap_desc = [[MTLHeapDescriptor alloc] init];
    heap_desc.type = MTLHeapTypePlacement;
    heap_desc.storageMode = MTLStorageModePrivate;
    heap_desc.maxCompatiblePlacementSparsePageSize = page_size;
    heap_desc.size = pages * page;
    id<MTLHeap> heap = [device newHeapWithDescriptor:heap_desc];
    [heap_desc release];
    // each tail mip's blocks, one after the other, every byte of a mip its own value
    NSUInteger offsets[32] = {0}, rows[32] = {0}, images[32] = {0}, total = 0;
    for (NSUInteger m = first; m < mips && m < 32; m++) {
      NSUInteger w = MAX(1, info.width >> m), h = MAX(1, info.height >> m);
      NSUInteger d = info.type == WMTTextureType3D ? MAX(1, info.depth >> m) : 1;
      rows[m] = (w + block_width - 1) / block_width * block_bytes;
      images[m] = (h + block_height - 1) / block_height * rows[m];
      offsets[m] = total;
      total += images[m] * d;
    }
    id<MTLBuffer> upload = heap ? [device newBufferWithLength:total options:MTLResourceStorageModeShared] : nil;
    id<MTLBuffer> readback = upload ? [device newBufferWithLength:total options:MTLResourceStorageModeShared] : nil;
    if (readback) {
      const MTL4UpdateSparseTextureMappingOperation op = {
          .mode = MTLSparseTextureMappingModeMap,
          .textureRegion = MTLRegionMake3D(0, 0, 0, pages, 1, 1),
          .textureLevel = first,
      };
      const NSUInteger *offset = offsets, *row = rows, *image = images;
      void (^map)(id<MTL4CommandQueue>) = ^(id<MTL4CommandQueue> queue) {
        [queue updateTextureMappings:texture heap:heap operations:&op count:1];
      };
      bool completed = ask_gpu(device, @[ texture, heap, upload, readback ], map, ^(id<MTL4CommandBuffer> commands) {
        id<MTL4ComputeCommandEncoder> blit = [commands computeCommandEncoder];
        [blit barrierAfterQueueStages:MTLStageResourceState
                         beforeStages:MTLStageBlit
                    visibilityOptions:MTL4VisibilityOptionDevice];
        for (int pass = 0; pass < 2; pass++) {
          for (NSUInteger m = first; m < mips && m < 32; m++) {
            NSUInteger w = MAX(1, info.width >> m), h = MAX(1, info.height >> m);
            NSUInteger d = info.type == WMTTextureType3D ? MAX(1, info.depth >> m) : 1;
            if (!pass) {
              memset((char *)upload.contents + offset[m], 0x40 + (int)m, image[m] * d);
              [blit copyFromBuffer:upload
                         sourceOffset:offset[m]
                    sourceBytesPerRow:row[m]
                  sourceBytesPerImage:image[m]
                           sourceSize:MTLSizeMake(w, h, d)
                            toTexture:texture
                     destinationSlice:0
                     destinationLevel:m
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
            } else {
              [blit copyFromTexture:texture
                               sourceSlice:0
                               sourceLevel:m
                              sourceOrigin:MTLOriginMake(0, 0, 0)
                                sourceSize:MTLSizeMake(w, h, d)
                                  toBuffer:readback
                         destinationOffset:offset[m]
                    destinationBytesPerRow:row[m]
                  destinationBytesPerImage:image[m]];
            }
          }
          [blit barrierAfterEncoderStages:MTLStageBlit
                      beforeEncoderStages:MTLStageBlit
                        visibilityOptions:MTL4VisibilityOptionDevice];
        }
        [blit endEncoding];
      });
      if (completed) {
        const unsigned char *bytes = readback.contents;
        for (NSUInteger m = first; m < mips && m < 32 && holds; m++) {
          NSUInteger d = info.type == WMTTextureType3D ? MAX(1, info.depth >> m) : 1;
          for (NSUInteger i = 0; i < images[m] * d; i++)
            if (bytes[offsets[m] + i] != (unsigned char)(0x40 + m)) {
              holds = false;
              break;
            }
        }
      }
    }
    [readback release];
    [upload release];
    [heap release];
    [texture release];
  }
  return holds;
}

obj_handle_t
unix_MTLDevice_newMTL4CommandQueue(obj_handle_t device) {
  @autoreleasepool {
    return (obj_handle_t)[(id<MTLDevice>)device newMTL4CommandQueue];
  }
}

/* the WMTSparse* operations are Metal's MTL4 sparse mapping operations, field for field. a sizeof is answered at
 * compile time, on any macOS, so these need no availability check */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
_Static_assert(sizeof(struct WMTSparseBufferMapping) == sizeof(MTL4UpdateSparseBufferMappingOperation), "");
_Static_assert(sizeof(struct WMTSparseTextureMapping) == sizeof(MTL4UpdateSparseTextureMappingOperation), "");
_Static_assert(sizeof(struct WMTSparseBufferMappingCopy) == sizeof(MTL4CopySparseBufferMappingOperation), "");
_Static_assert(sizeof(struct WMTSparseTextureMappingCopy) == sizeof(MTL4CopySparseTextureMappingOperation), "");
#pragma clang diagnostic pop

void
unix_MTL4CommandQueue_updateMappings(
    obj_handle_t queue_handle, obj_handle_t resource, bool texture, obj_handle_t heap, const void *operations,
    uint64_t count
) {
  id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)queue_handle;
  if (texture)
    [queue updateTextureMappings:(id<MTLTexture>)resource heap:(id<MTLHeap>)heap operations:operations count:count];
  else
    [queue updateBufferMappings:(id<MTLBuffer>)resource heap:(id<MTLHeap>)heap operations:operations count:count];
}

void
unix_MTL4CommandQueue_copyMappings(
    obj_handle_t queue_handle, obj_handle_t source, obj_handle_t destination, bool texture, const void *operations,
    uint64_t count
) {
  id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)queue_handle;
  if (texture)
    [queue copyTextureMappingsFromTexture:(id<MTLTexture>)source
                                toTexture:(id<MTLTexture>)destination
                               operations:operations
                                    count:count];
  else
    [queue copyBufferMappingsFromBuffer:(id<MTLBuffer>)source
                               toBuffer:(id<MTLBuffer>)destination
                             operations:operations
                                  count:count];
}

void
unix_MTL4CommandQueue_event(obj_handle_t queue_handle, obj_handle_t event_handle, uint64_t value, bool wait) {
  id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)queue_handle;
  id<MTLEvent> event = (id<MTLEvent>)event_handle;
  if (wait)
    [queue waitForEvent:event value:value];
  else
    [queue signalEvent:event value:value];
}

uint64_t
unix_MTLDevice_gpuCoreCount(obj_handle_t device) {
  uint64_t registry_id = [(id<MTLDevice>)device registryID];

  struct GpuCoreCountEntry {
    uint64_t registry_id;
    uint64_t core_count;
    bool valid;
  };
  static struct GpuCoreCountEntry cache[8];
  static pthread_mutex_t cache_mutex = PTHREAD_MUTEX_INITIALIZER;

  pthread_mutex_lock(&cache_mutex);
  for (size_t i = 0; i < sizeof(cache) / sizeof(cache[0]); i++) {
    if (cache[i].valid && cache[i].registry_id == registry_id) {
      uint64_t ret = cache[i].core_count;
      pthread_mutex_unlock(&cache_mutex);
      return ret;
    }
  }
  pthread_mutex_unlock(&cache_mutex);

  // the device's own IORegistry entry says how many GPU cores it has; Metal does not
  io_service_t entry = IOServiceGetMatchingService(
      kIOMainPortDefault, IORegistryEntryIDMatching(registry_id)
  );
  CFTypeRef count = entry ? IORegistryEntryCreateCFProperty(entry, CFSTR("gpu-core-count"), kCFAllocatorDefault, 0) : NULL;
  uint64_t cores = 0;
  if (count && CFGetTypeID(count) == CFNumberGetTypeID()) {
    int64_t raw_cores = 0;
    if (CFNumberGetValue(count, kCFNumberSInt64Type, &raw_cores) && raw_cores > 0)
      cores = (uint64_t)raw_cores;
  }
  if (count)
    CFRelease(count);
  if (entry)
    IOObjectRelease(entry);

  pthread_mutex_lock(&cache_mutex);
  size_t slot = 0;
  for (size_t i = 0; i < sizeof(cache) / sizeof(cache[0]); i++) {
    if (!cache[i].valid || cache[i].registry_id == registry_id) {
      slot = i;
      break;
    }
  }
  cache[slot].registry_id = registry_id;
  cache[slot].core_count = cores;
  cache[slot].valid = true;
  pthread_mutex_unlock(&cache_mutex);

  return cores;
}

void
unix_MTLDevice_sampleTimestamps(obj_handle_t device, uint64_t *cpu_timestamp, uint64_t *gpu_timestamp) {
  MTLTimestamp cpu, gpu;
  [(id<MTLDevice>)device sampleTimestamps:&cpu gpuTimestamp:&gpu];
  *cpu_timestamp = cpu;
  *gpu_timestamp = gpu;
}

bool
unix_MTLSharedEvent_waitUntilSignaledValue(obj_handle_t event, uint64_t value, uint64_t timeout) {
  return [(id<MTLSharedEvent>)event waitUntilSignaledValue:value timeoutMS:timeout];
}

void
unix_MTLCounterSampleBuffer_resolveCounterRange(
    obj_handle_t heap, uint32_t start, uint32_t len, void *data_out, uint64_t data_length
) {
  @autoreleasepool {
    NSData *data = [(id<MTL4CounterHeap>)heap resolveCounterRange:NSMakeRange(start, len)];
    if (data && data_out) {
      [data getBytes:data_out length:data_length];
    }
  }
}

obj_handle_t
unix_MTLDevice_newTileRenderPipelineState(
    obj_handle_t device, const struct WMTTileRenderPipelineInfo *info, obj_handle_t *err_out
) {
  @autoreleasepool {
    MTLTileRenderPipelineDescriptor *descriptor = [[MTLTileRenderPipelineDescriptor alloc] init];

    for (unsigned i = 0; i < 8; i++) {
      descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->color_formats[i]);
    }

    set_immutable_buffers(descriptor.tileBuffers, info->immutable_tile_buffers);

    descriptor.rasterSampleCount = info->raster_sample_count;
    descriptor.threadgroupSizeMatchesTileSize = info->tgsize_matches_tile_size;

    descriptor.tileFunction = (id<MTLFunction>)info->tile_function;

    MTLPipelineOption options = look_up_in_archives(
        descriptor, info->binary_archives_for_lookup, info->num_binary_archives_for_lookup, info->fail_on_binary_archive_miss
    );
    NSError *err = nil;
    id pipeline = [(id<MTLDevice>)device newRenderPipelineStateWithTileDescriptor:descriptor
                                                                  options:options
                                                               reflection:nil
                                                                    error:&err];
    return finish_pipeline(pipeline, descriptor, info->keep_for_binary_archive, err, err_out);
  }
}

obj_handle_t
unix_MTLDevice_newResidencySet(obj_handle_t device, uint64_t init_capacity, obj_handle_t *err_out) {
  @autoreleasepool {
    NSError *err = NULL;
    MTLResidencySetDescriptor *descriptor = [[MTLResidencySetDescriptor alloc] init];
    descriptor.initialCapacity = init_capacity;
    obj_handle_t ret = (obj_handle_t)[(id<MTLDevice>)device newResidencySetWithDescriptor:descriptor error:&err];
    if (err_out)
      *err_out = (obj_handle_t)[err retain];
    [descriptor release];
    return ret;
  }
}

void
unix_MTLResidencySet_addAllocations(obj_handle_t residency_set, const obj_handle_t *allocations, uint64_t count) {
  id<MTLResidencySet> set = (id<MTLResidencySet>)residency_set;
  [set addAllocations:(id<MTLAllocation> const *)allocations count:count];
}

void
unix_MTLResidencySet_removeAllocations(obj_handle_t residency_set, const obj_handle_t *allocations, uint64_t count) {
  id<MTLResidencySet> set = (id<MTLResidencySet>)residency_set;
  [set removeAllocations:(id<MTLAllocation> const *)allocations count:count];
}

void
unix_MTLResidencySet_commit(obj_handle_t residency_set) {
  [(id<MTLResidencySet>)residency_set commit];
}

void
unix_MTLResidencySet_requestResidency(obj_handle_t residency_set) {
  [(id<MTLResidencySet>)residency_set requestResidency];
}

void
unix_MTLCommandQueue_addResidencySet(obj_handle_t queue, obj_handle_t residency_set) {
  [(id<MTLCommandQueue>)queue addResidencySet:(id<MTLResidencySet>)residency_set];
}

obj_handle_t
unix_MTLDevice_newHeap(obj_handle_t device_handle, const struct WMTHeapInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    MTLHeapDescriptor *desc = [[MTLHeapDescriptor alloc] init];
    desc.resourceOptions = (MTLResourceOptions)info->options;
    desc.type = (MTLHeapType)info->type;
    if (desc.type == MTLHeapTypeSparse)
      desc.sparsePageSize = (MTLSparsePageSize)info->sparse_page_size;
    else
      desc.maxCompatiblePlacementSparsePageSize = (MTLSparsePageSize)info->sparse_page_size;
    desc.size = info->size;

    obj_handle_t ret = (obj_handle_t)[device newHeapWithDescriptor:desc];

    [desc release];
    return ret;
  }
}

struct WMTSizeAndAlign
unix_MTLDevice_heapBufferSizeAndAlign(obj_handle_t device, uint64_t length, enum WMTResourceOptions options) {
  MTLSizeAndAlign ret =
      [(id<MTLDevice>)device heapBufferSizeAndAlignWithLength:length options:(MTLResourceOptions)options];
  return (struct WMTSizeAndAlign){ret.size, ret.align};
}

struct WMTSizeAndAlign
unix_MTLDevice_heapTextureSizeAndAlign(obj_handle_t device, struct WMTTextureInfo *info) {
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);
  MTLSizeAndAlign ret = [(id<MTLDevice>)device heapTextureSizeAndAlignWithDescriptor:desc];
  [desc release];
  return (struct WMTSizeAndAlign){ret.size, ret.align};
}

obj_handle_t
unix_MTLHeap_newBuffer(obj_handle_t heap_handle, struct WMTBufferInfo *info, uint64_t offset) {
  @autoreleasepool {
    id<MTLHeap> heap = (id<MTLHeap>)heap_handle;
    id<MTLBuffer> buffer;
    if (~offset == 0)
      buffer = [heap newBufferWithLength:info->length options:(enum MTLResourceOptions)info->options];
    else
      buffer = [heap newBufferWithLength:info->length options:(enum MTLResourceOptions)info->options offset:offset];
    info->memory.ptr = [heap storageMode] == MTLStorageModePrivate ? NULL : [buffer contents];

    info->gpu_address = [buffer gpuAddress];
    return (obj_handle_t)buffer;
  }
}

obj_handle_t
unix_MTLHeap_newTexture(obj_handle_t heap_handle, struct WMTTextureInfo *info, uint64_t offset) {
  @autoreleasepool {
    id<MTLHeap> heap = (id<MTLHeap>)heap_handle;
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    fill_texture_descriptor(desc, info);

    id<MTLTexture> ret;
    if (~offset == 0)
      ret = [heap newTextureWithDescriptor:desc];
    else
      ret = [heap newTextureWithDescriptor:desc offset:offset];
    info->gpu_resource_id = [ret gpuResourceID]._impl;
    info->mach_port = 0;

    [desc release];
    return (obj_handle_t)ret;
  }
}

obj_handle_t
unix_MTLDevice_newIndirectCommandBuffer(
    obj_handle_t device_handle, struct WMTIndirectCommandBufferInfo *info, uint64_t max_count,
    enum WMTResourceOptions options
) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;

    MTLIndirectCommandBufferDescriptor *desc = [[MTLIndirectCommandBufferDescriptor alloc] init];

    desc.commandTypes = (MTLIndirectCommandType)info->type;

    desc.maxFragmentBufferBindCount = info->max_fragment_buffer_binding;
    desc.maxKernelBufferBindCount = info->max_kernel_buffer_binding;
    desc.maxKernelThreadgroupMemoryBindCount = info->max_kernel_threadgroup_memory_binding;
    desc.maxMeshBufferBindCount = info->max_mesh_buffer_binding;
    desc.maxObjectBufferBindCount = info->max_object_buffer_binding;
    desc.maxObjectThreadgroupMemoryBindCount = info->max_object_threadgroup_memory_binding;
    desc.maxVertexBufferBindCount = info->max_vertex_buffer_binding;

    desc.inheritBuffers = info->inherit_buffers;
    desc.inheritPipelineState = info->inherit_pso;
    desc.supportDynamicAttributeStride = info->support_dynamic_attribute_stride;
    desc.supportRayTracing = info->support_ray_tracing;

#if 0 // needs macOS 26 SDK, and we don't really use it at the moment
    desc.inheritCullMode = info->inherit_cull_mode;
    desc.inheritDepthBias = info->inherit_depth_bias;
    desc.inheritDepthClipMode = info->inherit_depth_clip_mode;
    desc.inheritDepthStencilState = info->inherit_depth_stencil_state;
    desc.inheritFrontFacingWinding = info->inherit_front_facing;
    desc.inheritTriangleFillMode = info->inherit_fill_mode;
    desc.supportColorAttachmentMapping = info->support_color_attachment_mapping;
#endif

    id<MTLIndirectCommandBuffer> icb =
        [device newIndirectCommandBufferWithDescriptor:desc
                                       maxCommandCount:max_count
                                               options:(MTLResourceOptions)options];
    info->gpu_resource_id = [icb gpuResourceID]._impl;
    [desc release];
    return (obj_handle_t)icb;
  }
}

obj_handle_t
unix_MTLDevice_newLibraryWithSource(
    obj_handle_t device_handle, const char *source_bytes, uint64_t length, obj_handle_t *err_out
) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    NSString *source = [[NSString alloc] initWithBytes:source_bytes length:length encoding:NSASCIIStringEncoding];
    NSError *err = NULL;
    // without options Metal compiles for the language version of the SDK the host program was linked against, which
    // may predate what the source uses (a Wine loader linked against an old SDK gets MSL 2.4, without mesh shaders):
    // ask for the newest this macOS has
    MTLCompileOptions *options = [[MTLCompileOptions alloc] init];
    options.languageVersion = MTLLanguageVersion4_0;
    obj_handle_t ret = (obj_handle_t)[device newLibraryWithSource:source options:options error:&err];
    if (err_out)
      *err_out = (obj_handle_t)[err retain];
    [options release];
    [source release];
    return ret;
  }
}

void
unix_MTLTexture_getBytes(
    obj_handle_t texture, struct WMTOrigin origin, struct WMTSize size, uint64_t level, uint64_t slice,
    struct WMTMemoryPointer data, uint64_t bytes_per_row, uint64_t bytes_per_image
) {
  [(id<MTLTexture>)texture getBytes:data.ptr
                        bytesPerRow:bytes_per_row
                      bytesPerImage:bytes_per_image
                         fromRegion:MTLRegionMake3D(origin.x, origin.y, origin.z, size.width, size.height, size.depth)
                        mipmapLevel:level
                              slice:slice];
}


_Static_assert(sizeof(struct SM50_RAY_INSTANCE) == sizeof(MTLIndirectAccelerationStructureInstanceDescriptor), "");
_Static_assert(
    offsetof(struct SM50_RAY_INSTANCE, intersection_function_table_offset) ==
        offsetof(MTLIndirectAccelerationStructureInstanceDescriptor, intersectionFunctionTableOffset),
    ""
);
_Static_assert(
    offsetof(struct SM50_RAY_INSTANCE, structure) ==
        offsetof(MTLIndirectAccelerationStructureInstanceDescriptor, accelerationStructureID),
    ""
);

// the Metal descriptor of a WMTAccelerationStructureInfo, autoreleased
MTLAccelerationStructureDescriptor *
acceleration_structure_descriptor(const struct WMTAccelerationStructureInfo *info) {
  if (info->instances) {
    MTLInstanceAccelerationStructureDescriptor *desc = [MTLInstanceAccelerationStructureDescriptor descriptor];
    desc.usage = (MTLAccelerationStructureUsage)info->usage;
    desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
    desc.instanceDescriptorBuffer = (id<MTLBuffer>)info->instance_buffer;
    desc.instanceDescriptorStride = sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
    desc.instanceCount = info->instance_count;
    return desc;
  }
  const struct WMTAccelerationStructureGeometry *geometries = info->geometries.ptr;
  NSMutableArray *array = [NSMutableArray arrayWithCapacity:info->geometry_count];
  for (uint32_t i = 0; i < info->geometry_count; i++) {
    const struct WMTAccelerationStructureGeometry *g = &geometries[i];
    MTLAccelerationStructureGeometryDescriptor *geometry;
    if (g->vertex_format == WMTAttributeFormatInvalid) {
      MTLAccelerationStructureBoundingBoxGeometryDescriptor *boxes =
          [MTLAccelerationStructureBoundingBoxGeometryDescriptor descriptor];
      boxes.boundingBoxBuffer = (id<MTLBuffer>)g->buffer;
      boxes.boundingBoxBufferOffset = g->offset;
      boxes.boundingBoxStride = g->stride;
      boxes.boundingBoxCount = g->count;
      geometry = boxes;
    } else {
      MTLAccelerationStructureTriangleGeometryDescriptor *triangles =
          [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
      triangles.vertexBuffer = (id<MTLBuffer>)g->buffer;
      triangles.vertexBufferOffset = g->offset;
      triangles.vertexStride = g->stride;
      triangles.vertexFormat = (MTLAttributeFormat)g->vertex_format;
      triangles.indexBuffer = (id<MTLBuffer>)g->index_buffer;
      triangles.indexBufferOffset = g->index_offset;
      triangles.indexType = (MTLIndexType)g->index_type;
      triangles.triangleCount = g->count;
      triangles.transformationMatrixBuffer = (id<MTLBuffer>)g->transform_buffer;
      triangles.transformationMatrixBufferOffset = g->transform_offset;
      if (g->transform_buffer && !g->transform_column_major) {
        triangles.transformationMatrixLayout = MTLMatrixLayoutRowMajor;
      }
      geometry = triangles;
    }
    geometry.opaque = g->opaque;
    geometry.allowDuplicateIntersectionFunctionInvocation = !g->no_duplicate_any_hit;
    [array addObject:geometry];
  }
  MTLPrimitiveAccelerationStructureDescriptor *desc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
  desc.usage = (MTLAccelerationStructureUsage)info->usage;
  desc.geometryDescriptors = array;
  return desc;
}

void
unix_MTLDevice_accelerationStructureSizes(obj_handle_t device, struct WMTAccelerationStructureInfo *info) {
  @autoreleasepool {
    MTLAccelerationStructureSizes sizes = [(id<MTLDevice>)device
        accelerationStructureSizesWithDescriptor:acceleration_structure_descriptor(info)];
    info->size = sizes.accelerationStructureSize;
    info->build_scratch_size = sizes.buildScratchBufferSize;
    info->refit_scratch_size = sizes.refitScratchBufferSize;
  }
}

obj_handle_t
unix_MTLDevice_newAccelerationStructure(obj_handle_t device, uint64_t size, uint64_t *gpu_resource_id) {
  @autoreleasepool {
    id<MTLAccelerationStructure> structure = [(id<MTLDevice>)device newAccelerationStructureWithSize:size];
    *gpu_resource_id = structure.gpuResourceID._impl;
    return (obj_handle_t)structure;
  }
}

obj_handle_t
unix_MTLDevice_newLinkedComputePipelineState(
    obj_handle_t device, const struct WMTLinkedComputePipelineInfo *info, obj_handle_t *err_out
) {
  @autoreleasepool {
    MTLComputePipelineDescriptor *descriptor = [[MTLComputePipelineDescriptor alloc] init];
    NSError *err = NULL;
    MTLLinkedFunctions *linked = [MTLLinkedFunctions linkedFunctions];
    linked.functions = [NSArray arrayWithObjects:(id<MTLFunction> *)info->functions.ptr count:info->function_count];
    descriptor.computeFunction = (id<MTLFunction>)info->compute_function;
    descriptor.linkedFunctions = linked;
    descriptor.maxCallStackDepth = info->max_call_stack_depth;
    obj_handle_t ret = (obj_handle_t)[(id<MTLDevice>)device newComputePipelineStateWithDescriptor:descriptor
                                                                                          options:MTLPipelineOptionNone
                                                                                       reflection:nil
                                                                                            error:&err];
    if (err_out)
      *err_out = (obj_handle_t)[err retain];
    [descriptor release];
    return ret;
  }
}

obj_handle_t
unix_MTLComputePipelineState_newVisibleFunctionTable(
    obj_handle_t pso_handle, const obj_handle_t *functions, uint64_t function_count
) {
  id<MTLComputePipelineState> pso = (id<MTLComputePipelineState>)pso_handle;
  @autoreleasepool {
    MTLVisibleFunctionTableDescriptor *descriptor = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
    descriptor.functionCount = function_count;
    id<MTLVisibleFunctionTable> table = [pso newVisibleFunctionTableWithDescriptor:descriptor];
    for (uint64_t i = 0; i < function_count; i++)
      if (functions[i])
        [table setFunction:[pso functionHandleWithFunction:(id<MTLFunction>)functions[i]] atIndex:i];
    return (obj_handle_t)table;
  }
}


/* whether a sparse read of a writable placement sparse texture answers for residency by tile where the shader gave a
 * texel: an M3 Max with macOS 26.6 did (sparse_read(p) told of tile p, and of the texel only as sparse_read(p / tile
 * size)), the same GPU with macOS 27.2 does not, and Apple documents neither. so the GPU is asked: of a texture of
 * four tiles by four the second tile of the first row is mapped alone, and a kernel reads the texel in that tile's
 * middle and the texel whose coordinates are the tile's, (1, 0), which lies in the first tile. where texels are read
 * the first is resident and the second is not, where tiles are read it is the other way round. any other answer, or
 * a GPU without such textures, says texels */
bool
unix_MTLDevice_sparseResidencyInTiles(obj_handle_t device_handle) {
  id<MTLDeviceSPI> device = (id<MTLDeviceSPI>)device_handle;
  bool ret = false;
  if (@available(macOS 26.4, *)) {
    @autoreleasepool {
      const MTLSparsePageSize page_size = MTLSparsePageSize16;
      NSUInteger page = [device supportsPlacementSparse] ? [device sparseTileSizeInBytesForSparsePageSize:page_size] : 0;
      if (!page)
        return false;
      MTLSize tile = [device sparseTileSizeWithTextureType:MTLTextureType2D
                                               pixelFormat:MTLPixelFormatR32Uint
                                               sampleCount:1
                                            sparsePageSize:page_size];
      MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                      width:tile.width * 4
                                                                                     height:tile.height * 4
                                                                                  mipmapped:NO];
      desc.storageMode = MTLStorageModePrivate;
      desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      desc.placementSparsePageSize = page_size;
      id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
      MTLHeapDescriptor *heap_desc = [[MTLHeapDescriptor alloc] init];
      heap_desc.type = MTLHeapTypePlacement;
      heap_desc.storageMode = MTLStorageModePrivate;
      heap_desc.maxCompatiblePlacementSparsePageSize = page_size;
      heap_desc.size = page;
      id<MTLHeap> heap = texture ? [device newHeapWithDescriptor:heap_desc] : nil;
      [heap_desc release];
      id<MTLLibrary> library =
          heap ? [device newLibraryWithSource:@"#include <metal_stdlib>\n"
                                               "using namespace metal;\n"
                                               "kernel void residency(texture2d<uint> t [[texture(0)]],\n"
                                               "                      constant uint2 *at [[buffer(0)]],\n"
                                               "                      device uint *out [[buffer(1)]]) {\n"
                                               "  out[0] = t.sparse_read(at[0]).resident();\n"
                                               "  out[1] = t.sparse_read(at[1]).resident();\n"
                                               "}\n"
                                      options:nil
                                        error:nil]
               : nil;
      id<MTLFunction> function = [library newFunctionWithName:@"residency"];
      id<MTLComputePipelineState> pipeline = function ? [device newComputePipelineStateWithFunction:function error:nil] : nil;
      id<MTLBuffer> at = pipeline ? [device newBufferWithLength:4 * sizeof(uint32_t) options:MTLResourceStorageModeShared] : nil;
      id<MTLBuffer> out = at ? [device newBufferWithLength:2 * sizeof(uint32_t) options:MTLResourceStorageModeShared] : nil;
      MTL4ArgumentTableDescriptor *table_desc = [[[MTL4ArgumentTableDescriptor alloc] init] autorelease];
      table_desc.maxBufferBindCount = 2;
      table_desc.maxTextureBindCount = 1;
      id<MTL4ArgumentTable> table = [[device newArgumentTableWithDescriptor:table_desc error:nil] autorelease];
      if (out && table) {
        uint32_t *coordinates = at.contents, *answers = out.contents;
        coordinates[0] = tile.width + tile.width / 2, coordinates[1] = tile.height / 2;
        coordinates[2] = 1, coordinates[3] = 0;
        answers[0] = answers[1] = ~0u;
        [table setTexture:texture.gpuResourceID atIndex:0];
        [table setAddress:at.gpuAddress atIndex:0];
        [table setAddress:out.gpuAddress atIndex:1];
        const MTL4UpdateSparseTextureMappingOperation op = {
            .mode = MTLSparseTextureMappingModeMap,
            .textureRegion = MTLRegionMake3D(1, 0, 0, 1, 1, 1),
        };
        void (^map)(id<MTL4CommandQueue>) = ^(id<MTL4CommandQueue> queue) {
          [queue updateTextureMappings:texture heap:heap operations:&op count:1];
        };
        if (ask_gpu(device, @[ texture, heap, pipeline, at, out ], map, ^(id<MTL4CommandBuffer> commands) {
              id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
              [encoder barrierAfterQueueStages:MTLStageResourceState
                                  beforeStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice];
              [encoder setComputePipelineState:pipeline];
              [encoder setArgumentTable:table];
              [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
              [encoder endEncoding];
            }))
          ret = answers[0] == 0 && answers[1] == 1;
        if (answers[0] + answers[1] != 1)
          fprintf(stderr, "mullion: a sparse read's residency is neither by texel nor by tile here (%u, %u)\n", answers[0],
                  answers[1]);
      } else {
        fprintf(stderr, "mullion: how a sparse read answers for residency could not be asked\n");
      }
      [out release];
      [at release];
      [pipeline release];
      [function release];
      [library release];
      [heap release];
      [texture release];
    }
  }
  return ret;
}
