/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#pragma once
#include "d3d12.h"
#include "d3d12_command_encoder.hpp"
#include "d3d12_deferred_pipeline.hpp"
#include "d3d12_descriptor_heap.hpp"
#include "d3d12_device_interfaces.hpp"
#include "d3d12_shader_parse_cache.hpp"
#include "d3d12_recording_arena.hpp"
#include "dxgi1_2.h"
#include "dxgi_interfaces.h"
#include "airconv_public.h"
#include "mullion_buffer.hpp"
#include "mullion_command.hpp"
#include "mullion_diag.hpp"
#include "mullion_fence.hpp"
#include "mullion_format.hpp"
#include "mullion_info.hpp"
#include "mullion_presenter.hpp"
#include "mullion_ring_bump_allocator.hpp"
#include "mullion_sampler.hpp"
#include "mullion_memory.hpp"
#include "mullion_shader_cache.hpp"
#include "mullion_texture.hpp"
#include "com/com_pointer.hpp"
#include "log/log.hpp"
#include "sha1/sha1_util.hpp"
#include "util_svector.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#define IMPLEMENT_ME                                                                                                   \
  do {                                                                                                                 \
    Logger::err(str::format(__FILE__, ":", __FUNCTION__, "(", __LINE__, ") is not implemented."));                     \
    abort();                                                                                                           \
    __builtin_unreachable();                                                                                           \
  } while (0);

// ID3D12DeviceConfiguration1 from DirectX-Headers, d3d12.h; the installed SDK declares only its base.
#ifndef __ID3D12DeviceConfiguration1_INTERFACE_DEFINED__
MIDL_INTERFACE("ed342442-6343-4e16-bb82-a3a577874e56")
ID3D12DeviceConfiguration1 : public ID3D12DeviceConfiguration {
  virtual HRESULT STDMETHODCALLTYPE CreateVersionedRootSignatureDeserializerFromSubobjectInLibrary(
      const void *Library, SIZE_T Size, LPCWSTR Name, REFIID riid, void **Deserializer
  ) = 0;
};
__CRT_UUID_DECL(ID3D12DeviceConfiguration1, 0xed342442, 0x6343, 0x4e16, 0xbb, 0x82, 0xa3, 0xa5, 0x77, 0x87, 0x4e, 0x56)
#endif

#ifndef __ID3D12GraphicsCommandList8_INTERFACE_DEFINED__
#define __ID3D12GraphicsCommandList8_INTERFACE_DEFINED__
/** ID3D12GraphicsCommandList8 as the D3D12 headers declare it: ID3D12GraphicsCommandList7 plus per-face stencil references. */
MIDL_INTERFACE("ee936ef9-599d-4d28-938e-23c4ad05ce51")
ID3D12GraphicsCommandList8 : public ID3D12GraphicsCommandList7 {
  virtual void STDMETHODCALLTYPE OMSetFrontAndBackStencilRef(UINT FrontStencilRef, UINT BackStencilRef) = 0;
};
__CRT_UUID_DECL(ID3D12GraphicsCommandList8, 0xee936ef9, 0x599d, 0x4d28, 0x93, 0x8e, 0x23, 0xc4, 0xad, 0x05, 0xce, 0x51)
// DirectX-Headers, d3d12.idl; absent from the installed SDK together with interface 8
constexpr auto D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2 = (D3D12_PIPELINE_STATE_SUBOBJECT_TYPE)26;
struct D3D12_DEPTH_STENCILOP_DESC1 {
  D3D12_STENCIL_OP StencilFailOp, StencilDepthFailOp, StencilPassOp;
  D3D12_COMPARISON_FUNC StencilFunc;
  UINT8 StencilReadMask, StencilWriteMask;
};
struct D3D12_DEPTH_STENCIL_DESC2 {
  BOOL DepthEnable;
  D3D12_DEPTH_WRITE_MASK DepthWriteMask;
  D3D12_COMPARISON_FUNC DepthFunc;
  BOOL StencilEnable;
  D3D12_DEPTH_STENCILOP_DESC1 FrontFace, BackFace;
  BOOL DepthBoundsTestEnable;
};
#endif

#ifndef __ID3D12GraphicsCommandList9_INTERFACE_DEFINED__
#define __ID3D12GraphicsCommandList9_INTERFACE_DEFINED__
/** ID3D12GraphicsCommandList9 as the D3D12 headers declare it: dynamic depth bias and index buffer strip cut. */
MIDL_INTERFACE("34ed2808-ffe6-4c2b-b11a-cabd2b0c59e1")
ID3D12GraphicsCommandList9 : public ID3D12GraphicsCommandList8 {
  virtual void STDMETHODCALLTYPE RSSetDepthBias(FLOAT DepthBias, FLOAT DepthBiasClamp, FLOAT SlopeScaledDepthBias) = 0;
  virtual void STDMETHODCALLTYPE IASetIndexBufferStripCutValue(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE IBStripCutValue) = 0;
};
__CRT_UUID_DECL(ID3D12GraphicsCommandList9, 0x34ed2808, 0xffe6, 0x4c2b, 0xb1, 0x1a, 0xca, 0xbd, 0x2b, 0x0c, 0x59, 0xe1)
#endif

// the Agility SDK version this core implements (d3d12.cpp), which a device's configuration tells too
extern "C" __declspec(dllexport) const UINT D3D12SDKVersion;

namespace mullion {

class AsyncPresenter;
class SpatialScaler;
class FrameLatency;

bool ExperimentalShaderModelsEnabled();
HRESULT DeserializeLibraryRootSignature(const void *Library, SIZE_T Size, LPCWSTR Name, REFIID riid, void **Deserializer);
// the root signature a DXIL library defines as the global or local root signature subobject of a name
HRESULT CreateLibraryRootSignature(
    class MTLD3D12Device *pDevice, const void *pLibrary, SIZE_T LibraryLength, LPCWSTR Name, REFIID riid,
    void **ppRootSignature
);

// a subobject a DXIL library defines, of the kinds a state object takes from one: their numbers are D3D12's
// subobject types
struct LibrarySubobject {
  D3D12_STATE_SUBOBJECT_TYPE type;
  std::wstring name;
  // a root signature, serialized
  std::span<const uint8_t> bytes;
  // an association's subobject, then its exports; a hit group's any hit, closest hit and intersection shaders
  std::vector<std::wstring> names;
  // a shader config's payload and attribute sizes, a pipeline config's depth and flags, or state object flags
  uint32_t values[2]{};
};
std::vector<LibrarySubobject> ReadSubobjects(const D3D12_SHADER_BYTECODE &Library);


// Metal's GPU timestamps count nanoseconds on Apple GPUs: sampleTimestamps advances them by 1e9 a second, as D3D11
// reports for its timestamp queries
constexpr uint64_t kGPUTimestampFrequency = 1'000'000'000;

class MTLD3D12CommandAllocator;
class MTLD3D12Device;

// an address shared by several placements can name a different one from the one the application keeps alive
using BufferAliases = std::vector<Rc<BufferAllocation>>;

struct AccelerationStructure;
using AccelerationStructures = std::map<D3D12_GPU_VIRTUAL_ADDRESS, std::shared_ptr<AccelerationStructure>>;

class MTLD3D12GraphicsCommandList : public ID3D12GraphicsCommandList9 {
public:
  EncoderData *entry;
  size_t encoder_count;
  // the allocator the closed list recorded into, which a queue keeps until the list has run
  MTLD3D12CommandAllocator *recorded_on = nullptr;
  // only the queue's list has this table. it resolves deferred commands immediately, but a failed
  // recording must leave the device's earlier structures in place for the retry.
  std::optional<AccelerationStructures> staged_structures;
};

class MTLD3D12CommandAllocator : public ID3D12CommandAllocator {
public:
  // lists of the allocator's that queues have taken and that have not completed: their recording must stay
  std::atomic<uint32_t> pending{0};
  virtual HRESULT STDMETHODCALLTYPE CreateCommandList(
      UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12PipelineState *pInitialPipelineState, REFIID riid,
      void **ppCommandList
  ) = 0;
};

extern const std::string dump_frames;

class MTLD3D12CommandQueue : public ID3D12CommandQueue {
public:
  // `swapchain` owns the presenter and what it draws with: a present the queue holds back keeps it. `copies` take
  // `previous` onto every slice of `backbuffer` first; `view` of it is shown, upscaled into `upscaled` by `scaler`
  // (MetalFX) where they are given
  virtual HRESULT Present(
      IUnknown *swapchain, Presenter *presenter, ID3D12Resource *backbuffer, TextureViewKey view,
      FrameLatency *latency, double after, uint64_t id, uint64_t number, ID3D12Resource *previous = nullptr,
      std::vector<PresentCopy> copies = {}, SpatialScaler *scaler = nullptr, WMT::Texture upscaled = {},
      bool occluded = false, UINT flags = 0, AsyncPresenter *async_presenter = nullptr
  ) = 0;
  // true while the queue holds its work behind a Wait for a fence value no Signal has given yet: what it was given
  // completes only once the application signals it
  virtual bool HoldsWork() = 0;
};

// dxgiformat.h of the toolchain ends before the sampler feedback formats
constexpr auto DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE = (DXGI_FORMAT)189;
constexpr auto DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE = (DXGI_FORMAT)190;

constexpr bool
IsSamplerFeedback(DXGI_FORMAT Format) {
  return Format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE ||
         Format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE;
}

struct AccelerationStructureInputs;
struct CompactedSize;

inline D3D12_RESOURCE_DESC
WithoutMipRegion(const D3D12_RESOURCE_DESC1 &desc1) {
  return {desc1.Dimension, desc1.Alignment, desc1.Width,      desc1.Height, desc1.DepthOrArraySize,
          desc1.MipLevels, desc1.Format,    desc1.SampleDesc, desc1.Layout, desc1.Flags};
}

// a resource's name (ID3D12Object::SetName) as its Metal object's label, where a capture may be taken
// (MTL_CAPTURE_ENABLED=1, read once): a capture then names each texture and buffer as the application does
inline void
LabelForCapture(obj_handle_t object, const WCHAR *name) {
  static const bool capturable = env::getEnvVar("MTL_CAPTURE_ENABLED") == "1";
  if (!capturable || !object || !name)
    return;
  int length = WideCharToMultiByte(CP_UTF8, 0, name, -1, nullptr, 0, nullptr, nullptr);
  if (length <= 0)
    return;
  std::string label(length, '\0');
  WideCharToMultiByte(CP_UTF8, 0, name, -1, label.data(), length, nullptr, nullptr);
  // setLabel: of any Metal object (MTLCommandEncoder_setLabel sends it as it is). the string is owned and released
  // here: an autoreleased one would leak on a thread with no pool, as an application's is
  auto string = WMT::MakeString(label.c_str(), WMTUTF8StringEncoding);
  MTLCommandEncoder_setLabel(object, string.handle);
}

// a compressed texture may need one texture per mip for uncompressed views and one per other compressed family.
// the owner registers each allocation once, then publishes the whole set to command lists and descriptor writers.
struct D3D12BlockViews {
  struct Twin {
    uint32_t family;
    MTL_DXGI_FORMAT_DESC format;
    Rc<Texture> texture;
  };
  MTLD3D12Device *device;
  bool writable;
  MTL_DXGI_FORMAT_DESC source, block{};
  std::vector<Rc<Texture>> blocks;
  std::vector<Twin> twins;
  D3D12BlockViews(MTLD3D12Device *device, bool writable, MTL_DXGI_FORMAT_DESC source)
      : device(device), writable(writable), source(source) {}
  D3D12BlockViews(const D3D12BlockViews &) = delete;
  D3D12BlockViews &operator=(const D3D12BlockViews &) = delete;
  ~D3D12BlockViews();
};

class MTLD3D12Resource : public ID3D12Resource2 {
protected:
  std::unique_ptr<const D3D12BlockViews> block_views_;

public:
  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
  Rc<Texture> texture;
  Rc<Buffer> buffer;
  // which of a reserved texture's tiles are mapped, as D3D12 numbers them (MTLD3D12CommandQueue::Settle)
  std::vector<bool> mapped_tiles;
  // a reserved texture whose Metal texture is not sparse, as Metal would lose some mips of the sparse one
  // (MTLD3D12Device::SparseTailHolds): it holds all of its memory, and mapping its tiles changes nothing in Metal
  bool dense_tiles = false;
  // a sampler feedback map's description as its application gave it: `texture` has one R32_UINT texel per mip region
  // (TranscodeFeedback in mullion_command_feedback.hpp)
  std::optional<D3D12_RESOURCE_DESC1> feedback;
  const D3D12BlockViews *BlockViews() const {
    return block_views_.get();
  }

  HRESULT STDMETHODCALLTYPE
  GetProtectedResourceSession(REFIID riid, void **ppProtectedSession) override {
    if (ppProtectedSession)
      *ppProtectedSession = nullptr;
    return E_NOINTERFACE;
  }

  D3D12_RESOURCE_DESC1 *STDMETHODCALLTYPE
  GetDesc1(D3D12_RESOURCE_DESC1 *__ret) override {
    D3D12_RESOURCE_DESC desc;
    GetDesc(&desc);
    *__ret = feedback.value_or(D3D12_RESOURCE_DESC1{
        desc.Dimension, desc.Alignment, desc.Width, desc.Height, desc.DepthOrArraySize, desc.MipLevels,
        desc.Format, desc.SampleDesc, desc.Layout, desc.Flags, {}
    });
    return __ret;
  }

  virtual HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) = 0;

  virtual HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(
      ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) = 0;

  virtual HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) = 0;

  virtual HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) = 0;

  virtual void STDMETHODCALLTYPE GetResourceTiling(
      UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo, D3D12_TILE_SHAPE *StandardTileShape,
      UINT *SubresourceTilingCount, UINT FirstSubresourceTiling, D3D12_SUBRESOURCE_TILING *SubresourceTilings
  ) = 0;

  // a handle that shares the resource (ID3D12Device::CreateSharedHandle): only a committed texture on a shared heap
  // is shared so far, others are E_NOTIMPL
  virtual HRESULT
  CreateSharedHandle(const SECURITY_ATTRIBUTES *attributes, DWORD access, const WCHAR *name, HANDLE *handle) {
    return E_NOTIMPL;
  }
};

// GetResourceTiling of a resource that is not reserved, which has no tiles: no tiles, a zero packed mip description
// and tile shape, and no subresource tilings, as vkd3d-proton gives
inline void
NoTiling(UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo, D3D12_TILE_SHAPE *StandardTileShape,
         UINT *SubresourceTilingCount) {
  if (TotalTileCount)
    *TotalTileCount = 0;
  if (PackedMipInfo)
    *PackedMipInfo = {};
  if (StandardTileShape)
    *StandardTileShape = {};
  if (SubresourceTilingCount)
    *SubresourceTilingCount = 0;
}

// a resource's tiles as D3D12 numbers them (MTLD3D12Resource::GetResourceTiling)
struct Tiling {
  std::vector<D3D12_SUBRESOURCE_TILING> subresources;
  D3D12_PACKED_MIP_INFO packed{};
  D3D12_TILE_SHAPE shape{};
  UINT total = 0, mips = 1, standard = 0, standard_per_slice = 0, packed_per_slice = 0;
  bool texture, volume;

  Tiling(ID3D12Resource *pResource) {
    D3D12_RESOURCE_DESC desc;
    pResource->GetDesc(&desc);
    texture = desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER;
    volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    mips = texture ? desc.MipLevels : 1;
    UINT slices = texture && desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1;
    UINT count = mips * slices;
    subresources.resize(count);
    static_cast<MTLD3D12Resource *>(pResource)->GetResourceTiling(
        &total, &packed, &shape, &count, 0, subresources.data()
    );
    // standard mips of every slice come first, then each slice's packed tail
    standard = packed.NumPackedMips ? packed.StartTileIndexInOverallResource : total;
    standard_per_slice = standard / slices;
    packed_per_slice = packed.NumTilesForPackedMips / slices;
  }

  // the tile a region's `n`th tile is: in a box, walking x, then y, then z; otherwise the next ones in number
  UINT
  index(const D3D12_TILED_RESOURCE_COORDINATE &c, const D3D12_TILE_REGION_SIZE &size, UINT n) const {
    auto &sub = subresources[c.Subresource];
    if (sub.StartTileIndexInOverallResource == D3D12_PACKED_TILE)
      return packed.StartTileIndexInOverallResource + c.Subresource / mips * packed_per_slice + c.X + n;
    UINT x = c.X, y = c.Y, z = c.Z;
    if (size.UseBox) {
      x += n % size.Width, y += n / size.Width % size.Height, z += n / (size.Width * size.Height);
      n = 0;
    }
    // an array's depth is the same mip of the next slices; a volume's is its own
    auto &at = volume ? sub : subresources[c.Subresource + z * mips];
    return at.StartTileIndexInOverallResource + x + at.WidthInTiles * (y + (volume ? at.HeightInTiles * z : 0)) + n;
  }

  // where a tile is in Metal's terms: level, slice and tile coordinates; packed tiles are the tail's, along x
  WMTSparseTextureMapping
  place(UINT tile) const {
    if (tile >= standard) {
      UINT r = tile - standard;
      return {0, {r % packed_per_slice, 0, 0}, {1, 1, 1}, packed.NumStandardMips, r / packed_per_slice};
    }
    UINT slice = tile / standard_per_slice, r = tile % standard_per_slice, mip = 0;
    while (mip + 1 < packed.NumStandardMips && subresources[mip + 1].StartTileIndexInOverallResource <= r)
      mip++;
    auto &sub = subresources[mip];
    r -= sub.StartTileIndexInOverallResource;
    return {0, {r % sub.WidthInTiles, r / sub.WidthInTiles % sub.HeightInTiles, r / (sub.WidthInTiles * sub.HeightInTiles)},
            {1, 1, 1}, mip, slice};
  }
};

class MTLD3D12Heap : public ID3D12Heap {
public:
  virtual void PrepareTiles() = 0;
  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
  WMT::Reference<WMT::Heap> heap;
  std::shared_ptr<void> memory;
  // a width whose Metal allocation fits in the same D3D placement units, at any valid offset
  std::atomic<UINT64> fitting_buffer_width{0};
  // a heap of textures alone that the CPU never reaches is private, as its textures then are (Metal places only
  // resources of the heap's storage mode)
  bool private_storage = false;
};

struct Reached {
  std::atomic<uint64_t> value;

  virtual ~Reached() = default;

  // a signal runs those that wait for its value or less, each once and before it returns. what waited is not asked
  // again when the value is taken back: a queue's Wait is over once the fence has had its value (vkd3d-proton's
  // test_cpu_signal_fence and test_fence_signal_availability have both from Windows)
  void
  Reach(uint64_t reached, bool terminal = false) {
    // a callback's captures may reenter the fence when released. destroy them after unlocking.
    small_vector<std::function<void()>, 1> done;
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (terminal_)
      return;
    terminal_ = terminal;
    value = reached;
    std::erase_if(waiting_, [&](auto &wait) {
      return wait.first <= reached && (wait.second(), done.push_back(std::move(wait.second)), true);
    });
  }

  void
  Expect(uint64_t expected, std::function<void()> &&reached) {
    std::lock_guard<mullion::mutex> lock(mutex_);
    if (Ready(expected))
      reached();
    else
      waiting_.emplace_back(expected, std::move(reached));
  }

  void
  Wait(uint64_t expected) {
    std::unique_lock lock(mutex_);
    if (Ready(expected))
      return;
    // a rewind cannot undo the notification. the caller takes the lock back before either local dies.
    mullion::condition_variable changed;
    bool done = false;
    waiting_.emplace_back(expected, [&] {
      done = true;
      changed.notify_one();
    });
    changed.wait(lock, [&] { return done; });
  }

protected:
  // a shared event can have reached the value independently. arm its notification if it has not.
  virtual bool
  CheckOrWatch(uint64_t) {
    return false;
  }

private:
  bool
  Ready(uint64_t expected) {
    return expected <= value || CheckOrWatch(expected);
  }

  mullion::mutex mutex_;
  bool terminal_ = false;
  std::vector<std::pair<uint64_t, std::function<void()>>> waiting_;
};

class MTLD3D12Fence : public ID3D12Fence1 {
public:
  std::shared_ptr<Reached> completion;
  // a Signal of a Metal 4 queue to the fence, with what says on the GPU that it is there: the queue's completion event
  // at the command buffer the Signal follows. a Wait of a queue of the same device waits for that on the GPU, not for
  // the CPU to see the value (MTLD3D12CommandQueue::Wait), once the buffer is `committed`
  struct Following {
    uint64_t value = 0;
    const void *device = nullptr;
    WMT::Reference<WMT::SharedEvent> event;
    uint64_t seq = 0;
    bool committed = false;
    // the CPU has yet to write timestamps up to `seq` to a readback buffer, which work behind a GPU wait could write
    // first: a Wait waits until the CPU sees the value
    bool cpu = false;
    // the queue's retirement, where the CPU stores its timestamps, draws through GDI and releases the frame latency.
    // work behind a GPU wait retires after it (MTLD3D12CommandQueue's Gate::Retire)
    std::shared_ptr<Reached> retired;
  };
  // a Wait whose queue holds its work behind a gate until the fence is at `value`: the first Signal to that value
  // opens it once the Signal's command buffer is committed, and the queue waits for it on the GPU
  struct Opener {
    uint64_t value;
    const void *device;
    std::shared_ptr<std::atomic<bool>> closed;
    std::function<void(const Following &)> open;
  };
  mullion::mutex following_mutex;
  // the Signals of Metal 4 queues not yet seen reached, in the order of their values, each from when its queue comes
  // to it: a Wait follows the first that reaches its value, and only once that one is committed. a later Signal's
  // command buffer can wait on the GPU for work behind that Wait: two queues that signal each other a frame apart
  // (Unreal's async compute) then wait for each other until Metal gives up, some 4 seconds on (Subnautica 2). its
  // queue commits it behind its Waits, and another thread can open those first, so a later Signal can be committed
  // before an earlier one
  std::deque<Following> following;
  static constexpr size_t kFollowed = 64;
  std::vector<Opener> openers;
  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
  // the fence's value from now on, which a shared fence also gives the devices it is shared with
  virtual void Signaled(uint64_t value) = 0;
  // a new handle that shares the fence (ID3D12Device::CreateSharedHandle); E_INVALIDARG for a fence that is not shared
  virtual HRESULT CreateSharedHandle(const SECURITY_ATTRIBUTES *attributes, const WCHAR *name, HANDLE *handle) = 0;
};

class MTLD3D12RootSignature : public ID3D12RootSignature {
public:
  virtual UINT GetBlob(const void **ppBlob) = 0;

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;

  // the SHA-1 of its serialized description, taken once: what names it in the keys of pipelines and of the shaders
  // converted for it
  Sha1Digest Digest;
  // D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT, which a pipeline with stream output needs of it
  bool StreamOutput;
  uint32_t UploadQwords;
  uint32_t ParameterSlots;
  uint32_t const *SlotQwordOffsets;
  // each parameter's type, beside its offset
  D3D12_ROOT_PARAMETER_TYPE const *SlotTypes;
  // how many 32-bit values each parameter of constants has; 0 for the others
  uint32_t const *SlotConstants;
  // the first parameter of at most 64 constants a pixel shader can read (RootConstants); ~0u without
  uint32_t PixelConstantsSlot = ~0u;
  // the root arguments holding the CBV/SRV/UAV and sampler heaps' GPU addresses, for directly indexed heaps
  // (D3D12_ROOT_SIGNATURE_FLAG_*_HEAP_DIRECTLY_INDEXED); ~0u without
  uint32_t ResourceHeapQword = ~0u;
  uint32_t SamplerHeapQword = ~0u;
  // a sampler its shaders read may be written after a command list is recorded (a version 1.0 sampler table, a range
  // with D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, a directly indexed sampler heap), later than a draw can
  // check what the device's samplers need (MTLD3D12PipelineState::left_out)
  bool LateSamplers = false;
  // the root argument holding the lock table of 64-bit atomics (MTLD3D12Device::GetAtomicLocks), in every one
  uint32_t AtomicLocksQword;
  // the most any root signature uploads: a qword per parameter (a DWORD of root cost at least), then the two heaps and
  // the lock table
  static constexpr uint32_t kMaxUploadQwords = D3D12_MAX_ROOT_COST + 3;

  std::span<const uint64_t> EncodedStaticSamplers;
  // a local root signature's, in a buffer of its own: its shaders have no argument for them, and are compiled with
  // their GPU address
  uint64_t StaticSamplersAddress = 0;
};

class MTLD3D12StateObject : public ID3D12StateObject {
public:
  std::string name;
  // the pipeline that dispatches rays through the state object's shaders, its function table, and the ray flags
  // every TraceRay of it has
  virtual bool
  GetPipeline(WMT::ComputePipelineState &Pipeline, WMT::VisibleFunctionTable &Table, uint32_t &Flags) = 0;
};

class MTLD3D12CommandSignature : public ID3D12CommandSignature {
public:
  D3D12_INDIRECT_ARGUMENT_TYPE CommandType;
  UINT ByteStride;
  UINT UpdateRootArguments : 1;
  UINT UpdateVertexBuffers : 1;
  UINT UpdateIndexBuffer   : 1;

  bool
  BindsBuffers() const {
    // even an unchanged index view supplies a vertex shader's bounds and draw arguments.
    return CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED || UpdateRootArguments || UpdateVertexBuffers ||
           UpdateIndexBuffer;
  }

  // what D3D12 resets after ExecuteIndirect: the root argument dwords the signature sets (constants become 0, root
  // views NULL), as (offset, count), and the vertex buffer slots it binds (NULL); the index buffer when it binds one
  std::vector<std::pair<uint32_t, uint32_t>> ResetRootDwords;
  uint32_t ResetVertexBuffers = 0;
  // the buffers a command of its indirect command buffers sets, past the highest index, per stage: Metal reserves room
  // for that many in each command (MTLIndirectCommandBufferDescriptor)
  uint32_t VertexBufferBindCount = 0, FragmentBufferBindCount = 0, KernelBufferBindCount = 0;

  // each signature compiles one kernel, including draws resolved before their render pass
  WMT::Reference<WMT::ComputePipelineState> resolver;
  uint64_t resolver_threads;

  void
  BindResolver(wmtcmd_compute_setpso &command) const {
    command.type = WMTComputeCommandSetPSO;
    command.pso = resolver;
    command.threadgroup_size = {resolver_threads, 1, 1};
  }

  virtual WMT::ComputePipelineState StatisticsResolver() = 0;

  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
};

class MTLD3D12QueryHeap : public ID3D12QueryHeap {
public:
  D3D12_QUERY_HEAP_DESC desc;
  struct StatisticsPages;
  std::shared_ptr<StatisticsPages> statistics;
  struct ResultPage {
    obj_handle_t buffer;
    const void *memory;
    UINT first, count;
  };
  ResultPage StatisticsAt(UINT index);

  template <typename Copy>
  HRESULT
  CopyStatistics(UINT index, UINT count, Copy copy) {
    while (count) {
      auto page = StatisticsAt(index);
      if (!page.buffer)
        return E_OUTOFMEMORY;
      auto local = index - page.first;
      auto take = std::min(count, page.count - local);
      copy(page, local * result_size, take * result_size);
      index += take;
      count -= take;
    }
    return S_OK;
  }

  // occlusion results, one 64-bit value per query, or stream output statistics (two)
  WMT::Reference<WMT::Buffer> results;
  uint64_t results_address = 0;
  // where the CPU reads `results`, of a heap made with D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE
  const void *cpu_results = nullptr;
  D3D12_QUERY_HEAP_FLAGS flags = D3D12_QUERY_HEAP_FLAG_NONE;
  uint32_t result_size = sizeof(uint64_t);
  // a timestamp heap's queries: the clock each sampled, which the queue reads from its counter sample buffers when
  // the command buffer completes. Metal has few of those at once, and few samples in one
  std::vector<uint64_t> timestamps;

  bool
  Contains(D3D12_QUERY_TYPE type, UINT first, UINT count) const {
    if (first > desc.Count || count > desc.Count - first)
      return false;
    switch (desc.Type) {
    case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
      return type == D3D12_QUERY_TYPE_OCCLUSION || type == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
    case D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP:
      return type == D3D12_QUERY_TYPE_TIMESTAMP;
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
      return type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1:
      return type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1;
    case D3D12_QUERY_HEAP_TYPE_SO_STATISTICS:
      return type >= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3;
    default:
      return false;
    }
  }
};

// the index can outlive the device during pipeline teardown. only pipelines and state objects
// own the values. a new publication may win the lock before the old value finishes destruction.
template <typename T> class LiveShaders {
  struct Index {
    mullion::mutex mutex;
    std::unordered_map<Sha1Digest, std::weak_ptr<T>> entries;
  };
  struct Entry {
    std::shared_ptr<Index> index;
    Sha1Digest key;
    T value;

    template <typename... Args>
    Entry(const std::shared_ptr<Index> &index, const Sha1Digest &key, Args &&...args) :
        index(index), key(key), value(std::forward<Args>(args)...) {}

    ~Entry() {
      std::lock_guard lock(index->mutex);
      auto found = index->entries.find(key);
      if (found != index->entries.end() && found->second.expired())
        index->entries.erase(found);
    }
  };

  std::shared_ptr<Index> index_ = std::make_shared<Index>();

public:
  std::shared_ptr<T>
  Find(const Sha1Digest &key) const {
    std::lock_guard lock(index_->mutex);
    auto found = index_->entries.find(key);
    return found == index_->entries.end() ? nullptr : found->second.lock();
  }

  template <typename... Args>
  std::shared_ptr<T>
  Keep(const Sha1Digest &key, Args &&...args) {
    std::lock_guard lock(index_->mutex);
    auto slot = index_->entries.try_emplace(key).first;
    if (auto live = slot->second.lock())
      return live;
    try {
      auto entry = std::make_shared<Entry>(index_, key, std::forward<Args>(args)...);
      std::shared_ptr<T> value(entry, &entry->value);
      slot->second = value;
      return value;
    } catch (...) {
      index_->entries.erase(slot);
      throw;
    }
  }
};

struct RayFunction;
struct SharedFunction {
  mullion::mutex conversion;
  WMT::Reference<WMT::Function> function;
  WMT::Reference<WMT::DispatchData> data;
};

// Only the primary Metal state of a description is common to its D3D12 objects. Keep the lock local to
// one key, and let another creation retry if Metal failed. LiveShaders forgets it with its last owner.
template <typename State> struct SharedPipeline {
  mullion::mutex compilation;
  WMT::Reference<State> state;

  WMT::Reference<State>
  Get(auto make) {
    std::lock_guard lock(compilation);
    if (!state)
      state = make();
    return state;
  }
};

using PipelineShaderCache = std::unordered_map<Sha1Digest, WMT::Reference<WMT::DispatchData>>;
struct PipelineStateStream;

struct ShaderIdentity {
  uint64_t size;
  Sha1Digest digest;
};

// borrowed through pipeline creation. Metal may ignore embedded debug bytes, Direct3D never does.
struct PipelineShader {
  D3D12_SHADER_BYTECODE code;
  Sha1Digest exact;
  ShaderIdentity metal;
};

class MTLD3D12PipelineState : public ID3D12PipelineState {
public:
  UINT IsComputePipelineState;
  Sha1Digest library_key;
  mullion::mutex shader_mutex;
  PipelineShaderCache cached_shaders;
  // what of the device's it is made of: functions (MTLD3D12Device::functions)
  std::vector<std::shared_ptr<const SharedFunction>> functions;
  // the sampler emulations its shaders leave out, as no sampler of the device needed them when it was made
  // (MTLD3D12Device::sampler_emulations), and what it is made of, to make it again with them once a draw or dispatch
  // can read a sampler that does
  unsigned left_out = 0;
  // what names its Metal pipelines in the program's archive: the description without embedded debug data and
  // the sampler emulations it leaves out (Lean)
  Sha1Digest archive_key;
  std::shared_ptr<const PipelineStateStream> lean;
  Com<ID3D12PipelineState> fuller;
  HRESULT Fuller(MTLD3D12Device *Device, ID3D12PipelineState *&result);
  // a pipeline drawn repeatedly with the same root
  // constants for its pixel shader (MTLD3D12RootSignature::PixelConstantsSlot) has a pipeline made on a compile thread
  // whose pixel shader reads them as constants (SM50_SHADER_ROOT_CONSTANTS), which the optimizer folds, and draws
  // with it while the root arguments hold them. One such pipeline for each, 512 in all
  struct RootConstants {
    uint32_t parameter = 0;
    std::vector<uint32_t> values;
  };
  // of a specialized pipeline: what it is specialized on
  std::shared_ptr<const RootConstants> specialized_on;
  // of a pipeline that may be specialized: its root signature, the watch, and the pipeline once made
  static constexpr uint32_t kStableRepeats = 256;
  enum class Specialization : uint8_t { Watching, Claimed, Ready };
  MTLD3D12RootSignature *specialize_signature = nullptr;
  std::atomic<uint64_t> specialize_hash{0};
  std::atomic<uint32_t> specialize_streak{0};
  std::atomic<Specialization> specialization{Specialization::Watching};
  Com<ID3D12PipelineState> specialized;
  void ObserveConstants(MTLD3D12Device *device, const uint32_t *data, uint32_t draws, bool restart);
  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;

  static HRESULT
  InitializeShader(
      MTLD3D12Device *Device, const PipelineShader &shader, sm50_shader_t *ppShader, struct MTL_SHADER_REFLECTION *pRefl
  );

  // writes shaders that failed to compile to MULLION_SHADER_DUMP_PATH, when set, as <sha1>.dxbc for airconv's CLI
  static void DumpShaders(std::initializer_list<D3D12_SHADER_BYTECODE> Shaders);

  // the SHA-1 of each of its shaders, which is what logs call the pipeline. with MULLION_LOG_LEVEL=trace or
  // MULLION_SHADER_DUMP_ALL=1 every shader is also written as DumpShaders writes them, so that a pass a log or a
  // profile names can be looked at
  std::string name;
  void Name(std::initializer_list<const PipelineShader *> shaders);
};

class MTLD3D12GraphicsPipelineState : public MTLD3D12PipelineState {
public:
  WMT::Reference<WMT::RenderPipelineState> pso;
  // a recorded draw can leave the wait on this job to Close unless it needs a variant
  std::shared_ptr<DeferredPipeline> deferred;

  // stream output may need a second pipeline to count what the first writes.
  bool
  WaitForPrebuiltPipelines() {
    if (deferred && FAILED(deferred->Wait()))
      return false;
    return pso && (!stream_output || so_single ||
                   (threads_per_patch ? bool(tessellation_counting) : bool(GeometryPipeline(false, true))));
  }
  // the threads each patch takes in a tessellation pipeline's object stage; zero for ordinary pipelines
  uint32_t threads_per_patch = 0;
  // the object threadgroups that share a patch group's mesh threadgroups (tessellation_parts)
  uint32_t tessellation_parts = 1;
  // the most bytes an object threadgroup of the pipeline's tessellated draws asks of a draw: its payload and, for each
  // mesh threadgroup of its grid, the most a mesh holds (mesh_size_limit)
  uint32_t tessellation_object_bytes = 16384;
  // with stream output, the Metal pipeline of its counting pass (`pso` writes), and what a patch group's scratch holds
  // (SM50StreamOutputTessellationScratch): a total for each workload its object threadgroup may have, and a count for
  // each geometry invocation of one, none where every invocation emits the same (fixed_stream_primitives)
  WMT::Reference<WMT::RenderPipelineState> tessellation_counting;
  uint32_t so_workloads = 0, so_invocations = 0;
  // a geometry-shader pipeline runs its vertex shader in the object stage and its geometry shader in the mesh stage,
  // in `pso` for list topologies and in a variant of its own for strips (GeometryPipeline; none for points)
  bool geometry_shader = false;
  // its `pso` is a mesh function alone that runs the vertex shader and passes a list of triangles on, culling them by
  // their cull distances, with no object stage (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's mesh_only)
  bool mesh_only = false;
  // its mesh function reads the root arguments and static samplers, which are bound to the mesh stage then: one that
  // runs a shader of the pipeline's (a mesh, domain or geometry shader, or the vertex shader where mesh_only), not one
  // that only passes a vertex shader's primitives on
  bool mesh_reads_root_arguments = true;
  // a stage reads or writes a UAV: only then can a UAV barrier order anything a draw of it does inside a render pass
  bool uses_uav = false;
  bool buffers_only = false;
  // its pixel shader blends a target itself, reading the blend factor after the depth ranges (SM50_SHADER_BLEND)
  bool shader_blend = false;
  // the vertex shader's output registers, which size a geometry pipeline's object threadgroups (get_gs_vertex_count)
  uint32_t vertex_registers = 0;
  bool bind_vertex_base = false;
  // with stream output, its counting pass has pipelines of its own, for lists and for strips (airconv_public.h,
  // SM50_STREAM_OUTPUT_TARGETS)
  bool stream_output = false;
  // a geometry pipeline's Metal pipeline for strips (`strip`), and for stream output's counting pass of lists or of
  // strips (`counting`); for lists that draw it is `pso`. a list's are made with the pipeline, as the first draw is
  // taken to be of a list, and a strip's when a draw first needs them, since many pipelines draw none. null when it
  // cannot be made
  virtual WMT::RenderPipelineState GeometryPipeline(bool strip, bool counting) = 0;
  // whether lists and strips stream out in one pass, without their counting pass, after their filled sizes are
  // copied (SM50StreamOutputSinglePass); and whether the pipeline's draws rasterize nothing, stream output to no
  // rasterized stream (D3D11.3 14.1), so that a pass without attachments they begin covers no pixels
  bool so_single = false, so_single_strip = false, rasterless = false;
  // the geometry shader's input primitive (D3D10_SB_PRIMITIVE), or without one the topology type, whose point, line and
  // triangle are the same, and its instances, 1 without one
  uint32_t input_primitive = 0;
  uint32_t gs_instances = 1;
  // the mesh threadgroups an object threadgroup starts for each primitive: the geometry shader's instances, 1 when
  // the mesh stage only passes primitives on, 0 when it starts none (stream output alone)
  uint32_t mesh_instances = 0;
  // the geometry shader invocations each of a geometry draw's mesh threadgroups runs, a thread each
  // (SM50GeometryMeshInvocations)
  uint32_t gs_mesh_invocations = 1;
  // a pipeline without a geometry shader, whose topologies with adjacency run as geometry pipelines that pass the
  // primitives on; and one of stream output alone of patches, whose control points only the topology tells. their
  // Metal pipelines are made by topology, and for stream output's counting pass. null when it cannot be made
  bool adjacency = false, patches = false;
  virtual WMT::RenderPipelineState TopologyPipeline(D3D12_PRIMITIVE_TOPOLOGY topology, bool counting) = 0;
  // a mesh shader pipeline: its amplification shader's threadgroup size (ones without one) and its mesh shader's
  bool mesh_shader = false;
  uint32_t object_threads[3] = {1, 1, 1}, mesh_threads[3] = {1, 1, 1};
  // whether it has an object stage (an amplification shader, or conservative rasterization's), so DispatchMesh's grid
  // is an object grid, and the most threadgroups a Metal mesh grid of it may have, which `pso` tells once it is made
  // (0: not known)
  bool object_stage = false;
  uint64_t mesh_grid_limit = 0;
  // whether it has a pixel shader, which PSInvocations count
  bool pixel_shader = false;
  // whether its primitives reach the clipper, which CInvocations and CPrimitives count: with neither a pixel shader
  // nor a depth or stencil test, or without a rasterized stream, nothing rasterizes (D3D11.3 15.2, 16.9.1)
  bool clips = true;
  // view instancing (ViewInstancing.md, tier 1): a draw runs once for each view the mask leaves, with the view and its
  // location bound to every stage (SM50_BINDING_INDEX_VIEW_INSTANCE). 0 views without it, which draw once as view 0;
  // without masking every view draws whatever the mask
  uint32_t view_count = 0;
  bool view_masking = false;
  SM50_VIEW_INSTANCE view_instances[D3D12_MAX_VIEW_INSTANCE_COUNT] = {};
  D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
  uint32_t slot_mask = 0;
  uint32_t rtv_mask = 0, dsv_mask = 0;
  bool dual_source_blending = false;
  // a pipeline whose DSVFormat is unknown but that tests depth or stencil tests the view bound, whatever its format
  // (dsv_mask has both planes): its variants take the format (RenderTargets)
  bool dsv_any_format = false;
  enum WMTTriangleFillMode fill_mode;
  enum WMTCullMode cull_mode;
  enum WMTDepthClipMode depth_clip_mode;
  enum WMTWinding winding;
  float depth_bias;
  float scole_scale;
  float depth_bias_clamp;
  // it rasterizes points or lines, which take no depth bias (D3D11.3 15.10); Metal gives them one with a stray slope
  // when an indirect command buffer draws them, so none is set
  bool unbiased = false;
  // RasterSampleCount of ForcedSampleCount, 0 without one
  uint32_t forced_sample_count = 0;
  // the samples its Metal pipeline rasterizes, which a pass without targets takes
  uint8_t raster_samples = 1;
  // a pipeline that could not be made, given to the application with d3d12.ignoreFailedPipelines: its draws are dropped
  // before they reach a pass
  bool failed = false;
  // each raster sample stands for two of the description's (RasterSampleCount)
  uint8_t paired_samples = 0;
  // D3D12_DEPTH_STENCIL_DESC1::DepthBoundsTestEnable, on a device that has the test, and on one that has not, where the
  // pixel shader tests the samples a kernel finds in the bounds before the draw (SM50_SHADER_PSO_PIXEL_SHADER_DATA's
  // depth_bounds); and whether the pipeline writes depth, which changes what passes
  bool depth_bounds = false;
  bool depth_bounds_emulated = false;
  bool writes_depth = false;
  // conservative rasterization of triangles: the mesh stage reads the viewports (SM50_BINDING_INDEX_VIEWPORTS)
  bool conservative = false;
  // of the hulls of the triangles' pixels, which the mesh stage shares among SM50_CONSERVATIVE_HULL_POINTS threads
  bool conservative_hull = false;
  // aliased lines and wireframe edges by the diamond rule: the mesh stage reads the viewports too, and faces and culls
  // triangles as the description does (faces_cull, faces_winding), the rasterizer's state being a line's
  bool diamond_lines = false;
  WMTCullMode faces_cull = WMTCullModeNone;
  WMTWinding faces_winding = WMTWindingClockwise;
  // triangles without a depth stencil view, whose depth bias the mesh stage adds (SM50_SHADER_PSO_GEOMETRY_SHADER_DATA's
  // depth_bias); and the unit DepthBias counts in DSVFormat (DepthBiasUnit)
  bool biased_triangles = false;
  float depth_bias_unit = 0;
  // the description's depth bias, which the mesh stage of either adds: DepthBias, DepthBiasClamp, SlopeScaledDepthBias
  float bias_units = 0, bias_clamp = 0, bias_slope = 0;
  // a target-independent rasterizer's, conservative at one raster sample (d3d12_pipeline_graphics.cpp's
  // TargetIndependent)
  bool forced = false;
  // what Metal is given: a conservative rasterizer clips depth itself, and its grown triangles' depth goes past the
  // polygon's, as a diamond line's quadrilateral's goes past its ends
  WMTDepthClipMode
  MetalDepthClipMode() const {
    return conservative || diamond_lines ? WMTDepthClipModeClamp : depth_clip_mode;
  }

  // whether its pixel shader has a variant of coarse pixels (MTL_PIXEL_SHADER_REFLECTION's FineShading)
  bool coarse_shading = false;
  bool ps_primitive_id = false;

  // an empty binding awaits the base pipeline. a null Metal handle means compilation failed.
  using Binding = std::optional<WMT::RenderPipelineState>;
  using ColorFormats = std::array<WMTPixelFormat, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT>;
  // `Pipeline` for the pass's attachments: the render targets of `Mask`, whose views' formats are `Colors`, and the
  // planes `DSVPlanar` of a depth stencil view of `DSVFormat`
  virtual Binding RenderTargets(
      Binding Pipeline, uint32_t Mask, uint32_t DSVPlanar, bool Statistics, bool Occluded, bool Coarse, bool Indexed,
      WMTPixelFormat DSVFormat, const ColorFormats &Colors, HRESULT &recording_error
  ) = 0;
  virtual WMT::DepthStencilState GetDepthStencilState(UINT DSVPlanar, UINT DSVReadonlyFlags) = 0;
};

class MTLD3D12ComputePipelineState : public MTLD3D12PipelineState {
public:
  WMT::Reference<WMT::ComputePipelineState> pso;
  // `pso` while a compile thread makes it (DeferredPipeline): a dispatch reads it after WaitPipeline
  std::shared_ptr<DeferredPipeline> deferred;
  [[nodiscard]] WMT::ComputePipelineState
  WaitPipeline() {
    if (deferred && FAILED(deferred->Wait()))
      return {};
    return pso;
  }
  WMTSize threadgroup_size;
  // see MTL_SHADER_REFLECTION::GroupsWorkTogether and DeviceAtomics64
  bool groups_work_together = false;
  // a part of such a dispatch, in threadgroups (MTLD3D12Device::GroupsAtOnce)
  uint64_t groups_at_once = 1;
};

// timestamp queries sample the GPU's clock into counter sample buffers. Metal makes few of them, with few samples
// each, so they go round the device's command buffers, one each: a command buffer that needs one while the others hold
// them all waits for the first to complete
using TimestampSamples = diag::TimestampSamples;

// a sampler the device has made, and what of MTLD3D12Device::kSamplerEmulations pipelines emulate for it
struct MTLD3D12CachedSampler {
  Rc<Sampler> sampler;
  unsigned emulations = 0;
};

// a sampler description's bytes, which have no padding, and whether its border color holds integers: what the device's
// samplers are kept by
using MTLD3D12SamplerKey = std::array<uint32_t, sizeof(D3D12_SAMPLER_DESC) / sizeof(uint32_t) + 1>;

struct MTLD3D12SamplerKeyHash {
  size_t
  operator()(const MTLD3D12SamplerKey &key) const {
    return std::hash<std::string_view>()({reinterpret_cast<const char *>(key.data()), sizeof(key)});
  }
};

namespace replay {
struct Recorder;
inline thread_local const Sha1Digest *expected = nullptr;
}

class MTLD3D12Device : public ID3D12Device15 {
public:
  virtual WMT::Device GetMTLDevice() = 0;
  replay::Recorder *recorder = nullptr;
  UINT64 max_buffer_length = 0;
  HRESULT ValidateResourceDescs(
      const D3D12_RESOURCE_DESC *pDesc, const D3D12_HEAP_PROPERTIES *pHeapProps, const D3D12_CLEAR_VALUE *clear
  ) const;
  TimestampSamples timestamp_samples;
  struct {
    mullion::mutex mutex;
    std::unordered_set<std::shared_ptr<Reached>> values;
  } fences;

  // what the device's samplers have needed of kSamplerEmulations: a border color Metal lacks (PopulateWMTSamplerInfo),
  // a minimum or maximum filter Metal's sampler does not apply (mullion::Sampler). pipelines made from now on emulate
  // it (MTLD3D12PipelineState::left_out)
  static constexpr unsigned kSamplerEmulations = SM50_SHADER_FLAG_NO_CUSTOM_BORDER | SM50_SHADER_FLAG_NO_MINMAX_FILTER |
                                                 SM50_SHADER_FLAG_NO_COMPARE_POINT_ZERO | SM50_SHADER_FLAG_NO_ANISO_BIAS |
                                                 SM50_SHADER_FLAG_NO_BIASED_ANISO;
  // it starts with what the program's samplers needed in the runs before (replay::Prebuild): a game makes
  // most pipelines after its samplers, and those the replay makes before them have to be the same ones. a pipeline
  // made before the sampler that needs more is also made twice (MTLD3D12PipelineState::Fuller)
  std::atomic<unsigned> sampler_emulations{0};
  void NeedSamplerEmulations(unsigned emulations);
  uint32_t
  UnusedSamplerEmulations() const {
    return kSamplerEmulations & ~sampler_emulations.load();
  }
  // the samplers made so far, by description (GetSampler): the same description again takes the one made for it
  struct {
    mullion::shared_mutex mutex;
    std::unordered_map<MTLD3D12SamplerKey, MTLD3D12CachedSampler, MTLD3D12SamplerKeyHash> made;
  } samplers;
  // the bytecode pipelines keep to make variants of their shaders later, once per shader however many pipelines
  // share it (KeepShader)
  LiveShaders<const std::string> kept_shaders;
  // a copy of `code` that outlives the application's, the one other pipelines of the shader hold while they live
  std::shared_ptr<const std::string> KeepShader(D3D12_SHADER_BYTECODE code);
  // recently parsed SM50 conversion states, bounded by estimated IR bytes so pipelines sharing shaders reuse one parse
  // without every live ID3D12PipelineState retaining it forever
  ShaderParseCache parsed_shaders;
  void RetainShaderParse(D3D12_SHADER_BYTECODE code, class SM50Shader &shader);
  // the Metal functions pipelines are made of, with what they were loaded from, by their conversion's key
  // (CompileFunction): made once while any pipeline holds them
  LiveShaders<SharedFunction> functions;
  LiveShaders<SharedPipeline<WMT::RenderPipelineState>> render_pipelines;
  LiveShaders<SharedPipeline<WMT::ComputePipelineState>> compute_pipelines;
  LiveShaders<RayFunction> ray_functions;
  // the program's pipelines kept across launches as their GPU binaries (MTLBinaryArchive): a pipeline is looked up
  // there before Metal compiles it, and one that is not there is handed back once it is compiled and added by the
  // archive's thread after that (ArchivePipeline): Metal takes as long to add a pipeline as to compile it, and adds
  // one at a time
  template <typename Info, typename Make>
  auto
  Archived(Info info, WMT::Reference<WMT::Error> &error, Make make, const Sha1Digest &pipeline) {
    if (!KeepsArchive())
      return make(info, error);
    // the files recorded to hold it, each open until the lookup is over
    auto shards = ArchiveShards(pipeline);
    if (!shards.empty()) {
      std::vector<obj_handle_t> archives;
      for (auto &shard : shards)
        archives.push_back(shard->archive.handle);
      info.binary_archives_for_lookup.set(archives.data());
      info.num_binary_archives_for_lookup = archives.size();
      info.fail_on_binary_archive_miss = true;
      if (auto found = make(info, error))
        return found;
    }
    // Compiling the miss with the same archives can make Metal release a binary entry twice at teardown.
    info.fail_on_binary_archive_miss = false;
    info.num_binary_archives_for_lookup = 0;
    info.binary_archives_for_lookup.set(nullptr);
    // not kept when as many wait for the archive's thread as may
    info.keep_for_binary_archive = shards.size() < ShaderCache::kMaxArchivedIn && TakeArchivePlace();
    error = {};
    if (!info.keep_for_binary_archive)
      return make(info, error);
    try {
      auto made = make(info, error);
      if (made)
        ArchivePipeline(made, pipeline);
      else
        LeaveArchivePlace();
      return made;
    } catch (...) {
      LeaveArchivePlace();
      throw;
    }
  }
  // a file of the archive, opened by the first lookup that names it
  struct ArchiveShard {
    uint64_t file;
    std::once_flag opened;
    WMT::Reference<WMT::BinaryArchive> archive;
  };
  // whether pipelines are archived: not without a shader cache (ShaderCacheDirectory)
  virtual bool KeepsArchive() = 0;
  // the archive's files that hold Metal pipelines of a D3D12 pipeline of this key, opened; those Metal cannot read are
  // left out
  virtual std::vector<std::shared_ptr<ArchiveShard>> ArchiveShards(const Sha1Digest &key) = 0;
  // a pipeline made with keep_for_binary_archive, for the archive's thread to add, and the key of the D3D12 pipeline
  // it is made for (PipelineKey), recorded once its file is written (InArchive)
  virtual void ArchivePipeline(WMT::Object pipeline, const Sha1Digest &key) = 0;
  // a place among the pipelines that wait for the archive's thread, for one about to be made to go there: false when
  // all are taken. ArchivePipeline passes it on, and LeaveArchivePlace gives it back when no pipeline was made
  virtual bool TakeArchivePlace() = 0;
  virtual void LeaveArchivePlace() = 0;
  // whether fewer than half of the places are taken, for a pipeline that is made only to be archived
  virtual bool ArchiveHasRoom() = 0;
  // whether the archive holds a Metal pipeline made for a D3D12 pipeline of this key, in a file known to be there. false
  // for one only in a file another process has just written: ArchiveShards still finds it
  virtual bool InArchive(const Sha1Digest &key) = 0;
  // Metal's compile of a D3D12 pipeline of this key ahead of its first draw, on the compile threads, unless the
  // archive holds it: then its first draw makes it from there, which is a lookup, and one the application never draws
  // is never made. a Metal pipeline costs the process its memory from when it is made to the process's end, released
  // or not (macOS 27.3)
  void
  Defer(std::shared_ptr<DeferredPipeline> pipeline, const Sha1Digest &key) {
    // a replay worker takes its own job after the last archive lookup
    if (replay::expected)
      return;
    if (!InArchive(key))
      DeferredPipeline::Queue(std::move(pipeline));
  }

  // ExecuteIndirect's indirect command buffers that no allocator holds: what an allocator's last use left unused, and
  // what an allocator held when it was destroyed. an allocator takes from its own pool first, then from this one, so
  // that a title whose threads take any free allocator each frame still finds them (dttdrv/mullion#32: Starfield makes
  // about 450 a frame from many allocators). at most kCommands commands in all, the oldest given back to Metal first:
  // keeping every one ran Starfield out of memory
  struct IndirectCommandBuffers {
    struct Pooled {
      WMT::Reference<WMT::IndirectCommandBuffer> icb;
      uint64_t gpu_resource_id;
      uint64_t key;
      // what it was made with: the kind (with no padding and no resource ID), its size and its storage
      WMTIndirectCommandBufferInfo kind;
      uint64_t capacity;
      WMTResourceOptions options;
      bool
      Is(uint64_t key_, const WMTIndirectCommandBufferInfo &kind_, uint64_t capacity_, WMTResourceOptions options_) const {
        return key == key_ && capacity == capacity_ && options == options_ && !memcmp(&kind, &kind_, sizeof(kind));
      }
    };
    static constexpr uint64_t kCommands = 1 << 18;

    bool
    Take(uint64_t key, const WMTIndirectCommandBufferInfo &kind, uint64_t capacity, WMTResourceOptions options,
         Pooled &out) {
      std::lock_guard lock(mutex);
      for (auto it = entries.begin(); it != entries.end(); ++it)
        if (it->Is(key, kind, capacity, options)) {
          out = std::move(*it);
          commands -= out.capacity;
          entries.erase(it);
          return true;
        }
      return false;
    }
    void
    Give(Pooled &&pooled) {
      if (!pooled.icb || pooled.capacity > kCommands)
        return;
      std::lock_guard lock(mutex);
      commands += pooled.capacity;
      entries.push_back(std::move(pooled));
      while (commands > kCommands) {
        commands -= entries.front().capacity;
        entries.pop_front();
      }
    }

  private:
    mullion::mutex mutex;
    // oldest first
    std::deque<Pooled> entries;
    uint64_t commands = 0;
  } indirect_command_buffers;

  // the most mesh threadgroups an object threadgroup may start (MeshGridLimit), asked of the device once, when a
  // tessellation pipeline first needs it
  uint32_t
  MaxMeshThreadgroups() {
    std::call_once(mesh_grid_asked_, [&] { max_mesh_threadgroups_ = MeshGridLimit(GetMTLDevice()); });
    return max_mesh_threadgroups_;
  }
  std::once_flag mesh_grid_asked_;
  uint32_t max_mesh_threadgroups_ = 0;
  // the mesh memory a draw's mesh threadgroups share (MeshBytesPerDraw)
  uint64_t mesh_bytes_per_draw = -1ull;
  // what the device's command allocators record into: commands, and what the GPU reads of them. Metal reads
  // `arguments` through buffers over its start, each twice the last, as it is handed out (MTLD3D12CommandAllocator::
  // GrowArguments): a GPU capture copies all of a buffer the CPU writes for each command buffer that uses it, which
  // for 1 GB made traces of tens of GB. each covers what the ones before it do, which stay, as lists recorded addresses
  // in them
  struct ArgumentsBuffer {
    WMT::Reference<WMT::Buffer> buffer;
    uint64_t address = 0, length = 0;
  };
  struct {
    RecordingArena commands, arguments;
    std::vector<ArgumentsBuffer> buffers;
    // blocks of `arguments` nothing writes: the zeros an indirect draw's indices past their view read
    std::optional<RecordingArena::Run> zeros;
    mullion::mutex mutex;
  } recording;

  // the width of the GPU's SIMD groups, which run D3D12's waves
  virtual uint32_t GetSIMDWidth() = 0;
  // the GPU by its model, for what is kept past the process: its registry ID is another one after each restart of the
  // Mac, so that converted shaders kept under it were all converted again
  virtual uint64_t GetGPUModel() = 0;
  // later GPU errors must not replace the original removal reason (ID3D12Device::GetDeviceRemovedReason)
  virtual void LoseDevice(HRESULT Reason = DXGI_ERROR_DEVICE_HUNG) = 0;
  // the removal reason as it is, for Mullion's own checks. GetDeviceRemovedReason first reads what Metal said of the
  // command buffers whose work has finished (SettleCommandQueueFeedback): their fences are signalled before that comes
  virtual HRESULT RemovedReason() = 0;
  // how many threadgroups of `threads` each of a compute pipeline go to the GPU at once when they wait for one
  // another: those its cores keep (an Apple GPU takes turns among the ones it does not keep, which a group that waits
  // makes take seconds); MULLION_D3D12_THREADS_AT_ONCE overrides the threads a part holds instead.
  // `groups_state_across_barrier` is true when a coherent loop keeps per-thread state across a group barrier, rather
  // than only reading globally coherent memory or taking a device-wide lock (MTL_SHADER_REFLECTION)
  virtual uint64_t GroupsAtOnce(
      WMT::ComputePipelineState pipeline, uint64_t threads, bool groups_state_across_barrier
  ) = 0;
  // the Metal language version the device's shaders are converted for (ShaderMetalVersion)
  virtual SM50_SHADER_METAL_VERSION GetMetalVersion() = 0;
  // the shader compiler's flags for what this GPU lacks (GPUShaderFlags)
  virtual SM50_SHADER_FLAG GetShaderFlags() = 0;
  // the device's one depth stencil state of this description: pipelines share them
  virtual WMT::Reference<WMT::DepthStencilState> DepthStencilState(const WMTDepthStencilInfo &info) = 0;

  // the GPU address of the lock words of 64-bit atomics, which every root signature carries (AtomicLocksQword)
  virtual uint64_t GetAtomicLocks() = 0;
  // the GPU address of zeros as many as a constant buffer holds, where a null buffer view points: a shader's load
  // past a view's end reads the view's start and drops what it read (dxbc_converter_base.cpp LoadBufferValue), and
  // an Apple GPU may fault on memory that is not there
  virtual uint64_t GetNullBuffer() = 0;
  // the buffer of those zeros
  virtual obj_handle_t GetNullBufferHandle() = 0;
  // a tessellation PSO is published only after the device's immutable table is resident
  bool PrepareTessellationTemplates() {
    std::lock_guard lock(tessellation_templates_lock_);
    if (!tessellation_templates_) {
      auto templates = NewTessellationTemplates(GetMTLDevice());
      if (!templates || FAILED(RegisterResidency(templates)))
        return false;
      tessellation_templates_ = std::move(templates);
    }
    return true;
  }
  obj_handle_t GetTessellationTemplates() const { return tessellation_templates_.handle; }
  // removes the device if a 64-bit atomic gave up waiting for its lock (dxil_converter.cpp)
  virtual void CheckAtomicLocks() = 0;

  virtual D3D_FEATURE_LEVEL GetFeatureLevel() = 0;

  virtual HRESULT GetAdapter(REFIID riid, void **ppAdapter) = 0;

  virtual WMT::ResidencySet GetGlobalResidencySet() = 0;
  // what shared fences need, made with the first: a D3DKMT device, and a listener for their events
  virtual EventListener &GetEventListener() = 0;
  // commits the global residency set's changes; queues call it before committing a command buffer
  virtual WMT::ResidencySet CommitResidency() = 0;
  virtual bool RegisterTileHeap(WMT::Heap heap) = 0;
  virtual void UnregisterTileHeap(WMT::Heap heap) = 0;
  // MULLION_D3D12_GPU_ERRORS: passes carry the names of their pipelines to Metal, whose report of a command buffer
  // the GPU failed then says which pass it was. `NamePass` adds a pipeline to a pass's name, `PassName` takes it
  virtual bool NamesPasses() = 0;
  virtual void NamePass(const EncoderData *pass, const std::string &pipeline, obj_handle_t metal) = 0;
  virtual std::string PassName(const EncoderData *pass, bool consume = true, obj_handle_t metal = 0) = 0;
  // shared by every queue and swap chain: the first non-test Present accepted by a queue
  std::atomic<std::chrono::steady_clock::time_point> first_present{};
  virtual void PipelineMade(const std::string &name, const char *kind, std::chrono::steady_clock::time_point start) = 0;
  virtual void ReportPipelineTotals() = 0;

  bool
  UsesMetal4() {
    static const bool enabled = env::getEnvVar("MULLION_D3D12_METAL4") != "0";
    // Metal 4 encoders refuse acceleration structure work on GPUs that emulate ray tracing in software (Apple7 and
    // Apple8): the builds do nothing and every ray misses, while the device still reports ray tracing tier 1.1
    return enabled && GetMTLDevice().supportsFamily(WMTGPUFamilyMetal4) &&
           GetMTLDevice().supportsFamily(WMTGPUFamilyApple9);
  }

  virtual HRESULT RegisterResidency(WMT::Allocation allocation) = 0;

  virtual HRESULT UnregisterResidency(WMT::Allocation allocation) = 0;

  virtual HRESULT RegisterResidencyAndVA(BufferAllocation *allocation) = 0;

  virtual HRESULT UnregisterResidencyAndVA(BufferAllocation *allocation) = 0;
  // the address alone, and what ends with it (the buffer's acceleration structures)
  virtual void UnregisterVA(BufferAllocation *allocation) = 0;

  // a pooled allocation stays resident. targets without CREATE_NOT_ZEROED need their initial contents back
  // before the first submission, even when the list recorded first is never submitted.
  uint64_t QueueTargetClear(Texture *texture);
  uint64_t ReleaseTargetClear(uint64_t version);
  void RetireTargetClear(uint64_t version);
  std::pair<WMT::SharedEvent, uint64_t> ClearTargets(uint64_t through);
  uint64_t TargetVersion() {
    auto version = target_snapshot_.load(std::memory_order_acquire);
    return version == UINT64_MAX ? CaptureTargets() : version;
  }

  Rc<TextureAllocation> TakePooledTexture(const WMTTextureInfo &info, uint64_t &size);
  // the adapter's count of pooled memory, which QueryVideoMemoryInfo leaves out of the usage
  virtual void PooledMemory(int64_t delta) = 0;
  // false where the pool does not take it, which the caller then frees
  bool PoolTexture(const WMTTextureInfo &info, Rc<TextureAllocation> &&allocation, uint64_t size);
  // gives back what was pooled before `age` milliseconds ago, everything with 0
  void AgeTexturePool(uint64_t age);

  // memory of acceleration structures' inputs. what no structure and no list holds any more is pooled for the next
  // build: a new buffer for each of a frame's builds costs more CPU time than the copies into it
  struct InputBuffer {
    WMT::Reference<WMT::Buffer> buffer;
    uint64_t address = 0, length = 0;
    uint64_t at = 0; // when it was pooled
  };
  // at least `size` bytes, or no buffer when Metal makes none
  InputBuffer TakeInputBuffer(uint64_t size);
  void GiveInputBuffer(InputBuffer &&given);
  void AgeInputBuffers(uint64_t age);

  // release idle allocations before retrying
  virtual void DrainPools() = 0;
  // a cheap check, made with each submission
  void
  AgePools() {
    uint64_t textures = texture_pool_oldest_.load(std::memory_order_relaxed);
    uint64_t inputs = input_buffers_oldest_.load(std::memory_order_relaxed);
    if (!textures && !inputs)
      return;
    uint64_t age = memory::Governing() ? 0 : memory::kTexturePoolAge, now = GetTickCount64();
    if (textures && (!age || now - textures > age))
      AgeTexturePool(age);
    if (inputs && (!age || now - inputs > age))
      AgeInputBuffers(age);
  }

private:
  mullion::mutex tessellation_templates_lock_;
  WMT::Reference<WMT::Buffer> tessellation_templates_;
  struct PooledTexture {
    WMTTextureInfo info;
    Rc<TextureAllocation> allocation;
    uint64_t size;
    uint64_t at;
  };
  mullion::mutex texture_pool_lock_;
  std::deque<PooledTexture> texture_pool_;
  uint64_t texture_pool_bytes_ = 0;
  uint64_t texture_pool_limit_ = 0;
  std::atomic<uint64_t> texture_pool_oldest_ = 0;

  mullion::mutex input_buffers_lock_;
  // by length, of one length the latest first: what a frame does not need grows old
  std::multimap<uint64_t, InputBuffer> input_buffers_;
  uint64_t input_buffers_bytes_ = 0;
  uint64_t input_buffers_limit_ = 0;
  // no later than the oldest was pooled, 0 for none
  std::atomic<uint64_t> input_buffers_oldest_ = 0;

  mullion::mutex target_lock_;
  // a resource retains its texture until its deferred release cancels the entry under target_lock_
  std::map<uint64_t, Texture *> pending_targets_;
  WMT::Reference<WMT::CommandQueue> target_queue_;
  WMT::Reference<WMT::SharedEvent> target_event_;
  uint64_t targets_submitted_ = 0;
  uint64_t targets_captured_ = 0;
  // UINT64_MAX means creation invalidated the last submission's snapshot.
  std::atomic<uint64_t> target_snapshot_ = 0;
  uint64_t CaptureTargets();

public:

  // the buffer an address lies in, or none. pEnd, when given, is where the addresses that find the same buffer end:
  // its end, or the next buffer's start
  virtual BufferAllocation *
  LookupBufferByVA(D3D12_GPU_VIRTUAL_ADDRESS VA, uint64_t *pOffset, BufferAliases &keep, uint64_t *pEnd = nullptr) = 0;

  virtual void UpdateSparseBufferMappings(
      BufferAllocation *buffer, const std::vector<WMTSparseBufferMapping> &ranges
  ) = 0;
  virtual void CopySparseBufferMappings(
      BufferAllocation *src, BufferAllocation *dst, const std::vector<WMTSparseBufferMappingCopy> &ranges
  ) = 0;
  virtual std::vector<uint64_t> SparseBufferMappings() = 0;
  // cached Metal buffer holding the current SparseBufferMappings() snapshot; invalidated on mapping changes
  virtual WMT::Reference<WMT::Buffer> SparseBufferMappingsBuffer() = 0;
  // whether a reserved buffer exists, which SparseBufferMappings has an entry for whatever it maps
  virtual bool HasSparseBuffers() = 0;
  // whether a reserved buffer's tile has ever been mapped (UpdateTileMappings, on any queue): until one has, nothing is
  // reached through a reserved buffer, and an aliasing barrier orders nothing a reserved buffer adds. it is never
  // false again, so false where a queue encodes a list means no mapping, on that queue or one it waited for, came first
  virtual bool SparseTilesMapped() = 0;
  // a buffer placed in a heap of the application's memory (OpenExistingHeapFromAddress, a file mapping, a write watch
  // heap) is a Metal buffer of its own over those bytes, at a GPU address of its own: once two are alive, work may
  // reach one memory through two addresses, which an aliasing barrier orders as it does a reserved buffer's
  // (ImportedAliases). never false again once true, as SparseTilesMapped
  virtual void ImportedBuffer(bool alive) = 0;
  virtual bool ImportedAliases() = 0;

  virtual InternalCommandLibrary& GetLib() = 0;

  // acceleration structures, by the GPU address of their memory (d3d12_acceleration_structure.hpp). one set at an
  // address replaces the one that was there; a buffer's go with it
  virtual std::shared_ptr<AccelerationStructure> LookupAccelerationStructure(D3D12_GPU_VIRTUAL_ADDRESS VA) = 0;
  virtual void
  SetAccelerationStructure(D3D12_GPU_VIRTUAL_ADDRESS VA, std::shared_ptr<AccelerationStructure> Structure) = 0;
  virtual void PublishAccelerationStructures(AccelerationStructures staged) = 0;
  // gives a structure its compacted size's place, once; false when Metal made no memory for it
  virtual bool AllocateCompactedSize(CompactedSize &Size) = 0;
  virtual void FreeCompactedSize(const CompactedSize &Size) = 0;

  // a ray tracing shader's slot in every pipeline's function table (airconv_ray.h), until it is freed
  virtual uint32_t AllocateRayFunction() = 0;
  virtual void FreeRayFunction(uint32_t Slot) = 0;

  // the placement sparse page size whose tiles are D3D12's, or 0 without placement sparse resources (tiled resources)
  virtual WMTSparsePageSize GetSparsePageSize() = 0;
  // a tile of memory that sparse resources map where they hold none of their own (MTLD3D12CommandQueueImpl::Settle):
  // the device's, as they may outlive the queue that mapped them
  virtual WMT::Heap SpareTile() = 0;
  // whether Metal keeps what a placement sparse texture described by `Info` holds, and its tail: the first mip and the
  // bytes. a test on the GPU the first time a texture of its shape and format is reserved (MTLDevice_sparseTailHolds),
  // and for block compressed ones a rule for what copies cannot find
  virtual bool SparseTailHolds(const WMTTextureInfo &Info, DXGI_FORMAT Format, std::pair<uint64_t, uint64_t> &Tail) = 0;

  virtual FormatCapability GetMTLPixelFormatCapability(WMTPixelFormat Format) = 0;

  // sums occlusion queries' visibility counts into their heaps (sum_occlusion)
  WMT::Reference<WMT::ComputePipelineState> occlusion_sum;
  WMT::Reference<WMT::ComputePipelineState> binary_occlusion_resolve;
  // writes pipeline statistics queries' results into their heaps (sum_pipeline_statistics)
  WMT::Reference<WMT::ComputePipelineState> pipeline_statistics_sum;
  // applies a predication region to its draws' and dispatches' arguments (predicate)
  WMT::Reference<WMT::ComputePipelineState> predicate;
  // converts a top-level acceleration structure's instances to Metal's (acceleration_structure_instances)
  WMT::Reference<WMT::ComputePipelineState> acceleration_structure_instances;
  // resizes depth / motion inputs to the MetalFX temporal scaler's input resolution
  WMT::Reference<WMT::ComputePipelineState> resize_upscale_depth;
  WMT::Reference<WMT::ComputePipelineState> downscale_motion;
  // a bottom-level structure's geometry transforms as column-major matrices (acceleration_structure_transforms), for
  // a GPU that takes no row-major ones
  WMT::Reference<WMT::ComputePipelineState> acceleration_structure_transforms;
  bool row_major_transforms = false;
  // the samples of a depth attachment in the depth bounds, for a GPU without the test (depth_bounds_samples_*): of a
  // 2D, 2D array, multisampled and multisampled array view
  WMT::Reference<WMT::ComputePipelineState> depth_bounds_samples[4];

  WMT::Reference<WMT::DepthStencilState> default_depth_stencil_state;

  // the fragment functions of pipelines without a pixel shader, by what they do (conservative rasterization, the depth
  // bounds test, the sample mask): compiled once each (MTLD3D12GraphicsPipelineState's TestFragment)
  std::map<std::tuple<bool, bool, bool, uint32_t, uint32_t, bool>, WMT::Reference<WMT::Function>> test_fragments;
  mullion::mutex test_fragments_mutex;

  // whether acceleration structures keep what they were built from, which serializing and decoding them gives back
  // (d3d12.keepAccelerationStructureInputs)
  bool keep_structure_inputs = true;

  // work an application can do without, each done in full when its option says so (mullion.conf). on by default, as
  // what a title draws or reads changes without them: the depth bounds test where Metal has none
  // (d3d12.emulateDepthBounds), without which those draws shade the fragments the test would have dropped
  bool emulate_depth_bounds = true;
  // timestamp queries (d3d12.timestampQueries): without them a query samples nothing and a resolve writes nothing
  bool timestamp_queries = true;
  // off by default, as an application reads nothing from them but timing:
  // WriteBufferImmediate's markers (d3d12.immediateMarkers): without them only DEFAULT values are written
  bool immediate_markers = false;
  // the tiers of what shaders emulate (d3d12.reportEmulatedFeatures): conservative rasterization, variable rate
  // shading and sampler feedback, reported as absent without it
  bool report_emulated_features = false;
  // a pipeline Metal or the converter could not make, given to the application as one whose draws and dispatches
  // are dropped, instead of failing its creation (d3d12.ignoreFailedPipelines): an application
  // that does not expect CreateGraphicsPipelineState to fail keeps running without that pipeline's work
  bool ignore_failed_pipelines = false;

  // the scratch area each list's indirect stream output commands share, from D3D11's start (kStagingBlockSize): a
  // command that lacked room was not run, and grows it for lists recorded later
  std::atomic<uint64_t> so_scratch_budget = kStagingBlockSize;
};

// D3D12CreateDevice on a Mullion adapter: the adapter's device where it reaches `MinimumFeatureLevel`, E_INVALIDARG
// where it does not, and S_FALSE without ppDevice where it does
HRESULT
CreateD3D12Device(IMTLDXGIAdapter *adapter, D3D_FEATURE_LEVEL MinimumFeatureLevel, REFIID riid, void **ppDevice);

// `pParent` is the state object an addition grows from, or null
HRESULT CreateStateObject(
    MTLD3D12Device *pDevice, const D3D12_STATE_OBJECT_DESC *pDesc, ID3D12StateObject *pParent, REFIID riid,
    void **ppStateObject
);

HRESULT
CreateCommandQueue(MTLD3D12Device *pDevice, const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppCommandQueue);
// reads the feedback of the device's command buffers whose work has finished: an error in one removes the device
void SettleCommandQueueFeedback(MTLD3D12Device *pDevice);
void AgeCommandQueuePools(MTLD3D12Device *device, bool drain);
// `kept` lives until the work the device's queues were given before now has completed
void OutlastCommandQueues(MTLD3D12Device *pDevice, const std::shared_ptr<void> &kept);

// what a released resource has on the GPU ends, by `end`, once the work the device's queues were given before now
// has completed: a queue's thread encodes that work from Metal handles, and the GPU then uses what they name. an
// application may not release what work in flight uses, and some do, which Windows' drivers mostly survive
// (vkd3d-proton keeps such resources as long for them: d3d12_device_add_queue_timeline_deferred_decref). `end` runs
// on any thread, at once where no queue has such work, and what it captured goes after it
template <typename End>
void
EndAfterWorkInFlight(MTLD3D12Device *pDevice, End &&end) {
  struct Ended {
    std::decay_t<End> end;
    ~Ended() { end(); }
  };
  OutlastCommandQueues(pDevice, std::make_shared<Ended>(std::forward<End>(end)));
}

HRESULT
CreateCommandAllocator(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type, REFIID riid, void **ppCommandAllocator);

HRESULT
CreateDescriptorHeap(
    MTLD3D12Device *pDevice, const D3D12_DESCRIPTOR_HEAP_DESC *pDesc, REFIID riid, void **ppDescriptorHeap
);

// `Castable`: the formats the texture's views may be cast to (CheckCastableFormats)
HRESULT CreateReservedTexture(
    MTLD3D12Device *pDevice, const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, REFIID riid,
    void **ppResource, std::span<const DXGI_FORMAT> Castable = {}
);

HRESULT CreateReservedBuffer(MTLD3D12Device *pDevice, const D3D12_RESOURCE_DESC *pDesc, REFIID riid, void **ppResource);

HRESULT
CreateQueryHeap(
    MTLD3D12Device *pDevice, const D3D12_QUERY_HEAP_DESC *pDesc, D3D12_QUERY_HEAP_FLAGS Flags, REFIID riid,
    void **ppQueryHeap
);

// ID3D12Device15::ResolveQueryData
HRESULT
ResolveQueryHeap(
    ID3D12QueryHeap *pQueryHeap, D3D12_QUERY_TYPE Type, UINT StartIndex, UINT NumQueries, void *pResolvedQueryData
);

HRESULT
CreateClosedCommandList(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type, REFIID riid, void **ppCommandList);

struct D3D12SwapChainBufferRefs {
  IDXGISwapChain4 *swapchain;
  uint32_t referenced_buffers = 0;
  mullion::mutex mutex;
};

// pTexture: the texture it is, which another module made
HRESULT CreateCommittedTexture(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource, D3D12SwapChainBufferRefs *pBufferRefs = nullptr,
    const MullionMetalResource *pTexture = nullptr, std::span<const DXGI_FORMAT> Castable = {}
);

// the texture a shared handle names, from Direct3D 12, Direct3D 11 or another process (OpenSharedHandle): S_FALSE when
// the handle is not a shared texture's, for the caller to try it as a fence's
HRESULT OpenSharedTexture(MTLD3D12Device *pDevice, HANDLE handle, REFIID riid, void **ppResource);

HRESULT
CreatePlacedTexture(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource,
    std::span<const DXGI_FORMAT> Castable = {}
);

HRESULT CreateCommittedBuffer(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, REFIID riid, void **ppResource
);

HRESULT
CreatePlacedBuffer(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    const D3D12_HEAP_DESC &heap_desc, REFIID riid, void **ppResource
);

HRESULT
OpenHeap(
    MTLD3D12Device *pDevice, const void *Address, HANDLE Mapping, REFIID riid, void **ppHeap, SIZE_T Size = 0
);

HRESULT
CreateHeap(MTLD3D12Device *pDevice, const D3D12_HEAP_DESC *pDesc, REFIID riid, void **ppHeap);

HRESULT
CreateRootSignature(
    MTLD3D12Device *pDevice, UINT NodeMask, const void *pBytecode, SIZE_T BytecodeLength, REFIID riid,
    void **ppRootSignature
);

HRESULT
CreateCommandSignature(
    MTLD3D12Device *pDevice, const D3D12_COMMAND_SIGNATURE_DESC *pDesc, ID3D12RootSignature *pRootSignature,
    REFIID riid, void **ppCommandSignature
);

HRESULT
CreateGraphicsPipelineState(
    MTLD3D12Device *pDevice, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState,
    bool depth_bounds = false, D3D12_SHADER_BYTECODE AS = {}, D3D12_SHADER_BYTECODE MS = {},
    const PipelineShaderCache *cached = nullptr, const D3D12_DEPTH_STENCIL_DESC2 *depth_stencil2 = nullptr,
    const D3D12_VIEW_INSTANCING_DESC *views = nullptr
);

HRESULT
CreateComputePipelineState(
    MTLD3D12Device *pDevice, const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState,
    const PipelineShaderCache *cached = nullptr
);

HRESULT
CreateSwapChain(
    IDXGIFactory1 *pFactory, MTLD3D12Device *pDevice, MTLD3D12CommandQueue *pQueue, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1 *pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
    IDXGISwapChain1 **ppSwapChain
);

HRESULT
CreateFence(MTLD3D12Device *pDevice, UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid, void **ppFence);

// the fence a handle shares (ID3D12Device::OpenSharedHandle), whose event and its name openSharedEvent gave
HRESULT OpenFence(
    MTLD3D12Device *pDevice, WMT::Reference<WMT::SharedEvent> &&Event, const char (&MachPortName)[54], REFIID riid,
    void **ppFence
);

// true when the sampler needs a custom border color (SM50_SAMPLER_BORDER). `IntegerBorder`: the border color's floats
// hold the bits of D3D12_SAMPLER_DESC2's UintBorderColor (D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR)
bool PopulateWMTSamplerInfo(
    WMT::Device Device, WMTSamplerInfo &InfoOut, D3D12_SAMPLER_DESC const &Desc, bool IntegerBorder = false
);

// the device's sampler of a description, made when the device has none: Metal's sampler states, and what a shader
// reads beside them. E_OUTOFMEMORY when Metal makes none
HRESULT GetSampler(
    MTLD3D12Device *pDevice, const D3D12_SAMPLER_DESC &Desc, MTLD3D12CachedSampler &SamplerOut,
    bool IntegerBorder = false
);

// a root signature's static sampler as a sampler in a heap would describe it, with its border color's values
D3D12_SAMPLER_DESC SamplerDescription(const D3D12_STATIC_SAMPLER_DESC &Desc);

// a filter's reduction, when it is a minimum or maximum filter (SM50_SAMPLER_REDUCTION)
inline SM50_SAMPLER_REDUCTION
SamplerReduction(D3D12_FILTER Filter) {
  switch (D3D12_DECODE_FILTER_REDUCTION(Filter)) {
  case D3D12_FILTER_REDUCTION_TYPE_MINIMUM:
    return SM50_SAMPLER_REDUCTION_MINIMUM;
  case D3D12_FILTER_REDUCTION_TYPE_MAXIMUM:
    return SM50_SAMPLER_REDUCTION_MAXIMUM;
  default:
    return SM50_SAMPLER_REDUCTION_NONE;
  }
}

inline std::tuple<MTLD3D12RenderTargetDescriptorHeap *, UINT>
GetRenderTargetHeap(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
#ifdef MULLION_USE_EMBEDDED_HEAP_POINTER
  EMBEDDED_DESCRIPTOR_HANDLE impl(Handle);
  return {impl.extract<MTLD3D12RenderTargetDescriptorHeap>(), (UINT)impl.Descriptor};
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline D3D12_CPU_DESCRIPTOR_HANDLE
GetRenderTargetDescriptor(MTLD3D12RenderTargetDescriptorHeap *pHeap, UINT Index) {
#ifdef MULLION_USE_EMBEDDED_HEAP_POINTER
  return EMBEDDED_DESCRIPTOR_HANDLE(pHeap, Index);
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline std::tuple<MTLD3D12DescriptorHeap *, UINT>
GetShaderVisibleDescriptorHeap(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
#ifdef MULLION_USE_EMBEDDED_HEAP_POINTER
  EMBEDDED_DESCRIPTOR_HANDLE impl(Handle);
  return {impl.extract<MTLD3D12DescriptorHeap>(), (UINT)impl.Descriptor};
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline D3D12_CPU_DESCRIPTOR_HANDLE
GetShaderVisibleDescriptor(MTLD3D12DescriptorHeap *pHeap, UINT Index) {
#ifdef MULLION_USE_EMBEDDED_HEAP_POINTER
  return EMBEDDED_DESCRIPTOR_HANDLE(pHeap, Index);
#else
  IMPLEMENT_ME
  return {};
#endif
  //
}

inline std::tuple<MTLD3D12SamplerDescriptorHeap *, UINT>
GetSamplerDescriptorHeap(MTLD3D12Device *pDevice, D3D12_CPU_DESCRIPTOR_HANDLE Handle) {
#ifdef MULLION_USE_EMBEDDED_HEAP_POINTER
  EMBEDDED_DESCRIPTOR_HANDLE impl(Handle);
  return {impl.extract<MTLD3D12SamplerDescriptorHeap>(), (UINT)impl.Descriptor};
#else
  IMPLEMENT_ME
  return {};
#endif
}

inline D3D12_CPU_DESCRIPTOR_HANDLE
GetSamplerDescriptor(MTLD3D12SamplerDescriptorHeap *pHeap, UINT Index) {
#ifdef MULLION_USE_EMBEDDED_HEAP_POINTER
  return EMBEDDED_DESCRIPTOR_HANDLE(pHeap, Index);
#else
  IMPLEMENT_ME
  return {};
#endif
}

template <typename VIEW_DESC>
HRESULT ExtractEntireResourceViewDescription(const D3D12_RESOURCE_DESC &ResourceDesc, VIEW_DESC *pViewDescOut);

HRESULT ValidateResourceStates(
    D3D12_RESOURCE_STATES State, const D3D12_HEAP_PROPERTIES *pHeapProps, const D3D12_RESOURCE_DESC *pDesc
);

HRESULT ValidateHeapProperties(const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS Flags);

D3D12_BOX GetResourceExtent(const D3D12_RESOURCE_DESC &Desc, UINT MipSlice);

UINT DecomposeSubresource(
    const D3D12_RESOURCE_DESC &Desc, UINT Subresource = 0, UINT *pMipSlice = NULL, UINT *pArraySlice = NULL,
    UINT *pPlaneSlice = NULL
);

namespace sdk {
// GPU upload heaps (DirectX-Specs, D3D12 GPU Upload Heaps), which the toolchain's d3d12.h lacks
constexpr auto D3D12_HEAP_TYPE_GPU_UPLOAD = D3D12_HEAP_TYPE(5);
// render passes' local accesses (DirectX-Specs, Render Passes), which the toolchain's d3d12.h lacks too, past the
// range of its D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE
constexpr UINT D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE_LOCAL_SRV = 5;
constexpr UINT D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE_LOCAL_UAV = 6;
} // namespace sdk

bool IsCpuVisibleHeap(const D3D12_HEAP_PROPERTIES *pHeapProps);

// whether these bytes are a container (of a shader, a library or a root signature) that is what its hash says, or
// has none while experimental shader models are on (D3D12EnableExperimentalFeatures). Direct3D checks that before
// it reads anything else of one, and refuses what is not with E_INVALIDARG
bool ShaderContainerHolds(const void *container, size_t size);
bool ShaderContainerHolds(const PipelineShader &shader);
// how much of a shader's bytecode is its container: its header's size where that is less than the length given
size_t ShaderContainerLength(const void *code, size_t size);
// the SHA1 of a shader's bytecode, which one that held (ShaderContainerHolds) does not compute again
Sha1Digest ShaderDigest(const void *code, size_t size, ShaderIdentity *metal = nullptr);

// whether `device` has the features a shader container requires: the low bits of its feature info part (SFI0,
// DxilContainer.h), which DxilConstants.h calls feature requirements
bool ShaderFeaturesSupported(MTLD3D12Device *device, const void *container, size_t size);
// the kind of program a shader container holds, a D3D10_SB_TOKENIZED_PROGRAM_TYPE, which the kinds of DXIL continue:
// the first dword of its DXIL, SHEX or SHDR part from bit 16. -1 where it has none
int ShaderProgramType(const void *container, size_t size);

bool IsD3D12BoxInBounds(D3D12_BOX &box, D3D12_BOX &bounds);

} // namespace mullion
