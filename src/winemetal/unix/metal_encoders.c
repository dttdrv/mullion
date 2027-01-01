#include <assert.h>
#include <stdlib.h>
#include <string.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "objc/objc-runtime.h"
#include "bridge_internal.h"



void unix_MTLCommandBuffer_commit(obj_handle_t cmdbuf) { [(id<MTLCommandBuffer>)cmdbuf commit]; }
void unix_MTLCommandBuffer_waitUntilCompleted(obj_handle_t cmdbuf) { [(id<MTLCommandBuffer>)cmdbuf waitUntilCompleted]; }
enum WMTCommandBufferStatus unix_MTLCommandBuffer_status(obj_handle_t cmdbuf) { return (enum WMTCommandBufferStatus)[(id<MTLCommandBuffer>)cmdbuf status]; }
void unix_MTLCommandBuffer_encodeSignalEvent(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) { [(id<MTLCommandBuffer>)cmdbuf encodeSignalEvent:(id<MTLSharedEvent>)event value:value]; }
void unix_MTLCommandBuffer_encodeWaitForEvent(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) { [(id<MTLCommandBuffer>)cmdbuf encodeWaitForEvent:(id<MTLSharedEvent>)event value:value]; }
obj_handle_t unix_MTLCommandBuffer_blitCommandEncoder(obj_handle_t cmdbuf) { return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf blitCommandEncoder]; }
obj_handle_t unix_MTLCommandBuffer_accelerationStructureCommandEncoder(obj_handle_t cmdbuf) { return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf accelerationStructureCommandEncoder]; }
void unix_MTLCommandEncoder_endEncoding(obj_handle_t encoder) { [(id<MTLCommandEncoder>)encoder endEncoding]; }
void unix_MTLCommandEncoder_setLabel(obj_handle_t encoder, obj_handle_t label) { [(id<MTLCommandEncoder>)encoder setLabel:(NSString *)label]; }
void unix_MTLCommandBuffer_presentDrawable(obj_handle_t cmdbuf, obj_handle_t drawable) { [(id<MTLCommandBuffer>)cmdbuf presentDrawable:(id<MTLDrawable>)drawable]; }
obj_handle_t unix_MTLCommandBuffer_error(obj_handle_t cmdbuf) { return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf error]; }
obj_handle_t unix_MTLCommandBuffer_logs(obj_handle_t cmdbuf) { return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf logs]; }
void unix_MTLCommandBuffer_pushDebugGroup(obj_handle_t cmdbuf, obj_handle_t name) { [(id<MTLCommandBuffer>)cmdbuf pushDebugGroup:(NSString *)name]; }
void unix_MTLCommandBuffer_popDebugGroup(obj_handle_t cmdbuf) { [(id<MTLCommandBuffer>)cmdbuf popDebugGroup]; }


void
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

void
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


void unix_MTLCommandBuffer_commitAndSignal(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) {
  id<MTLCommandBuffer> commands = (id<MTLCommandBuffer>)cmdbuf;
  [commands encodeSignalEvent:(id<MTLSharedEvent>)event value:value];
  [commands commit];
}


obj_handle_t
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

inline struct WMTRenderAttachments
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
bool
SamplesVertexStage(const struct WMTSampleBufferAttachmentInfo *sample) {
  return sample->start_of_encoder_sample_index != MTLCounterDontSample &&
         sample->end_of_encoder_sample_index - sample->start_of_encoder_sample_index + 1 == WMTRenderTimestampSamples;
}

obj_handle_t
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

obj_handle_t
unix_MTLCommandBuffer_renderCommandEncoder(obj_handle_t cmdbuf, struct WMTRenderPassInfo *info) {
  return renderCommandEncoder(cmdbuf, info, NULL);
}


void
unix_MTLCommandBuffer_presentDrawableAfterMinimumDuration(obj_handle_t cmdbuf, obj_handle_t drawable, double after) {
  [(id<MTLCommandBuffer>)cmdbuf presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:after];
}



obj_handle_t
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

uint64_t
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


obj_handle_t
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


enum {
  // D3D12 shares roots, samplers and views. D3D11 can bind different buffers at the same vertex and fragment slot.
  Metal4RasterBinding,
  Metal4ObjectBinding,
  Metal4MeshBinding,
  Metal4VertexBinding,
  Metal4ComputeBinding,
  Metal4BindingStageCount
};

#define METAL4_PTR_TOMBSTONE ((void *)(uintptr_t)1)

struct metal4_ptr_set {
  void **entries;
  size_t capacity;
  size_t count;
  size_t used;
};

static inline bool
metal4_ptr_valid(const void *ptr) {
  return ptr != NULL && ptr != METAL4_PTR_TOMBSTONE;
}

static inline size_t
metal4_ptr_hash(const void *ptr) {
  uintptr_t h = (uintptr_t)ptr;
  h = (h >> 4) * 11400714819323198485ull;
  return (size_t)(h ^ (h >> 32));
}

static bool
metal4_ptr_set_grow(struct metal4_ptr_set *set, size_t min_capacity) {
  size_t capacity = set->capacity ? set->capacity : 16;
  while (capacity < min_capacity)
    capacity <<= 1;
  void **entries = calloc(capacity, sizeof(*entries));
  if (!entries)
    return false;
  size_t mask = capacity - 1;
  for (size_t i = 0; i < set->capacity; i++) {
    void *ptr = set->entries[i];
    if (!metal4_ptr_valid(ptr))
      continue;
    size_t slot = metal4_ptr_hash(ptr) & mask;
    while (entries[slot])
      slot = (slot + 1) & mask;
    entries[slot] = ptr;
  }
  free(set->entries);
  set->entries = entries;
  set->capacity = capacity;
  set->used = set->count;
  return true;
}

static inline bool
metal4_ptr_set_contains(const struct metal4_ptr_set *set, const void *ptr) {
  if (!set->count || !ptr)
    return false;
  size_t mask = set->capacity - 1;
  size_t slot = metal4_ptr_hash(ptr) & mask;
  for (;;) {
    void *entry = set->entries[slot];
    if (entry == ptr)
      return true;
    if (!entry)
      return false;
    slot = (slot + 1) & mask;
  }
}

static bool
metal4_ptr_set_insert(struct metal4_ptr_set *set, void *ptr) {
  if (!ptr)
    return true;
  if ((set->used + 1) * 2 > set->capacity) {
    size_t target = set->count * 2 >= set->capacity ? (set->capacity ? set->capacity * 2 : 16) : set->capacity;
    if (!metal4_ptr_set_grow(set, target))
      return false;
  }
  size_t mask = set->capacity - 1;
  size_t slot = metal4_ptr_hash(ptr) & mask;
  size_t first_tombstone = SIZE_MAX;
  for (;;) {
    void *entry = set->entries[slot];
    if (entry == ptr)
      return true;
    if (!entry) {
      size_t dst = first_tombstone != SIZE_MAX ? first_tombstone : slot;
      set->entries[dst] = ptr;
      set->count++;
      if (first_tombstone == SIZE_MAX)
        set->used++;
      return true;
    }
    if (entry == METAL4_PTR_TOMBSTONE && first_tombstone == SIZE_MAX)
      first_tombstone = slot;
    slot = (slot + 1) & mask;
  }
}

static bool
metal4_ptr_set_remove(struct metal4_ptr_set *set, const void *ptr) {
  if (!set->count || !ptr)
    return false;
  size_t mask = set->capacity - 1;
  size_t slot = metal4_ptr_hash(ptr) & mask;
  for (;;) {
    void *entry = set->entries[slot];
    if (entry == ptr) {
      set->entries[slot] = METAL4_PTR_TOMBSTONE;
      set->count--;
      return true;
    }
    if (!entry)
      return false;
    slot = (slot + 1) & mask;
  }
}

static void
metal4_ptr_set_clear(struct metal4_ptr_set *set) {
  if (set->used)
    memset(set->entries, 0, set->capacity * sizeof(*set->entries));
  set->count = 0;
  set->used = 0;
}

static void
metal4_ptr_set_clear_release(struct metal4_ptr_set *set) {
  if (set->count) {
    for (size_t i = 0; i < set->capacity; i++) {
      id obj = (id)set->entries[i];
      if (metal4_ptr_valid(obj))
        [obj release];
    }
  }
  metal4_ptr_set_clear(set);
}

static void
metal4_ptr_set_destroy(struct metal4_ptr_set *set) {
  free(set->entries);
  *set = (struct metal4_ptr_set){0};
}

static void
metal4_ptr_set_destroy_release(struct metal4_ptr_set *set) {
  if (set->count) {
    for (size_t i = 0; i < set->capacity; i++) {
      id obj = (id)set->entries[i];
      if (metal4_ptr_valid(obj))
        [obj release];
    }
  }
  metal4_ptr_set_destroy(set);
}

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
  // buffers, drawables' textures and uploaded bytes that passes use beside them.
  id<MTLResidencySet> residency;
  bool residency_dirty;
  bool external_heaps;
  // allocations held by this buffer's residency set (each entry owns a +1 retain)
  struct metal4_ptr_set allocations;
  // what the set holds from the buffer it last served (MullionMetal4Parts): hits transfer ownership into `allocations`
  // without retain/release, and commit removes only what this buffer did not use
  struct metal4_ptr_set carried;
  // unretained subset of `allocations` that must not outlast the buffer (drawables, scratch)
  struct metal4_ptr_set transient;
  // new allocations batched for one addAllocations:count: call before commit
  id<MTLAllocation> *pending_adds;
  size_t pending_add_count, pending_add_capacity;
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

struct metal4_range_entry {
  const void *key;
  uint64_t start;
  uint64_t end;
  bool is_heap;
};

#define METAL4_HAZARD_SLOTS 64

struct metal4_hazard_tracker {
  struct metal4_range_entry reads[METAL4_HAZARD_SLOTS];
  struct metal4_range_entry writes[METAL4_HAZARD_SLOTS];
  uint32_t read_count;
  uint32_t write_count;
  uint64_t active_stage;
  bool reads_overflowed;
  bool has_accel_writes;
  bool has_tlas_reads;
  bool has_heap_access;
  bool has_compute_work;
};

static inline void
metal4_hazard_reset(struct metal4_hazard_tracker *tracker) {
  tracker->read_count = 0;
  tracker->write_count = 0;
  tracker->active_stage = 0;
  tracker->reads_overflowed = false;
  tracker->has_accel_writes = false;
  tracker->has_tlas_reads = false;
  tracker->has_heap_access = false;
  tracker->has_compute_work = false;
}

static inline uint64_t
metal4_range_end(uint64_t start, uint64_t length) {
  return length > UINT64_MAX - start ? UINT64_MAX : start + length;
}

static inline bool
metal4_ranges_overlap(const struct metal4_range_entry *a, const struct metal4_range_entry *b) {
  return a->key == b->key && a->start < b->end && b->start < a->end;
}

static bool
metal4_range_list_overlaps(
    const struct metal4_range_entry *list, uint32_t count, const struct metal4_range_entry *entry
) {
  if (!entry->key || entry->start >= entry->end)
    return false;
  for (uint32_t i = 0; i < count; i++)
    if (metal4_ranges_overlap(&list[i], entry))
      return true;
  return false;
}

static bool
metal4_range_list_add(struct metal4_range_entry *list, uint32_t *count, const struct metal4_range_entry *entry) {
  if (!entry->key || entry->start >= entry->end)
    return true;
  for (uint32_t i = 0; i < *count; i++) {
    if (list[i].key != entry->key)
      continue;
    if (list[i].start <= entry->start && list[i].end >= entry->end) {
      list[i].is_heap |= entry->is_heap;
      return true;
    }
    if (entry->start <= list[i].start && entry->end >= list[i].end) {
      bool was_heap = list[i].is_heap;
      list[i] = *entry;
      list[i].is_heap |= was_heap;
      return true;
    }
  }
  if (*count >= METAL4_HAZARD_SLOTS)
    return false;
  list[(*count)++] = *entry;
  return true;
}

API_AVAILABLE(macos(26.0)) @interface MullionMetal4Encoder : NSObject {
@public
  MullionMetal4Buffer *owner;
  id<MTL4CommandEncoder> encoder;
  bool tables_set[Metal4BindingStageCount];
  MTLGPUAddress *bases;
  MTLGPUAddress inline_bases[Metal4BindingStageCount * 32];
  MTLSize threadgroup;
  struct WMTSampleBufferAttachmentInfo samples;
  struct metal4_hazard_tracker hazards;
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
  struct metal4_ptr_set transient;
  // what `residency` holds, kept alive until a buffer takes the set (MullionMetal4Buffer's `carried`)
  struct metal4_ptr_set carried;
  struct metal4_ptr_set spare;
  id<MTLAllocation> *pending_adds;
  size_t pending_add_capacity;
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
  metal4_ptr_set_destroy(&transient);
  metal4_ptr_set_destroy_release(&carried);
  metal4_ptr_set_destroy_release(&spare);
  free(pending_adds);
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

// batches removals from the command buffer's residency set
static bool
API_AVAILABLE(macos(26.0)) metal4_remove_allocations(MullionMetal4Buffer *state, const struct metal4_ptr_set *resources) {
  if (!resources->count)
    return false;
  id<MTLAllocation> batch[256];
  NSUInteger count = 0;
  for (size_t i = 0; i < resources->capacity; i++) {
    id<MTLAllocation> resource = (id<MTLAllocation>)resources->entries[i];
    if (!metal4_ptr_valid(resource))
      continue;
    batch[count++] = resource;
    if (count == sizeof(batch) / sizeof(*batch)) {
      [state->residency removeAllocations:batch count:count];
      count = 0;
    }
  }
  if (count)
    [state->residency removeAllocations:batch count:count];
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
    if (metal4_remove_allocations(self, &transient)) {
      [residency commit];
      for (size_t i = 0; i < transient.capacity; i++) {
        id obj = (id)transient.entries[i];
        if (metal4_ptr_valid(obj) && metal4_ptr_set_remove(&allocations, obj))
          [obj release];
      }
      metal4_ptr_set_clear(&transient);
    }
    idle->carried = allocations;
    allocations = (struct metal4_ptr_set){0};
    idle->spare = carried;
    carried = (struct metal4_ptr_set){0};
    idle->transient = transient;
    transient = (struct metal4_ptr_set){0};
    idle->pending_adds = pending_adds;
    idle->pending_add_capacity = pending_add_capacity;
    pending_adds = NULL;
    pending_add_count = pending_add_capacity = 0;
    idle->bytes = bytes_used && [bytes length] == vm_page_size ? bytes : nil;
    [allocator reset];
    idle->allocator = allocator;
    allocator = nil;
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
  metal4_ptr_set_destroy(&transient);
  metal4_ptr_set_destroy_release(&allocations);
  metal4_ptr_set_destroy_release(&carried);
  free(pending_adds);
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

enum {
  Metal4ResidentTexture = 1 << 0,      // id<MTLTexture> (check iosurface for transient drawables)
  Metal4ResidentMaybeTexture = 1 << 1, // id<MTLResource> of unknown concrete kind (UseResource)
  Metal4ResidentTransient = 1 << 2,    // must be removed from residency after completion (scratch)
};

static bool
API_AVAILABLE(macos(26.0)) metal4_resident_flags(
    MullionMetal4Buffer *state, id<MTLAllocation> resource, unsigned flags
) {
  if (!resource)
    return true;
  if (!metal4_ptr_set_contains(&state->allocations, resource)) {
    if (metal4_ptr_set_remove(&state->carried, resource)) {
      // already in the residency set from the recycled buffer: transfer ownership without retain/release
      if (!metal4_ptr_set_insert(&state->allocations, resource)) {
        [resource release];
        [state fail:nil];
        return false;
      }
    } else {
      if (state->pending_add_count == state->pending_add_capacity) {
        size_t next_cap = state->pending_add_capacity ? state->pending_add_capacity * 2 : 64;
        id<MTLAllocation> *grown = realloc(state->pending_adds, next_cap * sizeof(*grown));
        if (!grown) {
          [state fail:nil];
          return false;
        }
        state->pending_adds = grown;
        state->pending_add_capacity = next_cap;
      }
      if (!metal4_ptr_set_insert(&state->allocations, resource)) {
        [state fail:nil];
        return false;
      }
      [resource retain];
      state->pending_adds[state->pending_add_count++] = resource;
      state->residency_dirty = true;
      if ((flags & Metal4ResidentTexture) && [(id<MTLTexture>)resource iosurface])
        flags |= Metal4ResidentTransient;
      else if ((flags & Metal4ResidentMaybeTexture) && [resource respondsToSelector:@selector(iosurface)] &&
               [(id<MTLTexture>)resource iosurface])
        flags |= Metal4ResidentTransient;
    }
  }
  if (flags & Metal4ResidentTransient) {
    if (!metal4_ptr_set_insert(&state->transient, resource)) {
      [state fail:nil];
      return false;
    }
  }
  return true;
}

static MTLGPUAddress
API_AVAILABLE(macos(26.0)) metal4_address(MullionMetal4Buffer *state, obj_handle_t buffer) {
  metal4_resident_flags(state, (id<MTLBuffer>)buffer, 0);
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
    bool resident = metal4_resident_flags(owner, buffer, 0);
    [buffer release];
    if (!resident)
      return;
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
  metal4_resident_flags(state->owner, (id<MTLTexture>)texture, Metal4ResidentTexture);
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
      parts->transient = (struct metal4_ptr_set){0};
      state->residency = parts->residency;
      parts->residency = nil;
      state->carried = parts->carried;
      parts->carried = (struct metal4_ptr_set){0};
      state->allocations = parts->spare;
      parts->spare = (struct metal4_ptr_set){0};
      state->pending_adds = parts->pending_adds;
      state->pending_add_capacity = parts->pending_add_capacity;
      parts->pending_adds = NULL;
      parts->pending_add_capacity = 0;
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
    if (!state->residency)
      state->residency =
          [state->device newResidencySetWithDescriptor:[[[MTLResidencySetDescriptor alloc] init] autorelease]
                                                 error:nil];
    // queue operations can precede this buffer. reserve its completion feedback before accepting them.
    state->options = [[MTL4CommitOptions alloc] init];
    if (!state->buffer || !state->allocator || !state->residency || !state->options) {
      [state fail:nil];
      return (obj_handle_t)state;
    }
    [state->buffer beginCommandBufferWithAllocator:state->allocator];
    [state->buffer useResidencySet:state->residency];
    return (obj_handle_t)state;
  }
  return 0;
}

obj_handle_t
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

obj_handle_t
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
      metal4_hazard_reset(&state->hazards);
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
      metal4_hazard_reset(&state->hazards);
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
        metal4_resident_flags(owner, (id<MTLTexture>)info->colors[i].texture, Metal4ResidentTexture);
        metal4_resident_flags(owner, (id<MTLTexture>)info->colors[i].resolve_texture, Metal4ResidentTexture);
      }
      metal4_resident_flags(owner, (id<MTLTexture>)info->depth.texture, Metal4ResidentTexture);
      metal4_resident_flags(owner, (id<MTLTexture>)info->stencil.texture, Metal4ResidentTexture);
      metal4_resident_flags(owner, (id<MTLBuffer>)info->visibility_buffer, 0);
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
      return 0;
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

void
unix_MTL4CommandBuffer_orderAliases(obj_handle_t buffer_handle, bool inside) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *buffer = (MullionMetal4Buffer *)buffer_handle;
    buffer->order_aliases = true;
    buffer->aliases_inside = inside;
  }
}

void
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
    bool removed = metal4_remove_allocations(state, &state->carried);
    if (state->pending_add_count) {
      [state->residency addAllocations:state->pending_adds count:state->pending_add_count];
      state->pending_add_count = 0;
    }
    if (removed || state->residency_dirty) {
      [state->residency commit];
      state->residency_dirty = false;
    }
    metal4_ptr_set_clear_release(&state->carried);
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

struct WMTMetal4Segment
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

void
unix_MTL4CommandBuffer_commit(obj_handle_t buffer, obj_handle_t tiles) {
  metal4_commit(buffer, tiles);
}

void
unix_MTL4CommandBuffer_commitAndSignal(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    metal4_commit(buffer, 0);
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    [state->queue signalEvent:state->event value:state->value];
  }
}

struct WMTMetal4Feedback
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
void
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

struct WMTMetal4QueueFeedback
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

void
unix_MTL4CommandBuffer_waitUntilCompleted(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    dispatch_group_wait(state->feedback_ready, DISPATCH_TIME_FOREVER);
  }
}

void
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

obj_handle_t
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

uint64_t
unix_MTLDevice_queryTimestampFrequency(obj_handle_t device) {
  if (@available(macOS 26.0, *))
    return [(id<MTLDevice>)device queryTimestampFrequency];
  return 0;
}

void
unix_MTL4CommandBuffer_waitForEvent(obj_handle_t buffer, obj_handle_t event, uint64_t value) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    [state->wait_event release];
    state->wait_event = [(id<MTLEvent>)event retain];
    state->wait_value = value;
  }
}

void
unix_MTL4CommandBuffer_present(obj_handle_t buffer, obj_handle_t drawable, double after) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    state->drawable = [(id<MTLDrawable>)drawable retain];
    state->after = after;
  }
}

/* what a scaler encodes its own passes into. for a Metal 4 buffer its compute encoder ends first (updating the
 * buffer's fence), and the textures are made resident in the buffer's residency set */
id
scaling_commands(obj_handle_t cmdbuf, bool metal4, const obj_handle_t *textures, unsigned count) {
  if (@available(macOS 26.0, *)) {
    if (metal4) {
      MullionMetal4Buffer *state = (MullionMetal4Buffer *)cmdbuf;
      [state closeCompute];
      state->external_heaps = true;
      for (unsigned i = 0; i < count; i++)
        metal4_resident_flags(state, (id<MTLTexture>)textures[i], Metal4ResidentTexture);
      return state->buffer;
    }
  }
  return (id)cmdbuf;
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
      metal4_resident_flags(state, (id<MTLBuffer>)g->buffer, Metal4ResidentTransient);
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
use_allocation_flags(MullionMetal4Encoder *metal4, obj_handle_t resource, unsigned flags) {
  if (metal4)
    metal4_resident_flags(metal4->owner, (id<MTLAllocation>)resource, flags);
}

WMT_READER
use_allocation(MullionMetal4Encoder *metal4, obj_handle_t resource) {
  use_allocation_flags(metal4, resource, 0);
}

// scratch must not outlast the Metal 4 command buffer
WMT_READER
use_scratch(MullionMetal4Encoder *metal4, obj_handle_t buffer) {
  if (metal4)
    metal4_resident_flags(metal4->owner, (id<MTLBuffer>)buffer, Metal4ResidentTransient);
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
        use_allocation_flags(metal4, body->resource, Metal4ResidentMaybeTexture);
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
      obj_handle_t selected = WMTReadPipeline(&body->pso);
      use_allocation(metal4, selected);
      pipeline = selected != 0;
      if (pipeline)
        [encoder setRenderPipelineState:(id<MTLRenderPipelineState>)selected];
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
    bool resident = metal4_resident_flags(owner, commands, 0);
    [commands release];
    if (!resident)
      return;
    owner->parts = commands;
    owner->parts_used = 0;
  }
  id<MTLIndirectComputeCommand> command = [owner->parts indirectComputeCommandAtIndex:owner->parts_used];
  [command setStageInRegion:region];
  [command concurrentDispatchThreadgroups:region.size threadsPerThreadgroup:group];
  [(id<MTL4ComputeCommandEncoder>)state->encoder executeCommandsInBuffer:owner->parts
                                                               withRange:NSMakeRange(owner->parts_used++, 1)];
}

static inline struct metal4_range_entry
metal4_resource_range(id<MTLResource> res) {
  if (!res)
    return (struct metal4_range_entry){NULL, 0, 0, false};
  id<MTLHeap> heap = [res heap];
  if (heap) {
    if ([heap type] == MTLHeapTypePlacement && ![res isAliasable]) {
      uint64_t alloc_size = [res allocatedSize];
      if (alloc_size) {
        uint64_t base = [res heapOffset];
        return (struct metal4_range_entry){(const void *)heap, base, metal4_range_end(base, alloc_size), true};
      }
    }
    return (struct metal4_range_entry){(const void *)heap, 0, UINT64_MAX, true};
  }
  return (struct metal4_range_entry){(const void *)res, 0, UINT64_MAX, false};
}

static inline struct metal4_range_entry
metal4_blit_buffer_range(id<MTLBuffer> buf, uint64_t offset, uint64_t length) {
  if (!buf || !length)
    return (struct metal4_range_entry){NULL, 0, 0, false};
  id<MTLHeap> heap = [buf heap];
  if (heap) {
    if ([heap type] == MTLHeapTypePlacement && ![buf isAliasable]) {
      uint64_t alloc_size = [buf allocatedSize];
      if (alloc_size) {
        uint64_t base = [buf heapOffset];
        uint64_t buf_len = [buf length];
        uint64_t span = buf_len > alloc_size ? buf_len : alloc_size;
        uint64_t clamped_off = offset < span ? offset : span;
        uint64_t avail = span - clamped_off;
        uint64_t clamped_len = length < avail ? length : avail;
        if (!clamped_len)
          return (struct metal4_range_entry){(const void *)heap, base, metal4_range_end(base, span), true};
        uint64_t start = metal4_range_end(base, clamped_off);
        return (struct metal4_range_entry){(const void *)heap, start, metal4_range_end(start, clamped_len), true};
      }
    }
    return (struct metal4_range_entry){(const void *)heap, 0, UINT64_MAX, true};
  }
  return (struct metal4_range_entry){(const void *)buf, offset, metal4_range_end(offset, length), false};
}

static inline struct metal4_range_entry
metal4_blit_texture_range(id<MTLTexture> tex, uint32_t level, uint32_t slice) {
  if (!tex)
    return (struct metal4_range_entry){NULL, 0, 0, false};
  uint64_t real_level = level, real_slice = slice;
  id<MTLTexture> cur = tex;
  for (;;) {
    id<MTLBuffer> buf = [cur buffer];
    if (buf)
      return metal4_blit_buffer_range(buf, 0, UINT64_MAX);
    id<MTLTexture> parent = [cur parentTexture];
    if (!parent)
      break;
    real_level += [cur parentRelativeLevel];
    real_slice += [cur parentRelativeSlice];
    cur = parent;
  }
  if ([cur heap])
    return metal4_resource_range(cur);
  uint64_t sub = (real_slice << 16) | (real_level & 0xFFFFu);
  return (struct metal4_range_entry){(const void *)cur, sub, sub + 1, false};
}

static inline struct metal4_range_entry
metal4_blit_texture_all(id<MTLTexture> tex) {
  if (!tex)
    return (struct metal4_range_entry){NULL, 0, 0, false};
  id<MTLTexture> cur = tex;
  for (;;) {
    id<MTLBuffer> buf = [cur buffer];
    if (buf)
      return metal4_blit_buffer_range(buf, 0, UINT64_MAX);
    id<MTLTexture> parent = [cur parentTexture];
    if (!parent)
      break;
    cur = parent;
  }
  return metal4_resource_range(cur);
}

static inline void
API_AVAILABLE(macos(26.0)) metal4_hazard_flush(
    id<MTL4ComputeCommandEncoder> encoder, struct metal4_hazard_tracker *tracker, MTLStages before_stage
) {
  if (!tracker->read_count && !tracker->write_count && !tracker->reads_overflowed)
    return;
  MTLStages after = tracker->active_stage ? (MTLStages)tracker->active_stage
                                          : (MTLStageBlit | MTLStageAccelerationStructure);
  MTL4VisibilityOptions visibility = tracker->has_heap_access
                                         ? (MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias)
                                         : MTL4VisibilityOptionDevice;
  [encoder barrierAfterEncoderStages:after beforeEncoderStages:before_stage visibilityOptions:visibility];
  metal4_hazard_reset(tracker);
}

static void
API_AVAILABLE(macos(26.0)) metal4_hazard_sync(
    id<MTL4ComputeCommandEncoder> encoder, struct metal4_hazard_tracker *tracker, MTLStages stage,
    const struct metal4_range_entry *reads, uint32_t read_count,
    const struct metal4_range_entry *writes, uint32_t write_count,
    bool force_barrier, bool sets_accel_write
) {
  bool has_prior = tracker->read_count || tracker->write_count || tracker->reads_overflowed ||
                   tracker->has_tlas_reads || tracker->has_compute_work;
  bool stage_switch = has_prior && ((tracker->active_stage && tracker->active_stage != (uint64_t)stage) ||
                                    tracker->has_compute_work);
  bool need_barrier = force_barrier || stage_switch;
  if (!need_barrier && tracker->reads_overflowed && write_count)
    need_barrier = true;
  if (!need_barrier && tracker->has_tlas_reads && sets_accel_write)
    need_barrier = true;
  for (uint32_t i = 0; !need_barrier && i < read_count; i++)
    if (metal4_range_list_overlaps(tracker->writes, tracker->write_count, &reads[i]))
      need_barrier = true;
  for (uint32_t i = 0; !need_barrier && i < write_count; i++) {
    if (metal4_range_list_overlaps(tracker->writes, tracker->write_count, &writes[i]) ||
        metal4_range_list_overlaps(tracker->reads, tracker->read_count, &writes[i]))
      need_barrier = true;
  }
  if (!need_barrier && tracker->write_count + write_count > METAL4_HAZARD_SLOTS)
    need_barrier = true;
  bool current_has_heap = false;
  for (uint32_t i = 0; i < read_count; i++)
    current_has_heap |= reads[i].is_heap;
  for (uint32_t i = 0; i < write_count; i++)
    current_has_heap |= writes[i].is_heap;
  if (!need_barrier && tracker->has_tlas_reads && current_has_heap && write_count)
    need_barrier = true;
  if (need_barrier && has_prior) {
    MTLStages after = tracker->active_stage ? (MTLStages)tracker->active_stage : 0;
    if (tracker->has_compute_work)
      after |= MTLStageDispatch;
    if (!after)
      after = stage;
    MTL4VisibilityOptions visibility =
        (tracker->has_heap_access || current_has_heap)
            ? (MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias)
            : MTL4VisibilityOptionDevice;
    [encoder barrierAfterEncoderStages:after beforeEncoderStages:stage visibilityOptions:visibility];
    metal4_hazard_reset(tracker);
  }
  tracker->active_stage = (uint64_t)stage;
  tracker->has_heap_access |= current_has_heap;
  for (uint32_t i = 0; i < read_count; i++) {
    if (!metal4_range_list_add(tracker->reads, &tracker->read_count, &reads[i]))
      tracker->reads_overflowed = true;
  }
  for (uint32_t i = 0; i < write_count; i++)
    metal4_range_list_add(tracker->writes, &tracker->write_count, &writes[i]);
  if (sets_accel_write)
    tracker->has_accel_writes = true;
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
      if (metal4) {
        metal4_hazard_flush((id<MTL4ComputeCommandEncoder>)encoder, &metal4->hazards, MTLStageDispatch);
        metal4->hazards.has_compute_work = true;
      }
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
        metal4_hazard_flush((id<MTL4ComputeCommandEncoder>)encoder, &metal4->hazards, MTLStageDispatch);
        metal4->hazards.has_compute_work = true;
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
      if (metal4) {
        metal4_hazard_flush((id<MTL4ComputeCommandEncoder>)encoder, &metal4->hazards, MTLStageDispatch);
        metal4->hazards.has_compute_work = true;
      }
      [encoder dispatchThreads:metal_size(body->size) threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      const struct wmtcmd_compute_dispatch_indirect *body = (const void *)next;
      if (metal4) {
        metal4_hazard_flush((id<MTL4ComputeCommandEncoder>)encoder, &metal4->hazards, MTLStageDispatch);
        metal4->hazards.has_compute_work = true;
        [(id<MTL4ComputeCommandEncoder>)encoder
            dispatchThreadgroupsWithIndirectBuffer:metal4_address(metal4->owner, body->indirect_args_buffer) +
                                                   body->indirect_args_offset
                             threadsPerThreadgroup:threadgroup_size];
      } else {
        [encoder dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)body->indirect_args_buffer
                                   indirectBufferOffset:body->indirect_args_offset
                                  threadsPerThreadgroup:threadgroup_size];
      }
      break;
    }
    case WMTComputeCommandSetLabel: {
      const struct wmtcmd_compute_setlabel *body = (const void *)next;
      encoder.label = (NSString *)body->label;
      break;
    }
    case WMTComputeCommandSetPSO: {
      const struct wmtcmd_compute_setpso *body = (const void *)next;
      obj_handle_t selected = WMTReadPipeline(&body->pso);
      [encoder setComputePipelineState:(id<MTLComputePipelineState>)selected];
      threadgroup_size = metal_size(body->threadgroup_size);
      if (metal4)
        metal4->threadgroup = threadgroup_size;
      use_allocation(metal4, selected);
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
        use_allocation_flags(metal4, body->resource, Metal4ResidentMaybeTexture);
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
      if (metal4) {
        bool has_pending = metal4->hazards.read_count || metal4->hazards.write_count ||
                           metal4->hazards.reads_overflowed || metal4->hazards.active_stage ||
                           metal4->hazards.has_compute_work;
        MTLStages after = MTLStageDispatch | (MTLStages)metal4->hazards.active_stage;
        MTLStages before =
            has_pending ? (MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure) : MTLStageDispatch;
        MTL4VisibilityOptions visibility =
            (body->scope & WMTBarrierScopeAliases) || metal4->hazards.has_heap_access
                ? (MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias)
                : MTL4VisibilityOptionDevice;
        [(id<MTL4ComputeCommandEncoder>)encoder barrierAfterEncoderStages:after
                                                      beforeEncoderStages:before
                                                        visibilityOptions:visibility];
        metal4_hazard_reset(&metal4->hazards);
      } else {
        [encoder memoryBarrierWithScope:(MTLBarrierScope)(body->scope & ~WMTBarrierScopeAliases)];
      }
      break;
    }
    case WMTComputeCommandExecuteCommandsInBuffer: {
      const struct wmtcmd_compute_executecommands *body = (const void *)next;
      use_allocation(metal4, body->indirect_command_buffer);
      if (metal4) {
        metal4_hazard_flush((id<MTL4ComputeCommandEncoder>)encoder, &metal4->hazards, MTLStageDispatch);
        metal4->hazards.has_compute_work = true;
      }
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBufferIndirect: {
      const struct wmtcmd_compute_executecommands_indirect *body = (const void *)next;
      use_allocation(metal4, body->indirect_command_buffer);
      if (metal4) {
        metal4_hazard_flush((id<MTL4ComputeCommandEncoder>)encoder, &metal4->hazards, MTLStageDispatch);
        metal4->hazards.has_compute_work = true;
        [(id<MTL4ComputeCommandEncoder>)encoder
            executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                     indirectBuffer:metal4_address(metal4->owner, body->indirect_buffer) + body->indirect_buffer_offset];
      } else {
        [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                          indirectBuffer:(id<MTLBuffer>)body->indirect_buffer
                    indirectBufferOffset:body->indirect_buffer_offset];
      }
      break;
    }
    }
  }
}

WMT_READER
read_blit_commands(id<MTLBlitCommandEncoder> encoder, MullionMetal4Encoder *metal4, const struct wmtcmd_base *next) {
  id<MTL4ComputeCommandEncoder> encoder4 = (id<MTL4ComputeCommandEncoder>)encoder;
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
      if (metal4 && body->copy_length) {
        struct metal4_range_entry rd =
            metal4_blit_buffer_range((id<MTLBuffer>)body->src, body->src_offset, body->copy_length);
        struct metal4_range_entry wr =
            metal4_blit_buffer_range((id<MTLBuffer>)body->dst, body->dst_offset, body->copy_length);
        metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
      }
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
      use_allocation_flags(metal4, body->dst, Metal4ResidentTexture);
      use_allocation(metal4, body->src);
      if (metal4) {
        struct metal4_range_entry rd = metal4_blit_buffer_range((id<MTLBuffer>)body->src, body->src_offset, UINT64_MAX);
        struct metal4_range_entry wr = metal4_blit_texture_range((id<MTLTexture>)body->dst, body->level, body->slice);
        metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
      }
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
      use_allocation_flags(metal4, body->src, Metal4ResidentTexture);
      if (metal4) {
        struct metal4_range_entry rd = metal4_blit_texture_range((id<MTLTexture>)body->src, body->level, body->slice);
        struct metal4_range_entry wr = metal4_blit_buffer_range((id<MTLBuffer>)body->dst, body->offset, UINT64_MAX);
        metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
      }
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
      use_allocation_flags(metal4, body->dst, Metal4ResidentTexture);
      use_allocation_flags(metal4, body->src, Metal4ResidentTexture);
      if (metal4) {
        struct metal4_range_entry rd =
            metal4_blit_texture_range((id<MTLTexture>)body->src, body->src_level, body->src_slice);
        struct metal4_range_entry wr =
            metal4_blit_texture_range((id<MTLTexture>)body->dst, body->dst_level, body->dst_slice);
        metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
      }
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
      use_allocation_flags(metal4, body->texture, Metal4ResidentTexture);
      if (metal4) {
        struct metal4_range_entry whole = metal4_blit_texture_all((id<MTLTexture>)body->texture);
        metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageBlit, &whole, 1, &whole, 1, false, false);
      }
      [encoder generateMipmapsForTexture:(id<MTLTexture>)body->texture];
      break;
    }
    case WMTBlitCommandUpdateFence: {
      const struct wmtcmd_blit_fence_op *body = (const void *)next;
      if (metal4)
        [encoder4 updateFence:(id<MTLFence>)body->fence afterEncoderStages:MTLStageBlit];
      else
        [encoder updateFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandWaitForFence: {
      const struct wmtcmd_blit_fence_op *body = (const void *)next;
      if (metal4)
        [encoder4 waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:MTLStageBlit];
      else
        [encoder waitForFence:(id<MTLFence>)body->fence];
      break;
    }
    case WMTBlitCommandFillBuffer: {
      const struct wmtcmd_blit_fillbuffer *body = (const void *)next;
      use_allocation(metal4, body->buffer);
      if (metal4 && body->length) {
        struct metal4_range_entry wr = metal4_blit_buffer_range((id<MTLBuffer>)body->buffer, body->offset, body->length);
        metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageBlit, NULL, 0, &wr, 1, false, false);
      }
      [encoder fillBuffer:(id<MTLBuffer>)body->buffer range:NSMakeRange(body->offset, body->length) value:body->value];
      break;
    }
    case WMTBlitCommandCopyTexture: {
      const struct wmtcmd_blit_copy_texture *body = (const void *)next;
      use_allocation_flags(metal4, body->dst, Metal4ResidentTexture);
      use_allocation_flags(metal4, body->src, Metal4ResidentTexture);
      if (metal4) {
        struct metal4_range_entry rd = metal4_blit_texture_all((id<MTLTexture>)body->src);
        struct metal4_range_entry wr = metal4_blit_texture_all((id<MTLTexture>)body->dst);
        metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
      }
      [encoder copyFromTexture:(id<MTLTexture>)body->src toTexture:(id<MTLTexture>)body->dst];
      break;
    }
    }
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
          struct metal4_hazard_tracker *hazards = &metal4->hazards;
          use_allocation(metal4, body->dst);
          use_allocation(metal4, body->src);
          if (body->scratch)
            use_scratch(metal4, body->scratch);
          // TLAS builds indirectly reference BLASes via instance_buffer; serialize after any prior AS write
          bool force_barrier = body->info.instances && hazards->has_accel_writes;
          bool geom_has_heap = false;
          struct metal4_range_entry reads[4];
          uint32_t read_count = 0;
          if (body->src)
            reads[read_count++] = metal4_resource_range((id<MTLResource>)body->src);
          if (body->info.instances) {
            if (body->info.instance_buffer)
              reads[read_count++] =
                  metal4_blit_buffer_range((id<MTLBuffer>)body->info.instance_buffer, 0, UINT64_MAX);
          } else {
            const struct WMTAccelerationStructureGeometry *geometries = body->info.geometries.ptr;
            for (uint32_t i = 0; !(force_barrier && geom_has_heap) && i < body->info.geometry_count; i++) {
              const struct WMTAccelerationStructureGeometry *g = &geometries[i];
              struct metal4_range_entry bufs[3] = {
                  metal4_blit_buffer_range((id<MTLBuffer>)g->buffer, g->offset, UINT64_MAX),
                  metal4_blit_buffer_range((id<MTLBuffer>)g->index_buffer, g->index_offset, UINT64_MAX),
                  metal4_blit_buffer_range((id<MTLBuffer>)g->transform_buffer, g->transform_offset, UINT64_MAX),
              };
              for (unsigned k = 0; k < 3; k++) {
                geom_has_heap |= bufs[k].is_heap;
                if (!force_barrier && metal4_range_list_overlaps(hazards->writes, hazards->write_count, &bufs[k]))
                  force_barrier = true;
              }
            }
          }
          struct metal4_range_entry writes[2];
          uint32_t write_count = 0;
          writes[write_count++] = metal4_resource_range((id<MTLResource>)body->dst);
          if (body->scratch) {
            uint64_t scratch_len = body->src ? body->info.refit_scratch_size : body->info.build_scratch_size;
            writes[write_count++] = metal4_blit_buffer_range((id<MTLBuffer>)body->scratch, body->scratch_offset,
                                                             scratch_len ? scratch_len : UINT64_MAX);
          }
          hazards->has_heap_access |= geom_has_heap;
          metal4_hazard_sync(encoder4, hazards, MTLStageAccelerationStructure, reads, read_count, writes, write_count,
                             force_barrier, true);
          if (body->info.instances) {
            hazards->has_tlas_reads = true;
          } else {
            const struct WMTAccelerationStructureGeometry *geometries = body->info.geometries.ptr;
            for (uint32_t i = 0; i < body->info.geometry_count; i++) {
              const struct WMTAccelerationStructureGeometry *g = &geometries[i];
              struct metal4_range_entry bufs[3] = {
                  metal4_blit_buffer_range((id<MTLBuffer>)g->buffer, g->offset, UINT64_MAX),
                  metal4_blit_buffer_range((id<MTLBuffer>)g->index_buffer, g->index_offset, UINT64_MAX),
                  metal4_blit_buffer_range((id<MTLBuffer>)g->transform_buffer, g->transform_offset, UINT64_MAX),
              };
              for (unsigned k = 0; k < 3; k++) {
                hazards->has_heap_access |= bufs[k].is_heap;
                if (!metal4_range_list_add(hazards->reads, &hazards->read_count, &bufs[k]))
                  hazards->reads_overflowed = true;
              }
            }
          }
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
        if (metal4) {
          struct metal4_range_entry rd = metal4_resource_range((id<MTLResource>)body->src);
          struct metal4_range_entry wr = metal4_resource_range((id<MTLResource>)body->dst);
          metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageAccelerationStructure, &rd, 1, &wr, 1, false, true);
        }
        [encoder copyAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                   toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandCopyAndCompact: {
        const struct wmtcmd_accelerationstructure_copy *body = (const void *)next;
        use_allocation(metal4, body->dst);
        use_allocation(metal4, body->src);
        if (metal4) {
          struct metal4_range_entry rd = metal4_resource_range((id<MTLResource>)body->src);
          struct metal4_range_entry wr = metal4_resource_range((id<MTLResource>)body->dst);
          metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageAccelerationStructure, &rd, 1, &wr, 1, false, true);
        }
        [encoder copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                             toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandWriteCompactedSize: {
        const struct wmtcmd_accelerationstructure_write_compacted_size *body = (const void *)next;
        id<MTLAccelerationStructure> structure = (id<MTLAccelerationStructure>)body->structure;
        use_allocation(metal4, body->structure);
        if (metal4) {
          struct metal4_range_entry rd = metal4_resource_range((id<MTLResource>)body->structure);
          struct metal4_range_entry wr = metal4_blit_buffer_range((id<MTLBuffer>)body->buffer, body->offset, sizeof(uint64_t));
          metal4_hazard_sync(encoder4, &metal4->hazards, MTLStageAccelerationStructure, &rd, 1, &wr, 1, false, false);
          [encoder4 writeCompactedAccelerationStructureSize:structure
                                                   toBuffer:metal4_range(metal4->owner, body->buffer, body->offset)];
        } else {
          [encoder writeCompactedAccelerationStructureSize:structure
                                                  toBuffer:(id<MTLBuffer>)body->buffer
                                                    offset:body->offset
                                              sizeDataType:MTLDataTypeULong];
        }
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
  }
}

void
unix_MTLRenderCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  read_render_commands((id<MTLRenderCommandEncoder>)encoder, nil, head);
}

void
unix_MTLComputeCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  read_compute_commands((id<MTLComputeCommandEncoder>)encoder, nil, head);
}

void
unix_MTLBlitCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  read_blit_commands((id<MTLBlitCommandEncoder>)encoder, nil, head);
}

void
unix_MTLAccelerationStructureCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  read_acceleration_commands((id<MTLAccelerationStructureCommandEncoder>)encoder, nil, head);
}

void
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

bool
unix_MTLCommandBuffer_encodeRenderPass(
    obj_handle_t buffer, const struct WMTRenderPassInfo *render, struct WMTSampleBufferAttachmentInfo *samples,
    const struct wmtcmd_render_nop *commands, obj_handle_t update
) {
  obj_handle_t encoder = renderCommandEncoder(buffer, render, samples);
  if (!encoder)
    return false;
  unix_MTLRenderCommandEncoder_encodeCommands(encoder, (const struct wmtcmd_base *)commands);
  if (update)
    [(id<MTLRenderCommandEncoder>)encoder updateFence:(id<MTLFence>)update afterStages:MTLRenderStageFragment];
  [(id<MTLRenderCommandEncoder>)encoder endEncoding];
  return true;
}

bool
unix_MTL4CommandBuffer_encodeRenderPass(
    obj_handle_t buffer, const struct WMTRenderPassInfo *render, struct WMTSampleBufferAttachmentInfo *samples,
    const struct wmtcmd_render_nop *commands, obj_handle_t update
) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Encoder *state = (MullionMetal4Encoder *)unix_MTL4CommandBuffer_encoder(
        buffer, WMTMetal4Render, render, samples
    );
    if (!state || !state->encoder)
      return false;
    read_render_commands((id<MTLRenderCommandEncoder>)state->encoder, state, (const struct wmtcmd_base *)commands);
    // the recorded list can be executing on another queue. leave its tail where it is.
    if (update && !state->owner->feedback.error)
      [(id<MTL4RenderCommandEncoder>)state->encoder updateFence:(id<MTLFence>)update
                                             afterEncoderStages:MTLStageFragment];
    bool encoded = !state->owner->feedback.error;
    unix_MTL4CommandEncoder_endEncoding((obj_handle_t)state, false);
    return encoded;
  }
  return false;
}

void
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
  if (!encoder)
    return;
  for (uint32_t i = 0; i < pass->count; ++i) {
    if (copy)
      unix_MTLBlitCommandEncoder_encodeCommands((obj_handle_t)encoder, heads[i].ptr);
    else
      unix_MTLComputeCommandEncoder_encodeCommands((obj_handle_t)encoder, heads[i].ptr);
  }
  [encoder endEncoding];
}

void
unix_MTL4CommandBuffer_encodeComputePass(
    obj_handle_t buffer, struct WMTSampleBufferAttachmentInfo *samples, const struct WMTConstMemoryPointer *heads,
    const uint32_t *kinds, uint32_t count, bool segment
) {
  obj_handle_t encoder = unix_MTL4CommandBuffer_encoder(buffer, WMTMetal4Compute, NULL, samples);
  if (!encoder)
    return;
  for (uint32_t i = 0; i < count; i++)
    unix_MTL4CommandEncoder_encodeCommands(encoder, kinds[i], heads[i].ptr);
  unix_MTL4CommandEncoder_endEncoding(encoder, segment);
}
