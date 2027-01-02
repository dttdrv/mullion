#include "config/config.hpp"
#include "../d3d10/d3d10_buffer.hpp"
#include "../d3d10/d3d10_device.hpp"
#include "../d3d10/d3d10_shader.hpp"
#include "../d3d10/d3d10_state_object.hpp"
#include "../d3d10/d3d10_view.hpp"
#include "d3d11_fence.hpp"
#include "d3d11_private.h"
#include "d3d11_query.hpp"
#include "d3d11_video_context.hpp"
#include "mullion_command_queue.hpp"
#include "d3d11_context_impl.cpp"
#include "mullion_context.hpp"
#include "mullion_staging.hpp"

namespace mullion {
struct ContextInternalState {
  static constexpr auto type = D3D11_DEVICE_CONTEXT_IMMEDIATE;
  using device_mutex_t = d3d11_device_mutex;
  CommandQueue &cmd_queue;
  bool has_dirty_op_since_last_event = false;
  bool has_pending_visibility_query = false;
  uint64_t acquired_seq = 0;
  std::unordered_map<Texture *, std::pair<Com<D3D11ResourceCommon, false>, std::function<void(ArgumentEncodingContext &)>>> returned;
};


using ImmediateContextBase = MTLD3D11DeviceContextImplBase<ContextInternalState>;

template <>
D3D11_QUERY_DATA_PIPELINE_STATISTICS &
ImmediateContextBase::PipelineCounts() {
  return pipeline_counts_;
}

template <>
UploadSlice
ImmediateContextBase::AllocateStagingBuffer(size_t size, size_t alignment) {
  return ctx_state.cmd_queue.AllocateStagingBuffer(size, alignment);
}

template <>
void
ImmediateContextBase::UseCopyDestination(Rc<StagingResource> &staging) {
  staging->useCopyDestination(ctx_state.cmd_queue.CurrentSeqId());
}

template <>
void
ImmediateContextBase::UseCopySource(Rc<StagingResource> &staging) {
  staging->useCopySource(ctx_state.cmd_queue.CurrentSeqId());
}

template <>
void
ImmediateContextBase::RecordWrappedUse(D3D11ResourceCommon *resource, const ResourceSubsetState &subset, bool write) {
  auto seq = ctx_state.cmd_queue.CurrentSeqId();
  for (auto &use : resource->wrapped_state->uses)
    if (use.subset.overlapWith(subset))
      (write ? use.written : use.read) = seq;
}

template <>
std::pair<BufferAllocation *, uint32_t>
ImmediateContextBase::MapDynamicBuffer(DynamicBuffer *dynamic, D3D11_MAP type) {
  if (type == D3D11_MAP_WRITE_DISCARD) {
    auto &queue = ctx_state.cmd_queue;
    if (auto next_sub = dynamic->nextSuballocation()) {
      auto &name = dynamic->immediateName();
      if (name->firstHoldIn(queue.CurrentSeqId()))
        EmitST([held = name](ArgumentEncodingContext &) {});
      EmitST([allocation = name.ptr(), next_sub](ArgumentEncodingContext &) {
        allocation->useSuballocation(next_sub);
      });
    } else {
      dynamic->updateImmediateName(queue.CurrentSeqId(), dynamic->allocate(queue.CoherentSeqId()), 0, false);
      EmitST([allocation = dynamic->immediateName(), buffer = Rc(dynamic->buffer)](ArgumentEncodingContext &) mutable {
        allocation->useSuballocation(0);
        auto _ = buffer->rename(forward_rc(allocation));
      });
    }
  }
  return {dynamic->immediateName().ptr(), dynamic->immediateSuballocation()};
}

class MTLD3D11ImmediateContext : public ImmediateContextBase {
public:
  MTLD3D11ImmediateContext(MTLD3D11Device *pDevice, CommandQueue &cmd_queue) :
      ImmediateContextBase(pDevice, ctx_state, pDevice->mutex),
      cmd_queue(cmd_queue),
      ctx_state({cmd_queue}),
      d3dmt_(this, mutex),
      video_(this) {
        ignore_map_flag_no_wait_ = Config::getInstance().getOption<bool>("d3d11.ignoreMapFlagNoWait", false);
      }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(ID3D11Multithread)) {
      *ppvObject = ref(&d3dmt_);
      return S_OK;
    }

    if (riid == __uuidof(ID3D11VideoContext)) {
      *ppvObject = ref(&video_);
      return S_OK;
    }

    return ImmediateContextBase::QueryInterface(riid, ppvObject);
  }

  ULONG STDMETHODCALLTYPE
  AddRef() override {
    uint32_t refCount = this->refcount++;
    if (unlikely(!refCount))
      this->m_parent->AddRef();

    return refCount + 1;
  }

  ULONG STDMETHODCALLTYPE
  Release() override {
    uint32_t refCount = --this->refcount;
    D3D11_ASSERT(refCount != ~0u && "try to release a 0 reference object");
    if (unlikely(!refCount))
      this->m_parent->Release();

    return refCount;
  }

  HRESULT
  MapResource(ID3D11Resource *pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags,
              D3D11_MAPPED_SUBRESOURCE *pMappedResource) override {
    if (auto &wrapped = GetResourceCommon(pResource)->wrapped_resource) {
      D3D12_RANGE no_read{};
      HRESULT hr = wrapped->Map(Subresource, MapType == D3D11_MAP_WRITE ? &no_read : nullptr,
                                pMappedResource ? &pMappedResource->pData : nullptr);
      if (FAILED(hr))
        return hr;
      auto common = GetResourceCommon(pResource);
      if (ctx_state.returned.contains(GetTexture(pResource).ptr())) {
        PrepareTextureUse({GetTexture(pResource)});
      }
      const auto &use = common->wrapped_state->uses[Subresource];
      auto seq = std::max({ctx_state.acquired_seq, common->wrapped_state->returned_seq,
                          MapType == D3D11_MAP_READ ? use.written : std::max(use.read, use.written)});
      if (seq == cmd_queue.CurrentSeqId()) {
        InvalidateCurrentPass(true);
        Commit();
      }
      if ((MapFlags & D3D11_MAP_FLAG_DO_NOT_WAIT) && cmd_queue.CoherentSeqId() < seq) {
        wrapped->Unmap(Subresource, nullptr);
        if (pMappedResource)
          *pMappedResource = {};
        return DXGI_ERROR_WAS_STILL_DRAWING;
      }
      cmd_queue.WaitCPUFence(seq);
      if (pMappedResource)
        pMappedResource->RowPitch = pMappedResource->DepthPitch = wrapped->GetDesc().Width;
      return hr;
    }
    UINT row_pitch = 0, depth_pitch = 0;
    auto current_seq_id = cmd_queue.CurrentSeqId();
    auto coherent_seq_id = cmd_queue.CoherentSeqId();
    if (auto dynamic = GetDynamicLinearTexture(pResource, &row_pitch, &depth_pitch)) {
      DirtyBindingsOf(GetResourceCommon(pResource), D3D11_BIND_SHADER_RESOURCE);

      dynamic->updateImmediateName(current_seq_id, dynamic->allocate(coherent_seq_id), false);
      EmitST([allocation = dynamic->immediateName(),
            texture = Rc(dynamic->texture)](ArgumentEncodingContext &enc) mutable {
        auto _ = texture->rename(forward_rc(allocation));
      });

      *pMappedResource = {dynamic->mappedMemory(), row_pitch, depth_pitch};
      return S_OK;
    }
    if (UINT buffer_length = 0; auto buffer = GetResourceCommon(pResource)->defaultMappableBuffer(buffer_length)) {
      auto common = GetResourceCommon(pResource);
      // as the wrapped path above: a read waits for the GPU's writes, a write for its reads and writes, and
      // no more than this buffer's own last use
      const auto &use = common->wrapped_state->uses.front();
      auto seq = MapType == D3D11_MAP_READ ? use.written : std::max(use.read, use.written);
      if (seq == cmd_queue.CurrentSeqId()) {
        InvalidateCurrentPass(true);
        Commit();
      }
      if (ignore_map_flag_no_wait_)
        MapFlags &= ~D3D11_MAP_FLAG_DO_NOT_WAIT;
      if ((MapFlags & D3D11_MAP_FLAG_DO_NOT_WAIT) && cmd_queue.CoherentSeqId() < seq)
        return DXGI_ERROR_WAS_STILL_DRAWING;
      cmd_queue.WaitCPUFence(seq);
      pMappedResource->pData = buffer->current()->mappedMemory(0);
      pMappedResource->RowPitch = buffer_length;
      pMappedResource->DepthPitch = buffer_length;
      return S_OK;
    }
    if (auto staging = GetStagingResource(pResource, Subresource)) {
      if (ignore_map_flag_no_wait_)
        MapFlags &= ~D3D11_MAP_FLAG_DO_NOT_WAIT;

      while (true) {
        auto result = staging->tryMap(coherent_seq_id, MapType & D3D11_MAP_READ, MapType & D3D11_MAP_WRITE);
        if (result == StagingMapResult::Mapped)
          return E_FAIL;
        if (result == StagingMapResult::Renamable) {
          Rc<BufferAllocation> next;
          HRESULT hr = m_parent->texture_pool->retryWithoutPool([&] {
            next = staging->rename(current_seq_id, coherent_seq_id);
            return S_OK;
          });
          if (FAILED(hr))
            return hr;
          EmitST([buffer = staging->buffer(), next = std::move(next)](ArgumentEncodingContext &) mutable {
            buffer->rename(std::move(next));
          });
          result = StagingMapResult::Mappable;
        }
        if (result == StagingMapResult::Mappable) {
          TRACE("staging map ready");
          *pMappedResource = {staging->map(), staging->bytesPerRow, staging->bytesPerImage};
          return S_OK;
        }
        // even it's in a while loop
        // only the first flush will have effect
        // and the following calls are essentially no-op
        // what the resource waits for is submitted either way, so an application that asks again finds it done. a map
        // that waits submits the rest too, for the GPU to work on
        const auto awaited = coherent_seq_id + uint64_t(result);
        const bool waits = !(MapFlags & D3D11_MAP_FLAG_DO_NOT_WAIT);
        if (waits || awaited == cmd_queue.CurrentSeqId())
          Flush();
        if (!waits)
          return DXGI_ERROR_WAS_STILL_DRAWING;
        TRACE("staging map block");
#ifdef MULLION_DEBUG
        auto t0 = clock::now();
#endif
        cmd_queue.WaitCPUFence(awaited);
#ifdef MULLION_DEBUG
        cmd_queue.recording.sync_count++;
        cmd_queue.recording.sync_interval += clock::now() - t0;
#endif
        current_seq_id = cmd_queue.CurrentSeqId();
        coherent_seq_id = cmd_queue.CoherentSeqId();
      };
    };
    return E_INVALIDARG;
  }

  void
  STDMETHODCALLTYPE
  Begin(ID3D11Asynchronous *pAsync) override {
    if (unlikely(!pAsync))
      return;

    std::lock_guard<d3d11_device_mutex> lock(mutex);

    // in theory pAsync could be any of them: { Query, Predicate, Counter }.
    // However `Predicate` and `Counter` are not supported at all
    D3D11_QUERY_DESC desc;
    ((ID3D11Query *)pAsync)->GetDesc(&desc);
    switch (QueryFamily(desc.Query)) {
    case D3D11_QUERY_TIMESTAMP_DISJOINT:
      static_cast<MTLD3D11Query *>(pAsync)->state_ = QueryState::Building;
      break;
    case D3D11_QUERY_TIMESTAMP:
    case D3D11_QUERY_EVENT:
      break;
    case D3D11_QUERY_OCCLUSION:
    case D3D11_QUERY_OCCLUSION_PREDICATE:
    case D3D11_QUERY_PIPELINE_STATISTICS: {
      if (desc.Query == D3D11_QUERY_PIPELINE_STATISTICS)
        InvalidateCurrentPass(true);
      if (static_cast<MTLD3D11Query *>(pAsync)->state_ == QueryState::Building)
        End(pAsync);
      static_cast<MTLD3D11OcclusionQuery *>(pAsync)->begun = pipeline_counts_;
      auto query = static_cast<MTLD3D11OcclusionQuery *>(pAsync)->Begin();
      VisibilityQueryBoundary(active_visibility_queries_++ != 0);
      active_occlusion_queries_ += desc.Query != D3D11_QUERY_PIPELINE_STATISTICS;
      EmitST([query = Rc(query)](ArgumentEncodingContext &enc) mutable {
        enc.beginVisibilityResultQuery(std::move(query));
      });
      break;
    }
    case D3D11_QUERY_SO_STATISTICS: {
      static_cast<MTLD3D11Query *>(pAsync)->state_ = QueryState::Building;
      SnapshotStreamOutputStatistics(static_cast<MTLD3D11StreamOutputQuery *>(pAsync)->Snapshots(), 0);
      break;
    }
    default:
      ERR("Unknown query type ", desc.Query);
      break;
    }
  }

  // See Begin()
  void
  STDMETHODCALLTYPE
  End(ID3D11Asynchronous *pAsync) override {
    if (unlikely(!pAsync))
      return;

    std::lock_guard<d3d11_device_mutex> lock(mutex);

    D3D11_QUERY_DESC desc;
    ((ID3D11Query *)pAsync)->GetDesc(&desc);
    // an event signaled after the commands so far, which the query waits for
    auto signal = [&] {
      auto event_id = cmd_queue.GetNextEventSeqId();
      InvalidateCurrentPass(true);
      EmitOP([event_id](ArgumentEncodingContext &enc) mutable { enc.signalEvent(event_id); });
      promote_flush = true;
      ctx_state.has_dirty_op_since_last_event = false;
      return event_id;
    };
    switch (QueryFamily(desc.Query)) {
    case D3D11_QUERY_TIMESTAMP_DISJOINT:
    case D3D11_QUERY_EVENT:
      static_cast<MTLD3D11EventQuery *>(pAsync)->Issue(
          ctx_state.has_dirty_op_since_last_event ? signal() : cmd_queue.GetCurrentEventSeqId()
      );
      break;
    case D3D11_QUERY_TIMESTAMP: {
      if (auto query = static_cast<MTLD3D11TimestampQuery *>(pAsync)->End()) {
        InvalidateCurrentPass(true);
        EmitOP([query = Rc(query)](ArgumentEncodingContext &enc) mutable {
          enc.sampleTimestamp(std::move(query));
        });
      }
      break;
    }
    case D3D11_QUERY_OCCLUSION:
    case D3D11_QUERY_OCCLUSION_PREDICATE:
    case D3D11_QUERY_PIPELINE_STATISTICS: {
      if (static_cast<MTLD3D11Query *>(pAsync)->state_ != QueryState::Building)
        Begin(pAsync);
      auto occlusion = static_cast<MTLD3D11OcclusionQuery *>(pAsync);
      occlusion->counts = PipelineCountsSince(occlusion->begun);
      auto query = occlusion->End();
      VisibilityQueryBoundary(active_visibility_queries_-- != 0);
      active_occlusion_queries_ -= desc.Query != D3D11_QUERY_PIPELINE_STATISTICS;
      EmitST([query = Rc(query)](ArgumentEncodingContext &enc) mutable {
        enc.endVisibilityResultQuery(std::move(query));
      });
      ctx_state.has_pending_visibility_query = true;
      if (desc.Query == D3D11_QUERY_PIPELINE_STATISTICS)
        InvalidateCurrentPass(true);
      break;
    }
    case D3D11_QUERY_SO_STATISTICS: {
      // the event tells when the copy is done
      auto query = static_cast<MTLD3D11StreamOutputQuery *>(pAsync);
      if (query->state_ != QueryState::Building)
        Begin(pAsync);
      SnapshotStreamOutputStatistics(query->Snapshots(), 1);
      query->Issue(signal());
      break;
    }
    default:
      ERR("Unknown query type ", desc.Query);
      break;
    }
    static_cast<MTLD3D11Query *>(pAsync)->ended_seq = cmd_queue.CurrentSeqId();
  }

  HRESULT
  PollQueryData(ID3D11Asynchronous *pAsync, void *pData, UINT DataSize) {
    if (!pAsync || (DataSize && !pData))
      return E_INVALIDARG;

    // Allow dataSize to be zero
    if (DataSize && DataSize != pAsync->GetDataSize())
      return E_INVALIDARG;
    if (FAILED(device->GetDeviceRemovedReason()))
      return DXGI_ERROR_DEVICE_REMOVED;

    if (!DataSize)
      pData = nullptr;
    auto state = static_cast<MTLD3D11Query *>(pAsync)->state_;
    if (state == QueryState::Undefined || state == QueryState::Building)
      return DXGI_ERROR_INVALID_CALL;

    HRESULT hr = S_FALSE;

    D3D11_QUERY_DESC desc;
    ((ID3D11Query *)pAsync)->GetDesc(&desc);
    auto family = QueryFamily(desc.Query);
    if (family == D3D11_QUERY_EVENT || family == D3D11_QUERY_TIMESTAMP_DISJOINT || family == D3D11_QUERY_SO_STATISTICS) {
      auto query = static_cast<MTLD3D11EventQuery *>(pAsync);
      if (cmd_queue.EventSignaled(query->event)) {
        query->state_ = QueryState::Signaled;
        hr = S_OK;
      }
    }
    switch (family) {
    case D3D11_QUERY_EVENT: {
      if (pData && hr == S_OK)
        *static_cast<BOOL *>(pData) = TRUE;
      break;
    }
    case D3D11_QUERY_OCCLUSION: {
      uint64_t null_data;
      uint64_t *data_ptr = pData ? (uint64_t *)pData : &null_data;
      hr = static_cast<MTLD3D11OcclusionQuery *>(pAsync)->GetData(data_ptr);
      break;
    }
    case D3D11_QUERY_OCCLUSION_PREDICATE: {
      BOOL null_data;
      BOOL *data_ptr = pData ? (BOOL *)pData : &null_data;
      hr = static_cast<MTLD3D11OcclusionQuery *>(pAsync)->GetData(data_ptr);
      break;
    }
    case D3D11_QUERY_TIMESTAMP: {
      uint64_t null_data;
      uint64_t *data_ptr = pData ? (uint64_t *)pData : &null_data;
      hr = static_cast<MTLD3D11TimestampQuery *>(pAsync)->GetData(data_ptr);
      break;
    }
    case D3D11_QUERY_TIMESTAMP_DISJOINT: {
      if (pData && hr == S_OK) {
        (*static_cast<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT *>(pData)) = {1'000'000'000, FALSE};
      }
      break;
    }
    case D3D11_QUERY_SO_STATISTICS: {
      if (pData && hr == S_OK)
        static_cast<MTLD3D11StreamOutputQuery *>(pAsync)->ReadStatistics(pData);
      break;
    }
    case D3D11_QUERY_PIPELINE_STATISTICS: {
      D3D11_QUERY_DATA_PIPELINE_STATISTICS null_data;
      hr = static_cast<MTLD3D11OcclusionQuery *>(pAsync)->GetData(pData ? pData : &null_data);
      break;
    }
    default:
      ERR("Unknown query type ", desc.Query);
      return E_FAIL;
    }
    return hr;
  }

  HRESULT
  STDMETHODCALLTYPE
  GetData(ID3D11Asynchronous *pAsync, void *pData, UINT DataSize, UINT GetDataFlags) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    HRESULT hr = PollQueryData(pAsync, pData, DataSize);
    if (hr != S_OK && hr != S_FALSE)
      return hr;
    auto query = static_cast<MTLD3D11Query *>(pAsync);
    // a second poll in one frame waits for the query, and some applications wait with DONOTFLUSH and flush nowhere else
    if (hr == S_FALSE && query->ended_seq == cmd_queue.CurrentSeqId() &&
        (!(GetDataFlags & D3D11_ASYNC_GETDATA_DONOTFLUSH) || query->polled_frame == cmd_queue.CurrentFrameSeq())) {
#ifdef MULLION_DEBUG
      cmd_queue.recording.event_stall++;
#endif
      Flush();
    }
    // polling within a frame until the query finishes is a wait; a query looked at again a frame later is not
    if (hr == S_FALSE && query->polled_frame != cmd_queue.CurrentFrameSeq()) {
      query->polled_frame = cmd_queue.CurrentFrameSeq();
      query->polled = diag::profile ? diag::Now() : 0;
    } else if (hr == S_OK && std::exchange(query->polled_frame, 0) == cmd_queue.CurrentFrameSeq()) {
      cmd_queue.GPUAwaited();
      if (diag::profile)
        diag::Waited("query", query->polled);
    }
    return hr;
  }

  void
  STDMETHODCALLTYPE
  Flush() override {
    Flush1(D3D11_CONTEXT_TYPE_ALL, NULL);
  }

  void
  STDMETHODCALLTYPE
  Flush1(D3D11_CONTEXT_TYPE Type, HANDLE hEvent) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);

    if (ctx_state.has_dirty_op_since_last_event || ctx_state.has_pending_visibility_query || promote_flush) {
      InvalidateCurrentPass(true);
      Commit();
    }
    if (hEvent) {
      const auto value = cmd_queue.GetCurrentEventSeqId();
      if (cmd_queue.event.signaledValue() >= value) {
        SetEvent(hEvent);
        return;
      }
      auto shared_event_listener = cmd_queue.GetSharedEventListener();
      if (!shared_event_listener) {
        // a synchronous flush could wait on a fence the calling thread has yet to signal
        if (cmd_queue.device_failed)
          cmd_queue.device_failed();
        return;
      }
      MTLSharedEvent_setWin32EventAtValue(cmd_queue.event, shared_event_listener, hEvent, value, true);
    }
  }

  void PrepareFlush() override {
    InvalidateCurrentPass(true);
  }

  // whether a predicate's data is the value that skips. data that is not there yet is waited for, unless the
  // predicate is a hint, whose operations then run (D3D11.3 20.2)
  bool
  Skips(ID3D11Query *predicate, BOOL value) {
    if (!predicate)
      return false;
    D3D11_QUERY_DESC desc;
    predicate->GetDesc(&desc);
    BOOL data;
    HRESULT hr = PollQueryData(predicate, &data, sizeof(data));
    if (hr == S_FALSE && !(desc.MiscFlags & D3D11_QUERY_MISC_PREDICATEHINT) && !this_thread::isInModuleDetachment()) {
      auto ended_seq = static_cast<MTLD3D11Query *>(predicate)->ended_seq;
      if (ended_seq && ended_seq < cmd_queue.CurrentSeqId()) {
        cmd_queue.WaitCPUFence(ended_seq);
        hr = PollQueryData(predicate, &data, sizeof(data));
      }
      if (hr == S_FALSE) {
        uint64_t seq = cmd_queue.CurrentSeqId();
        InvalidateCurrentPass(true);
        Commit();
        cmd_queue.WaitCPUFence(seq);
        hr = PollQueryData(predicate, &data, sizeof(data));
      }
    }
    return hr == S_OK && data == value;
  }

  bool
  SkipsPredicated() override {
    return Skips(state_.predicate.ptr(), state_.predicate_value);
  }

  bool
  StarvesGPU() override {
    return cmd_queue.Starved();
  }

  // what a command list changes in the context, then its regions in order, a list it holds executed in its place
  void
  Execute(ID3D11CommandList *pCommandList) {
    Com<MTLD3D11CommandList, false> cmdlist = static_cast<MTLD3D11CommandList *>(pCommandList);

    promote_flush |= cmdlist->promote_flush;

    // shared by the list's regions, which a wait for a predicate's data puts in chunks of their own
    std::shared_ptr<Rc<VisibilityResultQuery>[]> query_list;
    if (auto count = cmdlist->issued_visibility_query.size())
      query_list = std::make_shared<Rc<VisibilityResultQuery>[]>(count);
    size_t next_query = 0;

    for (size_t region = 0; region < cmdlist->regions.size(); region++) {
      const auto &part = cmdlist->regions[region];
      if (auto &nested = part.nested) {
        Execute(nested.ptr());
        continue;
      }
      bool skips = Skips(part.predicate.ptr(), part.value);
      // a later Begin may reuse the predicate just evaluated.
      for (auto count = part.visibility_query_count; count; --count) {
        auto &query = cmdlist->issued_visibility_query[next_query].first;
        query->Begin();
        query_list[next_query++] = query->End();
        query->ended_seq = cmd_queue.CurrentSeqId();
        ctx_state.has_pending_visibility_query = true;
      }
      PrepareTextureUse(part.textures);
      for (const auto &staging : part.read_staging_resources)
        staging->useCopySource(cmd_queue.CurrentSeqId());
      for (const auto &staging : part.written_staging_resources)
        staging->useCopyDestination(cmd_queue.CurrentSeqId());
      for (const auto &[resource, subset, write] : part.wrapped_uses)
        RecordWrappedUse(resource.ptr(), subset, write);
      std::shared_ptr<std::vector<Rc<TimestampQuery>>> timestamp_queries;
      if (auto &queries = cmdlist->regions[region].issued_timestamp_query; !queries.empty()) {
        timestamp_queries = std::make_shared<std::vector<Rc<TimestampQuery>>>();
        for (const auto &query : queries) {
          query->ended_seq = cmd_queue.CurrentSeqId();
          timestamp_queries->emplace_back(query->End());
        }
      }
      EmitOP([cmdlist, query_list, timestamp_queries, region, skips](ArgumentEncodingContext &enc) {
        auto visibility = std::exchange(enc.deferred_visibility_queries, query_list.get());
        enc.skips_predicated = skips;
        auto previous = enc.deferred_timestamp_queries;
        enc.deferred_timestamp_queries = timestamp_queries ? timestamp_queries->data() : nullptr;
        cmdlist->Execute(enc, region);
        enc.deferred_timestamp_queries = previous;
        enc.skips_predicated = false;
        enc.deferred_visibility_queries = visibility;
      });
      if (!skips) {
        pipeline_counts_.IAVertices += part.pipeline_counts.IAVertices;
        pipeline_counts_.IAPrimitives += part.pipeline_counts.IAPrimitives;
        pipeline_counts_.VSInvocations += part.pipeline_counts.VSInvocations;
        pipeline_counts_.CInvocations += part.pipeline_counts.CInvocations;
        pipeline_counts_.CPrimitives += part.pipeline_counts.CPrimitives;
      }
      if (auto &query = part.pipeline_query) {
        if (part.begins_pipeline_query)
          query->begun = pipeline_counts_;
        else
          query->counts = PipelineCountsSince(query->begun);
      }
      if (part.ended_events.empty())
        continue;
      auto event_id = cmd_queue.GetNextEventSeqId();
      for (auto &query : part.ended_events) {
        query->ended_seq = cmd_queue.CurrentSeqId();
        query->Issue(event_id);
      }
      InvalidateCurrentPass(true);
      EmitOP([event_id](ArgumentEncodingContext &enc) mutable { enc.signalEvent(event_id); });
      promote_flush = true;
      ctx_state.has_dirty_op_since_last_event = false;
    }
    auto seq_id = cmd_queue.CurrentSeqId();
    for (auto &[buffer, index] : cmdlist->buffer_names) {
      if (!index)
        continue;
      const auto &name = cmdlist->used_dynamic_buffers[*index];
      buffer->updateImmediateName(seq_id, Rc(name.allocation), name.suballocation, true);
    }
    for (auto &[texture, index] : cmdlist->texture_names) {
      if (index)
        texture->updateImmediateName(seq_id, Rc(cmdlist->used_dynamic_lineartextures[*index].allocation), true);
    }
    // a visibility query can span regions and their predicate waits. its Begin chunk may already be submitted.
    for (auto &issued : cmdlist->issued_visibility_query)
      issued.first->ended_seq = cmd_queue.CurrentSeqId();
  }

  void
  STDMETHODCALLTYPE
  ExecuteCommandList(ID3D11CommandList *pCommandList, BOOL RestoreContextState) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);

    ResetEncodingContextState();
    promote_flush = false;
    Execute(pCommandList);

    if (RestoreContextState)
      RestoreEncodingContextState();
    else
      ResetD3D11ContextState();
  }

  HRESULT
  STDMETHODCALLTYPE
  FinishCommandList(BOOL RestoreDeferredContextState, ID3D11CommandList **ppCommandList) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);

    return DXGI_ERROR_INVALID_CALL;
  }

  virtual void
  WaitUntilGPUIdle() override {
    // no thread of the queue is left to finish the wait at process exit
    if (this_thread::isInModuleDetachment())
      return;
    uint64_t seq = cmd_queue.CurrentSeqId();
    if(!InvalidateCurrentPass())
      Commit();
    cmd_queue.WaitRetired(seq);
  };

  void
  Commit() override {
    promote_flush = false;
    D3D11_ASSERT(cmdbuf_state == CommandBufferState::Idle);
    ctx_state.cmd_queue.CommitCurrentChunk();
    ctx_state.has_dirty_op_since_last_event = false;
    ctx_state.has_pending_visibility_query = false;
  };

  HRESULT STDMETHODCALLTYPE Signal(ID3D11Fence *pFence, UINT64 Value) override {
    return SignalEvent(static_cast<MTLD3D11Fence *>(pFence)->event, Value);
  }

  // the fence calls record into the context as a draw does, under its lock (which a caller may hold already)
  HRESULT SignalEvent(WMT::SharedEvent Event, UINT64 Value) {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    InvalidateCurrentPass();
    EmitOP([event = WMT::Reference<WMT::SharedEvent>(Event), Value](ArgumentEncodingContext &enc) mutable {
      enc.signalEvent(std::move(event), Value);
    });
    Flush();

    return S_OK;
  }

  HRESULT SignalFence(ID3D12Fence *Fence, UINT64 Value) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    PrepareFlush();
    auto &chunk = *cmd_queue.CurrentChunk();
    chunk.completed = [completed = std::move(chunk.completed), fence = Com<ID3D12Fence>(Fence), Value] {
      if (completed)
        completed();
      fence->Signal(Value);
    };
    Commit();
    return S_OK;
  }

  HRESULT WaitEvent(WMT::SharedEvent Event, UINT64 Value, ID3D12Fence *Fence) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    Flush();
    ctx_state.acquired_seq = cmd_queue.CurrentSeqId();
    EmitOP([event = WMT::Reference<WMT::SharedEvent>(Event), Value, fence = Com<ID3D12Fence>(Fence)](
               ArgumentEncodingContext &enc) mutable {
      enc.queue().WaitSharedEvent(event, Value);
    });
    return S_OK;
  }

  HRESULT ReturnResource(ID3D11Resource *Resource, std::function<void(ArgumentEncodingContext &)> &&Before) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    InvalidateCurrentPass();
    auto texture = GetTexture(Resource);
    ctx_state.returned.insert_or_assign(
        texture.ptr(), std::make_pair(Com<D3D11ResourceCommon, false>(GetResourceCommon(Resource)), std::move(Before)));
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Wait(ID3D11Fence *pFence, UINT64 Value) override {
    auto fence = static_cast<MTLD3D11Fence *>(pFence);
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    Flush();
    EmitOP([event = fence->event, Value](ArgumentEncodingContext &enc) mutable {
      enc.waitEvent(std::move(event), Value);
    });

    return S_OK;
  }

  UINT
  STDMETHODCALLTYPE
  GetContextFlags() override {
    return 0;
  }

  HRESULT
  AcquireSync(ID3D11Resource *pResource, UINT64 Key, DWORD dwMilliseconds) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    auto resource = GetResourceCommon(pResource);
    if (!resource->keyedMutex())
      return DXGI_ERROR_INVALID_CALL;
    return resource->keyedMutex()->acquire(
        [&](uint64_t fence) {
          InvalidateCurrentPass(true);
          EmitOP([event = resource->keyedMutex()->sharedEvent(), fence](ArgumentEncodingContext &enc) mutable {
            enc.waitEvent(std::move(event), fence);
          });
          Flush();
        },
        Key, dwMilliseconds
    );
  }
  HRESULT
  ReleaseSync(ID3D11Resource *pResource, UINT64 Key) override {
    std::lock_guard<d3d11_device_mutex> lock(mutex);
    auto resource = GetResourceCommon(pResource);
    if (!resource->keyedMutex())
      return DXGI_ERROR_INVALID_CALL;
    return resource->keyedMutex()->release(
        [&](uint64_t fence) {
          InvalidateCurrentPass(true);
          EmitOP([event = resource->keyedMutex()->sharedEvent(), fence](ArgumentEncodingContext &enc) mutable {
            enc.signalEvent(std::move(event), fence);
          });
          Flush();
        },
        Key
    );
  }

private:
  std::vector<Com<MTLD3D11OcclusionQuery>> pending_occlusion_queries;
  CommandQueue &cmd_queue;
  ContextInternalState ctx_state;
  std::atomic<uint32_t> refcount = 0;
  D3D11Multithread d3dmt_;
  D3D11VideoContext video_;
  bool ignore_map_flag_no_wait_;
};

template <typename Impl, typename Interface>
struct D3D10Slots {
  Interface *const *items;

  auto
  operator[](UINT i) const {
    return items ? GetD3D11Interface<Impl>(items[i]) : nullptr;
  }
};

#define D3D10_SLOTS(P, Stage, Method, Bind, Type)                                                                    \
  void STDMETHODCALLTYPE MTLD3D10Device::P##Set##Method(UINT start, UINT count, ID3D10##Type *const *in) {           \
    auto *context = static_cast<ImmediateContextBase *>(d3d11_context_);                                             \
    context->Set##Bind<PipelineStage::Stage>(start, count, D3D10Slots<MTLD3D10##Type, ID3D10##Type>{in});            \
  }                                                                                                                  \
  void STDMETHODCALLTYPE MTLD3D10Device::P##Get##Method(UINT start, UINT count, ID3D10##Type **out) {                \
    auto *context = static_cast<ImmediateContextBase *>(d3d11_context_);                                             \
    context->Get##Bind<PipelineStage::Stage>(start, count, out);                                                     \
  }
#define D3D10_STAGE(P, Stage)                                                                                        \
  D3D10_SLOTS(P, Stage, ConstantBuffers, ConstantBuffer, Buffer)                                                     \
  D3D10_SLOTS(P, Stage, ShaderResources, ShaderResource, ShaderResourceView)                                         \
  D3D10_SLOTS(P, Stage, Samplers, Samplers, SamplerState)                                                            \
  void STDMETHODCALLTYPE MTLD3D10Device::P##SetShader(ID3D10##Stage##Shader *shader) {                               \
    auto *context = static_cast<ImmediateContextBase *>(d3d11_context_);                                             \
    context->SetShader<PipelineStage::Stage>(GetD3D11Interface<MTLD3D10##Stage##Shader>(shader), nullptr, 0);        \
  }                                                                                                                  \
  void STDMETHODCALLTYPE MTLD3D10Device::P##GetShader(ID3D10##Stage##Shader **out) {                                 \
    static_cast<ImmediateContextBase *>(d3d11_context_)->GetShader<PipelineStage::Stage>(out, nullptr, nullptr);     \
  }
D3D10_STAGE(VS, Vertex)
D3D10_STAGE(PS, Pixel)
D3D10_STAGE(GS, Geometry)
#undef D3D10_STAGE
#undef D3D10_SLOTS

void
BindBlend(IMTLD3D11DeviceContext *context, const BlendBinding *state, const float *factor, UINT sample_mask) {
  static_cast<ImmediateContextBase *>(context)->SetBlend(state, factor, sample_mask, nullptr);
}

void
BindRasterizer(IMTLD3D11DeviceContext *context, const D3D11_RASTERIZER_DESC &desc) {
  static_cast<ImmediateContextBase *>(context)->SetRasterizerState({desc, 0, 1}, nullptr);
}

void
BindDepthStencil(IMTLD3D11DeviceContext *context, DepthStencilBinding state, UINT stencil_ref) {
  static_cast<ImmediateContextBase *>(context)->SetDepthStencil(state, stencil_ref, nullptr);
}

void
RecordVertices(IMTLD3D11DeviceContext *context, D3D_PRIMITIVE_TOPOLOGY topology, UINT count, UINT start) {
  static_cast<ImmediateContextBase *>(context)->DrawPrimitive(topology, {count, 1, start, 0, 0});
}

void
RecordIndices(
    IMTLD3D11DeviceContext *context, D3D_PRIMITIVE_TOPOLOGY topology, IndexSource indices, UINT count, UINT start, INT base,
    UINT instances
) {
  static_cast<ImmediateContextBase *>(context)->DrawPrimitive(topology, indices, {count, instances, start, base, 0});
}

void
RecordVertices(IMTLD3D11DeviceContext *context, UINT count, UINT start, UINT instances, UINT first) {
  static_cast<ImmediateContextBase *>(context)->DrawDirect<false>({count, instances, start, 0, first});
}

void
RecordIndices(IMTLD3D11DeviceContext *context, UINT count, UINT start, INT base, UINT instances, UINT first) {
  static_cast<ImmediateContextBase *>(context)->DrawDirect<true>({count, instances, start, base, first});
}

void
RecordAuto(IMTLD3D11DeviceContext *context) {
  static_cast<ImmediateContextBase *>(context)->RecordAuto();
}

std::unique_ptr<MTLD3D11DeviceContextBase>
InitializeImmediateContext(MTLD3D11Device *pDevice, CommandQueue &cmd_queue) {
  return std::make_unique<MTLD3D11ImmediateContext>(pDevice, cmd_queue);
}

}; // namespace mullion
