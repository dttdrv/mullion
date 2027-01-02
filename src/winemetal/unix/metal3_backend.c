#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "objc/objc-runtime.h"
#include "metal3_internal.h"

/* small pointer set for retaining the allocations a command buffer used until it is released */
struct wmt3_ptr_set {
  void **entries;
  size_t capacity;
  size_t count;
  size_t used;
};

static inline bool
wmt3_ptr_valid(const void *ptr) {
  return ptr != NULL && ptr != (void *)(uintptr_t)1;
}

static inline size_t
wmt3_ptr_hash(const void *ptr) {
  uintptr_t h = (uintptr_t)ptr;
  h = (h >> 4) * 11400714819323198485ull;
  return (size_t)(h ^ (h >> 32));
}

static bool
wmt3_ptr_set_grow(struct wmt3_ptr_set *set, size_t min_capacity) {
  size_t capacity = set->capacity ? set->capacity : 16;
  while (capacity < min_capacity)
    capacity <<= 1;
  void **entries = calloc(capacity, sizeof(*entries));
  if (!entries)
    return false;
  size_t mask = capacity - 1;
  for (size_t i = 0; i < set->capacity; i++) {
    void *ptr = set->entries[i];
    if (!wmt3_ptr_valid(ptr))
      continue;
    size_t slot = wmt3_ptr_hash(ptr) & mask;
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
wmt3_ptr_set_contains(const struct wmt3_ptr_set *set, const void *ptr) {
  if (!set->count || !ptr)
    return false;
  size_t mask = set->capacity - 1;
  size_t slot = wmt3_ptr_hash(ptr) & mask;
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
wmt3_ptr_set_insert(struct wmt3_ptr_set *set, void *ptr) {
  if (!ptr)
    return true;
  if ((set->used + 1) * 2 > set->capacity) {
    size_t target = set->count * 2 >= set->capacity ? (set->capacity ? set->capacity * 2 : 16) : set->capacity;
    if (!wmt3_ptr_set_grow(set, target))
      return false;
  }
  size_t mask = set->capacity - 1;
  size_t slot = wmt3_ptr_hash(ptr) & mask;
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
    if (entry == (void *)(uintptr_t)1 && first_tombstone == SIZE_MAX)
      first_tombstone = slot;
    slot = (slot + 1) & mask;
  }
}

static bool
wmt3_ptr_set_remove(struct wmt3_ptr_set *set, const void *ptr) {
  if (!set->count || !ptr)
    return false;
  size_t mask = set->capacity - 1;
  size_t slot = wmt3_ptr_hash(ptr) & mask;
  for (;;) {
    void *entry = set->entries[slot];
    if (entry == ptr) {
      set->entries[slot] = (void *)(uintptr_t)1;
      set->count--;
      return true;
    }
    if (!entry)
      return false;
    slot = (slot + 1) & mask;
  }
}

static void
wmt3_ptr_set_release_objects(struct wmt3_ptr_set *set) {
  for (size_t i = 0; i < set->capacity; i++) {
    id obj = (id)set->entries[i];
    if (wmt3_ptr_valid(obj))
      [obj release];
  }
}

static void
wmt3_ptr_set_destroy(struct wmt3_ptr_set *set) {
  free(set->entries);
  *set = (struct wmt3_ptr_set){0};
}

struct wmt3_wait {
  id event;
  uint64_t value;
};

struct wmt3_queue_state {
  WMT3Buffer *current; // not retained
  struct wmt3_wait *waits;
  size_t wait_count;
  size_t wait_capacity;
  uint64_t received;
  uint64_t errors;
};

struct wmt3_buffer_state {
  struct wmt3_ptr_set allocations;
  id<MTLAllocation> *pending;
  size_t pending_count;
  size_t pending_capacity;
  bool encoder_started;
};

/* Every buffer made through the bridge is recorded by its GPU address so the Metal 3 stream's
 * absolute addresses resolve back to the MTLBuffer and offset Metal 3's bindings require. */
struct wmt3_address_entry {
  void *buffer;
  void *device;
  uint64_t base;
  uint64_t length;
};

static struct wmt3_address_entry *wmt3_addresses;
static size_t wmt3_address_count;
static size_t wmt3_address_capacity;
static pthread_mutex_t wmt3_address_mutex = PTHREAD_MUTEX_INITIALIZER;
static char wmt3_tracker_key;

/* Entries are sorted by (device, base) so address lookup is binary search. */
static int
wmt3_address_compare(const struct wmt3_address_entry *entry, void *device, uint64_t base) {
  uintptr_t entry_device = (uintptr_t)entry->device, query_device = (uintptr_t)device;
  if (entry_device != query_device)
    return entry_device < query_device ? -1 : 1;
  if (entry->base != base)
    return entry->base < base ? -1 : 1;
  return 0;
}

static size_t
wmt3_address_lower_bound(void *device, uint64_t base) {
  size_t lo = 0, hi = wmt3_address_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (wmt3_address_compare(&wmt3_addresses[mid], device, base) < 0)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo;
}

static size_t
wmt3_address_upper_bound(void *device, uint64_t base) {
  size_t lo = 0, hi = wmt3_address_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (wmt3_address_compare(&wmt3_addresses[mid], device, base) <= 0)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo;
}

static void
wmt3_untrack_buffer(void *buffer) {
  if (!buffer)
    return;
  pthread_mutex_lock(&wmt3_address_mutex);
  for (size_t i = 0; i < wmt3_address_count; i++) {
    if (wmt3_addresses[i].buffer == buffer) {
      memmove(&wmt3_addresses[i], &wmt3_addresses[i + 1],
              (wmt3_address_count - i - 1) * sizeof(wmt3_addresses[0]));
      wmt3_address_count--;
      break;
    }
  }
  pthread_mutex_unlock(&wmt3_address_mutex);
}

@interface WMT3BufferTracker : NSObject {
@public
  void *buffer;
}
@end

@implementation WMT3BufferTracker
- (void)dealloc {
  wmt3_untrack_buffer(buffer);
  [super dealloc];
}
@end

static BOOL
wmt3_address_grow_locked(void) {
  if (wmt3_address_count < wmt3_address_capacity)
    return YES;
  size_t capacity = wmt3_address_capacity ? wmt3_address_capacity * 2 : 64;
  struct wmt3_address_entry *grown = realloc(wmt3_addresses, capacity * sizeof(*grown));
  if (!grown)
    return NO;
  wmt3_addresses = grown;
  wmt3_address_capacity = capacity;
  return YES;
}

static void
wmt3_address_insert_locked(struct wmt3_address_entry entry) {
  size_t at = wmt3_address_lower_bound(entry.device, entry.base);
  memmove(&wmt3_addresses[at + 1], &wmt3_addresses[at],
          (wmt3_address_count - at) * sizeof(wmt3_addresses[0]));
  wmt3_addresses[at] = entry;
  wmt3_address_count++;
}

void
wmt3_track_buffer(id<MTLBuffer> buffer) {
  if (!buffer)
    return;
  uint64_t length = [buffer length];
  uint64_t base = (uint64_t)[buffer gpuAddress];
  if (!length || !base)
    return;
  id device = [buffer device];
  struct wmt3_address_entry entry = {(void *)buffer, (void *)device, base, length};

  pthread_mutex_lock(&wmt3_address_mutex);
  for (size_t i = 0; i < wmt3_address_count; i++) {
    struct wmt3_address_entry *old = &wmt3_addresses[i];
    if (old->buffer != (void *)buffer)
      continue;
    if (old->device == entry.device && old->base == entry.base && old->length == entry.length) {
      pthread_mutex_unlock(&wmt3_address_mutex);
      return;
    }
    memmove(&wmt3_addresses[i], &wmt3_addresses[i + 1],
            (wmt3_address_count - i - 1) * sizeof(wmt3_addresses[0]));
    wmt3_address_count--;
    break;
  }
  if (!wmt3_address_grow_locked()) {
    pthread_mutex_unlock(&wmt3_address_mutex);
    return;
  }
  wmt3_address_insert_locked(entry);
  pthread_mutex_unlock(&wmt3_address_mutex);

  WMT3BufferTracker *tracker = [[WMT3BufferTracker alloc] init];
  if (!tracker) {
    pthread_mutex_lock(&wmt3_address_mutex);
    for (size_t i = 0; i < wmt3_address_count; i++) {
      if (wmt3_addresses[i].buffer == (void *)buffer) {
        memmove(&wmt3_addresses[i], &wmt3_addresses[i + 1],
                (wmt3_address_count - i - 1) * sizeof(wmt3_addresses[0]));
        wmt3_address_count--;
        break;
      }
    }
    pthread_mutex_unlock(&wmt3_address_mutex);
    return;
  }
  tracker->buffer = (void *)buffer;
  objc_setAssociatedObject(buffer, &wmt3_tracker_key, tracker, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  [tracker release];
}

BOOL
wmt3_resolve_address(id<MTLDevice> device, uint64_t address, id<MTLBuffer> *buffer, uint64_t *offset) {
  if (!device || !address || !buffer || !offset)
    return NO;
  BOOL found = NO;
  id result = nil;
  uint64_t best_offset = 0;
  pthread_mutex_lock(&wmt3_address_mutex);
  size_t at = wmt3_address_upper_bound((void *)device, address);
  if (at) {
    struct wmt3_address_entry *entry = &wmt3_addresses[at - 1];
    if (entry->device == (void *)device && address >= entry->base && address - entry->base < entry->length) {
      found = YES;
      result = (id)entry->buffer;
      best_offset = address - entry->base;
    }
  }
  pthread_mutex_unlock(&wmt3_address_mutex);
  if (!found)
    return NO;
  *buffer = (id<MTLBuffer>)result;
  *offset = best_offset;
  return YES;
}

BOOL
wmt3_is_queue(obj_handle_t handle) {
  return handle && [(id)handle isKindOfClass:[WMT3Queue class]];
}

BOOL
wmt3_is_buffer(obj_handle_t handle) {
  return handle && [(id)handle isKindOfClass:[WMT3Buffer class]];
}

BOOL
wmt3_is_encoder(obj_handle_t handle) {
  return handle && [(id)handle isKindOfClass:[WMT3Encoder class]];
}

static id<MTLCounterSet>
wmt3_timestamp_counter_set(id<MTLDevice> device) {
  if (![device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary])
    return nil;
  for (id<MTLCounterSet> set in device.counterSets) {
    if (![set.name isEqualToString:MTLCommonCounterSetTimestamp])
      continue;
    // resolved samples are one uint64 timestamp per index, so the set must hold only the timestamp counter
    if (set.counters.count == 1 && [set.counters[0].name isEqualToString:MTLCommonCounterTimestamp])
      return set;
  }
  return nil;
}

uint64_t
wmt3_timestamp_frequency(id<MTLDevice> device) {
  // Apple GPU stage counters use nanoseconds. Metal 4 counter heaps have their own frequency.
  return wmt3_timestamp_counter_set(device) ? NSEC_PER_SEC : 0;
}

obj_handle_t
wmt3_counter_heap_new(id<MTLDevice> device, uint64_t count) {
  if (!count)
    return 0;
  id<MTLCounterSet> counter_set = wmt3_timestamp_counter_set(device);
  if (!counter_set)
    return 0;
  @autoreleasepool {
    MTLCounterSampleBufferDescriptor *desc = [[MTLCounterSampleBufferDescriptor alloc] init];
    if (!desc)
      return 0;
    desc.counterSet = counter_set;
    desc.sampleCount = (NSUInteger)count;
    // resolveCounterRange is only valid for shared counter sample buffers
    desc.storageMode = MTLStorageModeShared;
    NSError *error = nil;
    id<MTLCounterSampleBuffer> sample_buffer = [device newCounterSampleBufferWithDescriptor:desc error:&error];
    [desc release];
    if (!sample_buffer)
      return 0;
    if ((uint64_t)sample_buffer.sampleCount < count) {
      [sample_buffer release];
      return 0;
    }
    return (obj_handle_t)sample_buffer;
  }
}

@implementation WMT3Queue
- (void)dealloc {
  struct wmt3_queue_state *st = state;
  if (st) {
    for (size_t i = 0; i < st->wait_count; i++)
      [st->waits[i].event release];
    free(st->waits);
    free(st);
  }
  [queue release];
  [device release];
  [super dealloc];
}
@end

@implementation WMT3Encoder
- (void)setLabel:(NSString *)label {
  if (encoder)
    [encoder setLabel:label];
}
- (void)dealloc {
  if (encoder) {
    [encoder endEncoding];
    [encoder release];
  }
  [super dealloc];
}
@end

@implementation WMT3Buffer
- (void)failWithError:(NSError *)error {
  @synchronized(self) {
    if (!feedback.error) {
      if (!error)
        error = [NSError errorWithDomain:WMT3_ERROR_DOMAIN code:1 userInfo:nil];
      feedback.error = (obj_handle_t)[error retain];
    }
  }
}
- (BOOL)addResidency:(id<MTLAllocation>)allocation {
  if (!allocation)
    return YES;
  @synchronized(self) {
    struct wmt3_buffer_state *st = state;
    if (!st || !residency)
      return NO;
    if (wmt3_ptr_set_contains(&st->allocations, (const void *)allocation))
      return YES;
    [allocation retain];
    if (!wmt3_ptr_set_insert(&st->allocations, (void *)allocation)) {
      [allocation release];
      [self failWithError:nil];
      return NO;
    }
    if (st->pending_count == st->pending_capacity) {
      size_t capacity = st->pending_capacity ? st->pending_capacity * 2 : 32;
      id<MTLAllocation> *grown = realloc(st->pending, capacity * sizeof(*grown));
      if (!grown) {
        wmt3_ptr_set_remove(&st->allocations, (void *)allocation);
        [allocation release];
        [self failWithError:nil];
        return NO;
      }
      st->pending = grown;
      st->pending_capacity = capacity;
    }
    st->pending[st->pending_count++] = allocation;
    return YES;
  }
}
- (void)dealloc {
  WMT3Queue *owner = queue_owner;
  if (owner && owner->state) {
    @synchronized(owner) {
      struct wmt3_queue_state *qs = owner->state;
      if (qs && qs->current == self)
        qs->current = nil;
    }
  }
  if (pass) {
    wmt3_end_encoder(pass);
    pass->owner = nil;
    [pass release];
    pass = nil;
  }
  struct wmt3_buffer_state *st = state;
  if (st) {
    wmt3_ptr_set_release_objects(&st->allocations);
    wmt3_ptr_set_destroy(&st->allocations);
    free(st->pending);
    free(st);
    state = NULL;
  }
  if (feedback.error)
    [(id)feedback.error release];
  [render_desc release];
  [drawable release];
  [event release];
  [fence release];
  [residency release];
  [commandBuffer release];
  [queue release];
  [owner release];
  [device release];
  [super dealloc];
}
@end

static BOOL
wmt3_queue_add_wait(WMT3Queue *queue, id event, uint64_t value) {
  if (!queue || !event)
    return YES;
  @synchronized(queue) {
    struct wmt3_queue_state *st = queue->state;
    if (!st)
      return NO;
    if (st->wait_count == st->wait_capacity) {
      size_t capacity = st->wait_capacity ? st->wait_capacity * 2 : 8;
      struct wmt3_wait *grown = realloc(st->waits, capacity * sizeof(*grown));
      if (!grown)
        return NO;
      st->waits = grown;
      st->wait_capacity = capacity;
    }
    [event retain];
    st->waits[st->wait_count++] = (struct wmt3_wait){event, value};
    return YES;
  }
}

obj_handle_t
wmt3_queue_new(id<MTLDevice> device) {
  if (!device)
    return 0;
  WMT3Queue *queue = [[WMT3Queue alloc] init];
  if (!queue)
    return 0;
  queue->device = [device retain];
  queue->queue = [device newCommandQueue];
  queue->state = calloc(1, sizeof(struct wmt3_queue_state));
  if (!queue->queue || !queue->state) {
    [queue release];
    return 0;
  }
  return (obj_handle_t)queue;
}

static struct wmt3_wait *
wmt3_queue_take_waits(WMT3Queue *queue, size_t *count_out) {
  struct wmt3_wait *waits = NULL;
  size_t count = 0;
  @synchronized(queue) {
    struct wmt3_queue_state *state = queue->state;
    if (state && state->wait_count) {
      waits = state->waits;
      count = state->wait_count;
      state->waits = NULL;
      state->wait_count = 0;
      state->wait_capacity = 0;
    }
  }
  *count_out = count;
  return waits;
}

static void
wmt3_queue_flush_pending_waits(WMT3Queue *queue) {
  size_t count = 0;
  struct wmt3_wait *waits = wmt3_queue_take_waits(queue, &count);
  if (!count)
    return;
  @autoreleasepool {
    id<MTLCommandBuffer> marker = [queue->queue commandBuffer];
    if (marker) {
      for (size_t i = 0; i < count; i++)
        [marker encodeWaitForEvent:(id<MTLEvent>)waits[i].event value:waits[i].value];
      [marker commit];
    }
  }
  for (size_t i = 0; i < count; i++)
    [waits[i].event release];
  free(waits);
}

static void
wmt3_queue_commit_wait_marker(WMT3Queue *queue, id<MTLEvent> event, uint64_t value) {
  wmt3_queue_flush_pending_waits(queue);
  @autoreleasepool {
    id<MTLCommandBuffer> marker = [queue->queue commandBuffer];
    if (!marker)
      return;
    [marker encodeWaitForEvent:event value:value];
    [marker commit];
  }
}

void
wmt3_queue_event(WMT3Queue *queue, id event, uint64_t value, BOOL wait) {
  if (!queue || !event)
    return;
  if (wait) {
    WMT3Buffer *current = nil;
    @synchronized(queue) {
      struct wmt3_queue_state *state = queue->state;
      if (state)
        current = state->current;
    }
    if (current && !current->committed) {
      // A queue wait issued while a buffer is alive belongs before that buffer's commit. A marker keeps
      // it ordered against queue signal markers issued before the commit as well.
      wmt3_queue_commit_wait_marker(queue, (id<MTLEvent>)event, value);
      return;
    }
    wmt3_queue_add_wait(queue, event, value);
    return;
  }
  wmt3_queue_flush_pending_waits(queue);
  @autoreleasepool {
    id<MTLCommandBuffer> marker = [queue->queue commandBuffer];
    if (!marker)
      return;
    [marker encodeSignalEvent:(id<MTLEvent>)event value:value];
    [marker commit];
  }
}

void
wmt3_queue_add_residency(WMT3Queue *queue, id<MTLResidencySet> set) {
  if (queue && set)
    [queue->queue addResidencySet:set];
}

void
wmt3_queue_remove_residency(WMT3Queue *queue, id<MTLResidencySet> set) {
  if (queue && set)
    [queue->queue removeResidencySet:set];
}

void
wmt3_queue_age_pools(WMT3Queue *queue, BOOL drain) {
  (void)queue;
  (void)drain;
}

struct WMTMetal4QueueFeedback
wmt3_queue_feedback(WMT3Queue *queue) {
  struct WMTMetal4QueueFeedback ret = {0};
  if (!queue || !queue->state)
    return ret;
  @synchronized(queue) {
    struct wmt3_queue_state *state = queue->state;
    if (state) {
      ret.received = state->received;
      ret.errors = state->errors;
    }
  }
  return ret;
}

static WMT3Buffer *
wmt3_buffer_alloc(
    WMT3Queue *queue_owner, obj_handle_t fence_handle, obj_handle_t event_handle, uint64_t value,
    struct WMTMetal4BindingLayout bindings, BOOL consume_queue_waits
) {
  WMT3Buffer *buffer = [[WMT3Buffer alloc] init];
  if (!buffer)
    return nil;
  buffer->device = [queue_owner->device retain];
  buffer->queue_owner = [queue_owner retain];
  buffer->queue = [queue_owner->queue retain];
  buffer->commandBuffer = [[queue_owner->queue commandBuffer] retain];
  if (fence_handle)
    buffer->fence = [(id<MTLFence>)fence_handle retain];
  if (event_handle)
    buffer->event = [(id<MTLSharedEvent>)event_handle retain];
  buffer->value = value;
  buffer->bindings = bindings;
  buffer->feedback.status = WMTCommandBufferStatusNotEnqueued;
  buffer->state = calloc(1, sizeof(struct wmt3_buffer_state));
  buffer->pass = [[WMT3Encoder alloc] init];
  if (!buffer->commandBuffer || !buffer->state || !buffer->pass) {
    [buffer release];
    return nil;
  }
  buffer->pass->owner = buffer;
  buffer->pass->kind = WMT3EncoderKindCompute;

  MTLResidencySetDescriptor *descriptor = [[MTLResidencySetDescriptor alloc] init];
  descriptor.initialCapacity = 64;
  NSError *error = nil;
  buffer->residency = [buffer->device newResidencySetWithDescriptor:descriptor error:&error];
  [descriptor release];
  if (!buffer->residency) {
    [buffer failWithError:error];
    [buffer release];
    return nil;
  }

  WMT3Queue *queue = queue_owner;
  @synchronized(queue) {
    struct wmt3_queue_state *state = queue->state;
    if (state)
      state->current = buffer;
  }

  if (consume_queue_waits) {
    size_t count = 0;
    struct wmt3_wait *waits = wmt3_queue_take_waits(queue, &count);
    for (size_t i = 0; i < count; i++) {
      if (waits[i].event)
        [buffer->commandBuffer encodeWaitForEvent:(id<MTLEvent>)waits[i].event value:waits[i].value];
      [waits[i].event release];
    }
    free(waits);
  }
  return buffer;
}

obj_handle_t
wmt3_buffer_new(
    obj_handle_t queue, obj_handle_t fence, obj_handle_t event, uint64_t value,
    struct WMTMetal4BindingLayout bindings
) {
  if (!wmt3_is_queue(queue))
    return 0;
  return (obj_handle_t)wmt3_buffer_alloc(
      (WMT3Queue *)queue, fence, event, value, bindings, YES
  );
}

static void
wmt3_fail_buffer(WMT3Buffer *owner, NSString *message) {
  if (!owner || owner->feedback.error)
    return;
  NSError *error = [[NSError alloc] initWithDomain:WMT3_ERROR_DOMAIN
                                              code:1
                                          userInfo:@{NSLocalizedDescriptionKey : message}];
  [owner failWithError:error];
  [error release];
}

static BOOL
wmt3_samples_active(const struct WMTSampleBufferAttachmentInfo *samples) {
  return samples && samples->sample_buffer &&
         (samples->start_of_encoder_sample_index != (uint64_t)MTLCounterDontSample ||
          samples->end_of_encoder_sample_index != (uint64_t)MTLCounterDontSample);
}

static BOOL
wmt3_resolve_sample_buffer(
    WMT3Buffer *owner, const struct WMTSampleBufferAttachmentInfo *samples,
    id<MTLCounterSampleBuffer> *buffer, uint64_t *count
) {
  *buffer = nil;
  *count = 0;
  if (!samples || !samples->sample_buffer)
    return YES;
  id<MTLCounterSampleBuffer> found = (id<MTLCounterSampleBuffer>)samples->sample_buffer;
  uint64_t capacity = found.sampleCount;
  if (!found || !capacity) {
    wmt3_fail_buffer(owner, @"timestamp sample buffer is not usable");
    return NO;
  }
  if ([found device] != owner->device) {
    wmt3_fail_buffer(owner, @"timestamp sample buffer does not belong to this device");
    return NO;
  }
  *buffer = found;
  *count = capacity;
  return YES;
}

static BOOL
wmt3_sample_index_valid(uint64_t index, uint64_t count) {
  return index == (uint64_t)MTLCounterDontSample || index < count;
}

static BOOL
wmt3_configure_render_samples(
    WMT3Buffer *owner, MTLRenderPassDescriptor *descriptor,
    const struct WMTSampleBufferAttachmentInfo *samples, BOOL *sampled
) {
  MTLRenderPassSampleBufferAttachmentDescriptor *attachment = descriptor.sampleBufferAttachments[0];
  attachment.sampleBuffer = nil;
  attachment.startOfVertexSampleIndex = MTLCounterDontSample;
  attachment.endOfVertexSampleIndex = MTLCounterDontSample;
  attachment.startOfFragmentSampleIndex = MTLCounterDontSample;
  attachment.endOfFragmentSampleIndex = MTLCounterDontSample;
  *sampled = NO;
  id<MTLCounterSampleBuffer> buffer = nil;
  uint64_t count = 0;
  if (!wmt3_resolve_sample_buffer(owner, samples, &buffer, &count))
    return NO;
  if (!wmt3_samples_active(samples))
    return YES;
  uint64_t first = samples->start_of_encoder_sample_index;
  uint64_t last = samples->end_of_encoder_sample_index;
  if (!wmt3_sample_index_valid(first, count) || !wmt3_sample_index_valid(last, count)) {
    wmt3_fail_buffer(owner, @"render timestamp sample index is outside the counter sample buffer");
    return NO;
  }
  if (first != (uint64_t)MTLCounterDontSample && last != (uint64_t)MTLCounterDontSample) {
    if (last < first) {
      wmt3_fail_buffer(owner, @"render timestamp sample range is reversed");
      return NO;
    }
    uint64_t span = last - first + 1;
    if (span == WMTRenderTimestampSamples) {
      attachment.startOfVertexSampleIndex = (NSUInteger)first;
      attachment.endOfVertexSampleIndex = (NSUInteger)(first + 1);
      attachment.startOfFragmentSampleIndex = (NSUInteger)(first + 2);
      attachment.endOfFragmentSampleIndex = (NSUInteger)last;
    } else if (span == WMTTimestampSamplesPerStage) {
      attachment.startOfFragmentSampleIndex = (NSUInteger)first;
      attachment.endOfFragmentSampleIndex = (NSUInteger)last;
    } else {
      wmt3_fail_buffer(owner, @"render timestamp sample range has an unsupported length");
      return NO;
    }
  } else if (first == (uint64_t)MTLCounterDontSample) {
    attachment.endOfFragmentSampleIndex = (NSUInteger)last;
  } else {
    attachment.startOfFragmentSampleIndex = (NSUInteger)first;
  }
  attachment.sampleBuffer = buffer;
  *sampled = YES;
  return YES;
}

static BOOL
wmt3_configure_encoder_samples(
    WMT3Buffer *owner, const struct WMTSampleBufferAttachmentInfo *samples,
    id<MTLCounterSampleBuffer> *buffer_out, NSUInteger *start_out, NSUInteger *end_out
) {
  *buffer_out = nil;
  *start_out = MTLCounterDontSample;
  *end_out = MTLCounterDontSample;
  id<MTLCounterSampleBuffer> buffer = nil;
  uint64_t count = 0;
  if (!wmt3_resolve_sample_buffer(owner, samples, &buffer, &count))
    return NO;
  if (!wmt3_samples_active(samples))
    return YES;
  uint64_t start = samples->start_of_encoder_sample_index;
  uint64_t end = samples->end_of_encoder_sample_index;
  if (!wmt3_sample_index_valid(start, count) || !wmt3_sample_index_valid(end, count)) {
    wmt3_fail_buffer(owner, @"encoder timestamp sample index is outside the counter sample buffer");
    return NO;
  }
  *buffer_out = buffer;
  *start_out = (NSUInteger)start;
  *end_out = (NSUInteger)end;
  return YES;
}

static void
wmt3_barrier_encoder(WMT3Encoder *state) {
  if (!state || !state->encoder)
    return;
  if (state->kind == WMT3EncoderKindRender) {
    MTLRenderStages stages = (MTLRenderStages)(WMTRenderStageVertex | WMTRenderStageFragment | WMTRenderStageObject |
                                               WMTRenderStageMesh | WMTRenderStageTile);
    [(id<MTLRenderCommandEncoder>)state->encoder
        memoryBarrierWithScope:(MTLBarrierScope)(MTLBarrierScopeBuffers | MTLBarrierScopeTextures)
                   afterStages:stages
                  beforeStages:stages];
  } else if (state->kind == WMT3EncoderKindCompute) {
    [(id<MTLComputeCommandEncoder>)state->encoder
        memoryBarrierWithScope:(MTLBarrierScope)(MTLBarrierScopeBuffers | MTLBarrierScopeTextures)];
  }
}

static void
wmt3_apply_aliases(WMT3Buffer *buffer) {
  if (!buffer || !buffer->order_aliases || !buffer->pass || !buffer->pass->encoder)
    return;
  if (buffer->pass->kind != WMT3EncoderKindRender && buffer->pass->kind != WMT3EncoderKindCompute)
    return;
  wmt3_barrier_encoder(buffer->pass);
  buffer->order_aliases = false;
}

static BOOL
wmt3_open_encoder(
    WMT3Encoder *state, WMT3EncoderKind kind, const struct WMTRenderPassInfo *render,
    const struct WMTSampleBufferAttachmentInfo *samples
) {
  if (!state || !state->owner || state->encoder)
    return NO;
  WMT3Buffer *owner = state->owner;
  if (owner->committed || owner->feedback.error)
    return NO;
  if (kind == WMT3EncoderKindRender && !render)
    return NO;

  id<MTLCommandEncoder> encoder = nil;
  BOOL sampled = NO;
  if (kind == WMT3EncoderKindRender) {
    MTLRenderPassDescriptor *descriptor = nil;
    BOOL temporary = NO;
    if ((render->tile_height && render->tile_width) || render->programmed_samples > 1) {
      descriptor = [[MTLRenderPassDescriptor alloc] init];
      if (!descriptor) {
        [owner failWithError:nil];
        return NO;
      }
      fill_render_pass(descriptor, render, (struct WMTRenderAttachments){0});
      temporary = YES;
    } else {
      if (!owner->render_desc)
        owner->render_desc = [[MTLRenderPassDescriptor alloc] init];
      if (!owner->render_desc) {
        [owner failWithError:nil];
        return NO;
      }
      descriptor = owner->render_desc;
      owner->attachments = fill_render_pass(descriptor, render, owner->attachments);
    }
    if (@available(macOS 26.0, *)) {
      descriptor.visibilityResultType =
          render->visibility_accumulate ? MTLVisibilityResultTypeAccumulate : MTLVisibilityResultTypeReset;
    }
    for (unsigned i = 0; i < sizeof(render->colors) / sizeof(render->colors[0]); i++) {
      if (render->colors[i].texture)
        wmt3_buffer_resident(owner, (id<MTLAllocation>)render->colors[i].texture);
      if (render->colors[i].resolve_texture)
        wmt3_buffer_resident(owner, (id<MTLAllocation>)render->colors[i].resolve_texture);
    }
    if (render->depth.texture)
      wmt3_buffer_resident(owner, (id<MTLAllocation>)render->depth.texture);
    if (render->stencil.texture)
      wmt3_buffer_resident(owner, (id<MTLAllocation>)render->stencil.texture);
    if (render->visibility_buffer)
      wmt3_buffer_resident(owner, (id<MTLAllocation>)render->visibility_buffer);
    if (owner->feedback.error) {
      if (temporary)
        [descriptor release];
      return NO;
    }
    BOOL sampled_pass = NO;
    if (!wmt3_configure_render_samples(owner, descriptor, samples, &sampled_pass)) {
      if (temporary)
        [descriptor release];
      return NO;
    }
    sampled = sampled_pass;
    encoder = [[owner->commandBuffer renderCommandEncoderWithDescriptor:descriptor] retain];
    if (temporary)
      [descriptor release];
  } else if (kind == WMT3EncoderKindCompute) {
    id<MTLCounterSampleBuffer> sample_buffer = nil;
    NSUInteger sample_start = MTLCounterDontSample, sample_end = MTLCounterDontSample;
    if (!wmt3_configure_encoder_samples(owner, samples, &sample_buffer, &sample_start, &sample_end))
      return NO;
    if (sample_buffer) {
      MTLComputePassDescriptor *pass_desc = [[MTLComputePassDescriptor alloc] init];
      if (!pass_desc) {
        [owner failWithError:nil];
        return NO;
      }
      pass_desc.dispatchType = MTLDispatchTypeSerial;
      pass_desc.sampleBufferAttachments[0].sampleBuffer = sample_buffer;
      pass_desc.sampleBufferAttachments[0].startOfEncoderSampleIndex = sample_start;
      pass_desc.sampleBufferAttachments[0].endOfEncoderSampleIndex = sample_end;
      encoder = [[owner->commandBuffer computeCommandEncoderWithDescriptor:pass_desc] retain];
      [pass_desc release];
    } else {
      encoder = [[owner->commandBuffer computeCommandEncoder] retain];
    }
    sampled = sample_buffer != nil;
  } else if (kind == WMT3EncoderKindBlit) {
    id<MTLCounterSampleBuffer> sample_buffer = nil;
    NSUInteger sample_start = MTLCounterDontSample, sample_end = MTLCounterDontSample;
    if (!wmt3_configure_encoder_samples(owner, samples, &sample_buffer, &sample_start, &sample_end))
      return NO;
    if (owner->order_aliases) {
      id<MTLComputeCommandEncoder> barrier = [[owner->commandBuffer computeCommandEncoder] retain];
      if (!barrier) {
        [owner failWithError:nil];
        return NO;
      }
      if (owner->fence)
        [barrier waitForFence:owner->fence];
      [barrier memoryBarrierWithScope:(MTLBarrierScope)(MTLBarrierScopeBuffers | MTLBarrierScopeTextures)];
      if (owner->fence)
        [barrier updateFence:owner->fence];
      [barrier endEncoding];
      [barrier release];
      owner->order_aliases = false;
    }
    if (sample_buffer) {
      MTLBlitPassDescriptor *pass_desc = [[MTLBlitPassDescriptor alloc] init];
      if (!pass_desc) {
        [owner failWithError:nil];
        return NO;
      }
      pass_desc.sampleBufferAttachments[0].sampleBuffer = sample_buffer;
      pass_desc.sampleBufferAttachments[0].startOfEncoderSampleIndex = sample_start;
      pass_desc.sampleBufferAttachments[0].endOfEncoderSampleIndex = sample_end;
      encoder = [[owner->commandBuffer blitCommandEncoderWithDescriptor:pass_desc] retain];
      [pass_desc release];
    } else {
      encoder = [[owner->commandBuffer blitCommandEncoder] retain];
    }
    sampled = sample_buffer != nil;
  } else {
    return NO;
  }
  if (!encoder) {
    [owner failWithError:nil];
    return NO;
  }
  state->encoder = encoder;
  state->kind = kind;
  state->failed = NO;
  state->render_drawn = NO;
  state->sampled = sampled;
  struct wmt3_buffer_state *buffer_state = owner->state;
  if (buffer_state)
    buffer_state->encoder_started = true;
  state->overlaps = NO;
  if (kind == WMT3EncoderKindRender) {
    owner->feedback.render_passes++;
  } else {
    if (owner->fence) {
      if (kind == WMT3EncoderKindCompute)
        [(id<MTLComputeCommandEncoder>)encoder waitForFence:owner->fence];
      else
        [(id<MTLBlitCommandEncoder>)encoder waitForFence:owner->fence];
    }
    owner->feedback.compute_passes++;
  }
  if (owner->order_aliases)
    wmt3_apply_aliases(owner);
  return YES;
}

void
wmt3_end_encoder(WMT3Encoder *state) {
  if (!state || !state->encoder)
    return;
  // an explicit compute update makes this pass independent of later passes on the buffer fence.
  id<MTLFence> fence = state->owner->fence;
  if (fence && !state->overlaps) {
    if (state->kind == WMT3EncoderKindCompute)
      [(id<MTLComputeCommandEncoder>)state->encoder updateFence:fence];
    else if (state->kind == WMT3EncoderKindBlit)
      [(id<MTLBlitCommandEncoder>)state->encoder updateFence:fence];
  }
  [state->encoder endEncoding];
  [state->encoder release];
  state->encoder = nil;
  state->sampled = NO;
}

WMT3Encoder *
wmt3_begin_encoder(
    WMT3Buffer *buffer, WMT3EncoderKind kind, const struct WMTRenderPassInfo *render,
    struct WMTSampleBufferAttachmentInfo *samples
) {
  if (!buffer || buffer->committed || buffer->feedback.error)
    return nil;
  BOOL sampled = wmt3_samples_active(samples);
  if (buffer->pass && buffer->pass->encoder) {
    if (kind == WMT3EncoderKindCompute && buffer->pass->kind == kind && !sampled && !buffer->pass->sampled) {
      if (buffer->order_aliases)
        wmt3_apply_aliases(buffer);
      else
        wmt3_barrier_encoder(buffer->pass);
      return buffer->pass;
    }
    wmt3_end_encoder(buffer->pass);
  }
  if (!buffer->pass) {
    buffer->pass = [[WMT3Encoder alloc] init];
    if (!buffer->pass) {
      [buffer failWithError:nil];
      return nil;
    }
    buffer->pass->owner = buffer;
  }
  buffer->pass->owner = buffer;
  if (!wmt3_open_encoder(buffer->pass, kind, render, samples))
    return nil;
  return buffer->pass;
}

void
wmt3_use_resource(
    WMT3Encoder *state, id<MTLResource> resource, enum WMTResourceUsage usage, enum WMTRenderStages stages
) {
  if (!state || !state->encoder || !resource)
    return;
  WMT3Buffer *owner = state->owner;
  if (owner)
    [owner addResidency:(id<MTLAllocation>)resource];
  MTLResourceUsage use = (MTLResourceUsage)usage;
  if (state->kind == WMT3EncoderKindRender) {
    [(id<MTLRenderCommandEncoder>)state->encoder
        useResource:resource
             usage:use
            stages:(MTLRenderStages)stages];
  } else if (state->kind == WMT3EncoderKindCompute) {
    [(id<MTLComputeCommandEncoder>)state->encoder useResource:resource usage:use];
  }
}

void
wmt3_buffer_resident(WMT3Buffer *buffer, id<MTLAllocation> allocation) {
  if (buffer && allocation)
    [buffer addResidency:allocation];
}

void
wmt3_buffer_transient(WMT3Buffer *buffer, id<MTLAllocation> allocation) {
  if (buffer && allocation)
    [buffer addResidency:allocation];
}

id<MTLBuffer>
wmt3_buffer_for_address(WMT3Encoder *state, uint64_t address, uint64_t *offset) {
  if (!state || !state->owner)
    return nil;
  id<MTLBuffer> buffer = nil;
  uint64_t relative = 0;
  if (!wmt3_resolve_address(state->owner->device, address, &buffer, &relative)) {
    state->failed = YES;
    [state->owner failWithError:nil];
    return nil;
  }
  if (offset)
    *offset = relative;
  return buffer;
}

obj_handle_t
wmt3_buffer_encoder(
    obj_handle_t buffer, enum WMTMetal4Stream kind, const struct WMTRenderPassInfo *render,
    struct WMTSampleBufferAttachmentInfo *samples
) {
  if (!wmt3_is_buffer(buffer))
    return 0;
  WMT3EncoderKind encoder_kind = kind == WMTMetal4Render   ? WMT3EncoderKindRender
                                 : kind == WMTMetal4Blit    ? WMT3EncoderKindBlit
                                                            : WMT3EncoderKindCompute;
  return (obj_handle_t)wmt3_begin_encoder((WMT3Buffer *)buffer, encoder_kind, render, samples);
}

void
wmt3_encoder_end(obj_handle_t encoder, BOOL segment) {
  if (!wmt3_is_encoder(encoder))
    return;
  WMT3Encoder *state = (WMT3Encoder *)encoder;
  // a compute segment lives on across encodeComputePass calls, as the native MTL4 wrapper's does; a sampled pass
  // ends at this pass boundary so its end sample does not include later work
  if (segment && state->kind == WMT3EncoderKindCompute && !state->sampled)
    return;
  wmt3_end_encoder(state);
}

void
wmt3_encoder_set_label(obj_handle_t encoder, obj_handle_t label) {
  if (!wmt3_is_encoder(encoder))
    return;
  WMT3Encoder *state = (WMT3Encoder *)encoder;
  if (state->encoder)
    [state->encoder setLabel:(NSString *)label];
}

void
wmt3_buffer_order_aliases(obj_handle_t buffer_handle) {
  if (!wmt3_is_buffer(buffer_handle))
    return;
  WMT3Buffer *buffer = (WMT3Buffer *)buffer_handle;
  buffer->order_aliases = YES;
  // an unsampled compute segment can still be open. order the first consumer, not the previous pass.
  if (buffer->pass && buffer->pass->encoder && buffer->pass->kind == WMT3EncoderKindRender)
    wmt3_apply_aliases(buffer);
}

void
wmt3_buffer_present(obj_handle_t buffer_handle, obj_handle_t drawable, double after) {
  if (!wmt3_is_buffer(buffer_handle))
    return;
  WMT3Buffer *buffer = (WMT3Buffer *)buffer_handle;
  id<MTLDrawable> next = drawable ? [(id<MTLDrawable>)drawable retain] : nil;
  [buffer->drawable release];
  buffer->drawable = next;
  buffer->present_after = after;
}

void
wmt3_buffer_wait_for_event(obj_handle_t buffer_handle, obj_handle_t event, uint64_t value) {
  if (!wmt3_is_buffer(buffer_handle))
    return;
  WMT3Buffer *buffer = (WMT3Buffer *)buffer_handle;
  if (!event)
    return;
  BOOL early = NO;
  @synchronized(buffer) {
    struct wmt3_buffer_state *st = buffer->state;
    if (!st || buffer->committed || buffer->feedback.error) {
      [buffer failWithError:nil];
      return;
    }
    early = !st->encoder_started;
    if (early)
      [buffer->commandBuffer encodeWaitForEvent:(id<MTLEvent>)event value:value];
  }
  if (!early) {
    // The buffer already has recorded encoders, so its wait must precede its commit on the queue.
    @autoreleasepool {
      id<MTLCommandBuffer> marker = [buffer->queue commandBuffer];
      if (marker) {
        [marker encodeWaitForEvent:(id<MTLEvent>)event value:value];
        [marker commit];
      }
    }
  }
}

static BOOL
wmt3_buffer_commit_internal(WMT3Buffer *buffer, obj_handle_t tiles_handle, BOOL present, BOOL signal) {
  if (!buffer)
    return NO;
  BOOL failed = NO;
  @synchronized(buffer) {
    if (buffer->committed)
      return NO;
    failed = buffer->feedback.error != 0;
    if (failed) {
      buffer->feedback.status = WMTCommandBufferStatusError;
      buffer->finished = YES;
    } else {
      buffer->feedback.status = WMTCommandBufferStatusCommitted;
    }
    buffer->committed = YES;
  }
  if (buffer->pass)
    wmt3_end_encoder(buffer->pass);
  WMT3Queue *queue = buffer->queue_owner;
  if (failed) {
    if (buffer->bindings.buffers == 0 && buffer->event)
      buffer->event.signaledValue = buffer->value;
    @synchronized(queue) {
      struct wmt3_queue_state *state = queue ? queue->state : NULL;
      if (state && state->current == buffer)
        state->current = nil;
    }
    return NO;
  }

  if (buffer->drawable) {
    id<MTLTexture> texture = [(id<CAMetalDrawable>)buffer->drawable texture];
    if (texture)
      [buffer addResidency:(id<MTLAllocation>)texture];
    if (buffer->feedback.error) {
      @synchronized(buffer) {
        buffer->feedback.status = WMTCommandBufferStatusError;
        buffer->finished = YES;
      }
      return NO;
    }
  }

  struct wmt3_buffer_state *st = buffer->state;
  if (buffer->residency) {
    BOOL changed = NO;
    if (st) {
      @synchronized(buffer) {
        if (st->pending_count) {
          [buffer->residency addAllocations:(const id<MTLAllocation> *)st->pending count:st->pending_count];
          st->pending_count = 0;
          changed = YES;
        }
      }
    }
    if (changed)
      [buffer->residency commit];
    id<MTLResidencySet> sets[2];
    NSUInteger count = 0;
    sets[count++] = buffer->residency;
    if (tiles_handle)
      sets[count++] = (id<MTLResidencySet>)tiles_handle;
    if (count == 1)
      [buffer->commandBuffer useResidencySet:sets[0]];
    else
      [buffer->commandBuffer useResidencySets:sets count:count];
  } else if (tiles_handle) {
    [buffer->commandBuffer useResidencySet:(id<MTLResidencySet>)tiles_handle];
  }

  if ((signal || present) && buffer->event)
    [buffer->commandBuffer encodeSignalEvent:(id<MTLEvent>)buffer->event value:buffer->value];
  if (buffer->drawable) {
    if (buffer->present_after > 0)
      [buffer->commandBuffer presentDrawable:buffer->drawable afterMinimumDuration:buffer->present_after];
    else
      [buffer->commandBuffer presentDrawable:buffer->drawable];
  }

  [buffer retain];
  [buffer->commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
    BOOL failed = completed.status == MTLCommandBufferStatusError || completed.error != nil;
    @synchronized(buffer) {
      if (!buffer->feedback.error && (completed.error || failed)) {
        NSError *error = completed.error ? completed.error
                                         : [NSError errorWithDomain:WMT3_ERROR_DOMAIN code:1 userInfo:nil];
        buffer->feedback.error = (obj_handle_t)[error retain];
      }
      buffer->feedback.gpu_start = completed.GPUStartTime * 1000000000.0;
      buffer->feedback.gpu_end = completed.GPUEndTime * 1000000000.0;
      buffer->feedback.status = failed ? WMTCommandBufferStatusError : WMTCommandBufferStatusCompleted;
      buffer->finished = YES;
    }
    if (failed && buffer->bindings.buffers == 0 && buffer->event)
      buffer->event.signaledValue = buffer->value;
    @synchronized(queue) {
      struct wmt3_queue_state *state = queue ? queue->state : NULL;
      if (state) {
        state->received++;
        if (failed)
          state->errors++;
      }
    }
    [buffer release];
  }];
  @synchronized(queue) {
    struct wmt3_queue_state *state = queue ? queue->state : NULL;
    if (state && state->current == buffer)
      state->current = nil;
  }
  [buffer->commandBuffer commit];
  return YES;
}

void
wmt3_buffer_commit(obj_handle_t buffer, obj_handle_t tiles, BOOL present) {
  if (!wmt3_is_buffer(buffer))
    return;
  wmt3_buffer_commit_internal((WMT3Buffer *)buffer, tiles, present, present);
}

void
wmt3_buffer_commit_and_signal(obj_handle_t buffer) {
  if (!wmt3_is_buffer(buffer))
    return;
  wmt3_buffer_commit_internal((WMT3Buffer *)buffer, 0, NO, YES);
}

struct WMTMetal4Segment
wmt3_buffer_commit_segment(obj_handle_t buffer_handle) {
  struct WMTMetal4Segment segment = {0, 0};
  if (!wmt3_is_buffer(buffer_handle))
    return segment;
  WMT3Buffer *buffer = (WMT3Buffer *)buffer_handle;
  BOOL committed = wmt3_buffer_commit_internal(buffer, 0, NO, NO);
  segment.committed = committed ? 1 : 0;
  if (buffer->queue_owner) {
    WMT3Buffer *next = wmt3_buffer_alloc(
        buffer->queue_owner, (obj_handle_t)buffer->fence, (obj_handle_t)buffer->event, buffer->value,
        buffer->bindings, NO
    );
    segment.next = (obj_handle_t)next;
  }
  return segment;
}

struct WMTMetal4Feedback
wmt3_buffer_feedback(obj_handle_t buffer_handle) {
  struct WMTMetal4Feedback ret = {0};
  if (!wmt3_is_buffer(buffer_handle))
    return ret;
  WMT3Buffer *buffer = (WMT3Buffer *)buffer_handle;
  @synchronized(buffer) {
    ret = buffer->feedback;
  }
  return ret;
}

void
wmt3_buffer_wait_until_completed(obj_handle_t buffer_handle) {
  if (!wmt3_is_buffer(buffer_handle))
    return;
  WMT3Buffer *buffer = (WMT3Buffer *)buffer_handle;
  [buffer->commandBuffer waitUntilCompleted];
}

void
wmt3_buffer_wait_for_gpu(obj_handle_t buffer_handle) {
  if (!wmt3_is_buffer(buffer_handle))
    return;
  WMT3Buffer *buffer = (WMT3Buffer *)buffer_handle;
  if (!buffer->event || !buffer->value) {
    [buffer->commandBuffer waitUntilCompleted];
    return;
  }
  for (;;) {
    BOOL failed = NO;
    @synchronized(buffer) {
      failed = buffer->finished && buffer->feedback.error != nil;
    }
    if (failed)
      break;
    if ([buffer->event waitUntilSignaledValue:buffer->value timeoutMS:1])
      return;
  }
  [buffer->commandBuffer waitUntilCompleted];
}

static void
wmt3_close_nonrender_encoder(WMT3Buffer *buffer) {
  if (buffer->pass && buffer->pass->encoder && buffer->pass->kind != WMT3EncoderKindRender)
    wmt3_end_encoder(buffer->pass);
}

void
wmt3_command_buffer_push_debug_group(obj_handle_t cmdbuf, obj_handle_t name) {
  if (!wmt3_is_buffer(cmdbuf))
    return;
  WMT3Buffer *buffer = (WMT3Buffer *)cmdbuf;
  if (buffer->committed)
    return;
  wmt3_close_nonrender_encoder(buffer);
  [buffer->commandBuffer pushDebugGroup:(NSString *)name];
}

void
wmt3_command_buffer_pop_debug_group(obj_handle_t cmdbuf) {
  if (!wmt3_is_buffer(cmdbuf))
    return;
  WMT3Buffer *buffer = (WMT3Buffer *)cmdbuf;
  if (buffer->committed)
    return;
  wmt3_close_nonrender_encoder(buffer);
  [buffer->commandBuffer popDebugGroup];
}

id<MTLCommandBuffer>
wmt3_scaling_commands(obj_handle_t cmdbuf, const obj_handle_t *textures, unsigned count) {
  if (!wmt3_is_buffer(cmdbuf))
    return nil;
  WMT3Buffer *buffer = (WMT3Buffer *)cmdbuf;
  if (buffer->pass)
    wmt3_end_encoder(buffer->pass);
  for (unsigned i = 0; i < count; i++) {
    if (textures[i])
      [buffer addResidency:(id<MTLAllocation>)textures[i]];
  }
  return buffer->commandBuffer;
}
