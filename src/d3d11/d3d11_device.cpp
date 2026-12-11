#include "mullion_heartbeat.hpp"
#include "com/com_guid.hpp"
#include "d3d11_fence.hpp"
#include "d3d11_input_layout.hpp"
#include "d3d11_interfaces.hpp"
#include "d3d11_multithread.hpp"
#include "d3d11_on12.hpp"
#include "d3d11_pipeline.hpp"
#include "d3d11_class_linkage.hpp"
#include "d3d11_inspection.hpp"
#include "d3d11_context.hpp"
#include "d3d11_context_state.hpp"
#include "d3d11_device.hpp"
#include "d3d11_pipeline_cache.hpp"
#include "d3d11_private.h"
#include "d3d11_query.hpp"
#include "d3d11_swapchain.hpp"
#include "d3d11_state_object.hpp"
#include "dxgi_interfaces.h"
#include "../d3d10/d3d10_device.hpp"
#include "mullion_command_queue.hpp"
#include "mullion_device.hpp"
#include "mullion_format.hpp"
#include "ftl.hpp"
#include "d3d11_resource.hpp"
#include "d3d11_enumerable.hpp"
#include "dxgi_object.hpp"
#include <algorithm>
#include <atomic>
#include <memory>
#include <d3d11sdklayers.h>
#include <deque>
#include <mutex>
#include <set>
#include <span>
#include "d3d11_4.h"
#include "util_win32_compat.h"

namespace mullion {

const GUID kRenderdocUUID = {0xa7aa6116,
                             0x9c8d,
                             0x4bba,
                             {0x90, 0x83, 0xb4, 0xd8, 0x16, 0xb7, 0x1b, 0x78}};
const GUID kPixUUID = {0x9f251514,
                       0x9d4d,
                       0x4902,
                       {0x9d, 0x60, 0x18, 0x98, 0x8a, 0xb7, 0xd4, 0xb5}};
const GUID kGpaUUID = {0xccffef16,
                       0x7b69,
                       0x468f,
                       {0xbc, 0xe3, 0xcd, 0x95, 0x33, 0x69, 0xa3, 0x9a}};

class D3D11InfoQueue final : public ID3D11InfoQueue {
  struct FilterList {
    std::vector<D3D11_MESSAGE_CATEGORY> categories;
    std::vector<D3D11_MESSAGE_SEVERITY> severities;
    std::vector<D3D11_MESSAGE_ID> ids;

    bool empty() const { return categories.empty() && severities.empty() && ids.empty(); }
    bool matches(D3D11_MESSAGE_CATEGORY category, D3D11_MESSAGE_SEVERITY severity, D3D11_MESSAGE_ID id) const {
      return std::find(categories.begin(), categories.end(), category) != categories.end() ||
             std::find(severities.begin(), severities.end(), severity) != severities.end() ||
             std::find(ids.begin(), ids.end(), id) != ids.end();
    }
    template <typename T> static void append(std::vector<T> &values, UINT count, const T *entries) {
      for (UINT i = 0; i < count; ++i)
        if (std::find(values.begin(), values.end(), entries[i]) == values.end())
          values.push_back(entries[i]);
    }
    bool add(const D3D11_INFO_QUEUE_FILTER_DESC &desc) {
      if ((desc.NumCategories && !desc.pCategoryList) || (desc.NumSeverities && !desc.pSeverityList) ||
          (desc.NumIDs && !desc.pIDList))
        return false;
      append(categories, desc.NumCategories, desc.pCategoryList);
      append(severities, desc.NumSeverities, desc.pSeverityList);
      append(ids, desc.NumIDs, desc.pIDList);
      return true;
    }
    SIZE_T bytes() const {
      return categories.size() * sizeof(D3D11_MESSAGE_CATEGORY) + severities.size() * sizeof(D3D11_MESSAGE_SEVERITY) +
             ids.size() * sizeof(D3D11_MESSAGE_ID);
    }
    template <typename T> static void write(const std::vector<T> &values, UINT &count, T *&entries, char *&data) {
      count = values.size();
      entries = values.empty() ? nullptr : reinterpret_cast<T *>(data);
      if (!values.empty())
        memcpy(data, values.data(), values.size() * sizeof(T));
      data += values.size() * sizeof(T);
    }
    void write(D3D11_INFO_QUEUE_FILTER_DESC &desc, char *&data) const {
      write(categories, desc.NumCategories, desc.pCategoryList, data);
      write(severities, desc.NumSeverities, desc.pSeverityList, data);
      write(ids, desc.NumIDs, desc.pIDList, data);
    }
  };
  struct Filter {
    FilterList allow, deny;
    bool accepts(D3D11_MESSAGE_CATEGORY category, D3D11_MESSAGE_SEVERITY severity, D3D11_MESSAGE_ID id) const {
      return (allow.empty() || allow.matches(category, severity, id)) && !deny.matches(category, severity, id);
    }
    bool add(const D3D11_INFO_QUEUE_FILTER &filter) { return allow.add(filter.AllowList) && deny.add(filter.DenyList); }
  };
  struct Message {
    D3D11_MESSAGE_CATEGORY category;
    D3D11_MESSAGE_SEVERITY severity;
    D3D11_MESSAGE_ID id;
    std::string description;
  };

public:
  D3D11InfoQueue(IUnknown *container) : container_(container) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    return container_->QueryInterface(iid, out);
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return container_->AddRef(); }
  ULONG STDMETHODCALLTYPE Release() override { return container_->Release(); }

  HRESULT STDMETHODCALLTYPE SetMessageCountLimit(UINT64 limit) override {
    std::lock_guard lock(mutex_);
    limit_ = limit;
    while (messages_.size() > limit_) {
      messages_.pop_front();
      ++discarded_;
    }
    return S_OK;
  }
  void STDMETHODCALLTYPE ClearStoredMessages() override {
    std::lock_guard lock(mutex_);
    messages_.clear();
    allowed_ = denied_ = discarded_ = 0;
  }
  HRESULT STDMETHODCALLTYPE GetMessage(UINT64 index, D3D11_MESSAGE *out, SIZE_T *bytes) override {
    std::lock_guard lock(mutex_);
    if (!bytes)
      return E_INVALIDARG;
    for (const auto &message : messages_) {
      if (!retrieval_.back().accepts(message.category, message.severity, message.id))
        continue;
      if (index--)
        continue;
      auto size = sizeof(*out) + message.description.size() + 1;
      auto available = out ? *bytes : 0;
      *bytes = size;
      if (!out)
        return S_OK;
      if (available < size)
        return DXGI_ERROR_MORE_DATA;
      auto data = reinterpret_cast<char *>(out + 1);
      memcpy(data, message.description.c_str(), message.description.size() + 1);
      *out = {message.category, message.severity, message.id, data, message.description.size() + 1};
      return S_OK;
    }
    return E_INVALIDARG;
  }
  UINT64 STDMETHODCALLTYPE GetNumMessagesAllowedByStorageFilter() override {
    std::lock_guard lock(mutex_);
    return allowed_;
  }
  UINT64 STDMETHODCALLTYPE GetNumMessagesDeniedByStorageFilter() override {
    std::lock_guard lock(mutex_);
    return denied_;
  }
  UINT64 STDMETHODCALLTYPE GetNumStoredMessages() override {
    std::lock_guard lock(mutex_);
    return messages_.size();
  }
  UINT64 STDMETHODCALLTYPE GetNumStoredMessagesAllowedByRetrievalFilter() override {
    std::lock_guard lock(mutex_);
    return std::count_if(messages_.begin(), messages_.end(), [&](const Message &message) {
      return retrieval_.back().accepts(message.category, message.severity, message.id);
    });
  }
  UINT64 STDMETHODCALLTYPE GetNumMessagesDiscardedByMessageCountLimit() override {
    std::lock_guard lock(mutex_);
    return discarded_;
  }
  UINT64 STDMETHODCALLTYPE GetMessageCountLimit() override {
    std::lock_guard lock(mutex_);
    return limit_;
  }

  HRESULT STDMETHODCALLTYPE AddStorageFilterEntries(D3D11_INFO_QUEUE_FILTER *filter) override {
    return AddFilter(storage_, filter, false);
  }
  HRESULT STDMETHODCALLTYPE GetStorageFilter(D3D11_INFO_QUEUE_FILTER *out, SIZE_T *bytes) override {
    return GetFilter(storage_, out, bytes);
  }
  void STDMETHODCALLTYPE ClearStorageFilter() override {
    std::lock_guard lock(mutex_);
    storage_.back() = {};
  }
  HRESULT STDMETHODCALLTYPE PushEmptyStorageFilter() override {
    D3D11_INFO_QUEUE_FILTER empty{};
    return AddFilter(storage_, &empty, true);
  }
  HRESULT STDMETHODCALLTYPE PushCopyOfStorageFilter() override { return CopyFilter(storage_); }
  HRESULT STDMETHODCALLTYPE PushStorageFilter(D3D11_INFO_QUEUE_FILTER *filter) override {
    return AddFilter(storage_, filter, true);
  }
  void STDMETHODCALLTYPE PopStorageFilter() override {
    std::lock_guard lock(mutex_);
    if (storage_.size() > 1)
      storage_.pop_back();
  }
  UINT STDMETHODCALLTYPE GetStorageFilterStackSize() override {
    std::lock_guard lock(mutex_);
    return storage_.size();
  }
  HRESULT STDMETHODCALLTYPE AddRetrievalFilterEntries(D3D11_INFO_QUEUE_FILTER *filter) override {
    return AddFilter(retrieval_, filter, false);
  }
  HRESULT STDMETHODCALLTYPE GetRetrievalFilter(D3D11_INFO_QUEUE_FILTER *out, SIZE_T *bytes) override {
    return GetFilter(retrieval_, out, bytes);
  }
  void STDMETHODCALLTYPE ClearRetrievalFilter() override {
    std::lock_guard lock(mutex_);
    retrieval_.back() = {};
  }
  HRESULT STDMETHODCALLTYPE PushEmptyRetrievalFilter() override {
    D3D11_INFO_QUEUE_FILTER empty{};
    return AddFilter(retrieval_, &empty, true);
  }
  HRESULT STDMETHODCALLTYPE PushCopyOfRetrievalFilter() override { return CopyFilter(retrieval_); }
  HRESULT STDMETHODCALLTYPE PushRetrievalFilter(D3D11_INFO_QUEUE_FILTER *filter) override {
    return AddFilter(retrieval_, filter, true);
  }
  void STDMETHODCALLTYPE PopRetrievalFilter() override {
    std::lock_guard lock(mutex_);
    if (retrieval_.size() > 1)
      retrieval_.pop_back();
  }
  UINT STDMETHODCALLTYPE GetRetrievalFilterStackSize() override {
    std::lock_guard lock(mutex_);
    return retrieval_.size();
  }

  HRESULT STDMETHODCALLTYPE AddMessage(D3D11_MESSAGE_CATEGORY category, D3D11_MESSAGE_SEVERITY severity,
                                       D3D11_MESSAGE_ID id, LPCSTR description) override {
    if (!description || category < D3D11_MESSAGE_CATEGORY_APPLICATION_DEFINED ||
        category > D3D11_MESSAGE_CATEGORY_SHADER || severity < D3D11_MESSAGE_SEVERITY_CORRUPTION ||
        severity > D3D11_MESSAGE_SEVERITY_MESSAGE)
      return E_INVALIDARG;
    std::unique_lock lock(mutex_);
    if (!storage_.back().accepts(category, severity, id)) {
      ++denied_;
      return S_OK;
    }
    try {
      if (limit_) {
        messages_.push_back({category, severity, id, description});
        if (messages_.size() > limit_) {
          messages_.pop_front();
          ++discarded_;
        }
      } else {
        ++discarded_;
      }
    } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
    }
    ++allowed_;
    bool output = !mute_;
    bool stop = break_categories_.contains(category) || break_severities_.contains(severity) || break_ids_.contains(id);
    lock.unlock();
    if (output)
      OutputDebugStringA(description);
    if (stop)
      DebugBreak();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE AddApplicationMessage(D3D11_MESSAGE_SEVERITY severity, LPCSTR description) override {
    return AddMessage(D3D11_MESSAGE_CATEGORY_APPLICATION_DEFINED, severity, D3D11_MESSAGE_ID_STRING_FROM_APPLICATION,
                      description);
  }
  HRESULT STDMETHODCALLTYPE SetBreakOnCategory(D3D11_MESSAGE_CATEGORY category, BOOL enable) override {
    if (category < D3D11_MESSAGE_CATEGORY_APPLICATION_DEFINED || category > D3D11_MESSAGE_CATEGORY_SHADER)
      return E_INVALIDARG;
    return SetBreak(break_categories_, category, enable);
  }
  HRESULT STDMETHODCALLTYPE SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY severity, BOOL enable) override {
    if (severity < D3D11_MESSAGE_SEVERITY_CORRUPTION || severity > D3D11_MESSAGE_SEVERITY_MESSAGE)
      return E_INVALIDARG;
    return SetBreak(break_severities_, severity, enable);
  }
  HRESULT STDMETHODCALLTYPE SetBreakOnID(D3D11_MESSAGE_ID id, BOOL enable) override {
    return SetBreak(break_ids_, id, enable);
  }
  BOOL STDMETHODCALLTYPE GetBreakOnCategory(D3D11_MESSAGE_CATEGORY category) override {
    std::lock_guard lock(mutex_);
    return break_categories_.contains(category);
  }
  BOOL STDMETHODCALLTYPE GetBreakOnSeverity(D3D11_MESSAGE_SEVERITY severity) override {
    std::lock_guard lock(mutex_);
    return break_severities_.contains(severity);
  }
  BOOL STDMETHODCALLTYPE GetBreakOnID(D3D11_MESSAGE_ID id) override {
    std::lock_guard lock(mutex_);
    return break_ids_.contains(id);
  }
  void STDMETHODCALLTYPE SetMuteDebugOutput(BOOL mute) override {
    std::lock_guard lock(mutex_);
    mute_ = !!mute;
  }
  BOOL STDMETHODCALLTYPE GetMuteDebugOutput() override {
    std::lock_guard lock(mutex_);
    return mute_;
  }

private:
  HRESULT AddFilter(std::vector<Filter> &stack, const D3D11_INFO_QUEUE_FILTER *filter, bool push) {
    if (!filter)
      return E_INVALIDARG;
    std::lock_guard lock(mutex_);
    try {
      auto next = push ? Filter{} : stack.back();
      if (!next.add(*filter))
        return E_INVALIDARG;
      if (push)
        stack.push_back(std::move(next));
      else
        stack.back() = std::move(next);
      return S_OK;
    } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
    }
  }
  HRESULT CopyFilter(std::vector<Filter> &stack) {
    std::lock_guard lock(mutex_);
    try {
      stack.push_back(stack.back());
      return S_OK;
    } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
    }
  }
  HRESULT GetFilter(const std::vector<Filter> &stack, D3D11_INFO_QUEUE_FILTER *out, SIZE_T *bytes) {
    if (!bytes)
      return E_INVALIDARG;
    std::lock_guard lock(mutex_);
    const auto &filter = stack.back();
    auto size = sizeof(*out) + filter.allow.bytes() + filter.deny.bytes();
    auto available = out ? *bytes : 0;
    *bytes = size;
    if (!out)
      return S_OK;
    if (available < size)
      return DXGI_ERROR_MORE_DATA;
    auto data = reinterpret_cast<char *>(out + 1);
    filter.allow.write(out->AllowList, data);
    filter.deny.write(out->DenyList, data);
    return S_OK;
  }
  template <typename T> HRESULT SetBreak(std::set<T> &conditions, T value, BOOL enable) {
    std::lock_guard lock(mutex_);
    try {
      if (enable)
        conditions.insert(value);
      else
        conditions.erase(value);
      return S_OK;
    } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
    }
  }

  IUnknown *container_;
  std::mutex mutex_;
  std::vector<Filter> storage_{1}, retrieval_{1};
  std::deque<Message> messages_;
  std::set<D3D11_MESSAGE_CATEGORY> break_categories_;
  std::set<D3D11_MESSAGE_SEVERITY> break_severities_;
  std::set<D3D11_MESSAGE_ID> break_ids_;
  UINT64 limit_ = D3D11_INFO_QUEUE_DEFAULT_MESSAGE_COUNT_LIMIT;
  UINT64 allowed_ = 0, denied_ = 0, discarded_ = 0;
  BOOL mute_ = FALSE;
};
class MTLD3D11DeviceImpl final : public MTLD3D11Device, public IMTLD3D11DeviceExt, public IMTLSwapChainFactory {
friend class MTLD3D11DXGIDevice;
public:
  MTLD3D11DeviceImpl(
      MTLDXGIObject<IMTLDXGIDevice> *container, IMTLDXGIAdapter *pAdapter, D3D_FEATURE_LEVEL FeatureLevel,
      UINT FeatureFlags, Device &device
  ) :
      container_(container),
      feature_level_(FeatureLevel),
      feature_flags_(FeatureFlags),
      features_(container->GetMTLDevice()),
      sampler_states_(this),
      rasterizer_states_(this),
      depthstencil_states_(this),
      device_(device),
      d3dmt_(static_cast<ID3D11Device *>(this), mutex) {
    texture_pool = std::make_shared<D3D11TexturePool>(container->GetMTLDevice(), pAdapter);
    commandlist_pool_ = InitializeCommandListPool(this);
    pipeline_cache_ = InitializePipelineCache(this);
    rasterizer_states_.CreateStateObject(&kDefaultRasterizerDesc, &default_rasterizer_state_);
    default_rasterizer_state_->Release();
    context_ = InitializeImmediateContext(this, device_.queue());
    d3d10_ = std::make_unique<MTLD3D10Device>(this, context_.get());
    if (FeatureFlags & D3D11_CREATE_DEVICE_DEBUG)
      info_queue_ = std::make_unique<D3D11InfoQueue>(container);
    is_traced_ = !!::GetModuleHandle("dxgitrace.dll");
    format_inspector_.Inspect(GetMTLDevice());
    // D3D11 has no residency set of its own: its large buffers and textures stay wired while the GPU idles in the
    // heartbeat's (src/mullion/mullion_heartbeat.hpp)
    heartbeat::KeepAllocations(GetMTLDevice());
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) override {
    return container_->QueryInterface(riid, ppvObject);
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return container_->AddRef(); }

  ULONG STDMETHODCALLTYPE Release() override { return container_->Release(); }

  bool IsTraced() override { return is_traced_; }

  IMTLD3D11RasterizerState *GetDefaultRasterizerState() override { return default_rasterizer_state_; }

  HRESULT STDMETHODCALLTYPE
  CreateBuffer(const D3D11_BUFFER_DESC *pDesc,
               const D3D11_SUBRESOURCE_DATA *pInitialData,
               ID3D11Buffer **ppBuffer) override {
    InitReturnPtr(ppBuffer);

    if (!pDesc || (pDesc->ByteWidth == 0 && !(pDesc->MiscFlags & D3D11_RESOURCE_MISC_TILE_POOL)) ||
        (pInitialData && !pInitialData->pSysMem))
      return E_INVALIDARG;

    if ((pDesc->BindFlags & D3D11_BIND_CONSTANT_BUFFER) &&
        (pDesc->BindFlags != D3D11_BIND_CONSTANT_BUFFER ||
         pDesc->ByteWidth % (sizeof(float) * D3D11_COMMONSHADER_CONSTANT_BUFFER_COMPONENTS)))
      return E_INVALIDARG;
    if ((pDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) &&
        (!(pDesc->BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)) ||
         (pDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED)))
      return E_INVALIDARG;
    D3D11_BUFFER_DESC desc = *pDesc;
    if (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) {
      if (!desc.StructureByteStride || desc.StructureByteStride % sizeof(UINT) ||
          desc.StructureByteStride > D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
          desc.ByteWidth % desc.StructureByteStride ||
          (desc.BindFlags & ~(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)))
        return E_INVALIDARG;
    } else {
      desc.StructureByteStride = 0;
    }
    constexpr UINT input = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_CONSTANT_BUFFER |
                           D3D11_BIND_SHADER_RESOURCE;
    if ((desc.BindFlags & ~(input | (kD3D11OutputBindFlags & ~D3D11_BIND_DEPTH_STENCIL))) ||
        ((desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) && (desc.BindFlags & D3D11_BIND_STREAM_OUTPUT)) ||
        !ValidUsage(desc.Usage, desc.BindFlags, desc.CPUAccessFlags, pInitialData, true) ||
        // no miscellaneous flag on a buffer the CPU maps: "The D3D11_RESOURCE_MISC_FLAG cannot be used when
        // creating resources with D3D11_CPU_ACCESS flags" (Microsoft Learn, D3D11_FEATURE_DATA_D3D11_OPTIONS1)
        (desc.Usage == D3D11_USAGE_DEFAULT && desc.CPUAccessFlags && desc.MiscFlags) ||
        (desc.MiscFlags &
         (D3D11_RESOURCE_MISC_TILE_POOL | D3D11_RESOURCE_MISC_TILED | D3D11_RESOURCE_MISC_GENERATE_MIPS |
          D3D11_RESOURCE_MISC_TEXTURECUBE)))
      return E_INVALIDARG;
    // GDI draws on textures only (Wine's d3d10core test_create_buffer has Windows refuse a buffer of it)
    if (desc.MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE)
      return E_INVALIDARG;

    try {
      switch (pDesc->Usage) {
      case D3D11_USAGE_DEFAULT:
      case D3D11_USAGE_IMMUTABLE:
      case D3D11_USAGE_DYNAMIC:
        return ppBuffer ? mullion::CreateBuffer(this, &desc, pInitialData, ppBuffer) : S_FALSE;
      case D3D11_USAGE_STAGING:
        return ppBuffer ? CreateStagingBuffer(this, &desc, pInitialData, ppBuffer) : S_FALSE;
      default:
        MULLION_UNREACHABLE
      }
    } catch (const MTLD3DError &err) {
      ERR(err.message());
      return E_FAIL;
    }
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture1D(const D3D11_TEXTURE1D_DESC *pDesc,
                  const D3D11_SUBRESOURCE_DATA *pInitialData,
                  ID3D11Texture1D **ppTexture1D) override {

    InitReturnPtr(ppTexture1D);

    if (!pDesc)
      return E_INVALIDARG;

    if (pDesc->MiscFlags & D3D11_RESOURCE_MISC_TILED)
      return E_INVALIDARG; // not supported yet

    if (FAILED(ValidateTexture(pDesc, pInitialData)))
      return E_INVALIDARG;
    if (!ppTexture1D)
      return S_FALSE;

    try {
      switch (pDesc->Usage) {
      case D3D11_USAGE_DEFAULT:
      case D3D11_USAGE_IMMUTABLE:
        return CreateDeviceTexture1D(this, pDesc, pInitialData, ppTexture1D);
      case D3D11_USAGE_DYNAMIC: {
        HRESULT hr = CreateDynamicLinearTexture1D(this, pDesc, pInitialData, ppTexture1D);
        if (SUCCEEDED(hr))
          return hr;
        return CreateDynamicTexture1D(this, pDesc, pInitialData, ppTexture1D);
      }
      case D3D11_USAGE_STAGING:
        return CreateStagingTexture1D(this, pDesc, pInitialData, ppTexture1D);
      }
      return S_OK;
    } catch (const MTLD3DError &err) {
      ERR(err.message());
      return E_FAIL;
    }
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture2D(const D3D11_TEXTURE2D_DESC *pDesc,
                  const D3D11_SUBRESOURCE_DATA *pInitialData,
                  ID3D11Texture2D **ppTexture2D) override {
    D3D11_TEXTURE2D_DESC1 desc1;
    UpgradeResourceDescription(pDesc, desc1);
    return CreateTexture2D1(&desc1, pInitialData,
                            (ID3D11Texture2D1 **)ppTexture2D);
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture3D(const D3D11_TEXTURE3D_DESC *pDesc,
                  const D3D11_SUBRESOURCE_DATA *pInitialData,
                  ID3D11Texture3D **ppTexture3D) override {
    D3D11_TEXTURE3D_DESC1 desc1;
    UpgradeResourceDescription(pDesc, desc1);
    return CreateTexture3D1(&desc1, pInitialData,
                            (ID3D11Texture3D1 **)ppTexture3D);
  }

  HRESULT STDMETHODCALLTYPE CreateShaderResourceView(
      ID3D11Resource *pResource, const D3D11_SHADER_RESOURCE_VIEW_DESC *pDesc,
      ID3D11ShaderResourceView **ppSRView) override {
    if (pDesc) {
      D3D11_SHADER_RESOURCE_VIEW_DESC1 desc1;
      UpgradeViewDescription(pDesc, desc1);
      auto texture = pResource ? GetTexture(pResource) : nullptr;
      if (texture && texture->chroma) {
        UINT plane = pDesc->Format == DXGI_FORMAT_R8G8_UNORM || pDesc->Format == DXGI_FORMAT_R8G8_UINT;
        if (pDesc->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D)
          desc1.Texture2D.PlaneSlice = plane;
        else if (pDesc->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY)
          desc1.Texture2DArray.PlaneSlice = plane;
      }
      return CreateShaderResourceView1(pResource, &desc1,
                                       (ID3D11ShaderResourceView1 **)ppSRView);
    }
    return CreateShaderResourceView1(pResource, nullptr,
                                     (ID3D11ShaderResourceView1 **)ppSRView);
  }

  HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(
      ID3D11Resource *pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *pDesc,
      ID3D11UnorderedAccessView **ppUAView) override {
    if (pDesc) {
      D3D11_UNORDERED_ACCESS_VIEW_DESC1 desc1;
      UpgradeViewDescription(pDesc, desc1);
      auto texture = pResource ? GetTexture(pResource) : nullptr;
      if (texture && texture->chroma) {
        UINT plane = pDesc->Format == DXGI_FORMAT_R8G8_UNORM || pDesc->Format == DXGI_FORMAT_R8G8_UINT;
        if (pDesc->ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D)
          desc1.Texture2D.PlaneSlice = plane;
        else if (pDesc->ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2DARRAY)
          desc1.Texture2DArray.PlaneSlice = plane;
      }
      return CreateUnorderedAccessView1(
          pResource, &desc1, (ID3D11UnorderedAccessView1 **)ppUAView);
    }
    return CreateUnorderedAccessView1(pResource, nullptr,
                                      (ID3D11UnorderedAccessView1 **)ppUAView);
  }

  HRESULT STDMETHODCALLTYPE CreateRenderTargetView(
      ID3D11Resource *pResource, const D3D11_RENDER_TARGET_VIEW_DESC *pDesc,
      ID3D11RenderTargetView **ppRTView) override {
    if (pDesc) {
      D3D11_RENDER_TARGET_VIEW_DESC1 desc1;
      UpgradeViewDescription(pDesc, desc1);
      auto texture = pResource ? GetTexture(pResource) : nullptr;
      if (texture && texture->chroma) {
        UINT plane = pDesc->Format == DXGI_FORMAT_R8G8_UNORM || pDesc->Format == DXGI_FORMAT_R8G8_UINT;
        if (pDesc->ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D)
          desc1.Texture2D.PlaneSlice = plane;
        else if (pDesc->ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY)
          desc1.Texture2DArray.PlaneSlice = plane;
      }
      return CreateRenderTargetView1(pResource, &desc1,
                                     (ID3D11RenderTargetView1 **)ppRTView);
    }
    return CreateRenderTargetView1(pResource, nullptr,
                                   (ID3D11RenderTargetView1 **)ppRTView);
  }

  HRESULT STDMETHODCALLTYPE CreateDepthStencilView(
      ID3D11Resource *pResource, const D3D11_DEPTH_STENCIL_VIEW_DESC *pDesc,
      ID3D11DepthStencilView **ppDepthStencilView) override {
    InitReturnPtr(ppDepthStencilView);

    if (!pResource)
      return E_INVALIDARG;

    return static_cast<D3D11ResourceCommon *>(pResource)->CreateDepthStencilView(pDesc, ppDepthStencilView);
  }

  HRESULT STDMETHODCALLTYPE CreateInputLayout(
      const D3D11_INPUT_ELEMENT_DESC *pInputElementDescs, UINT NumElements,
      const void *pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength,
      ID3D11InputLayout **ppInputLayout) override {
    InitReturnPtr(ppInputLayout);

    if (!pInputElementDescs)
      return E_INVALIDARG;
    if (!pShaderBytecodeWithInputSignature)
      return E_INVALIDARG;

    return pipeline_cache_->AddInputLayout(
        pShaderBytecodeWithInputSignature, pInputElementDescs, NumElements,
        (IMTLD3D11InputLayout **)ppInputLayout);
  }

  HRESULT STDMETHODCALLTYPE
  CreateVertexShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                     ID3D11ClassLinkage *pClassLinkage,
                     ID3D11VertexShader **ppVertexShader) override {
    InitReturnPtr(ppVertexShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    return pipeline_cache_->AddVertexShader(pShaderBytecode, BytecodeLength,
                                            ppVertexShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateGeometryShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                       ID3D11ClassLinkage *pClassLinkage,
                       ID3D11GeometryShader **ppGeometryShader) override {
    InitReturnPtr(ppGeometryShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    return pipeline_cache_->AddGeometryShader(pShaderBytecode, BytecodeLength,
                                              ppGeometryShader);
  }

  HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(
      const void *pShaderBytecode, SIZE_T BytecodeLength,
      const D3D11_SO_DECLARATION_ENTRY *pSODeclaration, UINT NumEntries,
      const UINT *pBufferStrides, UINT NumStrides, UINT RasterizedStream,
      ID3D11ClassLinkage *pClassLinkage,
      ID3D11GeometryShader **ppGeometryShader) override {
    InitReturnPtr(ppGeometryShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    // no declaration is a geometry shader alone, which a count of none with a declaration is not, nor a stream past
    // the last (Wine's test_stream_output has both from Windows); entries and strides need their arrays, and there are
    // at most D3D11_SO_BUFFER_SLOT_COUNT strides
    if (!pSODeclaration != !NumEntries || (NumStrides && !pBufferStrides) || NumStrides > D3D11_SO_BUFFER_SLOT_COUNT ||
        (RasterizedStream >= D3D11_SO_STREAM_COUNT && RasterizedStream != D3D11_SO_NO_RASTERIZED_STREAM))
      return E_INVALIDARG;
    // below 11_0 a declaration has Direct3D 10's limits: stream 0 is rasterized, there is one stride and only with
    // entries, and each of several slots takes one entry ("Stream-Output Stage"; Wine's test_fl10_stream_output_desc,
    // and its own check of the stride count)
    if (GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
      UINT per_slot[D3D11_SO_BUFFER_SLOT_COUNT] = {};
      bool has_gap = false;
      for (auto &entry : std::span(pSODeclaration, NumEntries)) {
        if (entry.Stream != 0 || entry.OutputSlot >= std::size(per_slot))
          return E_INVALIDARG;
        per_slot[entry.OutputSlot]++;
        if (!entry.SemanticName)
          has_gap = true;
      }
      if (RasterizedStream || NumStrides > 1 || (!NumEntries && NumStrides) ||
          (per_slot[0] != NumEntries &&
           (has_gap || std::ranges::any_of(per_slot, [](UINT count) { return count > 1; }))))
        return E_INVALIDARG;
    }
    if (!NumEntries)
      return pipeline_cache_->AddGeometryShader(pShaderBytecode, BytecodeLength, ppGeometryShader);

    Com<IMTLD3D11StreamOutputLayout> so_layout;
    HRESULT hr = pipeline_cache_->AddStreamOutputLayout(
        pShaderBytecode, BytecodeLength, NumEntries, pSODeclaration, NumStrides, pBufferStrides, RasterizedStream,
        &so_layout
    );
    if (FAILED(hr))
      return hr;
    // with no pointer for the shader the call validates and says so
    if (!ppGeometryShader)
      return S_FALSE;
    return so_layout->QueryInterface(IID_PPV_ARGS(ppGeometryShader));
  }

  HRESULT STDMETHODCALLTYPE
  CreatePixelShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                    ID3D11ClassLinkage *pClassLinkage,
                    ID3D11PixelShader **ppPixelShader) override {
    InitReturnPtr(ppPixelShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    return pipeline_cache_->AddPixelShader(pShaderBytecode, BytecodeLength,
                                           ppPixelShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateHullShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                   ID3D11ClassLinkage *pClassLinkage,
                   ID3D11HullShader **ppHullShader) override {
    InitReturnPtr(ppHullShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    return pipeline_cache_->AddHullShader(pShaderBytecode, BytecodeLength,
                                          ppHullShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateDomainShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                     ID3D11ClassLinkage *pClassLinkage,
                     ID3D11DomainShader **ppDomainShader) override {
    InitReturnPtr(ppDomainShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    return pipeline_cache_->AddDomainShader(pShaderBytecode, BytecodeLength,
                                            ppDomainShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateComputeShader(const void *pShaderBytecode, SIZE_T BytecodeLength,
                      ID3D11ClassLinkage *pClassLinkage,
                      ID3D11ComputeShader **ppComputeShader) override {
    InitReturnPtr(ppComputeShader);
    if (pClassLinkage != nullptr)
      WARN("Class linkage not supported");

    return pipeline_cache_->AddComputeShader(pShaderBytecode, BytecodeLength,
                                             ppComputeShader);
  }

  HRESULT STDMETHODCALLTYPE
  CreateClassLinkage(ID3D11ClassLinkage **ppLinkage) override {
    *ppLinkage = ref(new MTLD3D11ClassLinkage(this));
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateBlendState(const D3D11_BLEND_DESC *pBlendStateDesc,
                   ID3D11BlendState **ppBlendState) override {
    InitReturnPtr(ppBlendState);
    if (!pBlendStateDesc)
      return E_INVALIDARG;
    ID3D11BlendState1 *pBlendState1;
    D3D11_BLEND_DESC1 desc;
    desc.AlphaToCoverageEnable = pBlendStateDesc->AlphaToCoverageEnable;
    desc.IndependentBlendEnable = pBlendStateDesc->IndependentBlendEnable;

    for (uint32_t i = 0; i < 8; i++) {
      desc.RenderTarget[i].BlendEnable =
          pBlendStateDesc->RenderTarget[i].BlendEnable;
      desc.RenderTarget[i].LogicOpEnable = FALSE;
      desc.RenderTarget[i].LogicOp = D3D11_LOGIC_OP_NOOP;
      desc.RenderTarget[i].SrcBlend = pBlendStateDesc->RenderTarget[i].SrcBlend;
      desc.RenderTarget[i].DestBlend =
          pBlendStateDesc->RenderTarget[i].DestBlend;
      desc.RenderTarget[i].BlendOp = pBlendStateDesc->RenderTarget[i].BlendOp;
      desc.RenderTarget[i].SrcBlendAlpha =
          pBlendStateDesc->RenderTarget[i].SrcBlendAlpha;
      desc.RenderTarget[i].DestBlendAlpha =
          pBlendStateDesc->RenderTarget[i].DestBlendAlpha;
      desc.RenderTarget[i].BlendOpAlpha =
          pBlendStateDesc->RenderTarget[i].BlendOpAlpha;
      desc.RenderTarget[i].RenderTargetWriteMask =
          pBlendStateDesc->RenderTarget[i].RenderTargetWriteMask;
    }
    auto hr = CreateBlendState1(&desc, ppBlendState ? &pBlendState1 : nullptr);
    if (ppBlendState)
      *ppBlendState = pBlendState1;
    return hr;
  }

  HRESULT STDMETHODCALLTYPE CreateDepthStencilState(
      const D3D11_DEPTH_STENCIL_DESC *pDesc,
      ID3D11DepthStencilState **ppDepthStencilState) override {
    return depthstencil_states_.CreateStateObject(
        pDesc, (IMTLD3D11DepthStencilState **)ppDepthStencilState);
  }

  HRESULT STDMETHODCALLTYPE
  CreateRasterizerState(const D3D11_RASTERIZER_DESC *pRasterizerDesc,
                        ID3D11RasterizerState **ppRasterizerState) override {
    InitReturnPtr(ppRasterizerState);
    if (!pRasterizerDesc)
      return E_INVALIDARG;
    ID3D11RasterizerState2 *pRasterizerState;
    D3D11_RASTERIZER_DESC2 desc;
    desc.FillMode = pRasterizerDesc->FillMode;
    desc.CullMode = pRasterizerDesc->CullMode;
    desc.FrontCounterClockwise = pRasterizerDesc->FrontCounterClockwise;
    desc.DepthBias = pRasterizerDesc->DepthBias;
    desc.DepthBiasClamp = pRasterizerDesc->DepthBiasClamp;
    desc.SlopeScaledDepthBias = pRasterizerDesc->SlopeScaledDepthBias;
    desc.DepthClipEnable = pRasterizerDesc->DepthClipEnable;
    desc.ScissorEnable = pRasterizerDesc->ScissorEnable;
    desc.MultisampleEnable = pRasterizerDesc->MultisampleEnable;
    desc.AntialiasedLineEnable = pRasterizerDesc->AntialiasedLineEnable;
    desc.ForcedSampleCount = 0;
    desc.ConservativeRaster = D3D11_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    auto hr = CreateRasterizerState2(&desc, ppRasterizerState ? &pRasterizerState : nullptr);
    if (ppRasterizerState)
      *ppRasterizerState = pRasterizerState;
    return hr;
  }

  HRESULT STDMETHODCALLTYPE
  CreateSamplerState(const D3D11_SAMPLER_DESC *pSamplerDesc,
                     ID3D11SamplerState **ppSamplerState) override {
    return sampler_states_.CreateStateObject(
        pSamplerDesc, (D3D11SamplerState **)ppSamplerState);
  }

  HRESULT STDMETHODCALLTYPE
  CreateQuery(const D3D11_QUERY_DESC *pQueryDesc, ID3D11Query **ppQuery) override {
    InitReturnPtr(ppQuery);
    if (!pQueryDesc)
      return E_INVALIDARG;
    D3D11_QUERY_DESC1 desc;
    desc.Query = pQueryDesc->Query;
    desc.MiscFlags = pQueryDesc->MiscFlags;
    desc.ContextType = D3D11_CONTEXT_TYPE_ALL;
    return CreateQuery1(&desc, reinterpret_cast<ID3D11Query1 **>(ppQuery));
  }

  HRESULT STDMETHODCALLTYPE
  CreatePredicate(const D3D11_QUERY_DESC *pPredicateDesc,
                  ID3D11Predicate **ppPredicate) override {
    InitReturnPtr(ppPredicate);
    if (!pPredicateDesc)
      return E_INVALIDARG;
    // ID3D11Device::CreatePredicate accepts only OCCLUSION_PREDICATE and SO_OVERFLOW_PREDICATE
    switch (pPredicateDesc->Query) {
    case D3D11_QUERY_OCCLUSION_PREDICATE:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE:
      break;
    default:
      return E_INVALIDARG;
    }
    return CreateQuery(pPredicateDesc,
                       reinterpret_cast<ID3D11Query **>(ppPredicate));
  }

  HRESULT STDMETHODCALLTYPE
  CreateCounter(const D3D11_COUNTER_DESC *pCounterDesc,
                ID3D11Counter **ppCounter) override {
    InitReturnPtr(ppCounter);
    // Direct3D 11's counters are all the device's own, of which it has none (ID3D11Device::CreateCounter:
    // E_INVALIDARG for an out-of-range counter)
    return E_INVALIDARG;
  }

  HRESULT STDMETHODCALLTYPE CreateDeferredContext(
      UINT ContextFlags,
      ID3D11DeviceContext **ppDeferredContext) override{
    ID3D11DeviceContext3 *ppDeferredContext3;
    HRESULT hr = CreateDeferredContext3(ContextFlags, &ppDeferredContext3);
    *ppDeferredContext = static_cast<ID3D11DeviceContext *>(ppDeferredContext3);
    return hr;
  }

  HRESULT STDMETHODCALLTYPE
  OpenSharedResource(HANDLE hResource, REFIID ReturnedInterface, void **ppResource) override {
    HRESULT hr = ImportSharedBuffer(this, hResource, ReturnedInterface, ppResource);
    if (hr != DXGI_ERROR_NOT_FOUND)
      return hr;
    return ImportSharedTexture(this, hResource, ReturnedInterface, ppResource);
  }

  HRESULT STDMETHODCALLTYPE
      CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport) override {

    if (pFormatSupport) {
      *pFormatSupport = 0;
    }

    uint32_t support1, support2;
    auto hr = MTLQueryDXGIFormatSupport(
        GetMTLDevice(), Format, [this](WMTPixelFormat f) { return GetMTLPixelFormatCapability(f); }, support1, support2
    );
    // format queries describe the requested feature level (D3D11.3 19.1.4), not everything Metal can do. the caps
    // below are Microsoft Learn's per-level format tables: no format at 9_1 or 9_3 allows a typed buffer or
    // comparison sampling, no gather4 at 10_0 or below and no gather4_c at 10_1 or below, and below 10_0 only
    // the listed formats allow vertex buffers, index buffers, blending and display scan-out. 9_2 has no published
    // table and takes 9_1's lists (support is monotone across the published tables, so they promise no more).
    if (feature_level_ < D3D_FEATURE_LEVEL_10_0) {
      support1 &= ~(D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON);
      if (Format == DXGI_FORMAT_R16G16B16A16_FLOAT || Format == DXGI_FORMAT_R10G10B10A2_UNORM ||
          Format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM)
        support1 &= ~D3D11_FORMAT_SUPPORT_DISPLAY;
      if (feature_level_ < D3D_FEATURE_LEVEL_9_3) {
        if (Format != DXGI_FORMAT_R16_UINT)
          support1 &= ~D3D11_FORMAT_SUPPORT_IA_INDEX_BUFFER;
        switch (Format) {
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
          break;
        default:
          support1 &= ~D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER;
        }
        switch (Format) {
        case DXGI_FORMAT_A8_UNORM:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8_UNORM:
          break;
        default:
          support1 &= ~D3D11_FORMAT_SUPPORT_BLENDABLE;
        }
      } else {
        if (Format != DXGI_FORMAT_R16_UINT && Format != DXGI_FORMAT_R32_UINT)
          support1 &= ~D3D11_FORMAT_SUPPORT_IA_INDEX_BUFFER;
        switch (Format) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
          break;
        default:
          support1 &= ~D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER;
        }
        switch (Format) {
        case DXGI_FORMAT_A8_UNORM:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8_UNORM:
          break;
        default:
          support1 &= ~D3D11_FORMAT_SUPPORT_BLENDABLE;
        }
      }
    } else if (feature_level_ == D3D_FEATURE_LEVEL_10_0) {
      if (Format == DXGI_FORMAT_R16G16B16A16_SNORM || Format == DXGI_FORMAT_R16G16_SNORM ||
          Format == DXGI_FORMAT_R16_SNORM || Format == DXGI_FORMAT_R8G8B8A8_SNORM ||
          Format == DXGI_FORMAT_R8G8_SNORM || Format == DXGI_FORMAT_R8_SNORM)
        support1 &= ~D3D11_FORMAT_SUPPORT_BLENDABLE;
    }
    if (feature_level_ < D3D_FEATURE_LEVEL_10_1) {
      support1 &= ~(D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON);
    } else if (feature_level_ == D3D_FEATURE_LEVEL_10_1) {
      support1 &= ~D3D11_FORMAT_SUPPORT_SHADER_GATHER_COMPARISON;
      switch (Format) {
      case DXGI_FORMAT_AYUV:
      case DXGI_FORMAT_NV11:
      case DXGI_FORMAT_NV12:
      case DXGI_FORMAT_P010:
      case DXGI_FORMAT_P016:
      case DXGI_FORMAT_R16_FLOAT:
      case DXGI_FORMAT_R16_SNORM:
      case DXGI_FORMAT_R16_UNORM:
      case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
      case DXGI_FORMAT_R32_FLOAT:
      case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
      case DXGI_FORMAT_R8_SNORM:
      case DXGI_FORMAT_R8_UNORM:
      case DXGI_FORMAT_Y210:
      case DXGI_FORMAT_Y216:
      case DXGI_FORMAT_Y410:
      case DXGI_FORMAT_Y416:
      case DXGI_FORMAT_YUY2:
        break;
      default:
        support1 &= ~D3D11_FORMAT_SUPPORT_SHADER_GATHER;
      }
    }
    if (pFormatSupport && SUCCEEDED(hr))
      *pFormatSupport = support1;
    return hr;
  }

  HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(
      DXGI_FORMAT Format, UINT SampleCount, UINT *pNumQualityLevels) override {
    return CheckMultisampleQualityLevels1(Format, SampleCount, 0,
                                          pNumQualityLevels);
  }

  void STDMETHODCALLTYPE
  CheckCounterInfo(D3D11_COUNTER_INFO *pCounterInfo) override {
    if (!pCounterInfo)
      return;
    // none (D3D11_COUNTER_INFO: "if the device doesn't support any device-dependent counters, this value is 0")
    pCounterInfo->LastDeviceDependentCounter = D3D11_COUNTER(0);
    pCounterInfo->NumSimultaneousCounters = 0;
    pCounterInfo->NumDetectableParallelUnits = 0;
  }

  HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC *pDesc,
                                         D3D11_COUNTER_TYPE *pType,
                                         UINT *pActiveCounters, LPSTR szName,
                                         UINT *pNameLength, LPSTR szUnits,
                                         UINT *pUnitsLength,
                                         LPSTR szDescription,
                                         UINT *pDescriptionLength) override {
    return E_INVALIDARG;
  }

  HRESULT STDMETHODCALLTYPE
  CheckFeatureSupport(D3D11_FEATURE Feature, void *pFeatureSupportData,
                      UINT FeatureSupportDataSize) override {
    switch (Feature) {
    // Format support queries are special in that they use in-out
    // structs
    case D3D11_FEATURE_FORMAT_SUPPORT: {
      auto info =
          static_cast<D3D11_FEATURE_DATA_FORMAT_SUPPORT *>(pFeatureSupportData);

      if (FeatureSupportDataSize != sizeof(*info))
        return E_INVALIDARG;

      return CheckFormatSupport(info->InFormat, &info->OutFormatSupport);
    }
    case D3D11_FEATURE_FORMAT_SUPPORT2: {
      auto info = static_cast<D3D11_FEATURE_DATA_FORMAT_SUPPORT2 *>(
          pFeatureSupportData);

      if (FeatureSupportDataSize != sizeof(*info))
        return E_INVALIDARG;
      uint32_t support1;
      auto hr = MTLQueryDXGIFormatSupport(
          GetMTLDevice(), info->InFormat, [this](WMTPixelFormat f) { return GetMTLPixelFormatCapability(f); }, support1,
          *reinterpret_cast<uint32_t *>(&info->OutFormatSupport2)
      );
      if (SUCCEEDED(hr) && info->InFormat == DXGI_FORMAT_NV12)
        info->OutFormatSupport2 |= D3D11_FORMAT_SUPPORT2_SHAREABLE;
      return hr;
    }
    default:
      // For everything else, we can use the device feature struct
      // that we already initialized during device creation.
      return features_.GetFeatureData(Feature, FeatureSupportDataSize,
                                       pFeatureSupportData);
    }
  }

  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize,
                                           void *pData) override {
    return container_->GetPrivateData(guid, pDataSize, pData);
  }

  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize,
                                           const void *pData) override {
    return container_->SetPrivateData(guid, DataSize, pData);
  }

  HRESULT STDMETHODCALLTYPE
  SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override {
    return container_->SetPrivateDataInterface(guid, pData);
  }

  D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override {
    return feature_level_;
  }

  UINT STDMETHODCALLTYPE GetCreationFlags() override { return feature_flags_ & 0x7fffffff; }

  HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override {
    // unless we are deal with eGPU, this method should awalys return S_OK?
    return S_OK;
  }

  void STDMETHODCALLTYPE
  GetImmediateContext(ID3D11DeviceContext **ppImmediateContext) override {
    context_->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
  }

  // which errors would be thrown as exceptions: none is raised here, so the flags are only kept
  // (D3D11_RAISE_FLAG has one)
  HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT RaiseFlags) override {
    if (RaiseFlags & ~D3D11_RAISE_FLAG_DRIVER_INTERNAL_ERROR)
      return E_INVALIDARG;
    exception_mode_ = RaiseFlags;
    return S_OK;
  }

  UINT STDMETHODCALLTYPE GetExceptionMode() override {
    return exception_mode_;
  }

  void STDMETHODCALLTYPE
  GetImmediateContext1(ID3D11DeviceContext1 **ppImmediateContext) override {
    context_->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
  }

  HRESULT STDMETHODCALLTYPE CreateDeferredContext1(
      UINT ContextFlags,
      ID3D11DeviceContext1 **ppDeferredContext) override{
    ID3D11DeviceContext3 *ppDeferredContext3;
    HRESULT hr = CreateDeferredContext3(ContextFlags, &ppDeferredContext3);
    *ppDeferredContext = static_cast<ID3D11DeviceContext1 *>(ppDeferredContext3);
    return hr;
  }

  HRESULT STDMETHODCALLTYPE
      CreateBlendState1(const D3D11_BLEND_DESC1 *pBlendStateDesc,
                        ID3D11BlendState1 **ppBlendState) override {
    return pipeline_cache_->AddBlendState(pBlendStateDesc,
                                          (IMTLD3D11BlendState **)ppBlendState);
  }

  HRESULT STDMETHODCALLTYPE
  CreateRasterizerState1(const D3D11_RASTERIZER_DESC1 *pRasterizerDesc,
                         ID3D11RasterizerState1 **ppRasterizerState) override {
    InitReturnPtr(ppRasterizerState);
    if (!pRasterizerDesc)
      return E_INVALIDARG;
    ID3D11RasterizerState2 *pRasterizerState;
    D3D11_RASTERIZER_DESC2 desc;
    desc.FillMode = pRasterizerDesc->FillMode;
    desc.CullMode = pRasterizerDesc->CullMode;
    desc.FrontCounterClockwise = pRasterizerDesc->FrontCounterClockwise;
    desc.DepthBias = pRasterizerDesc->DepthBias;
    desc.DepthBiasClamp = pRasterizerDesc->DepthBiasClamp;
    desc.SlopeScaledDepthBias = pRasterizerDesc->SlopeScaledDepthBias;
    desc.DepthClipEnable = pRasterizerDesc->DepthClipEnable;
    desc.ScissorEnable = pRasterizerDesc->ScissorEnable;
    desc.MultisampleEnable = pRasterizerDesc->MultisampleEnable;
    desc.AntialiasedLineEnable = pRasterizerDesc->AntialiasedLineEnable;
    desc.ForcedSampleCount = pRasterizerDesc->ForcedSampleCount;
    desc.ConservativeRaster = D3D11_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    auto hr = CreateRasterizerState2(&desc, ppRasterizerState ? &pRasterizerState : nullptr);
    if (ppRasterizerState)
      *ppRasterizerState = pRasterizerState;
    return hr;
  }

  HRESULT STDMETHODCALLTYPE CreateDeviceContextState(
      UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
      UINT SDKVersion, REFIID EmulatedInterface,
      D3D_FEATURE_LEVEL *pChosenFeatureLevel,
      ID3DDeviceContextState **ppContextState) override {
    InitReturnPtr(ppContextState);
    if (pChosenFeatureLevel)
      *pChosenFeatureLevel = D3D_FEATURE_LEVEL(0);

    if (!pFeatureLevels || !FeatureLevels || SDKVersion != D3D11_SDK_VERSION ||
        (Flags & ~D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED) ||
        ((feature_flags_ & D3D11_CREATE_DEVICE_SINGLETHREADED) &&
         !(Flags & D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED)) ||
        (EmulatedInterface != __uuidof(ID3D10Device) && EmulatedInterface != __uuidof(ID3D10Device1) &&
         EmulatedInterface != __uuidof(ID3D11Device) && EmulatedInterface != __uuidof(ID3D11Device1)))
      return E_INVALIDARG;

    auto maximum = GetMaxFeatureLevel(GetMTLDevice());
    D3D_FEATURE_LEVEL chosen{};
    for (UINT i = 0; i < FeatureLevels; ++i) {
      switch (pFeatureLevels[i]) {
      case D3D_FEATURE_LEVEL_9_1:
      case D3D_FEATURE_LEVEL_9_2:
      case D3D_FEATURE_LEVEL_9_3:
      case D3D_FEATURE_LEVEL_10_0:
      case D3D_FEATURE_LEVEL_10_1:
      case D3D_FEATURE_LEVEL_11_0:
      case D3D_FEATURE_LEVEL_11_1:
        break;
      default:
        return E_INVALIDARG;
      }
      if (!chosen && pFeatureLevels[i] <= maximum)
        chosen = pFeatureLevels[i];
    }
    if (!chosen)
      return E_INVALIDARG;

    if (ppContextState) {
      bool emulates_d3d10 = EmulatedInterface == __uuidof(ID3D10Device) || EmulatedInterface == __uuidof(ID3D10Device1);
      try {
        *ppContextState = ref(new MTLD3D11DeviceContextState(this, emulates_d3d10));
      } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
      }
      d3d10_interfaces_ = true;
    }
    if (pChosenFeatureLevel)
      *pChosenFeatureLevel = chosen;
    return ppContextState ? S_OK : S_FALSE;
  }

  HRESULT STDMETHODCALLTYPE
  OpenSharedResource1(HANDLE hResource, REFIID ReturnedInterface, void **ppResource) override {
    return ImportSharedTextureFromNtHandle(this, hResource, ReturnedInterface, ppResource);
  }

  HRESULT STDMETHODCALLTYPE
  OpenSharedResourceByName(LPCWSTR lpName, DWORD dwDesiredAccess, REFIID ReturnedInterface, void **ppResource)
      override {
    return ImportSharedTextureByName(this, lpName, dwDesiredAccess, ReturnedInterface, ppResource);
  }

  void STDMETHODCALLTYPE
  GetImmediateContext2(ID3D11DeviceContext2 **ppImmediateContext) override {
    context_->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
  }

  HRESULT STDMETHODCALLTYPE
  CreateDeferredContext2(UINT ContextFlags, ID3D11DeviceContext2 **ppDeferredContext) override {
    ID3D11DeviceContext3 *ppDeferredContext3;
    HRESULT hr = CreateDeferredContext3(ContextFlags, &ppDeferredContext3);
    *ppDeferredContext = static_cast<ID3D11DeviceContext2 *>(ppDeferredContext3);
    return hr;
  }

  void STDMETHODCALLTYPE GetResourceTiling(
      ID3D11Resource *resource, UINT *tile_count,
      D3D11_PACKED_MIP_DESC *mip_desc, D3D11_TILE_SHAPE *tile_shape,
      UINT *subresource_tiling_count, UINT first_subresource_tiling,
      D3D11_SUBRESOURCE_TILING *subresource_tiling) override{
    // no tiled resource can be created (TiledResourcesTier), so none is asked about
    if (tile_count)
      *tile_count = 0;
    if (subresource_tiling_count)
      *subresource_tiling_count = 0;
  }

  HRESULT STDMETHODCALLTYPE
  CheckMultisampleQualityLevels1(DXGI_FORMAT Format, UINT SampleCount, UINT Flags, UINT *pNumQualityLevels) override {
    if (!pNumQualityLevels)
      return E_INVALIDARG;
    MTL_DXGI_FORMAT_DESC desc;
    auto hr = MTLQueryDXGIFormat(GetMTLDevice(), Format, desc);
    if (!desc.PlanarCount)
      return E_INVALIDARG;
    *pNumQualityLevels = 0;
    if (!SampleCount || SampleCount > D3D11_MAX_MULTISAMPLE_SAMPLE_COUNT)
      return E_FAIL;
    // a positive answer says the format and count can be created (ID3D11Device::CheckMultisampleQualityLevels),
    // which is what CheckFormatSupport says of the format and Metal of the count; Metal has one quality. no tiled
    // resource is multisampled
    UINT support = 0;
    bool multisample = SUCCEEDED(CheckFormatSupport(Format, &support)) &&
                       (support & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET);
    if (SUCCEEDED(hr) && !Flags && (SampleCount == 1 || multisample) &&
        HasSampleCount(GetMTLDevice(), desc, SampleCount, GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0))
      *pNumQualityLevels = 1;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture2D1(const D3D11_TEXTURE2D_DESC1 *pDesc,
                   const D3D11_SUBRESOURCE_DATA *pInitialData,
                   ID3D11Texture2D1 **ppTexture2D) override {
    InitReturnPtr(ppTexture2D);

    if (!pDesc)
      return E_INVALIDARG;

    if ((pDesc->MiscFlags & D3D11_RESOURCE_MISC_TILED))
      return E_INVALIDARG; // not supported yet

    if ((pDesc->SampleDesc.Count > 1 && pInitialData) || FAILED(ValidateTexture(pDesc, pInitialData)))
      return E_INVALIDARG;
    if (!ppTexture2D)
      return S_FALSE;

    try {
      switch (pDesc->Usage) {
      case D3D11_USAGE_DEFAULT:
      case D3D11_USAGE_IMMUTABLE:
        return CreateDeviceTexture2D(this, pDesc, pInitialData, ppTexture2D);
      case D3D11_USAGE_DYNAMIC: {
        HRESULT hr = CreateDynamicLinearTexture2D(this, pDesc, pInitialData, ppTexture2D);
        if (SUCCEEDED(hr))
          return hr;
        return CreateDynamicTexture2D(this, pDesc, pInitialData, ppTexture2D);
      }
      case D3D11_USAGE_STAGING:
        return CreateStagingTexture2D(this, pDesc, pInitialData, ppTexture2D);
      }
      return S_OK;
    } catch (const MTLD3DError &err) {
      ERR(err.message());
      return E_FAIL;
    }
  }

  HRESULT STDMETHODCALLTYPE
  CreateTexture3D1(const D3D11_TEXTURE3D_DESC1 *pDesc,
                   const D3D11_SUBRESOURCE_DATA *pInitialData,
                   ID3D11Texture3D1 **ppTexture3D) override {
    InitReturnPtr(ppTexture3D);

    if (!pDesc)
      return E_INVALIDARG;

    if ((pDesc->MiscFlags & D3D11_RESOURCE_MISC_TILED))
      return E_INVALIDARG; // not supported yet

    if (FAILED(ValidateTexture(pDesc, pInitialData)))
      return E_INVALIDARG;
    if (!ppTexture3D)
      return S_FALSE;

    try {
      switch (pDesc->Usage) {
      case D3D11_USAGE_DEFAULT:
      case D3D11_USAGE_IMMUTABLE:
        return CreateDeviceTexture3D(this, pDesc, pInitialData, ppTexture3D);
      case D3D11_USAGE_DYNAMIC:
        return CreateDynamicTexture3D(this, pDesc, pInitialData, ppTexture3D);
      case D3D11_USAGE_STAGING:
        return CreateStagingTexture3D(this, pDesc, pInitialData, ppTexture3D);
      }
      return S_OK;
    } catch (const MTLD3DError &err) {
      ERR(err.message());
      return E_FAIL;
    }
  }

  HRESULT STDMETHODCALLTYPE
  CreateRasterizerState2(const D3D11_RASTERIZER_DESC2 *pRasterizerDesc,
                         ID3D11RasterizerState2 **ppRasterizerState) override {
    return rasterizer_states_.CreateStateObject(
        pRasterizerDesc, (IMTLD3D11RasterizerState **)ppRasterizerState);
  }

  HRESULT STDMETHODCALLTYPE CreateShaderResourceView1(
      ID3D11Resource *pResource, const D3D11_SHADER_RESOURCE_VIEW_DESC1 *pDesc,
      ID3D11ShaderResourceView1 **ppSRView) override {
    InitReturnPtr(ppSRView);

    if (!pResource)
      return E_INVALIDARG;

    auto texture = GetTexture(pResource);
    if (texture && texture->chroma && pDesc) {
      UINT plane = pDesc->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D ? pDesc->Texture2D.PlaneSlice
                   : pDesc->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? pDesc->Texture2DArray.PlaneSlice
                                                                             : ~0u;
      if (plane != UINT(pDesc->Format == DXGI_FORMAT_R8G8_UNORM || pDesc->Format == DXGI_FORMAT_R8G8_UINT))
        return E_INVALIDARG;
    }

    return static_cast<D3D11ResourceCommon *>(pResource)->CreateShaderResourceView(pDesc, ppSRView);
  }

  HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView1(
      ID3D11Resource *pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *pDesc,
      ID3D11UnorderedAccessView1 **ppUAView) override {
    InitReturnPtr(ppUAView);

    if (!pResource)
      return E_INVALIDARG;
    HRESULT hr = CreateUnorderedAccessViewOf(pResource, pDesc, ppUAView);
    if (FAILED(hr))
      WarnRefusedUnorderedAccessView(pResource, pDesc, hr);
    return hr;
  }

  HRESULT
  CreateUnorderedAccessViewOf(
      ID3D11Resource *pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *pDesc,
      ID3D11UnorderedAccessView1 **ppUAView) {
    if (!(GetResourceCommon(pResource)->bindFlags() & D3D11_BIND_UNORDERED_ACCESS) ||
        (GetResourceCommon(pResource)->dxgi_usage_ & DXGI_USAGE_READ_ONLY))
      return E_INVALIDARG;

    auto texture = GetTexture(pResource);
    if (texture && texture->chroma && pDesc) {
      UINT plane = pDesc->ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D ? pDesc->Texture2D.PlaneSlice
                   : pDesc->ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2DARRAY ? pDesc->Texture2DArray.PlaneSlice
                                                                             : ~0u;
      if (plane != UINT(pDesc->Format == DXGI_FORMAT_R8G8_UNORM || pDesc->Format == DXGI_FORMAT_R8G8_UINT))
        return E_INVALIDARG;
    }

    return static_cast<D3D11ResourceCommon *>(pResource)->CreateUnorderedAccessView(pDesc, ppUAView);
  }

  // a refused view says what was asked for, as a game may stop over it without saying why
  void
  WarnRefusedUnorderedAccessView(
      ID3D11Resource *pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *pDesc, HRESULT hr) {
    D3D11_RESOURCE_DIMENSION dimension;
    pResource->GetType(&dimension);
    UINT format = 0, width = 0, height = 0, depthOrArray = 0, mips = 0, bind = 0, misc = 0, usage = 0, stride = 0;
    if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
      D3D11_BUFFER_DESC desc;
      static_cast<ID3D11Buffer *>(pResource)->GetDesc(&desc);
      width = desc.ByteWidth, bind = desc.BindFlags, misc = desc.MiscFlags, usage = desc.Usage,
      stride = desc.StructureByteStride;
    } else if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
      D3D11_TEXTURE1D_DESC desc;
      static_cast<ID3D11Texture1D *>(pResource)->GetDesc(&desc);
      format = desc.Format, width = desc.Width, depthOrArray = desc.ArraySize, mips = desc.MipLevels,
      bind = desc.BindFlags, misc = desc.MiscFlags, usage = desc.Usage;
    } else if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
      D3D11_TEXTURE2D_DESC desc;
      static_cast<ID3D11Texture2D *>(pResource)->GetDesc(&desc);
      format = desc.Format, width = desc.Width, height = desc.Height, depthOrArray = desc.ArraySize,
      mips = desc.MipLevels, bind = desc.BindFlags, misc = desc.MiscFlags, usage = desc.Usage;
    } else if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
      D3D11_TEXTURE3D_DESC desc;
      static_cast<ID3D11Texture3D *>(pResource)->GetDesc(&desc);
      format = desc.Format, width = desc.Width, height = desc.Height, depthOrArray = desc.Depth,
      mips = desc.MipLevels, bind = desc.BindFlags, misc = desc.MiscFlags, usage = desc.Usage;
    }
    const UINT *view = pDesc ? reinterpret_cast<const UINT *>(&pDesc->Buffer) : nullptr;
    WARN(
        "CreateUnorderedAccessView: refused (", std::hex, hr, std::dec, ") a view of a resource of dimension ",
        dimension, ", format ", format, ", ", width, "x", height, "x", depthOrArray, ", ", mips, " mips, bind ",
        std::hex, bind, ", misc ", misc, std::dec, ", usage ", usage, ", stride ", stride, "; view ",
        pDesc ? "format " : "(none)", pDesc ? pDesc->Format : 0, pDesc ? ", dimension " : "",
        pDesc ? pDesc->ViewDimension : 0, pDesc ? ", " : "", view ? view[0] : 0, " ", view ? view[1] : 0, " ",
        view ? view[2] : 0, " ", view ? view[3] : 0
    );
  }

  HRESULT STDMETHODCALLTYPE CreateRenderTargetView1(
      ID3D11Resource *pResource, const D3D11_RENDER_TARGET_VIEW_DESC1 *pDesc,
      ID3D11RenderTargetView1 **ppRTView) override {
    InitReturnPtr(ppRTView);

    if (!pResource || !(GetResourceCommon(pResource)->bindFlags() & D3D11_BIND_RENDER_TARGET) ||
        (GetResourceCommon(pResource)->dxgi_usage_ & DXGI_USAGE_READ_ONLY))
      return E_INVALIDARG;

    auto texture = GetTexture(pResource);
    if (texture && texture->chroma && pDesc) {
      UINT plane = pDesc->ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? pDesc->Texture2D.PlaneSlice
                   : pDesc->ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? pDesc->Texture2DArray.PlaneSlice
                                                                             : ~0u;
      if (plane != UINT(pDesc->Format == DXGI_FORMAT_R8G8_UNORM || pDesc->Format == DXGI_FORMAT_R8G8_UINT))
        return E_INVALIDARG;
    }

    return static_cast<D3D11ResourceCommon *>(pResource)->CreateRenderTargetView(pDesc, ppRTView);
  }

  HRESULT STDMETHODCALLTYPE
  CreateQuery1(const D3D11_QUERY_DESC1 *pQueryDesc, ID3D11Query1 **ppQuery) override {
    InitReturnPtr(ppQuery);

    if (!pQueryDesc || UINT(pQueryDesc->Query) > D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3)
      return E_INVALIDARG;

    if (!ppQuery)
      return S_FALSE;

    switch (pQueryDesc->Query) {
    case D3D11_QUERY_EVENT:
      *ppQuery = ref(new MTLD3D11EventQueryImpl<BOOL>(this, pQueryDesc));
      return S_OK;
    case D3D11_QUERY_OCCLUSION:
    case D3D11_QUERY_OCCLUSION_PREDICATE:
    case D3D11_QUERY_PIPELINE_STATISTICS:
      return CreateOcclusionQuery(this, pQueryDesc, ppQuery);
    case D3D11_QUERY_TIMESTAMP:
      return CreateTimestampQuery(this, pQueryDesc, ppQuery);
    case D3D11_QUERY_TIMESTAMP_DISJOINT: {
      *ppQuery = ref(new MTLD3D11EventQueryImpl<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT>(this, pQueryDesc));
      return S_OK;
    }
    case D3D11_QUERY_SO_STATISTICS:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE:
    case D3D11_QUERY_SO_STATISTICS_STREAM0:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0:
    case D3D11_QUERY_SO_STATISTICS_STREAM1:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM1:
    case D3D11_QUERY_SO_STATISTICS_STREAM2:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM2:
    case D3D11_QUERY_SO_STATISTICS_STREAM3:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3:
      return CreateStreamOutputQuery(this, pQueryDesc, ppQuery);
    default:
      ERR("CreateQuery1: query type not implemented: ", pQueryDesc->Query);
      return E_NOTIMPL;
    }
  }

  void STDMETHODCALLTYPE
  GetImmediateContext3(ID3D11DeviceContext3 **ppImmediateContext) override{
    context_->QueryInterface(IID_PPV_ARGS(ppImmediateContext));
  }

  HRESULT STDMETHODCALLTYPE CreateDeferredContext3(
    UINT ContextFlags, ID3D11DeviceContext3 **ppDeferredContext) override {
    InitReturnPtr(ppDeferredContext);
    if (feature_flags_ & D3D11_CREATE_DEVICE_SINGLETHREADED)
      return DXGI_ERROR_INVALID_CALL;
    if (ContextFlags)
      return E_INVALIDARG;
    *ppDeferredContext = std::move(mullion::CreateDeferredContext(this, ContextFlags));
    return S_OK;
  }

  void STDMETHODCALLTYPE
  WriteToSubresource(
      ID3D11Resource *pDstResource, UINT DstSubresource, const D3D11_BOX *pDstBox, const void *pSrcData,
      UINT SrcRowPitch, UINT SrcDepthPitch
  ) override {
    if (pDstResource && GetResourceCommon(pDstResource)->wrapped_resource &&
        GetResourceCommon(pDstResource)->CanMap(DstSubresource, D3D11_MAP_WRITE, 0, D3D11_DEVICE_CONTEXT_IMMEDIATE)) {
      if (FAILED(GetResourceCommon(pDstResource)->wrapped_resource->WriteToSubresource(
              DstSubresource, reinterpret_cast<const D3D12_BOX *>(pDstBox), pSrcData, SrcRowPitch, SrcDepthPitch)))
        ERR("WriteToSubresource: invalid wrapped resource write");
      return;
    }
    ERR("WriteToSubresource: the device does not map default textures");
  }

  void STDMETHODCALLTYPE
  ReadFromSubresource(
      void *pDstData, UINT DstRowPitch, UINT DstDepthPitch, ID3D11Resource *SrcResource, UINT SrcSubresource,
      const D3D11_BOX *pSrcBox
  ) override {
    if (SrcResource && GetResourceCommon(SrcResource)->wrapped_resource &&
        GetResourceCommon(SrcResource)->CanMap(SrcSubresource, D3D11_MAP_READ, 0, D3D11_DEVICE_CONTEXT_IMMEDIATE)) {
      if (FAILED(GetResourceCommon(SrcResource)->wrapped_resource->ReadFromSubresource(
              pDstData, DstRowPitch, DstDepthPitch, SrcSubresource, reinterpret_cast<const D3D12_BOX *>(pSrcBox))))
        ERR("ReadFromSubresource: invalid wrapped resource read");
      return;
    }
    ERR("ReadFromSubresource: the device does not map default textures");
  }

  WMT::Device STDMETHODCALLTYPE GetMTLDevice() override {
    return container_->GetMTLDevice();
  }

  HRESULT
  CreateGraphicsPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc,
                         MTLCompiledGraphicsPipeline **ppPipeline) override {
    pipeline_cache_->GetGraphicsPipeline(pDesc, ppPipeline);
    return S_OK;
  };

  HRESULT
  CreateComputePipeline(MTL_COMPUTE_PIPELINE_DESC *pDesc,
                        MTLCompiledComputePipeline **ppPipeline) override {
    pipeline_cache_->GetComputePipeline(pDesc, ppPipeline);
    return S_OK;
  };

  virtual HRESULT
  CreateGeometryPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc,
                         MTLCompiledGeometryPipeline **ppPipeline) override {
    pipeline_cache_->GetGeometryPipeline(pDesc, ppPipeline);
    return S_OK;
  };

  HRESULT
  CreateTessellationMeshPipeline(MTL_GRAPHICS_PIPELINE_DESC *pDesc,
                         MTLCompiledTessellationMeshPipeline **ppPipeline) override {
    pipeline_cache_->GetTessellationPipeline(pDesc, ppPipeline);
    return S_OK;
  };

  Device &GetMullionDevice() override { return device_; };

  void CreateCommandList(ID3D11CommandList** pCommandList) final {
    commandlist_pool_->CreateCommandList(pCommandList);
  };

  virtual void STDMETHODCALLTYPE SetShaderExtensionSlot(UINT Slot) final {
    // TODO
  };

  virtual FormatCapability
  GetMTLPixelFormatCapability(WMTPixelFormat Format) final {
    auto original = WMTPixelFormat(ORIGINAL_FORMAT(Format));
    if (!format_inspector_.textureCapabilities.contains(original))
      return FormatCapability(0);
    auto capability = format_inspector_.textureCapabilities.at(original);
    // blending takes the stored channels as they are: rotated ones would blend red with alpha's factors
    if (RenderTargetChannels(Format) != RenderTargetChannels(original))
      capability = capability & ~FormatCapability::Blend;
    return capability;
  };

  virtual IMTLD3D11DeviceContext *GetImmediateContextPrivate() final {
    return context_.get();
  };

  virtual unsigned int GetDirectXVersion() final {
    return feature_flags_ & 0x80000000 ? 10 : 11;
  };

  virtual HRESULT STDMETHODCALLTYPE RegisterDeviceRemovedEvent(HANDLE Event,
                                                               DWORD *pCookie) final {
    // no device to remove
    return S_OK;
  };

  virtual void STDMETHODCALLTYPE UnregisterDeviceRemoved(DWORD Cookie) final {
    // just do nothing
  };

  virtual HRESULT STDMETHODCALLTYPE OpenSharedFence(HANDLE Handle, REFIID riid,
                                                    void **ppFence) final {
    return mullion::OpenSharedFence(this, Handle, riid, ppFence);
  };

  virtual HRESULT STDMETHODCALLTYPE CreateFence(UINT64 InitialValue,
                                                D3D11_FENCE_FLAG Flags,
                                                REFIID riid, void **ppFence) final {
    return mullion::CreateFence(this, InitialValue, Flags, riid, ppFence);
  };

  HRESULT STDMETHODCALLTYPE
  CreateSwapChain(
      IDXGIFactory1 *pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGISwapChain1 **ppSwapChain
  ) override {
    return mullion::CreateSwapChain(pFactory, this, hWnd, pDesc, pFullscreenDesc, ppSwapChain);
  }

private:
  // usage, CPU access and bind flags, as Windows takes them (Wine's d3d11 test_resource_access): a default resource
  // has no CPU access except a buffer at feature level 11_0 and above, which binds as a shader resource or unordered
  // access only (MapOnDefaultBuffers), an immutable one has initial data and binds as an input only, a dynamic one
  // as well and the CPU writes it, and a staging one only copies
  bool
  ValidUsage(D3D11_USAGE usage, UINT bind, UINT cpu, bool initial, bool is_buffer = false) const {
    switch (usage) {
    case D3D11_USAGE_DEFAULT:
      return !cpu || (is_buffer && feature_level_ >= D3D_FEATURE_LEVEL_11_0 &&
                      !(cpu & ~(D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE)) && bind &&
                      !(bind & ~(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)));
    case D3D11_USAGE_IMMUTABLE:
      return initial && !cpu && bind && !(bind & kD3D11OutputBindFlags);
    case D3D11_USAGE_DYNAMIC:
      return cpu == D3D11_CPU_ACCESS_WRITE && bind && !(bind & kD3D11OutputBindFlags);
    case D3D11_USAGE_STAGING:
      return cpu && !(cpu & ~(D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE)) && !bind;
    }
    return false;
  }

  template <typename Desc>
  HRESULT
  ValidateTexture(const Desc *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData) {
    if (!ValidUsage(pDesc->Usage, pDesc->BindFlags, pDesc->CPUAccessFlags, pInitialData))
      return E_INVALIDARG;
    if ((pDesc->MiscFlags & D3D11_RESOURCE_MISC_GENERATE_MIPS) &&
        (pDesc->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)) !=
            (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE))
      return E_INVALIDARG;
    if ((pDesc->MiscFlags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE) &&
        (!std::is_same_v<Desc, D3D11_TEXTURE2D_DESC1> || pDesc->Usage != D3D11_USAGE_DEFAULT ||
         !(pDesc->BindFlags & D3D11_BIND_RENDER_TARGET) ||
         (pDesc->Format != DXGI_FORMAT_B8G8R8A8_UNORM && pDesc->Format != DXGI_FORMAT_B8G8R8A8_TYPELESS &&
          pDesc->Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)))
      return E_INVALIDARG;
    Desc desc;
    WMTTextureInfo info{};
    if (FAILED(CreateMTLTextureDescriptor(this, pDesc, &desc, &info)))
      return E_INVALIDARG;
    if (pInitialData) {
      for (auto sub : EnumerateSubresources(desc)) {
        if (!pInitialData[sub.SubresourceId].pSysMem)
          return E_INVALIDARG;
      }
    }
    return S_OK;
  }

  MTLDXGIObject<IMTLDXGIDevice> *container_;
  D3D_FEATURE_LEVEL feature_level_;
  UINT feature_flags_;
  UINT exception_mode_ = 0;
  MTLD3D11Inspection features_;
  FormatCapabilityInspector format_inspector_;

  bool is_traced_;

  StateObjectCache<D3D11_SAMPLER_DESC, D3D11SamplerState> sampler_states_;
  StateObjectCache<D3D11_RASTERIZER_DESC2, IMTLD3D11RasterizerState> rasterizer_states_;
  IMTLD3D11RasterizerState *default_rasterizer_state_;
  StateObjectCache<D3D11_DEPTH_STENCIL_DESC, IMTLD3D11DepthStencilState> depthstencil_states_;

  std::unique_ptr<MTLD3D11CommandListPoolBase> commandlist_pool_;
  std::unique_ptr<MTLD3D11PipelineCacheBase> pipeline_cache_;

  Device& device_;
  /** ensure destructor called first */
  std::unique_ptr<MTLD3D11DeviceContextBase> context_;
  std::unique_ptr<MTLD3D10Device> d3d10_;
  std::atomic<bool> d3d10_interfaces_ = GetDirectXVersion() == 10;
  D3D11Multithread d3dmt_;
  std::unique_ptr<D3D11InfoQueue> info_queue_;
};

/**
 * \brief D3D11 device container
 *
 * Stores all the objects that contribute to the D3D11
 * device implementation, including the DXGI device.
 */
class MTLD3D11DXGIDevice final : public MTLDXGIObject<IMTLDXGIDevice> {
public:
  friend class MTLDXGIMetalLayerFactory;

  MTLD3D11DXGIDevice(std::unique_ptr<Device> &&device, IMTLDXGIAdapter *adapter,
                     D3D_FEATURE_LEVEL feature_level, UINT feature_flags)
      : adapter_(adapter), device(std::move(device)),
        cmd_queue_(this->device->queue()),
        d3d11_device_(this, adapter, feature_level, feature_flags,
                      *this->device.get()) {}

  ~MTLD3D11DXGIDevice() {
    // submitted work can still be consumed through the D3D12 device
    if (on12_)
      cmd_queue_.Drain();
    // queued command lists must release their private references before their pool is destroyed
    cmd_queue_.Shutdown();
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
        riid == __uuidof(IDXGIDevice) || riid == __uuidof(IDXGIDevice1) ||
        riid == __uuidof(IDXGIDevice2) || riid == __uuidof(IDXGIDevice3) ||
        riid == __uuidof(IMTLDXGIDevice)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D11Device) || riid == __uuidof(ID3D11Device1) ||
        riid == __uuidof(ID3D11Device2) || riid == __uuidof(ID3D11Device3) ||
        riid == __uuidof(ID3D11Device4) || riid == __uuidof(ID3D11Device5)) {
      *ppvObject = ref_and_cast<ID3D11Device>(&d3d11_device_);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1)) {
      if (!d3d11_device_.d3d10_interfaces_)
        return E_NOINTERFACE;
      *ppvObject = ref_and_cast<ID3D10Device>(d3d11_device_.d3d10_.get());
      return S_OK;
    }

    if (riid == __uuidof(ID3D11On12Device) || riid == __uuidof(ID3D11On12Device1) ||
        riid == __uuidof(ID3D11On12Device2)) {
      if (!on12_)
        return E_NOINTERFACE;
      *ppvObject = ref(on12_.get());
      return S_OK;
    }

    if (riid == __uuidof(IMTLSwapChainFactory)) {
      *ppvObject = ref_and_cast<IMTLSwapChainFactory>(&d3d11_device_);
      return S_OK;
    }

    if (riid == __uuidof(IMTLD3D11DeviceExt)) {
      *ppvObject = ref_and_cast<IMTLD3D11DeviceExt>(&d3d11_device_);
      return S_OK;
    }

    if (riid == __uuidof(ID3D11Multithread)) {
      *ppvObject = ref_and_cast<ID3D11Multithread>(&d3d11_device_.d3dmt_);
      return S_OK;
    }

    if (riid == __uuidof(ID3D11InfoQueue) && d3d11_device_.info_queue_) {
      *ppvObject = ref(d3d11_device_.info_queue_.get());
      return S_OK;
    }

    if (riid == __uuidof(ID3D11Debug) || riid == __uuidof(ID3D11InfoQueue) || riid == __uuidof(IMTLD3D11ContextExt))
      return E_NOINTERFACE;

    if (riid == kRenderdocUUID || riid == kPixUUID || riid == kGpaUUID)
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(IMTLDXGIDevice), riid)) {
      WARN("D3D11Device: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override {
    return adapter_->QueryInterface(riid, ppParent);
  }

  HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter **pAdapter) override {
    if (pAdapter == nullptr)
      return DXGI_ERROR_INVALID_CALL;

    *pAdapter = adapter_.ref();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  CreateSurface(const DXGI_SURFACE_DESC *desc, UINT surface_count,
                DXGI_USAGE usage, const DXGI_SHARED_RESOURCE *shared_resource,
                IDXGISurface **surface) override{
    if (!surface || (!desc && !shared_resource))
      return E_INVALIDARG;
    // each surface is a 2D texture of its own, bound as the usage says (IDXGIDevice::CreateSurface: "the runtime
    // automatically creates an IDXGISurface interface when it creates a Direct3D resource object that represents a
    // surface"), or the shared one opened
    for (UINT i = 0; i < surface_count; i++) {
      HRESULT hr;
      if (shared_resource) {
        hr = d3d11_device_.OpenSharedResource(shared_resource->Handle, IID_PPV_ARGS(&surface[i]));
      } else {
        D3D11_TEXTURE2D_DESC texture_desc{desc->Width, desc->Height, 1, 1, desc->Format, desc->SampleDesc};
        texture_desc.BindFlags = (usage & DXGI_USAGE_RENDER_TARGET_OUTPUT ? D3D11_BIND_RENDER_TARGET : 0) |
                                 (usage & DXGI_USAGE_SHADER_INPUT ? D3D11_BIND_SHADER_RESOURCE : 0) |
                                 (usage & DXGI_USAGE_UNORDERED_ACCESS ? D3D11_BIND_UNORDERED_ACCESS : 0);
        Com<ID3D11Texture2D> texture;
        hr = d3d11_device_.CreateTexture2D(&texture_desc, nullptr, &texture);
        if (SUCCEEDED(hr))
          hr = texture->QueryInterface(IID_PPV_ARGS(&surface[i]));
      }
      if (FAILED(hr)) {
        while (i--)
          surface[i]->Release();
        return hr;
      }
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  QueryResourceResidency(IUnknown *const *ppResources, DXGI_RESIDENCY *pResidency, UINT ResourceCount) override {
    if (!ppResources || !pResidency)
      return E_INVALIDARG;

    // Basically in Mullion D3D11 implementation, all resources are assumed to be resident.
    for (uint32_t i = 0; i < ResourceCount; i++)
      pResidency[i] = DXGI_RESIDENCY_FULLY_RESIDENT;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT Priority) override {
    if (Priority < -7 || Priority > 7)
      return E_INVALIDARG;

    WARN("SetGPUThreadPriority: Ignoring");
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT *pPriority) override {
    *pPriority = 0;
    return S_OK;
  }

  // IDXGIDevice1::SetMaximumFrameLatency: "can range from 1 to 16. A value of 0 will reset latency to the default"
  HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override {
    if (MaxLatency > 16)
      return DXGI_ERROR_INVALID_CALL;
    cmd_queue_.SetMaxLatency(MaxLatency);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *pMaxLatency) override {
    if (!pMaxLatency)
      return DXGI_ERROR_INVALID_CALL;
    *pMaxLatency = cmd_queue_.GetMaxLatency();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
      OfferResources(UINT NumResources, IDXGIResource *const *ppResources,
                     DXGI_OFFER_RESOURCE_PRIORITY Priority) override {
    // stub
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE ReclaimResources(UINT NumResources,
                                             IDXGIResource *const *ppResources,
                                             WINBOOL *pDiscarded) override {
    // stub
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE EnqueueSetEvent(HANDLE hEvent) override {
    return E_FAIL;
  }

  void STDMETHODCALLTYPE Trim() override { WARN("DXGIDevice3::Trim: no-op"); };

  WMT::Device STDMETHODCALLTYPE GetMTLDevice() override {
    return adapter_->GetMTLDevice();
  }

  HRESULT STDMETHODCALLTYPE CreateSwapChain(
      IDXGIFactory1 *pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc,
      IDXGISwapChain1 **ppSwapChain) override {

    return mullion::CreateSwapChain(pFactory, &d3d11_device_, hWnd, pDesc, pFullscreenDesc,
                                 ppSwapChain);
  }

  // makes this a device D3D11On12CreateDevice made on a D3D12 device
  void
  AttachD3D11On12(IMTLD3D11On12Source *source, ID3D12Device *d3d12, ID3D12CommandQueue *queue) {
    d3d11_device_.shares_with_d3d12 = true;
    on12_ = std::make_unique<D3D11On12Device>(
        static_cast<IMTLDXGIDevice *>(this), &d3d11_device_, d3d12, source, queue
    );
  }

private:
  Com<IMTLDXGIAdapter> adapter_;
  std::unique_ptr<Device> device;
  CommandQueue &cmd_queue_;
  MTLD3D11DeviceImpl d3d11_device_;
  // last, so it goes first: it holds the D3D12 device and queue
  std::unique_ptr<D3D11On12Device> on12_;
};

bool
MTLD3D11Device::PrepareFormatView(Texture *texture, WMTPixelFormat format) {
  if (!texture->castsWithoutFormatView(format))
    return true;
  // a second view of the texture returns only once the first view's move can be taken
  std::lock_guard<mullion::mutex> lock(format_view_mutex_);
  auto moved = texture->formatViewMove();
  if (!moved)
    return true;
  if (!moved->texture())
    return false;
  format_view_moves_.emplace_back(texture, std::move(moved));
  format_view_pending_.store(true, std::memory_order_release);
  return true;
}

std::vector<std::pair<Rc<Texture>, Rc<TextureAllocation>>>
MTLD3D11Device::TakeFormatViewMoves() {
  std::lock_guard<mullion::mutex> lock(format_view_mutex_);
  format_view_pending_.store(false, std::memory_order_relaxed);
  return std::exchange(format_view_moves_, {});
}

Com<IMTLDXGIDevice> CreateD3D11Device(std::unique_ptr<Device> &&device,
                                      IMTLDXGIAdapter *adapter,
                                      D3D_FEATURE_LEVEL feature_level,
                                      UINT feature_flags) {
  return Com<IMTLDXGIDevice>::transfer(new MTLD3D11DXGIDevice(
      std::move(device), adapter, feature_level, feature_flags));
};

HRESULT
CreateD3D11On12Device(
    IMTLD3D11On12Source *source, ID3D12Device *d3d12, ID3D12CommandQueue *queue, D3D_FEATURE_LEVEL feature_level,
    UINT flags, ID3D11Device **ppDevice
) {
  Com<IMTLDXGIAdapter> adapter;
  if (FAILED(source->GetAdapter(IID_PPV_ARGS(&adapter))))
    return E_INVALIDARG;
  auto device = Com<MTLD3D11DXGIDevice>::transfer(new MTLD3D11DXGIDevice(
      CreateMullionDevice({.device = source->GetMTLDevice()}), adapter.ptr(), feature_level, flags));
  device->AttachD3D11On12(source, d3d12, queue);
  return device->QueryInterface(IID_PPV_ARGS(ppDevice));
}
} // namespace mullion
