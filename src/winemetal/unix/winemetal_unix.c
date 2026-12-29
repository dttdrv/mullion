#include <stdatomic.h>
#include <errno.h>
#include <limits.h>
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <os/lock.h>
#include <os/os_sync_wait_on_address.h>
#import <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#import <ColorSync/ColorSync.h>
#import <CoreFoundation/CFRunLoop.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/QuartzCore.h>
#include "objc/objc-runtime.h"
#include <bootstrap.h>
#include <mach/mach_port.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <simd/simd.h>
#define WINEMETAL_API
#include "../winemetal_thunks.h"
#include "../airconv_thunks.h"
#include "airconv_ray.h"
#include "mullion_occlusion.h"
#include "mullion_placement.h"
#include "display_cache.h"
#include "render_pass_descriptor.h"

typedef int NTSTATUS;
#define STATUS_SUCCESS 0
#define STATUS_UNSUCCESSFUL 0xC0000001

void
execute_on_main(dispatch_block_t block) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), block);
  }
}

static void
unix_NSObject_retain(obj_handle_t obj) {
  [(NSObject *)obj retain];
}

static void
unix_NSObject_release(obj_handle_t obj) {
  [(NSObject *)obj release];
}

// MULLION_D3D12_GPU_ERRORS, or MULLION_TRACE_GPU=heavy as the process's trace calls say (unix_WMTTraceWrite): the error of
// a command buffer the GPU failed lists its encoders and what became of each
static bool encoder_errors;

__attribute__((constructor)) static void
init_encoder_errors(void) {
  encoder_errors = getenv("MULLION_D3D12_GPU_ERRORS") || getenv("DXMT_D3D12_GPU_ERRORS");
}

static NTSTATUS
_MTLCopyAllDevices(void *obj) {
  struct unixcall_copy_all_devices *params = obj;
  params->ret = (obj_handle_t)MTLCopyAllDevices();
  return STATUS_SUCCESS;
}

static uint32_t
unix_NSString_getCString(obj_handle_t str, char *buffer, uint64_t maxLength, enum WMTStringEncoding encoding) {
  return (uint32_t)[(NSString *)str getCString:buffer maxLength:maxLength encoding:(NSStringEncoding)encoding];
}

// MULLION_SHADER_LOG=1 gives every command queue a log state, which hands what the GPU logs while it runs a command
// buffer's shaders (os_log in a shader, and shader validation's reports under MTL_SHADER_VALIDATION=1) to Mullion's
// stderr as it comes ("mullion: shader log: <message>"). one state per device, of 1 MB, which Metal fills between
// command buffers. Metal 4's queues take it per command buffer, so their command buffers have none
static id<MTLLogState>
queue_log_state(id<MTLDevice> device) {
  static bool asked, on;
  static id<MTLLogState> state;
  static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
  os_unfair_lock_lock(&lock);
  if (!asked) {
    asked = true;
    const char *given = getenv("MULLION_SHADER_LOG");
    on = given && !strcmp(given, "1");
    if (on) {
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
        fprintf(stderr, "mullion: MULLION_SHADER_LOG: no log state: %s\n",
                error.localizedDescription.UTF8String ?: "unknown error");
    }
  }
  os_unfair_lock_unlock(&lock);
  return state;
}

static obj_handle_t
unix_MTLDevice_newCommandQueue(obj_handle_t device_handle, uint64_t maxCommandBufferCount) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    id<MTLLogState> log = queue_log_state(device);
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

static obj_handle_t
unix_MTLCommandQueue_commandBuffer(obj_handle_t queue) {
  if (__atomic_load_n(&encoder_errors, __ATOMIC_RELAXED)) {
    MTLCommandBufferDescriptor *descriptor = [[[MTLCommandBufferDescriptor alloc] init] autorelease];
    descriptor.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
    return (obj_handle_t)[(id<MTLCommandQueue>)queue commandBufferWithDescriptor:descriptor];
  }
  return (obj_handle_t)[(id<MTLCommandQueue>)queue commandBuffer];
}

static void
unix_MTLCommandBuffer_commitSignaling(obj_handle_t cmdbuf, obj_handle_t event_handle, uint64_t value) {
  id<MTLCommandBuffer> commands = (id<MTLCommandBuffer>)cmdbuf;
  id<MTLSharedEvent> event = (id<MTLSharedEvent>)event_handle;
  [commands encodeSignalEvent:event value:value];
  // a failed buffer may never reach the signal. unblock every queue, including those waiting behind a fence.
  [commands addCompletedHandler:^(id<MTLCommandBuffer> completed) {
    if (completed.status == MTLCommandBufferStatusError) {
      event.signaledValue = UINT64_MAX;
      NSLog(@"[Mullion] target initialization failed: %@", completed.error);
    }
  }];
  [commands commit];
}

static void
unix_MTLCommandBuffer_waitUntilSignaled(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) {
  id<MTLCommandBuffer> buffer = (id<MTLCommandBuffer>)cmdbuf;
  // the buffer signals the event after its work, which a failed buffer may never reach: its status ends the wait then.
  // what the work wrote is visible to the CPU at the signal, as at a GPU wait for it (Metal, Resource synchronization:
  // events), before Metal calls the buffer completed
  // a buffer that fails before its signal ends the wait within a few milliseconds; a long one costs a status read each
  while (![(id<MTLSharedEvent>)event waitUntilSignaledValue:value timeoutMS:4])
    if ([buffer status] >= MTLCommandBufferStatusCompleted)
      break;
}

static obj_handle_t
unix_MTLDevice_newSharedEvent(obj_handle_t device) {
  @autoreleasepool {
    return (obj_handle_t)[(id<MTLDevice>)device newSharedEvent];
  }
}

static obj_handle_t
unix_MTLDevice_newBuffer(obj_handle_t device_handle, struct WMTBufferInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    id<MTLBuffer> buffer;
    if (info->memory.ptr) {
      buffer = [device newBufferWithBytesNoCopy:info->memory.ptr
                                         length:info->length
                                        options:(enum MTLResourceOptions)info->options
                                    deallocator:NULL];
    } else {
      buffer = [device newBufferWithLength:info->length options:(enum MTLResourceOptions)info->options];
      info->memory.ptr = [buffer storageMode] == MTLStorageModePrivate ? NULL : [buffer contents];
    }
    info->gpu_address = [buffer gpuAddress];
    return (obj_handle_t)buffer;
  }
}

static obj_handle_t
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
      if (@available(macOS 26.0, *))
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

static obj_handle_t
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

MTLPixelFormat to_metal_pixel_format(enum WMTPixelFormat format) {
  return (MTLPixelFormat)ORIGINAL_FORMAT(format);
}

static obj_handle_t
unix_DispatchData_takeBitcode(uint64_t bitcode) {
  struct SM50_COMPILED_BITCODE bytes;
  SM50GetCompiledBitcode((sm50_bitcode_t)bitcode, &bytes);
  // the default destructor copies the bytes before returning, even if the library later fails to load.
  dispatch_data_t data = dispatch_data_create(bytes.Data, bytes.Size, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  SM50DestroyBitcode((sm50_bitcode_t)bitcode);
  return (obj_handle_t)data;
}

// the caller checks the value again on early return, including memory pressure and interrupted waits.
static void
unix_WMTWaitForCPUValue(const void *address, uint64_t value) {
  if (os_sync_wait_on_address((void *)address, value, sizeof(value), OS_SYNC_WAIT_ON_ADDRESS_NONE) < 0 &&
      errno != EINTR && errno != EFAULT && errno != ENOMEM)
    perror("mullion: os_sync_wait_on_address");
}

static void
unix_WMTWakeCPUWaiters(const void *address) {
  if (os_sync_wake_by_address_all((void *)address, sizeof(uint64_t), OS_SYNC_WAKE_BY_ADDRESS_NONE) < 0 &&
      errno != ENOENT)
    perror("mullion: os_sync_wake_by_address_all");
}

static obj_handle_t unix_NSArray_object(obj_handle_t array, uint64_t index) { return (obj_handle_t)[(NSArray *)array objectAtIndex:index]; }
static uint64_t unix_NSArray_count(obj_handle_t array) { return [(NSArray *)array count]; }
static uint64_t unix_MTLDevice_recommendedMaxWorkingSetSize(obj_handle_t device) { return [(id<MTLDevice>)device recommendedMaxWorkingSetSize]; }
static uint64_t unix_MTLDevice_currentAllocatedSize(obj_handle_t device) { return [(id<MTLDevice>)device currentAllocatedSize]; }
static obj_handle_t unix_MTLDevice_name(obj_handle_t device) { return (obj_handle_t)[(id<MTLDevice>)device name]; }
static obj_handle_t unix_NSAutoreleasePool_alloc_init(void) { return (obj_handle_t)[[NSAutoreleasePool alloc] init]; }
static void unix_MTLCommandBuffer_commit(obj_handle_t cmdbuf) { [(id<MTLCommandBuffer>)cmdbuf commit]; }
static void unix_MTLCommandBuffer_waitUntilCompleted(obj_handle_t cmdbuf) { [(id<MTLCommandBuffer>)cmdbuf waitUntilCompleted]; }
static enum WMTCommandBufferStatus unix_MTLCommandBuffer_status(obj_handle_t cmdbuf) { return (enum WMTCommandBufferStatus)[(id<MTLCommandBuffer>)cmdbuf status]; }
static uint64_t unix_MTLSharedEvent_signaledValue(obj_handle_t event) { return [(id<MTLSharedEvent>)event signaledValue]; }
static void unix_MTLCommandBuffer_encodeSignalEvent(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) { [(id<MTLCommandBuffer>)cmdbuf encodeSignalEvent:(id<MTLSharedEvent>)event value:value]; }
static uint64_t unix_MTLDevice_minimumLinearTextureAlignmentForPixelFormat(obj_handle_t device, enum WMTPixelFormat format) { return [(id<MTLDevice>)device minimumLinearTextureAlignmentForPixelFormat:to_metal_pixel_format(format)]; }
static uint64_t unix_NSString_lengthOfBytesUsingEncoding(obj_handle_t str, enum WMTStringEncoding encoding) { return (uint64_t)[(NSString *)str lengthOfBytesUsingEncoding:(NSStringEncoding)encoding]; }
static obj_handle_t unix_NSObject_description(obj_handle_t nserror) { return (obj_handle_t)[(NSObject *)nserror description]; }
static obj_handle_t unix_MTLCommandBuffer_blitCommandEncoder(obj_handle_t cmdbuf) { return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf blitCommandEncoder]; }
static void unix_MTLCommandEncoder_endEncoding(obj_handle_t encoder) { [(id<MTLCommandEncoder>)encoder endEncoding]; }
static enum WMTPixelFormat unix_MTLTexture_pixelFormat(obj_handle_t texture) { return (enum WMTPixelFormat)[(id<MTLTexture>)texture pixelFormat]; }
static uint64_t unix_MTLTexture_width(obj_handle_t texture) { return [(id<MTLTexture>)texture width]; }
static uint64_t unix_MTLTexture_height(obj_handle_t texture) { return [(id<MTLTexture>)texture height]; }
static uint64_t unix_MTLTexture_depth(obj_handle_t texture) { return [(id<MTLTexture>)texture depth]; }
static uint64_t unix_MTLTexture_arrayLength(obj_handle_t texture) { return [(id<MTLTexture>)texture arrayLength]; }
static uint64_t unix_MTLTexture_mipmapLevelCount(obj_handle_t texture) { return [(id<MTLTexture>)texture mipmapLevelCount]; }
static void unix_MTLBuffer_didModifyRange(obj_handle_t buffer, uint64_t start, uint64_t length) { [(id<MTLBuffer>)buffer didModifyRange:NSMakeRange(start, length)]; }
static void unix_MTLCommandBuffer_presentDrawable(obj_handle_t cmdbuf, obj_handle_t drawable) { [(id<MTLCommandBuffer>)cmdbuf presentDrawable:(id<MTLDrawable>)drawable]; }
static bool unix_MTLDevice_supportsFamily(obj_handle_t device, enum WMTGPUFamily gpu_family) { return [(id<MTLDevice>)device supportsFamily:(MTLGPUFamily)gpu_family]; }
static bool unix_MTLDevice_supportsBCTextureCompression(obj_handle_t device) { return [(id<MTLDevice>)device supportsBCTextureCompression]; }
static bool unix_MTLDevice_supportsTextureSampleCount(obj_handle_t device, uint8_t sample_count) { return [(id<MTLDevice>)device supportsTextureSampleCount:sample_count]; }
static bool unix_MTLDevice_hasUnifiedMemory(obj_handle_t device) { return [(id<MTLDevice>)device hasUnifiedMemory]; }
static obj_handle_t unix_MTLCaptureManager_sharedCaptureManager(void) { return (obj_handle_t)[MTLCaptureManager sharedCaptureManager]; }
static void unix_MTLCaptureManager_stopCapture(obj_handle_t mgr) { [(MTLCaptureManager *)mgr stopCapture]; }
static void unix_DeveloperHUDProperties_remove(obj_handle_t obj, obj_handle_t label) { ((void (*)(id, SEL, id))objc_msgSend)((id)obj, @selector(remove:), (id)label); }
static obj_handle_t unix_MetalDrawable_texture(obj_handle_t drawable) { return (obj_handle_t)[(id<CAMetalDrawable>)drawable texture]; }
static obj_handle_t unix_MetalLayer_nextDrawable(obj_handle_t layer) { return (obj_handle_t)[(CAMetalLayer *)layer nextDrawable]; }
static bool unix_MTLDevice_supportsFXSpatialScaler(obj_handle_t device) { return [MTLFXSpatialScalerDescriptor supportsDevice:(id<MTLDevice>)device]; }
static bool unix_MTLDevice_supportsFXTemporalScaler(obj_handle_t device) { return [MTLFXTemporalScalerDescriptor supportsDevice:(id<MTLDevice>)device]; }
static void unix_MTLCommandEncoder_setLabel(obj_handle_t encoder, obj_handle_t label) { [(id<MTLCommandEncoder>)encoder setLabel:(NSString *)label]; }
static void unix_MTLDevice_setShouldMaximizeConcurrentCompilation(obj_handle_t device, bool value) { [(id<MTLDevice>)device setShouldMaximizeConcurrentCompilation:(BOOL)value]; }
static obj_handle_t unix_MTLCommandBuffer_error(obj_handle_t cmdbuf) { return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf error]; }
static obj_handle_t unix_MTLCommandBuffer_logs(obj_handle_t cmdbuf) { return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf logs]; }
static uint32_t unix_WMTGetPrimaryDisplayId(void) { return CGMainDisplayID(); }
static void unix_MTLCommandBuffer_encodeWaitForEvent(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) { [(id<MTLCommandBuffer>)cmdbuf encodeWaitForEvent:(id<MTLSharedEvent>)event value:value]; }
static void unix_MTLSharedEvent_signalValue(obj_handle_t event, uint64_t value) { [(id<MTLSharedEvent>)event setSignaledValue:value]; }
static obj_handle_t unix_DispatchData_alloc_init(uint64_t native_ptr, uint64_t length) { return (obj_handle_t)dispatch_data_create((void *)native_ptr, length, NULL, NULL); }
static uint64_t unix_MTLDevice_registryID(obj_handle_t device) { return [(id<MTLDevice>)device registryID]; }
static uint64_t unix_MTLComputePipelineState_threadExecutionWidth(obj_handle_t pipeline) { return [(id<MTLComputePipelineState>)pipeline threadExecutionWidth]; }
static uint64_t unix_MTLDevice_sparseTileSizeInBytes(obj_handle_t device, enum WMTSparsePageSize page_size) { return [(id<MTLDevice>)device sparseTileSizeInBytesForSparsePageSize:(MTLSparsePageSize)page_size]; }
static obj_handle_t unix_MTLCommandBuffer_accelerationStructureCommandEncoder(obj_handle_t cmdbuf) { return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf accelerationStructureCommandEncoder]; }
static uint64_t unix_MTLComputePipelineState_maxTotalThreadsPerThreadgroup(obj_handle_t pipeline) { return [(id<MTLComputePipelineState>)pipeline maxTotalThreadsPerThreadgroup]; }
static bool unix_MTLDevice_supports32BitFloatFiltering(obj_handle_t device) { return [(id<MTLDevice>)device supports32BitFloatFiltering]; }
static uint64_t unix_MTLDevice_maxArgumentBufferSamplerCount(obj_handle_t device) { return [(id<MTLDevice>)device maxArgumentBufferSamplerCount]; }
static bool unix_MTLDevice_supports32BitMSAA(obj_handle_t device) { return [(id<MTLDevice>)device supports32BitMSAA]; }
static void unix_MTLCommandBuffer_pushDebugGroup(obj_handle_t cmdbuf, obj_handle_t name) { [(id<MTLCommandBuffer>)cmdbuf pushDebugGroup:(NSString *)name]; }
static void unix_MTLCommandBuffer_popDebugGroup(obj_handle_t cmdbuf) { [(id<MTLCommandBuffer>)cmdbuf popDebugGroup]; }
static uint64_t unix_MTLComputePipelineState_staticThreadgroupMemoryLength(obj_handle_t pipeline) { return [(id<MTLComputePipelineState>)pipeline staticThreadgroupMemoryLength]; }
static uint64_t unix_MTLDevice_maxThreadgroupMemoryLength(obj_handle_t device) { return [(id<MTLDevice>)device maxThreadgroupMemoryLength]; }
static uint64_t unix_MTLDevice_maxThreadsPerThreadgroup(obj_handle_t device) { return [(id<MTLDevice>)device maxThreadsPerThreadgroup].width; }
static uint64_t unix_MTLDevice_maxBufferLength(obj_handle_t device) { return [(id<MTLDevice>)device maxBufferLength]; }
static obj_handle_t unix_MTLDevice_newSharedBufferWithBytes(obj_handle_t device, const void *bytes, uint64_t length) { return (obj_handle_t)[(id<MTLDevice>)device newBufferWithBytes:bytes length:length options:MTLResourceStorageModeShared]; }
static uint64_t unix_MTLResource_allocatedSize(obj_handle_t resource) { return [(id<MTLResource>)resource allocatedSize]; }
static uint64_t unix_WMTDiagNow(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
static void unix_MTLCommandBuffer_useResidencySet(obj_handle_t cmdbuf, obj_handle_t set) { [(id<MTLCommandBuffer>)cmdbuf useResidencySet:(id<MTLResidencySet>)set]; }
static void unix_MTLCommandQueue_removeResidencySet(obj_handle_t queue, obj_handle_t set) { [(id<MTLCommandQueue>)queue removeResidencySet:(id<MTLResidencySet>)set]; }
static void unix_MTLCommandBuffer_commitAndSignal(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) {
  id<MTLCommandBuffer> commands = (id<MTLCommandBuffer>)cmdbuf;
  [commands encodeSignalEvent:(id<MTLSharedEvent>)event value:value];
  [commands commit];
}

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
  if (@available(macOS 26.0, *))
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

static obj_handle_t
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

static obj_handle_t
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

static obj_handle_t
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

static obj_handle_t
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

static obj_handle_t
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

static obj_handle_t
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
    for (unsigned i = 0; i < 31; i++) {
      if (info->immutable_buffers & (1 << i))
        descriptor.buffers[i].mutability = MTLMutabilityImmutable;
    }
    MTLPipelineOption options = look_up_in_archives(
        descriptor, info->binary_archives_for_lookup, info->num_binary_archives_for_lookup, info->fail_on_binary_archive_miss
    );
    id pipeline = [device newComputePipelineStateWithDescriptor:descriptor options:options reflection:nil error:&err];
    return finish_pipeline(pipeline, descriptor, info->keep_for_binary_archive, err, err_out);
  }
}

static obj_handle_t
unix_MTLCommandBuffer_computeCommandEncoder(obj_handle_t cmdbuf, bool concurrent) {
  return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf
      computeCommandEncoderWithDispatchType:concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial];
}

// a render pass's own sample positions (WMTRenderPassInfo). one sample lies at the center already, and Metal takes
// custom positions only for more, from the pixel's top left corner
static void
sample_positions(id descriptor, const struct WMTRenderPassInfo *info) {
  unsigned count = info->programmed_samples;
  if (count <= 1)
    return;
  MTLSamplePosition positions[count];
  for (unsigned i = 0; i < count; i++)
    positions[i] = MTLSamplePositionMake(
        0.5f + info->sample_positions[i].x / 16.0f, 0.5f + info->sample_positions[i].y / 16.0f
    );
  [descriptor setSamplePositions:positions count:count];
}

static inline struct WMTRenderAttachments
fill_render_pass(id descriptor, const struct WMTRenderPassInfo *info, struct WMTRenderAttachments old) {
  struct WMTRenderAttachments live = wmt_set_attachments(descriptor, info, old);
  [descriptor setDefaultRasterSampleCount:info->default_raster_sample_count];
  [descriptor setRenderTargetArrayLength:info->render_target_array_length];
  [descriptor setRenderTargetHeight:info->render_target_height];
  [descriptor setRenderTargetWidth:info->render_target_width];
  [descriptor setVisibilityResultBuffer:(id<MTLBuffer>)info->visibility_buffer];
  sample_positions(descriptor, info);
  if (info->tile_height && info->tile_width) {
    [descriptor setTileWidth:info->tile_width];
    [descriptor setTileHeight:info->tile_height];
  }
  return live;
}

// whether a render pass samples both ends of both its stages, vertex then fragment: four indices from its start. a
// pass sampled only at its end has a start of MTLCounterDontSample, which no count is taken from: as a number it is
// all ones, and index 2 would be four from it
static bool
SamplesVertexStage(const struct WMTSampleBufferAttachmentInfo *sample) {
  return sample->start_of_encoder_sample_index != MTLCounterDontSample &&
         sample->end_of_encoder_sample_index - sample->start_of_encoder_sample_index + 1 == WMTRenderTimestampSamples;
}

static obj_handle_t
renderCommandEncoder(
    obj_handle_t cmdbuf, const struct WMTRenderPassInfo *info, const struct WMTSampleBufferAttachmentInfo *sample
) {
  MTLRenderPassDescriptor *descriptor = [[MTLRenderPassDescriptor alloc] init];
  fill_render_pass(descriptor, info, (struct WMTRenderAttachments){0});
  // before macOS 26 a pass stores its counts, and a GPU that starts the pass over loses those before
  if (info->visibility_accumulate) {
    if (@available(macOS 26.0, *))
      descriptor.visibilityResultType = MTLVisibilityResultTypeAccumulate;
  }

  if (sample) {
    MTLRenderPassSampleBufferAttachmentDescriptor *samples = descriptor.sampleBufferAttachments[0];
    bool vertex = SamplesVertexStage(sample);
    samples.sampleBuffer = (id<MTLCounterSampleBuffer>)sample->sample_buffer;
    samples.startOfVertexSampleIndex = vertex ? sample->start_of_encoder_sample_index : MTLCounterDontSample;
    samples.endOfVertexSampleIndex = vertex ? sample->start_of_encoder_sample_index + 1 : MTLCounterDontSample;
    samples.startOfFragmentSampleIndex = vertex ? sample->start_of_encoder_sample_index + 2
                                               : sample->start_of_encoder_sample_index;
    samples.endOfFragmentSampleIndex = sample->end_of_encoder_sample_index;
  }
  obj_handle_t ret = (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf renderCommandEncoderWithDescriptor:descriptor];

  [descriptor release];
  return ret;
}

static obj_handle_t
unix_MTLCommandBuffer_renderCommandEncoder(obj_handle_t cmdbuf, struct WMTRenderPassInfo *info) {
  return renderCommandEncoder(cmdbuf, info, NULL);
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

static obj_handle_t
unix_MTLDevice_newRenderPipelineState(
    obj_handle_t device, const struct WMTRenderPipelineInfo *info, obj_handle_t *err_out
) {
  @autoreleasepool {
    MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];

  set_color_attachments(descriptor.colorAttachments, info->colors);

  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_fragment_buffers & (1 << i))
      descriptor.fragmentBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_vertex_buffers & (1 << i))
      descriptor.vertexBuffers[i].mutability = MTLMutabilityImmutable;
  }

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
  descriptor.tessellationPartitionMode = (MTLTessellationPartitionMode)info->tessellation_partition_mode;
  descriptor.tessellationFactorStepFunction = (MTLTessellationFactorStepFunction)info->tessellation_factor_step;
  descriptor.tessellationOutputWindingOrder = (MTLWinding)info->tessellation_output_winding_order;
  descriptor.maxTessellationFactor = info->max_tessellation_factor;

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
static id<MTL4Compiler>
API_AVAILABLE(macos(26.0)) device_compiler(id<MTLDevice> device) {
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

static obj_handle_t
unix_MTLDevice_newMeshRenderPipelineState(
    obj_handle_t device, const struct WMTMeshRenderPipelineInfo *info, obj_handle_t *err_out
) {
  @autoreleasepool {
    MTLMeshRenderPipelineDescriptor *descriptor = [[MTLMeshRenderPipelineDescriptor alloc] init];

  set_color_attachments(descriptor.colorAttachments, info->colors);

  for (unsigned i = 0; i < 31; i++) {
    if (info->immutable_fragment_buffers & (1 << i))
      descriptor.fragmentBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_mesh_buffers & (1 << i))
      descriptor.meshBuffers[i].mutability = MTLMutabilityImmutable;
    if (info->immutable_object_buffers & (1 << i))
      descriptor.objectBuffers[i].mutability = MTLMutabilityImmutable;
  }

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

static void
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

static void
unix_MTLCommandBuffer_presentDrawableAfterMinimumDuration(obj_handle_t cmdbuf, obj_handle_t drawable, double after) {
  [(id<MTLCommandBuffer>)cmdbuf presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:after];
}


/* whether a fragment function reads its inputs at each vertex of the triangle (MSL 4's vertex_value<T>, which
 * GetAttributeAtVertex is built on): one triangle whose vertices output 1, 3 and 5 is drawn, and the pixel's shader
 * returns what it reads. macOS 27.2 on an Apple M4 returns other values (1, 1, 0 as bits; tests/native/vertex_value),
 * and a device that does reports no barycentrics */
static bool
vertex_values_work(id<MTLDevice> device) {
  bool works = false;
  if (@available(macOS 26.0, *)) {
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
      id<MTLCommandQueue> queue = [[device newCommandQueue] autorelease];
      if (state && texture && queue) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        float pixel[4] = {0};
        [texture getBytes:pixel bytesPerRow:4 * 16 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
        works = commands.status == MTLCommandBufferStatusCompleted && pixel[0] == 1 && pixel[1] == 3 && pixel[2] == 5;
      }
    }
  }
  return works;
}

/* barycentrics, and the inputs at each vertex D3D12 has with them (BarycentricsSupported): the triangle is drawn the
 * first time a process asks, on the device it asks of (one GPU), and never again */
static bool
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
  if (@available(macOS 26.0, *)) {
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
        sampler_desc.reductionMode = i ? MTLSamplerReductionModeMaximum : MTLSamplerReductionModeMinimum;
        samplers[i] = [[device newSamplerStateWithDescriptor:sampler_desc] autorelease];
        [sampler_desc release];
      }
      id<MTLBuffer> out =
          [[device newBufferWithLength:2 * sizeof(float) options:MTLResourceStorageModeShared] autorelease];
      id<MTLCommandQueue> queue = [[device newCommandQueue] autorelease];
      if (pipeline && texture && samplers[0] && samplers[1] && out && queue) {
        id<MTLCommandBuffer> cmdbuf = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [cmdbuf computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:texture atIndex:0];
        [encoder setSamplerStates:samplers withRange:NSMakeRange(0, 2)];
        [encoder setBuffer:out offset:0 atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        [cmdbuf commit];
        [cmdbuf waitUntilCompleted];
        const float *read = out.contents;
        honoured = cmdbuf.status == MTLCommandBufferStatusCompleted && read[0] == 0.0f && read[1] == 1.0f;
      }
    }
  }
  return honoured;
}

static bool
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

static bool
unix_MTLCaptureManager_startCapture(obj_handle_t mgr, struct WMTCaptureInfo *info) {
  MTLCaptureDescriptor *desc = [[MTLCaptureDescriptor alloc] init];
  desc.destination = (MTLCaptureDestination)info->destination;
  desc.captureObject = (id)info->capture_object;
  NSString *path_str = [[NSString alloc] initWithCString:info->output_url.ptr encoding:NSUTF8StringEncoding];
  NSURL *url = [[NSURL alloc] initFileURLWithPath:path_str];
  desc.outputURL = url;
  NSError *error = nil;
  MTLCaptureManager *manager = (MTLCaptureManager *)mgr;
  // a capture that does not start says why in <trace>.error.txt (and on stderr): Metal starts none without
  // MTL_CAPTURE_ENABLED=1 in the process's environment, or where the trace already exists
  bool started = [manager startCaptureWithDescriptor:desc error:&error];
  if (!started) {
    NSString *why = [NSString stringWithFormat:@"Metal did not start the capture (trace documents supported: %d): %@\n",
                                               (int)[manager supportsDestination:desc.destination],
                                               error ? error.localizedDescription : @"no error given"];
    fprintf(stderr, "mullion: %s", why.UTF8String);
    [why writeToFile:[path_str stringByAppendingString:@".error.txt"] atomically:YES encoding:NSUTF8StringEncoding
               error:nil];
  }
  [url release];
  [path_str release];
  [desc release];
  return started;
}

#include <signal.h>

void
temp_handler(int signum) {
  fprintf(stderr, "received signal %d in temp_handler(), and it may cause problem!\n", signum);
}

static const int SIGNALS[] = {
    SIGHUP,
    SIGINT,
    SIGTERM,
    SIGUSR2,
    SIGILL,
    SIGTRAP,
    SIGABRT,
    SIGFPE,
    SIGBUS,
    SIGSEGV,
    SIGQUIT
#ifdef SIGSYS
    ,
    SIGSYS
#endif
#ifdef SIGXCPU
    ,
    SIGXCPU
#endif
#ifdef SIGXFSZ
    ,
    SIGXFSZ
#endif
#ifdef SIGEMT
    ,
    SIGEMT
#endif
    ,
    SIGUSR1
#ifdef SIGINFO
    ,
    SIGINFO
#endif
};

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

// The textures of a temporal scaler's warm-up frame, set on the scaler (both kinds have these properties). They stay
// the scaler's until its first frame names others. false without one of them
static bool
temporal_scaler_warm_inputs(id<MTLDevice> device, id object, const struct WMTFXTemporalScalerInfo *info,
                            id<MTLTexture> textures[5]) {
  id<MTLFXTemporalScaler> scaler = object;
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

// the scaler scales one frame of its own and the call waits for it
static void
temporal_scaler_warm(id<MTLDevice> device, id<MTLFXTemporalScaler> scaler, const struct WMTFXTemporalScalerInfo *info) {
  @autoreleasepool {
    id<MTLTexture> textures[5] = {nil, nil, nil, nil, nil};
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (queue && temporal_scaler_warm_inputs(device, scaler, info, textures)) {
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
temporal_scaler_offsets(id object, const struct WMTFXTemporalScalerProps *props) {
  if (@available(macOS 27.0, *)) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED < 270000
    id<WMTTemporalOffsets> scaler = object;
#else
    id<MTLFXTemporalScalerBase> scaler = object;
#endif
    if (![scaler respondsToSelector:@selector(setColorContentOffsetX:)])
      return;
    scaler.colorContentOffsetX = props->color_offset_x;
    scaler.colorContentOffsetY = props->color_offset_y;
    scaler.depthContentOffsetX = props->depth_offset_x;
    scaler.depthContentOffsetY = props->depth_offset_y;
    scaler.motionContentOffsetX = props->motion_offset_x;
    scaler.motionContentOffsetY = props->motion_offset_y;
    scaler.reactiveMaskContentOffsetX = props->reactive_offset_x;
    scaler.reactiveMaskContentOffsetY = props->reactive_offset_y;
  }
}

// As temporal_scaler_warm, for a Metal 4 scaler
static void
API_AVAILABLE(macos(26.0)) temporal_scaler_warm4(id<MTLDevice> device, id<MTL4FXTemporalScaler> scaler,
                                                 const struct WMTFXTemporalScalerInfo *info) {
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

static obj_handle_t
unix_MTLDevice_newSpatialScaler(obj_handle_t device_handle, const struct WMTFXSpatialScalerInfo *info, bool metal4) {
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
    if (!metal4)
      return (obj_handle_t)[desc newSpatialScalerWithDevice:device];
    if (@available(macOS 26.0, *)) {
      id<MTL4Compiler> compiler;
      if ([MTLFXSpatialScalerDescriptor supportsMetal4FX:device] && (compiler = device_compiler(device)))
        return (obj_handle_t)[desc newSpatialScalerWithDevice:device compiler:compiler];
    }
    return NULL_OBJECT_HANDLE;
  }
}

static obj_handle_t
unix_MTLDevice_newTemporalScaler(obj_handle_t device_handle, const struct WMTFXTemporalScalerInfo *info, bool metal4) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    const bool warm = info->warm_content_width && info->warm_content_height;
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
      if (metal4) {
        id<MTL4Compiler> compiler;
        id<MTL4FXTemporalScaler> scaler;
        if (![MTLFXTemporalScalerDescriptor supportsMetal4FX:device] || !(compiler = device_compiler(device)))
          return NULL_OBJECT_HANDLE;
        scaler = [desc newTemporalScalerWithDevice:device compiler:compiler];
        if (scaler && warm)
          temporal_scaler_warm4(device, scaler, info);
        return (obj_handle_t)scaler;
      }
    }
    if (metal4)
      return NULL_OBJECT_HANDLE;

    struct sigaction old_action[sizeof(SIGNALS) / sizeof(int)], new_action;
    if (@available(macOS 16, *)) {} else {
      new_action.sa_handler = temp_handler;
      sigemptyset(&new_action.sa_mask);
      new_action.sa_flags = 0;
      for (unsigned int i = 0; i < sizeof(SIGNALS) / sizeof(int); i++)
        sigaction(SIGNALS[i], &new_action, &old_action[i]);
    }

    id<MTLFXTemporalScaler> scaler = [desc newTemporalScalerWithDevice:device];
    if (scaler && warm)
      temporal_scaler_warm(device, scaler, info);

    if (@available(macOS 16, *)) {} else {
      for (unsigned int i = 0; i < sizeof(SIGNALS) / sizeof(int); i++)
        sigaction(SIGNALS[i], &old_action[i], NULL);
    }
    return (obj_handle_t)scaler;
  }
}

static obj_handle_t
unix_MTLDevice_newDenoisedScaler(obj_handle_t device_handle, const struct WMTFXDenoisedScalerInfo *info, bool metal4) {
  @autoreleasepool {
    if (@available(macOS 26.0, *)) {
      id<MTLDevice> device = (id<MTLDevice>)device_handle;
      MTLFXTemporalDenoisedScalerDescriptor *desc;
      id<MTL4Compiler> compiler = nil;

      if (metal4 ? ![MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:device]
                 : ![MTLFXTemporalDenoisedScalerDescriptor supportsDevice:device])
        return NULL_OBJECT_HANDLE;
      if (metal4 && !(compiler = device_compiler(device)))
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
      obj_handle_t ret = metal4 ? (obj_handle_t)[desc newTemporalDenoisedScalerWithDevice:device compiler:compiler]
                                : (obj_handle_t)[desc newTemporalDenoisedScalerWithDevice:device];
      [desc release];
      return ret;
    }
    return NULL_OBJECT_HANDLE;
  }
}

/* the interpolator keeps the last frame's color itself (requiresPrevColorTexture, macOS 27) */
static obj_handle_t
unix_MTLDevice_newFrameInterpolator(
    obj_handle_t device_handle, const struct WMTFXFrameInterpolatorInfo *info, bool metal4
) {
  @autoreleasepool {
    if (@available(macOS 27.0, *)) {
      id<MTLDevice> device = (id<MTLDevice>)device_handle;
      MTLFXFrameInterpolatorDescriptor *desc;
      id<MTL4Compiler> compiler = nil;

      if (metal4 ? ![MTLFXFrameInterpolatorDescriptor supportsMetal4FX:device]
                 : ![MTLFXFrameInterpolatorDescriptor supportsDevice:device])
        return NULL_OBJECT_HANDLE;
      if (metal4 && !(compiler = device_compiler(device)))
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
      obj_handle_t ret = metal4 ? (obj_handle_t)[desc newFrameInterpolatorWithDevice:device compiler:compiler]
                                : (obj_handle_t)[desc newFrameInterpolatorWithDevice:device];
      [desc release];
      return ret;
    }
    return NULL_OBJECT_HANDLE;
  }
}

static obj_handle_t
unix_NSString_string(const char *data, enum WMTStringEncoding encoding) {
  return (obj_handle_t)[NSString stringWithCString:data encoding:(NSStringEncoding)encoding];
}

static obj_handle_t
unix_NSString_alloc_init(const char *data, enum WMTStringEncoding encoding) {
  return (obj_handle_t)[[NSString alloc] initWithCString:data encoding:(NSStringEncoding)encoding];
}

static bool
developer_hud_uses_metric_service(void) {
  NSOperatingSystemVersion version = [NSProcessInfo processInfo].operatingSystemVersion;
  return version.majorVersion >= 27;
}

static obj_handle_t
unix_DeveloperHUDProperties_instance(void) {
  Class cls = objc_lookUpClass(
      developer_hud_uses_metric_service()
          ? "MTLHUDService"
          : "_CADeveloperHUDProperties"
  );
  return (obj_handle_t)((id(*)(id, SEL))objc_msgSend)((id)cls, @selector(instance));
}

static bool
unix_DeveloperHUDProperties_addLabel(obj_handle_t obj, obj_handle_t label, obj_handle_t after) {
  if (developer_hud_uses_metric_service()) {
    return ((bool (*)(id, SEL, id, id, id, id, uint32_t, uint32_t, uint32_t, uint64_t))objc_msgSend)(
        (id)obj,
        @selector(insertMetric:after:name:unit:nameColor:valueColor:visualType:options:),
        (id)label,
        (id)after,
        @"",
        @"",
        UINT32_MAX,
        UINT32_MAX,
        1u,
        0u
    );
  } else {
    return ((bool (*)(id, SEL, id, id))objc_msgSend)(
        (id)obj,
        @selector(addLabel:after:),
        (id)label,
        (id)after
    );
  }
}

static void
unix_DeveloperHUDProperties_updateLabel(obj_handle_t obj, obj_handle_t label, obj_handle_t value) {
  ((void (*)(id, SEL, id, id))objc_msgSend)((id)obj, @selector(updateLabel:value:), (id)label, (id)value);
}

static bool
unix_MTLDevice_supportsFXDenoisedScaler(obj_handle_t device_handle, bool metal4) {
  id<MTLDevice> device = (id<MTLDevice>)device_handle;
  // "MetalFX denoised upscaling", Apple9
  if (@available(macOS 26.0, *))
    return metal4 ? [MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:device]
                  : [MTLFXTemporalDenoisedScalerDescriptor supportsDevice:device];
  return false;
}

static void
unix_MTLDevice_temporalScalerSupport(obj_handle_t device_handle, struct WMTFXTemporalScalerSupport *support) {
  id<MTLDevice> device = (id<MTLDevice>)device_handle;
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

static void
unix_MetalLayer_setProps(obj_handle_t layer_handle, const struct WMTLayerProps *props) {
  CAMetalLayer *layer = (CAMetalLayer *)layer_handle;
  // a present sets them all each frame, and each setting waits for the main thread: only a change is set
  if (layer.device == (id<MTLDevice>)props->device && layer.opaque == props->opaque &&
      layer.framebufferOnly == props->framebuffer_only && layer.contentsScale == props->contents_scale &&
      layer.displaySyncEnabled == props->display_sync_enabled &&
      CGSizeEqualToSize(layer.drawableSize, CGSizeMake(props->drawable_width, props->drawable_height)) &&
      layer.pixelFormat == to_metal_pixel_format(props->pixel_format))
    return;
  execute_on_main(^{
    layer.device = (id<MTLDevice>)props->device;
    layer.opaque = props->opaque;
    layer.framebufferOnly = props->framebuffer_only;
    layer.contentsScale = props->contents_scale;
    layer.displaySyncEnabled = props->display_sync_enabled;
    layer.drawableSize = CGSizeMake(props->drawable_width, props->drawable_height);
    layer.pixelFormat = to_metal_pixel_format(props->pixel_format);
  });
}

static void
unix_MetalLayer_getProps(obj_handle_t layer_handle, struct WMTLayerProps *props) {
  CAMetalLayer *layer = (CAMetalLayer *)layer_handle;
  props->device = (obj_handle_t)layer.device;
  props->opaque = layer.opaque;
  props->framebuffer_only = layer.framebufferOnly;
  props->contents_scale = layer.contentsScale;
  props->display_sync_enabled = layer.displaySyncEnabled;
  props->drawable_height = layer.drawableSize.height;
  props->drawable_width = layer.drawableSize.width;
  props->pixel_format = layer.pixelFormat;
  props->bounds_width = layer.bounds.size.width;
  props->bounds_height = layer.bounds.size.height;
}

typedef struct macdrv_opaque_metal_device *macdrv_metal_device;
typedef struct macdrv_opaque_metal_view *macdrv_metal_view;
typedef struct macdrv_opaque_metal_layer *macdrv_metal_layer;
typedef struct macdrv_opaque_view *macdrv_view;
typedef struct macdrv_opaque_window *macdrv_window;
typedef struct macdrv_opaque_window_data *macdrv_window_data;
typedef struct opaque_window_surface *window_surface;
typedef struct opaque_HWND *HWND;
struct macdrv_win_data {
  HWND hwnd; /* hwnd that this private data belongs to */
  macdrv_window cocoa_window;
  macdrv_view cocoa_view;
  macdrv_view client_cocoa_view;
};

struct macdrv_functions_t {
  void (*macdrv_init_display_devices)(BOOL);
  struct macdrv_win_data *(*get_win_data)(HWND hwnd);
  void (*release_win_data)(struct macdrv_win_data *data);
  macdrv_window (*macdrv_get_cocoa_window)(HWND hwnd, BOOL require_on_screen);
  macdrv_metal_device (*macdrv_create_metal_device)(void);
  void (*macdrv_release_metal_device)(macdrv_metal_device d);
  macdrv_metal_view (*macdrv_view_create_metal_view)(macdrv_view v, macdrv_metal_device d);
  macdrv_metal_layer (*macdrv_view_get_metal_layer)(macdrv_metal_view v);
  void (*macdrv_view_release_metal_view)(macdrv_metal_view v);
  void (*on_main_thread)(dispatch_block_t b);
};

// a Metal layer over a window's client area, and the view that shows it once the main thread has made it. mouse
// events go to Wine's views under it
@interface MullionMetalView : NSView
@end

@implementation MullionMetalView
- (NSView *)hitTest:(NSPoint)point {
  return nil;
}
@end

@interface MullionMetalHost : NSObject {
@public
  CAMetalLayer *layer;
  NSView *view;
  macdrv_metal_view macdrv_metal;
  NSWindow *observed_window;
  _Atomic(CGDirectDisplayID) display_id;
  struct WMTOcclusionState occlusion;
  struct WMTWindowPlacement last_placement;
  bool has_placement;
}
@end

static void MullionUpdateOcclusion(MullionMetalHost *host, NSWindow *window);

@implementation MullionMetalHost
- (instancetype)init {
  if ((self = [super init])) {
    atomic_init(&display_id, 0);
    WMTOcclusionStateInit(&occlusion);
  }
  return self;
}

- (void)occlusionChanged:(NSNotification *)note {
  MullionUpdateOcclusion(self, note.object);
}

- (void)screenChanged:(NSNotification *)note {
  NSScreen *screen = observed_window.screen;
  atomic_store_explicit(&display_id, [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue], memory_order_relaxed);
}

- (void)observeWindow:(NSWindow *)window {
  if (observed_window == window)
    return;
  NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
  if (observed_window)
    [center removeObserver:self];
  observed_window = window;
  if (window) {
    [center addObserver:self selector:@selector(screenChanged:) name:NSWindowDidChangeScreenNotification object:window];
    [center addObserver:self selector:@selector(windowClosing:) name:NSWindowWillCloseNotification object:window];
    [center addObserver:self selector:@selector(occlusionChanged:)
                   name:NSWindowDidChangeOcclusionStateNotification object:window];
  }
  [self screenChanged:nil];
  // visible until macOS reports a change: a window not on screen yet reads as occluded, though it is shown at once
  WMTOcclusionStateSet(&occlusion, false);
}

- (void)windowClosing:(NSNotification *)note {
  [self observeWindow:nil];
}

// winemac.drv can move its view to a different window without moving either window between screens
- (void)followDriverView {
  NSView *nsview = (NSView *)macdrv_metal;
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!WMTOcclusionStateIsReleased(&self->occlusion))
      [self observeWindow:nsview.window];
  });
}

- (void)dealloc {
  WMTOcclusionStateDestroy(&occlusion);
  [super dealloc];
}
@end

static void
MullionApplyPlacement(MullionMetalHost *host, NSWindow *window, struct WMTWindowPlacement placement) {
  NSScreen *primary = NSScreen.screens.firstObject;
  if (!primary || primary.frame.size.width <= 0 || primary.frame.size.height <= 0)
    return;
  NSView *content = window.contentView;
  if (!content || content.bounds.size.width <= 0 || content.bounds.size.height <= 0)
    return;
  struct WMTPlacementRect rect = WMTComputeWindowPlacementRect(
      placement, primary.frame.size.width, primary.frame.size.height, content.bounds.size.width,
      content.bounds.size.height, content.isFlipped
  );
  NSRect area = NSMakeRect(rect.x, rect.y, rect.width, rect.height);
  if (!host->view) {
    host->view = [[MullionMetalView alloc] initWithFrame:area];
    host->view.layer = host->layer;
    host->view.wantsLayer = YES;
  }
  // a window given another parent takes its view along
  if (host->view.superview != content)
    [content addSubview:host->view positioned:NSWindowAbove relativeTo:nil];
  if (!NSEqualRects(host->view.frame, area))
    host->view.frame = area;
  host->last_placement = placement;
  host->has_placement = true;
}

static void
MullionUpdateOcclusion(MullionMetalHost *host, NSWindow *window) {
  if (WMTOcclusionStateIsReleased(&host->occlusion))
    return;
  bool is_occluded = window && !(window.occlusionState & NSWindowOcclusionStateVisible);
  WMTOcclusionStateSet(&host->occlusion, is_occluded);
  if (!is_occluded && !host->macdrv_metal && window && host->has_placement)
    MullionApplyPlacement(host, window, host->last_placement);
}

// puts a host's view over its window's client area, making it when it is not there yet. on the main thread
static void
MullionPlace(MullionMetalHost *host, struct WMTWindowPlacement placement) {
  if (WMTOcclusionStateIsReleased(&host->occlusion))
    return;
  for (NSWindow *window in [NSApp windows]) {
    // a 32-bit program's handle is the low half of Wine's
    if (![window respondsToSelector:@selector(hwnd)] ||
        (uint32_t)(uintptr_t)((void *(*)(id, SEL))objc_msgSend)(window, @selector(hwnd)) != (uint32_t)placement.top_level)
      continue;
    MullionApplyPlacement(host, window, placement);
    [host observeWindow:window];
    return;
  }
  NSLog(@"winemetal: no window to present %#llx in", placement.top_level);
}

static obj_handle_t
unix_CreateMetalViewFromHWND(
    intptr_t hwnd, const struct WMTWindowPlacement *placement_in, obj_handle_t device, obj_handle_t *layer
) {
  *layer = NULL_OBJECT_HANDLE;

  struct macdrv_win_data *(*pfn_get_win_data)(HWND hwnd) = NULL;
  void (*pfn_release_win_data)(struct macdrv_win_data *data) = NULL;
  macdrv_metal_view (*pfn_macdrv_view_create_metal_view)(macdrv_view v, macdrv_metal_device d) = NULL;
  macdrv_metal_layer (*pfn_macdrv_view_get_metal_layer)(macdrv_metal_view v) = NULL;

  struct macdrv_functions_t *macdrv_functions;
  if ((macdrv_functions = dlsym(RTLD_DEFAULT, "macdrv_functions"))) {
    pfn_get_win_data = macdrv_functions->get_win_data;
    pfn_release_win_data = macdrv_functions->release_win_data;
    pfn_macdrv_view_create_metal_view = macdrv_functions->macdrv_view_create_metal_view;
    pfn_macdrv_view_get_metal_layer = macdrv_functions->macdrv_view_get_metal_layer;
  } else {
    pfn_get_win_data = dlsym(RTLD_DEFAULT, "get_win_data");
    pfn_release_win_data = dlsym(RTLD_DEFAULT, "release_win_data");
    pfn_macdrv_view_create_metal_view = dlsym(RTLD_DEFAULT, "macdrv_view_create_metal_view");
    pfn_macdrv_view_get_metal_layer = dlsym(RTLD_DEFAULT, "macdrv_view_get_metal_layer");
  }

  obj_handle_t ret = NULL_OBJECT_HANDLE;
  if (pfn_get_win_data && pfn_release_win_data && pfn_macdrv_view_create_metal_view &&
      pfn_macdrv_view_get_metal_layer) {
    struct macdrv_win_data *win_data = pfn_get_win_data((HWND)hwnd);
    macdrv_metal_view view =
        pfn_macdrv_view_create_metal_view(win_data->client_cocoa_view, (macdrv_metal_device)device);
    if (view) {
      MullionMetalHost *host = [[MullionMetalHost alloc] init];
      host->macdrv_metal = view;
      ret = (obj_handle_t)host;
      *layer = (obj_handle_t)pfn_macdrv_view_get_metal_layer(view);
      [host followDriverView];
    }
    pfn_release_win_data(win_data);
  } else if (objc_getClass("WineWindow")) {
    // a Wine whose winemac.drv exports nothing (WineHQ's) still has its Cocoa window in the process. the layer is
    // made here and shown later, by the main thread, which this one must not wait for: it may be waiting on us
    MullionMetalHost *host = [[MullionMetalHost alloc] init];
    // a layer made outside a committed transaction never shows, and this thread has no run loop to commit one
    [CATransaction begin];
    host->layer = [[CAMetalLayer alloc] init];
    host->layer.device = (id<MTLDevice>)device;
    [CATransaction commit];
    [CATransaction flush];
    ret = (obj_handle_t)host;
    *layer = (obj_handle_t)host->layer;
    struct WMTWindowPlacement placement = *placement_in;
    dispatch_async(dispatch_get_main_queue(), ^{
      MullionPlace(host, placement);
    });
  }

  return ret;
}

// a host's view does not follow its window: whoever presents says where the window is now. winemac.drv's own views
// follow theirs
static bool
unix_MetalView_setPlacement(obj_handle_t view, const struct WMTWindowPlacement *placement_in) {
  MullionMetalHost *host = (MullionMetalHost *)view;
  // winemac.drv places its own views
  if (!([host isKindOfClass:[MullionMetalHost class]] && !host->macdrv_metal))
    return false;
  struct WMTWindowPlacement placement = *placement_in;
  // the release of the host waits in the same queue, behind this
  dispatch_async(dispatch_get_main_queue(), ^{
    MullionPlace(host, placement);
  });
  return true;
}

static bool
unix_MetalView_isOccluded(obj_handle_t view) {
  if (view && [(id)view isKindOfClass:[MullionMetalHost class]]) {
    MullionMetalHost *host = (MullionMetalHost *)view;
    return WMTOcclusionStateIsOccluded(&host->occlusion);
  }
  return false;
}

static bool
unix_MetalView_waitUntilVisible(obj_handle_t view, uint32_t timeout_ms) {
  if (!view || ![(id)view isKindOfClass:[MullionMetalHost class]])
    return true;
  MullionMetalHost *host = [(MullionMetalHost *)view retain];
  bool visible = WMTOcclusionStateWaitUntilVisible(&host->occlusion, timeout_ms);
  [host release];
  return visible;
}

static void
unix_ReleaseMetalView(obj_handle_t view) {
  void (*pfn_macdrv_view_release_metal_view)(macdrv_metal_view v) = NULL;

  struct macdrv_functions_t *macdrv_functions;
  if ((macdrv_functions = dlsym(RTLD_DEFAULT, "macdrv_functions"))) {
    pfn_macdrv_view_release_metal_view = macdrv_functions->macdrv_view_release_metal_view;
  } else {
    pfn_macdrv_view_release_metal_view = dlsym(RTLD_DEFAULT, "macdrv_view_release_metal_view");
  }

  if ([(id)view isKindOfClass:[MullionMetalHost class]]) {
    MullionMetalHost *host = (MullionMetalHost *)view;
    macdrv_metal_view mv = host->macdrv_metal;
    WMTOcclusionStateRelease(&host->occlusion);
    if (mv && pfn_macdrv_view_release_metal_view)
      pfn_macdrv_view_release_metal_view(mv);
    dispatch_async(dispatch_get_main_queue(), ^{
      [host observeWindow:nil];
      host->macdrv_metal = NULL;
      [host->view removeFromSuperview];
      [host->view release];
      [host->layer release];
      [host release];
    });
  }
}

static NTSTATUS
thunk_SM50Initialize(void *args) {
  struct sm50_initialize_params *params = args;

  params->ret =
      SM50Initialize(params->bytecode, params->bytecode_size, params->shader, params->reflection, params->error);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50Destroy(void *args) {
  struct sm50_destroy_params *params = args;

  SM50Destroy(params->shader);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50Compile(void *args) {
  struct sm50_compile_params *params = args;

  params->ret = SM50Compile(params->shader, params->args, params->func_name, params->bitcode, params->error);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50GetCompiledBitcode(void *args) {
  struct sm50_get_compiled_bitcode_params *params = args;

  SM50GetCompiledBitcode(params->bitcode, params->data_out);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50DestroyBitcode(void *args) {
  struct sm50_destroy_bitcode_params *params = args;

  SM50DestroyBitcode(params->bitcode);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50GetErrorMessage(void *args) {
  struct sm50_get_error_message_params *params = args;

  params->ret_size = SM50GetErrorMessage(params->error, params->buffer, params->buffer_size);

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50FreeError(void *args) {
  struct sm50_free_error_params *params = args;

  SM50FreeError(params->error);

  return STATUS_SUCCESS;
}

typedef int (*stage_pair_compiler)(
    sm50_shader_t, sm50_shader_t, struct SM50_SHADER_COMPILATION_ARGUMENT_DATA *, const char *, sm50_bitcode_t *,
    sm50_error_t *
);

static NTSTATUS
compile_pair(struct sm50_compile_pair_params *params, stage_pair_compiler compile) {
  params->ret =
      compile(params->first, params->second, params->args, params->func_name, params->bitcode, params->error);
  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileTessellationPipelineHull(void *args) {
  return compile_pair(args, SM50CompileTessellationPipelineHull);
}

static NTSTATUS
thunk_SM50CompileTessellationPipelineDomain(void *args) {
  return compile_pair(args, SM50CompileTessellationPipelineDomain);
}

static NTSTATUS
thunk_SM50CompileGeometryPipelineVertex(void *args) {
  return compile_pair(args, SM50CompileGeometryPipelineVertex);
}

static NTSTATUS
thunk_SM50CompileGeometryPipelineGeometry(void *args) {
  return compile_pair(args, SM50CompileGeometryPipelineGeometry);
}

static NTSTATUS
thunk_SM50GetArgumentsInfo(void *args) {
  struct sm50_get_arguments_info_params *params = args;
  SM50GetArgumentsInfo(params->shader, params->constant_buffers, params->arguments);
  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileRayDispatcher(void *args) {
  struct sm50_compile_ray_dispatcher_params *params = args;
  params->ret = SM50CompileRayDispatcher(
      params->dispatcher, params->shaders, params->shader_count, params->table, params->metal_version, params->bitcode,
      params->error
  );
  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50GetRayShader(void *args) {
  struct sm50_get_ray_shader_params *params = args;
  params->ret = SM50GetRayShader(params->shader, params->index, params->name, params->name_size, params->info);
  return STATUS_SUCCESS;
}

static inline void *
UInt32ToPtr(uint32_t v) {
  return (void *)(uint64_t)v;
}

#ifndef MULLION_NATIVE

static NTSTATUS
thunk32_SM50Initialize(void *args) {
  struct sm50_initialize_params32 *params = args;

  params->ret = SM50Initialize(
      UInt32ToPtr(params->bytecode), params->bytecode_size, UInt32ToPtr(params->shader),
      UInt32ToPtr(params->reflection), UInt32ToPtr(params->error)
  );

  return STATUS_SUCCESS;
}

struct SM50_SHADER_COMMON_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_SHADER_METAL_VERSION metal_version;
  enum SM50_SHADER_FLAG flags;
  uint32_t simd_width;
};

struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
};

struct SM50_SHADER_IA_INPUT_LAYOUT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  enum SM50_INDEX_BUFFER_FORMAT index_buffer_format;
  uint32_t slot_mask;
  uint32_t num_elements;
  uint32_t elements;
};

struct SM50_SHADER_PSO_PIXEL_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t sample_mask;
  bool dual_source_blending;
  bool disable_depth_output;
  /** MTLPixelFormat */
  uint32_t pixel_formats[8];
  bool pipeline_statistics;
  bool alpha_to_coverage;
  bool centered_samples;
  bool single_raster_sample;
  uint8_t paired_samples;
  uint32_t clip_distances;
  uint32_t cull_distances;
  bool cull_depth;
  struct SM50_SHADER_BLEND blend[8];
  bool depth_bounds;
  bool late_tests;
  bool conservative;
  bool coarse_shading;
  uint32_t shading_rate_varying;
  bool quad_lines;
  bool diamond_lines;
  bool depth_bias;
  bool conservative_hull;
  uint32_t forced_samples;
  bool programmable_samples;
  bool unorm24_depth;
};

struct SM50_SHADER_GS_PASS_THROUGH_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  union {
    struct MTL_GEOMETRY_SHADER_PASS_THROUGH Data;
    uint32_t DataEncoded;
  };
  bool RasterizationDisabled;
  bool ClipDistanceVaryings;
  bool CullDistanceVaryings;
};

struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  bool strip_topology;
  bool strip_cut;
  uint32_t strip_cut_index;
  uint32_t input_primitive;
  bool pass_through;
  bool pipeline_statistics;
  bool clip_distance_varyings;
  bool cull_distance_varyings;
  bool quad_lines;
  bool diamond_lines;
  bool depth_bias;
  bool barycentrics;
  bool conservative;
  uint32_t flat_inputs;
  uint32_t noperspective_inputs;
  bool mesh_only;
  bool conservative_hull;
  bool conservative_inner;
};

struct SM50_SHADER_STREAM_OUTPUT_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t num_elements;
  uint32_t elements;
  uint32_t strides[4];
  uint32_t rasterized_stream;
  bool counting;
  bool single_pass;
};

struct SM50_SHADER_PSO_TESSELLATOR_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t max_potential_tess_factor;
  uint32_t mesh_vertex_size;
  uint32_t max_mesh_threadgroups;
  sm50_shader_t geometry;
  bool conservative;
  uint32_t flat_inputs;
  uint32_t noperspective_inputs;
  bool barycentrics;
};

struct SM50_SHADER_ROOT_SIGNATURE_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t bytecode;
  uint32_t bytecode_length;
  uint64_t static_samplers;
};

struct SM50_SHADER_MESH_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t pixel_shader_bytecode;
  bool conservative;
  bool amplified;
  uint32_t triangles;
  uint32_t slices;
  uint32_t flat_inputs;
  uint32_t noperspective_inputs;
  bool barycentrics;
};

struct SM50_SHADER_RAY_SHADER_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t name;
};

struct SM50_SHADER_LIBRARIES_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t libraries;
  uint32_t count;
};

struct SM50_SHADER_ROOT_CONSTANTS_DATA32 {
  uint32_t next;
  enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type;
  uint32_t parameter;
  uint32_t count;
  uint32_t values;
};

// airconv's argument() reads the first node of each type. both signatures can be present in one call.
struct sm50_arguments32 {
  void *first;
  struct SM50_SHADER_COMMON_DATA common;
  struct SM50_SHADER_PSO_PIXEL_SHADER_DATA pixel;
  struct SM50_SHADER_IA_INPUT_LAYOUT_DATA layout;
  struct SM50_SHADER_GS_PASS_THROUGH_DATA pass_through;
  struct SM50_SHADER_PSO_GEOMETRY_SHADER_DATA geometry;
  struct SM50_SHADER_PSO_TESSELLATOR_DATA tessellator;
  struct SM50_SHADER_STREAM_OUTPUT_DATA stream_output;
  struct SM50_SHADER_MESH_SHADER_DATA mesh;
  struct SM50_SHADER_RAY_SHADER_DATA ray;
  struct SM50_SHADER_LIBRARIES_DATA libraries;
  struct SM50_SHADER_ROOT_CONSTANTS_DATA constants;
  struct SM50_SHADER_ROOT_SIGNATURE_DATA signature, signature2;
};

#define SM50_ARGUMENT32(name, slot)                                                                                    \
  const struct name##32 *src = (const void *)args32;                                                                   \
  struct name *data = (slot);                                                                                          \
  *tail = data;                                                                                                        \
  tail = &data->next

// arguments that carry guest pointers or an opaque 64-bit shader handle
static void **
sm50_compilation_argument32_convert(
    struct sm50_arguments32 *out, const struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32,
    enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type, void **tail
) {
  switch (type) {
  case SM50_SHADER_IA_INPUT_LAYOUT: {
    SM50_ARGUMENT32(SM50_SHADER_IA_INPUT_LAYOUT_DATA, &out->layout);
    data->type = type;
    data->slot_mask = src->slot_mask;
    data->index_buffer_format = src->index_buffer_format;
    data->num_elements = src->num_elements;
    data->elements = UInt32ToPtr(src->elements);
    if (data->num_elements && !data->elements)
      return NULL;
    break;
  }
  case SM50_SHADER_PSO_TESSELLATOR: {
    SM50_ARGUMENT32(SM50_SHADER_PSO_TESSELLATOR_DATA, &out->tessellator);
    data->type = type;
    data->max_potential_tess_factor = src->max_potential_tess_factor;
    data->mesh_vertex_size = src->mesh_vertex_size;
    data->max_mesh_threadgroups = src->max_mesh_threadgroups;
    data->geometry = src->geometry;
    data->conservative = src->conservative;
    data->flat_inputs = src->flat_inputs;
    data->noperspective_inputs = src->noperspective_inputs;
    data->barycentrics = src->barycentrics;
    break;
  }
  case SM50_SHADER_STREAM_OUTPUT: {
    SM50_ARGUMENT32(SM50_SHADER_STREAM_OUTPUT_DATA, &out->stream_output);
    data->type = type;
    data->num_elements = src->num_elements;
    data->elements = UInt32ToPtr(src->elements);
    if (data->num_elements && !data->elements)
      return NULL;
    memcpy(data->strides, src->strides, sizeof(data->strides));
    data->rasterized_stream = src->rasterized_stream;
    data->counting = src->counting;
    data->single_pass = src->single_pass;
    break;
  }
  case SM50_SHADER_MESH_SHADER: {
    SM50_ARGUMENT32(SM50_SHADER_MESH_SHADER_DATA, &out->mesh);
    data->type = type;
    data->pixel_shader_bytecode = UInt32ToPtr(src->pixel_shader_bytecode);
    data->conservative = src->conservative;
    data->amplified = src->amplified;
    data->triangles = src->triangles;
    data->slices = src->slices;
    data->flat_inputs = src->flat_inputs;
    data->noperspective_inputs = src->noperspective_inputs;
    data->barycentrics = src->barycentrics;
    break;
  }
  case SM50_SHADER_RAY_SHADER: {
    SM50_ARGUMENT32(SM50_SHADER_RAY_SHADER_DATA, &out->ray);
    data->type = type;
    data->name = UInt32ToPtr(src->name);
    break;
  }
  case SM50_SHADER_LIBRARIES: {
    SM50_ARGUMENT32(SM50_SHADER_LIBRARIES_DATA, &out->libraries);
    data->type = type;
    data->count = src->count;
    data->libraries = UInt32ToPtr(src->libraries);
    if (data->count && !data->libraries)
      return NULL;
    break;
  }
  case SM50_SHADER_ROOT_CONSTANTS: {
    SM50_ARGUMENT32(SM50_SHADER_ROOT_CONSTANTS_DATA, &out->constants);
    data->type = type;
    data->parameter = src->parameter;
    data->count = src->count;
    data->values = UInt32ToPtr(src->values);
    if (data->count && !data->values)
      return NULL;
    break;
  }
  case SM50_SHADER_ROOT_SIGNATURE:
  case SM50_SHADER_ROOT_SIGNATURE2: {
    SM50_ARGUMENT32(
        SM50_SHADER_ROOT_SIGNATURE_DATA, type == SM50_SHADER_ROOT_SIGNATURE ? &out->signature : &out->signature2
    );
    data->type = type;
    data->bytecode_length = src->bytecode_length;
    data->bytecode = UInt32ToPtr(src->bytecode);
    if (data->bytecode_length && !data->bytecode)
      return NULL;
    data->static_samplers = src->static_samplers;
    break;
  }
  default:
    return NULL;
  }
  return tail;
}

static bool
sm50_argument_chain32_convert(struct sm50_arguments32 *out, uint32_t address) {
  void **tail = &out->first;
  uint32_t seen = 0, checkpoint = 0;

  for (size_t position = 1; address; ++position) {
    // a cyclic guest chain returns to a power-of-two checkpoint without another traversal.
    if (address == checkpoint)
      return false;
    if (!(position & (position - 1)))
      checkpoint = address;

    const struct SM50_SHADER_COMPILATION_ARGUMENT_DATA32 *args32 = UInt32ToPtr(address);
    address = args32->next;
    enum SM50_SHADER_COMPILATION_ARGUMENT_TYPE type = args32->type;
    if (type == SM50_SHADER_ARGUMENT_TYPE_MAX)
      continue;
    if (type >= sizeof(seen) * CHAR_BIT)
      return false;
    uint32_t bit = 1u << type;
    if (seen & bit)
      continue;
    seen |= bit;
    switch (type) {
    case SM50_SHADER_COMMON: {
      SM50_ARGUMENT32(SM50_SHADER_COMMON_DATA, &out->common);
      data->type = type;
      data->metal_version = src->metal_version;
      data->flags = src->flags;
      data->simd_width = src->simd_width;
      break;
    }
    case SM50_SHADER_PSO_PIXEL_SHADER: {
      SM50_ARGUMENT32(SM50_SHADER_PSO_PIXEL_SHADER_DATA, &out->pixel);
      data->type = type;
      data->disable_depth_output = src->disable_depth_output;
      data->sample_mask = src->sample_mask;
      data->dual_source_blending = src->dual_source_blending;
      memcpy(data->pixel_formats, src->pixel_formats, sizeof(data->pixel_formats));
      data->pipeline_statistics = src->pipeline_statistics;
      data->alpha_to_coverage = src->alpha_to_coverage;
      data->centered_samples = src->centered_samples;
      data->single_raster_sample = src->single_raster_sample;
      data->paired_samples = src->paired_samples;
      data->clip_distances = src->clip_distances;
      data->cull_distances = src->cull_distances;
      data->cull_depth = src->cull_depth;
      memcpy(data->blend, src->blend, sizeof(data->blend));
      data->depth_bounds = src->depth_bounds;
      data->late_tests = src->late_tests;
      data->conservative = src->conservative;
      data->coarse_shading = src->coarse_shading;
      data->shading_rate_varying = src->shading_rate_varying;
      data->quad_lines = src->quad_lines;
      data->diamond_lines = src->diamond_lines;
      data->depth_bias = src->depth_bias;
      data->conservative_hull = src->conservative_hull;
      data->forced_samples = src->forced_samples;
      data->programmable_samples = src->programmable_samples;
      data->unorm24_depth = src->unorm24_depth;
      break;
    }
    case SM50_SHADER_GS_PASS_THROUGH: {
      SM50_ARGUMENT32(SM50_SHADER_GS_PASS_THROUGH_DATA, &out->pass_through);
      data->type = type;
      data->Data = src->Data;
      data->RasterizationDisabled = src->RasterizationDisabled;
      data->ClipDistanceVaryings = src->ClipDistanceVaryings;
      data->CullDistanceVaryings = src->CullDistanceVaryings;
      break;
    }
    case SM50_SHADER_PSO_GEOMETRY_SHADER: {
      SM50_ARGUMENT32(SM50_SHADER_PSO_GEOMETRY_SHADER_DATA, &out->geometry);
      data->type = type;
      data->strip_topology = src->strip_topology;
      data->strip_cut = src->strip_cut;
      data->strip_cut_index = src->strip_cut_index;
      data->input_primitive = src->input_primitive;
      data->pass_through = src->pass_through;
      data->pipeline_statistics = src->pipeline_statistics;
      data->clip_distance_varyings = src->clip_distance_varyings;
      data->cull_distance_varyings = src->cull_distance_varyings;
      data->quad_lines = src->quad_lines;
      data->diamond_lines = src->diamond_lines;
      data->depth_bias = src->depth_bias;
      data->barycentrics = src->barycentrics;
      data->conservative = src->conservative;
      data->flat_inputs = src->flat_inputs;
      data->noperspective_inputs = src->noperspective_inputs;
      data->mesh_only = src->mesh_only;
      data->conservative_hull = src->conservative_hull;
      data->conservative_inner = src->conservative_inner;
      break;
    }
    default:
      tail = sm50_compilation_argument32_convert(out, args32, type, tail);
      if (!tail)
        return false;
      break;
    }
  }
  *tail = NULL;
  return true;
}

#undef SM50_ARGUMENT32

static NTSTATUS
thunk32_SM50Compile(void *args) {
  struct sm50_compile_params32 *params = args;
  struct sm50_arguments32 converted;
  if (!sm50_argument_chain32_convert(&converted, params->args))
    return STATUS_UNSUCCESSFUL;

  params->ret = SM50Compile(
      params->shader, converted.first, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetCompiledBitcode(void *args) {
  struct sm50_get_compiled_bitcode_params32 *params = args;

  SM50GetCompiledBitcode(params->bitcode, UInt32ToPtr(params->data_out));

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetErrorMessage(void *args) {
  struct sm50_get_error_message_params32 *params = args;

  params->ret_size = SM50GetErrorMessage(params->error, UInt32ToPtr(params->buffer), params->buffer_size);

  return STATUS_SUCCESS;
}

static NTSTATUS
compile_pair32(struct sm50_compile_pair_params32 *params, stage_pair_compiler compile) {
  struct sm50_arguments32 converted;
  if (!sm50_argument_chain32_convert(&converted, params->args))
    return STATUS_UNSUCCESSFUL;
  params->ret = compile(
      params->first, params->second, converted.first, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );
  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileTessellationPipelineHull(void *args) {
  return compile_pair32(args, SM50CompileTessellationPipelineHull);
}

static NTSTATUS
thunk32_SM50CompileTessellationPipelineDomain(void *args) {
  return compile_pair32(args, SM50CompileTessellationPipelineDomain);
}

static NTSTATUS
thunk32_SM50CompileGeometryPipelineVertex(void *args) {
  return compile_pair32(args, SM50CompileGeometryPipelineVertex);
}

static NTSTATUS
thunk32_SM50CompileGeometryPipelineGeometry(void *args) {
  return compile_pair32(args, SM50CompileGeometryPipelineGeometry);
}

static NTSTATUS
thunk32_SM50CompileRayDispatcher(void *args) {
  struct sm50_compile_ray_dispatcher_params32 *params = args;
  params->ret = SM50CompileRayDispatcher(
      params->dispatcher, UInt32ToPtr(params->shaders), params->shader_count, params->table, params->metal_version,
      UInt32ToPtr(params->bitcode), UInt32ToPtr(params->error)
  );
  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetRayShader(void *args) {
  struct sm50_get_ray_shader_params32 *params = args;
  params->ret = SM50GetRayShader(
      params->shader, params->index, UInt32ToPtr(params->name), params->name_size, UInt32ToPtr(params->info)
  );
  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50GetArgumentsInfo(void *args) {
  struct sm50_get_arguments_info_params32 *params = args;

  SM50GetArgumentsInfo(params->shader, UInt32ToPtr(params->constant_buffers), UInt32ToPtr(params->arguments));

  return STATUS_SUCCESS;
}
#endif /* MULLION_NATIVE */

static uint64_t
unix_MTLLogContainer_enumerate(obj_handle_t logs, uint64_t start, uint64_t buffer_size, obj_handle_t *buffer_out) {
  uint64_t count = 0;
  uint64_t read = 0;
  id *buffer = (id *)buffer_out;
  for (id _ in (id<MTLLogContainer>)logs) {
    if (count >= start) {
      if (count < start + buffer_size) {
        buffer[count - start] = _;
        read++;
      } else {
        break;
      }
    }
    count++;
  }
  return read;
}

CFStringRef
GetColorSpaceName(enum WMTColorSpace colorspace) {
  switch (colorspace) {
  case WMTColorSpaceSRGB:
    return kCGColorSpaceSRGB;
  case WMTColorSpaceSRGBLinear:
  case WMTColorSpaceHDR_scRGB:
    return kCGColorSpaceExtendedLinearSRGB;
  case WMTColorSpaceBT2020:
    return kCGColorSpaceITUR_2020_sRGBGamma;
  case WMTColorSpaceHDR_PQ:
    return kCGColorSpaceITUR_2100_PQ;
  default:
    return nil;
  }
}

static bool
unix_CGColorSpace_checkColorSpaceSupported(enum WMTColorSpace colorspace) {
  static uint8_t supported_mask = 0;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    static const enum WMTColorSpace kAllColorSpaces[] = {
        WMTColorSpaceSRGB,
        WMTColorSpaceSRGBLinear,
        WMTColorSpaceBT2020,
        WMTColorSpaceHDR_PQ,
        WMTColorSpaceHDR_scRGB,
    };
    uint8_t mask = 0;
    for (size_t i = 0; i < sizeof(kAllColorSpaces) / sizeof(kAllColorSpaces[0]); i++) {
      CFStringRef name = GetColorSpaceName(kAllColorSpaces[i]);
      if (!name)
        continue;
      CGColorSpaceRef ref = CGColorSpaceCreateWithName(name);
      if (ref) {
        CGColorSpaceRelease(ref);
        mask |= (uint8_t)(1u << (uint64_t)kAllColorSpaces[i]);
      }
    }
    supported_mask = mask;
  });
  uint64_t cs = colorspace;
  return (cs < 8u) && ((supported_mask & (uint8_t)(1u << cs)) != 0);
}

static bool
unix_MetalLayer_setColorSpace(obj_handle_t layer_handle, enum WMTColorSpace colorspace) {
  CAMetalLayer *layer = (CAMetalLayer *)layer_handle;
  CFStringRef name = GetColorSpaceName(colorspace);
  if (!name)
    return false;
  CFStringRef current = layer.colorspace ? CGColorSpaceGetName(layer.colorspace) : NULL;
  if (current && CFEqual(current, name) && layer.wantsExtendedDynamicRangeContent == WMT_COLORSPACE_IS_HDR(colorspace))
    return true;
  CGColorSpaceRef ref = CGColorSpaceCreateWithName(name);
  if (!ref)
    return false;
  execute_on_main(^{
    layer.colorspace = ref;
    layer.wantsExtendedDynamicRangeContent = WMT_COLORSPACE_IS_HDR(colorspace);
    CGColorSpaceRelease(ref);
  });
  return true;
}

static struct WMTDisplayCache g_display_cache;
static dispatch_once_t g_display_cache_once;

static void
DisplayReconfigCallback(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *user_info) {
  (void)display;
  (void)user_info;
  if (!(flags & kCGDisplayBeginConfigurationFlag))
    WMTDisplayCacheInvalidate(&g_display_cache);
}

static void
DisplayProfileChangeCallback(
    CFNotificationCenterRef center, void *observer, CFNotificationName name, const void *object, CFDictionaryRef info
) {
  (void)center; (void)observer; (void)name; (void)object; (void)info;
  WMTDisplayCacheInvalidate(&g_display_cache);
}

static void
EnsureDisplayCacheInitialized(void) {
  dispatch_once(&g_display_cache_once, ^{
    WMTDisplayCacheInit(&g_display_cache);
    CGDisplayRegisterReconfigurationCallback(DisplayReconfigCallback, NULL);
    if (kColorSyncDisplayDeviceProfilesNotification) {
      CFNotificationCenterAddObserver(
          CFNotificationCenterGetDistributedCenter(), &g_display_cache, DisplayProfileChangeCallback,
          kColorSyncDisplayDeviceProfilesNotification, NULL, CFNotificationSuspensionBehaviorDeliverImmediately
      );
    }
  });
}

static uint32_t
unix_WMTGetSecondaryDisplayId(void) {
  EnsureDisplayCacheInitialized();

  uint32_t cached_id = kCGNullDirectDisplay;
  uint64_t observed_gen = 0;
  if (WMTDisplayCacheLookupSecondary(&g_display_cache, &cached_id, &observed_gen))
    return cached_id;

  CGDirectDisplayID result = kCGNullDirectDisplay;
  uint32_t count = 0;
  CGGetOnlineDisplayList(0, NULL, &count);

  if (count > 0) {
    CGDirectDisplayID main_display = CGMainDisplayID();
    CGDirectDisplayID displays[count];
    CGGetOnlineDisplayList(count, displays, &count);

    for (uint32_t i = 0; i < count; i++) {
      CGDirectDisplayID id = displays[i];
      if (id == main_display)
        continue;
      if (CGDisplayMirrorsDisplay(id) != kCGNullDirectDisplay)
        continue;
      result = id;
      break;
    }
  }

  WMTDisplayCacheStoreSecondary(&g_display_cache, observed_gen, result);
  return result;
}

// Wine numbers the online displays that mirror no other in their order, with the main one and the first exchanged
static uint32_t
unix_WMTGetDisplayId(uint32_t number) {
  CGDirectDisplayID displays[WMT_DISPLAY_CACHE_CAPACITY];
  uint32_t online = 0, count = 0, main_index = 0;
  CGGetOnlineDisplayList(WMT_DISPLAY_CACHE_CAPACITY, displays, &online);
  for (uint32_t i = 0; i < online; i++) {
    if (CGDisplayMirrorsDisplay(displays[i]) != kCGNullDirectDisplay)
      continue;
    if (CGDisplayIsMain(displays[i]))
      main_index = count;
    displays[count++] = displays[i];
  }
  const uint64_t index = (uint64_t)number - 1;
  return index >= count ? kCGNullDirectDisplay
                        : displays[index == 0 ? main_index : index == main_index ? 0 : index];
}

// the s15Fixed16 numbers of an ICC tag of the type `sig` ('XYZ ' or 'sf32')
static bool
GetProfileNumbers(ColorSyncProfileRef profile, CFStringRef tag, uint32_t sig, double *out, size_t count) {
  CFDataRef data = ColorSyncProfileCopyTag(profile, tag);
  if (!data)
    return false;
  // the type, 4 reserved bytes, the numbers
  uint32_t words[2 + 9];
  size_t size = (2 + count) * sizeof(uint32_t);
  bool found = CFDataGetLength(data) >= (CFIndex)size;
  if (found) {
    memcpy(words, CFDataGetBytePtr(data), size);
    found = __builtin_bswap32(words[0]) == sig;
    for (size_t i = 0; i < count; i++)
      out[i] = (int32_t)__builtin_bswap32(words[2 + i]) / 65536.0;
  }
  CFRelease(data);
  return found;
}

// the display's own chromaticities. a profile holds its colorants adapted to D50: by its 'chad' matrix, or without one
// from the white of its 'wtpt' tag, by the Bradford matrix (ICC.1, Annex E)
static bool
GetDisplayColorGamut(ColorSyncProfileRef profile, struct WMTDisplayCachedProperties *props_out) {
  static const simd_double3 d50 = {0.9642, 1.0, 0.8249};
  simd_double3 colors[4];
  const CFStringRef tags[] = {
      kColorSyncSigMediaWhitePointTag, kColorSyncSigRedColorantTag, kColorSyncSigGreenColorantTag,
      kColorSyncSigBlueColorantTag
  };
  float *const outs[] = {
      props_out->white_points, props_out->red_primaries, props_out->green_primaries, props_out->blue_primaries
  };
  double numbers[9];
  for (int i = 0; i < 4; i++) {
    if (!GetProfileNumbers(profile, tags[i], 'XYZ ', numbers, 3))
      return false;
    colors[i] = simd_make_double3(numbers[0], numbers[1], numbers[2]);
  }
  simd_double3x3 from_d50;
  if (GetProfileNumbers(profile, CFSTR("chad"), 'sf32', numbers, 9)) {
    from_d50 = simd_inverse(simd_matrix_from_rows(
        simd_make_double3(numbers[0], numbers[1], numbers[2]), simd_make_double3(numbers[3], numbers[4], numbers[5]),
        simd_make_double3(numbers[6], numbers[7], numbers[8])
    ));
  } else {
    const simd_double3x3 bradford = simd_matrix_from_rows(
        simd_make_double3(0.8951, 0.2664, -0.1614), simd_make_double3(-0.7502, 1.7135, 0.0367),
        simd_make_double3(0.0389, -0.0685, 1.0296)
    );
    simd_double3 scale = simd_mul(bradford, colors[0]) / simd_mul(bradford, d50);
    from_d50 = simd_mul(simd_inverse(bradford), simd_mul(simd_diagonal_matrix(scale), bradford));
  }
  colors[0] = d50;
  for (int i = 0; i < 4; i++) {
    simd_double3 native = simd_mul(from_d50, colors[i]);
    outs[i][0] = native.x / simd_reduce_add(native);
    outs[i][1] = native.y / simd_reduce_add(native);
  }
  return true;
}

NSScreen *
GetNSScreenForDisplayID(CGDirectDisplayID display_id) {
  for (NSScreen *screen in [NSScreen screens]) {
    CGDirectDisplayID id = [[[screen deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue];
    if (id == display_id) {
      return screen;
    }
  }
  return nil;
}

// a display's mode and color properties, from the cache, or read and cached where it has none for the display's
// current configuration
static struct WMTDisplayCachedProperties
GetDisplayProperties(CGDirectDisplayID display_id) {
  EnsureDisplayCacheInitialized();
  struct WMTDisplayCachedProperties props = {0};
  uint64_t observed_gen = 0;
  if (!WMTDisplayCacheLookup(&g_display_cache, display_id, &props, &observed_gen)) {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id);
    props.refresh_rate = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
    CGDisplayModeRelease(mode);
    ColorSyncProfileRef profile = ColorSyncProfileCreateWithDisplayID(display_id);
    if (!profile || !GetDisplayColorGamut(profile, &props)) {
      ColorSyncProfileRef fallback = ColorSyncProfileCreateWithName(kColorSyncGenericRGBProfile);
      if (fallback) {
        GetDisplayColorGamut(fallback, &props);
        CFRelease(fallback);
      }
    }
    if (profile)
      CFRelease(profile);
    WMTDisplayCacheStore(&g_display_cache, display_id, observed_gen, &props);
  }
  return props;
}

static void
unix_WMTGetDisplayDescription(uint32_t display_id, struct WMTDisplayDescription *desc_out) {
  struct WMTDisplayCachedProperties props = GetDisplayProperties(display_id);

  memcpy(desc_out->red_primaries, props.red_primaries, sizeof(props.red_primaries));
  memcpy(desc_out->green_primaries, props.green_primaries, sizeof(props.green_primaries));
  memcpy(desc_out->blue_primaries, props.blue_primaries, sizeof(props.blue_primaries));
  memcpy(desc_out->white_points, props.white_points, sizeof(props.white_points));
  desc_out->refresh_rate = props.refresh_rate;

  @autoreleasepool {
    NSScreen *screen = GetNSScreenForDisplayID(display_id);
    if (screen) {
      desc_out->maximum_edr_color_component_value = [screen maximumExtendedDynamicRangeColorComponentValue];
      desc_out->maximum_reference_edr_color_component_value =
          [screen maximumReferenceExtendedDynamicRangeColorComponentValue];
      desc_out->maximum_potential_edr_color_component_value =
          [screen maximumPotentialExtendedDynamicRangeColorComponentValue];
    } else {
      desc_out->maximum_edr_color_component_value = 1.0;
      desc_out->maximum_reference_edr_color_component_value = 0.0;
      desc_out->maximum_potential_edr_color_component_value = 1.0;
    }
  }
}

static uint64_t
unix_WMTGetDisplayGeneration(void) {
  EnsureDisplayCacheInitialized();
  return WMTDisplayCacheGeneration(&g_display_cache);
}

static void
unix_WMTGetScreenTiming(obj_handle_t view, struct WMTScreenTiming *timing) {
  CGDirectDisplayID display_id = timing->display_id;
  memset(timing, 0, sizeof(*timing));

  // an application thread presents, and it has no autorelease pool
  @autoreleasepool {
    if (view && [(id)view isKindOfClass:[MullionMetalHost class]]) {
      MullionMetalHost *host = (MullionMetalHost *)view;
      if (host->macdrv_metal)
        [host followDriverView];
      // the window and its view belong to the main thread
      display_id = atomic_load_explicit(&host->display_id, memory_order_relaxed);
    }
    if (!display_id)
      return;

    NSScreen *screen = GetNSScreenForDisplayID(display_id);
    if (!view && display_id != CGMainDisplayID() && (!screen || NSScreen.screens.count != 2))
      return;
    timing->display_id = display_id;
    timing->mode_refresh_rate = GetDisplayProperties(display_id).refresh_rate;
    if (screen) {
      timing->minimum_refresh_interval = screen.minimumRefreshInterval;
      timing->maximum_refresh_interval = screen.maximumRefreshInterval;
      timing->update_granularity = screen.displayUpdateGranularity;
      timing->last_update = screen.lastDisplayUpdateTimestamp;
    }
    timing->now = CACurrentMediaTime();
  }
}

struct DisplaySetting {
  uint64_t version;
  enum WMTColorSpace colorspace;
  struct WMTHDRMetadata hdr_metadata;
};

struct DisplaySetting g_display_settings[2] = {{0, 0, {}}, {0, 0, {}}};

static obj_handle_t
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

static bool
unix_WMTQueryDisplaySetting(uint32_t display_id, enum WMTColorSpace *colorspace, struct WMTHDRMetadata *value) {
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (setting->version) {
    *value = setting->hdr_metadata;
    *colorspace = setting->colorspace;
    return true;
  }
  return false;
}

static void
unix_WMTUpdateDisplaySetting(uint32_t display_id, enum WMTColorSpace colorspace, const struct WMTHDRMetadata *value) {
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (value) {
    setting->hdr_metadata = *value;
    setting->colorspace = colorspace;
    setting->version++;
  } else {
    setting->version = 0;
  }
}

static void
unix_WMTQueryDisplaySettingForLayer(
    obj_handle_t layer_handle, uint64_t *version, enum WMTColorSpace *colorspace,
    struct WMTHDRMetadata *hdr_metadata_out, struct WMTEDRValue *edr_value
) {
  CAMetalLayer *layer = (CAMetalLayer *)layer_handle;

  *version = 0;
  *colorspace = WMTColorSpaceSRGB;
  edr_value->maximum_edr_color_component_value = 1.0;
  edr_value->maximum_potential_edr_color_component_value = 1.0;

  // an application thread presents, and it has no autorelease pool
  @autoreleasepool {
    if (![layer.delegate isKindOfClass:NSView.class])
      return;

    NSView *view = (NSView *)layer.delegate;
    if (!view.window)
      return;

    if (!view.window.screen)
      return;

    NSScreen *screen = view.window.screen;
    // which screen it is matters only once a setting is stored for one, and deviceDescription costs 12 us to ask
    if (g_display_settings[0].version || g_display_settings[1].version) {
      CGDirectDisplayID id = [[[screen deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue];
      struct DisplaySetting *setting = &g_display_settings[id == CGMainDisplayID()];
      *hdr_metadata_out = setting->hdr_metadata;
      *version = setting->version;
      *colorspace = setting->colorspace;
    }
    edr_value->maximum_edr_color_component_value =
        layer.wantsExtendedDynamicRangeContent ? screen.maximumExtendedDynamicRangeColorComponentValue : 1.0;
    edr_value->maximum_potential_edr_color_component_value =
        screen.maximumPotentialExtendedDynamicRangeColorComponentValue;
  }
}

#ifndef MULLION_NATIVE

typedef struct {
  _Atomic(CFRunLoopRef) runloop_ref;
  MTLSharedEventListener *shared_listener;
  pthread_mutex_t mutex;
  bool stopped;
  // the listener's thread and each notification Metal holds: the last of them frees the listener
  _Atomic(uint32_t) references;
  // the handles of their own that notifications set, until they have set them: the listener's thread closes those
  // left when it stops, as no notification sets an event after that. under `mutex`
  void **referenced;
  uint32_t referenced_count, referenced_capacity;
} *shared_event_listener_t;

static void
shared_event_listener_release(shared_event_listener_t q) {
  if (atomic_fetch_sub_explicit(&q->references, 1, memory_order_acq_rel) != 1)
    return;
  [q->shared_listener release];
  pthread_mutex_destroy(&q->mutex);
  free(q);
}

// a notification's hold on its listener. Metal releases it with the notification's block, once the event has run the
// block or goes away without having reached its value, which can be long after the listener was destroyed: the
// devices a shared event was shared with signal it as before
@interface WMTListenerHold : NSObject {
@public
  shared_event_listener_t listener;
}
@end

@implementation WMTListenerHold
- (void)dealloc {
  shared_event_listener_release(listener);
  [super dealloc];
}
@end

extern NTSTATUS NtSetEvent(void *handle, void *prev_state);
extern NTSTATUS NtDuplicateObject(
    void *source_process, void *source, void *dest_process, void **dest, uint32_t access, uint32_t attributes,
    uint32_t options
);
extern NTSTATUS NtClose(void *handle);

// a handle of a notification's own joins the listener's; false when there is no room for it
static bool
shared_event_listener_keep(shared_event_listener_t q, void *handle) {
  pthread_mutex_lock(&q->mutex);
  if (q->referenced_count == q->referenced_capacity) {
    uint32_t capacity = q->referenced_capacity ? 2 * q->referenced_capacity : 16;
    void **referenced = realloc(q->referenced, capacity * sizeof(*referenced));
    if (!referenced) {
      pthread_mutex_unlock(&q->mutex);
      return false;
    }
    q->referenced = referenced;
    q->referenced_capacity = capacity;
  }
  q->referenced[q->referenced_count++] = handle;
  pthread_mutex_unlock(&q->mutex);
  return true;
}

// the notification that sets a handle of its own takes it back from the listener; false when the listener has closed
// it
static bool
shared_event_listener_take(shared_event_listener_t q, void *handle) {
  bool kept = false;
  pthread_mutex_lock(&q->mutex);
  for (uint32_t i = 0; i < q->referenced_count; i++)
    if (q->referenced[i] == handle) {
      q->referenced[i] = q->referenced[--q->referenced_count];
      kept = true;
      break;
    }
  pthread_mutex_unlock(&q->mutex);
  return kept;
}

static void
unix_MTLSharedEvent_setWin32EventAtValue(
    obj_handle_t event, obj_handle_t shared_event_listener, void *nt_event_handle, uint64_t at_value, bool reference
) {
  shared_event_listener_t q = (shared_event_listener_t)shared_event_listener;
  // a caller's handle may be closed, and its value given to another object, before the event has the value: the
  // notification sets the event object through a handle of its own (DUPLICATE_SAME_ACCESS, in this process), which
  // it closes once it has. both run on Wine threads: this one and the listener's runloop. a notification Metal drops,
  // as it does when the event goes, or that comes after the listener stopped, leaves its handle to the listener's
  // thread. a handle that names no object has nothing to set
  void *process = (void *)~(uintptr_t)0;
  if (reference && NtDuplicateObject(process, nt_event_handle, process, &nt_event_handle, 0, 0, 2))
    return;
  if (reference && !shared_event_listener_keep(q, nt_event_handle)) {
    NtClose(nt_event_handle);
    return;
  }
  WMTListenerHold *hold = [[WMTListenerHold alloc] init];
  atomic_fetch_add_explicit(&q->references, 1, memory_order_relaxed);
  hold->listener = q;
  [(id<MTLSharedEvent>)event
      notifyListener:q->shared_listener
             atValue:at_value
               block:^(id<MTLSharedEvent> _e, uint64_t _v) {
                 shared_event_listener_t q = hold->listener;
                 // the runloop is set once its thread has started, and lives until the listener is stopped: a
                 // stopped listener sets nothing more
                 for (;;) {
                   pthread_mutex_lock(&q->mutex);
                   CFRunLoopRef runloop = atomic_load_explicit(&q->runloop_ref, memory_order_acquire);
                   bool stopped = q->stopped;
                   if (runloop && !stopped) {
                     CFRunLoopPerformBlock(runloop, kCFRunLoopCommonModes, ^{
                       if (reference && !shared_event_listener_take(q, nt_event_handle))
                         return;
                       NtSetEvent(nt_event_handle, NULL);
                       if (reference)
                         NtClose(nt_event_handle);
                     });
                     CFRunLoopWakeUp(runloop);
                   }
                   pthread_mutex_unlock(&q->mutex);
                   if (runloop || stopped)
                     break;
                   __asm__ __volatile__("yield");
                 }
               }];
  [hold release];
}

static void
unix_SharedEventListener_start(obj_handle_t shared_event_listener) {
  shared_event_listener_t q = (shared_event_listener_t)shared_event_listener;
  if (q) {
    CFRunLoopRef runloop = CFRunLoopGetCurrent();
    /* Add a dummy source so the runloop stays running */
    CFRunLoopSourceContext source_context = {0};
    CFRunLoopSourceRef source = CFRunLoopSourceCreate(NULL, 0, &source_context);
    CFRunLoopAddSource(runloop, source, kCFRunLoopCommonModes);
    pthread_mutex_lock(&q->mutex);
    atomic_store_explicit(&q->runloop_ref, runloop, memory_order_release);
    bool stopped = q->stopped;
    pthread_mutex_unlock(&q->mutex);
    if (!stopped)
      CFRunLoopRun();
    pthread_mutex_lock(&q->mutex);
    for (uint32_t i = 0; i < q->referenced_count; i++)
      NtClose(q->referenced[i]);
    free(q->referenced);
    q->referenced = NULL;
    q->referenced_count = q->referenced_capacity = 0;
    pthread_mutex_unlock(&q->mutex);
    CFRunLoopRemoveSource(runloop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    shared_event_listener_release(q);
  }
}

static obj_handle_t
unix_SharedEventListener_create(void) {
  shared_event_listener_t q = malloc(sizeof(*q));
  if (q) {
    q->runloop_ref = NULL;
    q->shared_listener = [[MTLSharedEventListener alloc] init];
    q->mutex = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    q->stopped = false;
    q->references = 1;
    q->referenced = NULL;
    q->referenced_count = q->referenced_capacity = 0;
  }
  return (obj_handle_t)q;
}

static void
unix_SharedEventListener_destroy(obj_handle_t shared_event_listener) {
  shared_event_listener_t q = (shared_event_listener_t)shared_event_listener;
  if (q) {
    pthread_mutex_lock(&q->mutex);
    q->stopped = true;
    CFRunLoopRef runloop = atomic_load_explicit(&q->runloop_ref, memory_order_acquire);
    if (runloop) {
      CFRunLoopPerformBlock(runloop, kCFRunLoopCommonModes, ^{
        CFRunLoopStop(runloop);
      });
      CFRunLoopWakeUp(runloop);
    }
    pthread_mutex_unlock(&q->mutex);
  }
}

#else
static void
unix_MTLSharedEvent_setWin32EventAtValue(
    obj_handle_t event, obj_handle_t shared_event_listener, void *nt_event_handle, uint64_t at_value, bool reference
) {}

static void
unix_SharedEventListener_start(obj_handle_t shared_event_listener) {}

static obj_handle_t
unix_SharedEventListener_create(void) {
  return NULL_OBJECT_HANDLE;
}

static void
unix_SharedEventListener_destroy(obj_handle_t shared_event_listener) {}

#endif

static obj_handle_t
unix_MTLDevice_newFence(obj_handle_t device) {
  @autoreleasepool {
    return (obj_handle_t)[(id<MTLDevice>)device newFence];
  }
}

static obj_handle_t
unix_MTLDevice_newEvent(obj_handle_t device) {
  @autoreleasepool {
    return (obj_handle_t)[(id<MTLDevice>)device newEvent];
  }
}

static void
unix_MTLBuffer_updateContents(
    obj_handle_t buffer, uint64_t offset, struct WMTConstMemoryPointer data, uint64_t length
) {
  memcpy((void *)((char *)[(id<MTLBuffer>)buffer contents] + offset), data.ptr, length);
  if ([(id<MTLBuffer>)buffer storageMode] == MTLStorageModeManaged)
    [(id<MTLBuffer>)buffer didModifyRange:NSMakeRange(offset, length)];
}

static bool
get_vm_statistics(vm_statistics64_data_t *stats) {
  mach_port_t host = mach_host_self();
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  kern_return_t result = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)stats, &count);
  mach_port_deallocate(mach_task_self(), host);
  return result == KERN_SUCCESS;
}

static void
unix_WMTGetMemoryState(uint64_t *pressure, uint64_t *available) {
  int level = 1;
  size_t size = sizeof(level);
  if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &size, NULL, 0))
    level = 1;
  if (pressure)
    *pressure = level;
  vm_statistics64_data_t stats;
  if (available) {
    *available = 0;
    if (get_vm_statistics(&stats))
      // vm_statistics64 already includes speculative pages in free_count
      *available =
          ((uint64_t)stats.free_count + stats.inactive_count + stats.purgeable_count) * vm_kernel_page_size;
  }
}

static bool
unix_WMTSetThreadQoS(uint32_t level) {
  static const qos_class_t classes[] = {QOS_CLASS_BACKGROUND, QOS_CLASS_UTILITY, QOS_CLASS_USER_INITIATED,
                                        QOS_CLASS_USER_INTERACTIVE};
  return level < 4 && pthread_set_qos_class_self_np(classes[level], 0) == 0;
}

static void
unix_WMTGetOSVersion(uint64_t *major, uint64_t *minor, uint64_t *patch) {
  static NSOperatingSystemVersion version;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    version = [NSProcessInfo processInfo].operatingSystemVersion;
  });
  if (major)
    *major = version.majorVersion;
  if (minor)
    *minor = version.minorVersion;
  if (patch)
    *patch = version.patchVersion;
}

// cache.c: a path under the user's cache directory unless it is absolute, its directory made
NSString *resolve_cache_dir(NSString *path, bool path_is_file);

static obj_handle_t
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
static NTSTATUS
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

static bool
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

@interface MTLSharedTextureHandle ()

- (MTLSharedTextureHandle *)initWithMachPort:(mach_port_t)port;
- (mach_port_t)createMachPort;

@end

static obj_handle_t
unix_MTLDevice_newSharedTexture(obj_handle_t device_handle, struct WMTTextureInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    id<MTLTexture> ret;
    if (info->mach_port) {
      MTLSharedTextureHandle *handle = [[MTLSharedTextureHandle alloc] initWithMachPort:info->mach_port];
      ret = [device newSharedTextureWithHandle:handle];
      extract_texture_descriptor(ret, info);
      info->gpu_resource_id = [ret gpuResourceID]._impl;
      [handle release];
    } else {
      MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
      fill_texture_descriptor(desc, info);
      ret = [device newSharedTextureWithDescriptor:desc];
      MTLSharedTextureHandle *handle = [ret newSharedTextureHandle];
      info->gpu_resource_id = [ret gpuResourceID]._impl;
      info->mach_port = [handle createMachPort]; // implicitly add ref to underlying IOSurface
      [handle release];
      [desc release];
    }
    return (obj_handle_t)ret;
  }
}

/* Private API to register a mach port with the bootstrap server */
extern kern_return_t bootstrap_register2(mach_port_t bp, name_t service_name, mach_port_t sp, int flags);

/* A shared object's name. launchd keeps a name until the receive right of the port registered under it dies, and a
 * process cannot remove its own name (bootstrap_register2 of MACH_PORT_NULL fails), so the object's port is not
 * registered: its receive right lives in the GPU driver and never dies. The name holds a receive right of this
 * process's own instead, which answers each request sent to it with a copy of the object's port, and is destroyed
 * when the last object of this process made from that port goes; launchd then drops the name. An open after that, or
 * after this process exits, fails, where Windows keeps the object while any NT handle to it is open. */
struct shared_name {
  struct shared_name *next;
  char name[128];
  mach_port_t receive; /* registered under the name */
  mach_port_t port;    /* a send right to the object's port, handed out */
  uint32_t objects;    /* objects of this process that keep the name, under shared_names_lock */
  dispatch_source_t source;
};

/* the request an opener sends to the name's port, a bare header, and the answer it gets on its reply port */
enum { shared_name_request = 0x4d4c534e, shared_name_reply_id = shared_name_request + 100 };
struct shared_name_reply {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t port;
};

static pthread_mutex_t shared_names_lock = PTHREAD_MUTEX_INITIALIZER;
static struct shared_name *shared_names;

static struct shared_name *
shared_name_find(const char *name) {
  for (struct shared_name *entry = shared_names; entry; entry = entry->next)
    if (!strcmp(entry->name, name))
      return entry;
  return NULL;
}

static void
shared_name_release(struct shared_name *entry) {
  pthread_mutex_lock(&shared_names_lock);
  bool last = !--entry->objects;
  if (last)
    for (struct shared_name **link = &shared_names; *link; link = &(*link)->next)
      if (*link == entry) {
        *link = entry->next;
        break;
      }
  pthread_mutex_unlock(&shared_names_lock);
  if (!last)
    return;
  /* the cancel handler runs after the last request handler, destroys the receive right and frees entry, which it can
   * do before dispatch_source_cancel returns */
  dispatch_source_t source = entry->source;
  dispatch_source_cancel(source);
  dispatch_release(source);
}

/* attached to each object that keeps a name: the name goes with the last of them */
@interface WMTSharedNameKeeper : NSObject {
@public
  struct shared_name *entry;
}
@end

@implementation WMTSharedNameKeeper
- (void)dealloc {
  shared_name_release(entry);
  [super dealloc];
}
@end

static void
shared_name_keep(struct shared_name *entry, id object) {
  WMTSharedNameKeeper *keeper = [[WMTSharedNameKeeper alloc] init];
  keeper->entry = entry;
  objc_setAssociatedObject(object, keeper, keeper, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  [keeper release];
}

static void
shared_name_answer(struct shared_name *entry) {
  union {
    mach_msg_header_t header;
    char buffer[sizeof(mach_msg_header_t) + MAX_TRAILER_SIZE];
  } request;
  for (;;) {
    kern_return_t kr = mach_msg(
        &request.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(request), entry->receive, 0, MACH_PORT_NULL
    );
    if (kr == MACH_RCV_TOO_LARGE)
      continue;
    if (kr != KERN_SUCCESS)
      return;
    if (request.header.msgh_id != shared_name_request || request.header.msgh_size != sizeof(mach_msg_header_t) ||
        (request.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
        MACH_MSGH_BITS_REMOTE(request.header.msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE) {
      mach_msg_destroy(&request.header);
      continue;
    }
    struct shared_name_reply reply = {};
    reply.header.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    reply.header.msgh_size = sizeof(reply);
    reply.header.msgh_remote_port = request.header.msgh_remote_port;
    reply.header.msgh_id = shared_name_reply_id;
    reply.body.msgh_descriptor_count = 1;
    reply.port.name = entry->port;
    reply.port.disposition = MACH_MSG_TYPE_COPY_SEND;
    reply.port.type = MACH_MSG_PORT_DESCRIPTOR;
    /* an opener that stopped waiting left a dead name, which the failed send did not consume */
    if (mach_msg(&reply.header, MACH_SEND_MSG, sizeof(reply), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) ==
        MACH_SEND_INVALID_DEST)
      mach_port_deallocate(mach_task_self(), request.header.msgh_remote_port);
  }
}

static dispatch_queue_t
shared_name_queue(void) {
  static dispatch_once_t once;
  static dispatch_queue_t queue;
  dispatch_once(&once, ^{ queue = dispatch_queue_create("mullion-shared-names", DISPATCH_QUEUE_SERIAL); });
  return queue;
}

/* registers the name of `object`, whose port is `mach_port`; the name lasts while object does */
static bool
unix_WMTBootstrapRegister(const char *name, obj_handle_t object, mach_port_t mach_port) {
  mach_port_t bp;

  if (!object || task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return false;
  struct shared_name *entry = calloc(1, sizeof(*entry));
  if (!entry || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &entry->receive) != KERN_SUCCESS) {
    free(entry);
    mach_port_deallocate(mach_task_self(), bp);
    return false;
  }
  strncpy(entry->name, name, sizeof(entry->name) - 1);
  entry->name[sizeof(entry->name) - 1] = 0;
  /* the name hands out a send right of its own to the object's port, which must be one */
  entry->port = mach_port;
  kern_return_t kr = entry->port ? mach_port_mod_refs(mach_task_self(), entry->port, MACH_PORT_RIGHT_SEND, 1)
                                 : KERN_INVALID_NAME;
  /* launchd copies the send right it is given */
  if (kr == KERN_SUCCESS) {
    kr = mach_port_insert_right(mach_task_self(), entry->receive, entry->receive, MACH_MSG_TYPE_MAKE_SEND);
    if (kr == KERN_SUCCESS) {
      kr = bootstrap_register2(bp, entry->name, entry->receive, 0);
      mach_port_deallocate(mach_task_self(), entry->receive);
    }
    if (kr != KERN_SUCCESS)
      mach_port_deallocate(mach_task_self(), entry->port);
  }
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS) {
    mach_port_mod_refs(mach_task_self(), entry->receive, MACH_PORT_RIGHT_RECEIVE, -1);
    free(entry);
    return false;
  }
  entry->objects = 1;
  entry->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, entry->receive, 0, shared_name_queue());
  dispatch_source_set_event_handler(entry->source, ^{ shared_name_answer(entry); });
  dispatch_source_set_cancel_handler(entry->source, ^{
    mach_port_mod_refs(mach_task_self(), entry->receive, MACH_PORT_RIGHT_RECEIVE, -1);
    mach_port_deallocate(mach_task_self(), entry->port);
    free(entry);
  });
  pthread_mutex_lock(&shared_names_lock);
  entry->next = shared_names;
  shared_names = entry;
  pthread_mutex_unlock(&shared_names_lock);
  shared_name_keep(entry, (id)object);
  dispatch_resume(entry->source);
  return true;
}

/* a send right to the port of the object registered under the name: this process's own, or the answer of the
 * process that registered it. a name of this process's own is held until WMTBootstrapKeep passes the hold to the
 * object made from the port, or drops it, so the name cannot go in between */
static bool
unix_WMTBootstrapLookUp(const char *name, mach_port_t *mach_port) {
  mach_port_t bp, name_port = 0, reply_port;
  char key[128];
  strncpy(key, name, sizeof(key) - 1);
  key[sizeof(key) - 1] = 0;

  *mach_port = 0;
  pthread_mutex_lock(&shared_names_lock);
  struct shared_name *entry = shared_name_find(key);
  if (entry && mach_port_mod_refs(mach_task_self(), entry->port, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS) {
    entry->objects++;
    *mach_port = entry->port;
  }
  pthread_mutex_unlock(&shared_names_lock);
  if (entry)
    return *mach_port != 0;

  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return false;
  kern_return_t kr = bootstrap_look_up(bp, key, &name_port);
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS)
    return false;
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply_port) != KERN_SUCCESS) {
    mach_port_deallocate(mach_task_self(), name_port);
    return false;
  }
  union {
    mach_msg_header_t request;
    struct shared_name_reply reply;
    char buffer[sizeof(struct shared_name_reply) + MAX_TRAILER_SIZE];
  } msg = {};
  msg.request.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
  msg.request.msgh_size = sizeof(msg.request);
  msg.request.msgh_remote_port = name_port;
  msg.request.msgh_local_port = reply_port;
  msg.request.msgh_id = shared_name_request;
  /* a registering process that has gone answers with a send-once notification, not a port */
  kr = mach_msg(
      &msg.request, MACH_SEND_MSG | MACH_RCV_MSG | MACH_SEND_TIMEOUT | MACH_RCV_TIMEOUT, sizeof(msg.request),
      sizeof(msg), reply_port, 5000, MACH_PORT_NULL
  );
  /* a request that was not sent comes back with its rights */
  if (kr == MACH_SEND_TIMED_OUT || kr == MACH_SEND_INTERRUPTED)
    mach_msg_destroy(&msg.request);
  if (kr == KERN_SUCCESS) {
    if (msg.reply.header.msgh_id == shared_name_reply_id && (msg.reply.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
        msg.reply.body.msgh_descriptor_count == 1 && msg.reply.port.type == MACH_MSG_PORT_DESCRIPTOR &&
        msg.reply.port.disposition == MACH_MSG_TYPE_PORT_SEND)
      *mach_port = msg.reply.port.name;
    else
      mach_msg_destroy(&msg.reply.header);
  }
  mach_port_mod_refs(mach_task_self(), reply_port, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_deallocate(mach_task_self(), name_port);
  return *mach_port != 0;
}

/* passes the hold WMTBootstrapLookUp took on a name of this process to `object`, made from the port, which then
 * keeps the name as its registrant does; without an object the hold is dropped. a name another process registered
 * is kept by that process's objects alone */
static void
unix_WMTBootstrapKeep(const char *name, obj_handle_t object) {
  char key[128];
  strncpy(key, name, sizeof(key) - 1);
  key[sizeof(key) - 1] = 0;
  pthread_mutex_lock(&shared_names_lock);
  struct shared_name *entry = shared_name_find(key);
  pthread_mutex_unlock(&shared_names_lock);
  if (entry && object)
    shared_name_keep(entry, (id)object);
  else if (entry)
    shared_name_release(entry);
}

@protocol MTLDeviceSPI <MTLDevice>

- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)machPort;

// The 26.0 SDK has the placement APIs; the capability query was added in 26.4.
#if __MAC_OS_X_VERSION_MAX_ALLOWED < 260400
- (BOOL)supportsPlacementSparse API_AVAILABLE(macos(26.4));
#endif

@end

@interface MTLSharedEventHandle ()

- (mach_port_t)eventPort;

@end

static mach_port_t
unix_MTLSharedEvent_createMachPort(obj_handle_t event_handle) {
  @autoreleasepool {
    id<MTLSharedEvent> event = (id<MTLSharedEvent>)event_handle;
    MTLSharedEventHandle *handle = [event newSharedEventHandle];
    mach_port_t port = [handle eventPort];

    // The eventPort method returns a send right that's owned by the handle.
    // We need to add our own send right since we're keeping the port but releasing the handle.
    // This increments the send right count so the port remains valid.
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1);

    [handle release];
    return port;
  }
}

static obj_handle_t
unix_MTLDevice_newSharedEventWithMachPort(obj_handle_t device, mach_port_t mach_port) {
  @autoreleasepool {
    id<MTLDeviceSPI> deviceSPI = (id<MTLDeviceSPI>)device;
    return (obj_handle_t)[deviceSPI newSharedEventWithMachPort:mach_port];
  }
}

static uint64_t
unix_MTLRenderPipelineState_maxTotalThreadgroupsPerMeshGrid(obj_handle_t pipeline) {
  uint64_t ret = [(id<MTLRenderPipelineState>)pipeline maxTotalThreadgroupsPerMeshGrid];
  // an M4 reports 2^20, yet a grid of 2^20 threadgroups runs none of them: the Metal feature set tables'
  // 1048575 ("Maximum threadgroups per mesh shader grid") is the limit the GPU honours
  if (ret > 1048575)
    ret = 1048575;
  return ret;
}

static bool
unix_MTLDevice_supportsPlacementSparse(obj_handle_t device_handle) {
  id<MTLDeviceSPI> device = (id<MTLDeviceSPI>)device_handle;
  if (@available(macOS 26.4, *))
    return [device supportsPlacementSparse];
  return false;
}

static struct WMTSize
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

static obj_handle_t
unix_MTLDevice_newPlacementSparseBuffer(
    obj_handle_t device, uint64_t length, enum WMTResourceOptions options, enum WMTSparsePageSize page_size,
    uint64_t *gpu_address
) {
  @autoreleasepool {
    id<MTLBuffer> buffer = nil;
    if (@available(macOS 26.0, *))
      buffer = [(id<MTLDevice>)device newBufferWithLength:length
                                                  options:(MTLResourceOptions)options
                                  placementSparsePageSize:(MTLSparsePageSize)page_size];
    *gpu_address = [buffer gpuAddress];
    return (obj_handle_t)buffer;
  }
}

static void
unix_MTLTexture_sparseTail(obj_handle_t texture_handle, uint64_t *first_mip, uint64_t *bytes) {
  id<MTLTexture> texture = (id<MTLTexture>)texture_handle;
  *first_mip = [texture firstMipmapInTail];
  *bytes = [texture tailSizeInBytes];
}

static bool
unix_MTLDevice_sparseTailHolds(
    obj_handle_t device_handle, const struct WMTTextureInfo *info_in, uint32_t block_width, uint32_t block_height,
    uint32_t block_bytes, uint64_t *first_mip, uint64_t *bytes_out
) {
  bool holds = true;
  *first_mip = 0;
  *bytes_out = 0;
  if (@available(macOS 26.0, *)) {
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
      MTLResidencySetDescriptor *set_desc = [[MTLResidencySetDescriptor alloc] init];
      id<MTLResidencySet> set = heap ? [device newResidencySetWithDescriptor:set_desc error:nil] : nil;
      [set_desc release];
      id<MTL4CommandQueue> mapper = set ? [device newMTL4CommandQueue] : nil;
      id<MTLCommandQueue> queue = mapper ? [device newCommandQueue] : nil;
      id<MTLSharedEvent> mapped = queue ? [device newSharedEvent] : nil;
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
      id<MTLBuffer> upload = mapped ? [device newBufferWithLength:total options:MTLResourceStorageModeShared] : nil;
      id<MTLBuffer> readback = upload ? [device newBufferWithLength:total options:MTLResourceStorageModeShared] : nil;
      if (readback) {
        [set addAllocation:heap];
        [set commit];
        MTL4UpdateSparseTextureMappingOperation op = {};
        op.mode = MTLSparseTextureMappingModeMap;
        op.textureRegion = MTLRegionMake3D(0, 0, 0, pages, 1, 1);
        op.textureLevel = first;
        op.textureSlice = 0;
        op.heapOffset = 0;
        [mapper updateTextureMappings:texture heap:heap operations:&op count:1];
        [mapper signalEvent:mapped value:1];
        id<MTLCommandBuffer> cmdbuf = [queue commandBuffer];
        [cmdbuf useResidencySet:set];
        [cmdbuf encodeWaitForEvent:mapped value:1];
        for (int pass = 0; pass < 2; pass++) {
          id<MTLBlitCommandEncoder> blit = [cmdbuf blitCommandEncoder];
          for (NSUInteger m = first; m < mips && m < 32; m++) {
            NSUInteger w = MAX(1, info.width >> m), h = MAX(1, info.height >> m);
            NSUInteger d = info.type == WMTTextureType3D ? MAX(1, info.depth >> m) : 1;
            if (!pass) {
              memset((char *)upload.contents + offsets[m], 0x40 + (int)m, images[m] * d);
              [blit copyFromBuffer:upload sourceOffset:offsets[m] sourceBytesPerRow:rows[m] sourceBytesPerImage:images[m]
                        sourceSize:MTLSizeMake(w, h, d) toTexture:texture destinationSlice:0 destinationLevel:m
                 destinationOrigin:MTLOriginMake(0, 0, 0)];
            } else {
              [blit copyFromTexture:texture sourceSlice:0 sourceLevel:m sourceOrigin:MTLOriginMake(0, 0, 0)
                         sourceSize:MTLSizeMake(w, h, d) toBuffer:readback destinationOffset:offsets[m]
             destinationBytesPerRow:rows[m] destinationBytesPerImage:images[m]];
            }
          }
          [blit endEncoding];
        }
        [cmdbuf commit];
        [cmdbuf waitUntilCompleted];
        if (cmdbuf.status == MTLCommandBufferStatusCompleted) {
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
      [mapped release];
      [queue release];
      [mapper release];
      [set release];
      [heap release];
      [texture release];
    }
  }
  return holds;
}

static obj_handle_t
unix_MTLDevice_newMTL4CommandQueue(obj_handle_t device) {
  @autoreleasepool {
    if (@available(macOS 26.0, *))
      return (obj_handle_t)[(id<MTLDevice>)device newMTL4CommandQueue];
    return 0;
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

static void
unix_MTL4CommandQueue_updateMappings(
    obj_handle_t queue_handle, obj_handle_t resource, bool texture, obj_handle_t heap, const void *operations,
    uint64_t count
) {
  if (@available(macOS 26.0, *)) {
    id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)queue_handle;
    if (texture)
      [queue updateTextureMappings:(id<MTLTexture>)resource
                              heap:(id<MTLHeap>)heap
                        operations:operations
                             count:count];
    else
      [queue updateBufferMappings:(id<MTLBuffer>)resource
                             heap:(id<MTLHeap>)heap
                       operations:operations
                            count:count];
  }
}

static void
unix_MTL4CommandQueue_copyMappings(
    obj_handle_t queue_handle, obj_handle_t source, obj_handle_t destination, bool texture, const void *operations,
    uint64_t count
) {
  if (@available(macOS 26.0, *)) {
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
}

static void
unix_MTL4CommandQueue_signalEvent(obj_handle_t queue, obj_handle_t event, uint64_t value) {
  if (@available(macOS 26.0, *))
    [(id<MTL4CommandQueue>)queue signalEvent:(id<MTLEvent>)event value:value];
}

static void
unix_MTL4CommandQueue_event(obj_handle_t queue_handle, obj_handle_t event_handle, uint64_t value, bool wait) {
  if (@available(macOS 26.0, *)) {
    id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)queue_handle;
    id<MTLEvent> event = (id<MTLEvent>)event_handle;
    if (wait)
      [queue waitForEvent:event value:value];
    else
      [queue signalEvent:event value:value];
  }
}

static uint64_t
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

static void
unix_MTLDevice_sampleTimestamps(obj_handle_t device, uint64_t *cpu_timestamp, uint64_t *gpu_timestamp) {
  MTLTimestamp cpu, gpu;
  [(id<MTLDevice>)device sampleTimestamps:&cpu gpuTimestamp:&gpu];
  *cpu_timestamp = cpu;
  *gpu_timestamp = gpu;
}

static bool
unix_MTLSharedEvent_waitUntilSignaledValue(obj_handle_t event, uint64_t value, uint64_t timeout) {
  return [(id<MTLSharedEvent>)event waitUntilSignaledValue:value timeoutMS:timeout];
}

static obj_handle_t
unix_MTLCounterSampleBuffer_newTimestampBuffer(obj_handle_t device_handle, uint32_t sample_count, bool shared) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;

    MTLCounterSampleBufferDescriptor *desc = [[MTLCounterSampleBufferDescriptor alloc] init];
    NSArray<id<MTLCounterSet>> *counter_sets = [device counterSets];
    id<MTLCounterSet> timestamp_counter_set = nil;
    for (id<MTLCounterSet> counterSet in counter_sets) {
      if ([counterSet.name isEqualToString:MTLCommonCounterSetTimestamp]) {
        timestamp_counter_set = counterSet;
        break;
      }
    }
    desc.counterSet = timestamp_counter_set;
    desc.sampleCount = sample_count;
    desc.storageMode = shared ? MTLStorageModeShared : MTLStorageModePrivate;

    NSError *error = nil;
    obj_handle_t ret = (obj_handle_t)[device newCounterSampleBufferWithDescriptor:desc error:&error];

    [desc release];
    return ret;
  }
}

static void
unix_MTLCounterSampleBuffer_resolveCounterRange(
    obj_handle_t sample_buffer_handle, uint32_t start, uint32_t len, void *data_out, uint64_t data_length
) {
  id<MTLCounterSampleBuffer> sample_buffer = (id<MTLCounterSampleBuffer>)sample_buffer_handle;

  @autoreleasepool {
    NSData *data = [sample_buffer resolveCounterRange:NSMakeRange(start, len)];
    if (data && data_out) {
      [data getBytes:data_out length:data_length];
    }
  }
}

static obj_handle_t
unix_MTLCommandBuffer_blitCommandEncoderWithSampleBuffers(
    obj_handle_t cmdbuf_handle, struct WMTSampleBufferAttachmentInfo *attachments, uint64_t num_attachments
) {
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)cmdbuf_handle;

  MTLBlitPassDescriptor *blit_desc = [[MTLBlitPassDescriptor alloc] init];
  for (uint64_t i = 0; i < num_attachments; i++) {
    MTLBlitPassSampleBufferAttachmentDescriptor *desc = blit_desc.sampleBufferAttachments[i];
    desc.sampleBuffer = (id<MTLCounterSampleBuffer>)attachments[i].sample_buffer;
    desc.startOfEncoderSampleIndex = attachments[i].start_of_encoder_sample_index;
    desc.endOfEncoderSampleIndex = attachments[i].end_of_encoder_sample_index;
  }

  obj_handle_t ret = (obj_handle_t)[cmdbuf blitCommandEncoderWithDescriptor:blit_desc];

  [blit_desc release];
  return ret;
}

static uint64_t
unix_MTLCommandBuffer_property(obj_handle_t cmdbuf_handle, enum WMTCommandBufferProperty prop) {
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)cmdbuf_handle;
  double ns = 1000000000;
  switch (prop) {
  case WMTCommandBufferPropertyKernelStartTime:
    return (uint64_t)([cmdbuf kernelStartTime] * ns);
  case WMTCommandBufferPropertyKernelEndTime:
    return (uint64_t)([cmdbuf kernelEndTime] * ns);
  case WMTCommandBufferPropertyGPUStartTime:
    return (uint64_t)([cmdbuf GPUStartTime] * ns);
  case WMTCommandBufferPropertyGPUEndTime:
    return (uint64_t)([cmdbuf GPUEndTime] * ns);
  default:
    return 0;
  }
}

static obj_handle_t
unix_MTLDevice_newTileRenderPipelineState(
    obj_handle_t device, const struct WMTTileRenderPipelineInfo *info, obj_handle_t *err_out
) {
  @autoreleasepool {
    MTLTileRenderPipelineDescriptor *descriptor = [[MTLTileRenderPipelineDescriptor alloc] init];

    for (unsigned i = 0; i < 8; i++) {
      descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->color_formats[i]);
    }

    for (unsigned i = 0; i < 31; i++) {
      if (info->immutable_tile_buffers & (1 << i))
        descriptor.tileBuffers[i].mutability = MTLMutabilityImmutable;
    }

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

static obj_handle_t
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

static void
unix_MTLResidencySet_addAllocations(obj_handle_t residency_set, const obj_handle_t *allocations, uint64_t count) {
  id<MTLResidencySet> set = (id<MTLResidencySet>)residency_set;
  [set addAllocations:(id<MTLAllocation> const *)allocations count:count];
}

static void
unix_MTLResidencySet_removeAllocations(obj_handle_t residency_set, const obj_handle_t *allocations, uint64_t count) {
  id<MTLResidencySet> set = (id<MTLResidencySet>)residency_set;
  [set removeAllocations:(id<MTLAllocation> const *)allocations count:count];
}

static void
unix_MTLResidencySet_removeAllAllocations(obj_handle_t residency_set) {
  [(id<MTLResidencySet>)residency_set removeAllAllocations];
}

static void
unix_MTLResidencySet_commit(obj_handle_t residency_set) {
  [(id<MTLResidencySet>)residency_set commit];
}

static void
unix_MTLResidencySet_requestResidency(obj_handle_t residency_set) {
  [(id<MTLResidencySet>)residency_set requestResidency];
}

static void
unix_MTLCommandQueue_addResidencySet(obj_handle_t queue, obj_handle_t residency_set) {
  [(id<MTLCommandQueue>)queue addResidencySet:(id<MTLResidencySet>)residency_set];
}

static obj_handle_t
unix_MTLDevice_newHeap(obj_handle_t device_handle, const struct WMTHeapInfo *info) {
  @autoreleasepool {
    id<MTLDevice> device = (id<MTLDevice>)device_handle;
    MTLHeapDescriptor *desc = [[MTLHeapDescriptor alloc] init];
    desc.resourceOptions = (MTLResourceOptions)info->options;
    desc.type = (MTLHeapType)info->type;
    if (desc.type == MTLHeapTypeSparse)
      desc.sparsePageSize = (MTLSparsePageSize)info->sparse_page_size;
    else if (@available(macOS 26.0, *))
      desc.maxCompatiblePlacementSparsePageSize = (MTLSparsePageSize)info->sparse_page_size;
    desc.size = info->size;

    obj_handle_t ret = (obj_handle_t)[device newHeapWithDescriptor:desc];

    [desc release];
    return ret;
  }
}

static struct WMTSizeAndAlign
unix_MTLDevice_heapBufferSizeAndAlign(obj_handle_t device, uint64_t length, enum WMTResourceOptions options) {
  MTLSizeAndAlign ret =
      [(id<MTLDevice>)device heapBufferSizeAndAlignWithLength:length options:(MTLResourceOptions)options];
  return (struct WMTSizeAndAlign){ret.size, ret.align};
}

static struct WMTSizeAndAlign
unix_MTLDevice_heapTextureSizeAndAlign(obj_handle_t device, struct WMTTextureInfo *info) {
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);
  MTLSizeAndAlign ret = [(id<MTLDevice>)device heapTextureSizeAndAlignWithDescriptor:desc];
  [desc release];
  return (struct WMTSizeAndAlign){ret.size, ret.align};
}

static obj_handle_t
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

static obj_handle_t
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

static obj_handle_t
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

static obj_handle_t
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
    if (@available(macOS 26.0, *))
      options.languageVersion = MTLLanguageVersion4_0;
    else
      options.languageVersion = MTLLanguageVersion3_2;
    obj_handle_t ret = (obj_handle_t)[device newLibraryWithSource:source options:options error:&err];
    if (err_out)
      *err_out = (obj_handle_t)[err retain];
    [options release];
    [source release];
    return ret;
  }
}

static void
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

/*
 * Definition from cache.c
 */

obj_handle_t unix_CacheReader_alloc_init(const char *path, uint64_t version);
obj_handle_t unix_CacheReader_get(obj_handle_t reader, const void *key, uint64_t length);
obj_handle_t unix_CacheWriter_alloc_init(const char *path, uint64_t version);
void unix_CacheWriter_set(obj_handle_t writer, const void *key, uint64_t key_length, obj_handle_t value);
void unix_CacheWriter_indexArchive(obj_handle_t writer, const void *keys, uint64_t stride, uint64_t count, uint64_t file);
NTSTATUS _CacheWriter_finish(void *obj);
bool unix_WMTSetMetalShaderCachePath(const char *path);
obj_handle_t unix_WMTRemoveOtherVersions(const char *stem, const char *kept);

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
static MTLAccelerationStructureDescriptor *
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

static void
unix_MTLDevice_accelerationStructureSizes(obj_handle_t device, struct WMTAccelerationStructureInfo *info) {
  @autoreleasepool {
    MTLAccelerationStructureSizes sizes = [(id<MTLDevice>)device
        accelerationStructureSizesWithDescriptor:acceleration_structure_descriptor(info)];
    info->size = sizes.accelerationStructureSize;
    info->build_scratch_size = sizes.buildScratchBufferSize;
    info->refit_scratch_size = sizes.refitScratchBufferSize;
  }
}

static obj_handle_t
unix_MTLDevice_newAccelerationStructure(obj_handle_t device, uint64_t size, uint64_t *gpu_resource_id) {
  @autoreleasepool {
    id<MTLAccelerationStructure> structure = [(id<MTLDevice>)device newAccelerationStructureWithSize:size];
    *gpu_resource_id = structure.gpuResourceID._impl;
    return (obj_handle_t)structure;
  }
}

static obj_handle_t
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

static obj_handle_t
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

static obj_handle_t
unix_MTLCommandBuffer_sampledCommandEncoder(
    obj_handle_t cmdbuf_handle, enum WMTSampledEncoder type, const struct WMTSampleBufferAttachmentInfo *samples,
    const struct WMTRenderPassInfo *render_info
) {
  if (type == WMTSampledRender)
    return renderCommandEncoder(cmdbuf_handle, render_info, samples);
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)cmdbuf_handle;
  obj_handle_t ret;
  if (type == WMTSampledAccelerationStructure) {
    MTLAccelerationStructurePassDescriptor *desc = [[MTLAccelerationStructurePassDescriptor alloc] init];
    desc.sampleBufferAttachments[0].sampleBuffer = (id<MTLCounterSampleBuffer>)samples->sample_buffer;
    desc.sampleBufferAttachments[0].startOfEncoderSampleIndex = samples->start_of_encoder_sample_index;
    desc.sampleBufferAttachments[0].endOfEncoderSampleIndex = samples->end_of_encoder_sample_index;
    ret = (obj_handle_t)[cmdbuf accelerationStructureCommandEncoderWithDescriptor:desc];
    [desc release];
  } else {
    MTLComputePassDescriptor *desc = [[MTLComputePassDescriptor alloc] init];
    desc.dispatchType = type == WMTSampledConcurrentCompute ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial;
    desc.sampleBufferAttachments[0].sampleBuffer = (id<MTLCounterSampleBuffer>)samples->sample_buffer;
    desc.sampleBufferAttachments[0].startOfEncoderSampleIndex = samples->start_of_encoder_sample_index;
    desc.sampleBufferAttachments[0].endOfEncoderSampleIndex = samples->end_of_encoder_sample_index;
    ret = (obj_handle_t)[cmdbuf computeCommandEncoderWithDescriptor:desc];
    [desc release];
  }
  return ret;
}

static uint32_t
unix_WMTDiagWrite(const char *directory, const char *lines, uint64_t length) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static FILE *file;
  static bool opened;
  uint32_t ret = getpid();
  if (!lines)
    return ret;
  pthread_mutex_lock(&lock);
  if (!opened) {
    opened = true;
    NSString *path = [NSString stringWithFormat:@"%s/mullion-%u.diag", directory, ret];
    file = fopen(path.fileSystemRepresentation, "w");
    if (!file)
      perror("mullion-diag: open record");
  }
  if (!file || fwrite(lines, 1, length, file) != length || fflush(file)) {
    ret = 0;
    if (file)
      perror("mullion-diag: write record");
  }
  pthread_mutex_unlock(&lock);
  return ret;
}

// MULLION_TRACE's log: one file for the process, whose DLLs each write their categories' lines through here, each line
// after its time in ms since the log was opened
static pthread_mutex_t trace_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *trace_file;
static uint64_t trace_started;

static double
trace_ms(void) {
  static mach_timebase_info_data_t timebase;
  if (!timebase.denom)
    mach_timebase_info(&timebase);
  return (double)(mach_absolute_time() - trace_started) * timebase.numer / timebase.denom / 1e6;
}

// the lines go to the file as they come and reach the disk within a second (trace_flusher); a GPU line, a warning or an
// error reaches it at once, so a process that ends or hangs right after has them
static void
trace_lines(const char *lines, uint64_t length) {
  double ms = trace_ms();
  bool now = false;
  for (const char *line = lines, *end = lines + length; line < end;) {
    const char *newline = memchr(line, '\n', end - line);
    const char *next = newline ? newline + 1 : end;
    int size = (int)((newline ? newline : end) - line);
    fprintf(trace_file, "%10.3f %.*s\n", ms, size, line);
    now |= !strncmp(line, "[gpu]", 5) || !strncmp(line, "err:", 4) || !strncmp(line, "warn:", 5);
    line = next;
  }
  if (now)
    fflush(trace_file);
}

static void *
trace_flusher(void *unused) {
  (void)unused;
  pthread_setname_np("mullion-trace-flush");
  for (;;) {
    sleep(1);
    pthread_mutex_lock(&trace_lock);
    fflush(trace_file);
    pthread_mutex_unlock(&trace_lock);
  }
  return NULL;
}

// `memory`: every 5 s, the process's memory footprint and the system's swap and paging, as a game that runs out of
// memory or starts paging shows it
static void *
trace_memory_sampler(void *unused) {
  (void)unused;
  pthread_setname_np("mullion-trace-memory");
  uint64_t pageouts = 0, swapouts = 0;
  for (;;) {
    task_vm_info_data_t task;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    vm_statistics64_data_t vm;
    struct xsw_usage swap = {0};
    size_t swap_size = sizeof(swap);
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&task, &count) == KERN_SUCCESS &&
        get_vm_statistics(&vm)) {
      sysctlbyname("vm.swapusage", &swap, &swap_size, NULL, 0);
      uint64_t page = vm_kernel_page_size;
      char line[256];
      int length = snprintf(line, sizeof(line),
                            "[memory] sampler: process footprint %llu MB (peak %llu MB); system: swap used %llu MB, "
                            "compressed %llu MB, free %llu MB, %llu pageouts and %llu swapouts in the last 5 s",
                            task.phys_footprint >> 20, task.ledger_phys_footprint_peak >> 20, swap.xsu_used >> 20,
                            (vm.compressor_page_count * page) >> 20, (vm.free_count * page) >> 20,
                            pageouts ? vm.pageouts - pageouts : 0, swapouts ? vm.swapouts - swapouts : 0);
      pageouts = vm.pageouts;
      swapouts = vm.swapouts;
      pthread_mutex_lock(&trace_lock);
      trace_lines(line, length);
      fflush(trace_file);
      pthread_mutex_unlock(&trace_lock);
    }
    sleep(5);
  }
  return NULL;
}

static bool
unix_WMTTraceWrite(
    const char *directory_str, const char *lines, uint64_t length, bool enable_encoder_errors, bool memory_samples
) {
  @autoreleasepool {
    static bool opened;
    pthread_mutex_lock(&trace_lock);
    if (!opened) {
      opened = true;
      trace_started = mach_absolute_time();
      NSString *directory = directory_str ? [NSString stringWithUTF8String:directory_str] : nil;
      // an empty directory would rotate files in the game's working directory
      bool valid = directory.length != 0;
      if (valid) {
        NSFileManager *files = [NSFileManager defaultManager];
        [files createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *path = [directory stringByAppendingPathComponent:@"mullion.log"];
        NSString *previous = [directory stringByAppendingPathComponent:@"mullion.prev.log"];
        [files removeItemAtPath:previous error:nil];
        [files moveItemAtPath:path toPath:previous error:nil];
        trace_file = fopen(path.fileSystemRepresentation, "w");
      }
      if (!trace_file)
        fprintf(stderr, "mullion: trace log in '%s': %s\n", directory_str ? directory_str : "",
                strerror(valid ? errno : EINVAL));
      else {
        NSString *date = [NSDateFormatter localizedStringFromDate:[NSDate date]
                                                        dateStyle:NSDateFormatterShortStyle
                                                        timeStyle:NSDateFormatterMediumStyle];
        fprintf(trace_file, "Mullion trace %s, process %d\n", date.UTF8String, getpid());
        fflush(trace_file);
        pthread_t flusher;
        if (!pthread_create(&flusher, NULL, trace_flusher, NULL))
          pthread_detach(flusher);
        if (memory_samples) {
          pthread_t sampler;
          if (!pthread_create(&sampler, NULL, trace_memory_sampler, NULL))
            pthread_detach(sampler);
        }
      }
    }
    if (enable_encoder_errors)
      __atomic_store_n(&encoder_errors, true, __ATOMIC_RELAXED);
    if (trace_file && lines)
      trace_lines(lines, length);
    bool ret = trace_file != NULL;
    pthread_mutex_unlock(&trace_lock);
    return ret;
  }
}

static int
flight_order(const void *a, const void *b) {
  uint64_t x = ((const struct WMTFlightEntry *)a)->time, y = ((const struct WMTFlightEntry *)b)->time;
  return (x > y) - (x < y);
}

static NTSTATUS
_WMTFlightWrite(void *obj) {
  @autoreleasepool {
    struct unixcall_wmtflight_write *params = obj;
    static bool written;
    struct WMTFlightEntry *entries = (struct WMTFlightEntry *)(uintptr_t)params->records;
    const char *given = (const char *)(uintptr_t)params->directory;
    NSString *directory = (given && *given) ? [NSString stringWithUTF8String:given]
                                            : [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/Mullion"];
    if (!directory) {
      fprintf(stderr, "mullion: flight record: invalid directory path\n");
      return STATUS_SUCCESS;
    }
    [[NSFileManager defaultManager] createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil
                                                    error:nil];
    NSString *path = [directory
        stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.flight",
                                                                  (const char *)(uintptr_t)params->executable]];
    FILE *file = fopen(path.fileSystemRepresentation, written ? "a" : "w");
    if (!file) {
      perror("mullion: flight record");
      return STATUS_SUCCESS;
    }
    written = true;
    // stable: records a counter tick apart keep their thread's order, and the order the rings were read in otherwise
    if (mergesort(entries, params->count, sizeof(*entries), flight_order))
      perror("mullion: flight record order");
    // a dump at the recorder's start has no time to scale its counter by: its records show in ticks
    double frequency = params->frequency ? params->frequency : 1000;
    const char *reason = (const char *)(uintptr_t)params->reason;
    fprintf(file, "== %s, process %d, %llu records (%llu overwritten, %llu lost), times in ms before the dump\n",
            reason, getpid(), params->count, params->overwritten, params->lost);
    for (uint64_t i = 0; i < params->count; i++) {
      struct WMTFlightEntry *entry = &entries[i];
      fprintf(file, "%12.3f %6u ", ((double)params->now - (double)entry->time) * 1000 / frequency, entry->thread);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
      fprintf(file, (const char *)entry->site.ptr, entry->args[0], entry->args[1], entry->args[2], entry->args[3]);
#pragma clang diagnostic pop
      fputc('\n', file);
    }
    fclose(file);
    fprintf(stderr, "mullion: flight record of %s in %s\n", reason, path.fileSystemRepresentation);
    return STATUS_SUCCESS;
  }
}

static uint64_t
unix_WMTGPUStatistics(obj_handle_t device, char *buffer, uint64_t size) {
  io_service_t entry = IOServiceGetMatchingService(
      kIOMainPortDefault, IORegistryEntryIDMatching([(id<MTLDevice>)device registryID])
  );
  NSDictionary *statistics =
      entry ? (NSDictionary *)IORegistryEntryCreateCFProperty(entry, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0)
            : nil;
  NSMutableString *text = [[NSMutableString alloc] init];
  for (NSString *name in statistics)
    if ([statistics[name] isKindOfClass:[NSNumber class]])
      [text appendFormat:@"\t%@=%lld", name, [statistics[name] longLongValue]];
  uint64_t ret = strlen(text.UTF8String);
  if (buffer && size >= ret)
    memcpy(buffer, text.UTF8String, ret);
  [text release];
  [statistics release];
  if (entry)
    IOObjectRelease(entry);
  return ret;
}

/* whether a sparse read of a writable placement sparse texture answers for residency by tile where the shader gave a
 * texel: an M3 Max with macOS 26.6 did (sparse_read(p) told of tile p, and of the texel only as sparse_read(p / tile
 * size)), the same GPU with macOS 27.2 does not, and Apple documents neither. so the GPU is asked: of a texture of
 * four tiles by four the second tile of the first row is mapped alone, and a kernel reads the texel in that tile's
 * middle and the texel whose coordinates are the tile's, (1, 0), which lies in the first tile. where texels are read
 * the first is resident and the second is not, where tiles are read it is the other way round. any other answer, or
 * a GPU without such textures, says texels */
static bool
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
      MTLResidencySetDescriptor *set_desc = [[MTLResidencySetDescriptor alloc] init];
      id<MTLResidencySet> set = heap ? [device newResidencySetWithDescriptor:set_desc error:nil] : nil;
      [set_desc release];
      id<MTL4CommandQueue> mapper = set ? [device newMTL4CommandQueue] : nil;
      id<MTLCommandQueue> queue = mapper ? [device newCommandQueue] : nil;
      id<MTLSharedEvent> mapped = queue ? [device newSharedEvent] : nil;
      id<MTLLibrary> library =
          mapped ? [device newLibraryWithSource:@"#include <metal_stdlib>\n"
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
      if (out) {
        uint32_t *coordinates = at.contents, *answers = out.contents;
        coordinates[0] = tile.width + tile.width / 2, coordinates[1] = tile.height / 2;
        coordinates[2] = 1, coordinates[3] = 0;
        answers[0] = answers[1] = ~0u;
        [set addAllocation:heap];
        [set commit];
        MTL4UpdateSparseTextureMappingOperation op = {};
        op.mode = MTLSparseTextureMappingModeMap;
        op.textureRegion = MTLRegionMake3D(1, 0, 0, 1, 1, 1);
        op.heapOffset = 0;
        [mapper updateTextureMappings:texture heap:heap operations:&op count:1];
        [mapper signalEvent:mapped value:1];
        id<MTLCommandBuffer> cmdbuf = [queue commandBuffer];
        [cmdbuf useResidencySet:set];
        [cmdbuf encodeWaitForEvent:mapped value:1];
        id<MTLComputeCommandEncoder> encoder = [cmdbuf computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:texture atIndex:0];
        [encoder setBuffer:at offset:0 atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        [cmdbuf commit];
        [cmdbuf waitUntilCompleted];
        if (cmdbuf.status == MTLCommandBufferStatusCompleted)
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
      [mapped release];
      [queue release];
      [mapper release];
      [set release];
      [heap release];
      [texture release];
    }
  }
  return ret;
}

static obj_handle_t
unix_WMTPresentStatistics_new(void) {
  struct WMTPresentStatistics statistics = {0};
  return (obj_handle_t)[[NSMutableData alloc] initWithBytes:&statistics length:sizeof(statistics)];
}

static void
count_present(NSMutableData *data, uint64_t number, double time) {
  @synchronized(data) {
    struct WMTPresentStatistics *statistics = data.mutableBytes;
    if (number > statistics->shown) {
      if (!statistics->shown)
        statistics->since = time;
      statistics->shown = number;
      statistics->shown_time = time;
    }
  }
}

static void
unix_MetalDrawable_countPresent(obj_handle_t drawable_handle, obj_handle_t statistics, uint64_t number) {
  NSMutableData *data = (NSMutableData *)statistics;
  if (!drawable_handle) {
    count_present(data, number, CACurrentMediaTime());
    return;
  }
  // the copied handler keeps `data` until it runs; a drawable that was never shown has a presentedTime of 0
  [(id<MTLDrawable>)drawable_handle addPresentedHandler:^(id<MTLDrawable> drawable) {
    if (drawable.presentedTime)
      count_present(data, number, drawable.presentedTime);
  }];
}

static void
unix_WMTPresentStatistics_get(obj_handle_t statistics, struct WMTPresentStatistics *out) {
  NSMutableData *data = (NSMutableData *)statistics;
  @synchronized(data) {
    *out = *(const struct WMTPresentStatistics *)data.bytes;
  }
  out->now = CACurrentMediaTime();
}

static uint64_t
unix_DispatchData_getBytes(obj_handle_t data_handle, void *buffer, uint64_t size) {
  dispatch_data_t data = (dispatch_data_t)data_handle;
  uint64_t ret = dispatch_data_get_size(data);
  if (buffer && size >= ret) {
    const void *bytes;
    size_t length;
    dispatch_data_t flat = dispatch_data_create_map(data, &bytes, &length);
    memcpy(buffer, bytes, length);
    dispatch_release(flat);
  }
  return ret;
}

enum {
  // D3D12 shares roots, samplers and views. D3D11 can bind different buffers at the same vertex and fragment slot.
  Metal4RasterBinding,
  Metal4ObjectBinding,
  Metal4MeshBinding,
  Metal4VertexBinding,
  Metal4ComputeBinding,
  Metal4BindingStageCount
};

@class MullionMetal4Parts, MullionMetal4QueueState, MullionMetal4Encoder;
API_AVAILABLE(macos(26.0)) @interface MullionMetal4Buffer : NSObject {
@public
  MullionMetal4Parts *reusable;
  id<MTLDevice> device;
  id<MTL4CommandQueue> queue;
  MullionMetal4QueueState *queue_state; // borrowed from the retained queue
  MTL4CommitOptions *options;
  id<MTL4CommandBuffer> buffer;
  id<MTL4CommandAllocator> allocator;
  id<MTLSharedEvent> event;
  id<MTLFence> fence;
  // what the buffer's encoders use is resident through this set and kept by `allocations` until the buffer is done:
  // Metal 4 keeps nothing a command buffer names, and the device's own set (addResidencySet on the queue)
  // has the application's resources alone, not the pipelines, indirect command buffers, visibility and scratch
  // buffers, drawables' textures and uploaded bytes that passes use beside them. `recent` is the allocations last
  // asked about, by address: a pass binds the same few for each of its draws
  id<MTLResidencySet> residency;
  bool residency_dirty;
  bool external_heaps;
  NSMutableSet *allocations;
  // what the set holds from the buffer it last served (MullionMetal4Parts): one frame's buffers use much the
  // same allocations, so the set keeps them and the commit removes only those this buffer didn't use (`carried`
  // shrinks as they are used); that commit then weighs the change, not the whole set. `transient` is what must
  // not outlast the buffer: a drawable its layer takes back, or scratch its command allocator can give up
  NSMutableSet *carried;
  NSMutableSet *transient;
  id<MTLAllocation> recent[512];
  id<MTLResidencySet> tiles;
  MullionMetal4Encoder *pass;
  MTL4RenderPassDescriptor *render_desc;
  struct WMTRenderAttachments attachments;
  id<MTLBuffer> bytes;
  uint64_t bytes_used;
  id<MTLIndirectCommandBuffer> parts;
  NSUInteger parts_used;
  uint64_t value;
  struct WMTMetal4BindingLayout bindings;
  unsigned vertex_table;
  struct WMTMetal4Feedback feedback;
  bool finished;
  dispatch_group_t feedback_ready;
  id<MTLDrawable> drawable;
  id<MTLEvent> wait_event;
  uint64_t wait_value;
  // the next encoder begins with a barrier against all the queue's work before it that makes aliased memory
  // consistent (MTL4CommandBuffer_orderAliases)
  bool order_aliases;
  // the open compute encoder began with that barrier, and has been the buffer's only encoder since: all the queue's
  // work since the barrier is its own, which a barrier inside it orders (`inside` asks for that)
  bool compute_aliases, aliases_inside;
  double after;
  // the buffer's encoders share its tables, whose bindings Metal takes at each draw and dispatch (MTL4ArgumentTable);
  // a render encoder clears the slots below those counts as it ends, so the next starts as a new table does
  id<MTL4ArgumentTable> tables[Metal4BindingStageCount];
  unsigned buffers_set[Metal4BindingStageCount], textures_set[Metal4BindingStageCount];
  uint64_t buffers_mask[Metal4BindingStageCount];
}
- (void)closeCompute;
- (void)recycleParts;
- (void)fail:(NSError *)error;
@end

API_AVAILABLE(macos(26.0)) @interface MullionMetal4Encoder : NSObject {
@public
  MullionMetal4Buffer *owner;
  id<MTL4CommandEncoder> encoder;
  bool tables_set[Metal4BindingStageCount];
  MTLGPUAddress *bases;
  MTLGPUAddress inline_bases[Metal4BindingStageCount * 32];
  MTLSize threadgroup;
  struct WMTSampleBufferAttachmentInfo samples;
  bool render;
  // a compute encoder that updates a fence of its own overlaps other passes: its end leaves the buffer's fence
  bool overlaps;
}
- (void)finish;
@end

@implementation MullionMetal4Encoder
- (void)setLabel:(NSString *)label {
  [encoder setLabel:label];
}
- (void)finish {
  [encoder endEncoding];
  [encoder release];
  encoder = nil;
}
- (void)dealloc {
  // a failed buffer may still have an open encoder
  [self finish];
  if (bases != inline_bases)
    free(bases);
  [super dealloc];
}
@end

// what a command buffer the GPU is done with leaves for the queue's next ones: its residency set with what it
// used still in it (`carried`), and its argument tables, with nothing bound: a new set took two microseconds
// and each new table one, where they were measured, of every command buffer of a frame of many submissions
API_AVAILABLE(macos(26.0)) @interface MullionMetal4Parts : NSObject {
@public
  MullionMetal4Parts *next;
  id<MTL4CommandBuffer> buffer;
  id<MTL4CommandAllocator> allocator;
  id<MTLResidencySet> residency;
  NSMutableSet *transient;
  // what `residency` holds, kept alive until a buffer takes the set (MullionMetal4Buffer's `carried`)
  NSMutableSet *carried;
  NSMutableSet *spare;
  // borrowed from carried. keep a single page across submissions, never a large spill
  id<MTLBuffer> bytes;
  MullionMetal4Encoder *pass;
  MTL4RenderPassDescriptor *render_desc;
  id<MTL4ArgumentTable> tables[Metal4BindingStageCount];
  // what the tables were made for
  struct WMTMetal4BindingLayout bindings;
}
@end

@implementation MullionMetal4Parts
- (void)dealloc {
  for (unsigned i = 0; i < Metal4BindingStageCount; i++)
    [tables[i] release];
  [buffer release];
  [allocator release];
  [residency release];
  [transient release];
  [carried release];
  [spare release];
  [pass release];
  [render_desc release];
  [super dealloc];
}
@end

// the queue owns both lists and the feedback counts. a part in reserve has a full frame to find another user.
static char metal4_queue_key;
API_AVAILABLE(macos(26.0)) @interface MullionMetal4QueueState : NSObject {
@public
  MullionMetal4Parts *active, *reserve;
  struct WMTMetal4QueueFeedback feedback;
}
@end

static void
API_AVAILABLE(macos(26.0)) metal4_release_parts(MullionMetal4Parts *part) {
  while (part) {
    MullionMetal4Parts *next = part->next;
    [part release];
    part = next;
  }
}

@implementation MullionMetal4QueueState
- (MullionMetal4Parts *)advance {
  MullionMetal4Parts *expired = reserve;
  reserve = active;
  active = nil;
  return expired;
}
- (void)dealloc {
  metal4_release_parts(active);
  metal4_release_parts(reserve);
  [super dealloc];
}
@end

// after encoding, reuse the lookup cache for removals. the caller keeps the set alive through commit.
static bool
API_AVAILABLE(macos(26.0)) metal4_remove_allocations(MullionMetal4Buffer *state, NSSet *resources) {
  NSUInteger remaining = resources.count, count = 0;
  if (!remaining)
    return false;
  for (id resource in resources) {
    state->recent[count++] = resource;
    if (!--remaining || count == sizeof(state->recent) / sizeof(*state->recent)) {
      [state->residency removeAllocations:state->recent count:count];
      count = 0;
    }
  }
  return true;
}

@implementation MullionMetal4Buffer
// a debug group is the command buffer's, so none of its encoders is open
- (void)pushDebugGroup:(NSString *)name {
  [self closeCompute];
  [buffer pushDebugGroup:name];
}
- (void)popDebugGroup {
  [self closeCompute];
  [buffer popDebugGroup];
}
- (void)fail:(NSError *)error {
  if (!error)
    error = [NSError errorWithDomain:MTL4CommandQueueErrorDomain code:MTL4CommandQueueErrorOutOfMemory userInfo:nil];
  @synchronized(self) {
    if (!feedback.error)
      feedback.error = (obj_handle_t)[error retain];
  }
}
- (void)closeCompute {
  if (!pass || !pass->encoder || pass->render)
    return;
  if (!pass->overlaps)
    [pass->encoder updateFence:fence
            afterEncoderStages:MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure];
  [pass finish];
  compute_aliases = false;
}
- (void)clearBindings:(unsigned)stages {
  for (unsigned stage = 0; stage < stages; stage++) {
    id<MTL4ArgumentTable> table = tables[stage];
    if (!table)
      continue;
    uint64_t mask = buffers_mask[stage];
    while (mask) {
      unsigned i = (unsigned)__builtin_ctzll(mask);
      mask &= mask - 1;
      [table setAddress:0 atIndex:i];
    }
    for (unsigned i = 64; i < buffers_set[stage]; i++)
      [table setAddress:0 atIndex:i];
    for (unsigned i = 0; i < textures_set[stage]; i++)
      [table setTexture:(MTLResourceID){0} atIndex:i];
    buffers_mask[stage] = 0;
    buffers_set[stage] = textures_set[stage] = 0;
  }
}
- (void)recycleParts {
  MullionMetal4Parts *idle = reusable ?: [[MullionMetal4Parts alloc] init];
  reusable = nil;
  if (idle) {
    [self clearBindings:Metal4BindingStageCount];
    for (unsigned stage = 0; stage < Metal4BindingStageCount; stage++) {
      idle->tables[stage] = tables[stage];
      tables[stage] = nil;
    }
    if (metal4_remove_allocations(self, transient)) {
      [residency commit];
      [allocations minusSet:transient];
      [transient removeAllObjects];
    }
    idle->carried = allocations;
    allocations = nil;
    idle->spare = carried;
    carried = nil;
    idle->bytes = bytes_used && [bytes length] == vm_page_size ? bytes : nil;
    [allocator reset];
    idle->allocator = allocator;
    allocator = nil;
    idle->transient = transient;
    transient = nil;
    // a later submission can enumerate heap handles from a previous use of this command buffer.
    if (external_heaps)
      [buffer release];
    else
      idle->buffer = buffer;
    buffer = nil;
    idle->residency = residency;
    residency = nil;
    [tiles release];
    tiles = nil;
    if (pass) {
      pass->owner = nil;
      idle->pass = pass;
      pass = nil;
    }
    if (render_desc) {
      static const struct WMTRenderPassInfo empty;
      wmt_set_attachments(render_desc, &empty, attachments);
      render_desc.visibilityResultBuffer = nil;
      idle->render_desc = render_desc;
      render_desc = nil;
    }
    idle->bindings = bindings;
    MullionMetal4Parts *expired = nil;
    @synchronized(queue) {
      if (drawable)
        expired = [queue_state advance];
      idle->next = queue_state->active;
      queue_state->active = idle;
    }
    metal4_release_parts(expired);
  }
}
- (void)dealloc {
  dispatch_release(feedback_ready);
  [self closeCompute];
  if (finished && !feedback.error && residency)
    [self recycleParts];
  [reusable release];
  for (unsigned i = 0; i < Metal4BindingStageCount; i++)
    [tables[i] release];
  [render_desc release];
  [pass release];
  [tiles release];
  [allocations release];
  [carried release];
  [transient release];
  [residency release];
  [buffer release];
  [allocator release];
  [event release];
  [fence release];
  [queue release];
  [options release];
  [drawable release];
  [wait_event release];
  [(NSError *)feedback.error release];
  [super dealloc];
}
@end

static void
API_AVAILABLE(macos(26.0)) metal4_resident(MullionMetal4Buffer *state, id<MTLAllocation> resource) {
  if (!resource)
    return;
  uintptr_t h = (uintptr_t)resource;
  id<MTLAllocation> *recent = &state->recent[((h >> 4) ^ (h >> 13)) % (sizeof(state->recent) / sizeof(*state->recent))];
  if (*recent == resource)
    return;
  *recent = resource;
  if (![state->allocations containsObject:resource]) {
    [state->allocations addObject:resource];
    if (state->carried && [state->carried containsObject:resource]) {
      // in the set since the buffer before: it stays
      [state->carried removeObject:resource];
      return;
    }
    [state->residency addAllocation:resource];
    state->residency_dirty = true;
    if ([resource respondsToSelector:@selector(iosurface)] && [(id<MTLTexture>)resource iosurface])
      [state->transient addObject:resource];
  }
}

static MTLGPUAddress
API_AVAILABLE(macos(26.0)) metal4_address(MullionMetal4Buffer *state, obj_handle_t buffer) {
  metal4_resident(state, (id<MTLBuffer>)buffer);
  return [(id<MTLBuffer>)buffer gpuAddress];
}

static MTL4BufferRange
API_AVAILABLE(macos(26.0)) metal4_range(MullionMetal4Buffer *state, obj_handle_t buffer, uint64_t offset) {
  return MTL4BufferRangeMake(
      buffer ? metal4_address(state, buffer) + offset : 0, buffer ? [(id<MTLBuffer>)buffer length] - offset : 0
  );
}

static id<MTL4ArgumentTable>
API_AVAILABLE(macos(26.0)) metal4_table(MullionMetal4Encoder *state, unsigned stage) {
  MullionMetal4Buffer *owner = state->owner;
  if (!owner->tables[stage]) {
    MTL4ArgumentTableDescriptor *desc = [[MTL4ArgumentTableDescriptor alloc] init];
    desc.maxBufferBindCount = owner->bindings.buffers;
    desc.maxTextureBindCount = owner->bindings.textures;
    desc.maxSamplerStateBindCount = owner->bindings.samplers;
    desc.initializeBindings = YES;
    NSError *error = nil;
    owner->tables[stage] = [owner->device newArgumentTableWithDescriptor:desc error:&error];
    [desc release];
    if (!owner->tables[stage]) {
      [owner fail:error];
      return nil;
    }
  }
  if (!state->tables_set[stage]) {
    state->tables_set[stage] = true;
    if (state->render) {
      const MTLRenderStages stages[] = {
          MTLRenderStageFragment | (owner->vertex_table == Metal4RasterBinding ? MTLRenderStageVertex : 0),
          MTLRenderStageObject, MTLRenderStageMesh, MTLRenderStageVertex
      };
      [(id<MTL4RenderCommandEncoder>)state->encoder setArgumentTable:owner->tables[stage] atStages:stages[stage]];
    } else {
      [(id<MTL4ComputeCommandEncoder>)state->encoder setArgumentTable:owner->tables[stage]];
    }
  }
  return owner->tables[stage];
}

static void
API_AVAILABLE(macos(26.0)) metal4_buffer(
    MullionMetal4Encoder *state, unsigned stage, obj_handle_t buffer, uint64_t offset, unsigned index
) {
  MTLGPUAddress base = buffer ? metal4_address(state->owner, buffer) : 0;
  state->bases[stage * state->owner->bindings.buffers + index] = base;
  [metal4_table(state, stage) setAddress:base ? base + offset : 0 atIndex:index];
  if (index < 64)
    state->owner->buffers_mask[stage] |= 1ull << index;
  else
    state->owner->buffers_set[stage] = MAX(state->owner->buffers_set[stage], index + 1);
}

// moves the buffer the encoder has at `index`: binding it set the stage's table and marked the index to be cleared
static void
API_AVAILABLE(macos(26.0)) metal4_offset(MullionMetal4Encoder *state, unsigned stage, uint64_t offset, unsigned index) {
  MTLGPUAddress base = state->bases[stage * state->owner->bindings.buffers + index];
  [state->owner->tables[stage] setAddress:base ? base + offset : 0 atIndex:index];
}

static void
API_AVAILABLE(macos(26.0)) metal4_bytes(
    MullionMetal4Encoder *state, unsigned stage, const void *bytes, uint64_t length, unsigned index
) {
  // a command buffer's bytes share buffers it keeps until it completes, each twice the last, at offsets that suit
  // any type: a device argument's offset is aligned "to the data type's size", which is at most 16 bytes
  // (MTLComputeCommandEncoder setBuffer:offset:atIndex:)
  MullionMetal4Buffer *owner = state->owner;
  uint64_t at = (owner->bytes_used + 15) & ~15ull;
  if (!owner->bytes || at + length > [owner->bytes length]) {
    id<MTLBuffer> buffer = [owner->device newBufferWithLength:MAX(MAX(length, 2 * [owner->bytes length]), vm_page_size)
                                                      options:MTLResourceStorageModeShared];
    if (!buffer) {
      [owner fail:nil];
      return;
    }
    metal4_resident(owner, buffer);
    [buffer release];
    owner->bytes = buffer;
    at = 0;
  }
  memcpy((char *)[owner->bytes contents] + at, bytes, length);
  owner->bytes_used = at + length;
  metal4_buffer(state, stage, (obj_handle_t)owner->bytes, at, index);
}

static void
API_AVAILABLE(macos(26.0)) metal4_texture(
    MullionMetal4Encoder *state, unsigned stage, obj_handle_t texture, unsigned index
) {
  metal4_resident(state->owner, (id<MTLTexture>)texture);
  [metal4_table(state, stage) setTexture:[(id<MTLTexture>)texture gpuResourceID] atIndex:index];
  state->owner->textures_set[stage] = MAX(state->owner->textures_set[stage], index + 1);
}

static obj_handle_t
metal4_new(
    obj_handle_t queue, obj_handle_t fence, obj_handle_t event, uint64_t value,
    struct WMTMetal4BindingLayout bindings, dispatch_group_t group
) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = [[MullionMetal4Buffer alloc] init];
    if (!state)
      return 0;
    state->queue = [(id<MTL4CommandQueue>)queue retain];
    state->device = [state->queue device];
    state->fence = [(id<MTLFence>)fence retain];
    state->event = [(id<MTLSharedEvent>)event retain];
    state->value = value;
    state->bindings = bindings;
    state->vertex_table = bindings.raster == WMTMetal4SeparateRaster ? Metal4VertexBinding : Metal4RasterBinding;
    if (group)
      dispatch_retain(group);
    state->feedback_ready = group ? group : dispatch_group_create();
    MullionMetal4Parts *parts = nil;
    @synchronized(state->queue) {
      MullionMetal4QueueState *owner = objc_getAssociatedObject(state->queue, &metal4_queue_key);
      if (!owner) {
        owner = [[MullionMetal4QueueState alloc] init];
        if (!owner) {
          [state fail:nil];
          return (obj_handle_t)state;
        }
        // feedback is polled on threads without an autorelease pool. an atomic association autoreleases each read.
        objc_setAssociatedObject(state->queue, &metal4_queue_key, owner, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        [owner release];
      }
      state->queue_state = owner;
      MullionMetal4Parts **head = owner->active ? &owner->active : &owner->reserve;
      if ((parts = *head)) {
        *head = parts->next;
        parts->next = nil;
      }
    }
    // tables made for other counts go with their set
    if (parts) {
      state->buffer = parts->buffer;
      parts->buffer = nil;
      state->allocator = parts->allocator;
      parts->allocator = nil;
      state->transient = parts->transient;
      parts->transient = nil;
      state->residency = parts->residency;
      parts->residency = nil;
      state->carried = parts->carried;
      parts->carried = nil;
      state->allocations = parts->spare;
      parts->spare = nil;
      state->bytes = parts->bytes;
      state->render_desc = parts->render_desc;
      parts->render_desc = nil;
      if (!memcmp(&parts->bindings, &state->bindings, sizeof(state->bindings))) {
        state->pass = parts->pass;
        parts->pass = nil;
        for (unsigned i = 0; i < Metal4BindingStageCount; i++) {
          state->tables[i] = parts->tables[i];
          parts->tables[i] = nil;
        }
        state->reusable = parts;
      } else {
        [parts release];
      }
    }
    if (!state->allocator)
      state->allocator = [state->device newCommandAllocator];
    if (!state->buffer)
      state->buffer = [state->device newCommandBuffer];
    if (!state->allocations)
      state->allocations = [[NSMutableSet alloc] init];
    if (!state->transient)
      state->transient = [[NSMutableSet alloc] init];
    if (!state->residency)
      state->residency =
          [state->device newResidencySetWithDescriptor:[[[MTLResidencySetDescriptor alloc] init] autorelease]
                                                 error:nil];
    // queue operations can precede this buffer. reserve its completion feedback before accepting them.
    state->options = [[MTL4CommitOptions alloc] init];
    if (!state->buffer || !state->allocator || !state->residency || !state->allocations ||
        !state->transient || !state->options) {
      [state fail:nil];
      return (obj_handle_t)state;
    }
    [state->buffer beginCommandBufferWithAllocator:state->allocator];
    [state->buffer useResidencySet:state->residency];
    return (obj_handle_t)state;
  }
  return 0;
}

static obj_handle_t
unix_MTL4CommandBuffer_new(
    obj_handle_t queue, obj_handle_t fence, obj_handle_t event, uint64_t value,
    struct WMTMetal4BindingLayout bindings
) {
  @autoreleasepool {
    return metal4_new(queue, fence, event, value, bindings, NULL);
  }
}

// a kernel that does nothing, made once per device
static id<MTLComputePipelineState>
empty_kernel(id<MTLDevice> device, NSError **error) {
  static char key;
  @synchronized(device) {
    id<MTLComputePipelineState> pipeline = objc_getAssociatedObject(device, &key);
    if (!pipeline) {
      id<MTLLibrary> library = [device newLibraryWithSource:@"[[kernel]] void empty() {}" options:nil error:error];
      id<MTLFunction> function = [library newFunctionWithName:@"empty"];
      if (library && !function)
        *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound userInfo:nil];
      pipeline = function ? [device newComputePipelineStateWithFunction:function error:error] : nil;
      objc_setAssociatedObject(device, &key, pipeline, OBJC_ASSOCIATION_RETAIN);
      [pipeline release];
      [function release];
      [library release];
    }
    return pipeline;
  }
}

// a timestamp a Metal 4 compute encoder writes after copies and fills does not wait for them: with 64 MB copied and
// filled between four timestamps, all four read the same tick, with a barrier before each too (M5 Pro, macOS 27.3,
// lanes/2026-11-30-dmn/probes/m4stamp.m). one after a dispatch waits for it, and a dispatch after a barrier waits for
// the work before: so an empty one goes before the timestamp. the encoder ends after it, where a relaxed timestamp
// reads what a precise one does, which would split the encoder at some 16 us of the GPU's time
// (lanes/2026-12-25-order-and-submit/notes/m4cost)
static void
API_AVAILABLE(macos(26.0)) metal4_stamp_compute_end(MullionMetal4Encoder *state) {
  id<MTL4ComputeCommandEncoder> encoder = (id<MTL4ComputeCommandEncoder>)state->encoder;
  NSError *error = nil;
  id<MTLComputePipelineState> pipeline = empty_kernel(state->owner->device, &error);
  if (!pipeline) {
    [state->owner fail:error];
    return;
  }
  [encoder barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch | MTLStageAccelerationStructure
                 beforeEncoderStages:MTLStageDispatch
                   visibilityOptions:MTL4VisibilityOptionNone];
  [encoder setComputePipelineState:pipeline];
  [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  [encoder writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed
                                intoHeap:(id<MTL4CounterHeap>)state->samples.sample_buffer
                                 atIndex:state->samples.end_of_encoder_sample_index];
}

static void
API_AVAILABLE(macos(26.0)) metal4_begin_samples(
    MullionMetal4Encoder *state, const struct WMTSampleBufferAttachmentInfo *sample
) {
  state->samples = (struct WMTSampleBufferAttachmentInfo){0};
  if (sample)
    state->samples = *(const struct WMTSampleBufferAttachmentInfo *)sample;
  if (state->samples.sample_buffer && state->samples.start_of_encoder_sample_index != MTLCounterDontSample) {
    uint64_t first = state->samples.start_of_encoder_sample_index;
    if (state->render) {
      bool vertex = SamplesVertexStage(&state->samples);
      if (vertex)
        [(id<MTL4RenderCommandEncoder>)state->encoder
            writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                               afterStage:MTLRenderStageVertex
                                 intoHeap:(id<MTL4CounterHeap>)state->samples.sample_buffer
                                  atIndex:first];
      [(id<MTL4RenderCommandEncoder>)state->encoder
          writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                             afterStage:MTLRenderStageFragment
                               intoHeap:(id<MTL4CounterHeap>)state->samples.sample_buffer
                                atIndex:vertex ? first + 2 : first];
    } else {
      [(id<MTL4ComputeCommandEncoder>)state->encoder
          writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed
                               intoHeap:(id<MTL4CounterHeap>)state->samples.sample_buffer
                                atIndex:first];
    }
  }
}

static obj_handle_t
unix_MTL4CommandBuffer_encoder(
    obj_handle_t buffer, enum WMTMetal4Stream kind, const struct WMTRenderPassInfo *render,
    struct WMTSampleBufferAttachmentInfo *samples
) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *owner = (MullionMetal4Buffer *)buffer;
    // a barrier against the queue's earlier work takes an encoder of its own: the open compute encoder ends first.
    // when that encoder began with one and is all the work since, the barrier is inside it, against its own work
    // (d3d12_alias_chain)
    bool inside = owner->order_aliases && owner->aliases_inside && owner->compute_aliases && kind != WMTMetal4Render;
    // so does a pass's first timestamp, which reads where its encoder begins (metal4_stamp_compute_end)
    const struct WMTSampleBufferAttachmentInfo *sample = samples;
    if (kind == WMTMetal4Render || (owner->order_aliases && !inside) ||
        (sample && sample->sample_buffer && sample->start_of_encoder_sample_index != MTLCounterDontSample))
      [owner closeCompute];
    if (owner->feedback.error)
      return 0;
    MullionMetal4Encoder *state = owner->pass;
    if (state && state->encoder && !state->render) {
      [(id<MTL4ComputeCommandEncoder>)state->encoder
          barrierAfterEncoderStages:[(id<MTL4ComputeCommandEncoder>)state->encoder stages]
                beforeEncoderStages:MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure
                  visibilityOptions:inside ? MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias
                                           : MTL4VisibilityOptionDevice];
      if (inside)
        owner->order_aliases = false;
      metal4_begin_samples(state, sample);
      return (obj_handle_t)state;
    }
    // each parallel worker has its own command buffer. its passes borrow one wrapper until endEncoding.
    size_t entries = (size_t)owner->bindings.buffers * Metal4BindingStageCount;
    if (!state) {
      state = owner->pass = [[MullionMetal4Encoder alloc] init];
      if (!state) {
        [owner fail:nil];
        return 0;
      }
      state->bases = entries <= sizeof(state->inline_bases) / sizeof(*state->bases)
                         ? state->inline_bases
                         : calloc(entries, sizeof(*state->bases));
      if (!state->bases) {
        [owner fail:nil];
        return 0;
      }
    } else {
      assert(!state->encoder);
      memset(state->bases, 0, entries * sizeof(*state->bases));
      memset(state->tables_set, 0, sizeof(state->tables_set));
      state->threadgroup = (MTLSize){0};
      state->overlaps = false;
    }
    state->owner = owner;
    state->render = kind == WMTMetal4Render;
    if (state->render) {
      const struct WMTRenderPassInfo *info = render;
      MTL4RenderPassDescriptor *descriptor;
      if ((info->tile_height && info->tile_width) || info->programmed_samples > 1) {
        descriptor = [[MTL4RenderPassDescriptor alloc] init];
        fill_render_pass(descriptor, info, (struct WMTRenderAttachments){0});
      } else {
        if (!owner->render_desc)
          owner->render_desc = [[MTL4RenderPassDescriptor alloc] init];
        descriptor = owner->render_desc;
        owner->attachments = fill_render_pass(descriptor, info, owner->attachments);
      }
      descriptor.visibilityResultType =
          info->visibility_accumulate ? MTLVisibilityResultTypeAccumulate : MTLVisibilityResultTypeReset;

      for (unsigned i = 0; i < sizeof(info->colors) / sizeof(info->colors[0]); i++) {
        metal4_resident(owner, (id<MTLTexture>)info->colors[i].texture);
        metal4_resident(owner, (id<MTLTexture>)info->colors[i].resolve_texture);
      }
      metal4_resident(owner, (id<MTLTexture>)info->depth.texture);
      metal4_resident(owner, (id<MTLTexture>)info->stencil.texture);
      metal4_resident(owner, (id<MTLBuffer>)info->visibility_buffer);
      state->encoder = [[owner->buffer renderCommandEncoderWithDescriptor:descriptor] retain];
      if (descriptor != owner->render_desc)
        [descriptor release];
    } else {
      state->encoder = [[owner->buffer computeCommandEncoder] retain];
      if (state->encoder) {
        [state->encoder waitForFence:owner->fence
                 beforeEncoderStages:MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure];
        owner->compute_aliases = owner->order_aliases;
      }
    }
    if (!state->encoder) {
      [owner fail:[NSError errorWithDomain:MTL4CommandQueueErrorDomain
                                      code:MTL4CommandQueueErrorOutOfMemory
                                  userInfo:nil]];
      return (obj_handle_t)state;
    }
    if (state->render)
      owner->feedback.render_passes++;
    else
      owner->feedback.compute_passes++;
    if (owner->order_aliases) {
      // memory one resource writes and another reads through an aliased address is consistent only after a barrier
      // with resource-alias visibility: a fence orders execution alone, and device visibility leaves the aliased
      // addresses' caches (MTL4VisibilityOptionResourceAlias; d3d12_sparse_remap)
      owner->order_aliases = false;
      [(id<MTL4CommandEncoder>)state->encoder barrierAfterQueueStages:MTLStageAll
                                                       beforeStages:MTLStageAll
                                                  visibilityOptions:MTL4VisibilityOptionDevice |
                                                                    MTL4VisibilityOptionResourceAlias];
    }
    metal4_begin_samples(state, sample);
    return (obj_handle_t)state;
  }
  return 0;
}

static void
unix_MTL4CommandBuffer_orderAliases(obj_handle_t buffer_handle, bool inside) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *buffer = (MullionMetal4Buffer *)buffer_handle;
    buffer->order_aliases = true;
    buffer->aliases_inside = inside;
  }
}

static void
unix_MTL4CommandEncoder_endEncoding(obj_handle_t encoder_handle, bool segment) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Encoder *state = (MullionMetal4Encoder *)encoder_handle;
    if (!state)
      return;
    id<MTL4CounterHeap> heap = (id<MTL4CounterHeap>)state->samples.sample_buffer;
    if (state->render) {
      if (heap && SamplesVertexStage(&state->samples)) {
        id<MTL4RenderCommandEncoder> encoder = (id<MTL4RenderCommandEncoder>)state->encoder;
        [encoder writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                    afterStage:MTLRenderStageVertex
                                      intoHeap:heap
                                       atIndex:state->samples.start_of_encoder_sample_index + 1];
        [encoder writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                    afterStage:MTLRenderStageFragment
                                      intoHeap:heap
                                       atIndex:state->samples.end_of_encoder_sample_index];
        heap = nil;
      }
      [state->owner clearBindings:Metal4ComputeBinding];
      [state finish];
      // with no draws both encoder timestamps precede the stage. the clear or resolve ends with the pass.
      if (heap)
        [state->owner->buffer writeTimestampIntoHeap:heap atIndex:state->samples.end_of_encoder_sample_index];
    } else if (heap) {
      metal4_stamp_compute_end(state);
      [state->owner closeCompute];
    } else if (!segment)
      [state->owner closeCompute];
    state->samples.sample_buffer = 0;
  }
}

static bool
metal4_commit(obj_handle_t buffer, obj_handle_t heaps) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    // a buffer that failed to begin is never ended (MTL4CommandBuffer: begin before end), but any compute encoder
    // that was already opened on it before an error occurred must still be closed before release
    @synchronized(state) {
      if (state->feedback.error) {
        state->feedback.status = WMTCommandBufferStatusError;
        state->finished = true;
        [state closeCompute];
        return false;
      }
      state->feedback.status = WMTCommandBufferStatusCommitted;
    }
    [state closeCompute];
    if (metal4_remove_allocations(state, state->carried) || state->residency_dirty)
      [state->residency commit];
    [state->carried removeAllObjects];
    if (heaps) {
      id<MTLResidencySet> tiles = (id<MTLResidencySet>)heaps;
      state->external_heaps = true;
      state->tiles = [tiles retain];
      [state->buffer useResidencySet:tiles];
    }
    [state->buffer endCommandBuffer];
    dispatch_group_enter(state->feedback_ready);
    MTL4CommitOptions *options = state->options;
    state->options = nil;
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
      @synchronized(state) {
        state->feedback.error = (obj_handle_t)[feedback.error retain];
        state->feedback.gpu_start = feedback.GPUStartTime * NSEC_PER_SEC;
        state->feedback.gpu_end = feedback.GPUEndTime * NSEC_PER_SEC;
        state->feedback.status = feedback.error ? WMTCommandBufferStatusError : WMTCommandBufferStatusCompleted;
        state->finished = true;
      }
      @synchronized(state->queue) {
        state->queue_state->feedback.received++;
        if (feedback.error)
          state->queue_state->feedback.errors++;
      }
      dispatch_group_leave(state->feedback_ready);
    }];
    if (state->wait_event)
      [state->queue waitForEvent:state->wait_event value:state->wait_value];
    if (state->drawable)
      [state->queue waitForDrawable:state->drawable];
    [state->queue commit:&state->buffer count:1 options:options];
    if (state->drawable) {
      [state->queue signalDrawable:state->drawable];
      state->after > 0 ? [state->drawable presentAfterMinimumDuration:state->after] : [state->drawable present];
    }
    [options release];
    return true;
  }
  return false;
}

static struct WMTMetal4Segment
unix_MTL4CommandBuffer_commitSegment(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    bool committed = metal4_commit(buffer, 0);
    @autoreleasepool {
      obj_handle_t next = metal4_new(
          (obj_handle_t)state->queue, (obj_handle_t)state->fence, (obj_handle_t)state->event, state->value,
          state->bindings, state->feedback_ready
      );
      return (struct WMTMetal4Segment){next, committed};
    }
  }
  return (struct WMTMetal4Segment){0};
}

static void
unix_MTL4CommandBuffer_commit(obj_handle_t buffer, obj_handle_t tiles) {
  metal4_commit(buffer, tiles);
}

static void
unix_MTL4CommandBuffer_commitAndSignal(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    metal4_commit(buffer, 0);
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    [state->queue signalEvent:state->event value:state->value];
  }
}

static struct WMTMetal4Feedback
unix_MTL4CommandBuffer_feedback(obj_handle_t buffer) {
  struct WMTMetal4Feedback ret = {0};
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    if (state)
      @synchronized(state) {
        ret = state->feedback;
      }
  }
  return ret;
}

// copy and compute queues may never present. only completed buffers have put parts in these lists.
static void
unix_MTL4CommandQueue_agePools(obj_handle_t queue_handle, bool drain) {
  if (@available(macOS 26.0, *)) {
    id queue = (id)queue_handle;
    MullionMetal4Parts *expired, *rest = nil;
    @synchronized(queue) {
      MullionMetal4QueueState *owner = objc_getAssociatedObject(queue, &metal4_queue_key);
      expired = [owner advance];
      if (drain)
        rest = [owner advance];
    }
    @autoreleasepool {
      metal4_release_parts(expired);
      metal4_release_parts(rest);
    }
  }
}

static struct WMTMetal4QueueFeedback
unix_MTL4CommandQueue_feedback(obj_handle_t queue) {
  struct WMTMetal4QueueFeedback ret = {0};
  if (@available(macOS 26.0, *))
    if (queue)
      @synchronized((id)queue) {
        MullionMetal4QueueState *owner = objc_getAssociatedObject((id)queue, &metal4_queue_key);
        if (owner)
          ret = owner->feedback;
      }
  return ret;
}

static void
unix_MTL4CommandBuffer_waitUntilCompleted(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    dispatch_group_wait(state->feedback_ready, DISPATCH_TIME_FOREVER);
  }
}

static void
unix_MTL4CommandBuffer_waitForGPU(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    for (;;) {
      @synchronized(state) {
        if (state->finished && state->feedback.error)
          break;
      }
      // the queue signals the event after the buffer's work; an error's feedback ends the wait if it cannot
      if ([state->event waitUntilSignaledValue:state->value timeoutMS:NSEC_PER_SEC / NSEC_PER_MSEC]) {
        // the next submission can drop this set's old allocations even if feedback still owns the buffer
        [state recycleParts];
        return;
      }
    }
    // a rejected tail has no feedback of its own. earlier segments can still be writing.
    unix_MTL4CommandBuffer_waitUntilCompleted(buffer);
  }
}

static obj_handle_t
unix_MTL4CounterHeap_new(obj_handle_t device, uint64_t count) {
  if (@available(macOS 26.0, *)) {
    _Static_assert(sizeof(MTL4TimestampHeapEntry) == sizeof(uint64_t), "timestamp query layout");
    MTL4CounterHeapDescriptor *desc = [[MTL4CounterHeapDescriptor alloc] init];
    desc.type = MTL4CounterHeapTypeTimestamp;
    desc.count = count;
    // the driver writes the error of a heap past its size without checking that one was asked for
    NSError *error = nil;
    obj_handle_t ret = (obj_handle_t)[(id<MTLDevice>)device newCounterHeapWithDescriptor:desc error:&error];
    [desc release];
    return ret;
  }
  return 0;
}

static uint64_t
unix_MTLDevice_queryTimestampFrequency(obj_handle_t device) {
  if (@available(macOS 26.0, *))
    return [(id<MTLDevice>)device queryTimestampFrequency];
  return 0;
}

static void
unix_MTL4CommandBuffer_waitForEvent(obj_handle_t buffer, obj_handle_t event, uint64_t value) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    [state->wait_event release];
    state->wait_event = [(id<MTLEvent>)event retain];
    state->wait_value = value;
  }
}

static void
unix_MTL4CommandBuffer_present(obj_handle_t buffer, obj_handle_t drawable, double after) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    state->drawable = [(id<MTLDrawable>)drawable retain];
    state->after = after;
  }
}

/* what a scaler encodes its own passes into. for a Metal 4 buffer its compute encoder ends first (updating the
 * buffer's fence), and the textures are made resident in the buffer's residency set */
static id
scaling_commands(obj_handle_t cmdbuf, bool metal4, const obj_handle_t *textures, unsigned count) {
  if (@available(macOS 26.0, *)) {
    if (metal4) {
      MullionMetal4Buffer *state = (MullionMetal4Buffer *)cmdbuf;
      [state closeCompute];
      state->external_heaps = true;
      for (unsigned i = 0; i < count; i++)
        metal4_resident(state, (id<MTLTexture>)textures[i]);
      return state->buffer;
    }
  }
  return (id)cmdbuf;
}

/* the scalers of the two Metals share their properties and the selector that encodes them (MTLFX...Base) */
static void
unix_MTLCommandBuffer_encodeSpatialScale(
    obj_handle_t cmdbuf, obj_handle_t scaler_handle, obj_handle_t color, obj_handle_t output, obj_handle_t fence,
    uint32_t content_width, uint32_t content_height, bool metal4
) {
  id<MTLFXSpatialScaler> scaler = (id<MTLFXSpatialScaler>)scaler_handle;
  scaler.inputContentWidth = content_width ? content_width : scaler.inputWidth;
  scaler.inputContentHeight = content_height ? content_height : scaler.inputHeight;
  scaler.colorTexture = (id<MTLTexture>)color;
  scaler.outputTexture = (id<MTLTexture>)output;
  scaler.fence = (id<MTLFence>)fence;
  [scaler encodeToCommandBuffer:scaling_commands(cmdbuf, metal4, (const obj_handle_t[]){color, output}, 2)];
}

static void
unix_MTLCommandBuffer_encodeTemporalScale(
    obj_handle_t cmdbuf, obj_handle_t scaler_handle, obj_handle_t color, obj_handle_t output, obj_handle_t depth,
    obj_handle_t motion, obj_handle_t exposure, obj_handle_t reactive, obj_handle_t fence,
    const struct WMTFXTemporalScalerProps *props, bool metal4
) {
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
  [scaler encodeToCommandBuffer:scaling_commands(cmdbuf, metal4, textures, sizeof(textures) / sizeof(textures[0]))];
}


static void
unix_MTLCommandBuffer_encodeDenoisedScale(
    obj_handle_t cmdbuf, obj_handle_t scaler_handle, const struct WMTFXDenoisedScaleArgs *args, bool metal4
) {
  if (@available(macOS 26.0, *)) {
    id<MTLFXTemporalDenoisedScaler> scaler = (id<MTLFXTemporalDenoisedScaler>)scaler_handle;
    const obj_handle_t textures[] = {args->color,  args->depth,     args->motion, args->diffuse_albedo,
                                     args->specular_albedo, args->normal, args->roughness,
                                     args->specular_hit_distance, args->exposure, args->output};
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
    [scaler encodeToCommandBuffer:scaling_commands(cmdbuf, metal4, textures, sizeof(textures) / sizeof(textures[0]))];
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


static void
unix_MTLCommandBuffer_encodeFrameInterpolation(
    obj_handle_t cmdbuf, obj_handle_t interpolator_handle, const struct WMTFXFrameInterpolateArgs *args, bool metal4
) {
  if (@available(macOS 27.0, *)) {
    id<MTLFXFrameInterpolator> interpolator = (id<MTLFXFrameInterpolator>)interpolator_handle;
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
    [interpolator encodeToCommandBuffer:scaling_commands(cmdbuf, metal4, textures, sizeof(textures) / sizeof(textures[0]))];
  }
}

static MTL4AccelerationStructureDescriptor *
API_AVAILABLE(macos(26.0)) metal4_structure_descriptor(
    MullionMetal4Buffer *state, const struct WMTAccelerationStructureInfo *info
) {
  if (info->instances) {
    MTL4InstanceAccelerationStructureDescriptor *desc =
        [[[MTL4InstanceAccelerationStructureDescriptor alloc] init] autorelease];
    desc.usage = (MTLAccelerationStructureUsage)info->usage;
    desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
    desc.instanceDescriptorBuffer = metal4_range(state, info->instance_buffer, 0);
    desc.instanceDescriptorStride = sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
    desc.instanceCount = info->instance_count;
    return desc;
  }
  const struct WMTAccelerationStructureGeometry *geometries = info->geometries.ptr;
  NSMutableArray *array = [NSMutableArray arrayWithCapacity:info->geometry_count];
  for (uint32_t i = 0; i < info->geometry_count; i++) {
    const struct WMTAccelerationStructureGeometry *g = &geometries[i];
    if (g->scratch)
      [state->transient addObject:(id<MTLBuffer>)g->buffer];
    MTL4AccelerationStructureGeometryDescriptor *geometry;
    if (g->vertex_format == WMTAttributeFormatInvalid) {
      MTL4AccelerationStructureBoundingBoxGeometryDescriptor *boxes =
          [[[MTL4AccelerationStructureBoundingBoxGeometryDescriptor alloc] init] autorelease];
      boxes.boundingBoxBuffer = metal4_range(state, g->buffer, g->offset);
      boxes.boundingBoxStride = g->stride;
      boxes.boundingBoxCount = g->count;
      geometry = boxes;
    } else {
      MTL4AccelerationStructureTriangleGeometryDescriptor *triangles =
          [[[MTL4AccelerationStructureTriangleGeometryDescriptor alloc] init] autorelease];
      triangles.vertexBuffer = metal4_range(state, g->buffer, g->offset);
      triangles.vertexStride = g->stride;
      triangles.vertexFormat = (MTLAttributeFormat)g->vertex_format;
      triangles.indexBuffer = metal4_range(state, g->index_buffer, g->index_offset);
      triangles.indexType = (MTLIndexType)g->index_type;
      triangles.triangleCount = g->count;
      triangles.transformationMatrixBuffer = metal4_range(state, g->transform_buffer, g->transform_offset);
      if (g->transform_buffer && !g->transform_column_major) {
        triangles.transformationMatrixLayout = MTLMatrixLayoutRowMajor;
      }
      geometry = triangles;
    }
    geometry.opaque = g->opaque;
    geometry.allowDuplicateIntersectionFunctionInvocation = !g->no_duplicate_any_hit;
    [array addObject:geometry];
  }
  MTL4PrimitiveAccelerationStructureDescriptor *desc =
      [[[MTL4PrimitiveAccelerationStructureDescriptor alloc] init] autorelease];
  desc.usage = (MTLAccelerationStructureUsage)info->usage;
  desc.geometryDescriptors = array;
  return desc;
}

/* a command stream has one reader for both Metals. `metal4` is the encoder's Metal 4 state, nil for Metal 3: each reader
 * is inlined into one caller of each, where that is known, and compiles to the calls of that Metal alone. a call both
 * encoders have goes through the Metal 3 type, whatever the encoder is */
#define WMT_READER static inline __attribute__((always_inline)) void
// Metal 4 state only exists where Metal 4 does
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"

static inline __attribute__((always_inline)) bool
stream_goes_on(MullionMetal4Encoder *metal4, const struct wmtcmd_base *next) {
  return next && !(metal4 && metal4->owner->feedback.error);
}

// Metal 3 keeps what an encoder names itself
WMT_READER
use_allocation(MullionMetal4Encoder *metal4, obj_handle_t resource) {
  if (metal4)
    metal4_resident(metal4->owner, (id<MTLAllocation>)resource);
}

// scratch must not outlast the Metal 4 command buffer
WMT_READER
use_scratch(MullionMetal4Encoder *metal4, obj_handle_t buffer) {
  if (metal4)
    [metal4->owner->transient addObject:(id<MTLBuffer>)buffer];
}

static inline MTLSize
metal_size(struct WMTSize size) {
  return MTLSizeMake(size.width, size.height, size.depth);
}

static inline MTLOrigin
metal_origin(struct WMTOrigin origin) {
  return MTLOriginMake(origin.x, origin.y, origin.z);
}

static inline unsigned
API_AVAILABLE(macos(26.0)) metal4_render_table(MullionMetal4Encoder *state, enum WMTRenderStages stage) {
  return stage == WMTRenderStageVertex   ? state->owner->vertex_table
         : stage == WMTRenderStageObject ? Metal4ObjectBinding
         : stage == WMTRenderStageMesh   ? Metal4MeshBinding
                                         : Metal4RasterBinding;
}

WMT_READER
set_render_buffer(
    id<MTLRenderCommandEncoder> encoder, MullionMetal4Encoder *metal4, enum WMTRenderStages stage, obj_handle_t buffer,
    uint64_t offset, unsigned index
) {
  if (metal4) {
    metal4_buffer(metal4, metal4_render_table(metal4, stage), buffer, offset, index);
    return;
  }
  switch (stage) {
  case WMTRenderStageVertex:
    [encoder setVertexBuffer:(id<MTLBuffer>)buffer offset:offset atIndex:index];
    break;
  case WMTRenderStageFragment:
    [encoder setFragmentBuffer:(id<MTLBuffer>)buffer offset:offset atIndex:index];
    break;
  case WMTRenderStageMesh:
    [encoder setMeshBuffer:(id<MTLBuffer>)buffer offset:offset atIndex:index];
    break;
  case WMTRenderStageObject:
    [encoder setObjectBuffer:(id<MTLBuffer>)buffer offset:offset atIndex:index];
    break;
  default:
    assert(false && "invalid buffer stage");
  }
}

WMT_READER
set_render_offset(
    id<MTLRenderCommandEncoder> encoder, MullionMetal4Encoder *metal4, enum WMTRenderStages stage, uint64_t offset,
    unsigned index
) {
  if (metal4) {
    metal4_offset(metal4, metal4_render_table(metal4, stage), offset, index);
    return;
  }
  switch (stage) {
  case WMTRenderStageVertex:
    [encoder setVertexBufferOffset:offset atIndex:index];
    break;
  case WMTRenderStageFragment:
    [encoder setFragmentBufferOffset:offset atIndex:index];
    break;
  case WMTRenderStageMesh:
    [encoder setMeshBufferOffset:offset atIndex:index];
    break;
  case WMTRenderStageObject:
    [encoder setObjectBufferOffset:offset atIndex:index];
    break;
  default:
    assert(false && "invalid buffer stage");
  }
}

WMT_READER
set_render_bytes(
    id<MTLRenderCommandEncoder> encoder, MullionMetal4Encoder *metal4, enum WMTRenderStages stage, const void *bytes,
    uint64_t length, unsigned index
) {
  if (metal4) {
    metal4_bytes(metal4, metal4_render_table(metal4, stage), bytes, length, index);
    return;
  }
  switch (stage) {
  case WMTRenderStageVertex:
    [encoder setVertexBytes:bytes length:length atIndex:index];
    break;
  case WMTRenderStageFragment:
    [encoder setFragmentBytes:bytes length:length atIndex:index];
    break;
  case WMTRenderStageMesh:
    [encoder setMeshBytes:bytes length:length atIndex:index];
    break;
  case WMTRenderStageObject:
    [encoder setObjectBytes:bytes length:length atIndex:index];
    break;
  default:
    assert(false && "invalid buffer stage");
  }
}

WMT_READER
draw_mesh_indirect(
    id<MTLRenderCommandEncoder> encoder, MullionMetal4Encoder *metal4, obj_handle_t args, uint64_t offset, MTLSize object,
    MTLSize mesh
) {
  if (metal4)
    [(id<MTL4RenderCommandEncoder>)encoder
        drawMeshThreadgroupsWithIndirectBuffer:metal4_address(metal4->owner, args) + offset
                   threadsPerObjectThreadgroup:object
                     threadsPerMeshThreadgroup:mesh];
  else
    [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)args
                               indirectBufferOffset:offset
                        threadsPerObjectThreadgroup:object
                          threadsPerMeshThreadgroup:mesh];
}

/* a geometry draw's `warps` x `instances` object threadgroups, in Metal draws of at most `max` of them (0: one draw),
 * each told its first object threadgroup and instance (SM50_BINDING_INDEX_DRAW_ORIGIN); or mesh threadgroups of a mesh
 * function alone (WMTRenderCommandMullionMeshDraw), told theirs in the mesh stage */
WMT_READER
draw_geometry_parts(
    id<MTLRenderCommandEncoder> encoder, MullionMetal4Encoder *metal4, uint32_t warps, uint32_t instances,
    uint32_t threads, uint32_t max, enum WMTRenderStages stage, uint32_t mesh_threads, bool pack_instances
) {
  const bool mesh_only = stage == WMTRenderStageMesh;
  const MTLSize object = MTLSizeMake(mesh_only ? 1 : threads, 1, 1),
                mesh = MTLSizeMake(mesh_only ? threads : MAX(mesh_threads, 1), 1, 1);
  /* whole instances at a time where one fits, otherwise parts of one instance */
  const bool whole = !max || (uint64_t)warps * instances <= max;
  const uint32_t width = whole || warps <= max ? warps : max,
                 height = whole ? instances : warps <= max ? max / warps : 1;
  uint64_t instance = 0;
  do {
    uint64_t warp = 0;
    do {
      const uint32_t origin[2] = {warp, pack_instances ? SM50_PACKED_INSTANCE_ORIGIN : (uint32_t)instance};
      set_render_bytes(encoder, metal4, stage, origin, sizeof(origin), SM50_BINDING_INDEX_DRAW_ORIGIN);
      [encoder drawMeshThreadgroups:MTLSizeMake(MIN(width, warps - warp), MIN(height, instances - instance), 1)
          threadsPerObjectThreadgroup:object
            threadsPerMeshThreadgroup:mesh];
      warp += width;
    } while (warp < warps);
    instance += height;
  } while (instance < instances);
}

/* an indirect geometry draw's `parts` Metal draws, whose grids and origins the GS dispatch marshal wrote in `args`:
 * grids from `grids` on, 12 bytes apart, origins (SM50_BINDING_INDEX_DRAW_ORIGIN) from `origins` on, 8 bytes apart */
WMT_READER
draw_geometry_indirect_parts(
    id<MTLRenderCommandEncoder> encoder, MullionMetal4Encoder *metal4, obj_handle_t args, uint64_t grids,
    uint64_t origins, uint32_t parts, uint32_t threads, uint32_t mesh_threads
) {
  for (uint32_t i = 0; i < parts; i++) {
    set_render_buffer(encoder, metal4, WMTRenderStageObject, args, origins + 8 * i, SM50_BINDING_INDEX_DRAW_ORIGIN);
    draw_mesh_indirect(
        encoder, metal4, args, grids + 12 * i, MTLSizeMake(threads, 1, 1), MTLSizeMake(MAX(mesh_threads, 1), 1, 1)
    );
  }
}

static inline bool
render_command_needs_pipeline(enum WMTRenderCommandType type) {
  return (type >= WMTRenderCommandDraw && type <= WMTRenderCommandDrawMeshThreadgroupsIndirect) ||
         (type >= WMTRenderCommandMullionGeometryDraw && type <= WMTRenderCommandMullionGeometryDrawIndexedIndirect) ||
         type == WMTRenderCommandMullionMeshDraw ||
         (type >= WMTRenderCommandMullionTessellationMeshDraw && type <= WMTRenderCommandExecuteCommandsInBuffer) ||
         type == WMTRenderCommandExecuteCommandsInBufferIndirect;
}

WMT_READER
read_render_commands(
    id<MTLRenderCommandEncoder> encoder, MullionMetal4Encoder *metal4, const struct wmtcmd_base *next
) {
  // a pipeline that could not be built is set as none: the draws after it are left out until another is set
  bool pipeline = true;
  obj_handle_t last_ib = 0;
  MTLGPUAddress last_ib_addr = 0;
  NSUInteger last_ib_len = 0;
  bool has_rs = false;
  struct wmtcmd_render_setrasterizerstate last_rs = {0};
  for (; stream_goes_on(metal4, next); next = next->next.ptr) {
    enum WMTRenderCommandType type = next->type;
    if (!pipeline && render_command_needs_pipeline(type))
      continue;
    switch (type) {
    default:
      assert(!next->type && "unhandled render command type");
      break;
    case WMTRenderCommandNop:
      break;
    case WMTRenderCommandSetLabel:
      encoder.label = (NSString *)((const struct wmtcmd_render_setlabel *)next)->label;
      break;
    case WMTRenderCommandUseResource: {
      const struct wmtcmd_render_useresource *body = (const void *)next;
      if (metal4)
        use_allocation(metal4, body->resource);
      else
        [encoder useResource:(id<MTLResource>)body->resource
                       usage:(MTLResourceUsage)body->usage
                      stages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandSetFragmentScratch:
      use_scratch(metal4, ((const struct wmtcmd_render_setbuffer *)next)->buffer);
      __attribute__((fallthrough));
    case WMTRenderCommandSetFragmentBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      set_render_buffer(encoder, metal4, WMTRenderStageFragment, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetVertexBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      set_render_buffer(encoder, metal4, WMTRenderStageVertex, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetMeshBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      set_render_buffer(encoder, metal4, WMTRenderStageMesh, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetObjectBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      set_render_buffer(encoder, metal4, WMTRenderStageObject, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandDrawWithOffsets:
    case WMTRenderCommandSetBufferOffsets: {
      const struct wmtcmd_render_setbufferoffsets *moves = (const void *)next;
      for (unsigned i = 0; i < moves->count; i++)
        set_render_offset(encoder, metal4, moves->slots[i].stage, moves->offsets[i], moves->slots[i].index);
      // a missing pipeline suppresses the draw alone. later draws still inherit the offsets.
      if (type == WMTRenderCommandDrawWithOffsets && pipeline) {
        const struct WMTDirectDraw *draw = (const struct WMTDirectDraw *)(moves + 1);
        [encoder drawPrimitives:(MTLPrimitiveType)moves->primitive_type
                    vertexStart:draw->vertex_start
                    vertexCount:draw->vertex_count
                  instanceCount:draw->instance_count
                   baseInstance:draw->base_instance];
      }
      break;
    }
    case WMTRenderCommandSetFragmentBytes: {
      const struct wmtcmd_render_setbytes *body = (const void *)next;
      set_render_bytes(encoder, metal4, WMTRenderStageFragment, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetVertexBytes: {
      const struct wmtcmd_render_setbytes *body = (const void *)next;
      set_render_bytes(encoder, metal4, WMTRenderStageVertex, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetMeshBytes: {
      const struct wmtcmd_render_setbytes *body = (const void *)next;
      set_render_bytes(encoder, metal4, WMTRenderStageMesh, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetFragmentTexture: {
      const struct wmtcmd_render_settexture *body = (const void *)next;
      if (metal4)
        metal4_texture(metal4, Metal4RasterBinding, body->texture, body->index);
      else
        [encoder setFragmentTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetRasterizerState: {
      const struct wmtcmd_render_setrasterizerstate *body = (const void *)next;
      if (!has_rs || body->fill_mode != last_rs.fill_mode)
        [encoder setTriangleFillMode:(MTLTriangleFillMode)body->fill_mode];
      if (!has_rs || body->cull_mode != last_rs.cull_mode)
        [encoder setCullMode:(MTLCullMode)body->cull_mode];
      if (!has_rs || body->depth_clip_mode != last_rs.depth_clip_mode)
        [encoder setDepthClipMode:(MTLDepthClipMode)body->depth_clip_mode];
      if (!has_rs || body->depth_bias != last_rs.depth_bias || body->scole_scale != last_rs.scole_scale ||
          body->depth_bias_clamp != last_rs.depth_bias_clamp)
        [encoder setDepthBias:body->depth_bias slopeScale:body->scole_scale clamp:body->depth_bias_clamp];
      if (!has_rs || body->winding != last_rs.winding)
        [encoder setFrontFacingWinding:(MTLWinding)body->winding];
      last_rs = *body;
      has_rs = true;
      break;
    }
    case WMTRenderCommandSetViewports: {
      const struct wmtcmd_render_setviewports *body = (const void *)next;
      [encoder setViewports:(const MTLViewport *)body->viewports.ptr count:body->viewport_count];
      break;
    }
    case WMTRenderCommandSetScissorRects: {
      const struct wmtcmd_render_setscissorrects *body = (const void *)next;
      [encoder setScissorRects:(const MTLScissorRect *)body->scissor_rects.ptr count:body->rect_count];
      break;
    }
    case WMTRenderCommandSetPSO: {
      const struct wmtcmd_render_setpso *body = (const void *)next;
      use_allocation(metal4, body->pso);
      if ((pipeline = body->pso))
        [encoder setRenderPipelineState:(id<MTLRenderPipelineState>)body->pso];
      break;
    }
    case WMTRenderCommandSetDSSO: {
      const struct wmtcmd_render_setdsso *body = (const void *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->dsso];
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetDepthStencilState: {
      const struct wmtcmd_render_setdepthstencilstate *body = (const void *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->depth_stencil_state];
      break;
    }
    case WMTRenderCommandSetBlendFactorAndStencilRef: {
      const struct wmtcmd_render_setblendcolor *body = (const void *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetBlendFactor: {
      const struct wmtcmd_render_setblendcolor *body = (const void *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      break;
    }
    case WMTRenderCommandSetStencilRef: {
      const struct wmtcmd_render_setstencilref *body = (const void *)next;
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetDepthTestBounds: {
      const struct wmtcmd_render_setdepthtestbounds *body = (const void *)next;
      if (@available(macOS 26.0, *))
        [encoder setDepthTestMinBound:body->min maxBound:body->max];
      break;
    }
    case WMTRenderCommandSetVisibilityMode: {
      const struct wmtcmd_render_setvisibilitymode *body = (const void *)next;
      [encoder setVisibilityResultMode:(MTLVisibilityResultMode)body->mode offset:body->offset];
      break;
    }
    case WMTRenderCommandDraw: {
      const struct wmtcmd_render_draw *body = (const void *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                  vertexStart:body->vertex_start
                  vertexCount:body->vertex_count
                instanceCount:body->instance_count
                 baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawPatches: {
      const struct wmtcmd_render_draw_patches *body = (const void *)next;
      assert(!metal4 && "Metal 4 has no tessellator");
      [encoder setTessellationFactorBuffer:(id<MTLBuffer>)body->factor_buffer
                                    offset:body->factor_buffer_offset
                            instanceStride:body->factor_instance_stride];
      [encoder drawPatches:body->control_points
                patchStart:0
                patchCount:body->patch_count
          patchIndexBuffer:nil
    patchIndexBufferOffset:0
             instanceCount:body->instance_count
              baseInstance:0];
      break;
    }
    case WMTRenderCommandDrawIndexed: {
      const struct wmtcmd_render_draw_indexed *body = (const void *)next;
      if (!metal4) {
        [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                            indexCount:body->index_count
                             indexType:(MTLIndexType)body->index_type
                           indexBuffer:(id<MTLBuffer>)body->index_buffer
                     indexBufferOffset:body->index_buffer_offset
                         instanceCount:body->instance_count
                            baseVertex:body->base_vertex
                          baseInstance:body->base_instance];
        break;
      }
      if (body->index_buffer != last_ib) {
        last_ib = body->index_buffer;
        last_ib_addr = metal4_address(metal4->owner, last_ib);
        last_ib_len = [(id<MTLBuffer>)last_ib length];
      }
      NSUInteger index_size = body->index_type == WMTIndexTypeUInt32 ? 4 : 2;
      [(id<MTL4RenderCommandEncoder>)encoder
          drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                     indexCount:body->index_count
                      indexType:(MTLIndexType)body->index_type
                    indexBuffer:last_ib_addr + body->index_buffer_offset
              indexBufferLength:last_ib ? last_ib_len - body->index_buffer_offset : body->index_count * index_size
                  instanceCount:body->instance_count
                     baseVertex:body->base_vertex
                   baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndirect: {
      const struct wmtcmd_render_draw_indirect *body = (const void *)next;
      if (metal4)
        [(id<MTL4RenderCommandEncoder>)encoder
            drawPrimitives:(MTLPrimitiveType)body->primitive_type
            indirectBuffer:metal4_address(metal4->owner, body->indirect_args_buffer) + body->indirect_args_offset];
      else
        [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                  indirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
            indirectBufferOffset:body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawIndexedIndirect: {
      const struct wmtcmd_render_draw_indexed_indirect *body = (const void *)next;
      if (metal4)
        [(id<MTL4RenderCommandEncoder>)encoder
            drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                        indexType:(MTLIndexType)body->index_type
                      indexBuffer:metal4_address(metal4->owner, body->index_buffer) + body->index_buffer_offset
                indexBufferLength:body->index_buffer
                                      ? [(id<MTLBuffer>)body->index_buffer length] - body->index_buffer_offset
                                      : body->index_buffer_length
                   indirectBuffer:metal4_address(metal4->owner, body->indirect_args_buffer) + body->indirect_args_offset];
      else
        [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                             indexType:(MTLIndexType)body->index_type
                           indexBuffer:(id<MTLBuffer>)body->index_buffer
                     indexBufferOffset:body->index_buffer_offset
                        indirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                  indirectBufferOffset:body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroups: {
      const struct wmtcmd_render_draw_meshthreadgroups *body = (const void *)next;
      [encoder drawMeshThreadgroups:metal_size(body->threadgroup_per_grid)
          threadsPerObjectThreadgroup:metal_size(body->object_threadgroup_size)
            threadsPerMeshThreadgroup:metal_size(body->mesh_threadgroup_size)];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroupsIndirect: {
      const struct wmtcmd_render_draw_meshthreadgroups_indirect *body = (const void *)next;
      draw_mesh_indirect(
          encoder, metal4, body->indirect_args_buffer, body->indirect_args_offset,
          metal_size(body->object_threadgroup_size), metal_size(body->mesh_threadgroup_size)
      );
      break;
    }
    case WMTRenderCommandMemoryBarrier: {
      const struct wmtcmd_render_memory_barrier *body = (const void *)next;
      if (metal4)
        [(id<MTL4RenderCommandEncoder>)encoder barrierAfterEncoderStages:(MTLStages)body->stages_after
                                                     beforeEncoderStages:(MTLStages)body->stages_before
                                                       visibilityOptions:MTL4VisibilityOptionDevice];
      else
        [encoder memoryBarrierWithScope:(MTLBarrierScope)body->scope
                            afterStages:(MTLRenderStages)body->stages_after
                           beforeStages:(MTLRenderStages)body->stages_before];
      break;
    }
    case WMTRenderCommandMullionGeometryDraw:
    case WMTRenderCommandMullionMeshDraw: {
      const struct wmtcmd_render_mullion_geometry_draw *body = (const void *)next;
      const bool mesh_only = type == WMTRenderCommandMullionMeshDraw;
      const enum WMTRenderStages stage = mesh_only ? WMTRenderStageMesh : WMTRenderStageObject;
      set_render_offset(encoder, metal4, stage, body->draw_arguments_offset, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      draw_geometry_parts(
          encoder, metal4, body->warp_count, body->instance_count, body->vertex_per_warp, body->max_object_threadgroups,
          stage, body->mesh_threads, !mesh_only && body->pack_instances
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexed: {
      const struct wmtcmd_render_mullion_geometry_draw_indexed *body = (const void *)next;
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset,
          SM50_BINDING_INDEX_INDEX_BUFFER
      );
      set_render_offset(
          encoder, metal4, WMTRenderStageObject, body->draw_arguments_offset, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      draw_geometry_parts(
          encoder, metal4, body->warp_count, body->instance_count, body->vertex_per_warp, body->max_object_threadgroups,
          WMTRenderStageObject, body->mesh_threads, body->pack_instances
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndirect: {
      const struct wmtcmd_render_mullion_geometry_draw_indirect *body = (const void *)next;
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->indirect_args_buffer, body->indirect_args_offset,
          SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      draw_geometry_indirect_parts(
          encoder, metal4, body->dispatch_args_buffer, body->dispatch_args_offset, body->origins_offset, body->parts,
          body->vertex_per_warp, body->mesh_threads
      );
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->imm_draw_arguments, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexedIndirect: {
      const struct wmtcmd_render_mullion_geometry_draw_indexed_indirect *body = (const void *)next;
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset,
          SM50_BINDING_INDEX_INDEX_BUFFER
      );
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->indirect_args_buffer, body->indirect_args_offset,
          SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      draw_geometry_indirect_parts(
          encoder, metal4, body->dispatch_args_buffer, body->dispatch_args_offset, body->origins_offset, body->parts,
          body->vertex_per_warp, body->mesh_threads
      );
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->imm_draw_arguments, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDraw: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw *body = (const void *)next;
      set_render_offset(
          encoder, metal4, WMTRenderStageObject, body->draw_arguments_offset, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, body->parts)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexed: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed *body = (const void *)next;
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset,
          SM50_BINDING_INDEX_INDEX_BUFFER
      );
      set_render_offset(
          encoder, metal4, WMTRenderStageObject, body->draw_arguments_offset, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, body->parts)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndirect: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw_indirect *body = (const void *)next;
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->indirect_args_buffer, body->indirect_args_offset,
          SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      draw_mesh_indirect(
          encoder, metal4, body->dispatch_args_buffer, body->dispatch_args_offset,
          MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1), MTLSizeMake(32, 1, 1)
      );
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->imm_draw_arguments, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect *body = (const void *)next;
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset,
          SM50_BINDING_INDEX_INDEX_BUFFER
      );
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->indirect_args_buffer, body->indirect_args_offset,
          SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      draw_mesh_indirect(
          encoder, metal4, body->dispatch_args_buffer, body->dispatch_args_offset,
          MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1), MTLSizeMake(32, 1, 1)
      );
      set_render_buffer(
          encoder, metal4, WMTRenderStageObject, body->imm_draw_arguments, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS
      );
      break;
    }
    case WMTRenderCommandUpdateFence: {
      const struct wmtcmd_render_fence_op *body = (const void *)next;
      if (metal4)
        [(id<MTL4RenderCommandEncoder>)encoder updateFence:(id<MTLFence>)body->fence
                                        afterEncoderStages:(MTLStages)body->stages];
      else
        [encoder updateFence:(id<MTLFence>)body->fence afterStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandWaitForFence: {
      const struct wmtcmd_render_fence_op *body = (const void *)next;
      if (metal4)
        [(id<MTL4RenderCommandEncoder>)encoder waitForFence:(id<MTLFence>)body->fence
                                        beforeEncoderStages:(MTLStages)body->stages];
      else
        [encoder waitForFence:(id<MTLFence>)body->fence beforeStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandSetViewport: {
      const struct wmtcmd_render_setviewport *body = (const void *)next;
      union {
        struct WMTViewport src;
        MTLViewport dst;
      } u = {.src = body->viewport};
      [encoder setViewport:u.dst];
      break;
    }
    case WMTRenderCommandSetScissorRect: {
      const struct wmtcmd_render_setscissorrect *body = (const void *)next;
      union {
        struct WMTScissorRect src;
        MTLScissorRect dst;
      } u = {.src = body->scissor_rect};
      [encoder setScissorRect:u.dst];
      break;
    }
    case WMTRenderCommandDispatchThreadsPerTile: {
      const struct wmtcmd_render_dispatch_threads_per_tile *body = (const void *)next;
      [encoder dispatchThreadsPerTile:MTLSizeMake(body->width, body->height, 1)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBuffer: {
      const struct wmtcmd_render_executecommands *body = (const void *)next;
      use_allocation(metal4, body->indirect_command_buffer);
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBufferIndirect: {
      const struct wmtcmd_render_executecommands_indirect *body = (const void *)next;
      use_allocation(metal4, body->indirect_command_buffer);
      if (metal4)
        [(id<MTL4RenderCommandEncoder>)encoder
            executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                     indirectBuffer:metal4_address(metal4->owner, body->indirect_buffer) + body->indirect_buffer_offset];
      else
        [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                          indirectBuffer:(id<MTLBuffer>)body->indirect_buffer
                    indirectBufferOffset:body->indirect_buffer_offset];
      break;
    }
    }
  }
}

// MTL4ComputeCommandEncoder has no stage-in region; MTLIndirectComputeCommand retains this API. the parts of
// a command buffer take the commands of indirect command buffers it keeps, each twice the last
static void
API_AVAILABLE(macos(26.0)) metal4_dispatch_part(MullionMetal4Encoder *state, MTLRegion region, MTLSize group) {
  MullionMetal4Buffer *owner = state->owner;
  if (!owner->parts || owner->parts_used == owner->parts.size) {
    MTLIndirectCommandBufferDescriptor *desc = [[[MTLIndirectCommandBufferDescriptor alloc] init] autorelease];
    desc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
    desc.inheritBuffers = YES;
    desc.inheritPipelineState = YES;
    id<MTLIndirectCommandBuffer> commands =
        [owner->device newIndirectCommandBufferWithDescriptor:desc
                                              maxCommandCount:MAX(2 * owner->parts.size, 1)
                                                      options:MTLResourceStorageModeShared];
    if (!commands) {
      [owner fail:nil];
      return;
    }
    metal4_resident(owner, commands);
    [commands release];
    owner->parts = commands;
    owner->parts_used = 0;
  }
  id<MTLIndirectComputeCommand> command = [owner->parts indirectComputeCommandAtIndex:owner->parts_used];
  [command setStageInRegion:region];
  [command concurrentDispatchThreadgroups:region.size threadsPerThreadgroup:group];
  [(id<MTL4ComputeCommandEncoder>)state->encoder executeCommandsInBuffer:owner->parts
                                                               withRange:NSMakeRange(owner->parts_used++, 1)];
}

WMT_READER
read_compute_commands(
    id<MTLComputeCommandEncoder> encoder, MullionMetal4Encoder *metal4, const struct wmtcmd_base *next
) {
  // the encoder runs blits and acceleration structure builds as well (Metal4CommandBuffer)
  const MTLStages all = MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure;
  MTLSize threadgroup_size = metal4 ? metal4->threadgroup : MTLSizeMake(0, 0, 0);
  for (; stream_goes_on(metal4, next); next = next->next.ptr) {
    switch ((enum WMTComputeCommandType)next->type) {
    default:
      assert(!next->type && "unhandled compute command type");
      break;
    case WMTComputeCommandDispatch: {
      const struct wmtcmd_compute_dispatch *body = (const void *)next;
      // a grid with no groups runs nothing in Direct3D (D3D11.3 18.6.2), and Metal rejects it
      if (!body->size.width || !body->size.height || !body->size.depth)
        break;
      [encoder dispatchThreadgroups:metal_size(body->size) threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchPart: {
      const struct wmtcmd_compute_dispatch_part *body = (const void *)next;
      if (!body->size.width || !body->size.height || !body->size.depth)
        break;
      const MTLRegion region = {metal_origin(body->origin), metal_size(body->size)};
      const MTLSize group = metal_size(body->threadgroup_size);
      if (metal4) {
        metal4_dispatch_part(metal4, region, group);
        break;
      }
      [encoder setStageInRegion:region];
      [encoder dispatchThreadgroups:region.size threadsPerThreadgroup:group];
      // the origin is the encoder's: a dispatch that is not a part starts at none
      [encoder setStageInRegion:(MTLRegion){{0, 0, 0}, region.size}];
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      const struct wmtcmd_compute_dispatch *body = (const void *)next;
      [encoder dispatchThreads:metal_size(body->size) threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      const struct wmtcmd_compute_dispatch_indirect *body = (const void *)next;
      if (metal4)
        [(id<MTL4ComputeCommandEncoder>)encoder
            dispatchThreadgroupsWithIndirectBuffer:metal4_address(metal4->owner, body->indirect_args_buffer) +
                                                   body->indirect_args_offset
                             threadsPerThreadgroup:threadgroup_size];
      else
        [encoder dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                                   indirectBufferOffset:body->indirect_args_offset
                                  threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandSetLabel: {
      const struct wmtcmd_compute_setlabel *body = (const void *)next;
      encoder.label = (NSString *)body->label;
      break;
    }
    case WMTComputeCommandSetPSO: {
      const struct wmtcmd_compute_setpso *body = (const void *)next;
      [encoder setComputePipelineState:(id<MTLComputePipelineState>)body->pso];
      threadgroup_size = metal_size(body->threadgroup_size);
      if (metal4)
        metal4->threadgroup = threadgroup_size;
      use_allocation(metal4, body->pso);
      break;
    }
    case WMTComputeCommandSetScratch:
      use_scratch(metal4, ((const struct wmtcmd_compute_setbuffer *)next)->buffer);
      __attribute__((fallthrough));
    case WMTComputeCommandSetBuffer: {
      const struct wmtcmd_compute_setbuffer *body = (const void *)next;
      if (metal4)
        metal4_buffer(metal4, Metal4ComputeBinding, body->buffer, body->offset, body->index);
      else
        [encoder setBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetBufferOffset: {
      const struct wmtcmd_compute_setbufferoffset *body = (const void *)next;
      if (metal4)
        metal4_offset(metal4, Metal4ComputeBinding, body->offset, body->index);
      else
        [encoder setBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandUseResource: {
      const struct wmtcmd_compute_useresource *body = (const void *)next;
      if (metal4)
        use_allocation(metal4, body->resource);
      else
        [encoder useResource:(id<MTLResource>)body->resource usage:(MTLResourceUsage)body->usage];
      break;
    }
    case WMTComputeCommandSetBytes: {
      const struct wmtcmd_compute_setbytes *body = (const void *)next;
      if (metal4)
        metal4_bytes(metal4, Metal4ComputeBinding, body->bytes.ptr, body->length, body->index);
      else
        [encoder setBytes:body->bytes.ptr length:body->length atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetTexture: {
      const struct wmtcmd_compute_settexture *body = (const void *)next;
      if (metal4)
        metal4_texture(metal4, Metal4ComputeBinding, body->texture, body->index);
      else
        [encoder setTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetVisibleFunctionTable: {
      const struct wmtcmd_compute_setvisiblefunctiontable *body = (const void *)next;
      id<MTLVisibleFunctionTable> table = (id<MTLVisibleFunctionTable>)body->table;
      use_allocation(metal4, body->table);
      if (metal4)
        [metal4_table(metal4, Metal4ComputeBinding) setResource:[table gpuResourceID] atBufferIndex:body->index];
      else
        [encoder setVisibleFunctionTable:table atBufferIndex:body->index];
      break;
    }
    case WMTComputeCommandUpdateFence: {
      const struct wmtcmd_compute_fence_op *body = (const void *)next;
      if (metal4) {
        [(id<MTL4ComputeCommandEncoder>)encoder updateFence:(id<MTLFence>)body->fence afterEncoderStages:all];
        metal4->overlaps = true;
      } else {
        [encoder updateFence:(id<MTLFence>)body->fence];
      }
      break;
    }
    case WMTComputeCommandWaitForFence: {
      const struct wmtcmd_compute_fence_op *body = (const void *)next;
      if (metal4)
        [(id<MTL4ComputeCommandEncoder>)encoder waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:all];
      else
        [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTComputeCommandMemoryBarrier: {
      const struct wmtcmd_compute_memory_barrier *body = (const void *)next;
      if (metal4)
        [(id<MTL4ComputeCommandEncoder>)encoder
            barrierAfterEncoderStages:MTLStageDispatch
                  beforeEncoderStages:MTLStageDispatch
                    visibilityOptions:body->scope & WMTBarrierScopeAliases
                                          ? MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias
                                          : MTL4VisibilityOptionDevice];
      else
        [encoder memoryBarrierWithScope:(MTLBarrierScope)(body->scope & ~WMTBarrierScopeAliases)];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBuffer: {
      const struct wmtcmd_compute_executecommands *body = (const void *)next;
      use_allocation(metal4, body->indirect_command_buffer);
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBufferIndirect: {
      const struct wmtcmd_compute_executecommands_indirect *body = (const void *)next;
      use_allocation(metal4, body->indirect_command_buffer);
      if (metal4)
        [(id<MTL4ComputeCommandEncoder>)encoder
            executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                     indirectBuffer:metal4_address(metal4->owner, body->indirect_buffer) + body->indirect_buffer_offset];
      else
        [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                          indirectBuffer:(id<MTLBuffer>)body->indirect_buffer
                    indirectBufferOffset:body->indirect_buffer_offset];
      break;
    }
    }
  }
}

WMT_READER
read_blit_commands(id<MTLBlitCommandEncoder> encoder, MullionMetal4Encoder *metal4, const struct wmtcmd_base *next) {
  for (; stream_goes_on(metal4, next); next = next->next.ptr) {
    switch ((enum WMTBlitCommandType)next->type) {
    default:
      assert(!next->type && "unhandled blit command type");
      break;
    case WMTBlitCommandCopyFromBufferToScratch:
      use_scratch(metal4, ((const struct wmtcmd_blit_copy_from_buffer_to_buffer *)next)->dst);
      __attribute__((fallthrough));
    case WMTBlitCommandCopyFromBufferToBuffer: {
      const struct wmtcmd_blit_copy_from_buffer_to_buffer *body = (const void *)next;
      use_allocation(metal4, body->dst);
      use_allocation(metal4, body->src);
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
                     toBuffer:(id<MTLBuffer>)body->dst
            destinationOffset:body->dst_offset
                         size:body->copy_length];
      break;
    }
    case WMTBlitCommandCopyFromScratchToTexture:
      use_scratch(metal4, ((const struct wmtcmd_blit_copy_from_buffer_to_texture *)next)->src);
      __attribute__((fallthrough));
    case WMTBlitCommandCopyFromBufferToTexture: {
      const struct wmtcmd_blit_copy_from_buffer_to_texture *body = (const void *)next;
      use_allocation(metal4, body->dst);
      use_allocation(metal4, body->src);
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
            sourceBytesPerRow:body->bytes_per_row
          sourceBytesPerImage:body->bytes_per_image
                   sourceSize:metal_size(body->size)
                    toTexture:(id<MTLTexture>)body->dst
             destinationSlice:body->slice
             destinationLevel:body->level
            destinationOrigin:metal_origin(body->origin)
                      options:(MTLBlitOption)body->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToScratch:
      use_scratch(metal4, ((const struct wmtcmd_blit_copy_from_texture_to_buffer *)next)->dst);
      __attribute__((fallthrough));
    case WMTBlitCommandCopyFromTextureToBuffer: {
      const struct wmtcmd_blit_copy_from_texture_to_buffer *body = (const void *)next;
      use_allocation(metal4, body->dst);
      use_allocation(metal4, body->src);
      [encoder copyFromTexture:(id<MTLTexture>)body->src
                       sourceSlice:body->slice
                       sourceLevel:body->level
                      sourceOrigin:metal_origin(body->origin)
                        sourceSize:metal_size(body->size)
                          toBuffer:(id<MTLBuffer>)body->dst
                 destinationOffset:body->offset
            destinationBytesPerRow:body->bytes_per_row
          destinationBytesPerImage:body->bytes_per_image
                           options:(MTLBlitOption)body->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToTexture: {
      const struct wmtcmd_blit_copy_from_texture_to_texture *body = (const void *)next;
      use_allocation(metal4, body->dst);
      use_allocation(metal4, body->src);
      [encoder copyFromTexture:(id<MTLTexture>)body->src
                   sourceSlice:body->src_slice
                   sourceLevel:body->src_level
                  sourceOrigin:metal_origin(body->src_origin)
                    sourceSize:metal_size(body->src_size)
                     toTexture:(id<MTLTexture>)body->dst
              destinationSlice:body->dst_slice
              destinationLevel:body->dst_level
             destinationOrigin:metal_origin(body->dst_origin)];
      break;
    }
    case WMTBlitCommandGenerateMipmaps: {
      const struct wmtcmd_blit_generate_mipmaps *body = (const void *)next;
      use_allocation(metal4, body->texture);
      [encoder generateMipmapsForTexture:(id<MTLTexture>)body->texture];
      break;
    }
    case WMTBlitCommandUpdateFence: {
      const struct wmtcmd_blit_fence_op *body = (const void *)next;
      if (metal4)
        [(id<MTL4ComputeCommandEncoder>)encoder updateFence:(id<MTLFence>)body->fence afterEncoderStages:MTLStageBlit];
      else
        [encoder updateFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandWaitForFence: {
      const struct wmtcmd_blit_fence_op *body = (const void *)next;
      if (metal4)
        [(id<MTL4ComputeCommandEncoder>)encoder waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:MTLStageBlit];
      else
        [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandFillBuffer: {
      const struct wmtcmd_blit_fillbuffer *body = (const void *)next;
      use_allocation(metal4, body->buffer);
      [encoder fillBuffer:(id<MTLBuffer>)body->buffer range:NSMakeRange(body->offset, body->length) value:body->value];
      break;
    }
    case WMTBlitCommandResolveCounters: {
      const struct wmtcmd_blit_resolvecounters *body = (const void *)next;
      assert(!metal4 && "Metal 4 resolves a counter heap from its command buffer");
      [encoder resolveCounters:(id<MTLCounterSampleBuffer>)body->sample_buffer
                       inRange:NSMakeRange(body->start, body->len)
             destinationBuffer:(id<MTLBuffer>)body->dst_buffer
             destinationOffset:body->dst_offset];
      break;
    }
    case WMTBlitCommandResetCommandsInBuffer: {
      const struct wmtcmd_blit_resetcommands *body = (const void *)next;
      use_allocation(metal4, body->indirect_command_buffer);
      [encoder resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                           withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTBlitCommandCopyTexture: {
      const struct wmtcmd_blit_copy_texture *body = (const void *)next;
      use_allocation(metal4, body->dst);
      use_allocation(metal4, body->src);
      [encoder copyFromTexture:(id<MTLTexture>)body->src toTexture:(id<MTLTexture>)body->dst];
      break;
    }
    }
    if (metal4)
      [(id<MTL4ComputeCommandEncoder>)encoder barrierAfterEncoderStages:MTLStageBlit
                                                    beforeEncoderStages:MTLStageBlit
                                                      visibilityOptions:MTL4VisibilityOptionDevice];
  }
}

WMT_READER
read_acceleration_commands(
    id<MTLAccelerationStructureCommandEncoder> encoder, MullionMetal4Encoder *metal4, const struct wmtcmd_base *next
) {
  id<MTL4ComputeCommandEncoder> encoder4 = (id<MTL4ComputeCommandEncoder>)encoder;
  for (; stream_goes_on(metal4, next); next = next->next.ptr) {
    @autoreleasepool {
      switch ((enum WMTAccelerationStructureCommandType)next->type) {
      default:
        assert(!next->type && "unhandled acceleration structure command type");
        break;
      case WMTAccelerationStructureCommandBuild: {
        const struct wmtcmd_accelerationstructure_build *body = (const void *)next;
        id<MTLAccelerationStructure> src = (id<MTLAccelerationStructure>)body->src,
                                     dst = (id<MTLAccelerationStructure>)body->dst;
        if (metal4) {
          use_allocation(metal4, body->dst);
          use_allocation(metal4, body->src);
          if (body->scratch)
            use_scratch(metal4, body->scratch);
          MTL4AccelerationStructureDescriptor *desc = metal4_structure_descriptor(metal4->owner, &body->info);
          MTL4BufferRange scratch = metal4_range(metal4->owner, body->scratch, body->scratch_offset);
          if (src)
            [encoder4 refitAccelerationStructure:src descriptor:desc destination:dst scratchBuffer:scratch];
          else
            [encoder4 buildAccelerationStructure:dst descriptor:desc scratchBuffer:scratch];
          break;
        }
        MTLAccelerationStructureDescriptor *desc = acceleration_structure_descriptor(&body->info);
        id<MTLBuffer> scratch = (id<MTLBuffer>)body->scratch;
        if (src)
          [encoder refitAccelerationStructure:src
                                   descriptor:desc
                                  destination:dst
                                scratchBuffer:scratch
                          scratchBufferOffset:body->scratch_offset];
        else
          [encoder buildAccelerationStructure:dst
                                   descriptor:desc
                                scratchBuffer:scratch
                          scratchBufferOffset:body->scratch_offset];
        break;
      }
      case WMTAccelerationStructureCommandCopy: {
        const struct wmtcmd_accelerationstructure_copy *body = (const void *)next;
        use_allocation(metal4, body->dst);
        use_allocation(metal4, body->src);
        [encoder copyAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                   toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandCopyAndCompact: {
        const struct wmtcmd_accelerationstructure_copy *body = (const void *)next;
        use_allocation(metal4, body->dst);
        use_allocation(metal4, body->src);
        [encoder copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                             toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandWriteCompactedSize: {
        const struct wmtcmd_accelerationstructure_write_compacted_size *body = (const void *)next;
        id<MTLAccelerationStructure> structure = (id<MTLAccelerationStructure>)body->structure;
        use_allocation(metal4, body->structure);
        if (metal4)
          [encoder4 writeCompactedAccelerationStructureSize:structure
                                                   toBuffer:metal4_range(metal4->owner, body->buffer, body->offset)];
        else
          [encoder writeCompactedAccelerationStructureSize:structure
                                                  toBuffer:(id<MTLBuffer>)body->buffer
                                                    offset:body->offset
                                              sizeDataType:MTLDataTypeULong];
        break;
      }
      case WMTAccelerationStructureCommandWaitForFence: {
        const struct wmtcmd_accelerationstructure_fence_op *body = (const void *)next;
        if (metal4)
          [encoder4 waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:MTLStageAccelerationStructure];
        else
          [encoder waitForFence:(id<MTLFence>)body->fence];
        break;
      }
      case WMTAccelerationStructureCommandUpdateFence: {
        const struct wmtcmd_accelerationstructure_fence_op *body = (const void *)next;
        if (metal4)
          [encoder4 updateFence:(id<MTLFence>)body->fence afterEncoderStages:MTLStageAccelerationStructure];
        else
          [encoder updateFence:(id<MTLFence>)body->fence];
        break;
      }
      }
    }
    if (metal4)
      [encoder4 barrierAfterEncoderStages:MTLStageAccelerationStructure
                      beforeEncoderStages:MTLStageAccelerationStructure
                        visibilityOptions:MTL4VisibilityOptionDevice];
  }
}

static void
unix_MTLRenderCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  read_render_commands((id<MTLRenderCommandEncoder>)encoder, nil, head);
}

static void
unix_MTLComputeCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  read_compute_commands((id<MTLComputeCommandEncoder>)encoder, nil, head);
}

static void
unix_MTLBlitCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  read_blit_commands((id<MTLBlitCommandEncoder>)encoder, nil, head);
}

static void
unix_MTLAccelerationStructureCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  read_acceleration_commands((id<MTLAccelerationStructureCommandEncoder>)encoder, nil, head);
}

static void
unix_MTL4CommandEncoder_encodeCommands(obj_handle_t encoder, enum WMTMetal4Stream kind, const struct wmtcmd_base *head) {
  MullionMetal4Encoder *state = (MullionMetal4Encoder *)encoder;
  if (!state)
    return;
  switch (kind) {
  case WMTMetal4Render:
    read_render_commands((id<MTLRenderCommandEncoder>)state->encoder, state, head);
    break;
  case WMTMetal4Compute:
    read_compute_commands((id<MTLComputeCommandEncoder>)state->encoder, state, head);
    break;
  case WMTMetal4Blit:
    read_blit_commands((id<MTLBlitCommandEncoder>)state->encoder, state, head);
    break;
  case WMTMetal4AccelerationStructure:
    read_acceleration_commands((id<MTLAccelerationStructureCommandEncoder>)state->encoder, state, head);
    break;
  default:
    assert(false && "invalid Metal 4 stream");
    break;
  }
}

#pragma clang diagnostic pop
#undef WMT_READER

static void
unix_MTLCommandBuffer_encodeRenderPass(
    obj_handle_t buffer, const struct WMTRenderPassInfo *render, struct WMTSampleBufferAttachmentInfo *samples,
    const struct wmtcmd_render_nop *commands, obj_handle_t update
) {
  obj_handle_t encoder = renderCommandEncoder(buffer, render, samples);
  unix_MTLRenderCommandEncoder_encodeCommands(encoder, (const struct wmtcmd_base *)commands);
  if (update)
    [(id<MTLRenderCommandEncoder>)encoder updateFence:(id<MTLFence>)update afterStages:MTLRenderStageFragment];
  [(id<MTLRenderCommandEncoder>)encoder endEncoding];
}

static void
unix_MTL4CommandBuffer_encodeRenderPass(
    obj_handle_t buffer, const struct WMTRenderPassInfo *render, struct WMTSampleBufferAttachmentInfo *samples,
    const struct wmtcmd_render_nop *commands, obj_handle_t update
) {
  obj_handle_t encoder = unix_MTL4CommandBuffer_encoder(buffer, WMTMetal4Render, render, samples);
  unix_MTL4CommandEncoder_encodeCommands(encoder, WMTMetal4Render, (const struct wmtcmd_base *)commands);
  // the recorded list can be executing on another queue. leave its tail where it is.
  if (update) {
    struct wmtcmd_render_fence_op fence_op = {
        .type = WMTRenderCommandUpdateFence, .fence = update, .stages = WMTRenderStageFragment
    };
    unix_MTL4CommandEncoder_encodeCommands(encoder, WMTMetal4Render, (const struct wmtcmd_base *)&fence_op);
  }
  unix_MTL4CommandEncoder_endEncoding(encoder, false);
}

static void
unix_MTLCommandBuffer_encodeComputePass(struct WMTComputePassInfo *pass) {
  const struct WMTConstMemoryPointer *heads = pass->heads.ptr;
  id<MTLCommandBuffer> buffer = (id<MTLCommandBuffer>)pass->buffer;
  id<MTLCommandEncoder> encoder;
  const bool copy = pass->type == WMTBlitPass;
  if (copy) {
    if (pass->samples.ptr) {
      encoder = (id<MTLBlitCommandEncoder>)unix_MTLCommandBuffer_blitCommandEncoderWithSampleBuffers(
          pass->buffer, pass->samples.ptr, 1
      );
    } else {
      encoder = [buffer blitCommandEncoder];
    }
  } else {
    bool concurrent = pass->type == WMTConcurrentCompute;
    if (pass->samples.ptr) {
      encoder = (id<MTLComputeCommandEncoder>)unix_MTLCommandBuffer_sampledCommandEncoder(
          pass->buffer, concurrent ? WMTSampledConcurrentCompute : WMTSampledCompute, pass->samples.ptr, NULL
      );
    } else {
      encoder = [buffer computeCommandEncoderWithDispatchType:concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial];
    }
  }
  for (uint32_t i = 0; i < pass->count; ++i) {
    if (copy)
      unix_MTLBlitCommandEncoder_encodeCommands((obj_handle_t)encoder, heads[i].ptr);
    else
      unix_MTLComputeCommandEncoder_encodeCommands((obj_handle_t)encoder, heads[i].ptr);
  }
  [encoder endEncoding];
}

static void
unix_MTL4CommandBuffer_encodeComputePass(
    obj_handle_t buffer, struct WMTSampleBufferAttachmentInfo *samples, const struct WMTConstMemoryPointer *heads,
    const uint32_t *kinds, uint32_t count, bool segment
) {
  obj_handle_t encoder = unix_MTL4CommandBuffer_encoder(buffer, WMTMetal4Compute, NULL, samples);
  for (uint32_t i = 0; i < count; i++)
    unix_MTL4CommandEncoder_encodeCommands(encoder, kinds[i], heads[i].ptr);
  unix_MTL4CommandEncoder_endEncoding(encoder, segment);
}

#define WMT_UNPACK_VAL(type, name) _p->name
#define WMT_UNPACK_PTR(type, name) ((type)(uintptr_t)_p->name)
#define WMT_UNPACK_EMPTY

#define WMT_UNPACK_R(name, ret, params)                                                                                \
  static NTSTATUS _##name(void *obj) {                                                                                 \
    struct wmt_call_##name *_p = obj;                                                                                  \
    _p->_ret = unix_##name(WMT_MAP(WMT_UNPACK_, WMT_COMMA, params));                                                   \
    return STATUS_SUCCESS;                                                                                             \
  }
#define WMT_UNPACK_D(name, params)                                                                                     \
  static NTSTATUS _##name(void *obj) {                                                                                 \
    struct wmt_call_##name *_p = obj;                                                                                  \
    (void)_p;                                                                                                          \
    unix_##name(WMT_MAP(WMT_UNPACK_, WMT_COMMA, params));                                                              \
    return STATUS_SUCCESS;                                                                                             \
  }
#define WMT_UNPACK_NONE(name)

WMT_UNIX_CALLS(WMT_UNPACK_R, WMT_UNPACK_D, WMT_UNPACK_NONE, WMT_UNPACK_NONE)

#undef WMT_UNPACK_R
#undef WMT_UNPACK_D
#undef WMT_UNPACK_NONE

#define WMT_UNIX_FUNC(name, ...) &_##name,
#define WMT_UNIX_THUNK(name) &thunk_##name,
const void *__wine_unix_call_funcs[] = {
    WMT_UNIX_CALLS(WMT_UNIX_FUNC, WMT_UNIX_FUNC, WMT_UNIX_FUNC, WMT_UNIX_THUNK)
};

#ifndef MULLION_NATIVE
#define thunk32_SM50Destroy thunk_SM50Destroy
#define thunk32_SM50DestroyBitcode thunk_SM50DestroyBitcode
#define thunk32_SM50FreeError thunk_SM50FreeError
#define WMT_UNIX_THUNK32(name) &thunk32_##name,
const void *__wine_unix_call_wow64_funcs[] = {
    WMT_UNIX_CALLS(WMT_UNIX_FUNC, WMT_UNIX_FUNC, WMT_UNIX_FUNC, WMT_UNIX_THUNK32)
};
#endif
