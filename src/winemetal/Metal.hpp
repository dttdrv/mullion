#pragma once

#include "./winemetal.h"
#include <array>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WMT {

// Typed C++ method generation from winemetal_calls.h (single source of truth).
#define WMT_CPP_DECL_MB_VAL(type, name)      type name
#define WMT_CPP_DECL_MB_DEF(type, name, def) type name = def
#define WMT_CPP_DECL_MB_OBJ(cls, name)       cls name
#define WMT_CPP_DECL_MB_REF(type, name)      type &name
#define WMT_CPP_DECL_MB_CREF(type, name)     const type &name
#define WMT_CPP_DECL_MB_OUT(type, name)     type &name
#define WMT_CPP_DECL_MB_ERR(name)            Reference<Error> &name
#define WMT_CPP_DECL_MB_PTR(type, name)      type name
#define WMT_CPP_DECL_EMPTY

#define WMT_CPP_ARG_MB_VAL(type, name)      name
#define WMT_CPP_ARG_MB_DEF(type, name, def) name
#define WMT_CPP_ARG_MB_OBJ(cls, name)       name.handle
#define WMT_CPP_ARG_MB_REF(type, name)      &name
#define WMT_CPP_ARG_MB_CREF(type, name)     &name
#define WMT_CPP_ARG_MB_OUT(type, name)     &name
#define WMT_CPP_ARG_MB_ERR(name)            name.out()
#define WMT_CPP_ARG_MB_PTR(type, name)      name
#define WMT_CPP_ARG_EMPTY

#define MB_CPP_OWN(c, m, cls, p)                                                                                       \
  Reference<cls> m(WMT_MAP(WMT_CPP_DECL_, WMT_COMMA, p)) const {                                                       \
    return Reference<cls>(c(handle WMT_SEP_IF(p) WMT_MAP(WMT_CPP_ARG_, WMT_COMMA, p)));                                \
  }
#define MB_CPP_BORROW(c, m, cls, p)                                                                                    \
  cls m(WMT_MAP(WMT_CPP_DECL_, WMT_COMMA, p)) const {                                                                  \
    return cls{c(handle WMT_SEP_IF(p) WMT_MAP(WMT_CPP_ARG_, WMT_COMMA, p))};                                           \
  }
#define MB_CPP_RET(c, m, ret, p)                                                                                       \
  ret m(WMT_MAP(WMT_CPP_DECL_, WMT_COMMA, p)) const {                                                                  \
    return c(handle WMT_SEP_IF(p) WMT_MAP(WMT_CPP_ARG_, WMT_COMMA, p));                                                \
  }
#define MB_CPP_VOID(c, m, p)                                                                                           \
  void m(WMT_MAP(WMT_CPP_DECL_, WMT_COMMA, p)) const {                                                                 \
    c(handle WMT_SEP_IF(p) WMT_MAP(WMT_CPP_ARG_, WMT_COMMA, p));                                                       \
  }
#define MB_CPP_S_OWN(c, m, cls, p)                                                                                     \
  static Reference<cls> m(WMT_MAP(WMT_CPP_DECL_, WMT_COMMA, p)) {                                                      \
    return Reference<cls>(c(WMT_MAP(WMT_CPP_ARG_, WMT_COMMA, p)));                                                     \
  }
#define MB_CPP_S_BORROW(c, m, cls, p)                                                                                  \
  static cls m(WMT_MAP(WMT_CPP_DECL_, WMT_COMMA, p)) {                                                                 \
    return cls{c(WMT_MAP(WMT_CPP_ARG_, WMT_COMMA, p))};                                                                \
  }
#define MB_METHODS(TABLE)                                                                                              \
  TABLE(MB_CPP_OWN, MB_CPP_BORROW, MB_CPP_RET, MB_CPP_VOID, MB_CPP_S_OWN, MB_CPP_S_BORROW)

class String;

class Object {
public:
  obj_handle_t handle;

  Object() : handle(NULL_OBJECT_HANDLE) {}
  Object(obj_handle_t h) : handle(h) {}

  MB_METHODS(MB_OBJECT_CALLS)

  String description() const;

  bool operator==(std::nullptr_t) const { return handle == 0; }
  bool operator!=(std::nullptr_t) const { return handle != 0; }
  bool operator==(Object obj) const { return handle == obj.handle; }
  bool operator!=(Object obj) const { return handle != obj.handle; }
  operator bool() const { return handle != 0; }
  operator obj_handle_t() const { return handle; }
};

template <typename Class> class Reference : public Class {
public:
  Reference() { this->handle = NULL_OBJECT_HANDLE; }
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
  Reference(obj_handle_t retained) { this->handle = retained; }

  Reference &operator=(const Reference &copy) {
    if (this->handle == copy.handle)
      return *this;
    if (this->handle != NULL_OBJECT_HANDLE)
      this->release();
    this->handle = copy.handle;
    this->retain();
    return *this;
  }
  Reference &operator=(Class non_retained) {
    if (this->handle == non_retained.handle)
      return *this;
    if (this->handle != NULL_OBJECT_HANDLE)
      this->release();
    this->handle = non_retained.handle;
    this->retain();
    return *this;
  }
  Reference &operator=(Reference &&move) noexcept {
    if (this == &move)
      return *this;
    if (this->handle != NULL_OBJECT_HANDLE)
      this->release();
    this->handle = move.handle;
    move.handle = NULL_OBJECT_HANDLE;
    return *this;
  }
  Reference &operator=(std::nullptr_t) {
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

  // where a call puts an object it gives to the caller (retained). what was held is released first
  obj_handle_t *out() {
    *this = nullptr;
    return &this->handle;
  }
};

template <typename Class> class Array : public Object {
public:
  uint64_t count() const { return NSArray_count(handle); }
  Class object(uint64_t index) const { return Class{NSArray_object(handle, index)}; }
};

class String : public Object {
public:
  MB_METHODS(MB_STRING_CALLS)

  std::string getUTF8String() const {
    auto len = lengthOfBytesUsingEncoding(WMTUTF8StringEncoding);
    std::vector<char> str(len + 1);
    getCString(str.data(), len + 1, WMTUTF8StringEncoding);
    return std::string(str.data());
  }
};

inline String Object::description() const { return String{NSObject_description(handle)}; }

class Error : public Object {};

class DispatchData : public Object {
public:
  MB_METHODS(MB_DISPATCHDATA_CALLS)
};

class Event : public Object {};

class SharedEvent : public Event {
public:
  MB_METHODS(MB_SHAREDEVENT_CALLS)
};

class Fence : public Object {};

class CounterSampleBuffer : public Object {
public:
  MB_METHODS(MB_COUNTERSAMPLEBUFFER_CALLS)
};

class Allocation : public Object {};

class Resource : public Allocation {
public:
  MB_METHODS(MB_RESOURCE_CALLS)
};

class Texture : public Resource {
public:
  MB_METHODS(MB_TEXTURE_CALLS)

  // a placement sparse texture's mip tail: its first mip, and its bytes
  std::pair<uint64_t, uint64_t> sparseTail() const {
    uint64_t first_mip, bytes;
    MTLTexture_sparseTail(handle, &first_mip, &bytes);
    return {first_mip, bytes};
  }

  void replaceRegion(
      WMTOrigin origin, WMTSize size, uint64_t level, uint64_t slice, const void *pixelBytes, uint64_t bytesPerRow,
      uint64_t bytesPerImage
  ) const {
    WMTMemoryPointer data;
    data.set((void *)pixelBytes);
    MTLTexture_replaceRegion(handle, origin, size, level, slice, data, bytesPerRow, bytesPerImage);
  }

  void getBytes(
      WMTOrigin origin, WMTSize size, uint64_t level, uint64_t slice, void *pixelBytes, uint64_t bytesPerRow,
      uint64_t bytesPerImage
  ) const {
    WMTMemoryPointer data;
    data.set((void *)pixelBytes);
    MTLTexture_getBytes(handle, origin, size, level, slice, data, bytesPerRow, bytesPerImage);
  }
};

class Buffer : public Resource {
public:
  MB_METHODS(MB_BUFFER_CALLS)

  void updateContents(uint64_t offset, const void *data, uint64_t length) const {
    WMTConstMemoryPointer ptr;
    ptr.set(data);
    MTLBuffer_updateContents(handle, offset, ptr, length);
  }
};

class AccelerationStructure : public Resource {};

class Heap : public Allocation {
public:
  MB_METHODS(MB_HEAP_CALLS)
};

class SamplerState : public Object {};
class DepthStencilState : public Object {};

class CommandEncoder : public Object {
public:
  MB_METHODS(MB_COMMANDENCODER_CALLS)
};

class VisibleFunctionTable : public Object {};

class ComputePipelineState : public Object {
public:
  MB_METHODS(MB_COMPUTEPIPELINESTATE_CALLS)
};

class RenderPipelineState : public Object {
public:
  // of a mesh pipeline whose object function does not say: the most the device's grids have
  MB_METHODS(MB_RENDERPIPELINESTATE_CALLS)
};

// the scissors, and the viewports, a render pass of several viewports takes: the driver ends the process when the
// pass's sets of scissors, each counted as many as it has viewports, come to 65,536, and when the viewports it was
// set come to somewhat more (tests/native/pass_arrays.swift and .txt)
constexpr uint32_t kPassRectangles = 65535;

template <bool Metal4> class RenderCommandEncoderBase : public CommandEncoder {
public:
  void endEncoding() const {
    if constexpr (Metal4)
      MTL4CommandEncoder_endEncoding(handle, false);
    else
      CommandEncoder::endEncoding();
  }
  void encodeCommands(const wmtcmd_render_nop *cmd_head) const {
    if constexpr (Metal4)
      MTL4CommandEncoder_encodeCommands(handle, WMTMetal4Render, (const wmtcmd_base *)cmd_head);
    else
      MTLRenderCommandEncoder_encodeCommands(handle, (const wmtcmd_base *)cmd_head);
  }
  void waitForFence(Fence fence, WMTRenderStages before) const {
    wmtcmd_render_fence_op cmd{};
    cmd.type = WMTRenderCommandWaitForFence;
    cmd.fence = fence.handle;
    cmd.stages = before;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }
  void updateFence(Fence fence, WMTRenderStages after) const {
    wmtcmd_render_fence_op cmd{};
    cmd.type = WMTRenderCommandUpdateFence;
    cmd.fence = fence.handle;
    cmd.stages = after;
    encodeCommands(reinterpret_cast<const wmtcmd_render_nop *>(&cmd));
  }
};

using RenderCommandEncoder = RenderCommandEncoderBase<false>;
using Metal4RenderCommandEncoder = RenderCommandEncoderBase<true>;

// an encoder whose commands run as one stage: `Commands` names its command types and its way to Metal
template <typename Commands> class StageCommandEncoder : public CommandEncoder {
  using FenceOp = Commands::FenceOp;

public:
  void encodeCommands(const Commands::Nop *cmd_head) const {
    Commands::encode(handle, reinterpret_cast<const wmtcmd_base *>(cmd_head));
  }
  void waitForFence(Fence fence) const { waitForFences(std::array{fence}, 1); }

  // the waits for the first count fences go to Metal in one call
  template <size_t N> void waitForFences(const std::array<Fence, N> &fences, unsigned count) const {
    std::array<FenceOp, N> ops{};
    for (unsigned i = 0; i < count; i++) {
      ops[i].type = Commands::wait;
      ops[i].fence = fences[i].handle;
      ops[i].next.set(i + 1 < count ? &ops[i + 1] : nullptr);
    }
    if (count)
      Commands::encode(handle, reinterpret_cast<const wmtcmd_base *>(ops.data()));
  }
  void updateFence(Fence fence) const {
    FenceOp op{};
    op.type = Commands::update;
    op.fence = fence.handle;
    Commands::encode(handle, reinterpret_cast<const wmtcmd_base *>(&op));
  }
};

struct BlitCommands {
  using Nop = wmtcmd_blit_nop;
  using FenceOp = wmtcmd_blit_fence_op;
  static constexpr auto wait = WMTBlitCommandWaitForFence, update = WMTBlitCommandUpdateFence;
  static void encode(obj_handle_t encoder, const wmtcmd_base *commands) {
    MTLBlitCommandEncoder_encodeCommands(encoder, commands);
  }
};

class BlitCommandEncoder : public StageCommandEncoder<BlitCommands> {
public:
  void copyFromBuffer(Buffer src, uint64_t src_offset, Buffer dst, uint64_t dst_offset, uint64_t length) const {
    wmtcmd_blit_copy_from_buffer_to_buffer cmd{};
    cmd.type = WMTBlitCommandCopyFromBufferToBuffer;
    cmd.src = src.handle;
    cmd.src_offset = src_offset;
    cmd.dst = dst.handle;
    cmd.dst_offset = dst_offset;
    cmd.copy_length = length;
    MTLBlitCommandEncoder_encodeCommands(handle, reinterpret_cast<const wmtcmd_base *>(&cmd));
  }
};

struct AccelerationStructureCommands {
  using Nop = wmtcmd_accelerationstructure_nop;
  using FenceOp = wmtcmd_accelerationstructure_fence_op;
  static constexpr auto wait = WMTAccelerationStructureCommandWaitForFence,
                        update = WMTAccelerationStructureCommandUpdateFence;
  static void encode(obj_handle_t encoder, const wmtcmd_base *commands) {
    MTLAccelerationStructureCommandEncoder_encodeCommands(encoder, commands);
  }
};
using AccelerationStructureCommandEncoder = StageCommandEncoder<AccelerationStructureCommands>;

struct ComputeCommands {
  using Nop = wmtcmd_compute_nop;
  using FenceOp = wmtcmd_compute_fence_op;
  static constexpr auto wait = WMTComputeCommandWaitForFence, update = WMTComputeCommandUpdateFence;
  static void encode(obj_handle_t encoder, const wmtcmd_base *commands) {
    MTLComputeCommandEncoder_encodeCommands(encoder, commands);
  }
};
using ComputeCommandEncoder = StageCommandEncoder<ComputeCommands>;

// what a presenter's frames did on screen
class PresentStatistics : public Object {
public:
  WMTPresentStatistics get() const {
    WMTPresentStatistics statistics;
    WMTPresentStatistics_get(handle, &statistics);
    return statistics;
  }
};

class MetalDrawable : public Object {
public:
  MB_METHODS(MB_METALDRAWABLE_CALLS)
};

class MetalLayer : public Object {
public:
  MB_METHODS(MB_METALLAYER_CALLS)
};

class FXTemporalScaler : public Object {};
class FXSpatialScaler : public Object {};
class FXDenoisedScaler : public Object {};
class FXFrameInterpolator : public Object {};

class LogContainer : public Object {
public:
  std::vector<Object> elements() const {
    std::vector<Object> ret;
    uint64_t read = 0, start;
    do {
      start = ret.size();
      ret.resize(start + 4);
      read = MTLLogContainer_enumerate(handle, start, 4, reinterpret_cast<obj_handle_t *>(ret.data()) + start);
    } while (read == 4);
    ret.resize(start + read);
    return ret;
  }
};

class ResidencySet : public Object {
public:
  MB_METHODS(MB_RESIDENCYSET_CALLS)

  void addAllocations(const Allocation *allocations, uint64_t count) const {
    MTLResidencySet_addAllocations(handle, reinterpret_cast<const obj_handle_t *>(allocations), count);
  }
  void removeAllocations(const Allocation *allocations, uint64_t count) const {
    MTLResidencySet_removeAllocations(handle, reinterpret_cast<const obj_handle_t *>(allocations), count);
  }
};

// what MetalFX encodes into a command buffer of either kind
template <bool metal4> class ScalingCommandBuffer : public Object {
public:
  void encodeSpatialScale(
      FXSpatialScaler scaler, Texture color, Texture output, Fence fence, uint32_t content_width = 0,
      uint32_t content_height = 0
  ) const {
    MTLCommandBuffer_encodeSpatialScale(handle, scaler, color, output, fence, content_width, content_height, metal4);
  }
  void encodeTemporalScale(
      FXTemporalScaler scaler, Texture color, Texture output, Texture depth, Texture motion, Texture exposure,
      Texture reactive, Fence fence, const WMTFXTemporalScalerProps &props
  ) const {
    MTLCommandBuffer_encodeTemporalScale(
        handle, scaler, color, output, depth, motion, exposure, reactive, fence, &props, metal4
    );
  }
  void encodeDenoisedScale(FXDenoisedScaler scaler, const WMTFXDenoisedScaleArgs &args) const {
    MTLCommandBuffer_encodeDenoisedScale(handle, scaler, &args, metal4);
  }
  void encodeFrameInterpolation(FXFrameInterpolator interpolator, const WMTFXFrameInterpolateArgs &args) const {
    MTLCommandBuffer_encodeFrameInterpolation(handle, interpolator, &args, metal4);
  }
};

class CommandBuffer : public ScalingCommandBuffer<false> {
public:
  MB_METHODS(MB_COMMANDBUFFER_CALLS)

  uint64_t gpuStartTime() const { return MTLCommandBuffer_property(handle, WMTCommandBufferPropertyGPUStartTime); }
  uint64_t gpuEndTime() const { return MTLCommandBuffer_property(handle, WMTCommandBufferPropertyGPUEndTime); }

  RenderCommandEncoder renderCommandEncoder(WMTRenderPassInfo &info, const WMTSampleBufferAttachmentInfo &samples) const {
    return RenderCommandEncoder{MTLCommandBuffer_sampledCommandEncoder(handle, WMTSampledRender, &samples, &info)};
  }
  ComputeCommandEncoder computeCommandEncoder(const WMTSampleBufferAttachmentInfo &samples, bool concurrent = false) const {
    return ComputeCommandEncoder{MTLCommandBuffer_sampledCommandEncoder(
        handle, concurrent ? WMTSampledConcurrentCompute : WMTSampledCompute, &samples, nullptr
    )};
  }
  AccelerationStructureCommandEncoder
  accelerationStructureCommandEncoder(const WMTSampleBufferAttachmentInfo &samples) const {
    return AccelerationStructureCommandEncoder{
        MTLCommandBuffer_sampledCommandEncoder(handle, WMTSampledAccelerationStructure, &samples, nullptr)
    };
  }
};

struct Metal4ComputeCommands : ComputeCommands {
  static void encode(obj_handle_t encoder, const wmtcmd_base *commands) {
    MTL4CommandEncoder_encodeCommands(encoder, WMTMetal4Compute, commands);
  }
};

// a fence waits before every stage of the work encoded after it, and is updated after every stage of the work before
// it. the encoder is then no ordering point: its end leaves the buffer's fence as it was
class Metal4ComputeCommandEncoder : public StageCommandEncoder<Metal4ComputeCommands> {
public:
  using StageCommandEncoder::encodeCommands;
  void encodeCommands(const wmtcmd_blit_nop *head) const {
    MTL4CommandEncoder_encodeCommands(handle, WMTMetal4Blit, reinterpret_cast<const wmtcmd_base *>(head));
  }
  void encodeCommands(const wmtcmd_accelerationstructure_nop *head) const {
    MTL4CommandEncoder_encodeCommands(
        handle, WMTMetal4AccelerationStructure, reinterpret_cast<const wmtcmd_base *>(head)
    );
  }
  void endEncoding() const { MTL4CommandEncoder_endEncoding(handle, false); }
  void endSegment() const { MTL4CommandEncoder_endEncoding(handle, true); }
  void copyFromBuffer(
      Buffer source, uint64_t source_offset, Buffer destination, uint64_t destination_offset, uint64_t size
  ) const {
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

class Metal4CommandBuffer : public ScalingCommandBuffer<true> {
public:
  MB_METHODS(MB_MTL4COMMANDBUFFER_CALLS)

  void pushDebugGroup(String name) const { MTLCommandBuffer_pushDebugGroup(handle, name); }
  void popDebugGroup() const { MTLCommandBuffer_popDebugGroup(handle); }
  WMTCommandBufferStatus status() const { return WMTCommandBufferStatus(feedback().status); }
  Error error() const { return Error{feedback().error}; }
  uint64_t gpuStartTime() const { return feedback().gpu_start; }
  uint64_t gpuEndTime() const { return feedback().gpu_end; }

  Metal4RenderCommandEncoder renderCommandEncoder(WMTRenderPassInfo &info) const {
    return Metal4RenderCommandEncoder{MTL4CommandBuffer_encoder(handle, WMTMetal4Render, &info, nullptr)};
  }
  Metal4RenderCommandEncoder renderCommandEncoder(WMTRenderPassInfo &info, WMTSampleBufferAttachmentInfo &sample) const {
    return Metal4RenderCommandEncoder{MTL4CommandBuffer_encoder(handle, WMTMetal4Render, &info, &sample)};
  }
  Metal4ComputeCommandEncoder computeCommandEncoder(bool) const {
    return Metal4ComputeCommandEncoder{MTL4CommandBuffer_encoder(handle, WMTMetal4Compute, nullptr, nullptr)};
  }
  Metal4ComputeCommandEncoder computeCommandEncoder(WMTSampleBufferAttachmentInfo &sample, bool = false) const {
    return Metal4ComputeCommandEncoder{MTL4CommandBuffer_encoder(handle, WMTMetal4Compute, nullptr, &sample)};
  }
  Metal4ComputeCommandEncoder blitCommandEncoder() const { return computeCommandEncoder(false); }
  Metal4ComputeCommandEncoder blitCommandEncoderWithSampleBuffers(WMTSampleBufferAttachmentInfo *sample, uint64_t) const {
    return computeCommandEncoder(*sample);
  }
  Metal4ComputeCommandEncoder accelerationStructureCommandEncoder() const { return computeCommandEncoder(false); }
  Metal4ComputeCommandEncoder accelerationStructureCommandEncoder(WMTSampleBufferAttachmentInfo &sample) const {
    return computeCommandEncoder(sample);
  }
  void presentDrawable(MetalDrawable drawable) const { MTL4CommandBuffer_present(handle, drawable, 0); }
  void presentDrawableAfterMinimumDuration(MetalDrawable drawable, double after) const {
    MTL4CommandBuffer_present(handle, drawable, after);
  }
};

class MTL4CommandQueue : public Object {
public:
  MB_METHODS(MB_MTL4COMMANDQUEUE_CALLS)

  template <typename Operations>
  void updateMappings(Object resource, bool texture, Object heap, const Operations &operations) const {
    MTL4CommandQueue_updateMappings(handle, resource.handle, texture, heap.handle, operations.data(), operations.size());
  }
  template <typename Operations>
  void copyMappings(Object source, Object destination, bool texture, const Operations &operations) const {
    MTL4CommandQueue_copyMappings(
        handle, source.handle, destination.handle, texture, operations.data(), operations.size()
    );
  }
  void signalEvent(Event event, uint64_t value) const { MTL4CommandQueue_event(handle, event.handle, value, false); }
  void waitForEvent(Event event, uint64_t value) const { MTL4CommandQueue_event(handle, event.handle, value, true); }
};

class CommandQueue : public Object {
public:
  MB_METHODS(MB_COMMANDQUEUE_CALLS)
};

class Function : public Object {};

class Library : public Object {
public:
  MB_METHODS(MB_LIBRARY_CALLS)
};

class BinaryArchive : public Object {
public:
  MB_METHODS(MB_BINARYARCHIVE_CALLS)

  // false when Metal faulted writing it: the archive is then not to be used or released (MTLBinaryArchive_serialize)
  bool serialize(const char *url, Reference<Error> &error) const {
    return MTLBinaryArchive_serialize(handle, url, error.out());
  }
};

class IndirectCommandBuffer : public Resource {};

class Device : public Object {
public:
  MB_METHODS(MB_DEVICE_CALLS)

  // whether Metal keeps a placement sparse texture's tail (MTLDevice_sparseTailHolds), and the tail: first mip, bytes
  bool sparseTailHolds(
      const WMTTextureInfo &info, uint32_t block_width, uint32_t block_height, uint32_t block_bytes,
      std::pair<uint64_t, uint64_t> &tail
  ) const {
    return MTLDevice_sparseTailHolds(handle, &info, block_width, block_height, block_bytes, &tail.first, &tail.second);
  }

  Reference<Library> newLibrary(const void *bytecode, uint64_t bytecode_length, Reference<Error> &error) const {
    auto data = DispatchData_alloc_init(reinterpret_cast<uintptr_t>(bytecode), bytecode_length);
    auto ret = Reference<Library>(MTLDevice_newLibrary(handle, data, error.out()));
    NSObject_release(data);
    return ret;
  }

  Reference<Library> newLibraryWithSource(std::string_view view, Reference<Error> &error) const {
    return Reference<Library>(MTLDevice_newLibraryWithSource(handle, view.data(), view.length(), error.out()));
  }

  Reference<ComputePipelineState> newComputePipelineState(
      const Function &compute_function, bool tgsize_is_multiple_of_sgwidth, Reference<Error> &error
  ) const {
    WMTComputePipelineInfo info{};
    info.compute_function = compute_function;
    info.tgsize_is_multiple_of_sgwidth = tgsize_is_multiple_of_sgwidth;
    return newComputePipelineState(info, error);
  }

  Reference<ComputePipelineState> newComputePipelineState(const Function &compute_function, Reference<Error> &error) const {
    return newComputePipelineState(compute_function, false, error);
  }

  WMTFXTemporalScalerSupport temporalScalerSupport() const {
    WMTFXTemporalScalerSupport support;
    MTLDevice_temporalScalerSupport(handle, &support);
    return support;
  }
};

inline Reference<Array<Device>> CopyAllDevices() { return Reference<Array<Device>>(WMTCopyAllDevices()); }

class CaptureManager : public Object {
public:
  MB_METHODS(MB_CAPTUREMANAGER_CALLS)
};

class DeveloperHUDProperties : public Object {
public:
  MB_METHODS(MB_DEVELOPERHUD_CALLS)
};

class CacheReader : public Object {
public:
  MB_METHODS(MB_CACHEREADER_CALLS)

  template <typename K> Reference<DispatchData> get(const K &key) const {
    return get(reinterpret_cast<const void *>(&key), sizeof(key));
  }
};

class CacheWriter : public Object {
public:
  MB_METHODS(MB_CACHEWRITER_CALLS)

  template <typename K> void set(const K &key, DispatchData value) const {
    set(reinterpret_cast<const void *>(&key), sizeof(key), value);
  }
};

#undef MB_METHODS
#undef MB_CPP_OWN
#undef MB_CPP_BORROW
#undef MB_CPP_RET
#undef MB_CPP_VOID
#undef MB_CPP_S_OWN
#undef MB_CPP_S_BORROW
#undef WMT_CPP_DECL_MB_VAL
#undef WMT_CPP_DECL_MB_DEF
#undef WMT_CPP_DECL_MB_OBJ
#undef WMT_CPP_DECL_MB_REF
#undef WMT_CPP_DECL_MB_CREF
#undef WMT_CPP_DECL_MB_OUT
#undef WMT_CPP_DECL_MB_ERR
#undef WMT_CPP_DECL_MB_PTR
#undef WMT_CPP_DECL_EMPTY
#undef WMT_CPP_ARG_MB_VAL
#undef WMT_CPP_ARG_MB_DEF
#undef WMT_CPP_ARG_MB_OBJ
#undef WMT_CPP_ARG_MB_REF
#undef WMT_CPP_ARG_MB_CREF
#undef WMT_CPP_ARG_MB_OUT
#undef WMT_CPP_ARG_MB_ERR
#undef WMT_CPP_ARG_MB_PTR
#undef WMT_CPP_ARG_EMPTY

inline Reference<Object> MakeAutoreleasePool() { return Reference<Object>(NSAutoreleasePool_alloc_init()); }
inline Reference<PresentStatistics> MakePresentStatistics() { return Reference<PresentStatistics>(WMTPresentStatistics_new()); }
inline Reference<String> MakeString(const char *data, WMTStringEncoding encoding) {
  return Reference<String>(NSString_alloc_init(data, encoding));
}
inline Reference<DispatchData> MakeDispatchData(uint64_t native_ptr, uint64_t length) {
  return Reference<DispatchData>(DispatchData_alloc_init(native_ptr, length));
}
inline Reference<DispatchData> MakeDispatchData(void *native_ptr, uint64_t length) {
  return Reference<DispatchData>(DispatchData_alloc_init(reinterpret_cast<uintptr_t>(native_ptr), length));
}

inline Object CreateMetalViewFromHWND(intptr_t hwnd, const WMTWindowPlacement &placement, Device device, MetalLayer &layer) {
  return {::CreateMetalViewFromHWND(hwnd, &placement, device.handle, &layer.handle)};
}
inline void ReleaseMetalView(Object view) { ::ReleaseMetalView(view.handle); }
inline bool SetMetalViewPlacement(Object view, const WMTWindowPlacement &placement) {
  return ::MetalView_setPlacement(view.handle, &placement);
}
inline bool IsMetalViewOccluded(Object view) { return view && ::MetalView_isOccluded(view.handle); }
inline bool WaitMetalViewVisible(Object view, uint32_t timeout_ms) {
  return !view || ::MetalView_waitUntilVisible(view.handle, timeout_ms);
}

inline void InitializeRenderPassInfo(WMTRenderPassInfo &info) {
  std::memset(&info, 0, sizeof(WMTRenderPassInfo));
  for (unsigned i = 0; i < 8; i++) {
    info.colors[i].store_action = WMTStoreActionStore;
    info.colors[i].clear_color.a = 1.0f;
  }
  info.stencil.load_action = WMTLoadActionClear;
  info.depth.load_action = WMTLoadActionClear;
  info.depth.clear_depth = 1.0f;
}

// what a pipeline has whatever its stages before the rasterizer are
template <typename PipelineInfo> inline void InitializeRasterInfo(PipelineInfo &info) {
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
}

inline void InitializeRenderPipelineInfo(WMTRenderPipelineInfo &info) {
  info = {};
  InitializeRasterInfo(info);
  info.input_primitive_topology = WMTPrimitiveTopologyClassUnspecified;
  info.max_tessellation_factor = 16.0f;
  info.tessellation_factor_step = WMTTessellationFactorStepFunctionConstant;
  info.tessellation_partition_mode = WMTTessellationPartitionModePow2;
  info.tessellation_output_winding_order = WMTWindingClockwise;
}

inline void InitializeComputePipelineInfo(WMTComputePipelineInfo &info) {
  info = {};
}

inline void InitializeMeshRenderPipelineInfo(WMTMeshRenderPipelineInfo &info) {
  info = {};
  InitializeRasterInfo(info);
}

inline void InitializeTileRenderPipelineInfo(WMTTileRenderPipelineInfo &info) {
  info = {};
  for (unsigned i = 0; i < 8; i++)
    info.color_formats[i] = WMTPixelFormatInvalid;
  info.raster_sample_count = 1;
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
  ~SharedNameHold() { keep(NULL_OBJECT_HANDLE); }

  void keep(obj_handle_t object) {
    if (held_)
      WMTBootstrapKeep(name_.c_str(), object);
    held_ = false;
  }
};

} // namespace WMT
