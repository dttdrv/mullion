#pragma once

#include "./winemetal.h"
#include <array>
#include <cstddef>
#include <string>
#include <cstring>
#include <vector>

namespace WMT {

class String;

class Object {
public:
  obj_handle_t handle;

  Object() {
    handle = NULL_OBJECT_HANDLE;
  }

  Object(obj_handle_t h) {
    handle = h;
  }

  void
  retain() {
    NSObject_retain(handle);
  }

  void
  release() {
    NSObject_release(handle);
  }

  String description();

  bool
  operator==(std::nullptr_t) const {
    return handle == 0;
  }
  bool
  operator!=(std::nullptr_t) const {
    return handle != 0;
  }
  bool
  operator==(Object obj) const {
    return handle == obj.handle;
  }
  bool
  operator!=(Object obj) const {
    return handle != obj.handle;
  }

  operator bool() const {
    return handle != 0;
  }

  operator obj_handle_t() const {
    return handle;
  }
};

template <typename Class> class Reference : public Class {
public:
  Reference() {
    this->handle = NULL_OBJECT_HANDLE;
  }
  Reference(const Reference &copy) {
    this->handle = copy.handle;
    this->retain();
  }
  Reference(Reference &&move) noexcept {
    this->handle = move.handle;
    move.handle = NULL_OBJECT_HANDLE;
  }
  Reference(Class non_retained) {
    this->handle = non_retained.handle;
    this->retain();
  }
  Reference(obj_handle_t retained) {
    this->handle = retained;
  }

  Reference &
  operator=(const Reference &copy) {
    if (this->handle == copy.handle)
      return *this;
    if (this->handle != NULL_OBJECT_HANDLE)
      this->release();
    this->handle = copy.handle;
    this->retain();
    return *this;
  }
  Reference &
  operator=(Class non_retained) {
    if (this->handle == non_retained.handle)
      return *this;
    if (this->handle != NULL_OBJECT_HANDLE)
      this->release();
    this->handle = non_retained.handle;
    this->retain();
    return *this;
  }
  Reference &
  operator=(Reference &&move) noexcept {
    if (this == &move)
      return *this;
    if (this->handle != NULL_OBJECT_HANDLE)
      this->release();
    this->handle = move.handle;
    move.handle = NULL_OBJECT_HANDLE;
    return *this;
  }
  Reference &
  operator=(std::nullptr_t) {
    if (this->handle != NULL_OBJECT_HANDLE)
      this->release();
    this->handle = NULL_OBJECT_HANDLE;
    return *this;
  }

  ~Reference() {
    if (this->handle == NULL_OBJECT_HANDLE)
      return;
    this->release();
    this->handle = NULL_OBJECT_HANDLE;
  }

  // where a call puts an object it gives to the caller, as every call gives its error (retained: winemetal_unix.c).
  // what was held is released first
  obj_handle_t *
  out() {
    *this = nullptr;
    return &this->handle;
  }
};

template <typename Class> class Array : public Object {
public:
  uint64_t
  count() const {
    return NSArray_count(handle);
  }

  Class
  object(uint64_t index) const {
    return Class{NSArray_object(handle, index)};
  }
};

class String : public Object {
public:
  static String
  string(const char *data, WMTStringEncoding encoding) {
    return String{NSString_string(data, encoding)};
  }

  bool
  getCString(char *buffer, uint64_t maxLength, WMTStringEncoding encoding) {
    return NSString_getCString(handle, buffer, maxLength, encoding);
  }

  uint64_t
  lengthOfBytesUsingEncoding(WMTStringEncoding encoding) {
    return NSString_lengthOfBytesUsingEncoding(handle, encoding);
  }

  std::string
  getUTF8String() {
    auto len = lengthOfBytesUsingEncoding(WMTUTF8StringEncoding);
    std::vector<char> str(len + 1);
    getCString(str.data(), len + 1, WMTUTF8StringEncoding);
    return std::string(str.data());
  }
};

inline String
Object::description() {
  return String{NSObject_description(handle)};
}

class Error : public Object {
public:
};

class DispatchData : public Object {
public:
  uint64_t
  getBytes(void *buffer, uint64_t size) const {
    return DispatchData_getBytes(handle, buffer, size);
  }
};

class Event : public Object {
public:
};

class SharedEvent : public Event {
public:
  uint64_t
  signaledValue() {
    return MTLSharedEvent_signaledValue(handle);
  }

  void
  signalValue(uint64_t value) {
    MTLSharedEvent_signalValue(handle, value);
  }

  mach_port_t
  createMachPort() {
    return MTLSharedEvent_createMachPort(handle);
  }

  bool
  waitUntilSignaledValue(uint64_t value, uint64_t timeout) {
    return MTLSharedEvent_waitUntilSignaledValue(handle, value, timeout);
  }
};

class Fence : public Object {
public:
};

class CounterSampleBuffer : public Object {
public:
  void
  resolveCounterRange(uint32_t start, uint32_t len, void *data_out, uint64_t data_length) const {
    MTLCounterSampleBuffer_resolveCounterRange(handle, start, len, data_out, data_length);
  }
};

class Allocation : public Object {
public:
};

class Resource : public Allocation {
public:
  uint64_t
  allocatedSize() const {
    return MTLResource_allocatedSize(handle);
  }
};

class Texture : public Resource {
public:
  // a placement sparse texture's mip tail: its first mip, and its bytes
  std::pair<uint64_t, uint64_t>
  sparseTail() const {
    uint64_t first_mip, bytes;
    MTLTexture_sparseTail(handle, &first_mip, &bytes);
    return {first_mip, bytes};
  }

  Reference<Texture>
  newTextureView(
      WMTPixelFormat format, WMTTextureType texture_type, uint16_t level_start, uint16_t level_count,
      uint16_t slice_start, uint16_t slice_count, struct WMTTextureSwizzleChannels swizzle,
      uint64_t &out_gpu_resource_id
  ) {
    return Reference<Texture>(MTLTexture_newTextureView(
        handle, format, texture_type, level_start, level_count, slice_start, slice_count, swizzle, &out_gpu_resource_id
    ));
  }

  WMTPixelFormat
  pixelFormat() {
    return MTLTexture_pixelFormat(handle);
  }

  uint64_t
  width() {
    return MTLTexture_width(handle);
  }

  uint64_t
  height() {
    return MTLTexture_height(handle);
  }

  uint64_t
  depth() {
    return MTLTexture_depth(handle);
  }

  uint64_t
  arrayLength() {
    return MTLTexture_arrayLength(handle);
  }

  uint64_t
  mipmapLevelCount() {
    return MTLTexture_mipmapLevelCount(handle);
  }

  void
  replaceRegion(
      WMTOrigin origin, WMTSize size, uint64_t level, uint64_t slice, const void *pixelBytes, uint64_t bytesPerRow,
      uint64_t bytesPerImage
  ) {
    WMTMemoryPointer data;
    data.set((void *)pixelBytes);
    return MTLTexture_replaceRegion(handle, origin, size, level, slice, data, bytesPerRow, bytesPerImage);
  }

  void
  getBytes(
      WMTOrigin origin, WMTSize size, uint64_t level, uint64_t slice, void *pixelBytes, uint64_t bytesPerRow,
      uint64_t bytesPerImage
  ) {
    WMTMemoryPointer data;
    data.set((void *)pixelBytes);
    return MTLTexture_getBytes(handle, origin, size, level, slice, data, bytesPerRow, bytesPerImage);
  }
};

class Buffer : public Resource {
public:
  Reference<Texture>
  newTexture(WMTTextureInfo &info, uint64_t offset, uint64_t bytes_per_row) {
    return Reference<Texture>(MTLBuffer_newTexture(handle, &info, offset, bytes_per_row));
  }

  void
  didModifyRange(uint64_t start, uint64_t length) {
    MTLBuffer_didModifyRange(handle, start, length);
  }

  void
  updateContents(uint64_t offset, const void *data, uint64_t length) {
    WMTConstMemoryPointer ptr;
    ptr.set(data);
    MTLBuffer_updateContents(handle, offset, ptr, length);
  }
};

class AccelerationStructure : public Resource {
public:
};

class Heap : public Allocation {
public:
  Reference<Buffer>
  newBuffer(WMTBufferInfo &info, uint64_t offset = ~0ull) {
    return Reference<Buffer>(MTLHeap_newBuffer(handle, &info, offset));
  }

  Reference<Texture>
  newTexture(WMTTextureInfo &info, uint64_t offset = ~0ull) {
    return Reference<Texture>(MTLHeap_newTexture(handle, &info, offset));
  }
};

class SamplerState : public Object {
public:
};

class DepthStencilState : public Object {
public:
};

class CommandEncoder : public Object {
public:
  void
  endEncoding() {
    MTLCommandEncoder_endEncoding(handle);
  }

  void
  setLabel(String label) {
    MTLCommandEncoder_setLabel(handle, label);
  }

protected:
  // the waits for the first count fences, linked to go to Metal in one call
  template <typename Op, size_t N>
  static std::array<Op, N>
  fenceWaits(decltype(Op::type) type, const std::array<Fence, N> &fences, unsigned count) {
    std::array<Op, N> ops{};
    for (unsigned i = 0; i < count; i++) {
      ops[i].type = type;
      ops[i].fence = fences[i].handle;
      ops[i].next.set(i + 1 < count ? &ops[i + 1] : nullptr);
    }
    return ops;
  }
};

class VisibleFunctionTable : public Object {
public:
};

class ComputePipelineState : public Object {
public:
  uint64_t
  maxTotalThreadsPerThreadgroup() const {
    return MTLComputePipelineState_maxTotalThreadsPerThreadgroup(handle);
  }

  uint64_t
  staticThreadgroupMemoryLength() const {
    return MTLComputePipelineState_staticThreadgroupMemoryLength(handle);
  }

  uint64_t
  threadExecutionWidth() const {
    return MTLComputePipelineState_threadExecutionWidth(handle);
  }

  Reference<VisibleFunctionTable>
  newVisibleFunctionTable(const obj_handle_t *functions, uint64_t function_count) const {
    return Reference<VisibleFunctionTable>(
        MTLComputePipelineState_newVisibleFunctionTable(handle, functions, function_count)
    );
  }
};

class RenderPipelineState : public Object {
public:
  // of a mesh pipeline whose object function does not say: the most the device's grids have
  uint64_t
  maxTotalThreadgroupsPerMeshGrid() const {
    return MTLRenderPipelineState_maxTotalThreadgroupsPerMeshGrid(handle);
  }
};

// the scissors, and the viewports, a render pass of several viewports takes: the driver ends the process when the
// pass's sets of scissors, each counted as many as it has viewports, come to 65,536, and when the viewports it was
// set come to somewhat more (tests/native/pass_arrays.swift and .txt)
constexpr uint32_t kPassRectangles = 65535;

template <bool Metal4> class RenderCommandEncoderBase : public CommandEncoder {
public:
  void
  endEncoding() {
    if constexpr (Metal4)
      MTL4CommandEncoder_endEncoding(handle, false);
    else
      CommandEncoder::endEncoding();
  }
  void
  encodeCommands(const wmtcmd_render_nop *cmd_head) {
    if constexpr (Metal4)
      MTL4CommandEncoder_encodeCommands(handle, WMTMetal4Render, (const wmtcmd_base *)cmd_head);
    else
      MTLRenderCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)cmd_head);
  }

  void
  setVertexBuffer(Buffer buffer, uint64_t offset, uint8_t index) {
    struct wmtcmd_render_setbuffer cmd;
    cmd.type = WMTRenderCommandSetVertexBuffer;
    cmd.next.set(nullptr);
    cmd.buffer = buffer;
    cmd.offset = offset;
    cmd.index = index;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }

  void
  setFragmentBuffer(Buffer buffer, uint64_t offset, uint8_t index) {
    struct wmtcmd_render_setbuffer cmd;
    cmd.type = WMTRenderCommandSetFragmentBuffer;
    cmd.next.set(nullptr);
    cmd.buffer = buffer;
    cmd.offset = offset;
    cmd.index = index;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }

  void
  setMeshBuffer(Buffer buffer, uint64_t offset, uint8_t index) {
    struct wmtcmd_render_setbuffer cmd;
    cmd.type = WMTRenderCommandSetMeshBuffer;
    cmd.next.set(nullptr);
    cmd.buffer = buffer;
    cmd.offset = offset;
    cmd.index = index;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }

  void
  setObjectBuffer(Buffer buffer, uint64_t offset, uint8_t index) {
    struct wmtcmd_render_setbuffer cmd;
    cmd.type = WMTRenderCommandSetObjectBuffer;
    cmd.next.set(nullptr);
    cmd.buffer = buffer;
    cmd.offset = offset;
    cmd.index = index;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }

  void
  memoryBarrier(WMTBarrierScope scope, WMTRenderStages stages_after, WMTRenderStages stages_before) {
    struct wmtcmd_render_memory_barrier cmd;
    cmd.type = WMTRenderCommandMemoryBarrier;
    cmd.next.set(nullptr);
    cmd.scope = scope;
    cmd.stages_before = stages_before;
    cmd.stages_after = stages_after;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }

  void
  useResource(Resource resource, WMTResourceUsage usage, WMTRenderStages stages) {
    struct wmtcmd_render_useresource cmd;
    cmd.type = WMTRenderCommandUseResource;
    cmd.next.set(nullptr);
    cmd.resource = resource;
    cmd.usage = usage;
    cmd.stages = stages;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  };

  void
  setRenderPipelineState(RenderPipelineState pso) {
    struct wmtcmd_render_setpso cmd;
    cmd.type = WMTRenderCommandSetPSO;
    cmd.next.set(nullptr);
    cmd.pso = pso;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }

  void
  drawPrimitives(WMTPrimitiveType primitive_type, uint32_t vertex_start, uint32_t vertex_count) {
    struct wmtcmd_render_draw cmd;
    cmd.type = WMTRenderCommandDraw;
    cmd.next.set(nullptr);
    cmd.primitive_type = primitive_type;
    cmd.vertex_start = vertex_start;
    cmd.vertex_count = vertex_count;
    cmd.base_instance = 0;
    cmd.instance_count = 1;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }

  void
  setFragmentTexture(Texture texture, uint8_t index) {
    struct wmtcmd_render_settexture cmd;
    cmd.type = WMTRenderCommandSetFragmentTexture;
    cmd.next.set(nullptr);
    cmd.texture = texture;
    cmd.index = index;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  };

  void
  setFragmentBytes(const void *buf, uint64_t length, uint8_t index) {
    struct wmtcmd_render_setbytes cmd;
    cmd.type = WMTRenderCommandSetFragmentBytes;
    cmd.next.set(nullptr);
    cmd.bytes.set((void *)buf);
    cmd.length = length;
    cmd.index = index;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }

  void
  setViewport(WMTViewport viewport) {
    struct wmtcmd_render_setviewports cmd;
    cmd.type = WMTRenderCommandSetViewports;
    cmd.next.set(nullptr);
    cmd.viewports.set(&viewport);
    cmd.viewport_count = 1;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  };

  void
  waitForFence(Fence fence, WMTRenderStages before) {
    struct wmtcmd_render_fence_op cmd;
    cmd.type = WMTRenderCommandWaitForFence;
    cmd.next.set(nullptr);
    cmd.fence = fence.handle;
    cmd.stages = before;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }

  void
  updateFence(Fence fence, WMTRenderStages after) {
    struct wmtcmd_render_fence_op cmd;
    cmd.type = WMTRenderCommandUpdateFence;
    cmd.next.set(nullptr);
    cmd.fence = fence.handle;
    cmd.stages = after;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }
};

using RenderCommandEncoder = RenderCommandEncoderBase<false>;
using Metal4RenderCommandEncoder = RenderCommandEncoderBase<true>;

class BlitCommandEncoder : public CommandEncoder {
public:
  void
  encodeCommands(const wmtcmd_blit_nop *cmd_head) {
    MTLBlitCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)cmd_head);
  }

  void
  waitForFence(Fence fence) {
    struct wmtcmd_blit_fence_op cmd;
    cmd.type = WMTBlitCommandWaitForFence;
    cmd.next.set(nullptr);
    cmd.fence = fence.handle;
    MTLBlitCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)&cmd);
  }

  template <size_t N>
  void
  waitForFences(const std::array<Fence, N> &fences, unsigned count) {
    auto ops = fenceWaits<wmtcmd_blit_fence_op>(WMTBlitCommandWaitForFence, fences, count);
    if (count)
      encodeCommands(reinterpret_cast<const wmtcmd_blit_nop *>(ops.data()));
  }

  void
  updateFence(Fence fence) {
    struct wmtcmd_blit_fence_op cmd;
    cmd.type = WMTBlitCommandUpdateFence;
    cmd.next.set(nullptr);
    cmd.fence = fence.handle;
    MTLBlitCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)&cmd);
  }

  void
  resolveCounters(CounterSampleBuffer sample_buffer, uint32_t start, uint32_t len, Buffer dst, uint64_t dst_offset) {
    struct wmtcmd_blit_resolvecounters cmd;
    cmd.type = WMTBlitCommandResolveCounters;
    cmd.next.set(nullptr);
    cmd.sample_buffer = sample_buffer.handle;
    cmd.start = start;
    cmd.len = len;
    cmd.dst_buffer = dst.handle;
    cmd.dst_offset = dst_offset;
    MTLBlitCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)&cmd);
  }

  void
  copyFromBuffer(Buffer src, uint64_t src_offset, Buffer dst, uint64_t dst_offset, uint64_t length) {
    struct wmtcmd_blit_copy_from_buffer_to_buffer cmd;
    cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
    cmd.next.set(nullptr);
    cmd.src = src.handle;
    cmd.src_offset = src_offset;
    cmd.dst = dst.handle;
    cmd.dst_offset = dst_offset;
    cmd.copy_length = length;
    MTLBlitCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)&cmd);
  }
};

class AccelerationStructureCommandEncoder : public CommandEncoder {
public:
  void
  encodeCommands(const wmtcmd_accelerationstructure_nop *cmd_head) {
    MTLAccelerationStructureCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)cmd_head);
  }

  void
  waitForFence(Fence fence) {
    struct wmtcmd_accelerationstructure_fence_op cmd;
    cmd.type = WMTAccelerationStructureCommandWaitForFence;
    cmd.next.set(nullptr);
    cmd.fence = fence.handle;
    MTLAccelerationStructureCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)&cmd);
  }

  template <size_t N>
  void
  waitForFences(const std::array<Fence, N> &fences, unsigned count) {
    auto ops = fenceWaits<wmtcmd_accelerationstructure_fence_op>(WMTAccelerationStructureCommandWaitForFence, fences, count);
    if (count)
      encodeCommands(reinterpret_cast<const wmtcmd_accelerationstructure_nop *>(ops.data()));
  }

  void
  updateFence(Fence fence) {
    struct wmtcmd_accelerationstructure_fence_op cmd;
    cmd.type = WMTAccelerationStructureCommandUpdateFence;
    cmd.next.set(nullptr);
    cmd.fence = fence.handle;
    MTLAccelerationStructureCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)&cmd);
  }
};

class ComputeCommandEncoder : public CommandEncoder {
public:
  void
  encodeCommands(const wmtcmd_compute_nop *cmd_head) {
    MTLComputeCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)cmd_head);
  }

  void
  waitForFence(Fence fence) {
    struct wmtcmd_compute_fence_op cmd;
    cmd.type = WMTComputeCommandWaitForFence;
    cmd.next.set(nullptr);
    cmd.fence = fence.handle;
    MTLComputeCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)&cmd);
  }

  template <size_t N>
  void
  waitForFences(const std::array<Fence, N> &fences, unsigned count) {
    auto ops = fenceWaits<wmtcmd_compute_fence_op>(WMTComputeCommandWaitForFence, fences, count);
    if (count)
      encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(ops.data()));
  }

  void
  updateFence(Fence fence) {
    struct wmtcmd_compute_fence_op cmd;
    cmd.type = WMTComputeCommandUpdateFence;
    cmd.next.set(nullptr);
    cmd.fence = fence.handle;
    MTLComputeCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)&cmd);
  }
};

// what a presenter's frames did on screen
class PresentStatistics : public Object {
public:
  WMTPresentStatistics
  get() const {
    WMTPresentStatistics statistics;
    WMTPresentStatistics_get(handle, &statistics);
    return statistics;
  }
};

class MetalDrawable : public Object {
public:
  Texture
  texture() {
    return Texture{MetalDrawable_texture(handle)};
  };

  // frame `number` counts in `statistics` once it is on screen, or now for a null drawable
  void
  countPresent(PresentStatistics statistics, uint64_t number) {
    MetalDrawable_countPresent(handle, statistics.handle, number);
  }
};

class MetalLayer : public Object {
public:
  MetalDrawable
  nextDrawable() {
    return MetalDrawable{MetalLayer_nextDrawable(handle)};
  };

  void
  setProps(const WMTLayerProps &props) {
    MetalLayer_setProps(handle, &props);
  };

  void
  getProps(WMTLayerProps &props) {
    MetalLayer_getProps(handle, &props);
  };

  bool
  setColorSpace(WMTColorSpace colorspace) {
    return MetalLayer_setColorSpace(handle, colorspace);
  };
};

class FXTemporalScaler : public Object {
public:
};

class FXSpatialScaler : public Object {
public:
};

class FXDenoisedScaler : public Object {
public:
};

class FXFrameInterpolator : public Object {
public:
};

class LogContainer : public Object {
public:
  std::vector<Object>
  elements() {
    std::vector<Object> ret;
    uint64_t read = 0;
    uint64_t start;
    do {
      start = ret.size();
      ret.resize(start + 4);
      read = MTLLogContainer_enumerate(handle, start, 4, (obj_handle_t *)ret.data() + start);
    } while (read == 4);
    ret.resize(start + read);
    return ret;
  };
};

class ResidencySet : public Object {
public:
  void
  addAllocations(const Allocation *allocations, uint64_t count) {
    MTLResidencySet_addAllocations(handle, reinterpret_cast<const obj_handle_t *>(allocations), count);
  }

  void
  removeAllocations(const Allocation *allocations, uint64_t count) {
    MTLResidencySet_removeAllocations(handle, reinterpret_cast<const obj_handle_t *>(allocations), count);
  }

  void
  removeAllAllocations() {
    MTLResidencySet_removeAllAllocations(handle);
  }

  void
  commit() {
    MTLResidencySet_commit(handle);
  }

  void
  requestResidency() {
    MTLResidencySet_requestResidency(handle);
  }
};

class CommandBuffer : public Object {
public:
  void
  commit() {
    return MTLCommandBuffer_commit(handle);
  }

  void
  useResidencySet(ResidencySet set) {
    MTLCommandBuffer_useResidencySet(handle, set.handle);
  }

  void
  commitSignaling(SharedEvent event, uint64_t value) {
    MTLCommandBuffer_commitSignaling(handle, event.handle, value);
  }

  void
  pushDebugGroup(String name) {
    MTLCommandBuffer_pushDebugGroup(handle, name);
  }

  void
  popDebugGroup() {
    MTLCommandBuffer_popDebugGroup(handle);
  }

  void
  waitUntilCompleted() {
    return MTLCommandBuffer_waitUntilCompleted(handle);
  }

  void
  waitUntilSignaled(SharedEvent event, uint64_t value) {
    MTLCommandBuffer_waitUntilSignaled(handle, event.handle, value);
  }

  WMTCommandBufferStatus
  status() {
    return MTLCommandBuffer_status(handle);
  }

  Error
  error() {
    return Error{MTLCommandBuffer_error(handle)};
  }

  LogContainer
  logs() {
    return LogContainer{MTLCommandBuffer_logs(handle)};
  }

  uint64_t
  gpuStartTime() {
    return MTLCommandBuffer_property(handle, WMTCommandBufferPropertyGPUStartTime);
  }

  uint64_t
  gpuEndTime() {
    return MTLCommandBuffer_property(handle, WMTCommandBufferPropertyGPUEndTime);
  }

  void
  encodeSignalEvent(Event event, uint64_t value) {
    return MTLCommandBuffer_encodeSignalEvent(handle, event.handle, value);
  }

  void
  encodeWaitForEvent(Event event, uint64_t value) {
    return MTLCommandBuffer_encodeWaitForEvent(handle, event.handle, value);
  }

  RenderCommandEncoder
  renderCommandEncoder(WMTRenderPassInfo &info) {
    return RenderCommandEncoder{MTLCommandBuffer_renderCommandEncoder(handle, &info)};
  }

  RenderCommandEncoder
  renderCommandEncoder(WMTRenderPassInfo &info, const WMTSampleBufferAttachmentInfo &samples) {
    return RenderCommandEncoder{MTLCommandBuffer_sampledCommandEncoder(handle, WMTSampledRender, &samples, &info)};
  }

  ComputeCommandEncoder
  computeCommandEncoder(const WMTSampleBufferAttachmentInfo &samples, bool concurrent = false) {
    return ComputeCommandEncoder{MTLCommandBuffer_sampledCommandEncoder(
        handle, concurrent ? WMTSampledConcurrentCompute : WMTSampledCompute, &samples, nullptr)};
  }

  AccelerationStructureCommandEncoder
  accelerationStructureCommandEncoder(const WMTSampleBufferAttachmentInfo &samples) {
    return AccelerationStructureCommandEncoder{
        MTLCommandBuffer_sampledCommandEncoder(handle, WMTSampledAccelerationStructure, &samples, nullptr)};
  }

  BlitCommandEncoder
  blitCommandEncoder() {
    return BlitCommandEncoder{MTLCommandBuffer_blitCommandEncoder(handle)};
  }

  BlitCommandEncoder
  blitCommandEncoderWithSampleBuffers(WMTSampleBufferAttachmentInfo *attachments, uint64_t num_attachments) {
    return BlitCommandEncoder{MTLCommandBuffer_blitCommandEncoderWithSampleBuffers(handle, attachments, num_attachments)};
  }

  AccelerationStructureCommandEncoder
  accelerationStructureCommandEncoder() {
    return AccelerationStructureCommandEncoder{MTLCommandBuffer_accelerationStructureCommandEncoder(handle)};
  }

  ComputeCommandEncoder
  computeCommandEncoder(bool concurrent) {
    return ComputeCommandEncoder{MTLCommandBuffer_computeCommandEncoder(handle, concurrent)};
  }

  void
  presentDrawable(MetalDrawable drawable) {
    MTLCommandBuffer_presentDrawable(handle, drawable);
  }

  void
  presentDrawableAfterMinimumDuration(MetalDrawable drawable, double after) {
    MTLCommandBuffer_presentDrawableAfterMinimumDuration(handle, drawable, after);
  }

  void
  encodeSpatialScale(
      FXSpatialScaler scaler, Texture color, Texture output, Fence fence, uint32_t content_width = 0,
      uint32_t content_height = 0
  ) {
    MTLCommandBuffer_encodeSpatialScale(handle, scaler, color, output, fence, content_width, content_height);
  }

  void
  encodeDenoisedScale(FXDenoisedScaler scaler, const WMTFXDenoisedScaleArgs &args) {
    MTLCommandBuffer_encodeDenoisedScale(handle, scaler, &args, false);
  }

  void
  encodeFrameInterpolation(FXFrameInterpolator interpolator, const WMTFXFrameInterpolateArgs &args) {
    MTLCommandBuffer_encodeFrameInterpolation(handle, interpolator, &args, false);
  }

  void
  encodeTemporalScale(
      FXTemporalScaler scaler, Texture color, Texture output, Texture depth, Texture motion, Texture exposure,
      Texture reactive, Fence fence, const WMTFXTemporalScalerProps &props
  ) {
    MTLCommandBuffer_encodeTemporalScale(
        handle, scaler, color, output, depth, motion, exposure, reactive, fence, &props
    );
  }
};

class Metal4ComputeCommandEncoder : public CommandEncoder {
public:
  void
  encodeCommands(const wmtcmd_compute_nop *head) {
    MTL4CommandEncoder_encodeCommands(handle, WMTMetal4Compute, reinterpret_cast<const wmtcmd_base *>(head));
  }
  void
  encodeCommands(const wmtcmd_blit_nop *head) {
    MTL4CommandEncoder_encodeCommands(handle, WMTMetal4Blit, reinterpret_cast<const wmtcmd_base *>(head));
  }
  void
  encodeCommands(const wmtcmd_accelerationstructure_nop *head) {
    MTL4CommandEncoder_encodeCommands(
        handle, WMTMetal4AccelerationStructure, reinterpret_cast<const wmtcmd_base *>(head)
    );
  }
  void
  endEncoding() {
    MTL4CommandEncoder_endEncoding(handle, false);
  }
  void
  endSegment() {
    MTL4CommandEncoder_endEncoding(handle, true);
  }
  // before every stage of the work encoded after it
  void
  waitForFence(Fence fence) {
    wmtcmd_compute_fence_op cmd{.type = WMTComputeCommandWaitForFence, .reserved = {}, .next = {}, .fence = fence.handle};
    encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&cmd));
  }
  // after every stage of the work encoded before it. the encoder is then no ordering point: its end leaves the
  // buffer's fence as it was
  void
  updateFence(Fence fence) {
    wmtcmd_compute_fence_op cmd{.type = WMTComputeCommandUpdateFence, .reserved = {}, .next = {}, .fence = fence.handle};
    encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(&cmd));
  }

  template <size_t N>
  void
  waitForFences(const std::array<Fence, N> &fences, unsigned count) {
    auto ops = fenceWaits<wmtcmd_compute_fence_op>(WMTComputeCommandWaitForFence, fences, count);
    if (count)
      encodeCommands(reinterpret_cast<const wmtcmd_compute_nop *>(ops.data()));
  }
  void
  copyFromBuffer(
      Buffer source, uint64_t source_offset, Buffer destination, uint64_t destination_offset, uint64_t size
  ) {
    wmtcmd_blit_copy_from_buffer_to_buffer cmd{};
    cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
    cmd.src = source;
    cmd.src_offset = source_offset;
    cmd.dst = destination;
    cmd.dst_offset = destination_offset;
    cmd.copy_length = size;
    encodeCommands(reinterpret_cast<const wmtcmd_blit_nop *>(&cmd));
  }
};

class Metal4CommandBuffer : public Object {
public:
  void
  pushDebugGroup(String name) {
    MTLCommandBuffer_pushDebugGroup(handle, name);
  }
  void
  popDebugGroup() {
    MTLCommandBuffer_popDebugGroup(handle);
  }
  void
  encodeWaitForEvent(Event event, uint64_t value) {
    MTL4CommandBuffer_waitForEvent(handle, event, value);
  }
  void
  orderAliases(bool inside = false) {
    MTL4CommandBuffer_orderAliases(handle, inside);
  }
  void
  commit(ResidencySet tiles) {
    MTL4CommandBuffer_commit(handle, tiles);
  }
  void
  waitUntilCompleted() {
    MTL4CommandBuffer_waitUntilCompleted(handle);
  }
  void
  waitForGPU() {
    MTL4CommandBuffer_waitForGPU(handle);
  }
  WMTMetal4Feedback
  feedback() {
    return MTL4CommandBuffer_feedback(handle);
  }
  WMTCommandBufferStatus
  status() {
    return WMTCommandBufferStatus(feedback().status);
  }
  Error
  error() {
    return Error{feedback().error};
  }
  uint64_t
  gpuStartTime() {
    return feedback().gpu_start;
  }
  uint64_t
  gpuEndTime() {
    return feedback().gpu_end;
  }
  Metal4RenderCommandEncoder
  renderCommandEncoder(WMTRenderPassInfo &info) {
    return Metal4RenderCommandEncoder{MTL4CommandBuffer_encoder(handle, WMTMetal4Render, &info, nullptr)};
  }
  Metal4RenderCommandEncoder
  renderCommandEncoder(WMTRenderPassInfo &info, WMTSampleBufferAttachmentInfo &sample) {
    return Metal4RenderCommandEncoder{MTL4CommandBuffer_encoder(handle, WMTMetal4Render, &info, &sample)};
  }
  // a pass of the buffer's compute encoder in one call of the bridge's: it waits for the first `wait_count` of
  // `waits`, encodes each run of commands (a head and its kind) and ends, after an update of `update` if it has one,
  // or as a segment of the encoder
  template <size_t N, size_t R>
  void
  encodeComputePass(
      WMTSampleBufferAttachmentInfo *sample, const std::array<Fence, N> &waits, unsigned wait_count,
      const std::array<std::pair<const void *, uint32_t>, R> &runs, Fence update
  ) {
    std::array<wmtcmd_compute_fence_op, N + 1> ops{};
    std::array<const wmtcmd_base *, R + 2> heads;
    std::array<uint32_t, R + 2> kinds;
    uint32_t count = 0;
    auto add = [&](const void *head, uint32_t kind) {
      if (head)
        heads[count] = static_cast<const wmtcmd_base *>(head), kinds[count++] = kind;
    };
    for (unsigned i = 0; i < wait_count; i++) {
      ops[i].type = WMTComputeCommandWaitForFence;
      ops[i].fence = waits[i].handle;
      ops[i].next.set(i + 1 < wait_count ? &ops[i + 1] : nullptr);
    }
    add(wait_count ? &ops[0] : nullptr, WMTMetal4Compute);
    for (auto [head, kind] : runs)
      add(head, kind);
    if (update.handle) {
      ops[N] = {.type = WMTComputeCommandUpdateFence, .fence = update.handle};
      ops[N].next.set(nullptr);
      add(&ops[N], WMTMetal4Compute);
    }
    MTL4CommandBuffer_encodeComputePass(handle, sample, heads.data(), kinds.data(), count, !update.handle);
  }
  Metal4ComputeCommandEncoder
  computeCommandEncoder(bool) {
    return Metal4ComputeCommandEncoder{MTL4CommandBuffer_encoder(handle, WMTMetal4Compute, nullptr, nullptr)};
  }
  Metal4ComputeCommandEncoder
  computeCommandEncoder(WMTSampleBufferAttachmentInfo &sample, bool = false) {
    return Metal4ComputeCommandEncoder{MTL4CommandBuffer_encoder(handle, WMTMetal4Compute, nullptr, &sample)};
  }
  Metal4ComputeCommandEncoder
  blitCommandEncoder() {
    return computeCommandEncoder(false);
  }
  Metal4ComputeCommandEncoder
  blitCommandEncoderWithSampleBuffers(WMTSampleBufferAttachmentInfo *sample, uint64_t) {
    return computeCommandEncoder(*sample);
  }
  Metal4ComputeCommandEncoder
  accelerationStructureCommandEncoder() {
    return computeCommandEncoder(false);
  }
  Metal4ComputeCommandEncoder
  accelerationStructureCommandEncoder(WMTSampleBufferAttachmentInfo &sample) {
    return computeCommandEncoder(sample);
  }
  void
  presentDrawable(MetalDrawable drawable) {
    MTL4CommandBuffer_present(handle, drawable, 0);
  }
  void
  presentDrawableAfterMinimumDuration(MetalDrawable drawable, double after) {
    MTL4CommandBuffer_present(handle, drawable, after);
  }
  void
  encodeSpatialScale(
      FXSpatialScaler scaler, Texture color, Texture output, Fence fence, uint32_t content_width = 0,
      uint32_t content_height = 0
  ) {
    MTL4CommandBuffer_encodeSpatialScale(handle, scaler, color, output, fence, content_width, content_height);
  }
  void
  encodeTemporalScale(
      FXTemporalScaler scaler, Texture color, Texture output, Texture depth, Texture motion, Texture exposure,
      Texture reactive, Fence fence, const WMTFXTemporalScalerProps &props
  ) {
    MTL4CommandBuffer_encodeTemporalScale(
        handle, scaler, color, output, depth, motion, exposure, reactive, fence, &props
    );
  }
  void
  encodeDenoisedScale(FXDenoisedScaler scaler, const WMTFXDenoisedScaleArgs &args) {
    MTLCommandBuffer_encodeDenoisedScale(handle, scaler, &args, true);
  }
  void
  encodeFrameInterpolation(FXFrameInterpolator interpolator, const WMTFXFrameInterpolateArgs &args) {
    MTLCommandBuffer_encodeFrameInterpolation(handle, interpolator, &args, true);
  }
};

class MTL4CommandQueue : public Object {
public:
  Reference<Metal4CommandBuffer>
  newCommandBuffer(Fence fence, SharedEvent event, uint64_t value, WMTMetal4BindingLayout bindings) {
    return Reference<Metal4CommandBuffer>(MTL4CommandBuffer_new(handle, fence.handle, event.handle, value, bindings));
  }

  template <typename Operations>
  void
  updateMappings(Object resource, bool texture, Object heap, const Operations &operations) {
    MTL4CommandQueue_updateMappings(handle, resource.handle, texture, heap.handle, operations.data(), operations.size());
  }

  template <typename Operations>
  void
  copyMappings(Object source, Object destination, bool texture, const Operations &operations) {
    MTL4CommandQueue_copyMappings(
        handle, source.handle, destination.handle, texture, operations.data(), operations.size()
    );
  }

  void
  addResidencySet(ResidencySet residency_set) {
    MTLCommandQueue_addResidencySet(handle, residency_set.handle);
  }

  void
  signalEvent(Event event, uint64_t value) {
    MTL4CommandQueue_signalEvent(handle, event.handle, value);
  }

  void
  waitForEvent(Event event, uint64_t value) {
    MTL4CommandQueue_event(handle, event.handle, value, true);
  }

  // commit feedbacks arrived on the queue and how many failed (counted in the unix side's feedback handler)
  WMTMetal4QueueFeedback
  feedbackCounts() {
    return MTL4CommandQueue_feedback(handle);
  }
};

class CommandQueue : public Object {
public:
  CommandBuffer
  commandBuffer() {
    return CommandBuffer{MTLCommandQueue_commandBuffer(handle)};
  }

  void
  addResidencySet(ResidencySet residency_set) {
    MTLCommandQueue_addResidencySet(handle, residency_set.handle);
  }
};

class Function : public Object {};

class Library : public Object {
public:
  Reference<Function>
  newFunction(const char *name) {
    return Reference<Function>(MTLLibrary_newFunction(handle, name));
  }

  Reference<Function>
  newFunctionWithConstants(
      const char *name, const WMTFunctionConstant *constants, uint32_t num_constants, Reference<Error> &error
  ) {
    return Reference<Function>(
        MTLLibrary_newFunctionWithConstants(handle, name, constants, num_constants, error.out())
    );
  }
};

class BinaryArchive : public Object {
public:
  // false when Metal faulted writing it: the archive is then not to be used or released (MTLBinaryArchive_serialize)
  bool
  serialize(const char *url, Reference<Error> &error) {
    return MTLBinaryArchive_serialize(handle, url, error.out());
  }

  bool
  add(Object pipeline) {
    return MTLBinaryArchive_add(handle, pipeline.handle);
  }
};

class IndirectCommandBuffer : public Resource {
public:
};

class Device : public Object {
public:
  uint64_t
  recommendedMaxWorkingSetSize() const {
    return MTLDevice_recommendedMaxWorkingSetSize(handle);
  }

  uint64_t
  maxBufferLength() const {
    return MTLDevice_maxBufferLength(handle);
  }

  uint64_t
  currentAllocatedSize() const {
    return MTLDevice_currentAllocatedSize(handle);
  }

  String
  name() const {
    return String{MTLDevice_name(handle)};
  }

  uint64_t
  registryID() const {
    return MTLDevice_registryID(handle);
  }

  void
  sampleTimestamps(uint64_t &cpu_timestamp, uint64_t &gpu_timestamp) const {
    MTLDevice_sampleTimestamps(handle, &cpu_timestamp, &gpu_timestamp);
  }

  uint64_t
  gpuCoreCount() const {
    return MTLDevice_gpuCoreCount(handle);
  }

  uint64_t
  maxThreadgroupMemoryLength() const {
    return MTLDevice_maxThreadgroupMemoryLength(handle);
  }

  uint64_t
  maxThreadsPerThreadgroup() const {
    return MTLDevice_maxThreadsPerThreadgroup(handle);
  }

  bool
  supportsPlacementSparse() const {
    return MTLDevice_supportsPlacementSparse(handle);
  }

  uint64_t
  sparseTileSizeInBytes(WMTSparsePageSize page_size) const {
    return MTLDevice_sparseTileSizeInBytes(handle, page_size);
  }

  // whether Metal keeps a placement sparse texture's tail (MTLDevice_sparseTailHolds), and the tail: first mip, bytes
  bool
  sparseTailHolds(
      const WMTTextureInfo &info, uint32_t block_width, uint32_t block_height, uint32_t block_bytes,
      std::pair<uint64_t, uint64_t> &tail
  ) const {
    return MTLDevice_sparseTailHolds(handle, &info, block_width, block_height, block_bytes, &tail.first, &tail.second);
  }

  WMTSize
  sparseTileSize(WMTTextureType type, WMTPixelFormat format, uint32_t sample_count, WMTSparsePageSize page_size) const {
    return MTLDevice_sparseTileSize(handle, type, format, sample_count, page_size);
  }

  Reference<Buffer>
  newPlacementSparseBuffer(uint64_t length, WMTResourceOptions options, WMTSparsePageSize page_size, uint64_t &gpu_address) {
    return Reference<Buffer>(MTLDevice_newPlacementSparseBuffer(handle, length, options, page_size, &gpu_address));
  }

  Reference<MTL4CommandQueue>
  newMTL4CommandQueue() {
    return Reference<MTL4CommandQueue>(MTLDevice_newMTL4CommandQueue(handle));
  }

  Reference<CommandQueue>
  newCommandQueue(uint64_t maxCommandBufferCount) {
    return Reference<CommandQueue>(MTLDevice_newCommandQueue(handle, maxCommandBufferCount));
  }

  Reference<SharedEvent>
  newSharedEvent() {
    return Reference<SharedEvent>(MTLDevice_newSharedEvent(handle));
  }

  Reference<SharedEvent>
  newSharedEventWithMachPort(mach_port_t mach_port) {
    return Reference<SharedEvent>(MTLDevice_newSharedEventWithMachPort(handle, mach_port));
  }

  Reference<Buffer>
  newBuffer(WMTBufferInfo &info) {
    return Reference<Buffer>(MTLDevice_newBuffer(handle, &info));
  }

  Reference<SamplerState>
  newSamplerState(WMTSamplerInfo &info) {
    return Reference<SamplerState>(MTLDevice_newSamplerState(handle, &info));
  }

  Reference<DepthStencilState>
  newDepthStencilState(const WMTDepthStencilInfo &info) {
    return Reference<DepthStencilState>(MTLDevice_newDepthStencilState(handle, &info));
  }

  Reference<Texture>
  newTexture(WMTTextureInfo &info) {
    return Reference<Texture>(MTLDevice_newTexture(handle, &info));
  }

  Reference<Library>
  newLibrary(const void *bytecode, uint64_t bytecode_length, Reference<Error> &error) {
    auto data = DispatchData_alloc_init((uint64_t)bytecode, bytecode_length);
    auto ret = Reference<Library>(MTLDevice_newLibrary(handle, data, error.out()));
    NSObject_release(data);
    return ret;
  }

  Reference<Library>
  newLibrary(DispatchData data, Reference<Error> &error) {
    return Reference<Library>(MTLDevice_newLibrary(handle, data, error.out()));
  }

  Reference<Library>
  newLibraryWithSource(std::string_view view, Reference<Error> &error) {
    return Reference<Library>(MTLDevice_newLibraryWithSource(handle, view.data(), view.length(), error.out()));
  }

  Reference<ComputePipelineState>
  newComputePipelineState(const Function &compute_function, Reference<Error> &error) {
    WMTComputePipelineInfo info;
    info.compute_function = compute_function;
    info.tgsize_is_multiple_of_sgwidth = false;
    info.immutable_buffers = 0;
    info.max_total_threads_per_threadgroup = 0;
    info.keep_for_binary_archive = false;
    info.binary_archives_for_lookup.set(nullptr);
    info.num_binary_archives_for_lookup = 0;
    info.fail_on_binary_archive_miss = false;
    info.support_indirect_command_buffers = false;
    return Reference<ComputePipelineState>(MTLDevice_newComputePipelineState(handle, &info, error.out()));
  }

  Reference<ComputePipelineState>
  newComputePipelineState(
      const Function &compute_function, bool tgsize_is_multiple_of_sgwidth, Reference<Error> &error
  ) {
    WMTComputePipelineInfo info;
    info.compute_function = compute_function;
    info.tgsize_is_multiple_of_sgwidth = tgsize_is_multiple_of_sgwidth;
    info.immutable_buffers = 0;
    info.max_total_threads_per_threadgroup = 0;
    info.keep_for_binary_archive = false;
    info.binary_archives_for_lookup.set(nullptr);
    info.num_binary_archives_for_lookup = 0;
    info.fail_on_binary_archive_miss = false;
    info.support_indirect_command_buffers = false;
    return Reference<ComputePipelineState>(MTLDevice_newComputePipelineState(handle, &info, error.out()));
  }

  Reference<ComputePipelineState>
  newLinkedComputePipelineState(const WMTLinkedComputePipelineInfo &info, Reference<Error> &error) {
    return Reference<ComputePipelineState>(MTLDevice_newLinkedComputePipelineState(handle, &info, error.out()));
  }

  Reference<RenderPipelineState>
  newRenderPipelineState(const WMTRenderPipelineInfo &info, Reference<Error> &error) {
    return Reference<RenderPipelineState>(MTLDevice_newRenderPipelineState(handle, &info, error.out()));
  }

  Reference<ComputePipelineState>
  newComputePipelineState(const WMTComputePipelineInfo &info, Reference<Error> &error) {
    return Reference<ComputePipelineState>(MTLDevice_newComputePipelineState(handle, &info, error.out()));
  }

  Reference<RenderPipelineState>
  newRenderPipelineState(const WMTMeshRenderPipelineInfo &info, Reference<Error> &error) {
    return Reference<RenderPipelineState>(MTLDevice_newMeshRenderPipelineState(handle, &info, error.out()));
  }

  Reference<RenderPipelineState>
  newRenderPipelineState(const WMTTileRenderPipelineInfo &info, Reference<Error> &error) {
    return Reference<RenderPipelineState>(MTLDevice_newTileRenderPipelineState(handle, &info, error.out()));
  }

  Reference<Fence>
  newFence() {
    return Reference<Fence>(MTLDevice_newFence(handle));
  }

  Reference<Event>
  newEvent() {
    return Reference<Event>(MTLDevice_newEvent(handle));
  }

  Reference<ResidencySet>
  newResidencySet(uint64_t init_capacity, Reference<Error> &error) {
    return Reference<ResidencySet>(MTLDevice_newResidencySet(handle, init_capacity, error.out()));
  }

  void
  accelerationStructureSizes(WMTAccelerationStructureInfo &info) {
    MTLDevice_accelerationStructureSizes(handle, &info);
  }

  Reference<AccelerationStructure>
  newAccelerationStructure(uint64_t size, uint64_t &gpu_resource_id) {
    return Reference<AccelerationStructure>(MTLDevice_newAccelerationStructure(handle, size, &gpu_resource_id));
  }

  Reference<Heap>
  newHeap(const WMTHeapInfo &info) {
    return Reference<Heap>(MTLDevice_newHeap(handle, &info));
  }

  WMTSizeAndAlign
  heapBufferSizeAndAlign(uint64_t length, WMTResourceOptions options) {
    return MTLDevice_heapBufferSizeAndAlign(handle, length, options);
  }

  WMTSizeAndAlign
  heapTextureSizeAndAlign(WMTTextureInfo &info) {
    return MTLDevice_heapTextureSizeAndAlign(handle, &info);
  }

  uint64_t
  minimumLinearTextureAlignmentForPixelFormat(WMTPixelFormat format) {
    return MTLDevice_minimumLinearTextureAlignmentForPixelFormat(handle, format);
  }

  bool
  supportsFamily(WMTGPUFamily gpu_family) {
    return MTLDevice_supportsFamily(handle, gpu_family);
  }

  bool
  supportsBCTextureCompression() {
    return MTLDevice_supportsBCTextureCompression(handle);
  }

  bool
  supports32BitFloatFiltering() {
    return MTLDevice_supports32BitFloatFiltering(handle);
  }

  bool
  supports32BitMSAA() {
    return MTLDevice_supports32BitMSAA(handle);
  }

  bool
  supportsShaderBarycentricCoordinates() {
    return MTLDevice_supportsShaderBarycentricCoordinates(handle);
  }

  bool
  supportsSamplerReduction() {
    return MTLDevice_supportsSamplerReduction(handle);
  }

  uint64_t
  maxArgumentBufferSamplerCount() {
    return MTLDevice_maxArgumentBufferSamplerCount(handle);
  }

  bool
  sparseResidencyInTiles() {
    return MTLDevice_sparseResidencyInTiles(handle);
  }

  bool
  supportsTextureSampleCount(uint8_t sample_count) {
    return MTLDevice_supportsTextureSampleCount(handle, sample_count);
  }

  bool
  hasUnifiedMemory() {
    return MTLDevice_hasUnifiedMemory(handle);
  }

  Reference<FXTemporalScaler>
  newTemporalScaler(const WMTFXTemporalScalerInfo &info) {
    return Reference<FXTemporalScaler>(MTLDevice_newTemporalScaler(handle, &info));
  }

  Reference<FXSpatialScaler>
  newSpatialScaler(const WMTFXSpatialScalerInfo &info) {
    return Reference<FXSpatialScaler>(MTLDevice_newSpatialScaler(handle, &info));
  }

  // a scaler Metal 4 command buffers encode (MTL4FXSpatialScaler); empty where the device has none
  Reference<FXSpatialScaler>
  newSpatialScaler4(const WMTFXSpatialScalerInfo &info) {
    return Reference<FXSpatialScaler>(MTLDevice_newSpatialScaler4(handle, &info));
  }

  Reference<FXTemporalScaler>
  newTemporalScaler4(const WMTFXTemporalScalerInfo &info) {
    return Reference<FXTemporalScaler>(MTLDevice_newTemporalScaler4(handle, &info));
  }

  // empty where the device has none (before macOS 26, or without MetalFX denoising)
  Reference<FXDenoisedScaler>
  newDenoisedScaler(const WMTFXDenoisedScalerInfo &info, bool metal4) {
    return Reference<FXDenoisedScaler>(MTLDevice_newDenoisedScaler(handle, &info, metal4));
  }

  // empty where the device has none (before macOS 27)
  Reference<FXFrameInterpolator>
  newFrameInterpolator(const WMTFXFrameInterpolatorInfo &info, bool metal4) {
    return Reference<FXFrameInterpolator>(MTLDevice_newFrameInterpolator(handle, &info, metal4));
  }

  Reference<BinaryArchive>
  newBinaryArchive(const char *url, Reference<Error> &error) {
    return Reference<BinaryArchive>(MTLDevice_newBinaryArchive(handle, url, error.out()));
  }

  bool
  supportsFXSpatialScaler() {
    return MTLDevice_supportsFXSpatialScaler(handle);
  }

  bool
  supportsFXTemporalScaler() {
    return MTLDevice_supportsFXTemporalScaler(handle);
  }

  bool
  supportsFXDenoisedScaler(bool metal4) {
    return MTLDevice_supportsFXDenoisedScaler(handle, metal4);
  }

  WMTFXTemporalScalerSupport
  temporalScalerSupport() {
    WMTFXTemporalScalerSupport support;
    MTLDevice_temporalScalerSupport(handle, &support);
    return support;
  }

  void
  setShouldMaximizeConcurrentCompilation(bool value) {
    MTLDevice_setShouldMaximizeConcurrentCompilation(handle, value);
  }

  Reference<Texture>
  newSharedTexture(WMTTextureInfo &info) {
    return Reference<Texture>(MTLDevice_newSharedTexture(handle, &info));
  }

  Reference<CounterSampleBuffer>
  newCounterSampleBuffer(uint32_t sample_count, bool shared = true) {
    return Reference<CounterSampleBuffer>(MTLCounterSampleBuffer_newTimestampBuffer(handle, sample_count, shared));
  }

  Reference<IndirectCommandBuffer>
  newIndirectCommandBuffer(WMTIndirectCommandBufferInfo &info, uint64_t max_count, WMTResourceOptions options) {
    return Reference<IndirectCommandBuffer>(MTLDevice_newIndirectCommandBuffer(handle, &info, max_count, options));
  }
};

inline Reference<Array<Device>>
CopyAllDevices() {
  return Reference<Array<Device>>(WMTCopyAllDevices());
}

class CaptureManager : public Object {
public:
  static CaptureManager
  sharedCaptureManager() {
    return CaptureManager{MTLCaptureManager_sharedCaptureManager()};
  };

  bool
  startCapture(WMTCaptureInfo &info) {
    return MTLCaptureManager_startCapture(handle, &info);
  };

  void
  stopCapture() {
    MTLCaptureManager_stopCapture(handle);
  };
};

class DeveloperHUDProperties : public Object {
public:
  static DeveloperHUDProperties
  instance() {
    return DeveloperHUDProperties{DeveloperHUDProperties_instance()};
  };

  bool
  addLabel(String label, String after) {
    return DeveloperHUDProperties_addLabel(handle, label, after);
  }

  void
  updateLabel(String label, String value) {
    DeveloperHUDProperties_updateLabel(handle, label, value);
  }

  void
  remove(String label) {
    DeveloperHUDProperties_remove(handle, label);
  }
};

class CacheReader : public Object {
public:
  static Reference<CacheReader>
  alloc_init(const char *path, uint64_t version) {
    return Reference<CacheReader>(CacheReader_alloc_init(path, version));
  };

  Reference<DispatchData>
  get(const void *key, uint64_t length) {
    return Reference<DispatchData>(CacheReader_get(handle, key, length));
  };

  template <typename K>
  Reference<DispatchData>
  get(const K &key) {
    return Reference<DispatchData>(CacheReader_get(handle, reinterpret_cast<const void *>(&key), sizeof(key)));
  };
};

class CacheWriter : public Object {
public:
  static Reference<CacheWriter>
  alloc_init(const char *path, uint64_t version) {
    return Reference<CacheWriter>(CacheWriter_alloc_init(path, version));
  };

  void
  set(const void *key, uint64_t key_length, DispatchData value) {
    CacheWriter_set(handle, key, key_length, value);
  };

  template <typename K>
  void
  set(const K &key, DispatchData value) {
    set(reinterpret_cast<const void *>(&key), sizeof(key), value);
  };
};

inline Reference<Object>
MakeAutoreleasePool() {
  return Reference<Object>(NSAutoreleasePool_alloc_init());
}

inline Reference<PresentStatistics>
MakePresentStatistics() {
  return Reference<PresentStatistics>(WMTPresentStatistics_new());
}

inline Reference<String>
MakeString(const char *data, WMTStringEncoding encoding) {
  return Reference<String>(NSString_alloc_init(data, encoding));
}

inline Reference<DispatchData>
MakeDispatchData(uint64_t native_ptr, uint64_t length) {
  return Reference<DispatchData>(DispatchData_alloc_init(native_ptr, length));
}

inline Reference<DispatchData>
MakeDispatchData(void *native_ptr, uint64_t length) {
  return Reference<DispatchData>(DispatchData_alloc_init((uint64_t)native_ptr, length));
}

inline Object
CreateMetalViewFromHWND(intptr_t hwnd, const WMTWindowPlacement &placement, Device device, MetalLayer &layer) {
  return {::CreateMetalViewFromHWND(hwnd, &placement, device.handle, &layer.handle)};
}

inline void
ReleaseMetalView(Object view) {
  return ::ReleaseMetalView(view.handle);
}

inline bool
SetMetalViewPlacement(Object view, const WMTWindowPlacement &placement) {
  return ::MetalView_setPlacement(view.handle, &placement);
}

inline bool
IsMetalViewOccluded(Object view) {
  return view && ::MetalView_isOccluded(view.handle);
}

inline bool
WaitMetalViewVisible(Object view, uint32_t timeout_ms) {
  return !view || ::MetalView_waitUntilVisible(view.handle, timeout_ms);
}

inline void
InitializeRenderPassInfo(WMTRenderPassInfo &info) {
  std::memset(&info, 0, sizeof(WMTRenderPassInfo));
  for (unsigned i = 0; i < 8; i++) {
    info.colors[i].store_action = WMTStoreActionStore;
    info.colors[i].clear_color.a = 1.0f;
  }
  info.stencil.load_action = WMTLoadActionClear;
  info.depth.load_action = WMTLoadActionClear;
  info.depth.clear_depth = 1.0f;
};

inline void
InitializeRenderPipelineInfo(WMTRenderPipelineInfo &info) {
  for (unsigned i = 0; i < 8; i++) {
    info.colors[i].pixel_format = WMTPixelFormatInvalid;
    info.colors[i].write_mask = WMTColorWriteMaskAll;
    info.colors[i].blending_enabled = false;
    info.colors[i].alpha_blend_operation = WMTBlendOperationAdd;
    info.colors[i].rgb_blend_operation = WMTBlendOperationAdd;
    info.colors[i].dst_alpha_blend_factor = WMTBlendFactorZero;
    info.colors[i].dst_rgb_blend_factor = WMTBlendFactorZero;
    info.colors[i].src_alpha_blend_factor = WMTBlendFactorOne;
    info.colors[i].src_rgb_blend_factor = WMTBlendFactorOne;
  }
  info.alpha_to_coverage_enabled = false;
  info.rasterization_enabled = true;
  info.raster_sample_count = 1;
  info.depth_pixel_format = WMTPixelFormatInvalid;
  info.stencil_pixel_format = WMTPixelFormatInvalid;
  info.logic_operation_enabled = false;
  info.logic_operation = WMTLogicOperationClear;

  info.input_primitive_topology = WMTPrimitiveTopologyClassUnspecified;
  info.max_tessellation_factor = 16.0f;
  info.tessellation_factor_step = WMTTessellationFactorStepFunctionConstant;
  info.tessellation_partition_mode = WMTTessellationPartitionModePow2;
  info.tessellation_output_winding_order = WMTWindingClockwise;

  info.vertex_function = NULL_OBJECT_HANDLE;
  info.fragment_function = NULL_OBJECT_HANDLE;
  info.immutable_vertex_buffers = 0;
  info.immutable_fragment_buffers = 0;
  info.keep_for_binary_archive = false;
  info.binary_archives_for_lookup.set(nullptr);
  info.num_binary_archives_for_lookup = 0;
  info.fail_on_binary_archive_miss = false;
  info.support_indirect_command_buffers = false;
}

inline void
InitializeComputePipelineInfo(WMTComputePipelineInfo &info) {
  info.compute_function = NULL_OBJECT_HANDLE;
  info.keep_for_binary_archive = false;
  info.binary_archives_for_lookup.set(nullptr);
  info.num_binary_archives_for_lookup = 0;
  info.fail_on_binary_archive_miss = false;
  info.tgsize_is_multiple_of_sgwidth = false;
  info.immutable_buffers = 0;
  info.max_total_threads_per_threadgroup = 0;
  info.support_indirect_command_buffers = false;
}

inline void
InitializeMeshRenderPipelineInfo(WMTMeshRenderPipelineInfo &info) {
  for (unsigned i = 0; i < 8; i++) {
    info.colors[i].pixel_format = WMTPixelFormatInvalid;
    info.colors[i].write_mask = WMTColorWriteMaskAll;
    info.colors[i].blending_enabled = false;
    info.colors[i].alpha_blend_operation = WMTBlendOperationAdd;
    info.colors[i].rgb_blend_operation = WMTBlendOperationAdd;
    info.colors[i].dst_alpha_blend_factor = WMTBlendFactorZero;
    info.colors[i].dst_rgb_blend_factor = WMTBlendFactorZero;
    info.colors[i].src_alpha_blend_factor = WMTBlendFactorOne;
    info.colors[i].src_rgb_blend_factor = WMTBlendFactorOne;
  }
  info.alpha_to_coverage_enabled = false;
  info.rasterization_enabled = true;
  info.raster_sample_count = 1;
  info.depth_pixel_format = WMTPixelFormatInvalid;
  info.stencil_pixel_format = WMTPixelFormatInvalid;
  info.logic_operation_enabled = false;
  info.logic_operation = WMTLogicOperationClear;

  info.object_function = NULL_OBJECT_HANDLE;
  info.mesh_function = NULL_OBJECT_HANDLE;
  info.fragment_function = NULL_OBJECT_HANDLE;
  info.immutable_object_buffers = 0;
  info.immutable_mesh_buffers = 0;
  info.immutable_fragment_buffers = 0;
  info.payload_memory_length = 0;
  info.mesh_tgsize_is_multiple_of_sgwidth = 0;
  info.object_tgsize_is_multiple_of_sgwidth = 0;
  info.keep_for_binary_archive = false;
  info.binary_archives_for_lookup.set(nullptr);
  info.num_binary_archives_for_lookup = 0;
  info.fail_on_binary_archive_miss = false;
  info.support_indirect_command_buffers = false;
}

inline void
InitializeTileRenderPipelineInfo(WMTTileRenderPipelineInfo &info) {
  for (unsigned i = 0; i < 8; i++) {
    info.color_formats[i] = WMTPixelFormatInvalid;
  }
  info.tile_function = NULL_OBJECT_HANDLE;
  info.immutable_tile_buffers = 0;
  info.raster_sample_count = 1;
  info.tgsize_matches_tile_size = 0;

  info.keep_for_binary_archive = false;
  info.binary_archives_for_lookup.set(nullptr);
  info.num_binary_archives_for_lookup = 0;
  info.fail_on_binary_archive_miss = false;
}

// the hold a successful WMTBootstrapLookUp took on a shared name: the object made from the looked-up port keeps the
// name (keep, while that object surely lives), or the hold is dropped when this goes
class SharedNameHold {
  std::string name_;
  bool held_ = true;

public:
  explicit SharedNameHold(std::string name) : name_(std::move(name)) {}
  SharedNameHold(const SharedNameHold &) = delete;
  SharedNameHold &operator=(const SharedNameHold &) = delete;
  ~SharedNameHold() {
    keep(NULL_OBJECT_HANDLE);
  }

  void
  keep(obj_handle_t object) {
    if (held_)
      WMTBootstrapKeep(name_.c_str(), object);
    held_ = false;
  }
};

} // namespace WMT
