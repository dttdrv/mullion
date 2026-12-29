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
// a call that makes an object returns it retained, and drains what Metal autoreleased while making it: the calling
// thread may have no pool, and then all of that, a texture's validation records with the texture among them, leaks
#define CREATES(name)                                                                                                \
  name##_made(void *obj);                                                                                            \
  static NTSTATUS name(void *obj) {                                                                                  \
    @autoreleasepool {                                                                                               \
      return name##_made(obj);                                                                                       \
    }                                                                                                                \
  }                                                                                                                  \
  static NTSTATUS name##_made

void
execute_on_main(dispatch_block_t block) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), block);
  }
}

static NTSTATUS
_NSObject_retain(NSObject **obj) {
  [*obj retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSObject_release(NSObject **obj) {
  [*obj release];
  return STATUS_SUCCESS;
}

// MULLION_D3D12_GPU_ERRORS, or MULLION_TRACE_GPU=heavy as the process's trace calls say (_WMTTraceWrite): the error of
// a command buffer the GPU failed lists its encoders and what became of each
static bool encoder_errors;

__attribute__((constructor)) static void
init_encoder_errors(void) {
  encoder_errors = getenv("MULLION_D3D12_GPU_ERRORS") || getenv("DXMT_D3D12_GPU_ERRORS");
}

static NTSTATUS
_MTLCopyAllDevices(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  params->ret = (obj_handle_t)MTLCopyAllDevices();
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_getCString(void *obj) {
  struct unixcall_nsstring_getcstring *params = obj;
  params->ret = (uint32_t)[(NSString *)params->str getCString:(char *)params->buffer_ptr
                                                    maxLength:params->max_length
                                                     encoding:params->encoding];
  return STATUS_SUCCESS;
}

// MULLION_SHADER_LOG=1 gives every command queue a log state (macOS 15 on), which hands what the GPU logs while it
// runs a command buffer's shaders (os_log in a shader, and shader validation's reports under MTL_SHADER_VALIDATION=1)
// to Mullion's stderr as it comes ("mullion: shader log: <message>"). one
// state per device, of 1 MB, which Metal fills between command buffers. Metal 4's queues take it per command buffer,
// so their command buffers have none
static id<MTLLogState>
queue_log_state(id<MTLDevice> device) API_AVAILABLE(macos(15.0)) {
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

static NTSTATUS
CREATES(_MTLDevice_newCommandQueue)(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->handle;
  if (@available(macOS 15.0, *)) {
    id<MTLLogState> log = queue_log_state(device);
    if (log) {
      MTLCommandQueueDescriptor *desc = [[MTLCommandQueueDescriptor alloc] init];
      desc.maxCommandBufferCount = params->arg;
      desc.logState = log;
      params->ret = (obj_handle_t)[device newCommandQueueWithDescriptor:desc];
      [desc release];
      return STATUS_SUCCESS;
    }
  }
  params->ret = (obj_handle_t)[device newCommandQueueWithMaxCommandBufferCount:params->arg];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandQueue_commandBuffer(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  if (__atomic_load_n(&encoder_errors, __ATOMIC_RELAXED)) {
    MTLCommandBufferDescriptor *descriptor = [[[MTLCommandBufferDescriptor alloc] init] autorelease];
    descriptor.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
    params->ret = (obj_handle_t)[(id<MTLCommandQueue>)params->handle commandBufferWithDescriptor:descriptor];
    return STATUS_SUCCESS;
  }
  params->ret = (obj_handle_t)[(id<MTLCommandQueue>)params->handle commandBuffer];
  return STATUS_SUCCESS;
}

static void
commit_signaling(const struct unixcall_generic_obj_obj_uint64_noret *params) {
  id<MTLCommandBuffer> commands = (id<MTLCommandBuffer>)params->handle;
  id<MTLSharedEvent> event = (id<MTLSharedEvent>)params->arg0;
  [commands encodeSignalEvent:event value:params->arg1];
  // a failed buffer may never reach the signal. unblock every queue, including those waiting behind a fence.
  [commands addCompletedHandler:^(id<MTLCommandBuffer> completed) {
    if (completed.status == MTLCommandBufferStatusError) {
      event.signaledValue = UINT64_MAX;
      NSLog(@"[Mullion] target initialization failed: %@", completed.error);
    }
  }];
  [commands commit];
}

static NTSTATUS
_MTLCommandBuffer_waitUntilSignaled(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *params = obj;
  id<MTLCommandBuffer> buffer = (id<MTLCommandBuffer>)params->handle;
  // the buffer signals the event after its work, which a failed buffer may never reach: its status ends the wait then.
  // what the work wrote is visible to the CPU at the signal, as at a GPU wait for it (Metal, Resource synchronization:
  // events), before Metal calls the buffer completed
  // a buffer that fails before its signal ends the wait within a few milliseconds; a long one costs a status read each
  while (![(id<MTLSharedEvent>)params->arg0 waitUntilSignaledValue:params->arg1 timeoutMS:4])
    if ([buffer status] >= MTLCommandBufferStatusCompleted)
      break;
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newSharedEvent)(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newSharedEvent];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newBuffer)(void *obj) {
  struct unixcall_mtldevice_newbuffer *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTBufferInfo *info = params->info.ptr;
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
  params->ret = (obj_handle_t)buffer;
  info->gpu_address = [buffer gpuAddress];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newSamplerState)(void *obj) {
  struct unixcall_mtldevice_newsamplerstate *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTSamplerInfo *info = params->info.ptr;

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
  params->ret = (obj_handle_t)sampler;
  [sampler_desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newDepthStencilState)(void *obj) {
  struct unixcall_mtldevice_newdepthstencilstate *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  const struct WMTDepthStencilInfo *info = params->info.ptr;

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

  params->ret = (obj_handle_t)[device newDepthStencilStateWithDescriptor:desc];
  [desc release];
  return STATUS_SUCCESS;
}

MTLPixelFormat to_metal_pixel_format(enum WMTPixelFormat format) {
  return (MTLPixelFormat)ORIGINAL_FORMAT(format);
}

static dispatch_data_t
take_bitcode(sm50_bitcode_t bitcode) {
  struct SM50_COMPILED_BITCODE bytes;
  SM50GetCompiledBitcode(bitcode, &bytes);
  // the default destructor copies the bytes before returning, even if the library later fails to load.
  dispatch_data_t data = dispatch_data_create(bytes.Data, bytes.Size, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  SM50DestroyBitcode(bitcode);
  return data;
}

// the caller checks the value again on early return, including memory pressure and interrupted waits.
static void
wait_for_cpu_value(void *address, uint64_t value) {
  if (os_sync_wait_on_address(address, value, sizeof(value), OS_SYNC_WAIT_ON_ADDRESS_NONE) < 0 &&
      errno != EINTR && errno != EFAULT && errno != ENOMEM)
    perror("mullion: os_sync_wait_on_address");
}

static void
wake_cpu_waiters(void *address) {
  if (os_sync_wake_by_address_all(address, sizeof(uint64_t), OS_SYNC_WAKE_BY_ADDRESS_NONE) < 0 && errno != ENOENT)
    perror("mullion: os_sync_wake_by_address_all");
}

void cache_index_archive(const struct unixcall_generic_index_archive *params);
static void metal4_render_pass(const struct unixcall_generic_metal4_render_pass *params);

static void metal4_age_pools(id queue, bool drain);
static void metal4_commit_and_signal(obj_handle_t handle);
static struct WMTMetal4Segment metal4_commit_segment(obj_handle_t buffer);

#define WMT_UNPACK_GET(name, type, block, parameters, inputs, unix)                                                    \
  static NTSTATUS _##name(void *obj) {                                                                                 \
    struct unixcall_generic_##block *params = obj;                                                                     \
    params->ret = (__typeof__(params->ret))(unix);                                                                     \
    return STATUS_SUCCESS;                                                                                             \
  }
#define WMT_UNPACK_DO(name, block, parameters, inputs, unix)                                                           \
  static NTSTATUS _##name(void *obj) {                                                                                 \
    struct unixcall_generic_##block *params = obj;                                                                     \
    unix;                                                                                                              \
    return STATUS_SUCCESS;                                                                                             \
  }
#define WMT_UNPACK_NONE(name)
WMT_UNIX_CALLS(WMT_UNPACK_NONE, WMT_UNPACK_NONE, WMT_UNPACK_GET, WMT_UNPACK_DO)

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

static NTSTATUS
CREATES(_MTLDevice_newTexture)(void *obj) {
  struct unixcall_mtldevice_newtexture *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTTextureInfo *info = params->info.ptr;
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);

  id<MTLTexture> ret = [device newTextureWithDescriptor:desc];
  params->ret = (obj_handle_t)ret;
  info->gpu_resource_id = [ret gpuResourceID]._impl;
  info->mach_port = 0;

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLBuffer_newTexture)(void *obj) {
  struct unixcall_mtlbuffer_newtexture *params = obj;
  id<MTLBuffer> buffer = (id<MTLBuffer>)params->buffer;
  struct WMTTextureInfo *info = params->info.ptr;
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);

  id<MTLTexture> ret = [buffer newTextureWithDescriptor:desc offset:params->offset bytesPerRow:params->bytes_per_row];
  params->ret = (obj_handle_t)ret;
  info->gpu_resource_id = [ret gpuResourceID]._impl;
  info->mach_port = 0;

  [desc release];
  return STATUS_SUCCESS;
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

static NTSTATUS
CREATES(_MTLTexture_newTextureView)(void *obj) {
  struct unixcall_mtltexture_newtextureview *params = obj;
  id<MTLTexture> texture = (id<MTLTexture>)params->texture;

  id<MTLTexture> ret = [texture
      newTextureViewWithPixelFormat:to_metal_pixel_format(params->format)
                        textureType:(MTLTextureType)params->texture_type
                             levels:NSMakeRange(params->level_start, params->level_count)
                             slices:NSMakeRange(params->slice_start, params->slice_count)
                            swizzle:to_metal_swizzle(params->swizzle, params->format)];
  params->ret = (obj_handle_t)ret;
  params->gpu_resource_id = [ret gpuResourceID]._impl;
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newLibrary)(void *obj) {
  struct unixcall_mtldevice_newlibrary *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  NSError *err = NULL;
  params->ret_library = (obj_handle_t)[device newLibraryWithData:(dispatch_data_t)params->data error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLLibrary_newFunction)(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  id<MTLLibrary> library = (id<MTLLibrary>)params->handle;
  NSString *name = [[NSString alloc] initWithCString:(char *)params->arg encoding:NSUTF8StringEncoding];
  params->ret = (obj_handle_t)[library newFunctionWithName:name];
  [name release];
  return STATUS_SUCCESS;
}

// what a pipeline made with keep_for_binary_archive is made of, kept on it until it is added to an archive
// (_MTLBinaryArchive_add)
static char archive_descriptor;

static NTSTATUS
CREATES(_MTLDevice_newComputePipelineState)(void *obj) {
  struct unixcall_mtldevice_newcomputepso *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  const struct WMTComputePipelineInfo *info = params->info.ptr;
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
  if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
    descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                    count:info->num_binary_archives_for_lookup];
  MTLPipelineOption options =
      info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  params->ret_pso =
      (obj_handle_t)[device newComputePipelineStateWithDescriptor:descriptor options:options reflection:nil error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  if (params->ret_pso && info->keep_for_binary_archive)
    objc_setAssociatedObject((id)params->ret_pso, &archive_descriptor, descriptor, OBJC_ASSOCIATION_RETAIN);
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_computeCommandEncoder(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLCommandBuffer>)params->handle
      computeCommandEncoderWithDispatchType:params->arg ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial];
  return STATUS_SUCCESS;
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

// whether a render pass samples both ends of both its stages, vertex then fragment: four indices from its start. a
// pass sampled only at its end has a start of MTLCounterDontSample, which no count is taken from: as a number it is
// all ones, and index 2 would be four from it
static bool
SamplesVertexStage(const struct WMTSampleBufferAttachmentInfo *sample) {
  return sample->start_of_encoder_sample_index != MTLCounterDontSample &&
         sample->end_of_encoder_sample_index - sample->start_of_encoder_sample_index + 1 == WMTRenderTimestampSamples;
}

static NTSTATUS
renderCommandEncoder(void *obj, const struct WMTSampleBufferAttachmentInfo *sample) {
  struct unixcall_generic_obj_uint64_obj_ret *params = obj;
  struct WMTRenderPassInfo *info = (struct WMTRenderPassInfo *)params->arg;
  MTLRenderPassDescriptor *descriptor = [[MTLRenderPassDescriptor alloc] init];
  wmt_fill_render_pass_color_attachments(descriptor, info);

  if (info->depth.texture) {
    descriptor.depthAttachment.clearDepth = info->depth.clear_depth;
    descriptor.depthAttachment.depthPlane = info->depth.depth_plane;
    descriptor.depthAttachment.level = info->depth.level;
    descriptor.depthAttachment.slice = info->depth.slice;
    descriptor.depthAttachment.texture = (id<MTLTexture>)info->depth.texture;
    descriptor.depthAttachment.loadAction = (MTLLoadAction)info->depth.load_action;
    descriptor.depthAttachment.storeAction = (MTLStoreAction)info->depth.store_action;
  }

  if (info->stencil.texture) {
    descriptor.stencilAttachment.clearStencil = info->stencil.clear_stencil;
    descriptor.stencilAttachment.depthPlane = info->stencil.depth_plane;
    descriptor.stencilAttachment.level = info->stencil.level;
    descriptor.stencilAttachment.slice = info->stencil.slice;
    descriptor.stencilAttachment.texture = (id<MTLTexture>)info->stencil.texture;
    descriptor.stencilAttachment.loadAction = (MTLLoadAction)info->stencil.load_action;
    descriptor.stencilAttachment.storeAction = (MTLStoreAction)info->stencil.store_action;
  }

  descriptor.defaultRasterSampleCount = info->default_raster_sample_count;
  descriptor.renderTargetArrayLength = info->render_target_array_length;
  descriptor.renderTargetHeight = info->render_target_height;
  descriptor.renderTargetWidth = info->render_target_width;
  descriptor.visibilityResultBuffer = (id<MTLBuffer>)info->visibility_buffer;
  // before macOS 26 a pass stores its counts, and a GPU that starts the pass over loses those before
  if (info->visibility_accumulate) {
    if (@available(macOS 26.0, *))
      descriptor.visibilityResultType = MTLVisibilityResultTypeAccumulate;
  }

  sample_positions(descriptor, info);

  if (info->tile_height && info->tile_width) {
    descriptor.tileWidth = info->tile_width;
    descriptor.tileHeight = info->tile_height;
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
  params->ret = (obj_handle_t)[(id<MTLCommandBuffer>)params->handle renderCommandEncoderWithDescriptor:descriptor];

  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_renderCommandEncoder(void *obj) {
  return renderCommandEncoder(obj, NULL);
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

static NTSTATUS
CREATES(_MTLDevice_newRenderPipelineState)(void *obj) {
  struct unixcall_mtldevice_newrenderpso *params = obj;
  const struct WMTRenderPipelineInfo *info = params->info.ptr;
  MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];

  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->colors[i].pixel_format);
    descriptor.colorAttachments[i].blendingEnabled = info->colors[i].blending_enabled;
    descriptor.colorAttachments[i].writeMask = (MTLColorWriteMask)info->colors[i].write_mask;

    descriptor.colorAttachments[i].alphaBlendOperation = (MTLBlendOperation)info->colors[i].alpha_blend_operation;
    descriptor.colorAttachments[i].rgbBlendOperation = (MTLBlendOperation)info->colors[i].rgb_blend_operation;

    descriptor.colorAttachments[i].sourceRGBBlendFactor = (MTLBlendFactor)info->colors[i].src_rgb_blend_factor;
    descriptor.colorAttachments[i].sourceAlphaBlendFactor = (MTLBlendFactor)info->colors[i].src_alpha_blend_factor;
    descriptor.colorAttachments[i].destinationRGBBlendFactor = (MTLBlendFactor)info->colors[i].dst_rgb_blend_factor;
    descriptor.colorAttachments[i].destinationAlphaBlendFactor = (MTLBlendFactor)info->colors[i].dst_alpha_blend_factor;
  }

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

  if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
    descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                    count:info->num_binary_archives_for_lookup];
  NSError *err = NULL;
  MTLPipelineOption options =
      info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithDescriptor:descriptor
                                                                                              options:options
                                                                                           reflection:nil
                                                                                                error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  if (params->ret_pso && info->keep_for_binary_archive)
    objc_setAssociatedObject((id)params->ret_pso, &archive_descriptor, descriptor, OBJC_ASSOCIATION_RETAIN);
  [descriptor release];
  return STATUS_SUCCESS;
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

static NTSTATUS
CREATES(_MTLDevice_newMeshRenderPipelineState)(void *obj) {
  struct unixcall_mtldevice_newmeshrenderpso *params = obj;
  const struct WMTMeshRenderPipelineInfo *info = params->info.ptr;
  MTLMeshRenderPipelineDescriptor *descriptor = [[MTLMeshRenderPipelineDescriptor alloc] init];

  for (unsigned i = 0; i < 8; i++) {
    descriptor.colorAttachments[i].pixelFormat = to_metal_pixel_format(info->colors[i].pixel_format);
    descriptor.colorAttachments[i].blendingEnabled = info->colors[i].blending_enabled;
    descriptor.colorAttachments[i].writeMask = (MTLColorWriteMask)info->colors[i].write_mask;

    descriptor.colorAttachments[i].alphaBlendOperation = (MTLBlendOperation)info->colors[i].alpha_blend_operation;
    descriptor.colorAttachments[i].rgbBlendOperation = (MTLBlendOperation)info->colors[i].rgb_blend_operation;

    descriptor.colorAttachments[i].sourceRGBBlendFactor = (MTLBlendFactor)info->colors[i].src_rgb_blend_factor;
    descriptor.colorAttachments[i].sourceAlphaBlendFactor = (MTLBlendFactor)info->colors[i].src_alpha_blend_factor;
    descriptor.colorAttachments[i].destinationRGBBlendFactor = (MTLBlendFactor)info->colors[i].dst_rgb_blend_factor;
    descriptor.colorAttachments[i].destinationAlphaBlendFactor = (MTLBlendFactor)info->colors[i].dst_alpha_blend_factor;
  }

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
    descriptor.fragmentFunction = empty_fragment_function((id<MTLDevice>)params->device);
  descriptor.payloadMemoryLength = info->payload_memory_length;

  descriptor.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->mesh_tgsize_is_multiple_of_sgwidth;
  descriptor.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = info->object_tgsize_is_multiple_of_sgwidth;
  descriptor.supportIndirectCommandBuffers = info->support_indirect_command_buffers;

  MTLPipelineOption options = MTLPipelineOptionNone;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
      descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                      count:info->num_binary_archives_for_lookup];
    options = info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  }
#endif
  NSError *err = NULL;
  params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithMeshDescriptor:descriptor
                                                                                                  options:options
                                                                                               reflection:nil
                                                                                                    error:&err];
  params->ret_error = (obj_handle_t)[err retain];
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (params->ret_pso && info->keep_for_binary_archive)
      objc_setAssociatedObject((id)params->ret_pso, &archive_descriptor, descriptor, OBJC_ASSOCIATION_RETAIN);
  }
#endif
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBlitCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  id<MTLBlitCommandEncoder> encoder = (id<MTLBlitCommandEncoder>)params->encoder;
  while (next) {
    switch ((enum WMTBlitCommandType)next->type) {
    default:
      assert(!next->type && "unhandled blit command type");
      break;
    case WMTBlitCommandCopyFromBufferToScratch:
    case WMTBlitCommandCopyFromBufferToBuffer: {
      struct wmtcmd_blit_copy_from_buffer_to_buffer *body = (struct wmtcmd_blit_copy_from_buffer_to_buffer *)next;
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
                     toBuffer:(id<MTLBuffer>)body->dst
            destinationOffset:body->dst_offset
                         size:body->copy_length];
      break;
    }
    case WMTBlitCommandCopyFromScratchToTexture:
    case WMTBlitCommandCopyFromBufferToTexture: {
      struct wmtcmd_blit_copy_from_buffer_to_texture *body = (struct wmtcmd_blit_copy_from_buffer_to_texture *)next;
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
            sourceBytesPerRow:body->bytes_per_row
          sourceBytesPerImage:body->bytes_per_image
                   sourceSize:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
                    toTexture:(id<MTLTexture>)body->dst
             destinationSlice:body->slice
             destinationLevel:body->level
            destinationOrigin:MTLOriginMake(body->origin.x, body->origin.y, body->origin.z)
                      options:(MTLBlitOption)body->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToScratch:
    case WMTBlitCommandCopyFromTextureToBuffer: {
      struct wmtcmd_blit_copy_from_texture_to_buffer *body = (struct wmtcmd_blit_copy_from_texture_to_buffer *)next;
      [encoder copyFromTexture:(id<MTLTexture>)body->src
                       sourceSlice:body->slice
                       sourceLevel:body->level
                      sourceOrigin:MTLOriginMake(body->origin.x, body->origin.y, body->origin.z)
                        sourceSize:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
                          toBuffer:(id<MTLBuffer>)body->dst
                 destinationOffset:body->offset
            destinationBytesPerRow:body->bytes_per_row
          destinationBytesPerImage:body->bytes_per_image
                           options:(MTLBlitOption)body->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToTexture: {
      struct wmtcmd_blit_copy_from_texture_to_texture *body = (struct wmtcmd_blit_copy_from_texture_to_texture *)next;
      [encoder copyFromTexture:(id<MTLTexture>)body->src
                   sourceSlice:body->src_slice
                   sourceLevel:body->src_level
                  sourceOrigin:MTLOriginMake(body->src_origin.x, body->src_origin.y, body->src_origin.z)
                    sourceSize:MTLSizeMake(body->src_size.width, body->src_size.height, body->src_size.depth)
                     toTexture:(id<MTLTexture>)body->dst
              destinationSlice:body->dst_slice
              destinationLevel:body->dst_level
             destinationOrigin:MTLOriginMake(body->dst_origin.x, body->dst_origin.y, body->dst_origin.z)];
      break;
    }
    case WMTBlitCommandGenerateMipmaps: {
      struct wmtcmd_blit_generate_mipmaps *body = (struct wmtcmd_blit_generate_mipmaps *)next;
      [encoder generateMipmapsForTexture:(id<MTLTexture>)body->texture];
      break;
    }
    case WMTBlitCommandUpdateFence: {
      struct wmtcmd_blit_fence_op *body = (struct wmtcmd_blit_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandWaitForFence: {
      struct wmtcmd_blit_fence_op *body = (struct wmtcmd_blit_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandFillBuffer: {
      struct wmtcmd_blit_fillbuffer *body = (struct wmtcmd_blit_fillbuffer *)next;
      [encoder fillBuffer:(id<MTLBuffer>)body->buffer range:NSMakeRange(body->offset, body->length) value:body->value];
      break;
    }
    case WMTBlitCommandResolveCounters: {
      struct wmtcmd_blit_resolvecounters *body = (struct wmtcmd_blit_resolvecounters *)next;
      [encoder resolveCounters:(id<MTLCounterSampleBuffer>)body->sample_buffer
                       inRange:NSMakeRange(body->start, body->len)
             destinationBuffer:(id<MTLBuffer>)body->dst_buffer
             destinationOffset:body->dst_offset];
      break;
    }
    case WMTBlitCommandResetCommandsInBuffer: {
      struct wmtcmd_blit_resetcommands *body = (struct wmtcmd_blit_resetcommands *)next;
      [encoder resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                           withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTBlitCommandCopyTexture: {
      struct wmtcmd_blit_copy_texture *body = (struct wmtcmd_blit_copy_texture *)next;
      [encoder copyFromTexture:(id<MTLTexture>)body->src toTexture:(id<MTLTexture>)body->dst];
      break;
    }
    }

    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLComputeCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  id<MTLComputeCommandEncoder> encoder = (id<MTLComputeCommandEncoder>)params->encoder;
  MTLSize threadgroup_size = {0, 0, 0};
  while (next) {
    switch ((enum WMTComputeCommandType)next->type) {
    default:
      assert(!next->type && "unhandled compute command type");
      break;
    case WMTComputeCommandDispatch: {
      struct wmtcmd_compute_dispatch *body = (struct wmtcmd_compute_dispatch *)next;
      // a grid with no groups runs nothing in Direct3D (D3D11.3 18.6.2), and Metal rejects it
      if (!body->size.width || !body->size.height || !body->size.depth)
        break;
      [encoder dispatchThreadgroups:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
              threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchPart: {
      struct wmtcmd_compute_dispatch_part *body = (struct wmtcmd_compute_dispatch_part *)next;
      if (!body->size.width || !body->size.height || !body->size.depth)
        break;
      MTLSize size = MTLSizeMake(body->size.width, body->size.height, body->size.depth);
      MTLSize group = MTLSizeMake(body->threadgroup_size.width, body->threadgroup_size.height,
                                  body->threadgroup_size.depth);
      [encoder setStageInRegion:MTLRegionMake3D(
                                    body->origin.x, body->origin.y, body->origin.z, size.width, size.height, size.depth
                                )];
      [encoder dispatchThreadgroups:size threadsPerThreadgroup:group];
      // the origin is the encoder's: a dispatch that is not a part starts at none
      [encoder setStageInRegion:MTLRegionMake3D(0, 0, 0, size.width, size.height, size.depth)];
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      struct wmtcmd_compute_dispatch *body = (struct wmtcmd_compute_dispatch *)next;
      [encoder dispatchThreads:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
          threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      struct wmtcmd_compute_dispatch_indirect *body = (struct wmtcmd_compute_dispatch_indirect *)next;
      [encoder dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                                 indirectBufferOffset:body->indirect_args_offset
                                threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandSetLabel: {
      const struct wmtcmd_compute_setlabel *body = (const struct wmtcmd_compute_setlabel *)next;
      encoder.label = (NSString *)body->label;
      break;
    }
    case WMTComputeCommandSetPSO: {
      struct wmtcmd_compute_setpso *body = (struct wmtcmd_compute_setpso *)next;
      [encoder setComputePipelineState:(id<MTLComputePipelineState>)body->pso];
      threadgroup_size.width = body->threadgroup_size.width;
      threadgroup_size.height = body->threadgroup_size.height;
      threadgroup_size.depth = body->threadgroup_size.depth;
      break;
    }
    case WMTComputeCommandSetScratch:
    case WMTComputeCommandSetBuffer: {
      struct wmtcmd_compute_setbuffer *body = (struct wmtcmd_compute_setbuffer *)next;
      [encoder setBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetBufferOffset: {
      struct wmtcmd_compute_setbufferoffset *body = (struct wmtcmd_compute_setbufferoffset *)next;
      [encoder setBufferOffset:body->offset atIndex:body->index];
      break;
    }
    case WMTComputeCommandUseResource: {
      struct wmtcmd_compute_useresource *body = (struct wmtcmd_compute_useresource *)next;
      [encoder useResource:(id<MTLResource>)body->resource usage:(MTLResourceUsage)body->usage];
      break;
    }
    case WMTComputeCommandSetBytes: {
      struct wmtcmd_compute_setbytes *body = (struct wmtcmd_compute_setbytes *)next;
      [encoder setBytes:body->bytes.ptr length:body->length atIndex:body->index];
      break;
    }
    case WMTComputeCommandSetTexture: {
      struct wmtcmd_compute_settexture *body = (struct wmtcmd_compute_settexture *)next;
      [encoder setTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    case WMTComputeCommandUpdateFence: {
      struct wmtcmd_compute_fence_op *body = (struct wmtcmd_compute_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTComputeCommandSetVisibleFunctionTable: {
      struct wmtcmd_compute_setvisiblefunctiontable *body = (struct wmtcmd_compute_setvisiblefunctiontable *)next;
      [encoder setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)body->table atBufferIndex:body->index];
      break;
    }
    case WMTComputeCommandWaitForFence: {
      struct wmtcmd_compute_fence_op *body = (struct wmtcmd_compute_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTComputeCommandMemoryBarrier: {
      struct wmtcmd_compute_memory_barrier *body = (struct wmtcmd_compute_memory_barrier *)next;
      [encoder memoryBarrierWithScope:(MTLBarrierScope)(body->scope & ~WMTBarrierScopeAliases)];
      break;
    }    
    case WMTComputeCommandExecuteCommandsInBuffer: {
      struct wmtcmd_compute_executecommands *body = (struct wmtcmd_compute_executecommands *)next;
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBufferIndirect: {
      struct wmtcmd_compute_executecommands_indirect *body = (struct wmtcmd_compute_executecommands_indirect *)next;
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                        indirectBuffer:(id<MTLBuffer>)body->indirect_buffer
                  indirectBufferOffset:body->indirect_buffer_offset];
      break;
    }
    }

    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

/* a geometry draw's `warps` x `instances` object threadgroups, in Metal draws of at most `max` of them (0: one draw),
 * each told its first object threadgroup and instance (SM50_BINDING_INDEX_DRAW_ORIGIN); or mesh threadgroups of a mesh
 * function alone (`mesh_only`, WMTRenderCommandMullionMeshDraw), told theirs in the mesh stage */
static void
draw_geometry_parts(id<MTLRenderCommandEncoder> encoder, uint32_t warps, uint32_t instances, uint32_t threads, uint32_t max,
                    bool mesh_only, uint32_t mesh_threads, bool pack_instances) {
  uint32_t origin[2] = {0, pack_instances ? SM50_PACKED_INSTANCE_ORIGIN : 0};
  MTLSize object = MTLSizeMake(mesh_only ? 1 : threads, 1, 1),
          mesh = MTLSizeMake(mesh_only ? threads : mesh_threads ? mesh_threads : 1, 1, 1);
  if (!max || (uint64_t)warps * instances <= max) {
    if (mesh_only)
      [encoder setMeshBytes:origin length:sizeof(origin) atIndex:SM50_BINDING_INDEX_DRAW_ORIGIN];
    else
      [encoder setObjectBytes:origin length:sizeof(origin) atIndex:SM50_BINDING_INDEX_DRAW_ORIGIN];
    [encoder drawMeshThreadgroups:MTLSizeMake(warps, instances, 1)
        threadsPerObjectThreadgroup:object
          threadsPerMeshThreadgroup:mesh];
    return;
  }
  /* whole instances at a time where one fits, otherwise parts of one instance */
  uint32_t width = warps <= max ? warps : max, height = warps <= max ? max / warps : 1;
  for (uint64_t instance = 0; instance < instances; instance += height)
    for (uint64_t warp = 0; warp < warps; warp += width) {
      origin[0] = warp;
      origin[1] = pack_instances ? SM50_PACKED_INSTANCE_ORIGIN : (uint32_t)instance;
      if (mesh_only)
        [encoder setMeshBytes:origin length:sizeof(origin) atIndex:SM50_BINDING_INDEX_DRAW_ORIGIN];
      else
        [encoder setObjectBytes:origin length:sizeof(origin) atIndex:SM50_BINDING_INDEX_DRAW_ORIGIN];
      [encoder drawMeshThreadgroups:MTLSizeMake(MIN(width, warps - origin[0]), MIN(height, instances - (uint32_t)instance), 1)
          threadsPerObjectThreadgroup:object
            threadsPerMeshThreadgroup:mesh];
    }
}

/* an indirect geometry draw's `parts` Metal draws, whose grids and origins the GS dispatch marshal wrote in `args`:
 * grids from `grids` on, 12 bytes apart, origins (SM50_BINDING_INDEX_DRAW_ORIGIN) from `origins` on, 8 bytes apart */
static void
draw_geometry_indirect_parts(id<MTLRenderCommandEncoder> encoder, id<MTLBuffer> args, uint64_t grids, uint64_t origins,
                             uint32_t parts, uint32_t threads, uint32_t mesh_threads) {
  for (uint32_t i = 0; i < parts; i++) {
    [encoder setObjectBuffer:args offset:origins + 8 * i atIndex:SM50_BINDING_INDEX_DRAW_ORIGIN];
    [encoder drawMeshThreadgroupsWithIndirectBuffer:args
                               indirectBufferOffset:grids + 12 * i
                        threadsPerObjectThreadgroup:MTLSizeMake(threads, 1, 1)
                          threadsPerMeshThreadgroup:MTLSizeMake(mesh_threads ? mesh_threads : 1, 1, 1)];
  }
}

static NTSTATUS
_MTLRenderCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  id<MTLRenderCommandEncoder> encoder = (id<MTLRenderCommandEncoder>)params->encoder;
  // a pipeline that could not be built is set as none: the draws after it are left out until another is set
  bool pipeline = true;
  bool has_rs = false;
  struct wmtcmd_render_setrasterizerstate last_rs = {0};
  while (next) {
    enum WMTRenderCommandType type = next->type;
    if (!pipeline && ((type >= WMTRenderCommandDraw && type <= WMTRenderCommandDrawMeshThreadgroupsIndirect) ||
                      (type >= WMTRenderCommandMullionGeometryDraw && type <= WMTRenderCommandMullionGeometryDrawIndexedIndirect) ||
         type == WMTRenderCommandMullionMeshDraw ||
                      (type >= WMTRenderCommandMullionTessellationMeshDraw &&
                       type <= WMTRenderCommandExecuteCommandsInBuffer) ||
                      type == WMTRenderCommandExecuteCommandsInBufferIndirect)) {
      next = next->next.ptr;
      continue;
    }
    switch (type) {
    default:
      assert(!next->type && "unhandled render command type");
      break;
    case WMTRenderCommandNop:
      break;
    case WMTRenderCommandUseResource: {
      struct wmtcmd_render_useresource *body = (struct wmtcmd_render_useresource *)next;
      [encoder useResource:(id<MTLResource>)body->resource
                     usage:(MTLResourceUsage)body->usage
                    stages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandSetVertexBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      [encoder setVertexBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentScratch:
    case WMTRenderCommandSetFragmentBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      [encoder setFragmentBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetMeshBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      [encoder setMeshBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetObjectBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->buffer offset:body->offset atIndex:body->index];
      break;
    }
    case WMTRenderCommandDrawWithOffsets:
    case WMTRenderCommandSetBufferOffsets: {
      const struct wmtcmd_render_setbufferoffsets *moves = (const struct wmtcmd_render_setbufferoffsets *)next;
      for (unsigned i = 0; i < moves->count; i++) {
        uint8_t index = moves->slots[i].index;
        switch (moves->slots[i].stage) {
        case WMTRenderStageVertex:
          [encoder setVertexBufferOffset:moves->offsets[i] atIndex:index];
          break;
        case WMTRenderStageFragment:
          [encoder setFragmentBufferOffset:moves->offsets[i] atIndex:index];
          break;
        case WMTRenderStageMesh:
          [encoder setMeshBufferOffset:moves->offsets[i] atIndex:index];
          break;
        case WMTRenderStageObject:
          [encoder setObjectBufferOffset:moves->offsets[i] atIndex:index];
          break;
        default:
          assert(false && "invalid buffer stage");
        }
      }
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
      struct wmtcmd_render_setbytes *body = (struct wmtcmd_render_setbytes *)next;
      [encoder setFragmentBytes:body->bytes.ptr length:body->length atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetVertexBytes: {
      struct wmtcmd_render_setbytes *body = (struct wmtcmd_render_setbytes *)next;
      [encoder setVertexBytes:body->bytes.ptr length:body->length atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetMeshBytes: {
      struct wmtcmd_render_setbytes *body = (struct wmtcmd_render_setbytes *)next;
      [encoder setMeshBytes:body->bytes.ptr length:body->length atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetFragmentTexture: {
      struct wmtcmd_render_settexture *body = (struct wmtcmd_render_settexture *)next;
      [encoder setFragmentTexture:(id<MTLTexture>)body->texture atIndex:body->index];
      break;
    }
    case WMTRenderCommandSetRasterizerState: {
      struct wmtcmd_render_setrasterizerstate *body = (struct wmtcmd_render_setrasterizerstate *)next;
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
      struct wmtcmd_render_setviewports *body = (struct wmtcmd_render_setviewports *)next;
      [encoder setViewports:(const MTLViewport *)body->viewports.ptr count:body->viewport_count];
      break;
    }
    case WMTRenderCommandSetScissorRects: {
      struct wmtcmd_render_setscissorrects *body = (struct wmtcmd_render_setscissorrects *)next;
      [encoder setScissorRects:(const MTLScissorRect *)body->scissor_rects.ptr count:body->rect_count];
      break;
    }
    case WMTRenderCommandSetPSO: {
      struct wmtcmd_render_setpso *body = (struct wmtcmd_render_setpso *)next;
      if ((pipeline = body->pso))
        [encoder setRenderPipelineState:(id<MTLRenderPipelineState>)body->pso];
      break;
    }
    case WMTRenderCommandSetDSSO: {
      struct wmtcmd_render_setdsso *body = (struct wmtcmd_render_setdsso *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->dsso];
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetDepthStencilState: {
      struct wmtcmd_render_setdepthstencilstate *body = (struct wmtcmd_render_setdepthstencilstate *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->depth_stencil_state];
      break;
    }
    case WMTRenderCommandSetBlendFactorAndStencilRef: {
      struct wmtcmd_render_setblendcolor *body = (struct wmtcmd_render_setblendcolor *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetBlendFactor: {
      struct wmtcmd_render_setblendcolor *body = (struct wmtcmd_render_setblendcolor *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      break;
    }
    case WMTRenderCommandSetStencilRef: {
      struct wmtcmd_render_setstencilref *body = (struct wmtcmd_render_setstencilref *)next;
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetDepthTestBounds: {
      struct wmtcmd_render_setdepthtestbounds *body = (struct wmtcmd_render_setdepthtestbounds *)next;
      if (@available(macOS 26.0, *))
        [encoder setDepthTestMinBound:body->min maxBound:body->max];
      break;
    }
    case WMTRenderCommandSetVisibilityMode: {
      struct wmtcmd_render_setvisibilitymode *body = (struct wmtcmd_render_setvisibilitymode *)next;
      [encoder setVisibilityResultMode:(MTLVisibilityResultMode)body->mode offset:body->offset];
      break;
    }
    case WMTRenderCommandDraw: {
      struct wmtcmd_render_draw *body = (struct wmtcmd_render_draw *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                  vertexStart:body->vertex_start
                  vertexCount:body->vertex_count
                instanceCount:body->instance_count
                 baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawPatches: {
      struct wmtcmd_render_draw_patches *body = (struct wmtcmd_render_draw_patches *)next;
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
      struct wmtcmd_render_draw_indexed *body = (struct wmtcmd_render_draw_indexed *)next;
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
    case WMTRenderCommandDrawIndirect: {
      struct wmtcmd_render_draw_indirect *body = (struct wmtcmd_render_draw_indirect *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                indirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
          indirectBufferOffset:body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawIndexedIndirect: {
      struct wmtcmd_render_draw_indexed_indirect *body = (struct wmtcmd_render_draw_indexed_indirect *)next;
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                           indexType:(MTLIndexType)body->index_type
                         indexBuffer:(id<MTLBuffer>)body->index_buffer
                   indexBufferOffset:body->index_buffer_offset
                      indirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                indirectBufferOffset:body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroups: {
      struct wmtcmd_render_draw_meshthreadgroups *body = (struct wmtcmd_render_draw_meshthreadgroups *)next;
      [encoder drawMeshThreadgroups:MTLSizeMake(
                                        body->threadgroup_per_grid.width, body->threadgroup_per_grid.height,
                                        body->threadgroup_per_grid.depth
                                    )
          threadsPerObjectThreadgroup:MTLSizeMake(
                                          body->object_threadgroup_size.width, body->object_threadgroup_size.height,
                                          body->object_threadgroup_size.depth
                                      )
            threadsPerMeshThreadgroup:MTLSizeMake(
                                          body->mesh_threadgroup_size.width, body->mesh_threadgroup_size.height,
                                          body->mesh_threadgroup_size.depth
                                      )];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroupsIndirect: {
      struct wmtcmd_render_draw_meshthreadgroups_indirect *body =
          (struct wmtcmd_render_draw_meshthreadgroups_indirect *)next;
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                                 indirectBufferOffset:body->indirect_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(
                                                          body->object_threadgroup_size.width,
                                                          body->object_threadgroup_size.height,
                                                          body->object_threadgroup_size.depth
                                                      )
                            threadsPerMeshThreadgroup:MTLSizeMake(
                                                          body->mesh_threadgroup_size.width,
                                                          body->mesh_threadgroup_size.height,
                                                          body->mesh_threadgroup_size.depth
                                                      )];
      break;
    }
    case WMTRenderCommandMemoryBarrier: {
      struct wmtcmd_render_memory_barrier *body = (struct wmtcmd_render_memory_barrier *)next;
      [encoder memoryBarrierWithScope:(MTLBarrierScope)body->scope
                          afterStages:(MTLRenderStages)body->stages_after
                         beforeStages:(MTLRenderStages)body->stages_before];
      break;
    }
    case WMTRenderCommandMullionGeometryDraw: {
      struct wmtcmd_render_mullion_geometry_draw *body = (struct wmtcmd_render_mullion_geometry_draw *)next;
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:SM50_BINDING_INDEX_DRAW_ARGUMENTS];
      draw_geometry_parts(encoder, body->warp_count, body->instance_count, body->vertex_per_warp,
                          body->max_object_threadgroups, false, body->mesh_threads, body->pack_instances != 0);
      break;
    }
    case WMTRenderCommandMullionMeshDraw: {
      struct wmtcmd_render_mullion_geometry_draw *body = (struct wmtcmd_render_mullion_geometry_draw *)next;
      [encoder setMeshBufferOffset:body->draw_arguments_offset atIndex:SM50_BINDING_INDEX_DRAW_ARGUMENTS];
      draw_geometry_parts(encoder, body->warp_count, body->instance_count, body->vertex_per_warp,
                          body->max_object_threadgroups, true, body->mesh_threads, false);
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexed: {
      struct wmtcmd_render_mullion_geometry_draw_indexed *body = (struct wmtcmd_render_mullion_geometry_draw_indexed *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer
                        offset:body->index_buffer_offset
                       atIndex:SM50_BINDING_INDEX_INDEX_BUFFER];
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:SM50_BINDING_INDEX_DRAW_ARGUMENTS];
      draw_geometry_parts(encoder, body->warp_count, body->instance_count, body->vertex_per_warp,
                          body->max_object_threadgroups, false, body->mesh_threads, body->pack_instances != 0);
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndirect: {
      struct wmtcmd_render_mullion_geometry_draw_indirect *body = (struct wmtcmd_render_mullion_geometry_draw_indirect *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                        offset:body->indirect_args_offset
                       atIndex:SM50_BINDING_INDEX_INDIRECT_ARGUMENTS];
      draw_geometry_indirect_parts(encoder, (id<MTLBuffer>)body->dispatch_args_buffer, body->dispatch_args_offset,
                                   body->origins_offset, body->parts, body->vertex_per_warp, body->mesh_threads);
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments
                        offset:0
                       atIndex:SM50_BINDING_INDEX_DRAW_ARGUMENTS];
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexedIndirect: {
      struct wmtcmd_render_mullion_geometry_draw_indexed_indirect *body =
          (struct wmtcmd_render_mullion_geometry_draw_indexed_indirect *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer
                        offset:body->index_buffer_offset
                       atIndex:SM50_BINDING_INDEX_INDEX_BUFFER];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                        offset:body->indirect_args_offset
                       atIndex:SM50_BINDING_INDEX_INDIRECT_ARGUMENTS];
      draw_geometry_indirect_parts(encoder, (id<MTLBuffer>)body->dispatch_args_buffer, body->dispatch_args_offset,
                                   body->origins_offset, body->parts, body->vertex_per_warp, body->mesh_threads);
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments
                        offset:0
                       atIndex:SM50_BINDING_INDEX_DRAW_ARGUMENTS];
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDraw: {
      struct wmtcmd_render_mullion_tessellation_mesh_draw *body = (struct wmtcmd_render_mullion_tessellation_mesh_draw *)next;
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:SM50_BINDING_INDEX_DRAW_ARGUMENTS];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, body->parts)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexed: {
      struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed *body =
          (struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer
                        offset:body->index_buffer_offset
                       atIndex:SM50_BINDING_INDEX_INDEX_BUFFER];
      [encoder setObjectBufferOffset:body->draw_arguments_offset atIndex:SM50_BINDING_INDEX_DRAW_ARGUMENTS];
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, body->parts)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }

    case WMTRenderCommandMullionTessellationMeshDrawIndirect: {
      struct wmtcmd_render_mullion_tessellation_mesh_draw_indirect *body = (struct wmtcmd_render_mullion_tessellation_mesh_draw_indirect *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                        offset:body->indirect_args_offset
                       atIndex:SM50_BINDING_INDEX_INDIRECT_ARGUMENTS];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments
                        offset:0
                       atIndex:SM50_BINDING_INDEX_DRAW_ARGUMENTS];
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect: {
      struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect *body =
          (struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect *)next;
      [encoder setObjectBuffer:(id<MTLBuffer>)body->index_buffer
                        offset:body->index_buffer_offset
                       atIndex:SM50_BINDING_INDEX_INDEX_BUFFER];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                        offset:body->indirect_args_offset
                       atIndex:SM50_BINDING_INDEX_INDIRECT_ARGUMENTS];
      [encoder drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->dispatch_args_buffer
                                 indirectBufferOffset:body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      [encoder setObjectBuffer:(id<MTLBuffer>)body->imm_draw_arguments
                        offset:0
                       atIndex:SM50_BINDING_INDEX_DRAW_ARGUMENTS];
      break;
    }
    case WMTRenderCommandUpdateFence: {
      struct wmtcmd_render_fence_op *body = (struct wmtcmd_render_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence afterStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandWaitForFence: {
      struct wmtcmd_render_fence_op *body = (struct wmtcmd_render_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence beforeStages:(MTLRenderStages)body->stages];
      break;
    }
    case WMTRenderCommandSetViewport: {
      struct wmtcmd_render_setviewport *body = (struct wmtcmd_render_setviewport *)next;
      union {
        struct WMTViewport src;
        MTLViewport dst;
      } u = {.src = body->viewport};
      [encoder setViewport:u.dst];
      break;
    }
    case WMTRenderCommandSetScissorRect: {
      struct wmtcmd_render_setscissorrect *body = (struct wmtcmd_render_setscissorrect *)next;
      union {
        struct WMTScissorRect src;
        MTLScissorRect dst;
      } u = {.src = body->scissor_rect};
      [encoder setScissorRect:u.dst];
      break;
    }
    case WMTRenderCommandDispatchThreadsPerTile: {
      struct wmtcmd_render_dispatch_threads_per_tile *body = (struct wmtcmd_render_dispatch_threads_per_tile *)next;
      [encoder dispatchThreadsPerTile:MTLSizeMake(body->width, body->height, 1)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBuffer: {
      struct wmtcmd_render_executecommands *body = (struct wmtcmd_render_executecommands *)next;
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBufferIndirect: {
      struct wmtcmd_render_executecommands_indirect *body = (struct wmtcmd_render_executecommands_indirect *)next;
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                        indirectBuffer:(id<MTLBuffer>)body->indirect_buffer
                  indirectBufferOffset:body->indirect_buffer_offset];
      break;
    }
    }
    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_replaceRegion(void *obj) {
  struct unixcall_mtltexture_replaceregion *params = obj;
  [(id<MTLTexture>)params->texture replaceRegion:MTLRegionMake3D(
                                                     params->origin.x, params->origin.y, params->origin.z,
                                                     params->size.width, params->size.height, params->size.depth
                                                 )
                                     mipmapLevel:params->level
                                           slice:params->slice
                                       withBytes:params->data.ptr
                                     bytesPerRow:params->bytes_per_row
                                   bytesPerImage:params->bytes_per_image];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_presentDrawableAfterMinimumDuration(void *obj) {
  struct unixcall_generic_obj_obj_double_noret *params = obj;
  [(id<MTLCommandBuffer>)params->handle presentDrawable:(id<MTLDrawable>)params->arg0
                                   afterMinimumDuration:params->arg1];
  return STATUS_SUCCESS;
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
static NTSTATUS
_MTLDevice_supportsShaderBarycentricCoordinates(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  static dispatch_once_t once;
  static bool works;
  id<MTLDevice> device = (id<MTLDevice>)params->handle;
  // what is asked is whether a pixel reads its inputs at each vertex: "Access to pre-raster per-vertex values", Apple10
  if (![device supportsShaderBarycentricCoordinates]) {
    params->ret = false;
    return STATUS_SUCCESS;
  }
  dispatch_once(&once, ^{
    works = vertex_values_work(device);
  });
  params->ret = works;
  return STATUS_SUCCESS;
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

static NTSTATUS
_MTLDevice_supportsSamplerReduction(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  // the devices measured so far, by their registry IDs
  static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
  static struct {
    uint64_t id;
    bool honoured;
  } measured[16];
  static unsigned count;
  id<MTLDevice> device = (id<MTLDevice>)params->handle;
  uint64_t registry = device.registryID;
  // "Sampler minimum and maximum reduction", Apple10
  if (![device supportsFamily:MTLGPUFamilyApple10]) {
    params->ret = false;
    return STATUS_SUCCESS;
  }
  pthread_mutex_lock(&mutex);
  unsigned i = 0;
  while (i < count && measured[i].id != registry)
    i++;
  if (i == count) {
    bool honoured = probe_sampler_reduction(device);
    if (count < sizeof(measured) / sizeof(measured[0]))
      measured[count++] = (typeof(measured[0])){registry, honoured};
    params->ret = honoured;
  } else {
    params->ret = measured[i].honoured;
  }
  pthread_mutex_unlock(&mutex);
  return STATUS_SUCCESS;
}



static NTSTATUS
_MTLCaptureManager_startCapture(void *obj) {
  struct unixcall_mtlcapturemanager_startcapture *params = obj;
  MTLCaptureDescriptor *desc = [[MTLCaptureDescriptor alloc] init];
  const struct WMTCaptureInfo *info = params->info.ptr;
  desc.destination = (MTLCaptureDestination)info->destination;
  desc.captureObject = (id)info->capture_object;
  NSString *path_str = [[NSString alloc] initWithCString:info->output_url.ptr encoding:NSUTF8StringEncoding];
  NSURL *url = [[NSURL alloc] initFileURLWithPath:path_str];
  desc.outputURL = url;
  NSError *error = nil;
  MTLCaptureManager *manager = (MTLCaptureManager *)params->capture_manager;
  // a capture that does not start says why in <trace>.error.txt (and on stderr): Metal starts none without
  // MTL_CAPTURE_ENABLED=1 in the process's environment, or where the trace already exists
  if (![manager startCaptureWithDescriptor:desc error:&error]) {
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
  return STATUS_SUCCESS;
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

static NTSTATUS
CREATES(_MTLDevice_newTemporalScaler)(void *obj) {
  struct unixcall_mtldevice_newfxtemporalscaler *params = obj;
  MTLFXTemporalScalerDescriptor *desc = [[MTLFXTemporalScalerDescriptor alloc] init];
  const struct WMTFXTemporalScalerInfo *info = params->info.ptr;
  params->ret = NULL_OBJECT_HANDLE;
  if (!temporal_scaler_motion(desc, info)) {
    [desc release];
    return STATUS_SUCCESS;
  }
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
  #if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    desc.requiresSynchronousInitialization = info->requires_synchronous_initialization;
  }
  #endif
  desc.autoExposureEnabled = info->auto_exposure;
  temporal_scaler_reactive(desc, info);

  struct sigaction old_action[sizeof(SIGNALS) / sizeof(int)], new_action;
  if (@available(macOS 16, *)) {} else {
    new_action.sa_handler = temp_handler;
    sigemptyset(&new_action.sa_mask);
    new_action.sa_flags = 0;
    for (unsigned int i = 0; i < sizeof(SIGNALS) / sizeof(int); i++)
      sigaction(SIGNALS[i], &new_action, &old_action[i]);
  }

  params->ret = (obj_handle_t)[desc newTemporalScalerWithDevice:(id<MTLDevice>)params->device];
  if (params->ret && info->warm_content_width && info->warm_content_height)
    temporal_scaler_warm((id<MTLDevice>)params->device, (id<MTLFXTemporalScaler>)params->ret, info);

  if (@available(macOS 16, *)) {} else {
    for (unsigned int i = 0; i < sizeof(SIGNALS) / sizeof(int); i++)
      sigaction(SIGNALS[i], &old_action[i], NULL);
  }

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newSpatialScaler)(void *obj) {
  struct unixcall_mtldevice_newfxspatialscaler *params = obj;
  MTLFXSpatialScalerDescriptor *desc = [[MTLFXSpatialScalerDescriptor alloc] init];
  const struct WMTFXSpatialScalerInfo *info = params->info.ptr;
  desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
  desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
  desc.inputWidth = info->input_width;
  desc.inputHeight = info->input_height;
  desc.outputWidth = info->output_width;
  desc.outputHeight = info->output_height;
  if (info->hdr)
    desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModeHDR;
  params->ret = (obj_handle_t)[desc newSpatialScalerWithDevice:(id<MTLDevice>)params->device];
  [desc release];
  return STATUS_SUCCESS;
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

static NTSTATUS
_MTLCommandBuffer_encodeTemporalScale(void *obj) {
  struct unixcall_mtlcommandbuffer_temporal_scale *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->cmdbuf;
  id<MTLFXTemporalScaler> scaler = (id<MTLFXTemporalScaler>)params->scaler;
  scaler.colorTexture = (id<MTLTexture>)params->color;
  scaler.outputTexture = (id<MTLTexture>)params->output;
  scaler.depthTexture = (id<MTLTexture>)params->depth;
  scaler.motionTexture = (id<MTLTexture>)params->motion;
  scaler.exposureTexture = (id<MTLTexture>)params->exposure;
  scaler.reactiveMaskTexture = (id<MTLTexture>)params->reactive;
  scaler.fence = (id<MTLFence>)params->fence;
  const struct WMTFXTemporalScalerProps *props = params->props.ptr;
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
  [scaler encodeToCommandBuffer:cmdbuf];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_encodeSpatialScale(void *obj) {
  struct unixcall_mtlcommandbuffer_spatial_scale *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->cmdbuf;
  id<MTLFXSpatialScaler> scaler = (id<MTLFXSpatialScaler>)params->scaler;
  scaler.inputContentWidth = params->content_width ? params->content_width : scaler.inputWidth;
  scaler.inputContentHeight = params->content_height ? params->content_height : scaler.inputHeight;
  scaler.colorTexture = (id<MTLTexture>)params->color;
  scaler.outputTexture = (id<MTLTexture>)params->output;
  scaler.fence = (id<MTLFence>)params->fence;
  [scaler encodeToCommandBuffer:cmdbuf];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newSpatialScaler4)(void *obj) {
  struct unixcall_mtldevice_newfxspatialscaler *params = obj;
  params->ret = NULL_OBJECT_HANDLE;
  if (@available(macOS 26.0, *)) {
    id<MTLDevice> device = (id<MTLDevice>)params->device;
    const struct WMTFXSpatialScalerInfo *info = params->info.ptr;
    id<MTL4Compiler> compiler;
    MTLFXSpatialScalerDescriptor *desc;

    if (![MTLFXSpatialScalerDescriptor supportsMetal4FX:device] || !(compiler = device_compiler(device)))
      return STATUS_SUCCESS;
    desc = [[MTLFXSpatialScalerDescriptor alloc] init];
    desc.colorTextureFormat = to_metal_pixel_format(info->color_format);
    desc.outputTextureFormat = to_metal_pixel_format(info->output_format);
    desc.inputWidth = info->input_width;
    desc.inputHeight = info->input_height;
    desc.outputWidth = info->output_width;
    desc.outputHeight = info->output_height;
    if (info->hdr)
      desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModeHDR;
    params->ret = (obj_handle_t)[desc newSpatialScalerWithDevice:device compiler:compiler];
    [desc release];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS _MTL4CommandBuffer_encodeSpatialScale(void *obj);
static NTSTATUS _MTL4CommandBuffer_encodeTemporalScale(void *obj);
static NTSTATUS _MTLCommandBuffer_encodeDenoisedScale(void *obj);
static NTSTATUS _MTLCommandBuffer_encodeFrameInterpolation(void *obj);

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

static NTSTATUS
CREATES(_MTLDevice_newTemporalScaler4)(void *obj) {
  struct unixcall_mtldevice_newfxtemporalscaler *params = obj;
  params->ret = NULL_OBJECT_HANDLE;
  if (@available(macOS 26.0, *)) {
    id<MTLDevice> device = (id<MTLDevice>)params->device;
    const struct WMTFXTemporalScalerInfo *info = params->info.ptr;
    MTLFXTemporalScalerDescriptor *desc;
    id<MTL4Compiler> compiler;

    if (![MTLFXTemporalScalerDescriptor supportsMetal4FX:device] || !(compiler = device_compiler(device)))
      return STATUS_SUCCESS;
    desc = [[MTLFXTemporalScalerDescriptor alloc] init];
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
    if (temporal_scaler_motion(desc, info))
      params->ret = (obj_handle_t)[desc newTemporalScalerWithDevice:device compiler:compiler];
    if (params->ret && info->warm_content_width && info->warm_content_height)
      temporal_scaler_warm4(device, (id<MTL4FXTemporalScaler>)params->ret, info);
    [desc release];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newDenoisedScaler)(void *obj) {
  struct unixcall_mtldevice_newfxdenoisedscaler *params = obj;
  params->ret = NULL_OBJECT_HANDLE;
  if (@available(macOS 26.0, *)) {
    id<MTLDevice> device = (id<MTLDevice>)params->device;
    const struct WMTFXDenoisedScalerInfo *info = params->info.ptr;
    MTLFXTemporalDenoisedScalerDescriptor *desc;
    id<MTL4Compiler> compiler = nil;

    if (params->metal4 ? ![MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:device]
                                          : ![MTLFXTemporalDenoisedScalerDescriptor supportsDevice:device])
      return STATUS_SUCCESS;
    if (params->metal4 && !(compiler = device_compiler(device)))
      return STATUS_SUCCESS;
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
    params->ret = params->metal4 ? (obj_handle_t)[desc newTemporalDenoisedScalerWithDevice:device compiler:compiler]
                                 : (obj_handle_t)[desc newTemporalDenoisedScalerWithDevice:device];
    [desc release];
  }
  return STATUS_SUCCESS;
}

/* the interpolator keeps the last frame's color itself (requiresPrevColorTexture, macOS 27) */
static NTSTATUS
CREATES(_MTLDevice_newFrameInterpolator)(void *obj) {
  struct unixcall_mtldevice_newfxframeinterpolator *params = obj;
  params->ret = NULL_OBJECT_HANDLE;
  if (@available(macOS 27.0, *)) {
    id<MTLDevice> device = (id<MTLDevice>)params->device;
    const struct WMTFXFrameInterpolatorInfo *info = params->info.ptr;
    MTLFXFrameInterpolatorDescriptor *desc;
    id<MTL4Compiler> compiler = nil;

    if (params->metal4 ? ![MTLFXFrameInterpolatorDescriptor supportsMetal4FX:device]
                       : ![MTLFXFrameInterpolatorDescriptor supportsDevice:device])
      return STATUS_SUCCESS;
    if (params->metal4 && !(compiler = device_compiler(device)))
      return STATUS_SUCCESS;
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
      return STATUS_SUCCESS;
    }
    ((void (*)(id, SEL, BOOL))objc_msgSend)(desc, keeps_color, NO);
    params->ret = params->metal4 ? (obj_handle_t)[desc newFrameInterpolatorWithDevice:device compiler:compiler]
                                 : (obj_handle_t)[desc newFrameInterpolatorWithDevice:device];
    [desc release];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_string(void *obj) {
  struct unixcall_nsstring_string *params = obj;
  NSString *str = [NSString stringWithCString:params->buffer_ptr.ptr encoding:(NSStringEncoding)params->encoding];
  params->ret = (obj_handle_t)str;
  return STATUS_SUCCESS;
}

static NTSTATUS
_NSString_alloc_init(void *obj) {
  struct unixcall_nsstring_string *params = obj;
  NSString *str = [[NSString alloc] initWithCString:params->buffer_ptr.ptr encoding:(NSStringEncoding)params->encoding];
  params->ret = (obj_handle_t)str;
  return STATUS_SUCCESS;
}

static bool
developer_hud_uses_metric_service(void) {
  NSOperatingSystemVersion version = [NSProcessInfo processInfo].operatingSystemVersion;
  return version.majorVersion >= 27;
}

static NTSTATUS
_DeveloperHUDProperties_instance(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  Class cls = objc_lookUpClass(
      developer_hud_uses_metric_service()
          ? "MTLHUDService"
          : "_CADeveloperHUDProperties"
  );
  params->ret =
      (obj_handle_t)((id(*)(id, SEL))objc_msgSend)((id)cls, @selector(instance));
  return STATUS_SUCCESS;
}

static NTSTATUS
_DeveloperHUDProperties_addLabel(void *obj) {
  struct unixcall_generic_obj_obj_obj_uint64_ret *params = obj;
  if (developer_hud_uses_metric_service()) {
    params->ret =
        ((bool (*)(id, SEL, id, id, id, id, uint32_t, uint32_t, uint32_t, uint64_t))objc_msgSend)(
            (id)params->handle,
            @selector(insertMetric:after:name:unit:nameColor:valueColor:visualType:options:),
            (id)params->arg0,
            (id)params->arg1,
            @"",
            @"",
            UINT32_MAX,
            UINT32_MAX,
            1u,
            0u
        );
  } else {
    params->ret =
        ((bool (*)(id, SEL, id, id))objc_msgSend)(
            (id)params->handle,
            @selector(addLabel:after:),
            (id)params->arg0,
            (id)params->arg1
        );
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_DeveloperHUDProperties_updateLabel(void *obj) {
  struct unixcall_generic_obj_obj_obj_noret *params = obj;
  ((void (*)(id, SEL, id, id)
  )objc_msgSend)((id)params->handle, @selector(updateLabel:value:), (id)params->arg0, (id)params->arg1);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsFXDenoisedScaler(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->handle;
  params->ret = 0;
  // "MetalFX denoised upscaling", Apple9
  if (@available(macOS 26.0, *))
    params->ret = (params->arg ? [MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:device]
                                                : [MTLFXTemporalDenoisedScalerDescriptor supportsDevice:device]);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_temporalScalerSupport(void *obj) {
  struct unixcall_mtldevice_fxtemporalscalersupport *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  // no scale but the output's size where MetalFX does not say (macOS 14)
  params->support.input_content_min_scale = params->support.input_content_max_scale = 1.0f;
  if (@available(macOS 14.0, *)) {
    params->support.input_content_min_scale =
        [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:device];
    params->support.input_content_max_scale =
        [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:device];
  }
  params->support.content_offsets = params->support.output_resolution_motion_vectors = false;
  if (@available(macOS 27.0, *)) {
    params->support.content_offsets = true;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    params->support.output_resolution_motion_vectors =
        [MTLFXTemporalScalerDescriptor instancesRespondToSelector:@selector(setOutputResolutionMotionVectorsEnabled:)];
#endif
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_setProps(void *obj) {
  struct unixcall_generic_obj_constptr_noret *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  const struct WMTLayerProps *props = params->arg.ptr;
  // a present sets them all each frame, and each setting waits for the main thread: only a change is set
  if (layer.device == (id<MTLDevice>)props->device && layer.opaque == props->opaque &&
      layer.framebufferOnly == props->framebuffer_only && layer.contentsScale == props->contents_scale &&
      layer.displaySyncEnabled == props->display_sync_enabled &&
      CGSizeEqualToSize(layer.drawableSize, CGSizeMake(props->drawable_width, props->drawable_height)) &&
      layer.pixelFormat == to_metal_pixel_format(props->pixel_format))
    return STATUS_SUCCESS;
  execute_on_main(^{
    layer.device = (id<MTLDevice>)props->device;
    layer.opaque = props->opaque;
    layer.framebufferOnly = props->framebuffer_only;
    layer.contentsScale = props->contents_scale;
    layer.displaySyncEnabled = props->display_sync_enabled;
    layer.drawableSize = CGSizeMake(props->drawable_width, props->drawable_height);
    layer.pixelFormat = to_metal_pixel_format(props->pixel_format);
  });
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_getProps(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  struct WMTLayerProps *props = params->arg.ptr;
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
  return STATUS_SUCCESS;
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

static NTSTATUS
_CreateMetalViewFromHWND(void *obj) {
  struct unixcall_create_metal_view_from_hwnd *params = obj;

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

  if (pfn_get_win_data && pfn_release_win_data && pfn_macdrv_view_create_metal_view &&
      pfn_macdrv_view_get_metal_layer) {
    struct macdrv_win_data *win_data = pfn_get_win_data((HWND)params->hwnd);
    macdrv_metal_view view =
        pfn_macdrv_view_create_metal_view(win_data->client_cocoa_view, (macdrv_metal_device)params->device);
    if (view) {
      MullionMetalHost *host = [[MullionMetalHost alloc] init];
      host->macdrv_metal = view;
      params->ret_view = (obj_handle_t)host;
      params->ret_layer = (obj_handle_t)pfn_macdrv_view_get_metal_layer(view);
      [host followDriverView];
    } else {
      params->ret_view = 0;
    }
    pfn_release_win_data(win_data);
  } else if (objc_getClass("WineWindow")) {
    // a Wine whose winemac.drv exports nothing (WineHQ's) still has its Cocoa window in the process. the layer is
    // made here and shown later, by the main thread, which this one must not wait for: it may be waiting on us
    MullionMetalHost *host = [[MullionMetalHost alloc] init];
    // a layer made outside a committed transaction never shows, and this thread has no run loop to commit one
    [CATransaction begin];
    host->layer = [[CAMetalLayer alloc] init];
    host->layer.device = (id<MTLDevice>)params->device;
    [CATransaction commit];
    [CATransaction flush];
    params->ret_view = (obj_handle_t)host;
    params->ret_layer = (obj_handle_t)host->layer;
    struct WMTWindowPlacement placement = params->placement;
    dispatch_async(dispatch_get_main_queue(), ^{
      MullionPlace(host, placement);
    });
  }

  return STATUS_SUCCESS;
}

// a host's view does not follow its window: whoever presents says where the window is now. winemac.drv's own views
// follow theirs
static NTSTATUS
_MetalView_setPlacement(void *obj) {
  struct unixcall_metal_view_set_placement *params = obj;
  MullionMetalHost *host = (MullionMetalHost *)params->view;
  // winemac.drv places its own views
  if (!(params->ret = [host isKindOfClass:[MullionMetalHost class]] && !host->macdrv_metal))
    return STATUS_SUCCESS;
  struct WMTWindowPlacement placement = params->placement;
  // the release of the host waits in the same queue, behind this
  dispatch_async(dispatch_get_main_queue(), ^{
    MullionPlace(host, placement);
  });
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalView_isOccluded(void *obj) {
  struct unixcall_metal_view_is_occluded *params = obj;
  params->ret = 0;
  if (params->view && [(id)params->view isKindOfClass:[MullionMetalHost class]]) {
    MullionMetalHost *host = (MullionMetalHost *)params->view;
    params->ret = WMTOcclusionStateIsOccluded(&host->occlusion) ? 1 : 0;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalView_waitUntilVisible(void *obj) {
  struct unixcall_metal_view_wait_visible *params = obj;
  params->ret = 1;
  if (!params->view || ![(id)params->view isKindOfClass:[MullionMetalHost class]])
    return STATUS_SUCCESS;
  MullionMetalHost *host = [(MullionMetalHost *)params->view retain];
  params->ret = WMTOcclusionStateWaitUntilVisible(&host->occlusion, params->timeout_ms) ? 1 : 0;
  [host release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_ReleaseMetalView(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;

  void (*pfn_macdrv_view_release_metal_view)(macdrv_metal_view v) = NULL;

  struct macdrv_functions_t *macdrv_functions;
  if ((macdrv_functions = dlsym(RTLD_DEFAULT, "macdrv_functions"))) {
    pfn_macdrv_view_release_metal_view = macdrv_functions->macdrv_view_release_metal_view;
  } else {
    pfn_macdrv_view_release_metal_view = dlsym(RTLD_DEFAULT, "macdrv_view_release_metal_view");
  }

  if ([(id)params->handle isKindOfClass:[MullionMetalHost class]]) {
    MullionMetalHost *host = (MullionMetalHost *)params->handle;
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

  return STATUS_SUCCESS;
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

static NTSTATUS
thunk_SM50CompileTessellationPipelineHull(void *args) {
  struct sm50_compile_tessellation_pipeline_hull_params *params = args;

  params->ret = SM50CompileTessellationPipelineHull(
      params->vertex, params->hull, params->hull_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileTessellationPipelineDomain(void *args) {
  struct sm50_compile_tessellation_pipeline_domain_params *params = args;

  params->ret = SM50CompileTessellationPipelineDomain(
      params->hull, params->domain, params->domain_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileGeometryPipelineVertex(void *args) {
  struct sm50_compile_geometry_pipeline_vertex_params *params = args;

  params->ret = SM50CompileGeometryPipelineVertex(
      params->vertex, params->geometry, params->vertex_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk_SM50CompileGeometryPipelineGeometry(void *args) {
  struct sm50_compile_geometry_pipeline_geometry_params *params = args;

  params->ret = SM50CompileGeometryPipelineGeometry(
      params->vertex, params->geometry, params->geometry_args, params->func_name, params->bitcode, params->error
  );

  return STATUS_SUCCESS;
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

// airconv's args_get_data reads the first node of each type. both signatures can be present in one call.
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
thunk32_SM50CompileTessellationPipelineHull(void *args) {
  struct sm50_compile_tessellation_pipeline_hull_params32 *params = args;
  struct sm50_arguments32 converted;
  if (!sm50_argument_chain32_convert(&converted, params->hull_args))
    return STATUS_UNSUCCESSFUL;

  params->ret = SM50CompileTessellationPipelineHull(
      params->vertex, params->hull, converted.first, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileTessellationPipelineDomain(void *args) {
  struct sm50_compile_tessellation_pipeline_domain_params32 *params = args;
  struct sm50_arguments32 converted;
  if (!sm50_argument_chain32_convert(&converted, params->domain_args))
    return STATUS_UNSUCCESSFUL;

  params->ret = SM50CompileTessellationPipelineDomain(
      params->hull, params->domain, converted.first, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileGeometryPipelineVertex(void *args) {
  struct sm50_compile_geometry_pipeline_vertex_params32 *params = args;
  struct sm50_arguments32 converted;
  if (!sm50_argument_chain32_convert(&converted, params->vertex_args))
    return STATUS_UNSUCCESSFUL;

  params->ret = SM50CompileGeometryPipelineVertex(
      params->vertex, params->geometry, converted.first, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  return STATUS_SUCCESS;
}

static NTSTATUS
thunk32_SM50CompileGeometryPipelineGeometry(void *args) {
  struct sm50_compile_geometry_pipeline_geometry_params32 *params = args;
  struct sm50_arguments32 converted;
  if (!sm50_argument_chain32_convert(&converted, params->geometry_args))
    return STATUS_UNSUCCESSFUL;

  params->ret = SM50CompileGeometryPipelineGeometry(
      params->vertex, params->geometry, converted.first, UInt32ToPtr(params->func_name), UInt32ToPtr(params->bitcode),
      UInt32ToPtr(params->error)
  );

  return STATUS_SUCCESS;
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

static NTSTATUS
_MTLLogContainer_enumerate(void *obj) {
  struct unixcall_enumerate *params = obj;
  uint64_t count = 0;
  uint64_t read = 0;
  id *buffer = params->buffer.ptr;
  for (id _ in (id<MTLLogContainer>)params->enumerable) {
    if (count >= params->start) {
      if (count < params->start + params->buffer_size) {
        buffer[count - params->start] = _;
        read++;
      } else {
        break;
      }
    }
    count++;
  }
  params->ret_read = read;
  return STATUS_SUCCESS;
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

static NTSTATUS
_CGColorSpace_checkColorSpaceSupported(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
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
  uint64_t cs = params->handle;
  params->ret = (cs < 8u) && ((supported_mask & (uint8_t)(1u << cs)) != 0);
  return STATUS_SUCCESS;
}

static NTSTATUS
_MetalLayer_setColorSpace(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->handle;
  enum WMTColorSpace colorspace = params->arg;
  CFStringRef name = GetColorSpaceName(colorspace);
  params->ret = false;
  if (!name)
    return STATUS_SUCCESS;
  CFStringRef current = layer.colorspace ? CGColorSpaceGetName(layer.colorspace) : NULL;
  if (current && CFEqual(current, name) && layer.wantsExtendedDynamicRangeContent == WMT_COLORSPACE_IS_HDR(colorspace)) {
    params->ret = true;
    return STATUS_SUCCESS;
  }
  CGColorSpaceRef ref = CGColorSpaceCreateWithName(name);
  if (!ref)
    return STATUS_SUCCESS;
  execute_on_main(^{
    layer.colorspace = ref;
    layer.wantsExtendedDynamicRangeContent = WMT_COLORSPACE_IS_HDR(colorspace);
    CGColorSpaceRelease(ref);
  });
  params->ret = true;
  return STATUS_SUCCESS;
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

static NTSTATUS
_WMTGetSecondaryDisplayId(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  EnsureDisplayCacheInitialized();

  uint32_t cached_id = kCGNullDirectDisplay;
  uint64_t observed_gen = 0;
  if (WMTDisplayCacheLookupSecondary(&g_display_cache, &cached_id, &observed_gen)) {
    params->ret = cached_id;
    return STATUS_SUCCESS;
  }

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
  params->ret = result;
  return STATUS_SUCCESS;
}

// Wine numbers the online displays that mirror no other in their order, with the main one and the first exchanged
static NTSTATUS
_WMTGetDisplayId(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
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
  const uint64_t index = params->handle - 1;
  params->ret = index >= count ? kCGNullDirectDisplay
                               : displays[index == 0 ? main_index : index == main_index ? 0 : index];
  return STATUS_SUCCESS;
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

static NTSTATUS
_WMTGetDisplayDescription(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  CGDirectDisplayID display_id = params->handle;
  struct WMTDisplayDescription *desc_out = params->arg.ptr;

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
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTGetDisplayGeneration(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  EnsureDisplayCacheInitialized();
  params->ret = WMTDisplayCacheGeneration(&g_display_cache);
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTGetScreenTiming(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  struct WMTScreenTiming *timing = params->arg.ptr;
  CGDirectDisplayID display_id = timing->display_id;
  memset(timing, 0, sizeof(*timing));

  // an application thread presents, and it has no autorelease pool
  @autoreleasepool {
    if (params->handle && [(id)params->handle isKindOfClass:[MullionMetalHost class]]) {
      MullionMetalHost *host = (MullionMetalHost *)params->handle;
      if (host->macdrv_metal)
        [host followDriverView];
      // the window and its view belong to the main thread
      display_id = atomic_load_explicit(&host->display_id, memory_order_relaxed);
    }
    if (!display_id)
      return STATUS_SUCCESS;

    NSScreen *screen = GetNSScreenForDisplayID(display_id);
    if (!params->handle && display_id != CGMainDisplayID() && (!screen || NSScreen.screens.count != 2))
      return STATUS_SUCCESS;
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
  return STATUS_SUCCESS;
}

struct DisplaySetting {
  uint64_t version;
  enum WMTColorSpace colorspace;
  struct WMTHDRMetadata hdr_metadata;
};

struct DisplaySetting g_display_settings[2] = {{0, 0, {}}, {0, 0, {}}};

static NTSTATUS
CREATES(_MTLLibrary_newFunctionWithConstants)(void *obj) {
  struct unixcall_mtllibrary_newfunction_with_constants *params = obj;
  id<MTLLibrary> library = (id<MTLLibrary>)params->library;
  NSString *name = [[NSString alloc] initWithCString:(char *)params->name.ptr encoding:NSUTF8StringEncoding];
  struct WMTFunctionConstant *constants = (struct WMTFunctionConstant *)params->constants.ptr;
  NSError *err = NULL;
  MTLFunctionConstantValues *values = [[MTLFunctionConstantValues alloc] init];
  for (uint64_t i = 0; i < params->num_constants; i++)
    [values setConstantValue:constants[i].data.ptr type:(MTLDataType)constants[i].type atIndex:constants[i].index];

  params->ret = (obj_handle_t)[library newFunctionWithName:name constantValues:values error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  [name release];
  [values release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTQueryDisplaySetting(void *obj) {
  struct unixcall_query_display_setting *params = obj;
  CGDirectDisplayID display_id = params->display_id;
  struct WMTHDRMetadata *value = params->hdr_metadata.ptr;
  params->ret = false;
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (setting->version) {
    *value = setting->hdr_metadata;
    params->colorspace = setting->colorspace;
    params->ret = true;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTUpdateDisplaySetting(void *obj) {
  struct unixcall_update_display_setting *params = obj;
  CGDirectDisplayID display_id = params->display_id;
  const struct WMTHDRMetadata *value = params->hdr_metadata.ptr;
  struct DisplaySetting *setting = &g_display_settings[display_id == CGMainDisplayID()];
  if (value) {
    setting->hdr_metadata = *value;
    setting->colorspace = params->colorspace;
    setting->version++;
  } else {
    setting->version = 0;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTQueryDisplaySettingForLayer(void *obj) {
  struct unixcall_query_display_setting_for_layer *params = obj;
  CAMetalLayer *layer = (CAMetalLayer *)params->layer;
  struct WMTHDRMetadata *hdr_metadata_out = params->hdr_metadata.ptr;

  // the thunk copies every field back: each is written on every path, the metadata only with a nonzero version
  params->version = 0;
  params->colorspace = WMTColorSpaceSRGB;
  params->edr_value.maximum_edr_color_component_value = 1.0;
  params->edr_value.maximum_potential_edr_color_component_value = 1.0;

  // an application thread presents, and it has no autorelease pool
  @autoreleasepool {
    if (![layer.delegate isKindOfClass:NSView.class])
      return STATUS_SUCCESS;

    NSView *view = (NSView *)layer.delegate;
    if (!view.window)
      return STATUS_SUCCESS;

    if (!view.window.screen)
      return STATUS_SUCCESS;

    NSScreen *screen = view.window.screen;
    // which screen it is matters only once a setting is stored for one, and deviceDescription costs 12 us to ask
    if (g_display_settings[0].version || g_display_settings[1].version) {
      CGDirectDisplayID id = [[[screen deviceDescription] objectForKey:@"NSScreenNumber"] unsignedIntValue];
      struct DisplaySetting *setting = &g_display_settings[id == CGMainDisplayID()];
      *hdr_metadata_out = setting->hdr_metadata;
      params->version = setting->version;
      params->colorspace = setting->colorspace;
    }
    params->edr_value.maximum_edr_color_component_value =
        layer.wantsExtendedDynamicRangeContent ? screen.maximumExtendedDynamicRangeColorComponentValue : 1.0;
    params->edr_value.maximum_potential_edr_color_component_value =
        screen.maximumPotentialExtendedDynamicRangeColorComponentValue;
  }

  return STATUS_SUCCESS;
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

static NTSTATUS
_MTLSharedEvent_setWin32EventAtValue(void *obj) {
  struct unixcall_mtlsharedevent_setevent *params = obj;
  void *nt_event_handle = (void *)params->event_handle;
  shared_event_listener_t q = (shared_event_listener_t)params->shared_event_listener;
  // a caller's handle may be closed, and its value given to another object, before the event has the value: the
  // notification sets the event object through a handle of its own (DUPLICATE_SAME_ACCESS, in this process), which
  // it closes once it has. both run on Wine threads: this one and the listener's runloop. a notification Metal drops,
  // as it does when the event goes, or that comes after the listener stopped, leaves its handle to the listener's
  // thread. a handle that names no object has nothing to set
  bool reference = params->reference;
  void *process = (void *)~(uintptr_t)0;
  if (reference && NtDuplicateObject(process, nt_event_handle, process, &nt_event_handle, 0, 0, 2))
    return STATUS_SUCCESS;
  if (reference && !shared_event_listener_keep(q, nt_event_handle)) {
    NtClose(nt_event_handle);
    return STATUS_SUCCESS;
  }
  WMTListenerHold *hold = [[WMTListenerHold alloc] init];
  atomic_fetch_add_explicit(&q->references, 1, memory_order_relaxed);
  hold->listener = q;
  [(id<MTLSharedEvent>)params->shared_event
      notifyListener:q->shared_listener
             atValue:params->value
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
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_start(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  shared_event_listener_t q = (shared_event_listener_t)params->handle;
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
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_create(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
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
  params->ret = (obj_handle_t)q;
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_destroy(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  shared_event_listener_t q = (shared_event_listener_t)params->handle;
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
  return STATUS_SUCCESS;
}

#else
static NTSTATUS
_MTLSharedEvent_setWin32EventAtValue(void *obj) {
  // nop
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_start(void *obj) {
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_create(void *obj) {
  return STATUS_SUCCESS;
}

static NTSTATUS
_SharedEventListener_destroy(void *obj) {
  return STATUS_SUCCESS;
}

#endif

static NTSTATUS
CREATES(_MTLDevice_newFence)(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newFence];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newEvent)(void *obj) {
  struct unixcall_generic_obj_obj_ret *params = obj;
  params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newEvent];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLBuffer_updateContents(void *obj) {
  struct unixcall_mtlbuffer_updatecontents *params = obj;
  memcpy((void *)((char *)[(id<MTLBuffer>)params->buffer contents] + params->offset), params->data.ptr, params->length);
  if ([(id<MTLBuffer>)params->buffer storageMode] == MTLStorageModeManaged)
    [(id<MTLBuffer>)params->buffer didModifyRange:NSMakeRange(params->offset, params->length)];
  return STATUS_SUCCESS;
}

static bool
get_vm_statistics(vm_statistics64_data_t *stats) {
  mach_port_t host = mach_host_self();
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  kern_return_t result = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)stats, &count);
  mach_port_deallocate(mach_task_self(), host);
  return result == KERN_SUCCESS;
}

static NTSTATUS
_WMTGetMemoryState(void *obj) {
  struct unixcall_get_memory_state *params = obj;
  int level = 1;
  size_t size = sizeof(level);
  if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &size, NULL, 0))
    level = 1;
  params->ret_pressure = level;
  vm_statistics64_data_t stats;
  params->ret_available = 0;
  if (get_vm_statistics(&stats))
    // vm_statistics64 already includes speculative pages in free_count
    params->ret_available =
        ((uint64_t)stats.free_count + stats.inactive_count + stats.purgeable_count) * vm_kernel_page_size;
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTSetThreadQoS(void *obj) {
  struct unixcall_set_thread_qos *params = obj;
  static const qos_class_t classes[] = {QOS_CLASS_BACKGROUND, QOS_CLASS_UTILITY, QOS_CLASS_USER_INITIATED,
                                        QOS_CLASS_USER_INTERACTIVE};
  params->ret = params->level < 4 && pthread_set_qos_class_self_np(classes[params->level], 0) == 0;
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTGetOSVersion(void *obj) {
  struct unixcall_get_os_version *params = obj;
  static NSOperatingSystemVersion version;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    version = [NSProcessInfo processInfo].operatingSystemVersion;
  });
  params->ret_major = version.majorVersion;
  params->ret_minor = version.minorVersion;
  params->ret_patch = version.patchVersion;
  return STATUS_SUCCESS;
}

// cache.c: a path under the user's cache directory unless it is absolute, its directory made
NSString *resolve_cache_dir(NSString *path, bool path_is_file);

static NTSTATUS
CREATES(_MTLDevice_newBinaryArchive)(void *obj) {
  struct unixcall_mtldevice_newbinaryarchive *params = obj;
  NSString *path_str = NULL;
  NSURL *url = NULL;
  MTLBinaryArchiveDescriptor *desc = [[MTLBinaryArchiveDescriptor alloc] init];
  if (params->url.ptr != NULL) {
    path_str = [[NSString alloc] initWithCString:params->url.ptr encoding:NSUTF8StringEncoding];
    url = [[NSURL alloc] initFileURLWithPath:resolve_cache_dir(path_str, true)];
    desc.url = url;
  }
  NSError *err = NULL;
  params->ret_archive = (obj_handle_t)[(id<MTLDevice>)params->device newBinaryArchiveWithDescriptor:desc error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  [desc release];
  if (url)
    [url release];
  if (path_str)
    [path_str release];
  return STATUS_SUCCESS;
}

// the archive's calls run on its own thread, which has no pool: what they autorelease is drained here, or it lives as
// long as the thread (the descriptor its getter returns, with the pipeline's functions and compiled variants)
static NTSTATUS
_MTLBinaryArchive_serialize(void *obj) {
  struct unixcall_mtlbinaryarchive_serialize *params = obj;
  @autoreleasepool {
    NSString *path_str = [[NSString alloc] initWithCString:params->url.ptr encoding:NSUTF8StringEncoding];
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

static NTSTATUS
_MTLBinaryArchive_add(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  @autoreleasepool {
    id<MTLBinaryArchive> archive = (id<MTLBinaryArchive>)params->handle;
    id pipeline = (id)params->arg, descriptor = objc_getAssociatedObject(pipeline, &archive_descriptor);
    NSError *err = nil;
    // the archives the pipeline was looked up in are not asked again: one of them may have been lost to a fault in
    // Metal since, and holds whoever asks it
    [descriptor setBinaryArchives:nil];
    BOOL added = NO;
    if ([descriptor isKindOfClass:MTLRenderPipelineDescriptor.class])
      added = [archive addRenderPipelineFunctionsWithDescriptor:descriptor error:&err];
    else if ([descriptor isKindOfClass:MTLComputePipelineDescriptor.class])
      added = [archive addComputePipelineFunctionsWithDescriptor:descriptor error:&err];
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
    else if (@available(macOS 15, *)) {
      if ([descriptor isKindOfClass:MTLMeshRenderPipelineDescriptor.class])
        added = [archive addMeshRenderPipelineFunctionsWithDescriptor:descriptor error:&err];
      else if ([descriptor isKindOfClass:MTLTileRenderPipelineDescriptor.class])
        added = [archive addTileRenderPipelineFunctionsWithDescriptor:descriptor error:&err];
    }
#endif
    objc_setAssociatedObject(pipeline, &archive_descriptor, nil, OBJC_ASSOCIATION_RETAIN);
    if (!added) {
      fprintf(
          stderr, "mullion: could not archive pipeline: %s\n",
          err ? err.localizedDescription.UTF8String : "unsupported pipeline descriptor"
      );
      return STATUS_UNSUCCESSFUL;
    }
  }
  return STATUS_SUCCESS;
}

@interface MTLSharedTextureHandle ()

- (MTLSharedTextureHandle *)initWithMachPort:(mach_port_t)port;
- (mach_port_t)createMachPort;

@end

static NTSTATUS
CREATES(_MTLDevice_newSharedTexture)(void *obj) {
  struct unixcall_mtldevice_newtexture *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTTextureInfo *info = params->info.ptr;

  if (info->mach_port) {
    MTLSharedTextureHandle *handle = [[MTLSharedTextureHandle alloc] initWithMachPort:info->mach_port];
    id<MTLTexture> ret = [device newSharedTextureWithHandle:handle];
    extract_texture_descriptor(ret, info);
    params->ret = (obj_handle_t)ret;
    info->gpu_resource_id = [ret gpuResourceID]._impl;
    [handle release];
  } else {
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    fill_texture_descriptor(desc, info);
    id<MTLTexture> ret = [device newSharedTextureWithDescriptor:desc];
    MTLSharedTextureHandle *handle = [ret newSharedTextureHandle];
    params->ret = (obj_handle_t)ret;
    info->gpu_resource_id = [ret gpuResourceID]._impl;
    info->mach_port = [handle createMachPort]; // implicitly add ref to underlying IOSurface
    [handle release];
    [desc release];
  }

  return STATUS_SUCCESS;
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
static NTSTATUS
_WMTBootstrapRegister(void *obj) {
  struct unixcall_bootstrap *params = obj;
  mach_port_t bp;

  if (!params->object || task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return STATUS_UNSUCCESSFUL;
  struct shared_name *entry = calloc(1, sizeof(*entry));
  if (!entry || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &entry->receive) != KERN_SUCCESS) {
    free(entry);
    mach_port_deallocate(mach_task_self(), bp);
    return STATUS_UNSUCCESSFUL;
  }
  memcpy(entry->name, params->name, sizeof(entry->name));
  entry->name[sizeof(entry->name) - 1] = 0;
  /* the name hands out a send right of its own to the object's port, which must be one */
  entry->port = params->mach_port;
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
    return STATUS_UNSUCCESSFUL;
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
  shared_name_keep(entry, (id)params->object);
  dispatch_resume(entry->source);
  return STATUS_SUCCESS;
}

/* a send right to the port of the object registered under the name: this process's own, or the answer of the
 * process that registered it. a name of this process's own is held until WMTBootstrapKeep passes the hold to the
 * object made from the port, or drops it, so the name cannot go in between */
static NTSTATUS
_WMTBootstrapLookUp(void *obj) {
  struct unixcall_bootstrap *params = obj;
  mach_port_t bp, name_port = 0, reply_port;

  params->mach_port = 0;
  params->name[sizeof(params->name) - 1] = 0;
  pthread_mutex_lock(&shared_names_lock);
  struct shared_name *entry = shared_name_find(params->name);
  if (entry && mach_port_mod_refs(mach_task_self(), entry->port, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS) {
    entry->objects++;
    params->mach_port = entry->port;
  }
  pthread_mutex_unlock(&shared_names_lock);
  if (entry)
    return params->mach_port ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;

  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return STATUS_UNSUCCESSFUL;
  kern_return_t kr = bootstrap_look_up(bp, params->name, &name_port);
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS)
    return STATUS_UNSUCCESSFUL;
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply_port) != KERN_SUCCESS) {
    mach_port_deallocate(mach_task_self(), name_port);
    return STATUS_UNSUCCESSFUL;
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
      params->mach_port = msg.reply.port.name;
    else
      mach_msg_destroy(&msg.reply.header);
  }
  mach_port_mod_refs(mach_task_self(), reply_port, MACH_PORT_RIGHT_RECEIVE, -1);
  mach_port_deallocate(mach_task_self(), name_port);
  return params->mach_port ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

/* passes the hold WMTBootstrapLookUp took on a name of this process to `object`, made from the port, which then
 * keeps the name as its registrant does; without an object the hold is dropped. a name another process registered
 * is kept by that process's objects alone */
static NTSTATUS
_WMTBootstrapKeep(void *obj) {
  struct unixcall_bootstrap *params = obj;
  params->name[sizeof(params->name) - 1] = 0;
  pthread_mutex_lock(&shared_names_lock);
  struct shared_name *entry = shared_name_find(params->name);
  pthread_mutex_unlock(&shared_names_lock);
  if (entry && params->object)
    shared_name_keep(entry, (id)params->object);
  else if (entry)
    shared_name_release(entry);
  return STATUS_SUCCESS;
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

static NTSTATUS
CREATES(_MTLSharedEvent_createMachPort)(void *obj) {
  struct unixcall_mtlsharedevent_createmachport *params = obj;
  id<MTLSharedEvent> event = (id<MTLSharedEvent>)params->event;
  MTLSharedEventHandle *handle = [event newSharedEventHandle];
  mach_port_t port = [handle eventPort];
  
  // The eventPort method returns a send right that's owned by the handle.
  // We need to add our own send right since we're keeping the port but releasing the handle.
  // This increments the send right count so the port remains valid.
  mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1);
  
  params->ret_mach_port = port;
  [handle release];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newSharedEventWithMachPort)(void *obj) {
  struct unixcall_mtldevice_newsharedeventwithmachport *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  id<MTLDeviceSPI> deviceSPI = (id<MTLDeviceSPI>)device;
  params->ret_event = (obj_handle_t)[deviceSPI newSharedEventWithMachPort:params->mach_port];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLRenderPipelineState_maxTotalThreadgroupsPerMeshGrid(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = [(id<MTLRenderPipelineState>)params->handle maxTotalThreadgroupsPerMeshGrid];
  // an M4 reports 2^20, yet a grid of 2^20 threadgroups runs none of them: the Metal feature set tables'
  // 1048575 ("Maximum threadgroups per mesh shader grid") is the limit the GPU honours
  if (params->ret > 1048575)
    params->ret = 1048575;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_supportsPlacementSparse(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  id<MTLDeviceSPI> device = (id<MTLDeviceSPI>)params->handle;
  params->ret = 0;
  if (@available(macOS 26.4, *))
    params->ret = [device supportsPlacementSparse];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_sparseTileSize(void *obj) {
  struct unixcall_sparse_tile_size *params = obj;
  MTLSize size = [(id<MTLDevice>)params->device sparseTileSizeWithTextureType:(MTLTextureType)params->type
                                                                   pixelFormat:to_metal_pixel_format(params->format)
                                                                   sampleCount:params->sample_count
                                                                sparsePageSize:(MTLSparsePageSize)params->page_size];
  params->ret = (struct WMTSize){size.width, size.height, size.depth};
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newPlacementSparseBuffer)(void *obj) {
  struct unixcall_new_placement_sparse_buffer *params = obj;
  id<MTLBuffer> buffer = nil;
  if (@available(macOS 26.0, *))
    buffer = [(id<MTLDevice>)params->device newBufferWithLength:params->length
                                                        options:(MTLResourceOptions)params->options
                                        placementSparsePageSize:(MTLSparsePageSize)params->page_size];
  params->ret = (obj_handle_t)buffer;
  params->gpu_address = [buffer gpuAddress];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_sparseTail(void *obj) {
  struct unixcall_sparse_tail *params = obj;
  id<MTLTexture> texture = (id<MTLTexture>)params->texture;
  params->first_mip = [texture firstMipmapInTail];
  params->bytes = [texture tailSizeInBytes];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_sparseTailHolds(void *obj) {
  struct unixcall_sparse_tail_holds *params = obj;
  params->ret = 1;
  params->first_mip = 0;
  params->bytes = 0;
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      id<MTLDevice> device = (id<MTLDevice>)params->device;
      struct WMTTextureInfo info = *(const struct WMTTextureInfo *)params->info.ptr;
      MTLSparsePageSize page_size = (MTLSparsePageSize)info.placement_sparse_page_size;
      if (!page_size || info.sample_count > 1 || !params->block_bytes || !params->block_width || !params->block_height)
        return STATUS_SUCCESS;
      MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
      fill_texture_descriptor(desc, &info);
      desc.storageMode = MTLStorageModePrivate;
      id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
      [desc release];
      if (!texture)
        return STATUS_SUCCESS;
      NSUInteger first = texture.firstMipmapInTail, mips = texture.mipmapLevelCount;
      params->first_mip = first;
      params->bytes = texture.tailSizeInBytes;
      NSUInteger page = [device sparseTileSizeInBytesForSparsePageSize:page_size];
      if (first >= mips || !params->bytes || !page) {
        [texture release];
        return STATUS_SUCCESS;
      }
      // the tail's pages, along x, as the queue maps a texture's packed tiles (Tiling::place)
      NSUInteger pages = (params->bytes + page - 1) / page;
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
        rows[m] = (w + params->block_width - 1) / params->block_width * params->block_bytes;
        images[m] = (h + params->block_height - 1) / params->block_height * rows[m];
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
          for (NSUInteger m = first; m < mips && m < 32 && params->ret; m++) {
            NSUInteger d = info.type == WMTTextureType3D ? MAX(1, info.depth >> m) : 1;
            for (NSUInteger i = 0; i < images[m] * d; i++)
              if (bytes[offsets[m] + i] != (unsigned char)(0x40 + m)) {
                params->ret = 0;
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
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newMTL4CommandQueue)(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  params->ret = 0;
  if (@available(macOS 26.0, *))
    params->ret = (obj_handle_t)[(id<MTLDevice>)params->handle newMTL4CommandQueue];
  return STATUS_SUCCESS;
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

static NTSTATUS
_MTL4CommandQueue_updateMappings(void *obj) {
  struct unixcall_mtl4_mappings *params = obj;
  if (@available(macOS 26.0, *)) {
    id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)params->queue;
    if (params->texture)
      [queue updateTextureMappings:(id<MTLTexture>)params->resource
                              heap:(id<MTLHeap>)params->other
                        operations:params->operations.ptr
                             count:params->count];
    else
      [queue updateBufferMappings:(id<MTLBuffer>)params->resource
                             heap:(id<MTLHeap>)params->other
                       operations:params->operations.ptr
                            count:params->count];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandQueue_copyMappings(void *obj) {
  struct unixcall_mtl4_mappings *params = obj;
  if (@available(macOS 26.0, *)) {
    id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)params->queue;
    if (params->texture)
      [queue copyTextureMappingsFromTexture:(id<MTLTexture>)params->resource
                                  toTexture:(id<MTLTexture>)params->other
                                 operations:params->operations.ptr
                                      count:params->count];
    else
      [queue copyBufferMappingsFromBuffer:(id<MTLBuffer>)params->resource
                                 toBuffer:(id<MTLBuffer>)params->other
                               operations:params->operations.ptr
                                    count:params->count];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandQueue_signalEvent(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *params = obj;
  if (@available(macOS 26.0, *))
    [(id<MTL4CommandQueue>)params->handle signalEvent:(id<MTLEvent>)params->arg0 value:params->arg1];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandQueue_event(void *obj) {
  struct unixcall_mtl4_event *params = obj;
  if (@available(macOS 26.0, *)) {
    id<MTL4CommandQueue> queue = (id<MTL4CommandQueue>)params->queue;
    id<MTLEvent> event = (id<MTLEvent>)params->event;
    if (params->wait)
      [queue waitForEvent:event value:params->value];
    else
      [queue signalEvent:event value:params->value];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_gpuCoreCount(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  uint64_t registry_id = [(id<MTLDevice>)params->handle registryID];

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
      params->ret = cache[i].core_count;
      pthread_mutex_unlock(&cache_mutex);
      return STATUS_SUCCESS;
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

  params->ret = cores;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_sampleTimestamps(void *obj) {
  struct unixcall_mtldevice_sampletimestamps *params = obj;
  MTLTimestamp cpu, gpu;
  [(id<MTLDevice>)params->device sampleTimestamps:&cpu gpuTimestamp:&gpu];
  params->cpu_timestamp = cpu;
  params->gpu_timestamp = gpu;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLSharedEvent_waitUntilSignaledValue(void *obj) {
  struct unixcall_mtlsharedevent_waituntilsignaledvalue *params = obj;
  bool timeout = [(id<MTLSharedEvent>)params->event waitUntilSignaledValue:params->value timeoutMS:params->timeout_ms];
  params->ret_timeout = timeout;
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLCounterSampleBuffer_newTimestampBuffer)(void *obj) {
  struct unixcall_mtlcountersamplebuffer_newtimestampbuffer *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;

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
  desc.sampleCount = params->sample_count;
  desc.storageMode = params->shared ? MTLStorageModeShared : MTLStorageModePrivate;

  NSError *error = nil;
  params->ret = (obj_handle_t)[device newCounterSampleBufferWithDescriptor:desc error:&error];

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCounterSampleBuffer_resolveCounterRange(void *obj) {
  struct unixcall_mtlcountersamplebuffer_resolvecounterrange *params = obj;
  id<MTLCounterSampleBuffer> sample_buffer = (id<MTLCounterSampleBuffer>)params->sample_buffer;

  @autoreleasepool {
    NSData *data = [sample_buffer resolveCounterRange:NSMakeRange(params->start, params->len)];
    if (data && params->data_out.ptr) {
      [data getBytes:params->data_out.ptr length:params->data_length];
    }
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_blitCommandEncoderWithSampleBuffers(void *obj) {
  struct unixcall_mtlcommandbuffer_blitcommandencoderwithsamplebuffers *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->cmdbuf;
  struct WMTSampleBufferAttachmentInfo *attachments = params->attachments.ptr;

  MTLBlitPassDescriptor *blit_desc = [[MTLBlitPassDescriptor alloc] init];
  for (uint64_t i = 0; i < params->num_attachments; i++) {
    MTLBlitPassSampleBufferAttachmentDescriptor *desc = blit_desc.sampleBufferAttachments[i];
    desc.sampleBuffer = (id<MTLCounterSampleBuffer>)attachments[i].sample_buffer;
    desc.startOfEncoderSampleIndex = attachments[i].start_of_encoder_sample_index;
    desc.endOfEncoderSampleIndex = attachments[i].end_of_encoder_sample_index;
  }

  params->ret = (obj_handle_t)[cmdbuf blitCommandEncoderWithDescriptor:blit_desc];

  [blit_desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_property(void *obj) {
  struct unixcall_generic_obj_uint64_uint64_ret *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->handle;
  double ns = 1000000000;
  switch (params->arg) {
  case WMTCommandBufferPropertyKernelStartTime:
    params->ret = (uint64_t)([cmdbuf kernelStartTime] * ns);
    break;
  case WMTCommandBufferPropertyKernelEndTime:
    params->ret = (uint64_t)([cmdbuf kernelEndTime] * ns);
    break;
  case WMTCommandBufferPropertyGPUStartTime:
    params->ret = (uint64_t)([cmdbuf GPUStartTime] * ns);
    break;
  case WMTCommandBufferPropertyGPUEndTime:
    params->ret = (uint64_t)([cmdbuf GPUEndTime] * ns);
    break;
  default:
    params->ret = 0;
    break;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newTileRenderPipelineState)(void *obj) {
  struct unixcall_mtldevice_newrenderpso *params = obj;
  const struct WMTTileRenderPipelineInfo *info = params->info.ptr;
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

  MTLPipelineOption options = MTLPipelineOptionNone;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (info->num_binary_archives_for_lookup && info->binary_archives_for_lookup.ptr)
      descriptor.binaryArchives = [NSArray arrayWithObjects:(id<MTLBinaryArchive> *)info->binary_archives_for_lookup.ptr
                                                      count:info->num_binary_archives_for_lookup];
    options = info->fail_on_binary_archive_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
  }
#endif
  NSError *err = NULL;
  params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newRenderPipelineStateWithTileDescriptor:descriptor
                                                                                                  options:options
                                                                                               reflection:nil
                                                                                                    error:&err];
  params->ret_error = (obj_handle_t)[err retain];
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 150000
  if (@available(macOS 15, *)) {
    if (params->ret_pso && info->keep_for_binary_archive)
      objc_setAssociatedObject((id)params->ret_pso, &archive_descriptor, descriptor, OBJC_ASSOCIATION_RETAIN);
  }
#endif
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newResidencySet)(void *obj) {
  struct unixcall_mtldevice_newresidencyset *params = obj;
  NSError *err = NULL;
  MTLResidencySetDescriptor *descriptor = [[MTLResidencySetDescriptor alloc] init];
  descriptor.initialCapacity = params->init_capacity;
  params->ret_set = (obj_handle_t)[(id<MTLDevice>)params->device newResidencySetWithDescriptor:descriptor error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  [descriptor release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLResidencySet_addAllocations(void *obj) {
  struct unixcall_mtlresidencyset_addallocations *params = obj;
  id<MTLResidencySet> set = (id<MTLResidencySet>)params->set;
  [set addAllocations:(id<MTLAllocation> const *)params->allocations.ptr count:params->count];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLResidencySet_removeAllocations(void *obj) {
  struct unixcall_mtlresidencyset_addallocations *params = obj;
  id<MTLResidencySet> set = (id<MTLResidencySet>)params->set;
  [set removeAllocations:(id<MTLAllocation> const *)params->allocations.ptr count:params->count];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLResidencySet_removeAllAllocations(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  id<MTLResidencySet> set = (id<MTLResidencySet>)params->handle;
  [set removeAllAllocations];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLResidencySet_commit(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  id<MTLResidencySet> set = (id<MTLResidencySet>)params->handle;
  [set commit];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLResidencySet_requestResidency(void *obj) {
  struct unixcall_generic_obj_noret *params = obj;
  [(id<MTLResidencySet>)params->handle requestResidency];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandQueue_addResidencySet(void *obj) {
  struct unixcall_generic_obj_obj_noret *params = obj;
  id<MTLCommandQueue> queue = (id<MTLCommandQueue>)params->handle;
  id<MTLResidencySet> set = (id<MTLResidencySet>)params->arg;
  [queue addResidencySet:set];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newHeap)(void *obj) {
  struct unixcall_mtldevice_newheap *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTHeapInfo const *info = params->info.ptr;
  MTLHeapDescriptor *desc = [[MTLHeapDescriptor alloc] init];
  desc.resourceOptions = (MTLResourceOptions)info->options;
  desc.type = (MTLHeapType)info->type;
  if (desc.type == MTLHeapTypeSparse)
    desc.sparsePageSize = (MTLSparsePageSize)info->sparse_page_size;
  else if (@available(macOS 26.0, *))
    desc.maxCompatiblePlacementSparsePageSize = (MTLSparsePageSize)info->sparse_page_size;
  desc.size = info->size;

  params->ret = (obj_handle_t)[device newHeapWithDescriptor:desc];

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_heapBufferSizeAndAlign(void *obj) {
  struct unixcall_mtldevice_heapbuffersizeandalign *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  MTLSizeAndAlign ret =
      [device heapBufferSizeAndAlignWithLength:params->length options:(MTLResourceOptions)params->options];
  params->ret = (struct WMTSizeAndAlign){ret.size, ret.align};
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_heapTextureSizeAndAlign(void *obj) {
  struct unixcall_mtldevice_heaptexturesizeandalign *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  struct WMTTextureInfo *info = params->info.ptr;
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);
  MTLSizeAndAlign ret = [device heapTextureSizeAndAlignWithDescriptor:desc];
  params->ret = (struct WMTSizeAndAlign){ret.size, ret.align};
  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLHeap_newBuffer)(void *obj) {
  struct unixcall_mtlheap_newbuffer *params = obj;
  id<MTLHeap> heap = (id<MTLHeap>)params->heap;
  struct WMTBufferInfo *info = params->info.ptr;
  id<MTLBuffer> buffer;
  if (~params->offset == 0)
    buffer = [heap newBufferWithLength:info->length options:(enum MTLResourceOptions)info->options];
  else
    buffer =
        [heap newBufferWithLength:info->length options:(enum MTLResourceOptions)info->options offset:params->offset];
  info->memory.ptr = [heap storageMode] == MTLStorageModePrivate ? NULL : [buffer contents];

  params->ret = (obj_handle_t)buffer;
  info->gpu_address = [buffer gpuAddress];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLHeap_newTexture)(void *obj) {
  struct unixcall_mtlheap_newtexture *params = obj;
  id<MTLHeap> heap = (id<MTLHeap>)params->heap;
  struct WMTTextureInfo *info = params->info.ptr;
  MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
  fill_texture_descriptor(desc, info);

  id<MTLTexture> ret;
  if (~params->offset == 0)
    ret = [heap newTextureWithDescriptor:desc];
  else
    ret = [heap newTextureWithDescriptor:desc offset:params->offset];
  params->ret = (obj_handle_t)ret;
  info->gpu_resource_id = [ret gpuResourceID]._impl;
  info->mach_port = 0;

  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newIndirectCommandBuffer)(void *obj) {
  struct unixcall_mtldevice_newicb *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;

  struct WMTIndirectCommandBufferInfo *info = params->info.ptr;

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
                                     maxCommandCount:params->max_count
                                             options:(MTLResourceOptions)params->options];
  params->ret = (obj_handle_t)icb;
  info->gpu_resource_id = [icb gpuResourceID]._impl;
  [desc release];
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newLibraryWithSource)(void *obj) {
  struct unixcall_mtldevice_newlibrarywithsource *params = obj;
  id<MTLDevice> device = (id<MTLDevice>)params->device;
  NSString *source =
      [[NSString alloc] initWithBytes:params->source.ptr length:params->length encoding:NSASCIIStringEncoding];
  NSError *err = NULL;
  // without options Metal compiles for the language version of the SDK the host program was linked against, which
  // may predate what the source uses (a Wine loader linked against an old SDK gets MSL 2.4, without mesh shaders):
  // ask for the newest this macOS has
  MTLCompileOptions *options = [[MTLCompileOptions alloc] init];
  if (@available(macOS 26.0, *))
    options.languageVersion = MTLLanguageVersion4_0;
  else
    options.languageVersion = MTLLanguageVersion3_2;
  params->ret_library = (obj_handle_t)[device newLibraryWithSource:source options:options error:&err];
  params->ret_error = (obj_handle_t)[err retain];
  [options release];
  [source release];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLTexture_getBytes(void *obj) {
  struct unixcall_mtltexture_replaceregion *params = obj;
  [(id<MTLTexture>)params->texture getBytes:params->data.ptr
                                bytesPerRow:params->bytes_per_row
                              bytesPerImage:params->bytes_per_image
                                 fromRegion:MTLRegionMake3D(
                                                params->origin.x, params->origin.y, params->origin.z,
                                                params->size.width, params->size.height, params->size.depth
                                            )
                                mipmapLevel:params->level
                                      slice:params->slice];
  return STATUS_SUCCESS;
}

/*
 * Definition from cache.c
 */

NTSTATUS _CacheReader_alloc_init(void *obj);
NTSTATUS _CacheReader_get(void *obj);
NTSTATUS _CacheWriter_alloc_init(void *obj);
NTSTATUS _CacheWriter_set(void *obj);
NTSTATUS _CacheWriter_finish(void *obj);
NTSTATUS _WMTSetMetalShaderCachePath(void *obj);
NTSTATUS _WMTRemoveOtherVersions(void *obj);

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

static NTSTATUS
_MTLDevice_accelerationStructureSizes(void *obj) {
  struct unixcall_mtldevice_accelerationstructuresizes *params = obj;
  struct WMTAccelerationStructureInfo *info = params->info.ptr;
  @autoreleasepool {
    MTLAccelerationStructureSizes sizes = [(id<MTLDevice>)params->device
        accelerationStructureSizesWithDescriptor:acceleration_structure_descriptor(info)];
    info->size = sizes.accelerationStructureSize;
    info->build_scratch_size = sizes.buildScratchBufferSize;
    info->refit_scratch_size = sizes.refitScratchBufferSize;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTLDevice_newAccelerationStructure)(void *obj) {
  struct unixcall_mtldevice_newaccelerationstructure *params = obj;
  id<MTLAccelerationStructure> structure =
      [(id<MTLDevice>)params->device newAccelerationStructureWithSize:params->size];
  params->ret = (obj_handle_t)structure;
  params->ret_gpu_resource_id = structure.gpuResourceID._impl;
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLAccelerationStructureCommandEncoder_encodeCommands(void *obj) {
  struct unixcall_generic_obj_cmd_noret *params = obj;
  const struct wmtcmd_base *next = params->cmd_head.ptr;
  id<MTLAccelerationStructureCommandEncoder> encoder = (id<MTLAccelerationStructureCommandEncoder>)params->encoder;
  while (next) {
    @autoreleasepool {
      switch ((enum WMTAccelerationStructureCommandType)next->type) {
      default:
        assert(!next->type && "unhandled acceleration structure command type");
        break;
      case WMTAccelerationStructureCommandBuild: {
        struct wmtcmd_accelerationstructure_build *body = (struct wmtcmd_accelerationstructure_build *)next;
        MTLAccelerationStructureDescriptor *desc = acceleration_structure_descriptor(&body->info);
        if (body->src)
          [encoder refitAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                                   descriptor:desc
                                  destination:(id<MTLAccelerationStructure>)body->dst
                                scratchBuffer:(id<MTLBuffer>)body->scratch
                          scratchBufferOffset:body->scratch_offset];
        else
          [encoder buildAccelerationStructure:(id<MTLAccelerationStructure>)body->dst
                                   descriptor:desc
                                scratchBuffer:(id<MTLBuffer>)body->scratch
                          scratchBufferOffset:body->scratch_offset];
        break;
      }
      case WMTAccelerationStructureCommandCopy: {
        struct wmtcmd_accelerationstructure_copy *body = (struct wmtcmd_accelerationstructure_copy *)next;
        [encoder copyAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                   toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandCopyAndCompact: {
        struct wmtcmd_accelerationstructure_copy *body = (struct wmtcmd_accelerationstructure_copy *)next;
        [encoder copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                             toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandWriteCompactedSize: {
        struct wmtcmd_accelerationstructure_write_compacted_size *body =
            (struct wmtcmd_accelerationstructure_write_compacted_size *)next;
        [encoder writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)body->structure
                                                toBuffer:(id<MTLBuffer>)body->buffer
                                                  offset:body->offset
                                            sizeDataType:MTLDataTypeULong];
        break;
      }
      case WMTAccelerationStructureCommandWaitForFence: {
        struct wmtcmd_accelerationstructure_fence_op *body = (struct wmtcmd_accelerationstructure_fence_op *)next;
        [encoder waitForFence:(id<MTLFence>)body->fence];
        break;
      }
      case WMTAccelerationStructureCommandUpdateFence: {
        struct wmtcmd_accelerationstructure_fence_op *body = (struct wmtcmd_accelerationstructure_fence_op *)next;
        [encoder updateFence:(id<MTLFence>)body->fence];
        break;
      }
      }
    }
    next = next->next.ptr;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_newLinkedComputePipelineState(void *obj) {
  struct unixcall_mtldevice_newlinkedcomputepso *params = obj;
  const struct WMTLinkedComputePipelineInfo *info = params->info.ptr;
  @autoreleasepool {
    MTLComputePipelineDescriptor *descriptor = [[MTLComputePipelineDescriptor alloc] init];
    NSError *err = NULL;
    MTLLinkedFunctions *linked = [MTLLinkedFunctions linkedFunctions];
    linked.functions = [NSArray arrayWithObjects:(id<MTLFunction> *)info->functions.ptr count:info->function_count];
    descriptor.computeFunction = (id<MTLFunction>)info->compute_function;
    descriptor.linkedFunctions = linked;
    descriptor.maxCallStackDepth = info->max_call_stack_depth;
    params->ret_pso = (obj_handle_t)[(id<MTLDevice>)params->device newComputePipelineStateWithDescriptor:descriptor
                                                                                               options:MTLPipelineOptionNone
                                                                                            reflection:nil
                                                                                                 error:&err];
    params->ret_error = (obj_handle_t)[err retain];
    [descriptor release];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLComputePipelineState_newVisibleFunctionTable(void *obj) {
  struct unixcall_mtlcomputepso_newvisiblefunctiontable *params = obj;
  id<MTLComputePipelineState> pso = (id<MTLComputePipelineState>)params->pso;
  const obj_handle_t *functions = params->functions.ptr;
  @autoreleasepool {
    MTLVisibleFunctionTableDescriptor *descriptor = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
    descriptor.functionCount = params->function_count;
    id<MTLVisibleFunctionTable> table = [pso newVisibleFunctionTableWithDescriptor:descriptor];
    for (uint64_t i = 0; i < params->function_count; i++)
      if (functions[i])
        [table setFunction:[pso functionHandleWithFunction:(id<MTLFunction>)functions[i]] atIndex:i];
    params->ret = (obj_handle_t)table;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLCommandBuffer_sampledCommandEncoder(void *obj) {
  struct unixcall_mtlcommandbuffer_sampledcommandencoder *params = obj;
  id<MTLCommandBuffer> cmdbuf = (id<MTLCommandBuffer>)params->cmdbuf;
  const struct WMTSampleBufferAttachmentInfo *samples = params->samples.ptr;
  if (params->type == WMTSampledRender) {
    struct unixcall_generic_obj_uint64_obj_ret render = {params->cmdbuf, (uint64_t)params->render_info.ptr, 0};
    NTSTATUS status = renderCommandEncoder(&render, samples);
    params->ret = render.ret;
    return status;
  }
  if (params->type == WMTSampledAccelerationStructure) {
    MTLAccelerationStructurePassDescriptor *desc = [[MTLAccelerationStructurePassDescriptor alloc] init];
    desc.sampleBufferAttachments[0].sampleBuffer = (id<MTLCounterSampleBuffer>)samples->sample_buffer;
    desc.sampleBufferAttachments[0].startOfEncoderSampleIndex = samples->start_of_encoder_sample_index;
    desc.sampleBufferAttachments[0].endOfEncoderSampleIndex = samples->end_of_encoder_sample_index;
    params->ret = (obj_handle_t)[cmdbuf accelerationStructureCommandEncoderWithDescriptor:desc];
    [desc release];
  } else {
    MTLComputePassDescriptor *desc = [[MTLComputePassDescriptor alloc] init];
    desc.dispatchType = params->type == WMTSampledConcurrentCompute ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial;
    desc.sampleBufferAttachments[0].sampleBuffer = (id<MTLCounterSampleBuffer>)samples->sample_buffer;
    desc.sampleBufferAttachments[0].startOfEncoderSampleIndex = samples->start_of_encoder_sample_index;
    desc.sampleBufferAttachments[0].endOfEncoderSampleIndex = samples->end_of_encoder_sample_index;
    params->ret = (obj_handle_t)[cmdbuf computeCommandEncoderWithDescriptor:desc];
    [desc release];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTDiagWrite(void *obj) {
  struct unixcall_wmtdiag_write *params = obj;
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static FILE *file;
  static bool opened;
  params->ret = getpid();
  if (!params->lines.ptr)
    return STATUS_SUCCESS;
  pthread_mutex_lock(&lock);
  if (!opened) {
    opened = true;
    NSString *path =
        [NSString stringWithFormat:@"%s/mullion-%u.diag", (const char *)params->directory.ptr, params->ret];
    file = fopen(path.fileSystemRepresentation, "w");
    if (!file)
      perror("mullion-diag: open record");
  }
  if (!file || fwrite(params->lines.ptr, 1, params->length, file) != params->length || fflush(file)) {
    params->ret = 0;
    if (file)
      perror("mullion-diag: write record");
  }
  pthread_mutex_unlock(&lock);
  return STATUS_SUCCESS;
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

static NTSTATUS
_WMTTraceWrite(void *obj) {
  @autoreleasepool {
    struct unixcall_wmttrace_write *params = obj;
    static bool opened;
    pthread_mutex_lock(&trace_lock);
    if (!opened) {
      opened = true;
      trace_started = mach_absolute_time();
      NSString *directory = params->directory.ptr ? [NSString stringWithUTF8String:params->directory.ptr] : nil;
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
        fprintf(stderr, "mullion: trace log in '%s': %s\n",
                params->directory.ptr ? (const char *)params->directory.ptr : "",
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
        if (params->memory_samples) {
          pthread_t sampler;
          if (!pthread_create(&sampler, NULL, trace_memory_sampler, NULL))
            pthread_detach(sampler);
        }
      }
    }
    if (params->encoder_errors)
      __atomic_store_n(&encoder_errors, true, __ATOMIC_RELAXED);
    if (trace_file && params->lines.ptr)
      trace_lines(params->lines.ptr, params->length);
    params->ret = trace_file != NULL;
    pthread_mutex_unlock(&trace_lock);
  }
  return STATUS_SUCCESS;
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
    struct WMTFlightEntry *entries = (struct WMTFlightEntry *)params->records.ptr;
    const char *given = params->directory.ptr;
    NSString *directory = (given && *given) ? [NSString stringWithUTF8String:given]
                                            : [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/Mullion"];
    if (!directory) {
      fprintf(stderr, "mullion: flight record: invalid directory path\n");
      return STATUS_SUCCESS;
    }
    [[NSFileManager defaultManager] createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil
                                                    error:nil];
    NSString *path = [directory
        stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.flight", (const char *)params->executable.ptr]];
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
    fprintf(file, "== %s, process %d, %llu records (%llu overwritten, %llu lost), times in ms before the dump\n",
            (const char *)params->reason.ptr, getpid(), params->count, params->overwritten, params->lost);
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
    fprintf(stderr, "mullion: flight record of %s in %s\n", (const char *)params->reason.ptr,
            path.fileSystemRepresentation);
    return STATUS_SUCCESS;
  }
}

static NTSTATUS
_WMTGPUStatistics(void *obj) {
  struct unixcall_wmtgpu_statistics *params = obj;
  io_service_t entry = IOServiceGetMatchingService(
      kIOMainPortDefault, IORegistryEntryIDMatching([(id<MTLDevice>)params->device registryID])
  );
  NSDictionary *statistics =
      entry ? (NSDictionary *)IORegistryEntryCreateCFProperty(entry, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0)
            : nil;
  NSMutableString *text = [[NSMutableString alloc] init];
  for (NSString *name in statistics)
    if ([statistics[name] isKindOfClass:[NSNumber class]])
      [text appendFormat:@"\t%@=%lld", name, [statistics[name] longLongValue]];
  params->ret = strlen(text.UTF8String);
  if (params->buffer.ptr && params->size >= params->ret)
    memcpy(params->buffer.ptr, text.UTF8String, params->ret);
  [text release];
  [statistics release];
  if (entry)
    IOObjectRelease(entry);
  return STATUS_SUCCESS;
}

/* whether a sparse read of a writable placement sparse texture answers for residency by tile where the shader gave a
 * texel: an M3 Max with macOS 26.6 did (sparse_read(p) told of tile p, and of the texel only as sparse_read(p / tile
 * size)), the same GPU with macOS 27.2 does not, and Apple documents neither. so the GPU is asked: of a texture of
 * four tiles by four the second tile of the first row is mapped alone, and a kernel reads the texel in that tile's
 * middle and the texel whose coordinates are the tile's, (1, 0), which lies in the first tile. where texels are read
 * the first is resident and the second is not, where tiles are read it is the other way round. any other answer, or
 * a GPU without such textures, says texels */
static NTSTATUS
_MTLDevice_sparseResidencyInTiles(void *obj) {
  struct unixcall_generic_obj_uint64_ret *params = obj;
  id<MTLDeviceSPI> device = (id<MTLDeviceSPI>)params->handle;
  params->ret = 0;
  if (@available(macOS 26.4, *)) {
    @autoreleasepool {
      const MTLSparsePageSize page_size = MTLSparsePageSize16;
      NSUInteger page = [device supportsPlacementSparse] ? [device sparseTileSizeInBytesForSparsePageSize:page_size] : 0;
      if (!page)
        return STATUS_SUCCESS;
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
          params->ret = answers[0] == 0 && answers[1] == 1;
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
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTPresentStatistics_new(void *obj) {
  struct unixcall_generic_obj_ret *params = obj;
  struct WMTPresentStatistics statistics = {0};
  params->ret = (obj_handle_t)[[NSMutableData alloc] initWithBytes:&statistics length:sizeof(statistics)];
  return STATUS_SUCCESS;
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

static NTSTATUS
_MetalDrawable_countPresent(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *params = obj;
  NSMutableData *data = (NSMutableData *)params->arg0;
  uint64_t number = params->arg1;
  if (!params->handle) {
    count_present(data, number, CACurrentMediaTime());
    return STATUS_SUCCESS;
  }
  // the copied handler keeps `data` until it runs; a drawable that was never shown has a presentedTime of 0
  [(id<MTLDrawable>)params->handle addPresentedHandler:^(id<MTLDrawable> drawable) {
    if (drawable.presentedTime)
      count_present(data, number, drawable.presentedTime);
  }];
  return STATUS_SUCCESS;
}

static NTSTATUS
_WMTPresentStatistics_get(void *obj) {
  struct unixcall_generic_obj_ptr_noret *params = obj;
  NSMutableData *data = (NSMutableData *)params->handle;
  struct WMTPresentStatistics *out = params->arg.ptr;
  @synchronized(data) {
    *out = *(const struct WMTPresentStatistics *)data.bytes;
  }
  out->now = CACurrentMediaTime();
  return STATUS_SUCCESS;
}

static NTSTATUS
_DispatchData_getBytes(void *obj) {
  struct unixcall_dispatchdata_bytes *params = obj;
  dispatch_data_t data = (dispatch_data_t)params->data;
  params->ret = dispatch_data_get_size(data);
  if (params->buffer.ptr && params->size >= params->ret) {
    const void *bytes;
    size_t length;
    dispatch_data_t flat = dispatch_data_create_map(data, &bytes, &length);
    memcpy(params->buffer.ptr, bytes, length);
    dispatch_release(flat);
  }
  return STATUS_SUCCESS;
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
  uint8_t render_desc_color_mask;
  bool render_desc_depth, render_desc_stencil, render_desc_samples;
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
      if (render_desc_color_mask) {
        MTLRenderPassColorAttachmentDescriptorArray *colors = render_desc.colorAttachments;
        uint8_t mask = render_desc_color_mask;
        while (mask) {
          unsigned i = (unsigned)__builtin_ctz(mask);
          mask &= mask - 1;
          MTLRenderPassColorAttachmentDescriptor *att = colors[i];
          att.texture = nil;
          att.resolveTexture = nil;
        }
        render_desc_color_mask = 0;
      }
      if (render_desc_depth) {
        render_desc.depthAttachment.texture = nil;
        render_desc_depth = false;
      }
      if (render_desc_stencil) {
        render_desc.stencilAttachment.texture = nil;
        render_desc_stencil = false;
      }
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

static NTSTATUS
metal4_new(struct unixcall_metal4_new *p, dispatch_group_t group) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = [[MullionMetal4Buffer alloc] init];
    if (!state)
      return STATUS_SUCCESS;
    state->queue = [(id<MTL4CommandQueue>)p->queue retain];
    state->device = [state->queue device];
    state->fence = [(id<MTLFence>)p->fence retain];
    state->event = [(id<MTLSharedEvent>)p->event retain];
    state->value = p->value;
    state->bindings = p->bindings;
    state->vertex_table = p->bindings.raster == WMTMetal4SeparateRaster ? Metal4VertexBinding : Metal4RasterBinding;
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
          p->ret = (obj_handle_t)state;
          return STATUS_SUCCESS;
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
      p->ret = (obj_handle_t)state;
      return STATUS_SUCCESS;
    }
    [state->buffer beginCommandBufferWithAllocator:state->allocator];
    [state->buffer useResidencySet:state->residency];
    p->ret = (obj_handle_t)state;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
CREATES(_MTL4CommandBuffer_new)(void *obj) {
  return metal4_new(obj, NULL);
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

static NTSTATUS
_MTL4CommandBuffer_encoder(void *obj) {
  struct unixcall_metal4_encoder *p = obj;
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *owner = (MullionMetal4Buffer *)p->buffer;
    // a barrier against the queue's earlier work takes an encoder of its own: the open compute encoder ends first.
    // when that encoder began with one and is all the work since, the barrier is inside it, against its own work
    // (d3d12_alias_chain)
    bool inside = owner->order_aliases && owner->aliases_inside && owner->compute_aliases && p->kind != WMTMetal4Render;
    // so does a pass's first timestamp, which reads where its encoder begins (metal4_stamp_compute_end)
    const struct WMTSampleBufferAttachmentInfo *sample = p->samples.ptr;
    if (p->kind == WMTMetal4Render || (owner->order_aliases && !inside) ||
        (sample && sample->sample_buffer && sample->start_of_encoder_sample_index != MTLCounterDontSample))
      [owner closeCompute];
    if (owner->feedback.error)
      return STATUS_SUCCESS;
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
      p->ret = (obj_handle_t)state;
      return STATUS_SUCCESS;
    }
    // each parallel worker has its own command buffer. its passes borrow one wrapper until endEncoding.
    size_t entries = (size_t)owner->bindings.buffers * Metal4BindingStageCount;
    if (!state) {
      state = owner->pass = [[MullionMetal4Encoder alloc] init];
      if (!state) {
        [owner fail:nil];
        return STATUS_SUCCESS;
      }
      state->bases = entries <= sizeof(state->inline_bases) / sizeof(*state->bases)
                         ? state->inline_bases
                         : calloc(entries, sizeof(*state->bases));
      if (!state->bases) {
        [owner fail:nil];
        return STATUS_SUCCESS;
      }
    } else {
      assert(!state->encoder);
      memset(state->bases, 0, entries * sizeof(*state->bases));
      memset(state->tables_set, 0, sizeof(state->tables_set));
      state->threadgroup = (MTLSize){0};
      state->overlaps = false;
    }
    state->owner = owner;
    state->render = p->kind == WMTMetal4Render;
    p->ret = (obj_handle_t)state;
    if (state->render) {
      const struct WMTRenderPassInfo *info = p->render.ptr;
      bool custom_tile = info->tile_height && info->tile_width;
      MTL4RenderPassDescriptor *descriptor = nil;
      if (custom_tile || info->programmed_samples > 1) {
        descriptor = [[MTL4RenderPassDescriptor alloc] init];
      } else {
        if (!owner->render_desc)
          owner->render_desc = [[MTL4RenderPassDescriptor alloc] init];
        descriptor = owner->render_desc;
        if (owner->render_desc_color_mask) {
          MTLRenderPassColorAttachmentDescriptorArray *colors = descriptor.colorAttachments;
          uint8_t mask = owner->render_desc_color_mask;
          while (mask) {
            unsigned i = (unsigned)__builtin_ctz(mask);
            mask &= mask - 1;
            MTLRenderPassColorAttachmentDescriptor *att = colors[i];
            att.texture = nil;
            att.resolveTexture = nil;
          }
          owner->render_desc_color_mask = 0;
        }
        if (owner->render_desc_depth) {
          descriptor.depthAttachment.texture = nil;
          owner->render_desc_depth = false;
        }
        if (owner->render_desc_stencil) {
          descriptor.stencilAttachment.texture = nil;
          owner->render_desc_stencil = false;
        }
      }
      MTLRenderPassColorAttachmentDescriptorArray *colors = descriptor.colorAttachments;
      for (unsigned i = 0; i < sizeof(info->colors) / sizeof(info->colors[0]); i++) {
        if (!info->colors[i].texture)
          continue;
        if (descriptor == owner->render_desc)
          owner->render_desc_color_mask |= (uint8_t)(1u << i);
        wmt_set_color_attachment(colors[i], &info->colors[i]);
      }

      if (info->depth.texture) {
        if (descriptor == owner->render_desc)
          owner->render_desc_depth = true;
        MTLRenderPassDepthAttachmentDescriptor *att = descriptor.depthAttachment;
        att.clearDepth = info->depth.clear_depth;
        att.depthPlane = info->depth.depth_plane;
        att.level = info->depth.level;
        att.slice = info->depth.slice;
        att.texture = (id<MTLTexture>)info->depth.texture;
        att.loadAction = (MTLLoadAction)info->depth.load_action;
        att.storeAction = (MTLStoreAction)info->depth.store_action;
      }

      if (info->stencil.texture) {
        if (descriptor == owner->render_desc)
          owner->render_desc_stencil = true;
        MTLRenderPassStencilAttachmentDescriptor *att = descriptor.stencilAttachment;
        att.clearStencil = info->stencil.clear_stencil;
        att.depthPlane = info->stencil.depth_plane;
        att.level = info->stencil.level;
        att.slice = info->stencil.slice;
        att.texture = (id<MTLTexture>)info->stencil.texture;
        att.loadAction = (MTLLoadAction)info->stencil.load_action;
        att.storeAction = (MTLStoreAction)info->stencil.store_action;
      }

      descriptor.defaultRasterSampleCount = info->default_raster_sample_count;
      descriptor.renderTargetArrayLength = info->render_target_array_length;
      descriptor.renderTargetHeight = info->render_target_height;
      descriptor.renderTargetWidth = info->render_target_width;
      descriptor.visibilityResultBuffer = (id<MTLBuffer>)info->visibility_buffer;
      // set either way: the pooled descriptor is reused from pass to pass, and a fresh one's type is Reset
      descriptor.visibilityResultType =
          info->visibility_accumulate ? MTLVisibilityResultTypeAccumulate : MTLVisibilityResultTypeReset;
      if (info->programmed_samples > 1)
        sample_positions(descriptor, info);

      if (custom_tile) {
        descriptor.tileWidth = info->tile_width;
        descriptor.tileHeight = info->tile_height;
      }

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
      return STATUS_SUCCESS;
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
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_orderAliases(void *obj) {
  struct unixcall_generic_obj_uint64_noret *p = obj;
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *buffer = (MullionMetal4Buffer *)p->handle;
    buffer->order_aliases = true;
    buffer->aliases_inside = p->arg;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandEncoder_endEncoding(void *obj) {
  struct unixcall_generic_obj_uint64_noret *p = obj;
  if (@available(macOS 26.0, *)) {
    MullionMetal4Encoder *state = (MullionMetal4Encoder *)p->handle;
    if (!state)
      return STATUS_SUCCESS;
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
    } else if (!p->arg)
      [state->owner closeCompute];
    state->samples.sample_buffer = 0;
  }
  return STATUS_SUCCESS;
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
metal4_commit_segment(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    bool committed = metal4_commit(buffer, 0);
    @autoreleasepool {
      struct unixcall_metal4_new next = {
          .queue = (obj_handle_t)state->queue, .fence = (obj_handle_t)state->fence,
          .event = (obj_handle_t)state->event, .value = state->value, .bindings = state->bindings
      };
      metal4_new(&next, state->feedback_ready);
      return (struct WMTMetal4Segment){next.ret, committed};
    }
  }
  return (struct WMTMetal4Segment){0};
}

static NTSTATUS
_MTL4CommandBuffer_commit(void *obj) {
  struct unixcall_generic_obj_obj_noret *p = obj;
  metal4_commit(p->handle, p->arg);
  return STATUS_SUCCESS;
}

static void
metal4_commit_and_signal(obj_handle_t handle) {
  if (@available(macOS 26.0, *)) {
    metal4_commit(handle, 0);
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)handle;
    [state->queue signalEvent:state->event value:state->value];
  }
}

static NTSTATUS
_MTL4CommandBuffer_feedback(void *obj) {
  struct unixcall_metal4_feedback *p = obj;
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)p->buffer;
    if (state)
      @synchronized(state) {
        p->ret = state->feedback;
      }
  }
  return STATUS_SUCCESS;
}

// copy and compute queues may never present. only completed buffers have put parts in these lists.
static void
metal4_age_pools(id queue, bool drain) {
  if (@available(macOS 26.0, *)) {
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

static NTSTATUS
_MTL4CommandQueue_feedback(void *obj) {
  struct unixcall_metal4_queue_feedback *p = obj;
  if (@available(macOS 26.0, *))
    if (p->queue)
      @synchronized((id)p->queue) {
        MullionMetal4QueueState *owner = objc_getAssociatedObject((id)p->queue, &metal4_queue_key);
        if (owner)
          p->ret = owner->feedback;
      }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_waitUntilCompleted(void *obj) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)*(obj_handle_t *)obj;
    dispatch_group_wait(state->feedback_ready, DISPATCH_TIME_FOREVER);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_waitForGPU(void *obj) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)*(obj_handle_t *)obj;
    for (;;) {
      @synchronized(state) {
        if (state->finished && state->feedback.error)
          break;
      }
      // the queue signals the event after the buffer's work; an error's feedback ends the wait if it cannot
      if ([state->event waitUntilSignaledValue:state->value timeoutMS:NSEC_PER_SEC / NSEC_PER_MSEC]) {
        // the next submission can drop this set's old allocations even if feedback still owns the buffer
        [state recycleParts];
        return STATUS_SUCCESS;
      }
    }
    // a rejected tail has no feedback of its own. earlier segments can still be writing.
    return _MTL4CommandBuffer_waitUntilCompleted(obj);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CounterHeap_new(void *obj) {
  struct unixcall_generic_obj_uint64_obj_ret *p = obj;
  if (@available(macOS 26.0, *)) {
    _Static_assert(sizeof(MTL4TimestampHeapEntry) == sizeof(uint64_t), "timestamp query layout");
    MTL4CounterHeapDescriptor *desc = [[MTL4CounterHeapDescriptor alloc] init];
    desc.type = MTL4CounterHeapTypeTimestamp;
    desc.count = p->arg;
    // the driver writes the error of a heap past its size without checking that one was asked for
    NSError *error = nil;
    p->ret = (obj_handle_t)[(id<MTLDevice>)p->handle newCounterHeapWithDescriptor:desc error:&error];
    [desc release];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTLDevice_queryTimestampFrequency(void *obj) {
  struct unixcall_generic_obj_uint64_ret *p = obj;
  if (@available(macOS 26.0, *))
    p->ret = [(id<MTLDevice>)p->handle queryTimestampFrequency];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_waitForEvent(void *obj) {
  struct unixcall_generic_obj_obj_uint64_noret *p = obj;
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)p->handle;
    [state->wait_event release];
    state->wait_event = [(id<MTLEvent>)p->arg0 retain];
    state->wait_value = p->arg1;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_present(void *obj) {
  struct unixcall_generic_obj_obj_double_noret *p = obj;
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)p->handle;
    state->drawable = [(id<MTLDrawable>)p->arg0 retain];
    state->after = p->arg1;
  }
  return STATUS_SUCCESS;
}

static void
API_AVAILABLE(macos(26.0)) metal4_prepare_fx(MullionMetal4Buffer *state) {
  [state closeCompute];
  state->external_heaps = true;
}

/* the scaler encodes its own passes: the buffer's compute encoder ends first (updating the buffer's fence), and the
 * textures are made resident in the buffer's residency set */
static NTSTATUS
_MTL4CommandBuffer_encodeSpatialScale(void *obj) {
  struct unixcall_mtlcommandbuffer_spatial_scale *params = obj;
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)params->cmdbuf;
    id<MTL4FXSpatialScaler> scaler = (id<MTL4FXSpatialScaler>)params->scaler;

    metal4_prepare_fx(state);
    metal4_resident(state, (id<MTLTexture>)params->color);
    metal4_resident(state, (id<MTLTexture>)params->output);
    scaler.inputContentWidth = params->content_width ? params->content_width : scaler.inputWidth;
    scaler.inputContentHeight = params->content_height ? params->content_height : scaler.inputHeight;
    scaler.colorTexture = (id<MTLTexture>)params->color;
    scaler.outputTexture = (id<MTLTexture>)params->output;
    scaler.fence = (id<MTLFence>)params->fence;
    [scaler encodeToCommandBuffer:state->buffer];
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_encodeTemporalScale(void *obj) {
  struct unixcall_mtlcommandbuffer_temporal_scale *params = obj;
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)params->cmdbuf;
    id<MTL4FXTemporalScaler> scaler = (id<MTL4FXTemporalScaler>)params->scaler;
    const struct WMTFXTemporalScalerProps *props = params->props.ptr;

    metal4_prepare_fx(state);
    metal4_resident(state, (id<MTLTexture>)params->color);
    metal4_resident(state, (id<MTLTexture>)params->output);
    metal4_resident(state, (id<MTLTexture>)params->depth);
    metal4_resident(state, (id<MTLTexture>)params->motion);
    metal4_resident(state, (id<MTLTexture>)params->exposure);
    metal4_resident(state, (id<MTLTexture>)params->reactive);
    scaler.colorTexture = (id<MTLTexture>)params->color;
    scaler.outputTexture = (id<MTLTexture>)params->output;
    scaler.depthTexture = (id<MTLTexture>)params->depth;
    scaler.motionTexture = (id<MTLTexture>)params->motion;
    scaler.exposureTexture = (id<MTLTexture>)params->exposure;
    scaler.reactiveMaskTexture = (id<MTLTexture>)params->reactive;
    scaler.fence = (id<MTLFence>)params->fence;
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
    [scaler encodeToCommandBuffer:state->buffer];
  }
  return STATUS_SUCCESS;
}

/* both kinds of scaler share their properties (MTLFXTemporalDenoisedScalerBase) */
#define SET_DENOISED_SCALER(scaler, a)                                                                                 \
  do {                                                                                                                 \
    simd_float4x4 world_to_view, view_to_clip;                                                                         \
    memcpy(&world_to_view, (a)->world_to_view, sizeof(world_to_view));                                                 \
    memcpy(&view_to_clip, (a)->view_to_clip, sizeof(view_to_clip));                                                    \
    (scaler).colorTexture = (id<MTLTexture>)(a)->color;                                                                \
    (scaler).depthTexture = (id<MTLTexture>)(a)->depth;                                                                \
    (scaler).motionTexture = (id<MTLTexture>)(a)->motion;                                                              \
    (scaler).diffuseAlbedoTexture = (id<MTLTexture>)(a)->diffuse_albedo;                                               \
    (scaler).specularAlbedoTexture = (id<MTLTexture>)(a)->specular_albedo;                                             \
    (scaler).normalTexture = (id<MTLTexture>)(a)->normal;                                                              \
    (scaler).roughnessTexture = (id<MTLTexture>)(a)->roughness;                                                        \
    (scaler).specularHitDistanceTexture = (id<MTLTexture>)(a)->specular_hit_distance;                                  \
    (scaler).exposureTexture = (id<MTLTexture>)(a)->exposure;                                                          \
    (scaler).outputTexture = (id<MTLTexture>)(a)->output;                                                              \
    (scaler).fence = (id<MTLFence>)(a)->fence;                                                                         \
    (scaler).preExposure = (a)->pre_exposure;                                                                          \
    (scaler).jitterOffsetX = (a)->jitter_offset_x;                                                                     \
    (scaler).jitterOffsetY = (a)->jitter_offset_y;                                                                     \
    (scaler).motionVectorScaleX = (a)->motion_vector_scale_x;                                                          \
    (scaler).motionVectorScaleY = (a)->motion_vector_scale_y;                                                          \
    (scaler).shouldResetHistory = (a)->reset;                                                                          \
    (scaler).depthReversed = (a)->depth_reversed;                                                                      \
    (scaler).worldToViewMatrix = world_to_view;                                                                        \
    (scaler).viewToClipMatrix = view_to_clip;                                                                          \
  } while (0)

static NTSTATUS
_MTLCommandBuffer_encodeDenoisedScale(void *obj) {
  struct unixcall_mtlcommandbuffer_denoised_scale *params = obj;
  if (@available(macOS 26.0, *)) {
    const struct WMTFXDenoisedScaleArgs *args = params->args.ptr;
    if (params->metal4) {
      MullionMetal4Buffer *state = (MullionMetal4Buffer *)params->cmdbuf;
      id<MTL4FXTemporalDenoisedScaler> scaler = (id<MTL4FXTemporalDenoisedScaler>)params->scaler;
      const obj_handle_t textures[] = {args->color,  args->depth,     args->motion, args->diffuse_albedo,
                                       args->specular_albedo, args->normal, args->roughness,
                                       args->specular_hit_distance, args->exposure, args->output};

      metal4_prepare_fx(state);
      for (unsigned i = 0; i < sizeof(textures) / sizeof(textures[0]); i++)
        metal4_resident(state, (id<MTLTexture>)textures[i]);
      SET_DENOISED_SCALER(scaler, args);
      [scaler encodeToCommandBuffer:state->buffer];
    } else {
      id<MTLFXTemporalDenoisedScaler> scaler = (id<MTLFXTemporalDenoisedScaler>)params->scaler;
      SET_DENOISED_SCALER(scaler, args);
      [scaler encodeToCommandBuffer:(id<MTLCommandBuffer>)params->cmdbuf];
    }
  }
  return STATUS_SUCCESS;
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

/* both kinds of interpolator share their properties (MTLFXFrameInterpolatorBase) */
#define SET_FRAME_INTERPOLATOR(interpolator, a)                                                                        \
  do {                                                                                                                 \
    (interpolator).colorTexture = (id<MTLTexture>)(a)->color;                                                          \
    (interpolator).prevColorTexture = nil;                                                                             \
    (interpolator).depthTexture = (id<MTLTexture>)(a)->depth;                                                          \
    (interpolator).motionTexture = (id<MTLTexture>)(a)->motion;                                                        \
    (interpolator).uiTexture = (id<MTLTexture>)(a)->ui;                                                                \
    (interpolator).outputTexture = (id<MTLTexture>)(a)->output;                                                        \
    (interpolator).fence = (id<MTLFence>)(a)->fence;                                                                   \
    (interpolator).motionVectorScaleX = (a)->motion_vector_scale_x;                                                    \
    (interpolator).motionVectorScaleY = (a)->motion_vector_scale_y;                                                    \
    (interpolator).deltaTime = (a)->delta_time;                                                                        \
    (interpolator).nearPlane = (a)->near_plane;                                                                        \
    (interpolator).farPlane = (a)->far_plane;                                                                          \
    (interpolator).fieldOfView = (a)->field_of_view;                                                                   \
    (interpolator).aspectRatio = (a)->aspect_ratio;                                                                    \
    (interpolator).jitterOffsetX = (a)->jitter_offset_x;                                                               \
    (interpolator).jitterOffsetY = (a)->jitter_offset_y;                                                               \
    (interpolator).shouldResetHistory = (a)->reset;                                                                    \
    (interpolator).depthReversed = (a)->depth_reversed;                                                                \
    (interpolator).uiTextureComposited = (a)->ui_composited;                                                           \
    frame_interpolator_camera((interpolator), (a));                                                                    \
    frame_interpolator_content((interpolator), (a));                                                                   \
  } while (0)

static NTSTATUS
_MTLCommandBuffer_encodeFrameInterpolation(void *obj) {
  struct unixcall_mtlcommandbuffer_frame_interpolate *params = obj;
  if (@available(macOS 27.0, *)) {
    const struct WMTFXFrameInterpolateArgs *args = params->args.ptr;
    if (params->metal4) {
      MullionMetal4Buffer *state = (MullionMetal4Buffer *)params->cmdbuf;
      id<MTL4FXFrameInterpolator> interpolator = (id<MTL4FXFrameInterpolator>)params->interpolator;
      const obj_handle_t textures[] = {args->color, args->depth, args->motion, args->ui, args->output};

      metal4_prepare_fx(state);
      for (unsigned i = 0; i < sizeof(textures) / sizeof(textures[0]); i++)
        metal4_resident(state, (id<MTLTexture>)textures[i]);
      SET_FRAME_INTERPOLATOR(interpolator, args);
      [interpolator encodeToCommandBuffer:state->buffer];
    } else {
      id<MTLFXFrameInterpolator> interpolator = (id<MTLFXFrameInterpolator>)params->interpolator;
      SET_FRAME_INTERPOLATOR(interpolator, args);
      [interpolator encodeToCommandBuffer:(id<MTLCommandBuffer>)params->cmdbuf];
    }
  }
  return STATUS_SUCCESS;
}

static void
API_AVAILABLE(macos(26.0)) metal4_draw_geometry_parts(
    MullionMetal4Encoder *state, uint32_t warps, uint32_t instances, uint32_t threads, uint32_t max, bool mesh_only,
    uint32_t mesh_threads, bool pack_instances
) {
  id<MTL4RenderCommandEncoder> encoder = (id<MTL4RenderCommandEncoder>)state->encoder;
  uint32_t origin[2] = {0, pack_instances ? SM50_PACKED_INSTANCE_ORIGIN : 0};
  MTLSize object = MTLSizeMake(mesh_only ? 1 : threads, 1, 1),
          mesh = MTLSizeMake(mesh_only ? threads : mesh_threads ? mesh_threads : 1, 1, 1);
  if (!max || (uint64_t)warps * instances <= max) {
    metal4_bytes(state, mesh_only ? Metal4MeshBinding : Metal4ObjectBinding, origin, sizeof(origin),
                 SM50_BINDING_INDEX_DRAW_ORIGIN);
    [encoder drawMeshThreadgroups:MTLSizeMake(warps, instances, 1)
        threadsPerObjectThreadgroup:object
          threadsPerMeshThreadgroup:mesh];
    return;
  }
  /* whole instances at a time where one fits, otherwise parts of one instance */
  uint32_t width = warps <= max ? warps : max, height = warps <= max ? max / warps : 1;
  for (uint64_t instance = 0; instance < instances; instance += height)
    for (uint64_t warp = 0; warp < warps; warp += width) {
      origin[0] = warp;
      origin[1] = pack_instances ? SM50_PACKED_INSTANCE_ORIGIN : (uint32_t)instance;
      metal4_bytes(state, mesh_only ? Metal4MeshBinding : Metal4ObjectBinding, origin, sizeof(origin),
                   SM50_BINDING_INDEX_DRAW_ORIGIN);
      [encoder drawMeshThreadgroups:MTLSizeMake(MIN(width, warps - origin[0]), MIN(height, instances - (uint32_t)instance), 1)
          threadsPerObjectThreadgroup:object
            threadsPerMeshThreadgroup:mesh];
    }
}

/* an indirect geometry draw's `parts` Metal draws, whose grids and origins the GS dispatch marshal wrote in `args`:
 * grids from `grids` on, 12 bytes apart, origins (SM50_BINDING_INDEX_DRAW_ORIGIN) from `origins` on, 8 bytes apart */
static void
API_AVAILABLE(macos(26.0)) metal4_draw_geometry_indirect_parts(
    MullionMetal4Encoder *state, id<MTLBuffer> args, uint64_t grids, uint64_t origins, uint32_t parts, uint32_t threads,
    uint32_t mesh_threads
) {
  id<MTL4RenderCommandEncoder> encoder = (id<MTL4RenderCommandEncoder>)state->encoder;
  for (uint32_t i = 0; i < parts; i++) {
    metal4_buffer(state, Metal4ObjectBinding, (obj_handle_t)args, origins + 8 * i, SM50_BINDING_INDEX_DRAW_ORIGIN);
    [encoder drawMeshThreadgroupsWithIndirectBuffer:metal4_address(state->owner, (obj_handle_t)args) + grids + 12 * i
                        threadsPerObjectThreadgroup:MTLSizeMake(threads, 1, 1)
                          threadsPerMeshThreadgroup:MTLSizeMake(mesh_threads ? mesh_threads : 1, 1, 1)];
  }
}

static void
API_AVAILABLE(macos(26.0)) metal4_render(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  id<MTL4RenderCommandEncoder> encoder = (id<MTL4RenderCommandEncoder>)state->encoder;
  // a pipeline that could not be built is set as none: the draws after it are left out until another is set
  bool pipeline = true;
  obj_handle_t last_ib = 0;
  MTLGPUAddress last_ib_addr = 0;
  NSUInteger last_ib_len = 0;
  bool has_rs = false;
  struct wmtcmd_render_setrasterizerstate last_rs = {0};
  while (next && !state->owner->feedback.error) {
    enum WMTRenderCommandType type = next->type;
    if (!pipeline &&
        ((type >= WMTRenderCommandDraw && type <= WMTRenderCommandDrawMeshThreadgroupsIndirect) ||
         (type >= WMTRenderCommandMullionGeometryDraw && type <= WMTRenderCommandMullionGeometryDrawIndexedIndirect) ||
         type == WMTRenderCommandMullionMeshDraw ||
         (type >= WMTRenderCommandMullionTessellationMeshDraw && type <= WMTRenderCommandExecuteCommandsInBuffer) ||
         type == WMTRenderCommandExecuteCommandsInBufferIndirect)) {
      next = next->next.ptr;
      continue;
    }
    switch (type) {
    default:
      assert(!next->type && "unhandled render command type");
      break;
    case WMTRenderCommandNop:
      break;
    case WMTRenderCommandUseResource: {
      const struct wmtcmd_render_useresource *body = (const struct wmtcmd_render_useresource *)next;
      metal4_resident(state->owner, (id<MTLResource>)body->resource);
      break;
    }
    case WMTRenderCommandSetFragmentScratch:
      [state->owner->transient addObject:(id<MTLBuffer>)((const struct wmtcmd_render_setbuffer *)next)->buffer];
      __attribute__((fallthrough));
    case WMTRenderCommandSetFragmentBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      metal4_buffer(state, Metal4RasterBinding, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetVertexBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      metal4_buffer(state, state->owner->vertex_table, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetMeshBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      metal4_buffer(state, Metal4MeshBinding, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetObjectBuffer: {
      struct wmtcmd_render_setbuffer *body = (struct wmtcmd_render_setbuffer *)next;
      metal4_buffer(state, Metal4ObjectBinding, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandDrawWithOffsets:
    case WMTRenderCommandSetBufferOffsets: {
      const struct wmtcmd_render_setbufferoffsets *moves = (const struct wmtcmd_render_setbufferoffsets *)next;
      for (unsigned i = 0; i < moves->count; i++) {
        enum WMTRenderStages stage = moves->slots[i].stage;
        unsigned table = stage == WMTRenderStageVertex ? state->owner->vertex_table
                         : stage == WMTRenderStageObject ? Metal4ObjectBinding
                         : stage == WMTRenderStageMesh ? Metal4MeshBinding
                                                       : Metal4RasterBinding;
        metal4_offset(state, table, moves->offsets[i], moves->slots[i].index);
      }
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
      struct wmtcmd_render_setbytes *body = (struct wmtcmd_render_setbytes *)next;
      metal4_bytes(state, Metal4RasterBinding, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetVertexBytes: {
      struct wmtcmd_render_setbytes *body = (struct wmtcmd_render_setbytes *)next;
      metal4_bytes(state, state->owner->vertex_table, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetMeshBytes: {
      struct wmtcmd_render_setbytes *body = (struct wmtcmd_render_setbytes *)next;
      metal4_bytes(state, Metal4MeshBinding, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetFragmentTexture: {
      struct wmtcmd_render_settexture *body = (struct wmtcmd_render_settexture *)next;
      metal4_texture(state, Metal4RasterBinding, body->texture, body->index);
      break;
    }
    case WMTRenderCommandSetRasterizerState: {
      struct wmtcmd_render_setrasterizerstate *body = (struct wmtcmd_render_setrasterizerstate *)next;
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
      struct wmtcmd_render_setviewports *body = (struct wmtcmd_render_setviewports *)next;
      [encoder setViewports:(const MTLViewport *)body->viewports.ptr count:body->viewport_count];
      break;
    }
    case WMTRenderCommandSetScissorRects: {
      struct wmtcmd_render_setscissorrects *body = (struct wmtcmd_render_setscissorrects *)next;
      [encoder setScissorRects:(const MTLScissorRect *)body->scissor_rects.ptr count:body->rect_count];
      break;
    }
    case WMTRenderCommandSetPSO: {
      struct wmtcmd_render_setpso *body = (struct wmtcmd_render_setpso *)next;
      metal4_resident(state->owner, (id<MTLRenderPipelineState>)body->pso);
      if ((pipeline = body->pso))
        [encoder setRenderPipelineState:(id<MTLRenderPipelineState>)body->pso];
      break;
    }
    case WMTRenderCommandSetDSSO: {
      struct wmtcmd_render_setdsso *body = (struct wmtcmd_render_setdsso *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->dsso];
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetDepthStencilState: {
      struct wmtcmd_render_setdepthstencilstate *body = (struct wmtcmd_render_setdepthstencilstate *)next;
      [encoder setDepthStencilState:(id<MTLDepthStencilState>)body->depth_stencil_state];
      break;
    }
    case WMTRenderCommandSetBlendFactorAndStencilRef: {
      struct wmtcmd_render_setblendcolor *body = (struct wmtcmd_render_setblendcolor *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetBlendFactor: {
      struct wmtcmd_render_setblendcolor *body = (struct wmtcmd_render_setblendcolor *)next;
      [encoder setBlendColorRed:body->red green:body->green blue:body->blue alpha:body->alpha];
      break;
    }
    case WMTRenderCommandSetStencilRef: {
      struct wmtcmd_render_setstencilref *body = (struct wmtcmd_render_setstencilref *)next;
      [encoder setStencilFrontReferenceValue:body->stencil_ref backReferenceValue:body->back_stencil_ref];
      break;
    }
    case WMTRenderCommandSetDepthTestBounds: {
      struct wmtcmd_render_setdepthtestbounds *body = (struct wmtcmd_render_setdepthtestbounds *)next;
      if (@available(macOS 26.0, *))
        [encoder setDepthTestMinBound:body->min maxBound:body->max];
      break;
    }
    case WMTRenderCommandSetVisibilityMode: {
      struct wmtcmd_render_setvisibilitymode *body = (struct wmtcmd_render_setvisibilitymode *)next;
      [encoder setVisibilityResultMode:(MTLVisibilityResultMode)body->mode offset:body->offset];
      break;
    }
    case WMTRenderCommandDraw: {
      struct wmtcmd_render_draw *body = (struct wmtcmd_render_draw *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
                  vertexStart:body->vertex_start
                  vertexCount:body->vertex_count
                instanceCount:body->instance_count
                 baseInstance:body->base_instance];
      break;
    }
    case WMTRenderCommandDrawIndexed: {
      struct wmtcmd_render_draw_indexed *body = (struct wmtcmd_render_draw_indexed *)next;
      if (body->index_buffer != last_ib) {
        last_ib = body->index_buffer;
        last_ib_addr = metal4_address(state->owner, last_ib);
        last_ib_len = [(id<MTLBuffer>)last_ib length];
      }
      NSUInteger index_size = body->index_type == WMTIndexTypeUInt32 ? 4 : 2;
      [encoder drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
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
      struct wmtcmd_render_draw_indirect *body = (struct wmtcmd_render_draw_indirect *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
               indirectBuffer:metal4_address(state->owner, body->indirect_args_buffer) + body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawIndexedIndirect: {
      struct wmtcmd_render_draw_indexed_indirect *body = (struct wmtcmd_render_draw_indexed_indirect *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->index_buffer);
      [encoder
          drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                      indexType:(MTLIndexType)body->index_type
                    indexBuffer:metal4_address(state->owner, body->index_buffer) + body->index_buffer_offset
              indexBufferLength:body->index_buffer
                                    ? [(id<MTLBuffer>)body->index_buffer length] - body->index_buffer_offset
                                    : body->index_buffer_length
                 indirectBuffer:metal4_address(state->owner, body->indirect_args_buffer) + body->indirect_args_offset];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroups: {
      struct wmtcmd_render_draw_meshthreadgroups *body = (struct wmtcmd_render_draw_meshthreadgroups *)next;
      [encoder drawMeshThreadgroups:MTLSizeMake(
                                        body->threadgroup_per_grid.width, body->threadgroup_per_grid.height,
                                        body->threadgroup_per_grid.depth
                                    )
          threadsPerObjectThreadgroup:MTLSizeMake(
                                          body->object_threadgroup_size.width, body->object_threadgroup_size.height,
                                          body->object_threadgroup_size.depth
                                      )
            threadsPerMeshThreadgroup:MTLSizeMake(
                                          body->mesh_threadgroup_size.width, body->mesh_threadgroup_size.height,
                                          body->mesh_threadgroup_size.depth
                                      )];
      break;
    }
    case WMTRenderCommandDrawMeshThreadgroupsIndirect: {
      struct wmtcmd_render_draw_meshthreadgroups_indirect *body =
          (struct wmtcmd_render_draw_meshthreadgroups_indirect *)next;
      [encoder drawMeshThreadgroupsWithIndirectBuffer:metal4_address(state->owner, body->indirect_args_buffer) +
                                                      body->indirect_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(
                                                          body->object_threadgroup_size.width,
                                                          body->object_threadgroup_size.height,
                                                          body->object_threadgroup_size.depth
                                                      )
                            threadsPerMeshThreadgroup:MTLSizeMake(
                                                          body->mesh_threadgroup_size.width,
                                                          body->mesh_threadgroup_size.height,
                                                          body->mesh_threadgroup_size.depth
                                                      )];
      break;
    }
    case WMTRenderCommandMemoryBarrier: {
      struct wmtcmd_render_memory_barrier *body = (struct wmtcmd_render_memory_barrier *)next;
      [encoder barrierAfterEncoderStages:(MTLStages)body->stages_after
                     beforeEncoderStages:(MTLStages)body->stages_before
                       visibilityOptions:MTL4VisibilityOptionDevice];
      break;
    }
    case WMTRenderCommandMullionGeometryDraw:
    case WMTRenderCommandMullionMeshDraw: {
      struct wmtcmd_render_mullion_geometry_draw *body = (struct wmtcmd_render_mullion_geometry_draw *)next;
      bool mesh_only = type == WMTRenderCommandMullionMeshDraw;
      metal4_offset(state, mesh_only ? Metal4MeshBinding : Metal4ObjectBinding, body->draw_arguments_offset,
                    SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      metal4_draw_geometry_parts(
          state, body->warp_count, body->instance_count, body->vertex_per_warp, body->max_object_threadgroups, mesh_only,
          body->mesh_threads, !mesh_only && body->pack_instances != 0
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexed: {
      struct wmtcmd_render_mullion_geometry_draw_indexed *body =
          (struct wmtcmd_render_mullion_geometry_draw_indexed *)next;
      metal4_buffer(
          state, Metal4ObjectBinding, body->index_buffer, body->index_buffer_offset, SM50_BINDING_INDEX_INDEX_BUFFER
      );
      metal4_offset(state, Metal4ObjectBinding, body->draw_arguments_offset, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      metal4_draw_geometry_parts(
          state, body->warp_count, body->instance_count, body->vertex_per_warp, body->max_object_threadgroups, false,
          body->mesh_threads, body->pack_instances != 0
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndirect: {
      struct wmtcmd_render_mullion_geometry_draw_indirect *body =
          (struct wmtcmd_render_mullion_geometry_draw_indirect *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->dispatch_args_buffer);
      metal4_buffer(
          state, Metal4ObjectBinding, body->indirect_args_buffer, body->indirect_args_offset,
          SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      metal4_draw_geometry_indirect_parts(
          state, (id<MTLBuffer>)body->dispatch_args_buffer, body->dispatch_args_offset, body->origins_offset,
          body->parts, body->vertex_per_warp, body->mesh_threads
      );
      metal4_buffer(state, Metal4ObjectBinding, body->imm_draw_arguments, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexedIndirect: {
      struct wmtcmd_render_mullion_geometry_draw_indexed_indirect *body =
          (struct wmtcmd_render_mullion_geometry_draw_indexed_indirect *)next;
      metal4_buffer(
          state, Metal4ObjectBinding, body->index_buffer, body->index_buffer_offset, SM50_BINDING_INDEX_INDEX_BUFFER
      );
      metal4_buffer(
          state, Metal4ObjectBinding, body->indirect_args_buffer, body->indirect_args_offset,
          SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      metal4_draw_geometry_indirect_parts(
          state, (id<MTLBuffer>)body->dispatch_args_buffer, body->dispatch_args_offset, body->origins_offset,
          body->parts, body->vertex_per_warp, body->mesh_threads
      );
      metal4_buffer(state, Metal4ObjectBinding, body->imm_draw_arguments, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDraw: {
      struct wmtcmd_render_mullion_tessellation_mesh_draw *body =
          (struct wmtcmd_render_mullion_tessellation_mesh_draw *)next;
      metal4_offset(state, Metal4ObjectBinding, body->draw_arguments_offset, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, body->parts)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexed: {
      struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed *body =
          (struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed *)next;
      metal4_buffer(
          state, Metal4ObjectBinding, body->index_buffer, body->index_buffer_offset, SM50_BINDING_INDEX_INDEX_BUFFER
      );
      metal4_offset(state, Metal4ObjectBinding, body->draw_arguments_offset, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      [encoder drawMeshThreadgroups:MTLSizeMake(body->patch_per_mesh_instance, body->instance_count, body->parts)
          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      break;
    }

    case WMTRenderCommandMullionTessellationMeshDrawIndirect: {
      struct wmtcmd_render_mullion_tessellation_mesh_draw_indirect *body =
          (struct wmtcmd_render_mullion_tessellation_mesh_draw_indirect *)next;
      metal4_buffer(
          state, Metal4ObjectBinding, body->indirect_args_buffer, body->indirect_args_offset,
          SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      [encoder drawMeshThreadgroupsWithIndirectBuffer:metal4_address(state->owner, body->dispatch_args_buffer) +
                                                      body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      metal4_buffer(state, Metal4ObjectBinding, body->imm_draw_arguments, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect: {
      struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect *body =
          (struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect *)next;
      metal4_buffer(
          state, Metal4ObjectBinding, body->index_buffer, body->index_buffer_offset, SM50_BINDING_INDEX_INDEX_BUFFER
      );
      metal4_buffer(
          state, Metal4ObjectBinding, body->indirect_args_buffer, body->indirect_args_offset,
          SM50_BINDING_INDEX_INDIRECT_ARGUMENTS
      );
      [encoder drawMeshThreadgroupsWithIndirectBuffer:metal4_address(state->owner, body->dispatch_args_buffer) +
                                                      body->dispatch_args_offset
                          threadsPerObjectThreadgroup:MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1)
                            threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
      metal4_buffer(state, Metal4ObjectBinding, body->imm_draw_arguments, 0, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      break;
    }
    case WMTRenderCommandUpdateFence: {
      struct wmtcmd_render_fence_op *body = (struct wmtcmd_render_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence afterEncoderStages:(MTLStages)body->stages];
      break;
    }
    case WMTRenderCommandWaitForFence: {
      struct wmtcmd_render_fence_op *body = (struct wmtcmd_render_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:(MTLStages)body->stages];
      break;
    }
    case WMTRenderCommandSetViewport: {
      struct wmtcmd_render_setviewport *body = (struct wmtcmd_render_setviewport *)next;
      union {
        struct WMTViewport src;
        MTLViewport dst;
      } u = {.src = body->viewport};
      [encoder setViewport:u.dst];
      break;
    }
    case WMTRenderCommandSetScissorRect: {
      struct wmtcmd_render_setscissorrect *body = (struct wmtcmd_render_setscissorrect *)next;
      union {
        struct WMTScissorRect src;
        MTLScissorRect dst;
      } u = {.src = body->scissor_rect};
      [encoder setScissorRect:u.dst];
      break;
    }
    case WMTRenderCommandDispatchThreadsPerTile: {
      struct wmtcmd_render_dispatch_threads_per_tile *body = (struct wmtcmd_render_dispatch_threads_per_tile *)next;
      [encoder dispatchThreadsPerTile:MTLSizeMake(body->width, body->height, 1)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBuffer: {
      struct wmtcmd_render_executecommands *body = (struct wmtcmd_render_executecommands *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->indirect_command_buffer);
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBufferIndirect: {
      struct wmtcmd_render_executecommands_indirect *body = (struct wmtcmd_render_executecommands_indirect *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->indirect_command_buffer);
      [encoder
          executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                   indirectBuffer:metal4_address(state->owner, body->indirect_buffer) + body->indirect_buffer_offset];
      break;
    }
    }
    next = next->next.ptr;
  }
}
static void
API_AVAILABLE(macos(26.0)) metal4_compute(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  id<MTL4ComputeCommandEncoder> encoder = (id<MTL4ComputeCommandEncoder>)state->encoder;
  MTLSize threadgroup_size = state->threadgroup;
  while (next && !state->owner->feedback.error) {
    switch ((enum WMTComputeCommandType)next->type) {
    default:
      assert(!next->type && "unhandled compute command type");
      break;
    case WMTComputeCommandDispatch: {
      struct wmtcmd_compute_dispatch *body = (struct wmtcmd_compute_dispatch *)next;
      // a grid with no groups runs nothing in Direct3D (D3D11.3 18.6.2), and Metal rejects it
      if (!body->size.width || !body->size.height || !body->size.depth)
        break;
      [encoder dispatchThreadgroups:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
              threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchPart: {
      struct wmtcmd_compute_dispatch_part *body = (struct wmtcmd_compute_dispatch_part *)next;
      if (!body->size.width || !body->size.height || !body->size.depth)
        break;
      MTLSize size = MTLSizeMake(body->size.width, body->size.height, body->size.depth);
      MTLSize group =
          MTLSizeMake(body->threadgroup_size.width, body->threadgroup_size.height, body->threadgroup_size.depth);
      // MTL4ComputeCommandEncoder has no stage-in region; MTLIndirectComputeCommand retains this API. the parts of
      // a command buffer take the commands of indirect command buffers it keeps, each twice the last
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
          break;
        }
        metal4_resident(owner, commands);
        [commands release];
        owner->parts = commands;
        owner->parts_used = 0;
      }
      id<MTLIndirectComputeCommand> command = [owner->parts indirectComputeCommandAtIndex:owner->parts_used];
      [command setStageInRegion:MTLRegionMake3D(
                                    body->origin.x, body->origin.y, body->origin.z, size.width, size.height, size.depth
                                )];
      [command concurrentDispatchThreadgroups:size threadsPerThreadgroup:group];
      [encoder executeCommandsInBuffer:owner->parts withRange:NSMakeRange(owner->parts_used++, 1)];
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      struct wmtcmd_compute_dispatch *body = (struct wmtcmd_compute_dispatch *)next;
      [encoder dispatchThreads:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
          threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      struct wmtcmd_compute_dispatch_indirect *body = (struct wmtcmd_compute_dispatch_indirect *)next;
      [encoder dispatchThreadgroupsWithIndirectBuffer:metal4_address(state->owner, body->indirect_args_buffer) +
                                                      body->indirect_args_offset
                                threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandSetLabel: {
      const struct wmtcmd_compute_setlabel *body = (const struct wmtcmd_compute_setlabel *)next;
      encoder.label = (NSString *)body->label;
      break;
    }
    case WMTComputeCommandSetPSO: {
      struct wmtcmd_compute_setpso *body = (struct wmtcmd_compute_setpso *)next;
      [encoder setComputePipelineState:(id<MTLComputePipelineState>)body->pso];
      threadgroup_size.width = body->threadgroup_size.width;
      threadgroup_size.height = body->threadgroup_size.height;
      threadgroup_size.depth = body->threadgroup_size.depth;
      state->threadgroup = threadgroup_size;
      metal4_resident(state->owner, (id<MTLComputePipelineState>)body->pso);
      break;
    }
    case WMTComputeCommandSetScratch:
      [state->owner->transient addObject:(id<MTLBuffer>)((const struct wmtcmd_compute_setbuffer *)next)->buffer];
      __attribute__((fallthrough));
    case WMTComputeCommandSetBuffer: {
      struct wmtcmd_compute_setbuffer *body = (struct wmtcmd_compute_setbuffer *)next;
      metal4_buffer(state, Metal4ComputeBinding, body->buffer, body->offset, body->index);
      break;
    }
    case WMTComputeCommandSetBufferOffset: {
      struct wmtcmd_compute_setbufferoffset *body = (struct wmtcmd_compute_setbufferoffset *)next;
      metal4_offset(state, Metal4ComputeBinding, body->offset, body->index);
      break;
    }
    case WMTComputeCommandUseResource: {
      const struct wmtcmd_compute_useresource *body = (const struct wmtcmd_compute_useresource *)next;
      metal4_resident(state->owner, (id<MTLResource>)body->resource);
      break;
    }
    case WMTComputeCommandSetBytes: {
      struct wmtcmd_compute_setbytes *body = (struct wmtcmd_compute_setbytes *)next;
      metal4_bytes(state, Metal4ComputeBinding, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTComputeCommandSetTexture: {
      struct wmtcmd_compute_settexture *body = (struct wmtcmd_compute_settexture *)next;
      metal4_texture(state, Metal4ComputeBinding, body->texture, body->index);
      break;
    }
    case WMTComputeCommandUpdateFence: {
      struct wmtcmd_compute_fence_op *body = (struct wmtcmd_compute_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence
          afterEncoderStages:MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure];
      state->overlaps = true;
      break;
    }
    case WMTComputeCommandSetVisibleFunctionTable: {
      struct wmtcmd_compute_setvisiblefunctiontable *body = (struct wmtcmd_compute_setvisiblefunctiontable *)next;
      metal4_resident(state->owner, (id<MTLVisibleFunctionTable>)body->table);
      [metal4_table(state, Metal4ComputeBinding) setResource:[(id<MTLVisibleFunctionTable>)body->table gpuResourceID]
                                               atBufferIndex:body->index];
      break;
    }
    case WMTComputeCommandWaitForFence: {
      struct wmtcmd_compute_fence_op *body = (struct wmtcmd_compute_fence_op *)next;
      // the encoder runs blits and acceleration structure builds as well (Metal4CommandBuffer)
      [encoder waitForFence:(id<MTLFence>)body->fence
          beforeEncoderStages:MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure];
      break;
    }
    case WMTComputeCommandMemoryBarrier: {
      struct wmtcmd_compute_memory_barrier *body = (struct wmtcmd_compute_memory_barrier *)next;
      [encoder barrierAfterEncoderStages:MTLStageDispatch
                     beforeEncoderStages:MTLStageDispatch
                       visibilityOptions:body->scope & WMTBarrierScopeAliases
                                             ? MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias
                                             : MTL4VisibilityOptionDevice];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBuffer: {
      struct wmtcmd_compute_executecommands *body = (struct wmtcmd_compute_executecommands *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->indirect_command_buffer);
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBufferIndirect: {
      struct wmtcmd_compute_executecommands_indirect *body = (struct wmtcmd_compute_executecommands_indirect *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->indirect_command_buffer);
      [encoder
          executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                   indirectBuffer:metal4_address(state->owner, body->indirect_buffer) + body->indirect_buffer_offset];
      break;
    }
    }

    next = next->next.ptr;
  }
}
static void
API_AVAILABLE(macos(26.0)) metal4_blit(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  id<MTL4ComputeCommandEncoder> encoder = (id<MTL4ComputeCommandEncoder>)state->encoder;
  while (next && !state->owner->feedback.error) {
    switch ((enum WMTBlitCommandType)next->type) {
    default:
      assert(!next->type && "unhandled blit command type");
      break;
    case WMTBlitCommandCopyFromBufferToScratch:
      [state->owner->transient addObject:(id<MTLBuffer>)((const struct wmtcmd_blit_copy_from_buffer_to_buffer *)next)->dst];
      __attribute__((fallthrough));
    case WMTBlitCommandCopyFromBufferToBuffer: {
      struct wmtcmd_blit_copy_from_buffer_to_buffer *body = (struct wmtcmd_blit_copy_from_buffer_to_buffer *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->dst);
      metal4_resident(state->owner, (id<MTLAllocation>)body->src);
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
                     toBuffer:(id<MTLBuffer>)body->dst
            destinationOffset:body->dst_offset
                         size:body->copy_length];
      break;
    }
    case WMTBlitCommandCopyFromScratchToTexture:
    case WMTBlitCommandCopyFromBufferToTexture: {
      struct wmtcmd_blit_copy_from_buffer_to_texture *body = (struct wmtcmd_blit_copy_from_buffer_to_texture *)next;
      if (body->type == WMTBlitCommandCopyFromScratchToTexture)
        [state->owner->transient addObject:(id<MTLBuffer>)body->src];
      metal4_resident(state->owner, (id<MTLAllocation>)body->dst);
      metal4_resident(state->owner, (id<MTLAllocation>)body->src);
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
            sourceBytesPerRow:body->bytes_per_row
          sourceBytesPerImage:body->bytes_per_image
                   sourceSize:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
                    toTexture:(id<MTLTexture>)body->dst
             destinationSlice:body->slice
             destinationLevel:body->level
            destinationOrigin:MTLOriginMake(body->origin.x, body->origin.y, body->origin.z)
                      options:(MTLBlitOption)body->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToScratch:
    case WMTBlitCommandCopyFromTextureToBuffer: {
      struct wmtcmd_blit_copy_from_texture_to_buffer *body = (struct wmtcmd_blit_copy_from_texture_to_buffer *)next;
      if (body->type == WMTBlitCommandCopyFromTextureToScratch)
        [state->owner->transient addObject:(id<MTLBuffer>)body->dst];
      metal4_resident(state->owner, (id<MTLAllocation>)body->dst);
      metal4_resident(state->owner, (id<MTLAllocation>)body->src);
      [encoder copyFromTexture:(id<MTLTexture>)body->src
                       sourceSlice:body->slice
                       sourceLevel:body->level
                      sourceOrigin:MTLOriginMake(body->origin.x, body->origin.y, body->origin.z)
                        sourceSize:MTLSizeMake(body->size.width, body->size.height, body->size.depth)
                          toBuffer:(id<MTLBuffer>)body->dst
                 destinationOffset:body->offset
            destinationBytesPerRow:body->bytes_per_row
          destinationBytesPerImage:body->bytes_per_image
                           options:(MTLBlitOption)body->options];
      break;
    }
    case WMTBlitCommandCopyFromTextureToTexture: {
      struct wmtcmd_blit_copy_from_texture_to_texture *body = (struct wmtcmd_blit_copy_from_texture_to_texture *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->dst);
      metal4_resident(state->owner, (id<MTLAllocation>)body->src);
      [encoder copyFromTexture:(id<MTLTexture>)body->src
                   sourceSlice:body->src_slice
                   sourceLevel:body->src_level
                  sourceOrigin:MTLOriginMake(body->src_origin.x, body->src_origin.y, body->src_origin.z)
                    sourceSize:MTLSizeMake(body->src_size.width, body->src_size.height, body->src_size.depth)
                     toTexture:(id<MTLTexture>)body->dst
              destinationSlice:body->dst_slice
              destinationLevel:body->dst_level
             destinationOrigin:MTLOriginMake(body->dst_origin.x, body->dst_origin.y, body->dst_origin.z)];
      break;
    }
    case WMTBlitCommandGenerateMipmaps: {
      struct wmtcmd_blit_generate_mipmaps *body = (struct wmtcmd_blit_generate_mipmaps *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->texture);
      [encoder generateMipmapsForTexture:(id<MTLTexture>)body->texture];
      break;
    }
    case WMTBlitCommandUpdateFence: {
      struct wmtcmd_blit_fence_op *body = (struct wmtcmd_blit_fence_op *)next;
      [encoder updateFence:(id<MTLFence>)body->fence afterEncoderStages:MTLStageBlit];
      break;
    }
    case WMTBlitCommandWaitForFence: {
      struct wmtcmd_blit_fence_op *body = (struct wmtcmd_blit_fence_op *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:MTLStageBlit];
      break;
    }
    case WMTBlitCommandFillBuffer: {
      struct wmtcmd_blit_fillbuffer *body = (struct wmtcmd_blit_fillbuffer *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->buffer);
      [encoder fillBuffer:(id<MTLBuffer>)body->buffer range:NSMakeRange(body->offset, body->length) value:body->value];
      break;
    }
    case WMTBlitCommandResetCommandsInBuffer: {
      struct wmtcmd_blit_resetcommands *body = (struct wmtcmd_blit_resetcommands *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->indirect_command_buffer);
      [encoder resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                           withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTBlitCommandCopyTexture: {
      struct wmtcmd_blit_copy_texture *body = (struct wmtcmd_blit_copy_texture *)next;
      metal4_resident(state->owner, (id<MTLAllocation>)body->dst);
      metal4_resident(state->owner, (id<MTLAllocation>)body->src);
      [encoder copyFromTexture:(id<MTLTexture>)body->src toTexture:(id<MTLTexture>)body->dst];
      break;
    }
    }

    [encoder barrierAfterEncoderStages:MTLStageBlit
                   beforeEncoderStages:MTLStageBlit
                     visibilityOptions:MTL4VisibilityOptionDevice];
    next = next->next.ptr;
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

static void
API_AVAILABLE(macos(26.0)) metal4_acceleration(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  id<MTL4ComputeCommandEncoder> encoder = (id<MTL4ComputeCommandEncoder>)state->encoder;
  while (next && !state->owner->feedback.error) {
    @autoreleasepool {
      switch ((enum WMTAccelerationStructureCommandType)next->type) {
      default:
        assert(!next->type && "unhandled acceleration structure command type");
        break;
      case WMTAccelerationStructureCommandBuild: {
        struct wmtcmd_accelerationstructure_build *body = (struct wmtcmd_accelerationstructure_build *)next;
        metal4_resident(state->owner, (id<MTLAllocation>)body->dst);
        metal4_resident(state->owner, (id<MTLAllocation>)body->src);
        if (body->scratch)
          [state->owner->transient addObject:(id<MTLBuffer>)body->scratch];
        MTL4AccelerationStructureDescriptor *desc = metal4_structure_descriptor(state->owner, &body->info);
        if (body->src)
          [encoder refitAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                                   descriptor:desc
                                  destination:(id<MTLAccelerationStructure>)body->dst
                                scratchBuffer:metal4_range(state->owner, body->scratch, body->scratch_offset)];
        else
          [encoder buildAccelerationStructure:(id<MTLAccelerationStructure>)body->dst
                                   descriptor:desc
                                scratchBuffer:metal4_range(state->owner, body->scratch, body->scratch_offset)];
        break;
      }
      case WMTAccelerationStructureCommandCopy: {
        struct wmtcmd_accelerationstructure_copy *body = (struct wmtcmd_accelerationstructure_copy *)next;
        metal4_resident(state->owner, (id<MTLAllocation>)body->dst);
        metal4_resident(state->owner, (id<MTLAllocation>)body->src);
        [encoder copyAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                   toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandCopyAndCompact: {
        struct wmtcmd_accelerationstructure_copy *body = (struct wmtcmd_accelerationstructure_copy *)next;
        metal4_resident(state->owner, (id<MTLAllocation>)body->dst);
        metal4_resident(state->owner, (id<MTLAllocation>)body->src);
        [encoder copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                             toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandWriteCompactedSize: {
        struct wmtcmd_accelerationstructure_write_compacted_size *body =
            (struct wmtcmd_accelerationstructure_write_compacted_size *)next;
        metal4_resident(state->owner, (id<MTLAllocation>)body->structure);
        [encoder writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)body->structure
                                                toBuffer:metal4_range(state->owner, body->buffer, body->offset)];
        break;
      }
      case WMTAccelerationStructureCommandWaitForFence: {
        struct wmtcmd_accelerationstructure_fence_op *body = (struct wmtcmd_accelerationstructure_fence_op *)next;
        [encoder waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:MTLStageAccelerationStructure];
        break;
      }
      case WMTAccelerationStructureCommandUpdateFence: {
        struct wmtcmd_accelerationstructure_fence_op *body = (struct wmtcmd_accelerationstructure_fence_op *)next;
        [encoder updateFence:(id<MTLFence>)body->fence afterEncoderStages:MTLStageAccelerationStructure];
        break;
      }
      }
    }
    [encoder barrierAfterEncoderStages:MTLStageAccelerationStructure
                   beforeEncoderStages:MTLStageAccelerationStructure
                     visibilityOptions:MTL4VisibilityOptionDevice];
    next = next->next.ptr;
  }
}

static NTSTATUS
_MTL4CommandEncoder_encodeCommands(void *obj) {
  struct unixcall_metal4_commands *p = obj;
  if (@available(macOS 26.0, *)) {
    MullionMetal4Encoder *state = (MullionMetal4Encoder *)p->encoder;
    if (!state || state->owner->feedback.error)
      return STATUS_SUCCESS;
    switch (p->kind) {
    case WMTMetal4Render:
      metal4_render(state, p->head.ptr);
      break;
    case WMTMetal4Compute:
      metal4_compute(state, p->head.ptr);
      break;
    case WMTMetal4Blit:
      metal4_blit(state, p->head.ptr);
      break;
    case WMTMetal4AccelerationStructure:
      metal4_acceleration(state, p->head.ptr);
      break;
    default:
      return STATUS_UNSUCCESSFUL;
    }
  }
  return STATUS_SUCCESS;
}

static void
metal4_render_pass(const struct unixcall_generic_metal4_render_pass *p) {
  struct unixcall_metal4_encoder encoder = {
      .buffer = p->buffer, .render = p->render, .samples = p->samples, .kind = WMTMetal4Render
  };
  _MTL4CommandBuffer_encoder(&encoder);
  struct unixcall_metal4_commands commands = {.encoder = encoder.ret, .head = p->commands, .kind = WMTMetal4Render};
  _MTL4CommandEncoder_encodeCommands(&commands);
  // the recorded list can be executing on another queue. leave its tail where it is.
  if (p->update) {
    struct wmtcmd_render_fence_op update = {
        .type = WMTRenderCommandUpdateFence, .fence = p->update, .stages = WMTRenderStageFragment
    };
    commands.head.ptr = &update;
    _MTL4CommandEncoder_encodeCommands(&commands);
  }
  struct unixcall_generic_obj_uint64_noret end = {.handle = encoder.ret};
  _MTL4CommandEncoder_endEncoding(&end);
}

static NTSTATUS
_MTLCommandBuffer_encodeComputePass(void *obj) {
  const struct WMTComputePassInfo *pass = obj;
  const struct WMTConstMemoryPointer *heads = pass->heads.ptr;
  id<MTLCommandBuffer> buffer = (id<MTLCommandBuffer>)pass->buffer;
  id<MTLCommandEncoder> encoder;
  const bool copy = pass->type == WMTBlitPass;
  if (copy) {
    if (pass->samples.ptr) {
      struct unixcall_mtlcommandbuffer_blitcommandencoderwithsamplebuffers blit = {
          .cmdbuf = pass->buffer, .attachments = pass->samples, .num_attachments = 1
      };
      _MTLCommandBuffer_blitCommandEncoderWithSampleBuffers(&blit);
      encoder = (id<MTLBlitCommandEncoder>)blit.ret;
    } else {
      encoder = [buffer blitCommandEncoder];
    }
  } else {
    bool concurrent = pass->type == WMTConcurrentCompute;
    if (pass->samples.ptr) {
      struct unixcall_mtlcommandbuffer_sampledcommandencoder compute = {
          .cmdbuf = pass->buffer,
          .type = concurrent ? WMTSampledConcurrentCompute : WMTSampledCompute,
          .samples = {.ptr = pass->samples.ptr}
      };
      _MTLCommandBuffer_sampledCommandEncoder(&compute);
      encoder = (id<MTLComputeCommandEncoder>)compute.ret;
    } else {
      encoder = [buffer computeCommandEncoderWithDispatchType:concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial];
    }
  }
  for (uint32_t i = 0; i < pass->count; ++i) {
    struct unixcall_generic_obj_cmd_noret commands = {.encoder = (obj_handle_t)encoder, .cmd_head = heads[i]};
    if (copy)
      _MTLBlitCommandEncoder_encodeCommands(&commands);
    else
      _MTLComputeCommandEncoder_encodeCommands(&commands);
  }
  [encoder endEncoding];
  return STATUS_SUCCESS;
}

static NTSTATUS
_MTL4CommandBuffer_encodeComputePass(void *obj) {
  struct unixcall_metal4_compute_pass *p = obj;
  struct unixcall_metal4_encoder encoder = {.buffer = p->buffer, .samples = p->samples, .kind = WMTMetal4Compute};
  _MTL4CommandBuffer_encoder(&encoder);
  const struct WMTConstMemoryPointer *heads = p->heads.ptr;
  const uint32_t *kinds = p->kinds.ptr;
  for (uint32_t i = 0; i < p->count; i++) {
    struct unixcall_metal4_commands commands = {.encoder = encoder.ret, .kind = kinds[i]};
    commands.head = heads[i];
    _MTL4CommandEncoder_encodeCommands(&commands);
  }
  struct unixcall_generic_obj_uint64_noret end = {.handle = encoder.ret, .arg = p->segment};
  return _MTL4CommandEncoder_endEncoding(&end);
}

#define WMT_UNIX_FUNC(name, ...) &_##name,
#define WMT_UNIX_THUNK(name) &thunk_##name,
const void *__wine_unix_call_funcs[] = {
    WMT_UNIX_CALLS(WMT_UNIX_FUNC, WMT_UNIX_THUNK, WMT_UNIX_FUNC, WMT_UNIX_FUNC)
};

#ifndef MULLION_NATIVE
#define thunk32_SM50Destroy thunk_SM50Destroy
#define thunk32_SM50DestroyBitcode thunk_SM50DestroyBitcode
#define thunk32_SM50FreeError thunk_SM50FreeError
#define WMT_UNIX_THUNK32(name) &thunk32_##name,
const void *__wine_unix_call_wow64_funcs[] = {
    WMT_UNIX_CALLS(WMT_UNIX_FUNC, WMT_UNIX_THUNK32, WMT_UNIX_FUNC, WMT_UNIX_FUNC)
};
#endif
