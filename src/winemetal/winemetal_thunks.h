
#ifndef __WINEMETAL_THUNKS_H
#define __WINEMETAL_THUNKS_H

#include "winemetal.h"

#pragma pack(push, 8)

struct unixcall_dispatchdata_bytes {
  obj_handle_t data;
  struct WMTMemoryPointer buffer;
  uint64_t size;
  uint64_t ret;
};

STATIC_ASSERT(sizeof(struct unixcall_dispatchdata_bytes) ==
              sizeof(obj_handle_t) + sizeof(struct WMTMemoryPointer) + 2 * sizeof(uint64_t));

struct unixcall_generic_uint64_ret {
  uint64_t ret;
};

struct unixcall_generic_obj_ret {
  obj_handle_t ret;
};

struct unixcall_generic_obj_noret {
  obj_handle_t handle;
};

struct unixcall_generic_obj_obj_ret {
  obj_handle_t handle;
  obj_handle_t ret;
};

struct unixcall_generic_obj_uint64_obj_ret {
  obj_handle_t handle;
  uint64_t arg;
  obj_handle_t ret;
};

struct unixcall_generic_obj_uint64_ret {
  obj_handle_t handle;
  uint64_t ret;
};

struct unixcall_generic_obj_segment_ret {
  obj_handle_t handle;
  struct WMTMetal4Segment ret;
};
STATIC_ASSERT(sizeof(struct unixcall_generic_obj_segment_ret) == 24);

struct unixcall_sparse_tile_size {
  obj_handle_t device;
  uint32_t type;
  uint32_t format;
  uint32_t sample_count;
  uint32_t page_size;
  struct WMTSize ret;
};

struct unixcall_new_placement_sparse_buffer {
  obj_handle_t device;
  uint64_t length;
  uint64_t options;
  uint64_t page_size;
  obj_handle_t ret;
  uint64_t gpu_address;
};

struct unixcall_sparse_tail {
  obj_handle_t texture;
  uint64_t first_mip;
  uint64_t bytes;
};

struct unixcall_sparse_tail_holds {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  uint32_t block_width;
  uint32_t block_height;
  uint32_t block_bytes;
  uint32_t ret;
  uint64_t first_mip;
  uint64_t bytes;
};

struct unixcall_mtl4_mappings {
  obj_handle_t queue;
  obj_handle_t resource;
  obj_handle_t other; // the heap, or the copy's destination
  uint64_t texture;
  struct WMTMemoryPointer operations;
  uint64_t count;
};

struct unixcall_mtl4_event {
  obj_handle_t queue;
  obj_handle_t event;
  uint64_t value;
  uint64_t wait;
};

struct unixcall_mtldevice_sampletimestamps {
  obj_handle_t device;
  uint64_t cpu_timestamp;
  uint64_t gpu_timestamp;
};

struct unixcall_generic_obj_uint64_noret {
  obj_handle_t handle;
  uint64_t arg;
};

struct unixcall_generic_obj_ptr_noret {
  obj_handle_t handle;
  struct WMTMemoryPointer arg;
};

struct unixcall_generic_obj_constptr_noret {
  obj_handle_t handle;
  struct WMTConstMemoryPointer arg;
};

struct unixcall_generic_obj_constptr_uint64_obj_ret {
  obj_handle_t handle;
  struct WMTConstMemoryPointer bytes;
  uint64_t length;
  obj_handle_t ret;
};

struct unixcall_generic_obj_obj_uint64_noret {
  obj_handle_t handle;
  obj_handle_t arg0;
  uint64_t arg1;
};

struct unixcall_generic_obj_uint64_uint64_ret {
  obj_handle_t handle;
  uint64_t arg;
  uint64_t ret;
};

struct unixcall_nsstring_getcstring {
  obj_handle_t str;
  uint64_t buffer_ptr;
  uint64_t max_length;
  enum WMTStringEncoding encoding;
  uint32_t ret;
};

struct unixcall_mtldevice_newbuffer {
  obj_handle_t device;
  struct WMTMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtldevice_newsamplerstate {
  obj_handle_t device;
  struct WMTMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtldevice_newdepthstencilstate {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtldevice_newtexture {
  obj_handle_t device;
  struct WMTMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtlbuffer_newtexture {
  obj_handle_t buffer;
  struct WMTMemoryPointer info;
  uint64_t offset;
  uint64_t bytes_per_row;
  obj_handle_t ret;
};

struct unixcall_mtltexture_newtextureview {
  obj_handle_t texture;
  enum WMTPixelFormat format;
  enum WMTTextureType texture_type;
  uint16_t level_start;
  uint16_t level_count;
  uint16_t slice_start;
  uint16_t slice_count;
  struct WMTTextureSwizzleChannels swizzle;
  obj_handle_t ret;
  uint64_t gpu_resource_id;
};

struct unixcall_mtldevice_newlibrary {
  obj_handle_t device;
  obj_handle_t data;
  obj_handle_t ret_error;
  obj_handle_t ret_library;
};

struct unixcall_mtldevice_newlibrarywithsource {
  obj_handle_t device;
  struct WMTConstMemoryPointer source;
  uint64_t length;
  obj_handle_t ret_error;
  obj_handle_t ret_library;
};

struct unixcall_mtldevice_newcomputepso {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret_error;
  obj_handle_t ret_pso;
};

struct unixcall_mtldevice_newrenderpso {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret_error;
  obj_handle_t ret_pso;
};

struct unixcall_mtldevice_newmeshrenderpso {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret_error;
  obj_handle_t ret_pso;
};

struct unixcall_generic_obj_cmd_noret {
  obj_handle_t encoder;
  struct WMTConstMemoryPointer cmd_head;
};

struct unixcall_mtltexture_replaceregion {
  obj_handle_t texture;
  struct WMTOrigin origin;
  struct WMTSize size;
  uint64_t level;
  uint64_t slice;
  struct WMTMemoryPointer data;
  uint64_t bytes_per_row;
  uint64_t bytes_per_image;
};

struct unixcall_generic_obj_obj_noret {
  obj_handle_t handle;
  obj_handle_t arg;
};

struct unixcall_generic_obj_obj_obj_noret {
  obj_handle_t handle;
  obj_handle_t arg0;
  obj_handle_t arg1;
};

struct unixcall_generic_obj_obj_obj_uint64_ret {
  obj_handle_t handle;
  obj_handle_t arg0;
  obj_handle_t arg1;
  uint64_t ret;
};

struct unixcall_generic_obj_obj_double_noret {
  obj_handle_t handle;
  obj_handle_t arg0;
  double arg1;
};

struct unixcall_mtlcapturemanager_startcapture {
  obj_handle_t capture_manager;
  struct WMTMemoryPointer info;
  bool ret;
};

struct unixcall_mtldevice_newfxtemporalscaler {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtldevice_fxtemporalscalersupport {
  obj_handle_t device;
  struct WMTFXTemporalScalerSupport support;
};

struct unixcall_mtldevice_newfxspatialscaler {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtlcommandbuffer_temporal_scale {
  obj_handle_t cmdbuf;
  obj_handle_t scaler;
  obj_handle_t color;
  obj_handle_t output;
  obj_handle_t depth;
  obj_handle_t motion;
  obj_handle_t exposure;
  obj_handle_t reactive;
  obj_handle_t fence;
  struct WMTConstMemoryPointer props;
};

struct unixcall_mtlcommandbuffer_spatial_scale {
  obj_handle_t cmdbuf;
  obj_handle_t scaler;
  obj_handle_t color;
  obj_handle_t output;
  obj_handle_t fence;
  uint32_t content_width;
  uint32_t content_height;
};

struct unixcall_mtldevice_newfxdenoisedscaler {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret;
  bool metal4;
};

struct unixcall_mtlcommandbuffer_denoised_scale {
  obj_handle_t cmdbuf;
  obj_handle_t scaler;
  struct WMTConstMemoryPointer args;
  bool metal4;
};

struct unixcall_mtldevice_newfxframeinterpolator {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret;
  bool metal4;
};

struct unixcall_mtlcommandbuffer_frame_interpolate {
  obj_handle_t cmdbuf;
  obj_handle_t interpolator;
  struct WMTConstMemoryPointer args;
  bool metal4;
};

struct unixcall_nsstring_string {
  struct WMTConstMemoryPointer buffer_ptr;
  enum WMTStringEncoding encoding;
  obj_handle_t ret;
};

struct unixcall_create_metal_view_from_hwnd {
  uint64_t hwnd;
  struct WMTWindowPlacement placement;
  obj_handle_t device;
  obj_handle_t ret_view;
  obj_handle_t ret_layer;
};

struct unixcall_metal_view_set_placement {
  obj_handle_t view;
  struct WMTWindowPlacement placement;
  uint8_t ret;
};

struct unixcall_metal_view_is_occluded {
  obj_handle_t view;
  uint8_t ret;
};

struct unixcall_metal_view_wait_visible {
  obj_handle_t view;
  uint32_t timeout_ms;
  uint8_t ret;
};

struct unixcall_enumerate {
  obj_handle_t enumerable;
  uint64_t start;
  uint64_t buffer_size;
  struct WMTMemoryPointer buffer;
  uint64_t ret_read;
};

struct unixcall_mtllibrary_newfunction_with_constants {
  obj_handle_t library;
  struct WMTConstMemoryPointer name;
  struct WMTConstMemoryPointer constants;
  uint64_t num_constants;
  obj_handle_t ret;
  obj_handle_t ret_error;
};

struct unixcall_query_display_setting {
  uint64_t display_id;
  enum WMTColorSpace colorspace;
  struct WMTMemoryPointer hdr_metadata;
  bool ret;
};

struct unixcall_update_display_setting {
  uint64_t display_id;
  enum WMTColorSpace colorspace;
  struct WMTConstMemoryPointer hdr_metadata;
};

struct unixcall_query_display_setting_for_layer {
  obj_handle_t layer;
  uint64_t version;
  enum WMTColorSpace colorspace;
  struct WMTMemoryPointer hdr_metadata;
  struct WMTEDRValue edr_value;
};

struct unixcall_mtlbuffer_updatecontents {
  obj_handle_t buffer;
  uint64_t offset;
  struct WMTConstMemoryPointer data;
  uint64_t length;
};

struct unixcall_mtlsharedevent_setevent {
  obj_handle_t shared_event;
  obj_handle_t event_handle;
  obj_handle_t shared_event_listener;
  uint64_t value;
  uint64_t reference;
};

struct unixcall_mtlsharedevent_createmachport {
  obj_handle_t event;
  uint32_t ret_mach_port;
};

struct unixcall_mtldevice_newsharedeventwithmachport {
  obj_handle_t device;
  uint32_t mach_port;
  obj_handle_t ret_event;
};

struct unixcall_get_os_version {
  uint64_t ret_major;
  uint64_t ret_minor;
  uint64_t ret_patch;
};

struct unixcall_get_memory_state {
  uint64_t ret_pressure;  // kern.memorystatus_vm_pressure_level: 1 normal, 2 warning, 4 critical
  uint64_t ret_available; // free (including speculative), inactive and purgeable pages, in bytes
};

struct unixcall_set_thread_qos {
  uint32_t level; // 0 background, 1 utility, 2 user-initiated, 3 user-interactive
  uint32_t ret;
};

struct unixcall_mtldevice_newbinaryarchive {
  obj_handle_t device;
  struct WMTConstMemoryPointer url;
  obj_handle_t ret_archive;
  obj_handle_t ret_error;
};

struct unixcall_mtlbinaryarchive_serialize {
  obj_handle_t archive;
  struct WMTConstMemoryPointer url;
  obj_handle_t ret_error;
};

struct unixcall_cache_alloc_init {
  struct WMTConstMemoryPointer path;
  uint64_t version;
  obj_handle_t ret_cache;
};

struct unixcall_cache_get {
  obj_handle_t cache;
  struct WMTConstMemoryPointer key;
  uint64_t key_length;
  obj_handle_t ret_data;
};

struct unixcall_generic_index_archive {
  obj_handle_t writer;
  struct WMTConstMemoryPointer keys;
  uint64_t stride, count, file;
};

struct unixcall_cache_set {
  obj_handle_t cache;
  struct WMTConstMemoryPointer key;
  uint64_t key_length;
  obj_handle_t value_data;
};

struct unixcall_remove_other_versions {
  struct WMTConstMemoryPointer stem, kept;
  obj_handle_t ret_archives;
};

struct unixcall_setmetalcachepath {
  struct WMTConstMemoryPointer path;
  uint64_t ret_success;
};

struct unixcall_bootstrap {
  obj_handle_t object;
  char name[128];
  uint32_t mach_port;
  uint32_t reserved;
};

struct unixcall_mtlsharedevent_waituntilsignaledvalue {
  obj_handle_t event;
  uint64_t value;
  uint64_t timeout_ms;
  bool ret_timeout;
};

struct unixcall_mtlcountersamplebuffer_newtimestampbuffer {
  obj_handle_t device;
  uint32_t sample_count;
  uint32_t shared;
  obj_handle_t ret;
};

struct unixcall_mtlcountersamplebuffer_resolvecounterrange {
  obj_handle_t sample_buffer;
  uint32_t start;
  uint32_t len;
  struct WMTMemoryPointer data_out;
  uint64_t data_length;
};

struct unixcall_mtlcommandbuffer_blitcommandencoderwithsamplebuffers {
  obj_handle_t cmdbuf;
  struct WMTMemoryPointer attachments;
  uint64_t num_attachments;
  obj_handle_t ret;
};

struct unixcall_mtldevice_newresidencyset {
  obj_handle_t device;
  uint64_t init_capacity;
  obj_handle_t ret_error;
  obj_handle_t ret_set;
};

struct unixcall_mtlresidencyset_addallocations {
  obj_handle_t set;
  struct WMTConstMemoryPointer allocations;
  uint64_t count;
};

struct unixcall_mtldevice_newheap {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret;
};

struct unixcall_mtldevice_heapbuffersizeandalign {
  obj_handle_t device;
  uint64_t length;
  enum WMTResourceOptions options;
  struct WMTSizeAndAlign ret;
};

struct unixcall_mtldevice_heaptexturesizeandalign {
  obj_handle_t device;
  struct WMTMemoryPointer info;
  struct WMTSizeAndAlign ret;
};

struct unixcall_mtlheap_newbuffer {
  obj_handle_t heap;
  struct WMTMemoryPointer info;
  uint64_t offset;
  obj_handle_t ret;
};

struct unixcall_mtlheap_newtexture {
  obj_handle_t heap;
  struct WMTMemoryPointer info;
  uint64_t offset;
  obj_handle_t ret;
};

struct unixcall_mtldevice_newicb {
  obj_handle_t device;
  struct WMTMemoryPointer info;
  uint64_t max_count;
  uint64_t options;
  obj_handle_t ret;
};

struct unixcall_mtldevice_accelerationstructuresizes {
  obj_handle_t device;
  struct WMTMemoryPointer info;
};

struct unixcall_mtldevice_newaccelerationstructure {
  obj_handle_t device;
  uint64_t size;
  uint64_t ret_gpu_resource_id;
  obj_handle_t ret;
};

struct unixcall_mtldevice_newlinkedcomputepso {
  obj_handle_t device;
  struct WMTConstMemoryPointer info;
  obj_handle_t ret_error;
  obj_handle_t ret_pso;
};

struct unixcall_mtlcomputepso_newvisiblefunctiontable {
  obj_handle_t pso;
  struct WMTConstMemoryPointer functions;
  uint64_t function_count;
  obj_handle_t ret;
};

struct unixcall_mtlcommandbuffer_sampledcommandencoder {
  obj_handle_t cmdbuf;
  struct WMTConstMemoryPointer samples, render_info;
  obj_handle_t ret;
  enum WMTSampledEncoder type;
};
struct unixcall_wmtgpu_statistics {
  obj_handle_t device;
  struct WMTMemoryPointer buffer;
  uint64_t size;
  uint64_t ret;
};

struct unixcall_wmtdiag_write {
  struct WMTConstMemoryPointer directory, lines;
  uint64_t length;
  uint32_t ret;
};

struct unixcall_wmttrace_write {
  struct WMTConstMemoryPointer directory, lines;
  uint64_t length;
  uint32_t encoder_errors, memory_samples;
  uint32_t ret;
};

struct unixcall_wmtflight_write {
  struct WMTConstMemoryPointer reason, directory, executable, records;
  uint64_t count, frequency, now, lost, overwritten;
};
struct unixcall_metal4_new {
  obj_handle_t queue, fence, event;
  uint64_t value;
  struct WMTMetal4BindingLayout bindings;
  obj_handle_t ret;
};
struct unixcall_metal4_encoder {
  obj_handle_t buffer;
  struct WMTConstMemoryPointer render;
  struct WMTMemoryPointer samples;
  uint64_t kind;
  obj_handle_t ret;
};
struct unixcall_metal4_commands {
  obj_handle_t encoder;
  struct WMTConstMemoryPointer head;
  uint64_t kind;
};
struct unixcall_metal4_feedback {
  obj_handle_t buffer;
  struct WMTMetal4Feedback ret;
};
struct unixcall_metal4_queue_feedback {
  obj_handle_t queue;
  struct WMTMetal4QueueFeedback ret;
};

STATIC_ASSERT(sizeof(struct unixcall_metal4_new) == 56);
struct unixcall_generic_metal4_render_pass {
  obj_handle_t buffer;
  struct WMTConstMemoryPointer render;
  struct WMTMemoryPointer samples;
  struct WMTConstMemoryPointer commands;
  obj_handle_t update;
};
struct unixcall_metal4_compute_pass {
  obj_handle_t buffer;
  struct WMTMemoryPointer samples;
  struct WMTConstMemoryPointer heads;
  struct WMTConstMemoryPointer kinds;
  uint32_t count;
  uint32_t segment;
};

STATIC_ASSERT(sizeof(struct unixcall_metal4_encoder) == 40);
STATIC_ASSERT(sizeof(struct unixcall_generic_metal4_render_pass) == 40);
STATIC_ASSERT(sizeof(struct unixcall_metal4_compute_pass) == 40);
STATIC_ASSERT(sizeof(struct unixcall_metal4_commands) == 24);
STATIC_ASSERT(sizeof(struct unixcall_metal4_feedback) == 48);
STATIC_ASSERT(sizeof(struct unixcall_metal4_queue_feedback) == 24);

#pragma pack(pop)

#endif
