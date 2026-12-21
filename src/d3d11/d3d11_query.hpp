#pragma once
#include "com/com_guid.hpp"
#include "d3d11_device_child.hpp"
#include "mullion_buffer.hpp"
#include "mullion_query.hpp"
#include "log/log.hpp"
#include "../d3d10/d3d10_query.hpp"

namespace mullion {

/**

From D3D11.3 Functional Spec:

- Passing IssueFlags with only the D3DISSUE_BEGIN bit set causes the Query to
enter the "building" state (regardless of whatever state it was in before)

- A second D3DISSUE_BEGIN will result in the range being reset (the first
D3DISSUE_BEGIN is effectively discarded/ ignored).

- Some Query Types only support D3DISSUE_END

- When the Query is in the "signaled" state, the Query Type supports
D3DISSUE_BEGIN, and Issue is invoked with just the D3DISSUE_END flag: it is
equivalent to invoking Issue with both D3DISSUE_BEGIN and D3DISSUE_END bits set,
as well as being equivalent to an invocation of Issue with D3DISSUE_BEGIN
followed immediately by another invocation of Issue with D3DISSUE_END

- (BEGIN and END) define a bracketing of graphics commands

- Bracketings of Queries are allowed to overlap and nest.
 */
// a query as contexts handle it: the stream output ones, of any stream and of either data, are
// D3D11_QUERY_SO_STATISTICS
inline D3D11_QUERY
QueryFamily(D3D11_QUERY query) {
  return query >= D3D11_QUERY_SO_STATISTICS && query <= D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3
             ? D3D11_QUERY_SO_STATISTICS
             : query;
}

enum class QueryState {
  /**
    After DeviceContext::Begin
   */
  Building,
  /**
    After DeviceContext::End
   */
  Issued,
  /**
    When data is ready
   */
  Signaled,
  Undefined,
};

class MTLD3D11Query : public ID3D11Query1 {
public:
  QueryState state_ = QueryState::Undefined;
  // MULLION_DIAG=profile: when GetData first found the query unfinished in this frame, and the frame
  uint64_t polled = 0, polled_frame = 0;
  // the immediate context's chunk the query ended in, ~0 where unknown (a deferred context's): GetData flushes for a
  // query unfinished only while that chunk is the one being recorded, and after `unflushed_polls` reaches
  // kEventStallThreshold whatever it is
  uint64_t ended_seq = ~0ull;
  uint32_t unflushed_polls = 0;

  // the context's hold on what is bound: without the application's count, which holds the device
  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
  virtual bool HasPublicRef() const = 0;
};

template <typename Query>
class MTLD3DQueryBase : public MTLD3D11DeviceChild<Query> {
public:
  MTLD3DQueryBase(MTLD3D11Device *pDevice, const D3D11_QUERY_DESC1 *desc)
      : MTLD3D11DeviceChild<Query>(pDevice), desc_(*desc),
        d3d10_(this, pDevice->GetImmediateContextPrivate()) {}
  ~MTLD3DQueryBase(){};

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    // a predicate is a query of a predicate's kind
    bool predicate = desc_.Query == D3D11_QUERY_OCCLUSION_PREDICATE ||
                     (desc_.Query >= D3D11_QUERY_SO_OVERFLOW_PREDICATE &&
                      desc_.Query <= D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3 &&
                      (desc_.Query - D3D11_QUERY_SO_OVERFLOW_PREDICATE) %
                              (D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM1 -
                               D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0) == 0);

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) || riid == __uuidof(ID3D11Asynchronous) ||
        riid == __uuidof(ID3D11Query) || riid == __uuidof(ID3D11Query1) ||
        (predicate && riid == __uuidof(ID3D11Predicate))) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10DeviceChild) || riid == __uuidof(ID3D10Asynchronous) || riid == __uuidof(ID3D10Query) ||
        (predicate && riid == __uuidof(ID3D10Predicate))) {
      *ppvObject = ref(&d3d10_);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D11Query), riid)) {
      Logger::warn("D3D11Query::QueryInterface: Unknown interface query");
      Logger::warn(str::format(riid));
    }

    return E_NOINTERFACE;
  };

  void STDMETHODCALLTYPE GetDesc(D3D11_QUERY_DESC *pDesc) final {
    if (pDesc) {
      pDesc->Query = desc_.Query;
      pDesc->MiscFlags = desc_.MiscFlags;
    }
  };

  void STDMETHODCALLTYPE GetDesc1(D3D11_QUERY_DESC1 *pDesc) final {
    if (pDesc) {
      *pDesc = desc_;
    }
  };

protected:
  D3D11_QUERY_DESC1 desc_;
  MTLD3D10Query d3d10_;
};

enum class EventState {
  Pending,
  Signaled,
  Stall,
};

constexpr size_t kEventStallThreshold = 64;

struct MTLD3D11EventQuery : public MTLD3D11Query {
  virtual void Issue(uint64_t current_seq_id) = 0;
  virtual EventState CheckEventState(uint64_t coherent_seq_id) = 0;
};

template <typename DataType>
class MTLD3D11EventQueryImpl : public MTLD3DQueryBase<MTLD3D11EventQuery> {
public:
  MTLD3D11EventQueryImpl(MTLD3D11Device *pDevice, const D3D11_QUERY_DESC1 *desc)
      : MTLD3DQueryBase<MTLD3D11EventQuery>(pDevice, desc) {}

  UINT STDMETHODCALLTYPE GetDataSize() override { return sizeof(DataType); };

  void Issue(uint64_t current_seq_id) override {
    state_ = QueryState::Issued;
    should_be_signaled_at = current_seq_id;
    stall_counter = 0;
  }

  EventState CheckEventState(uint64_t coherent_seq_id) override {
    if (should_be_signaled_at <= coherent_seq_id) {
      state_ = QueryState::Signaled;
      stall_counter = 0;
      return EventState::Signaled;
    }
    if (stall_counter != ~0u) {
      if (stall_counter < kEventStallThreshold) {
        stall_counter++;
        return EventState::Pending;
      }
      stall_counter = ~0u;
    }
    return EventState::Stall;
  };

private:
  uint32_t stall_counter = 0;
  uint64_t should_be_signaled_at = 0;
};

// pipeline statistics use visibility for completion, with shader executions and strip corrections captured on the GPU
class MTLD3D11OcclusionQuery : public MTLD3D11Query {
public:
  // the context's counts as the range began, and the range's counts
  D3D11_QUERY_DATA_PIPELINE_STATISTICS begun{}, counts{};

  virtual HRESULT GetData(void *data) = 0;
  virtual VisibilityResultQuery *Begin() = 0;
  virtual VisibilityResultQuery *End() = 0;
  virtual void DoDeferredQuery(VisibilityResultQuery *deferred_query) = 0;
};

HRESULT CreateOcclusionQuery(MTLD3D11Device *pDevice,
                              const D3D11_QUERY_DESC1 *pDesc,
                              ID3D11Query1 **ppQuery);

class MTLD3D11TimestampQuery : public MTLD3D11Query {
public:
  virtual HRESULT GetData(void *data) = 0;
  virtual TimestampQuery *End() = 0;
};

// whether timestamp queries sample the GPU's clock (d3d11.timestampQueries, on by default). sampling one ends the pass
// and waits for the work before it; without it a query reads zero at once
bool TimestampQueriesSampled();

HRESULT CreateTimestampQuery(MTLD3D11Device *pDevice,
                              const D3D11_QUERY_DESC1 *pDesc,
                              ID3D11Query1 **ppQuery);

// the SO_STATISTICS and SO_OVERFLOW_PREDICATE queries, of one stream or (the unnumbered predicate) of all
class MTLD3D11StreamOutputQuery : public MTLD3D11Query {
public:
  // two copies of the context's stream output statistics: as the query began, then as it ended
  virtual const Rc<Buffer> &Snapshots() = 0;
  // the query ended, and its second copy is there once `event` is signaled
  virtual void Issue(uint64_t event) = 0;
  virtual HRESULT GetData(void *data, uint64_t signaled_event) = 0;
};

HRESULT CreateStreamOutputQuery(MTLD3D11Device *pDevice,
                                const D3D11_QUERY_DESC1 *pDesc,
                                ID3D11Query1 **ppQuery);

} // namespace mullion