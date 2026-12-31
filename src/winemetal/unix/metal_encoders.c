#include <assert.h>
#include <stdlib.h>
#include <string.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "objc/objc-runtime.h"
#include "bridge_internal.h"

void unix_MTLCommandBuffer_commit(obj_handle_t cmdbuf) { [(id<MTLCommandBuffer>)cmdbuf commit]; }
void unix_MTLCommandBuffer_waitUntilCompleted(obj_handle_t cmdbuf) { [(id<MTLCommandBuffer>)cmdbuf waitUntilCompleted]; }
void unix_MTLCommandBuffer_encodeWaitForEvent(obj_handle_t cmdbuf, obj_handle_t event, uint64_t value) { [(id<MTLCommandBuffer>)cmdbuf encodeWaitForEvent:(id<MTLSharedEvent>)event value:value]; }
obj_handle_t unix_MTLCommandBuffer_accelerationStructureCommandEncoder(obj_handle_t cmdbuf) { return (obj_handle_t)[(id<MTLCommandBuffer>)cmdbuf accelerationStructureCommandEncoder]; }
void unix_MTLCommandEncoder_endEncoding(obj_handle_t encoder) { [(id<MTLCommandEncoder>)encoder endEncoding]; }
void unix_MTLCommandEncoder_setLabel(obj_handle_t encoder, obj_handle_t label) { [(id<MTLCommandEncoder>)encoder setLabel:(NSString *)label]; }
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
      NSLog(@"[Mullion] acceleration structure work failed: %@", completed.error);
    }
  }];
  [commands commit];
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

@class MullionMetal4Parts, MullionMetal4Memory, MullionMetal4QueueState, MullionMetal4Encoder;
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
  // not outlast the buffer: a shared surface, or scratch its command allocator can give up
  NSMutableSet *carried;
  NSMutableSet *transient;
  id<MTLAllocation> recent[512];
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

@interface MullionMetal4Encoder : NSObject {
@public
  MullionMetal4Buffer *owner;
  id<MTL4CommandEncoder> encoder;
  bool tables_set[Metal4BindingStageCount];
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
  [residency release];
  [transient release];
  [carried release];
  [spare release];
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

// after encoding, reuse the lookup cache for removals. the caller keeps the set alive through commit.
static bool
metal4_remove_allocations(MullionMetal4Buffer *state, NSSet *resources) {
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

// a buffer without bindings uploads or clears what other queues then wait for
static bool
preparesResources(MullionMetal4Buffer *state) {
  return !state->bindings.buffers;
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
  [allocations release];
  [carried release];
  [transient release];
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

static void
metal4_resident(MullionMetal4Buffer *state, id<MTLAllocation> resource) {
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
    if ([resource respondsToSelector:@selector(iosurface)] && [(id<MTLTexture>)resource iosurface]) {
      // it can be the drawable's, which only the commit knows (metal4_layer_residency)
      [state->transient addObject:resource];
      return;
    }
    [state->residency addAllocation:resource];
    state->residency_dirty = true;
  }
}

static MTLGPUAddress
metal4_address(MullionMetal4Buffer *state, obj_handle_t buffer) {
  metal4_resident(state, (id<MTLBuffer>)buffer);
  return [(id<MTLBuffer>)buffer gpuAddress];
}

static MTL4BufferRange
metal4_range(MullionMetal4Buffer *state, obj_handle_t buffer, uint64_t offset) {
  return MTL4BufferRangeMake(
      buffer ? metal4_address(state, buffer) + offset : 0, buffer ? [(id<MTLBuffer>)buffer length] - offset : 0
  );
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
metal4_texture(MullionMetal4Encoder *state, unsigned stage, obj_handle_t texture, unsigned index) {
  metal4_resident(state->owner, (id<MTLTexture>)texture);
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
      // feedback is polled on threads without an autorelease pool. an atomic association autoreleases each read.
      objc_setAssociatedObject(state->queue, &metal4_queue_key, owner, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
      [owner release];
    }
    state->queue_state = owner;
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
  if (!state->memory->allocator)
    state->memory->allocator = [state->device newCommandAllocator];
  if (!state->buffer)
    state->buffer = [state->device newCommandBuffer];
  if (!state->allocations)
    state->allocations = [[NSMutableSet alloc] init];
  if (!state->transient)
    state->transient = [[NSMutableSet alloc] init];
  if (!state->residency)
    state->residency =
        [state->device newResidencySetWithDescriptor:[[[MTLResidencySetDescriptor alloc] init] autorelease] error:nil];
  // queue operations can precede this buffer. reserve its completion feedback before accepting them.
  state->options = [[MTL4CommitOptions alloc] init];
  if (!state->buffer || !state->memory->allocator || !state->residency || !state->allocations || !state->transient ||
      !state->options) {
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

obj_handle_t
unix_MTL4CommandBuffer_new(
    obj_handle_t queue, obj_handle_t fence, obj_handle_t event, uint64_t value, struct WMTMetal4BindingLayout bindings
) {
  @autoreleasepool {
    if (bindings.buffers > Metal4BufferSlots)
      return 0;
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
  metal4_resident(state->owner, pipeline);
  [encoder setComputePipelineState:pipeline];
  [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  [encoder writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed
                                intoHeap:(id<MTL4CounterHeap>)state->samples.sample_buffer
                                 atIndex:state->samples.end_of_encoder_sample_index];
}

static void
metal4_begin_samples(MullionMetal4Encoder *state, const struct WMTSampleBufferAttachmentInfo *sample) {
  state->samples = (struct WMTSampleBufferAttachmentInfo){0};
  if (sample)
    state->samples = *sample;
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
    state->overlaps = false;
  }
  state->owner = owner;
  state->render = kind == WMTMetal4Render;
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
      metal4_resident(owner, (id<MTLTexture>)render->colors[i].texture);
      metal4_resident(owner, (id<MTLTexture>)render->colors[i].resolve_texture);
    }
    metal4_resident(owner, (id<MTLTexture>)render->depth.texture);
    metal4_resident(owner, (id<MTLTexture>)render->stencil.texture);
    metal4_resident(owner, (id<MTLBuffer>)render->visibility_buffer);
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
}

void
unix_MTL4CommandBuffer_orderAliases(obj_handle_t buffer_handle, bool inside) {
  MullionMetal4Buffer *buffer = (MullionMetal4Buffer *)buffer_handle;
  buffer->order_aliases = true;
  buffer->aliases_inside = inside;
}

void
unix_MTL4CommandEncoder_endEncoding(obj_handle_t encoder_handle, bool segment) {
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

// a layer keeps its drawables' textures in a residency set of its own, which the queue takes once: in the buffer's set
// each frame's would cost a commit to add and another to remove. one thread at a time commits to a queue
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
  [state->transient removeObject:[drawable texture]];
  [state->allocations removeObject:[drawable texture]];
}

static bool
metal4_commit(obj_handle_t buffer, obj_handle_t heaps) {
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
  for (id<MTLAllocation> resource in state->transient)
    if (![state->residency containsAllocation:resource]) {
      [state->residency addAllocation:resource];
      state->residency_dirty = true;
    }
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
  if (state->drawable) {
    [state->queue signalDrawable:state->drawable];
    state->after > 0 ? [state->drawable presentAfterMinimumDuration:state->after] : [state->drawable present];
  }
  [options release];
  return true;
}

struct WMTMetal4Segment
unix_MTL4CommandBuffer_commitSegment(obj_handle_t buffer) {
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

void
unix_MTL4CommandBuffer_commit(obj_handle_t buffer, obj_handle_t tiles) {
  metal4_commit(buffer, tiles);
}

void
unix_MTL4CommandBuffer_commitAndSignal(obj_handle_t buffer) {
  metal4_commit(buffer, 0);
  MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
  [state->queue signalEvent:state->event value:state->value];
}

struct WMTMetal4Feedback
unix_MTL4CommandBuffer_feedback(obj_handle_t buffer) {
  struct WMTMetal4Feedback ret = {0};
  MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
  if (state)
    @synchronized(state) {
      ret = state->feedback;
    }
  return ret;
}

// copy and compute queues may never present. only completed buffers have put parts in these lists.
void
unix_MTL4CommandQueue_agePools(obj_handle_t queue_handle, bool drain) {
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
}

struct WMTMetal4QueueFeedback
unix_MTL4CommandQueue_feedback(obj_handle_t queue) {
  struct WMTMetal4QueueFeedback ret = {0};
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
  MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
  dispatch_group_wait(state->feedback_ready, DISPATCH_TIME_FOREVER);
}

void
unix_MTL4CommandBuffer_waitForGPU(obj_handle_t buffer) {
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

obj_handle_t
unix_MTL4CounterHeap_new(obj_handle_t device, uint64_t count) {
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

uint64_t
unix_MTLDevice_queryTimestampFrequency(obj_handle_t device) {
  return [(id<MTLDevice>)device queryTimestampFrequency];
}

void
unix_MTL4CommandBuffer_waitForEvent(obj_handle_t buffer, obj_handle_t event, uint64_t value) {
  MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
  [state->wait_event release];
  state->wait_event = [(id<MTLEvent>)event retain];
  state->wait_value = value;
}

void
unix_MTL4CommandBuffer_present(obj_handle_t buffer, obj_handle_t drawable, double after) {
  MullionMetal4Buffer *state = (MullionMetal4Buffer *)buffer;
  state->drawable = [(id<MTLDrawable>)drawable retain];
  state->after = after;
}

/* what a scaler encodes its own passes into: the buffer's compute encoder ends first (updating the buffer's fence),
 * and the textures are made resident in the buffer's residency set */
id<MTL4CommandBuffer>
scaling_commands(obj_handle_t cmdbuf, const obj_handle_t *textures, unsigned count) {
  MullionMetal4Buffer *state = (MullionMetal4Buffer *)cmdbuf;
  [state closeCompute];
  state->external_heaps = true;
  for (unsigned i = 0; i < count; i++)
    metal4_resident(state, (id<MTLTexture>)textures[i]);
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

/* a command stream's reader. `metal4` is its encoder: none for the classic one that builds acceleration structures
 * before Apple9, whose calls that a Metal 4 encoder has too go through its type */
#define WMT_READER static inline __attribute__((always_inline)) void

static inline __attribute__((always_inline)) bool
stream_goes_on(MullionMetal4Encoder *metal4, const struct wmtcmd_base *next) {
  return next && !(metal4 && metal4->owner->feedback.error);
}

// a classic encoder keeps what it names itself
WMT_READER
use_allocation(MullionMetal4Encoder *metal4, obj_handle_t resource) {
  if (metal4)
    metal4_resident(metal4->owner, (id<MTLAllocation>)resource);
}

// scratch must not outlast the command buffer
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

enum MeshOrigin { GeometryOrigin, PackedOrigin, TessellationOrigin };

static inline MTLSize
tessellation_grid(uint32_t groups, uint32_t instances, uint32_t parts) {
  return parts > 1 ? MTLSizeMake(parts, groups, instances) : MTLSizeMake(groups, instances, parts);
}

/* bound each grid in the order Metal visits it. a partial last row or plane has its own origin. */
WMT_READER
draw_mesh_parts(
    MullionMetal4Encoder *state, MTLSize size, uint32_t max,
    MTLSize object, MTLSize mesh, enum WMTRenderStages stage, enum MeshOrigin kind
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
  for (uint64_t z = 0; z < size.depth; z += step.depth)
    for (uint64_t y = 0; y < size.height; y += step.height)
      for (uint64_t x = 0; x < size.width; x += step.width) {
        const uint32_t origin[3] = {x, kind == PackedOrigin ? SM50_PACKED_INSTANCE_ORIGIN : (uint32_t)y, z};
        set_render_bytes(state, stage, origin, (kind == TessellationOrigin ? 3 : 2) * sizeof(uint32_t), SM50_BINDING_INDEX_DRAW_ORIGIN);
        MTLSize grid = MTLSizeMake(MIN(step.width, size.width - x), MIN(step.height, size.height - y), MIN(step.depth, size.depth - z));
        [encoder drawMeshThreadgroups:grid threadsPerObjectThreadgroup:object threadsPerMeshThreadgroup:mesh];
      }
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
      state, MTLSizeMake(warps, instances, 1), max, object, mesh, stage, pack_instances ? PackedOrigin : GeometryOrigin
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
         type == WMTRenderCommandExecuteCommandsInBufferIndirect || type == WMTRenderCommandMullionTessellationResolved;
}

static void
read_render_commands(MullionMetal4Encoder *state, const struct wmtcmd_base *next) {
  id<MTL4RenderCommandEncoder> encoder = (id<MTL4RenderCommandEncoder>)state->encoder;
  // a pipeline that could not be built is set as none: the draws after it are left out until another is set
  bool pipeline = true;
  obj_handle_t last_ib = 0;
  MTLGPUAddress last_ib_addr = 0;
  NSUInteger last_ib_len = 0;
  bool has_rs = false;
  struct wmtcmd_render_setrasterizerstate last_rs = {0};
  for (; stream_goes_on(state, next); next = next->next.ptr) {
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
      use_allocation(state, body->resource);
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
      if (type == WMTRenderCommandDrawWithAddresses && pipeline) {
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
          WMTRenderStageObject, TessellationOrigin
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
          WMTRenderStageObject, TessellationOrigin
      );
      break;
    }
    case WMTRenderCommandMullionTessellationResolved: {
      const struct wmtcmd_render_mullion_tessellation_resolved *body = (const void *)next;
      const uint32_t *grid = body->grid.ptr;
      draw_mesh_parts(
          state, MTLSizeMake(grid[0], grid[1], grid[2]), body->max_object_threadgroups,
          MTLSizeMake(body->threads_per_patch, 32 / body->threads_per_patch, 1), MTLSizeMake(32, 1, 1),
          WMTRenderStageObject, TessellationOrigin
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
      [encoder dispatchThreadgroups:metal_size(body->size) threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchThreads: {
      const struct wmtcmd_compute_dispatch *body = (const void *)next;
      [encoder dispatchThreads:metal_size(body->size) threadsPerThreadgroup:threadgroup_size];
      break;
    }
    case WMTComputeCommandDispatchIndirect: {
      const struct wmtcmd_compute_dispatch_indirect *body = (const void *)next;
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
      use_allocation(state, body->resource);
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
      [encoder barrierAfterEncoderStages:MTLStageDispatch
                     beforeEncoderStages:MTLStageDispatch
                       visibilityOptions:body->scope & WMTBarrierScopeAliases
                                             ? MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias
                                             : MTL4VisibilityOptionDevice];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBuffer: {
      const struct wmtcmd_compute_executecommands *body = (const void *)next;
      [encoder executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)body->indirect_command_buffer
                             withRange:NSMakeRange(body->location, body->length)];
      break;
    }
    case WMTComputeCommandExecuteCommandsInBufferIndirect: {
      const struct wmtcmd_compute_executecommands_indirect *body = (const void *)next;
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
      use_allocation(state, body->dst);
      use_allocation(state, body->src);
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
      use_allocation(state, body->src);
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
      use_allocation(state, body->dst);
      use_allocation(state, body->src);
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
      use_allocation(state, body->texture);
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
      [encoder fillBuffer:(id<MTLBuffer>)body->buffer range:NSMakeRange(body->offset, body->length) value:body->value];
      break;
    }
    case WMTBlitCommandCopyTexture: {
      const struct wmtcmd_blit_copy_texture *body = (const void *)next;
      use_allocation(state, body->dst);
      use_allocation(state, body->src);
      [encoder copyFromTexture:(id<MTLTexture>)body->src toTexture:(id<MTLTexture>)body->dst];
      break;
    }
    }
    [encoder barrierAfterEncoderStages:MTLStageBlit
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

void
unix_MTLAccelerationStructureCommandEncoder_encodeCommands(obj_handle_t encoder, const struct wmtcmd_base *head) {
  read_acceleration_commands((id<MTLAccelerationStructureCommandEncoder>)encoder, nil, head);
}

void
unix_MTL4CommandEncoder_encodeCommands(
    obj_handle_t encoder, enum WMTMetal4Stream kind, const struct wmtcmd_base *head
) {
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
    read_acceleration_commands((id<MTLAccelerationStructureCommandEncoder>)state->encoder, state, head);
    break;
  default:
    assert(false && "invalid Metal 4 stream");
    break;
  }
}

#undef WMT_READER

bool
unix_MTL4CommandBuffer_encodeRenderPass(
    obj_handle_t buffer, const struct WMTRenderPassInfo *render, struct WMTSampleBufferAttachmentInfo *samples,
    const struct wmtcmd_render_nop *commands, obj_handle_t update
) {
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
