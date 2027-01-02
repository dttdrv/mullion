#ifndef __WINEMETAL_METAL3_INTERNAL_H
#define __WINEMETAL_METAL3_INTERNAL_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "bridge_internal.h"

/* The private boundary between the host/queue/buffer side (metal) and the Metal 3 stream reader (traces). */
typedef enum WMT3EncoderKind : unsigned {
  WMT3EncoderKindRender = 0,
  WMT3EncoderKindCompute = 1,
  WMT3EncoderKindBlit = 2,
} WMT3EncoderKind;

@class WMT3Queue, WMT3Buffer, WMT3Encoder;

@interface WMT3Queue : NSObject {
@public
  id<MTLDevice> device;
  id<MTLCommandQueue> queue;
  void *state;
}
@end

@interface WMT3Encoder : NSObject {
@public
  WMT3Buffer *owner; // the buffer retains its encoder; the encoder never retains the buffer
  id<MTLCommandEncoder> encoder;
  WMT3EncoderKind kind;
  MTLSize threadgroup;
  BOOL failed;
  BOOL render_drawn;
  BOOL sampled;
  BOOL overlaps;
}
- (void)setLabel:(NSString *)label;
@end

/* metal 3 timestamp source: the shared counter sample buffer and its sample capacity */
@interface WMT3Buffer : NSObject {
@public
  id<MTLDevice> device;
  WMT3Queue *queue_owner;
  id<MTLCommandQueue> queue;
  id<MTLCommandBuffer> commandBuffer;
  id<MTLResidencySet> residency;
  id<MTLFence> fence;
  id<MTLSharedEvent> event;
  uint64_t value;
  struct WMTMetal4BindingLayout bindings;
  struct WMTMetal4Feedback feedback;
  id<MTLDrawable> drawable;
  double present_after;
  WMT3Encoder *pass;
  MTLRenderPassDescriptor *render_desc;
  struct WMTRenderAttachments attachments;
  BOOL order_aliases;
  BOOL finished;
  BOOL committed;
  void *state;
}
- (BOOL)addResidency:(id<MTLAllocation>)allocation;
- (void)failWithError:(NSError *)error;
@end

// Backend selection. `wmt_uses_metal3` is true for a device without native Metal 4 (macOS 15).
static inline bool
wmt_legacy_host(void) {
  if (@available(macOS 26.0, *))
    return false;
  return true;
}

BOOL wmt3_is_queue(obj_handle_t handle);
BOOL wmt3_is_buffer(obj_handle_t handle);
BOOL wmt3_is_encoder(obj_handle_t handle);

obj_handle_t wmt3_counter_heap_new(id<MTLDevice> device, uint64_t count);
uint64_t wmt3_timestamp_frequency(id<MTLDevice> device);

// Metal-owned boundaries and lifetime helpers.
WMT3Encoder *wmt3_begin_encoder(
    WMT3Buffer *buffer, WMT3EncoderKind kind, const struct WMTRenderPassInfo *render,
    struct WMTSampleBufferAttachmentInfo *samples
);
void wmt3_end_encoder(WMT3Encoder *state);
void wmt3_use_resource(
    WMT3Encoder *state, id<MTLResource> resource, enum WMTResourceUsage usage, enum WMTRenderStages stages
);
void wmt3_buffer_resident(WMT3Buffer *buffer, id<MTLAllocation> allocation);
void wmt3_buffer_transient(WMT3Buffer *buffer, id<MTLAllocation> allocation);
BOOL wmt3_resolve_address(
    id<MTLDevice> device, uint64_t address, id<MTLBuffer> *buffer, uint64_t *offset
);
id<MTLBuffer> wmt3_buffer_for_address(WMT3Encoder *state, uint64_t address, uint64_t *offset);
void wmt3_track_buffer(id<MTLBuffer> buffer);

// Queue/buffer bridge entry implementations used by the dispatchers in metal_device.c/metal_encoders.c.
obj_handle_t wmt3_queue_new(id<MTLDevice> device);
void wmt3_queue_event(WMT3Queue *queue, id event, uint64_t value, BOOL wait);
void wmt3_queue_add_residency(WMT3Queue *queue, id<MTLResidencySet> set);
void wmt3_queue_remove_residency(WMT3Queue *queue, id<MTLResidencySet> set);
void wmt3_queue_age_pools(WMT3Queue *queue, BOOL drain);
struct WMTMetal4QueueFeedback wmt3_queue_feedback(WMT3Queue *queue);
obj_handle_t wmt3_buffer_new(
    obj_handle_t queue, obj_handle_t fence, obj_handle_t event, uint64_t value,
    struct WMTMetal4BindingLayout bindings
);
obj_handle_t wmt3_buffer_encoder(
    obj_handle_t buffer, enum WMTMetal4Stream kind, const struct WMTRenderPassInfo *render,
    struct WMTSampleBufferAttachmentInfo *samples
);
void wmt3_encoder_end(obj_handle_t encoder, BOOL segment);
void wmt3_encoder_set_label(obj_handle_t encoder, obj_handle_t label);
void wmt3_buffer_order_aliases(obj_handle_t buffer);
void wmt3_buffer_present(obj_handle_t buffer, obj_handle_t drawable, double after);
void wmt3_buffer_wait_for_event(obj_handle_t buffer, obj_handle_t event, uint64_t value);
void wmt3_buffer_commit(obj_handle_t buffer, obj_handle_t tiles, BOOL present);
void wmt3_buffer_commit_and_signal(obj_handle_t buffer);
struct WMTMetal4Segment wmt3_buffer_commit_segment(obj_handle_t buffer);
struct WMTMetal4Feedback wmt3_buffer_feedback(obj_handle_t buffer);
void wmt3_buffer_wait_until_completed(obj_handle_t buffer);
void wmt3_buffer_wait_for_gpu(obj_handle_t buffer);
void wmt3_command_buffer_push_debug_group(obj_handle_t cmdbuf, obj_handle_t name);
void wmt3_command_buffer_pop_debug_group(obj_handle_t cmdbuf);
id<MTLCommandBuffer> wmt3_scaling_commands(obj_handle_t cmdbuf, const obj_handle_t *textures, unsigned count);

/* Traces-owned stream reader. It encodes one current wmtcmd_* list into state->encoder; the encoder
 * is already of the kind matching `stream` (render -> MTLRenderCommandEncoder, compute ->
 * MTLComputeCommandEncoder, blit -> MTLBlitCommandEncoder). */
void wmt3_encode_stream(WMT3Encoder *state, enum WMTMetal4Stream stream, const struct wmtcmd_base *head);
/* Encode a compute fence-op list on the active compute or blit encoder; NO when head is not only fence ops. */

#define WMT3_ERROR_DOMAIN @"MullionMetal3ErrorDomain"

#endif
