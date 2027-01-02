#include <assert.h>
#include <stdlib.h>
#include <string.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "objc/objc-runtime.h"
#include "bridge_internal.h"
#include "airconv_bvh.h"
#include "metal3_internal.h"

void
unix_MTLCommandEncoder_setLabel(obj_handle_t encoder, obj_handle_t label) {
  if (@available(macOS 26.0, *)) {
    [(id<MTLCommandEncoder>)encoder setLabel:(NSString *)label];
  } else {
    wmt3_encoder_set_label(encoder, label);
  }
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
    positions[i] =
        MTLSamplePositionMake(0.5f + info->sample_positions[i].x / 16.0f, 0.5f + info->sample_positions[i].y / 16.0f);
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
static bool
SamplesVertexStage(const struct WMTSampleBufferAttachmentInfo *sample) {
  return sample->start_of_encoder_sample_index != MTLCounterDontSample &&
         sample->end_of_encoder_sample_index - sample->start_of_encoder_sample_index + 1 == WMTRenderTimestampSamples;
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

// MTL4ArgumentTableDescriptor.maxBufferBindCount
enum { Metal4BufferSlots = 31 };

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
metal4_ptr_set_release_objects(struct metal4_ptr_set *set) {
  if (set->count) {
    for (size_t i = 0; i < set->capacity; i++) {
      id obj = (id)set->entries[i];
      if (metal4_ptr_valid(obj))
        [obj release];
    }
  }
}

static void
metal4_ptr_set_destroy(struct metal4_ptr_set *set) {
  free(set->entries);
  *set = (struct metal4_ptr_set){0};
}

static void
metal4_ptr_set_destroy_release(struct metal4_ptr_set *set) {
  metal4_ptr_set_release_objects(set);
  metal4_ptr_set_destroy(set);
}

@class MullionMetal4Parts, MullionMetal4Memory, MullionMetal4QueueState, MullionMetal4Encoder;
API_AVAILABLE_BEGIN(macos(26.0))
@interface MullionMetal4Buffer : NSObject {
@public
  MullionMetal4Parts *reusable;
  id<MTLDevice> device;
  id<MTL4CommandQueue> queue;
  MullionMetal4QueueState *queue_state; // borrowed from the retained queue
  MTL4CommitOptions *options;
  id<MTL4CommandBuffer> buffer;
  MullionMetal4Memory *memory;
  id<MTLSharedEvent> event;
  id<MTLFence> fence;
  // these resources aren't covered by the device set. each entry owns one retain across buffer reuse.
  id<MTLResidencySet> residency;
  bool reusable_buffer;
  struct metal4_ptr_set allocations, carried;
  // scratch and shared surfaces must leave after completion. allocations owns these references.
  struct metal4_ptr_set transient;
  id<MTLAllocation> *pending_adds;
  size_t pending_add_count, pending_add_capacity;
  id<MTLResidencySet> tiles;
  MullionMetal4Encoder *pass;
  MTL4RenderPassDescriptor *render_desc;
  struct WMTRenderAttachments attachments;
  id<MTLBuffer> bytes;
  uint64_t bytes_used;
  uint64_t value;
  struct WMTMetal4BindingLayout bindings;
  unsigned vertex_table;
  struct WMTMetal4Feedback feedback;
  bool finished;
  dispatch_group_t feedback_ready;
  id<MTLDrawable> drawable;
  NSUInteger drawables; // how many its layer has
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
  unsigned textures_set[Metal4BindingStageCount];
  uint32_t buffers_mask[Metal4BindingStageCount];
}
- (void)closeCompute;
- (void)recycleParts;
- (void)recycleMemory;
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
  MTLStages active_stage;
  bool reads_overflowed;
  bool has_accel_writes;
  bool has_tlas_reads;
  bool has_heap_access;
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

@interface MullionMetal4Encoder : NSObject {
@public
  MullionMetal4Buffer *owner;
  id<MTL4CommandEncoder> encoder;
  bool tables_set[Metal4BindingStageCount];
  MTLSize threadgroup;
  struct metal4_hazard_tracker hazards;
  struct WMTSampleBufferAttachmentInfo samples;
  enum : uint8_t { Metal4Compute, Metal4Render, Metal4Drawn } render;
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
  [super dealloc];
}
@end

// what a command buffer the GPU is done with leaves for the queue's next ones: its residency set with what it
// used still in it (`carried`), and its argument tables, with nothing bound: a new set took two microseconds
// and each new table one, where they were measured, of every command buffer of a frame of many submissions
@interface MullionMetal4Parts : NSObject {
@public
  MullionMetal4Parts *next;
  id<MTL4CommandBuffer> buffer;
  id<MTLResidencySet> residency;
  struct metal4_ptr_set transient, carried, spare;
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

// what command buffers are recorded into. the kernel makes this memory as draws need it, and a reset keeps it. so a
// frame's buffers record into one allocator in turn, which grows to a frame's size once: with one for each buffer, the
// small one of a present grew under a later frame's draws
@interface MullionMetal4Memory : NSObject {
@public
  id<MTL4CommandAllocator> allocator;
  unsigned begun, done; // the buffers recorded into it since its reset, and those of them the GPU is done with
  uint64_t idle_since;  // the queue's turn
}
@end

@implementation MullionMetal4Memory
- (void)dealloc {
  [allocator release];
  [super dealloc];
}
@end

// the queue owns both lists and the feedback counts. a part in reserve has a full frame to find another user.
static char metal4_queue_key;
@interface MullionMetal4QueueState : NSObject {
@public
  MullionMetal4Parts *active, *reserve;
  bool reuse_buffers;
  MullionMetal4Memory *recording;              // the next buffer records on into it. borrowed from the buffers it has
  NSMutableArray<MullionMetal4Memory *> *idle; // the longest idle first
  uint64_t turns;                              // drawables done, and calls to agePools
  id<MTLResidencySet> layer;                   // of the last layer presented to
  struct WMTMetal4QueueFeedback feedback;
}
@end

static void
metal4_release_parts(MullionMetal4Parts *part) {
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
// gives up what was idle for more than `kept` turns. the caller releases it, outside the queue's lock
- (NSArray *)advanceMemory:(NSUInteger)kept {
  turns++;
  NSUInteger count = 0;
  while (count < idle.count && turns - idle[count]->idle_since > kept)
    count++;
  if (!count)
    return nil;
  const NSRange old = NSMakeRange(0, count);
  @autoreleasepool {
    NSArray *expired = [[idle subarrayWithRange:old] retain];
    [idle removeObjectsInRange:old];
    return expired;
  }
}
- (void)dealloc {
  metal4_release_parts(active);
  metal4_release_parts(reserve);
  [idle release];
  [layer release];
  [super dealloc];
}
@end

static bool
metal4_remove_allocations(MullionMetal4Buffer *state, const struct metal4_ptr_set *resources) {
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

// a buffer without bindings uploads or clears what other queues then wait for
static bool
preparesResources(MullionMetal4Buffer *state) {
  return !state->bindings.buffers;
}

// a debug group belongs to the command buffer, outside its encoders
API_AVAILABLE_END

void
unix_MTLCommandBuffer_pushDebugGroup(obj_handle_t cmdbuf, obj_handle_t name) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)cmdbuf;
    [state closeCompute];
    [state->buffer pushDebugGroup:(NSString *)name];
  } else {
    wmt3_command_buffer_push_debug_group(cmdbuf, name);
  }
}

void
unix_MTLCommandBuffer_popDebugGroup(obj_handle_t cmdbuf) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)cmdbuf;
    [state closeCompute];
    [state->buffer popDebugGroup];
  } else {
    wmt3_command_buffer_pop_debug_group(cmdbuf);
  }
}

API_AVAILABLE_BEGIN(macos(26.0))
@implementation MullionMetal4Buffer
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
    uint32_t mask = buffers_mask[stage];
    while (mask) {
      unsigned i = (unsigned)__builtin_ctz(mask);
      mask &= mask - 1;
      [table setAddress:0 atIndex:i];
    }
    for (unsigned i = 0; i < textures_set[stage]; i++)
      [table setTexture:(MTLResourceID){0} atIndex:i];
    buffers_mask[stage] = 0;
    textures_set[stage] = 0;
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
    // a later submission can enumerate heap handles from a previous use of this command buffer.
    if (reusable_buffer)
      idle->buffer = buffer;
    else
      [buffer release];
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
    [self recycleMemory];
  }
}
- (void)recycleMemory {
  bool empty;
  @synchronized(queue) {
    // it takes no buffer after the GPU is done with one of its own, or a queue that is never idle would never reset it
    if (queue_state->recording == memory)
      queue_state->recording = nil;
    empty = ++memory->done == memory->begun;
  }
  if (empty) {
    [memory->allocator reset];
    memory->begun = memory->done = 0;
  }
  NSArray *expired = nil;
  @synchronized(queue) {
    // all the frames in flight can end before the next one begins
    if (drawable)
      expired = [queue_state advanceMemory:drawables];
    if (empty) {
      memory->idle_since = queue_state->turns;
      [queue_state->idle addObject:memory];
    }
  }
  [expired release];
  [memory release];
  memory = nil;
}
- (void)dealloc {
  dispatch_release(feedback_ready);
  [self closeCompute];
  // a buffer that prepares resources comes once in a while, and must not keep them for the next
  if (finished && !feedback.error && residency)
    preparesResources(self) ? [self recycleMemory] : [self recycleParts];
  // the GPU may still read what a failed buffer recorded: its memory is never reset, and goes with its last buffer
  if (memory) {
    @synchronized(queue) {
      if (queue_state->recording == memory)
        queue_state->recording = nil;
    }
    [memory release];
  }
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

enum Metal4AllocationKind { Metal4Allocation, Metal4Texture, Metal4Resource, Metal4Transient };

static bool
metal4_resident(
    MullionMetal4Buffer *state, id<MTLAllocation> resource, enum Metal4AllocationKind kind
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
      if ((kind == Metal4Texture || (kind == Metal4Resource && [resource respondsToSelector:@selector(iosurface)])) &&
          [(id<MTLTexture>)resource iosurface])
        kind = Metal4Transient;
    }
  }
  if (kind == Metal4Transient) {
    if (!metal4_ptr_set_insert(&state->transient, resource)) {
      [state fail:nil];
      return false;
    }
  }
  return true;
}

static MTLGPUAddress
metal4_address(MullionMetal4Buffer *state, obj_handle_t buffer) {
  if (!metal4_resident(state, (id<MTLBuffer>)buffer, Metal4Allocation))
    return 0;
  return [(id<MTLBuffer>)buffer gpuAddress];
}

static MTL4BufferRange
metal4_range(MullionMetal4Buffer *state, obj_handle_t buffer, uint64_t offset) {
  if (!buffer)
    return MTL4BufferRangeMake(0, 0);
  // size queries have no command buffer or residency set
  id<MTLBuffer> data = (id<MTLBuffer>)buffer;
  MTLGPUAddress address = state ? metal4_address(state, buffer) : [data gpuAddress];
  return MTL4BufferRangeMake(address + offset, [data length] - offset);
}

static id<MTL4ArgumentTable>
metal4_table(MullionMetal4Encoder *state, unsigned stage) {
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

// setResource and setAddress both write a buffer slot
static id<MTL4ArgumentTable>
metal4_buffer_slot(MullionMetal4Encoder *state, unsigned stage, unsigned index) {
  assert(index < state->owner->bindings.buffers);
  state->owner->buffers_mask[stage] |= 1u << index;
  return metal4_table(state, stage);
}

static void
metal4_bind_address(MullionMetal4Encoder *state, unsigned stage, MTLGPUAddress address, unsigned index) {
  [metal4_buffer_slot(state, stage, index) setAddress:address atIndex:index];
}

static void
metal4_buffer(MullionMetal4Encoder *state, unsigned stage, obj_handle_t buffer, uint64_t offset, unsigned index) {
  MTLGPUAddress base = buffer ? metal4_address(state->owner, buffer) : 0;
  metal4_bind_address(state, stage, base ? base + offset : 0, index);
}

static void
metal4_bytes(MullionMetal4Encoder *state, unsigned stage, const void *bytes, uint64_t length, unsigned index) {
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
    bool resident = metal4_resident(owner, buffer, Metal4Allocation);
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
metal4_texture(MullionMetal4Encoder *state, unsigned stage, obj_handle_t texture, unsigned index) {
  metal4_resident(state->owner, (id<MTLTexture>)texture, Metal4Texture);
  [metal4_table(state, stage) setTexture:[(id<MTLTexture>)texture gpuResourceID] atIndex:index];
  state->owner->textures_set[stage] = MAX(state->owner->textures_set[stage], index + 1);
}

static obj_handle_t
metal4_new(
    obj_handle_t queue, obj_handle_t fence, obj_handle_t event, uint64_t value, struct WMTMetal4BindingLayout bindings,
    dispatch_group_t group
) {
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
      owner->idle = [[NSMutableArray alloc] init];
      // shader validation can throw in commit when reusing a command buffer.
      const char *validation = getenv("MTL_SHADER_VALIDATION");
      owner->reuse_buffers = !validation || !*validation || !strcmp(validation, "0");
      // feedback is polled on threads without an autorelease pool. an atomic association autoreleases each read.
      objc_setAssociatedObject(state->queue, &metal4_queue_key, owner, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
      [owner release];
    }
    state->queue_state = owner;
    state->reusable_buffer = owner->reuse_buffers;
    // the older ones first, or a frame that needs fewer frees what the next one makes again
    MullionMetal4Parts **head = owner->reserve ? &owner->reserve : &owner->active;
    if ((parts = *head)) {
      *head = parts->next;
      parts->next = nil;
    }
    if (owner->recording) {
      state->memory = [owner->recording retain];
      owner->recording = nil;
    } else if (owner->idle.count) {
      state->memory = [owner->idle[0] retain];
      [owner->idle removeObjectAtIndex:0];
    } else {
      state->memory = [[MullionMetal4Memory alloc] init];
    }
    state->memory->begun++;
  }
  // tables made for other counts go with their set
  if (parts) {
    state->buffer = parts->buffer;
    parts->buffer = nil;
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
  if (!state->memory->allocator)
    state->memory->allocator = [state->device newCommandAllocator];
  if (!state->buffer)
    state->buffer = [state->device newCommandBuffer];
  if (!state->residency)
    state->residency =
        [state->device newResidencySetWithDescriptor:[[[MTLResidencySetDescriptor alloc] init] autorelease] error:nil];
  // queue operations can precede this buffer. reserve its completion feedback before accepting them.
  state->options = [[MTL4CommitOptions alloc] init];
  if (!state->buffer || !state->memory->allocator || !state->residency || !state->options) {
    [state fail:nil];
    return (obj_handle_t)state;
  }
  id<MTLLogState> log = shader_log_state(state->device);
  if (log) {
    MTL4CommandBufferOptions *logged = [[[MTL4CommandBufferOptions alloc] init] autorelease];
    logged.logState = log;
    [state->buffer beginCommandBufferWithAllocator:state->memory->allocator options:logged];
  } else {
    [state->buffer beginCommandBufferWithAllocator:state->memory->allocator];
  }
  [state->buffer useResidencySet:state->residency];
  return (obj_handle_t)state;
}
API_AVAILABLE_END

obj_handle_t
unix_MTL4CommandBuffer_new(
    obj_handle_t queue, obj_handle_t fence, obj_handle_t event, uint64_t value, struct WMTMetal4BindingLayout bindings
) {
  @autoreleasepool {
    if (@available(macOS 26.0, *)) {
      if (bindings.buffers > Metal4BufferSlots)
        return 0;
      return metal4_new(queue, fence, event, value, bindings, NULL);
    } else {
      return wmt3_buffer_new(queue, fence, event, value, bindings);
    }
  }
}

API_AVAILABLE_BEGIN(macos(26.0))
// a kernel that does nothing, made once per device
static id<MTLComputePipelineState>
empty_kernel(id<MTLDevice> device, NSError **error) {
  static char key;
  @synchronized(device) {
    id<MTLComputePipelineState> pipeline = objc_getAssociatedObject(device, &key);
    if (!pipeline) {
      id<MTLLibrary> library = wmt_new_library_with_source(device, @"[[kernel]] void empty() {}", error);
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
metal4_stamp_compute_end(MullionMetal4Encoder *state) {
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
  if (!metal4_resident(state->owner, pipeline, Metal4Allocation))
    return;
  [encoder setComputePipelineState:pipeline];
  [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  [encoder writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed
                                intoHeap:(id<MTL4CounterHeap>)state->samples.sample_buffer
                                 atIndex:state->samples.end_of_encoder_sample_index];
}

static void
metal4_begin_samples(MullionMetal4Encoder *state, const struct WMTSampleBufferAttachmentInfo *sample) {
  state->samples.sample_buffer = 0;
  if (!sample || !sample->sample_buffer)
    return;
  // the blits around a scaler sample only the beginning of one and the end of the other.
  if (sample->end_of_encoder_sample_index != MTLCounterDontSample)
    state->samples = *sample;
  uint64_t first = sample->start_of_encoder_sample_index;
  if (first == MTLCounterDontSample)
    return;
  id<MTL4CounterHeap> heap = (id<MTL4CounterHeap>)sample->sample_buffer;
  if (state->render) {
    bool vertex = SamplesVertexStage(sample);
    if (vertex)
      [(id<MTL4RenderCommandEncoder>)state->encoder
          writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                             afterStage:MTLRenderStageVertex
                               intoHeap:heap
                                atIndex:first];
    [(id<MTL4RenderCommandEncoder>)state->encoder
        writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                           afterStage:MTLRenderStageFragment
                             intoHeap:heap
                              atIndex:vertex ? first + 2 : first];
  } else {
    [(id<MTL4ComputeCommandEncoder>)state->encoder
        writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed
                             intoHeap:heap
                              atIndex:first];
  }
}
API_AVAILABLE_END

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
    if (kind == WMTMetal4Render || (owner->order_aliases && !inside) ||
        (samples && samples->sample_buffer && samples->start_of_encoder_sample_index != MTLCounterDontSample))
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
      metal4_begin_samples(state, samples);
      metal4_hazard_reset(&state->hazards);
      return (obj_handle_t)state;
    }
    // each parallel worker has its own command buffer. its passes borrow one wrapper until endEncoding.
    if (!state) {
      state = owner->pass = [[MullionMetal4Encoder alloc] init];
      if (!state) {
        [owner fail:nil];
        return 0;
      }
    } else {
      assert(!state->encoder);
      memset(state->tables_set, 0, sizeof(state->tables_set));
      state->threadgroup = (MTLSize){0};
      metal4_hazard_reset(&state->hazards);
      state->overlaps = false;
    }
    state->owner = owner;
    state->render = kind == WMTMetal4Render ? Metal4Render : Metal4Compute;
    if (state->render) {
      MTL4RenderPassDescriptor *descriptor;
      if ((render->tile_height && render->tile_width) || render->programmed_samples > 1) {
        descriptor = [[MTL4RenderPassDescriptor alloc] init];
        fill_render_pass(descriptor, render, (struct WMTRenderAttachments){0});
      } else {
        if (!owner->render_desc)
          owner->render_desc = [[MTL4RenderPassDescriptor alloc] init];
        descriptor = owner->render_desc;
        owner->attachments = fill_render_pass(descriptor, render, owner->attachments);
      }
      descriptor.visibilityResultType =
          render->visibility_accumulate ? MTLVisibilityResultTypeAccumulate : MTLVisibilityResultTypeReset;

      for (unsigned i = 0; i < sizeof(render->colors) / sizeof(render->colors[0]); i++) {
        metal4_resident(owner, (id<MTLTexture>)render->colors[i].texture, Metal4Texture);
        metal4_resident(owner, (id<MTLTexture>)render->colors[i].resolve_texture, Metal4Texture);
      }
      metal4_resident(owner, (id<MTLTexture>)render->depth.texture, Metal4Texture);
      metal4_resident(owner, (id<MTLTexture>)render->stencil.texture, Metal4Texture);
      metal4_resident(owner, (id<MTLBuffer>)render->visibility_buffer, Metal4Allocation);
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
      [owner
          fail:[NSError errorWithDomain:MTL4CommandQueueErrorDomain code:MTL4CommandQueueErrorOutOfMemory userInfo:nil]];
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
      [(id<MTL4CommandEncoder>)state->encoder
          barrierAfterQueueStages:MTLStageAll
                     beforeStages:MTLStageAll
                visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
    }
    metal4_begin_samples(state, samples);
    return (obj_handle_t)state;
  } else {
    return wmt3_buffer_encoder(buffer, kind, render, samples);
  }
}

void
unix_MTL4CommandBuffer_orderAliases(obj_handle_t buffer_handle, bool inside) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *buffer = (MullionMetal4Buffer *)buffer_handle;
    buffer->order_aliases = true;
    buffer->aliases_inside = inside;
  } else {
    wmt3_buffer_order_aliases(buffer_handle);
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
      // a command buffer clock can land in the next pass. a fragment clock waits for draws, but precedes a lone clear.
      bool stages = heap && SamplesVertexStage(&state->samples);
      if (stages || (heap && state->render == Metal4Drawn)) {
        id<MTL4RenderCommandEncoder> encoder = (id<MTL4RenderCommandEncoder>)state->encoder;
        if (stages)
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
      if (heap)
        [state->owner->buffer writeTimestampIntoHeap:heap atIndex:state->samples.end_of_encoder_sample_index];
    } else if (heap) {
      metal4_stamp_compute_end(state);
      [state->owner closeCompute];
    } else if (!segment)
      [state->owner closeCompute];
    state->samples.sample_buffer = 0;
  } else {
    wmt3_encoder_end(encoder_handle, segment);
  }
}

// a layer keeps its drawables' textures in a residency set of its own, which the queue takes once: in the buffer's set
// each frame's would cost a commit to add and another to remove. one thread at a time commits to a queue
API_AVAILABLE_BEGIN(macos(26.0))
static void
metal4_layer_residency(MullionMetal4Buffer *state) {
  id<CAMetalDrawable> drawable = (id<CAMetalDrawable>)state->drawable;
  state->drawables = [[drawable layer] maximumDrawableCount];
  id<MTLResidencySet> set = [[drawable layer] residencySet];
  if (!set)
    return;
  MullionMetal4QueueState *owner = state->queue_state;
  if (owner->layer != set) {
    if (owner->layer)
      [state->queue removeResidencySet:owner->layer];
    [state->queue addResidencySet:set];
    [owner->layer release];
    owner->layer = [set retain];
  }
  // the layer owns the drawable. leave other shared surfaces in the batch.
  id<MTLTexture> texture = [drawable texture];
  if (metal4_ptr_set_remove(&state->transient, texture)) {
    for (size_t i = state->pending_add_count; i; i--)
      if (state->pending_adds[i - 1] == texture) {
        state->pending_adds[i - 1] = state->pending_adds[--state->pending_add_count];
        break;
      }
    if (metal4_ptr_set_remove(&state->allocations, texture))
      [texture release];
  }
}

static bool
metal4_commit(obj_handle_t buffer, obj_handle_t heaps, bool present) {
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
  if (state->drawable)
    @autoreleasepool {
      metal4_layer_residency(state);
    }
  bool removed = metal4_remove_allocations(state, &state->carried);
  if (state->pending_add_count)
    [state->residency addAllocations:state->pending_adds count:state->pending_add_count];
  if (removed || state->pending_add_count)
    [state->residency commit];
  metal4_ptr_set_release_objects(&state->carried);
  metal4_ptr_set_clear(&state->carried);
  if (heaps) {
    id<MTLResidencySet> tiles = (id<MTLResidencySet>)heaps;
    state->reusable_buffer = false;
    state->tiles = [tiles retain];
    [state->buffer useResidencySet:tiles];
  }
  [state->buffer endCommandBuffer];
  if (!state->drawable)
    @synchronized(state->queue) {
      if (!state->queue_state->recording && !state->memory->done)
        state->queue_state->recording = state->memory;
    }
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
    // release this dependency without releasing later uploads or clears on the same event
    if (feedback.error && preparesResources(state)) {
      state->event.signaledValue = state->value;
      NSLog(@"[Mullion] resource initialization failed: %@", feedback.error);
    }
    dispatch_group_leave(state->feedback_ready);
  }];
  if (state->wait_event)
    [state->queue waitForEvent:state->wait_event value:state->wait_value];
  if (state->drawable)
    [state->queue waitForDrawable:state->drawable];
  [state->queue commit:&state->buffer count:1 options:options];
  if (present)
    [state->queue signalEvent:state->event value:state->value];
  if (state->drawable) {
    [state->queue signalDrawable:state->drawable];
    state->after > 0 ? [state->drawable presentAfterMinimumDuration:state->after] : [state->drawable present];
  }
  [options release];
  return true;
}
API_AVAILABLE_END

struct WMTMetal4Segment
unix_MTL4CommandBuffer_commitSegment(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    bool committed = metal4_commit(buffer, 0, false);
    @autoreleasepool {
      obj_handle_t next = metal4_new(
          (obj_handle_t)state->queue, (obj_handle_t)state->fence, (obj_handle_t)state->event, state->value,
          state->bindings, state->feedback_ready
      );
      return (struct WMTMetal4Segment){next, committed};
    }
  } else {
    return wmt3_buffer_commit_segment(buffer);
  }
}

void
unix_MTL4CommandBuffer_commit(obj_handle_t buffer, obj_handle_t tiles, bool present) {
  if (@available(macOS 26.0, *)) {
    metal4_commit(buffer, tiles, present);
  } else {
    wmt3_buffer_commit(buffer, tiles, present);
  }
}

void
unix_MTL4CommandBuffer_commitAndSignal(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    metal4_commit(buffer, 0, false);
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    [state->queue signalEvent:state->event value:state->value];
  } else {
    wmt3_buffer_commit_and_signal(buffer);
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
    return ret;
  } else {
    return wmt3_buffer_feedback(buffer);
  }
}

// copy and compute queues may never present. only completed buffers have put parts in these lists.
void
unix_MTL4CommandQueue_agePools(obj_handle_t queue_handle, bool drain) {
  if (@available(macOS 26.0, *)) {
    id queue = (id)queue_handle;
    MullionMetal4Parts *expired, *rest = nil;
    NSArray *memory;
    @synchronized(queue) {
      MullionMetal4QueueState *owner = objc_getAssociatedObject(queue, &metal4_queue_key);
      expired = [owner advance];
      if (drain)
        rest = [owner advance];
      memory = [owner advanceMemory:drain ? 0 : 1];
    }
    @autoreleasepool {
      metal4_release_parts(expired);
      metal4_release_parts(rest);
      [memory release];
    }
  } else {
    wmt3_queue_age_pools((WMT3Queue *)queue_handle, drain);
  }
}

struct WMTMetal4QueueFeedback
unix_MTL4CommandQueue_feedback(obj_handle_t queue) {
  struct WMTMetal4QueueFeedback ret = {0};
  if (@available(macOS 26.0, *)) {
    if (queue)
      @synchronized((id)queue) {
        MullionMetal4QueueState *owner = objc_getAssociatedObject((id)queue, &metal4_queue_key);
        if (owner)
          ret = owner->feedback;
      }
    return ret;
  } else {
    return wmt3_queue_feedback((WMT3Queue *)queue);
  }
}

void
unix_MTL4CommandBuffer_waitUntilCompleted(obj_handle_t buffer) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    dispatch_group_wait(state->feedback_ready, DISPATCH_TIME_FOREVER);
  } else {
    wmt3_buffer_wait_until_completed(buffer);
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
  } else {
    wmt3_buffer_wait_for_gpu(buffer);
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
  } else {
    return wmt3_counter_heap_new((id<MTLDevice>)device, count);
  }
}

uint64_t
unix_MTLDevice_queryTimestampFrequency(obj_handle_t device) {
  if (@available(macOS 26.0, *)) {
    return [(id<MTLDevice>)device queryTimestampFrequency];
  } else {
    return wmt3_timestamp_frequency((id<MTLDevice>)device);
  }
}

void
unix_MTL4CommandBuffer_waitForEvent(obj_handle_t buffer, obj_handle_t event, uint64_t value) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    [state->wait_event release];
    state->wait_event = [(id<MTLEvent>)event retain];
    state->wait_value = value;
  } else {
    wmt3_buffer_wait_for_event(buffer, event, value);
  }
}

void
unix_MTL4CommandBuffer_present(obj_handle_t buffer, obj_handle_t drawable, double after) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
    state->drawable = [(id<MTLDrawable>)drawable retain];
    state->after = after;
  } else {
    wmt3_buffer_present(buffer, drawable, after);
  }
}

API_AVAILABLE_BEGIN(macos(26.0))
/* what a scaler encodes its own passes into: the buffer's compute encoder ends first (updating the buffer's fence),
 * and the textures are made resident in the buffer's residency set */
id<MTL4CommandBuffer>
scaling_commands(obj_handle_t cmdbuf, const obj_handle_t *textures, unsigned count) {
  MullionMetal4Buffer *state = (MullionMetal4Buffer *)cmdbuf;
  [state closeCompute];
  state->reusable_buffer = false;
  for (unsigned i = 0; i < count; i++)
    metal4_resident(state, (id<MTLTexture>)textures[i], Metal4Texture);
  return state->buffer;
}

static MTL4AccelerationStructureDescriptor *
metal4_structure_descriptor(MullionMetal4Buffer *state, const struct WMTAccelerationStructureInfo *info) {
  if (info->instances) {
    MTL4InstanceAccelerationStructureDescriptor *desc =
        [[[MTL4InstanceAccelerationStructureDescriptor alloc] init] autorelease];
    desc.usage = (MTLAccelerationStructureUsage)info->usage;
    desc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
    desc.instanceDescriptorBuffer = metal4_range(state, info->instance_buffer, 0);
    desc.instanceDescriptorStride = sizeof(struct SM50_NATIVE_INSTANCE);
    desc.instanceCount = info->instance_count;
    return desc;
  }
  const struct WMTAccelerationStructureGeometry *geometries = info->geometries.ptr;
  const struct WMTAccelerationStructureTriangles *data = info->triangles.ptr;
  uint64_t gathered = data ? data->offset : 0;
  NSMutableArray *array = [NSMutableArray arrayWithCapacity:info->geometry_count];
  for (uint32_t i = 0; i < info->geometry_count; i++) {
    const struct WMTAccelerationStructureGeometry *g = &geometries[i];
    if (state && g->scratch)
      metal4_resident(state, (id<MTLBuffer>)g->buffer, Metal4Transient);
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
      if (g->transform_buffer)
        triangles.transformationMatrixLayout = MTLMatrixLayoutRowMajor;
      if (g->vertices != WMTAccelerationStructureVerticesNone) {
        triangles.primitiveDataElementSize = sizeof(SM50_TRIANGLE_VERTICES);
        triangles.primitiveDataStride = sizeof(SM50_TRIANGLE_VERTICES);
        if (g->vertices == WMTAccelerationStructureVerticesPacked) {
          triangles.primitiveDataBuffer = triangles.vertexBuffer;
        } else if (data) {
          triangles.primitiveDataBuffer = metal4_range(state, data->buffer, gathered);
          gathered += g->count * sizeof(SM50_TRIANGLE_VERTICES);
        }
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
API_AVAILABLE_END

void
unix_MTLDevice_accelerationStructureSizes(obj_handle_t device, struct WMTAccelerationStructureInfo *info) {
  if (@available(macOS 26.0, *)) {
    @autoreleasepool {
      MTLAccelerationStructureSizes sizes = [(id<MTLDevice>)device
          accelerationStructureSizesWithDescriptor:metal4_structure_descriptor(nil, info)];
      info->size = sizes.accelerationStructureSize;
      info->build_scratch_size = sizes.buildScratchBufferSize;
      info->refit_scratch_size = sizes.refitScratchBufferSize;
    }
  } else {
    info->size = info->build_scratch_size = info->refit_scratch_size = 0;
  }
}

API_AVAILABLE_BEGIN(macos(26.0))
/* a command stream's reader. `state` is the Metal 4 encoder that holds the command buffer and its residency set */
#define WMT_READER static inline __attribute__((always_inline)) void

static inline __attribute__((always_inline)) bool
stream_goes_on(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  return next && !state->owner->feedback.error;
}

WMT_READER
use_allocation(MullionMetal4Encoder *state, obj_handle_t resource) {
  metal4_resident(state->owner, (id<MTLAllocation>)resource, Metal4Allocation);
}

// scratch must not outlast the command buffer
WMT_READER
use_scratch(MullionMetal4Encoder *state, obj_handle_t buffer) {
  metal4_resident(state->owner, (id<MTLBuffer>)buffer, Metal4Transient);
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
metal4_render_table(MullionMetal4Encoder *state, enum WMTRenderStages stage) {
  return stage == WMTRenderStageVertex   ? state->owner->vertex_table
         : stage == WMTRenderStageObject ? Metal4ObjectBinding
         : stage == WMTRenderStageMesh   ? Metal4MeshBinding
                                         : Metal4RasterBinding;
}

static inline void
set_render_buffer(
    MullionMetal4Encoder *state, enum WMTRenderStages stage, obj_handle_t buffer, uint64_t offset, unsigned index
) {
  metal4_buffer(state, metal4_render_table(state, stage), buffer, offset, index);
}

static inline void
set_render_address(MullionMetal4Encoder *state, enum WMTRenderStages stage, MTLGPUAddress address, unsigned index) {
  metal4_bind_address(state, metal4_render_table(state, stage), address, index);
}

static inline void
set_render_bytes(
    MullionMetal4Encoder *state, enum WMTRenderStages stage, const void *bytes, uint64_t length, unsigned index
) {
  metal4_bytes(state, metal4_render_table(state, stage), bytes, length, index);
}

static inline void
draw_mesh_indirect(MullionMetal4Encoder *state, MTLGPUAddress address, MTLSize object, MTLSize mesh) {
  [(id<MTL4RenderCommandEncoder>)state->encoder
      drawMeshThreadgroupsWithIndirectBuffer:address
                 threadsPerObjectThreadgroup:object
                   threadsPerMeshThreadgroup:mesh];
}

enum MeshOrigin { GeometryOrigin, PackedOrigin, TessellationOrigin, DispatchOrigin };

static inline MTLSize
tessellation_grid(uint32_t groups, uint32_t instances, uint32_t parts) {
  return parts > 1 ? MTLSizeMake(parts, groups, instances) : MTLSizeMake(groups, instances, parts);
}

/* bound each grid in the order Metal visits it. a partial last row or plane has its own origin. */
WMT_READER
draw_mesh_parts(
    MullionMetal4Encoder *state, MTLSize size, uint64_t max, MTLSize object, MTLSize mesh,
    enum WMTRenderStages stage, enum MeshOrigin kind, const uint32_t *raster_scale
) {
  if (!size.width || !size.height || !size.depth)
    return;
  id<MTL4RenderCommandEncoder> encoder = (id<MTL4RenderCommandEncoder>)state->encoder;
  if (kind == TessellationOrigin && !max) {
    [encoder drawMeshThreadgroups:size threadsPerObjectThreadgroup:object threadsPerMeshThreadgroup:mesh];
    return;
  }
  MTLSize step = size;
  if (max) {
    if (size.width > max)
      step = MTLSizeMake(max, 1, 1);
    else if (size.width * size.height > max)
      step = MTLSizeMake(size.width, max / size.width, 1);
    else if (size.width * size.height * size.depth > max)
      step.depth = max / (size.width * size.height);
  }
  uint32_t scale[SM50_RASTER_SCALE_WORDS];
  if (kind == DispatchOrigin) {
    // an amplification shader has an object grid. a mesh grid that fits also keeps its existing origin.
    if (step.width == size.width && step.height == size.height && step.depth == size.depth) {
      [encoder drawMeshThreadgroups:size threadsPerObjectThreadgroup:object threadsPerMeshThreadgroup:mesh];
      return;
    }
    memcpy(scale, raster_scale, sizeof(scale));
  }
  for (uint64_t z = 0; z < size.depth; z += step.depth)
    for (uint64_t y = 0; y < size.height; y += step.height)
      for (uint64_t x = 0; x < size.width; x += step.width) {
        const uint32_t origin[3] = {x, kind == PackedOrigin ? SM50_PACKED_INSTANCE_ORIGIN : (uint32_t)y, z};
        if (kind == DispatchOrigin) {
          memcpy(scale + SM50_RASTER_SCALE_MESH_ORIGIN, origin, sizeof(origin));
          set_render_bytes(state, stage, scale, sizeof(scale), SM50_BINDING_INDEX_RASTER_SCALE);
        } else {
          set_render_bytes(state, stage, origin, (kind == TessellationOrigin ? 3 : 2) * sizeof(uint32_t), SM50_BINDING_INDEX_DRAW_ORIGIN);
        }
        MTLSize grid = MTLSizeMake(MIN(step.width, size.width - x), MIN(step.height, size.height - y), MIN(step.depth, size.depth - z));
        [encoder drawMeshThreadgroups:grid threadsPerObjectThreadgroup:object threadsPerMeshThreadgroup:mesh];
      }
  if (kind == DispatchOrigin)
    set_render_bytes(state, stage, raster_scale, sizeof(scale), SM50_BINDING_INDEX_RASTER_SCALE);
}

/* a geometry draw's `warps` x `instances` object threadgroups, in Metal draws of at most `max` of them (0: one draw),
 * each told its first object threadgroup and instance (SM50_BINDING_INDEX_DRAW_ORIGIN); or mesh threadgroups of a mesh
 * function alone (WMTRenderCommandMullionMeshDraw), told theirs in the mesh stage */
static inline void
draw_geometry_parts(
    MullionMetal4Encoder *state, uint32_t warps, uint32_t instances, uint32_t threads, uint32_t max,
    enum WMTRenderStages stage, uint32_t mesh_threads, bool pack_instances
) {
  const bool mesh_only = stage == WMTRenderStageMesh;
  const MTLSize object = MTLSizeMake(mesh_only ? 1 : threads, 1, 1),
                mesh = MTLSizeMake(mesh_only ? threads : MAX(mesh_threads, 1), 1, 1);
  draw_mesh_parts(
      state, MTLSizeMake(warps, instances, 1), max, object, mesh, stage, pack_instances ? PackedOrigin : GeometryOrigin, NULL
  );
}

/* an indirect geometry draw's `parts` Metal draws, whose grids and origins the GS dispatch marshal wrote in `args`:
 * grids from `grids` on, 12 bytes apart, origins (SM50_BINDING_INDEX_DRAW_ORIGIN) from `origins` on, 8 bytes apart */
static inline void
draw_geometry_indirect_parts(
    MullionMetal4Encoder *state, obj_handle_t args, uint64_t grids, uint64_t origins, uint32_t parts, uint32_t threads,
    uint32_t mesh_threads
) {
  MTLGPUAddress address = metal4_address(state->owner, args);
  for (uint32_t i = 0; i < parts; i++) {
    set_render_address(state, WMTRenderStageObject, address + origins + 8 * i, SM50_BINDING_INDEX_DRAW_ORIGIN);
    draw_mesh_indirect(
        state, address + grids + 12 * i, MTLSizeMake(threads, 1, 1), MTLSizeMake(MAX(mesh_threads, 1), 1, 1)
    );
  }
}

static inline bool
render_command_needs_pipeline(enum WMTRenderCommandType type) {
  return (type >= WMTRenderCommandDraw && type <= WMTRenderCommandDrawMeshThreadgroupsIndirect) ||
         (type >= WMTRenderCommandMullionGeometryDraw && type <= WMTRenderCommandMullionGeometryDrawIndexedIndirect) ||
         type == WMTRenderCommandMullionMeshDraw ||
         (type >= WMTRenderCommandMullionTessellationMeshDraw && type <= WMTRenderCommandExecuteCommandsInBuffer) ||
         type == WMTRenderCommandExecuteCommandsInBufferIndirect || type == WMTRenderCommandMullionTessellationResolved ||
         type == WMTRenderCommandMullionMeshResolved;
}

static void
read_render_commands(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  id<MTL4RenderCommandEncoder> encoder = (id<MTL4RenderCommandEncoder>)state->encoder;
  // a pipeline that could not be built is set as none: the draws after it are left out until another is set
  enum Pipeline { Ready, Missing, FirstDraw };
  enum Pipeline available = state->samples.sample_buffer && state->render == Metal4Render ? FirstDraw : Ready;
  enum Pipeline pipeline = available;
  obj_handle_t last_ib = 0;
  MTLGPUAddress last_ib_addr = 0;
  NSUInteger last_ib_len = 0;
  bool has_rs = false;
  struct wmtcmd_render_setrasterizerstate last_rs = {0};
  for (; stream_goes_on(state, next); next = next->next.ptr) {
    enum WMTRenderCommandType type = next->type;
    if (pipeline != Ready && (render_command_needs_pipeline(type) || type == WMTRenderCommandDrawWithAddresses)) {
      if (pipeline == Missing) {
        if (type != WMTRenderCommandDrawWithAddresses)
          continue;
      } else if (type != WMTRenderCommandDispatchThreadsPerTile) {
        state->render = Metal4Drawn;
        pipeline = available = Ready;
      }
    }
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
      metal4_resident(state->owner, (id<MTLResource>)body->resource, Metal4Resource);
      break;
    }
    case WMTRenderCommandSetFragmentScratch:
      use_scratch(state, ((const struct wmtcmd_render_setbuffer *)next)->buffer);
      __attribute__((fallthrough));
    case WMTRenderCommandSetFragmentBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      set_render_buffer(state, WMTRenderStageFragment, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetVertexBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      set_render_buffer(state, WMTRenderStageVertex, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetMeshBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      set_render_buffer(state, WMTRenderStageMesh, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandSetObjectBuffer: {
      const struct wmtcmd_render_setbuffer *body = (const void *)next;
      set_render_buffer(state, WMTRenderStageObject, body->buffer, body->offset, body->index);
      break;
    }
    case WMTRenderCommandDrawWithAddresses:
    case WMTRenderCommandSetAddresses: {
      const struct wmtcmd_render_setaddresses *moves = (const void *)next;
      for (unsigned i = 0; i < moves->count; i++)
        set_render_address(state, moves->slots[i].stage, moves->addresses[i], moves->slots[i].index);
      // a missing pipeline suppresses the draw alone. later draws still inherit the addresses.
      if (type == WMTRenderCommandDrawWithAddresses && pipeline == Ready) {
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
      set_render_bytes(state, WMTRenderStageFragment, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetVertexBytes: {
      const struct wmtcmd_render_setbytes *body = (const void *)next;
      set_render_bytes(state, WMTRenderStageVertex, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetMeshBytes: {
      const struct wmtcmd_render_setbytes *body = (const void *)next;
      set_render_bytes(state, WMTRenderStageMesh, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTRenderCommandSetFragmentTexture: {
      const struct wmtcmd_render_settexture *body = (const void *)next;
      metal4_texture(state, Metal4RasterBinding, body->texture, body->index);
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
    case WMTRenderCommandSetLocalPSO:
      use_allocation(state, ((const struct wmtcmd_render_setpso *)next)->pso);
      __attribute__((fallthrough));
    case WMTRenderCommandSetPSO: {
      const struct wmtcmd_render_setpso *body = (const void *)next;
      obj_handle_t selected = WMTReadPipeline(&body->pso);
      pipeline = selected ? available : Missing;
      if (selected)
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
    case WMTRenderCommandDrawIndexed: {
      const struct wmtcmd_render_draw_indexed *body = (const void *)next;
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
      const struct wmtcmd_render_draw_indirect *body = (const void *)next;
      [encoder drawPrimitives:(MTLPrimitiveType)body->primitive_type
               indirectBuffer:body->indirect_args_address];
      break;
    }
    case WMTRenderCommandDrawIndexedIndirect: {
      const struct wmtcmd_render_draw_indexed_indirect *body = (const void *)next;
      [encoder
          drawIndexedPrimitives:(MTLPrimitiveType)body->primitive_type
                      indexType:(MTLIndexType)body->index_type
                    indexBuffer:metal4_address(state->owner, body->index_buffer) + body->index_buffer_offset
              indexBufferLength:body->index_buffer
                                    ? [(id<MTLBuffer>)body->index_buffer length] - body->index_buffer_offset
                                    : body->index_buffer_length
                 indirectBuffer:body->indirect_args_address];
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
          state, body->indirect_args_address, metal_size(body->object_threadgroup_size),
          metal_size(body->mesh_threadgroup_size)
      );
      break;
    }
    case WMTRenderCommandMemoryBarrier: {
      const struct wmtcmd_render_memory_barrier *body = (const void *)next;
      [encoder barrierAfterEncoderStages:(MTLStages)body->stages_after
                     beforeEncoderStages:(MTLStages)body->stages_before
                       visibilityOptions:MTL4VisibilityOptionDevice];
      break;
    }
    case WMTRenderCommandMullionGeometryDraw:
    case WMTRenderCommandMullionMeshDraw: {
      const struct wmtcmd_render_mullion_geometry_draw *body = (const void *)next;
      const bool mesh_only = type == WMTRenderCommandMullionMeshDraw;
      const enum WMTRenderStages stage = mesh_only ? WMTRenderStageMesh : WMTRenderStageObject;
      set_render_address(state, stage, body->draw_arguments_address, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      draw_geometry_parts(
          state, body->warp_count, body->instance_count, body->vertex_per_warp, body->max_object_threadgroups, stage,
          body->mesh_threads, !mesh_only && body->pack_instances
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexed: {
      const struct wmtcmd_render_mullion_geometry_draw_indexed *body = (const void *)next;
      set_render_buffer(
          state, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset, SM50_BINDING_INDEX_INDEX_BUFFER
      );
      set_render_address(state, WMTRenderStageObject, body->draw_arguments_address, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      draw_geometry_parts(
          state, body->warp_count, body->instance_count, body->vertex_per_warp, body->max_object_threadgroups,
          WMTRenderStageObject, body->mesh_threads, body->pack_instances
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndirect: {
      const struct wmtcmd_render_mullion_geometry_draw_indirect *body = (const void *)next;
      set_render_address(state, WMTRenderStageObject, body->indirect_args_address, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS);
      draw_geometry_indirect_parts(
          state, body->dispatch_args_buffer, body->dispatch_args_offset, body->origins_offset, body->parts,
          body->vertex_per_warp, body->mesh_threads
      );
      break;
    }
    case WMTRenderCommandMullionGeometryDrawIndexedIndirect: {
      const struct wmtcmd_render_mullion_geometry_draw_indexed_indirect *body = (const void *)next;
      set_render_buffer(
          state, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset, SM50_BINDING_INDEX_INDEX_BUFFER
      );
      set_render_address(state, WMTRenderStageObject, body->indirect_args_address, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS);
      draw_geometry_indirect_parts(
          state, body->dispatch_args_buffer, body->dispatch_args_offset, body->origins_offset, body->parts,
          body->vertex_per_warp, body->mesh_threads
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDraw: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw *body = (const void *)next;
      set_render_address(state, WMTRenderStageObject, body->draw_arguments_address, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      draw_mesh_parts(
          state, tessellation_grid(body->patch_per_mesh_instance, body->instance_count, body->parts),
          body->max_object_threadgroups,
          MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1), MTLSizeMake(32, 1, 1),
          WMTRenderStageObject, TessellationOrigin, NULL
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexed: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed *body = (const void *)next;
      set_render_buffer(
          state, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset, SM50_BINDING_INDEX_INDEX_BUFFER
      );
      set_render_address(state, WMTRenderStageObject, body->draw_arguments_address, SM50_BINDING_INDEX_DRAW_ARGUMENTS);
      draw_mesh_parts(
          state, tessellation_grid(body->patch_per_mesh_instance, body->instance_count, body->parts),
          body->max_object_threadgroups,
          MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1), MTLSizeMake(32, 1, 1),
          WMTRenderStageObject, TessellationOrigin, NULL
      );
      break;
    }
    case WMTRenderCommandMullionMeshResolved: {
      const struct wmtcmd_render_mullion_mesh_resolved *body = (const void *)next;
      const uint32_t *grid = body->grid.ptr;
      draw_mesh_parts(
          state, MTLSizeMake(grid[0], grid[1], grid[2]), body->max_mesh_threadgroups,
          metal_size(body->object_threadgroup_size), metal_size(body->mesh_threadgroup_size),
          WMTRenderStageMesh, DispatchOrigin, body->raster_scale.ptr
      );
      break;
    }
    case WMTRenderCommandMullionTessellationResolved: {
      const struct wmtcmd_render_mullion_tessellation_resolved *body = (const void *)next;
      const uint32_t *grid = body->grid.ptr;
      draw_mesh_parts(
          state, MTLSizeMake(grid[0], grid[1], grid[2]), body->max_object_threadgroups,
          MTLSizeMake(body->threads_per_patch, 32 / body->threads_per_patch, 1), MTLSizeMake(32, 1, 1),
          WMTRenderStageObject, TessellationOrigin, NULL
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndirect: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw_indirect *body = (const void *)next;
      set_render_address(state, WMTRenderStageObject, body->indirect_args_address, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS);
      draw_mesh_indirect(
          state, metal4_address(state->owner, body->dispatch_args_buffer) + body->dispatch_args_offset,
          MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1), MTLSizeMake(32, 1, 1)
      );
      break;
    }
    case WMTRenderCommandMullionTessellationMeshDrawIndexedIndirect: {
      const struct wmtcmd_render_mullion_tessellation_mesh_draw_indexed_indirect *body = (const void *)next;
      set_render_buffer(
          state, WMTRenderStageObject, body->index_buffer, body->index_buffer_offset, SM50_BINDING_INDEX_INDEX_BUFFER
      );
      set_render_address(state, WMTRenderStageObject, body->indirect_args_address, SM50_BINDING_INDEX_INDIRECT_ARGUMENTS);
      draw_mesh_indirect(
          state, metal4_address(state->owner, body->dispatch_args_buffer) + body->dispatch_args_offset,
          MTLSizeMake(body->threads_per_patch, body->patch_per_group, 1), MTLSizeMake(32, 1, 1)
      );
      break;
    }
    case WMTRenderCommandUpdateFence: {
      const struct wmtcmd_render_fence_op *body = (const void *)next;
      [encoder updateFence:(id<MTLFence>)body->fence afterEncoderStages:(MTLStages)body->stages];
      break;
    }
    case WMTRenderCommandWaitForFence: {
      const struct wmtcmd_render_fence_op *body = (const void *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:(MTLStages)body->stages];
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
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTRenderCommandExecuteCommandsInBufferIndirect: {
      const struct wmtcmd_render_executecommands_indirect *body = (const void *)next;
      [encoder
          executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                   indirectBuffer:metal4_address(state->owner, body->indirect_buffer) + body->indirect_buffer_offset];
      break;
    }
    }
  }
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

static inline MTL4VisibilityOptions
metal4_visibility(bool aliases) {
  return aliases ? MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias : MTL4VisibilityOptionDevice;
}

static inline void
metal4_dispatch(id<MTL4ComputeCommandEncoder> encoder, struct metal4_hazard_tracker *tracker) {
  if (tracker->active_stage && tracker->active_stage != MTLStageDispatch) {
    [encoder barrierAfterEncoderStages:tracker->active_stage
                   beforeEncoderStages:MTLStageDispatch
                     visibilityOptions:metal4_visibility(tracker->has_heap_access)];
    metal4_hazard_reset(tracker);
  }
  tracker->active_stage = MTLStageDispatch;
}

static void
metal4_hazard_sync(
    id<MTL4ComputeCommandEncoder> encoder, struct metal4_hazard_tracker *tracker, MTLStages stage,
    const struct metal4_range_entry *reads, uint32_t read_count,
    const struct metal4_range_entry *writes, uint32_t write_count,
    bool force_barrier, bool sets_accel_write
) {
  bool need_barrier = force_barrier || tracker->active_stage != stage ||
                      (tracker->reads_overflowed && write_count) || (tracker->has_tlas_reads && sets_accel_write);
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
  if (need_barrier && tracker->active_stage) {
    [encoder barrierAfterEncoderStages:tracker->active_stage
                   beforeEncoderStages:stage
                     visibilityOptions:metal4_visibility(tracker->has_heap_access || current_has_heap)];
    metal4_hazard_reset(tracker);
  }
  tracker->active_stage = stage;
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

static void
read_compute_commands(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  id<MTL4ComputeCommandEncoder> encoder = (id<MTL4ComputeCommandEncoder>)state->encoder;
  // the encoder runs blits and acceleration structure builds as well (Metal4CommandBuffer)
  const MTLStages all = MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure;
  MTLSize threadgroup_size = state->threadgroup;
  for (; stream_goes_on(state, next); next = next->next.ptr) {
    switch ((enum WMTComputeCommandType)next->type) {
    default:
      assert(!next->type && "unhandled compute command type");
      break;
    case WMTComputeCommandDispatch: {
      const struct wmtcmd_compute_dispatch *body = (const void *)next;
      // a grid with no groups runs nothing in Direct3D (D3D11.3 18.6.2), and Metal rejects it
      if (!body->size.width || !body->size.height || !body->size.depth)
        break;
      metal4_dispatch(encoder, &state->hazards);
      [encoder dispatchThreadgroups:metal_size(body->size) threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      const struct wmtcmd_compute_dispatch *body = (const void *)next;
      metal4_dispatch(encoder, &state->hazards);
      [encoder dispatchThreads:metal_size(body->size) threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      const struct wmtcmd_compute_dispatch_indirect *body = (const void *)next;
      metal4_dispatch(encoder, &state->hazards);
      [encoder dispatchThreadgroupsWithIndirectBuffer:body->indirect_args_address
                                threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandSetLabel: {
      const struct wmtcmd_compute_setlabel *body = (const void *)next;
      encoder.label = (NSString *)body->label;
      break;
    }
    case WMTComputeCommandSetLocalPSO:
      use_allocation(state, ((const struct wmtcmd_compute_setpso *)next)->pso);
      __attribute__((fallthrough));
    case WMTComputeCommandSetPSO: {
      const struct wmtcmd_compute_setpso *body = (const void *)next;
      obj_handle_t selected = WMTReadPipeline(&body->pso);
      [encoder setComputePipelineState:(id<MTLComputePipelineState>)selected];
      threadgroup_size = metal_size(body->threadgroup_size);
      state->threadgroup = threadgroup_size;
      break;
    }
    case WMTComputeCommandSetScratch:
      use_scratch(state, ((const struct wmtcmd_compute_setbuffer *)next)->buffer);
      __attribute__((fallthrough));
    case WMTComputeCommandSetBuffer: {
      const struct wmtcmd_compute_setbuffer *body = (const void *)next;
      metal4_buffer(state, Metal4ComputeBinding, body->buffer, body->offset, body->index);
      break;
    }
    case WMTComputeCommandSetAddress: {
      const struct wmtcmd_compute_setaddress *body = (const void *)next;
      metal4_bind_address(state, Metal4ComputeBinding, body->address, body->index);
      break;
    }
    case WMTComputeCommandUseResource: {
      const struct wmtcmd_compute_useresource *body = (const void *)next;
      metal4_resident(state->owner, (id<MTLResource>)body->resource, Metal4Resource);
      break;
    }
    case WMTComputeCommandSetBytes: {
      const struct wmtcmd_compute_setbytes *body = (const void *)next;
      metal4_bytes(state, Metal4ComputeBinding, body->bytes.ptr, body->length, body->index);
      break;
    }
    case WMTComputeCommandSetTexture: {
      const struct wmtcmd_compute_settexture *body = (const void *)next;
      metal4_texture(state, Metal4ComputeBinding, body->texture, body->index);
      break;
    }
    case WMTComputeCommandSetVisibleFunctionTable: {
      const struct wmtcmd_compute_setvisiblefunctiontable *body = (const void *)next;
      id<MTLVisibleFunctionTable> table = (id<MTLVisibleFunctionTable>)body->table;
      [metal4_buffer_slot(state, Metal4ComputeBinding, body->index)
          setResource:[table gpuResourceID] atBufferIndex:body->index];
      break;
    }
    case WMTComputeCommandUpdateFence: {
      const struct wmtcmd_compute_fence_op *body = (const void *)next;
      [encoder updateFence:(id<MTLFence>)body->fence afterEncoderStages:all];
      state->overlaps = true;
      break;
    }
    case WMTComputeCommandWaitForFence: {
      const struct wmtcmd_compute_fence_op *body = (const void *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:all];
      break;
    }
    case WMTComputeCommandMemoryBarrier: {
      const struct wmtcmd_compute_memory_barrier *body = (const void *)next;
      struct metal4_hazard_tracker *hazards = &state->hazards;
      [encoder barrierAfterEncoderStages:MTLStageDispatch | hazards->active_stage
                     beforeEncoderStages:hazards->active_stage ? all : MTLStageDispatch
                       visibilityOptions:metal4_visibility((body->scope & WMTBarrierScopeAliases) || hazards->has_heap_access)];
      metal4_hazard_reset(hazards);
      break;
    }
    case WMTComputeCommandExecuteCommandsInBuffer: {
      const struct wmtcmd_compute_executecommands *body = (const void *)next;
      metal4_dispatch(encoder, &state->hazards);
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBufferIndirect: {
      const struct wmtcmd_compute_executecommands_indirect *body = (const void *)next;
      metal4_dispatch(encoder, &state->hazards);
      [encoder
          executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                   indirectBuffer:metal4_address(state->owner, body->indirect_buffer) + body->indirect_buffer_offset];
      break;
    }
    }
  }
}

static void
read_blit_commands(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  id<MTL4ComputeCommandEncoder> encoder = (id<MTL4ComputeCommandEncoder>)state->encoder;
  for (; stream_goes_on(state, next); next = next->next.ptr) {
    switch ((enum WMTBlitCommandType)next->type) {
    default:
      assert(!next->type && "unhandled blit command type");
      break;
    case WMTBlitCommandCopyFromBufferToScratch:
      use_scratch(state, ((const struct wmtcmd_blit_copy_from_buffer_to_buffer *)next)->dst);
      __attribute__((fallthrough));
    case WMTBlitCommandCopyFromBufferToBuffer: {
      const struct wmtcmd_blit_copy_from_buffer_to_buffer *body = (const void *)next;
      use_allocation(state, body->dst);
      use_allocation(state, body->src);
      if (body->copy_length) {
        struct metal4_range_entry rd =
            metal4_blit_buffer_range((id<MTLBuffer>)body->src, body->src_offset, body->copy_length);
        struct metal4_range_entry wr =
            metal4_blit_buffer_range((id<MTLBuffer>)body->dst, body->dst_offset, body->copy_length);
        metal4_hazard_sync(encoder, &state->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
      }
      [encoder copyFromBuffer:(id<MTLBuffer>)body->src
                 sourceOffset:body->src_offset
                     toBuffer:(id<MTLBuffer>)body->dst
            destinationOffset:body->dst_offset
                         size:body->copy_length];
      break;
    }
    case WMTBlitCommandCopyFromScratchToTexture:
      use_scratch(state, ((const struct wmtcmd_blit_copy_from_buffer_to_texture *)next)->src);
      __attribute__((fallthrough));
    case WMTBlitCommandCopyFromBufferToTexture: {
      const struct wmtcmd_blit_copy_from_buffer_to_texture *body = (const void *)next;
      metal4_resident(state->owner, (id<MTLTexture>)body->dst, Metal4Texture);
      use_allocation(state, body->src);
      struct metal4_range_entry rd = metal4_blit_buffer_range((id<MTLBuffer>)body->src, body->src_offset, UINT64_MAX);
      struct metal4_range_entry wr = metal4_blit_texture_range((id<MTLTexture>)body->dst, body->level, body->slice);
      metal4_hazard_sync(encoder, &state->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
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
      use_scratch(state, ((const struct wmtcmd_blit_copy_from_texture_to_buffer *)next)->dst);
      __attribute__((fallthrough));
    case WMTBlitCommandCopyFromTextureToBuffer: {
      const struct wmtcmd_blit_copy_from_texture_to_buffer *body = (const void *)next;
      use_allocation(state, body->dst);
      metal4_resident(state->owner, (id<MTLTexture>)body->src, Metal4Texture);
      struct metal4_range_entry rd = metal4_blit_texture_range((id<MTLTexture>)body->src, body->level, body->slice);
      struct metal4_range_entry wr = metal4_blit_buffer_range((id<MTLBuffer>)body->dst, body->offset, UINT64_MAX);
      metal4_hazard_sync(encoder, &state->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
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
      metal4_resident(state->owner, (id<MTLTexture>)body->dst, Metal4Texture);
      metal4_resident(state->owner, (id<MTLTexture>)body->src, Metal4Texture);
      struct metal4_range_entry rd =
          metal4_blit_texture_range((id<MTLTexture>)body->src, body->src_level, body->src_slice);
      struct metal4_range_entry wr =
          metal4_blit_texture_range((id<MTLTexture>)body->dst, body->dst_level, body->dst_slice);
      metal4_hazard_sync(encoder, &state->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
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
      metal4_resident(state->owner, (id<MTLTexture>)body->texture, Metal4Texture);
      struct metal4_range_entry whole = metal4_blit_texture_all((id<MTLTexture>)body->texture);
      metal4_hazard_sync(encoder, &state->hazards, MTLStageBlit, &whole, 1, &whole, 1, false, false);
      [encoder generateMipmapsForTexture:(id<MTLTexture>)body->texture];
      break;
    }
    case WMTBlitCommandUpdateFence: {
      const struct wmtcmd_blit_fence_op *body = (const void *)next;
      [encoder updateFence:(id<MTLFence>)body->fence afterEncoderStages:MTLStageBlit];
      break;
    }
    case WMTBlitCommandWaitForFence: {
      const struct wmtcmd_blit_fence_op *body = (const void *)next;
      [encoder waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:MTLStageBlit];
      break;
    }
    case WMTBlitCommandFillBuffer: {
      const struct wmtcmd_blit_fillbuffer *body = (const void *)next;
      use_allocation(state, body->buffer);
      if (body->length) {
        struct metal4_range_entry wr = metal4_blit_buffer_range((id<MTLBuffer>)body->buffer, body->offset, body->length);
        metal4_hazard_sync(encoder, &state->hazards, MTLStageBlit, NULL, 0, &wr, 1, false, false);
      }
      [encoder fillBuffer:(id<MTLBuffer>)body->buffer range:NSMakeRange(body->offset, body->length) value:body->value];
      break;
    }
    case WMTBlitCommandCopyTexture: {
      const struct wmtcmd_blit_copy_texture *body = (const void *)next;
      metal4_resident(state->owner, (id<MTLTexture>)body->dst, Metal4Texture);
      metal4_resident(state->owner, (id<MTLTexture>)body->src, Metal4Texture);
      struct metal4_range_entry rd = metal4_blit_texture_all((id<MTLTexture>)body->src);
      struct metal4_range_entry wr = metal4_blit_texture_all((id<MTLTexture>)body->dst);
      metal4_hazard_sync(encoder, &state->hazards, MTLStageBlit, &rd, 1, &wr, 1, false, false);
      [encoder copyFromTexture:(id<MTLTexture>)body->src toTexture:(id<MTLTexture>)body->dst];
      break;
    }
    }
  }
}

WMT_READER
read_acceleration_commands(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  id<MTL4ComputeCommandEncoder> encoder = (id<MTL4ComputeCommandEncoder>)state->encoder;
  for (; stream_goes_on(state, next); next = next->next.ptr) {
    @autoreleasepool {
      switch ((enum WMTAccelerationStructureCommandType)next->type) {
      default:
        assert(!next->type && "unhandled acceleration structure command type");
        break;
      case WMTAccelerationStructureCommandBuild: {
        const struct wmtcmd_accelerationstructure_build *body = (const void *)next;
        id<MTLAccelerationStructure> src = (id<MTLAccelerationStructure>)body->src,
                                     dst = (id<MTLAccelerationStructure>)body->dst;
        struct metal4_hazard_tracker *hazards = &state->hazards;
        use_allocation(state, body->dst);
        use_allocation(state, body->src);
        if (body->scratch)
          use_scratch(state, body->scratch);
        // a TLAS also reads the structures named by its instances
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
          const struct WMTAccelerationStructureTriangles *data = body->info.triangles.ptr;
          if (data) {
            use_scratch(state, data->buffer);
            reads[read_count++] = metal4_blit_buffer_range((id<MTLBuffer>)data->buffer, data->offset, UINT64_MAX);
          }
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
        metal4_hazard_sync(encoder, hazards, MTLStageAccelerationStructure, reads, read_count, writes, write_count,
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
        MTL4AccelerationStructureDescriptor *desc = metal4_structure_descriptor(state->owner, &body->info);
        MTL4BufferRange scratch = metal4_range(state->owner, body->scratch, body->scratch_offset);
        if (src) {
          MTLAccelerationStructureRefitOptions options = MTLAccelerationStructureRefitOptionVertexData;
          if (body->info.primitive_data)
            options |= MTLAccelerationStructureRefitOptionPerPrimitiveData;
          [encoder refitAccelerationStructure:src descriptor:desc destination:dst scratchBuffer:scratch options:options];
        } else {
          [encoder buildAccelerationStructure:dst descriptor:desc scratchBuffer:scratch];
        }
        break;
      }
      case WMTAccelerationStructureCommandCopy: {
        const struct wmtcmd_accelerationstructure_copy *body = (const void *)next;
        use_allocation(state, body->dst);
        use_allocation(state, body->src);
        struct metal4_range_entry rd = metal4_resource_range((id<MTLResource>)body->src);
        struct metal4_range_entry wr = metal4_resource_range((id<MTLResource>)body->dst);
        metal4_hazard_sync(encoder, &state->hazards, MTLStageAccelerationStructure, &rd, 1, &wr, 1, false, true);
        [encoder copyAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                   toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandCopyAndCompact: {
        const struct wmtcmd_accelerationstructure_copy *body = (const void *)next;
        use_allocation(state, body->dst);
        use_allocation(state, body->src);
        struct metal4_range_entry rd = metal4_resource_range((id<MTLResource>)body->src);
        struct metal4_range_entry wr = metal4_resource_range((id<MTLResource>)body->dst);
        metal4_hazard_sync(encoder, &state->hazards, MTLStageAccelerationStructure, &rd, 1, &wr, 1, false, true);
        [encoder copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)body->src
                             toAccelerationStructure:(id<MTLAccelerationStructure>)body->dst];
        break;
      }
      case WMTAccelerationStructureCommandWriteCompactedSize: {
        const struct wmtcmd_accelerationstructure_write_compacted_size *body = (const void *)next;
        id<MTLAccelerationStructure> structure = (id<MTLAccelerationStructure>)body->structure;
        use_allocation(state, body->structure);
        struct metal4_range_entry rd = metal4_resource_range((id<MTLResource>)body->structure);
        struct metal4_range_entry wr =
            metal4_blit_buffer_range((id<MTLBuffer>)body->buffer, body->offset, sizeof(uint64_t));
        metal4_hazard_sync(encoder, &state->hazards, MTLStageAccelerationStructure, &rd, 1, &wr, 1, false, false);
        [encoder writeCompactedAccelerationStructureSize:structure
                                                 toBuffer:metal4_range(state->owner, body->buffer, body->offset)];
        break;
      }
      case WMTAccelerationStructureCommandWaitForFence: {
        const struct wmtcmd_accelerationstructure_fence_op *body = (const void *)next;
        [encoder waitForFence:(id<MTLFence>)body->fence beforeEncoderStages:MTLStageAccelerationStructure];
        break;
      }
      case WMTAccelerationStructureCommandUpdateFence: {
        const struct wmtcmd_accelerationstructure_fence_op *body = (const void *)next;
        [encoder updateFence:(id<MTLFence>)body->fence afterEncoderStages:MTLStageAccelerationStructure];
        break;
      }
      }
    }
  }
}
API_AVAILABLE_END

void
unix_MTL4CommandEncoder_encodeCommands(
    obj_handle_t encoder, enum WMTMetal4Stream kind, const struct wmtcmd_base *head
) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Encoder *state = (MullionMetal4Encoder *)encoder;
    if (!state)
      return;
    switch (kind) {
    case WMTMetal4Render:
      read_render_commands(state, head);
      break;
    case WMTMetal4Compute:
      read_compute_commands(state, head);
      break;
    case WMTMetal4Blit:
      read_blit_commands(state, head);
      break;
    case WMTMetal4AccelerationStructure:
      read_acceleration_commands(state, head);
      break;
    default:
      assert(false && "invalid Metal 4 stream");
      break;
    }
  } else {
    wmt3_encode_stream((WMT3Encoder *)encoder, kind, head);
  }
}

#undef WMT_READER

bool
unix_MTL4CommandBuffer_encodeRenderPass(
    obj_handle_t buffer, const struct WMTRenderPassInfo *render, struct WMTSampleBufferAttachmentInfo *samples,
    const struct wmtcmd_render_nop *commands, obj_handle_t update
) {
  if (@available(macOS 26.0, *)) {
    MullionMetal4Encoder *state =
        (MullionMetal4Encoder *)unix_MTL4CommandBuffer_encoder(buffer, WMTMetal4Render, render, samples);
    if (!state || !state->encoder)
      return false;
    read_render_commands(state, (const struct wmtcmd_base *)commands);
    // the recorded list can be executing on another queue. leave its tail where it is.
    if (update && !state->owner->feedback.error)
      [(id<MTL4RenderCommandEncoder>)state->encoder updateFence:(id<MTLFence>)update afterEncoderStages:MTLStageFragment];
    bool encoded = !state->owner->feedback.error;
    unix_MTL4CommandEncoder_endEncoding((obj_handle_t)state, false);
    return encoded;
  } else {
    obj_handle_t encoder = wmt3_buffer_encoder(buffer, WMTMetal4Render, render, samples);
    if (!encoder)
      return false;
    WMT3Encoder *compat = (WMT3Encoder *)encoder;
    if (!compat->encoder)
      return false;
    wmt3_encode_stream(compat, WMTMetal4Render, (const struct wmtcmd_base *)commands);
    if (update && !compat->failed && !compat->owner->feedback.error)
      [(id<MTLRenderCommandEncoder>)compat->encoder updateFence:(id<MTLFence>)update
                                                    afterStages:MTLRenderStageFragment];
    bool encoded = !compat->failed && !compat->owner->feedback.error;
    wmt3_encoder_end(encoder, false);
    return encoded;
  }
}

void
unix_MTL4CommandBuffer_encodeComputePass(
    obj_handle_t buffer, struct WMTSampleBufferAttachmentInfo *samples, const struct WMTConstMemoryPointer *heads,
    const uint32_t *kinds, uint32_t count, bool segment
) {
  if (@available(macOS 26.0, *)) {
    obj_handle_t encoder = unix_MTL4CommandBuffer_encoder(buffer, WMTMetal4Compute, NULL, samples);
    if (!encoder)
      return;
    for (uint32_t i = 0; i < count; i++)
      unix_MTL4CommandEncoder_encodeCommands(encoder, kinds[i], heads[i].ptr);
    unix_MTL4CommandEncoder_endEncoding(encoder, segment);
  } else {
    // EncodeComputePass surrounds one copy or dispatch body with compute fence operations.
    WMT3EncoderKind kind = WMT3EncoderKindCompute;
    for (uint32_t i = 0; i < count; ++i)
      if (kinds[i] == WMTMetal4Blit)
        kind = WMT3EncoderKindBlit;
    WMT3Encoder *pass = wmt3_begin_encoder((WMT3Buffer *)buffer, kind, NULL, samples);
    if (!pass)
      return;
    for (uint32_t i = 0; i < count; ++i)
      wmt3_encode_stream(pass, kinds[i], heads[i].ptr);
    wmt3_encoder_end((obj_handle_t)pass, segment);
  }
}
