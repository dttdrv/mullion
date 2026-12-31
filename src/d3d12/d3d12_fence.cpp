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

#include "d3d12_device.hpp"
#include "d3d12_device_child.hpp"
#include "com/com_pointer.hpp"
#include "log/log.hpp"
#include <list>
#include <optional>
#include <set>

namespace mullion {

struct Completion;

// the shared fences something has waited on. a notification of any of their events raises one event, which makes
// each fence that is still there take its event's value. the event and its wait last as long as the process: a
// notification Metal keeps for a value a fence never gets, or for a fence that is gone, costs no handle or wait, and
// sets nothing else
class Watcher {
public:
  HANDLE reached = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  static Watcher &
  Get() {
    static Watcher *watcher = new Watcher;
    return *watcher;
  }

  using Watches = std::list<std::weak_ptr<Completion>>;

  Watches::iterator
  Watch(std::weak_ptr<Completion> completion) {
    std::lock_guard lock(mutex_);
    return watched_.emplace(watched_.end(), std::move(completion));
  }

  void
  Unwatch(Watches::iterator position) {
    std::lock_guard lock(mutex_);
    watched_.erase(position);
  }

private:
  mullion::mutex mutex_;
  Watches watched_;

  Watcher() {
    auto wait = CreateThreadpoolWait(
        [](PTP_CALLBACK_INSTANCE, void *context, PTP_WAIT wait, TP_WAIT_RESULT) CALLBACK {
          static_cast<Watcher *>(context)->Look(wait);
        },
        this, nullptr
    );
    SetThreadpoolWait(wait, reached, nullptr);
  }

  void Look(PTP_WAIT wait);
};

// a shared fence's value is its event's, which the devices it is shared with signal too. Metal's events only rise, so
// a shared fence is not set back
struct Completion : Reached, std::enable_shared_from_this<Completion> {
  WMT::Reference<WMT::SharedEvent> event;
  obj_handle_t listener = NULL_OBJECT_HANDLE;
  // the values Metal notifies the watcher of, of those the event did not have when last asked; under Reached's lock,
  // which CheckOrWatch runs under
  std::set<uint64_t> notified;
  std::optional<Watcher::Watches::iterator> watch;

  ~Completion() override {
    if (watch)
      Watcher::Get().Unwatch(*watch);
  }

  // the event's value, once it is past this object's
  void
  Look() {
    uint64_t signaled = event.signaledValue();
    if (signaled > value)
      Reach(signaled);
  }

  bool
  CheckOrWatch(uint64_t expected) override {
    auto signaled = event.signaledValue();
    if (expected <= signaled)
      return true;
    std::erase_if(notified, [&](uint64_t notifying) { return notifying <= signaled; });
    if (!notified.insert(expected).second)
      return false;
    auto &watcher = Watcher::Get();
    if (!watch)
      watch = watcher.Watch(weak_from_this());
    // the watcher keeps its event open for the life of the process
    MTLSharedEvent_setWin32EventAtValue(event.handle, listener, watcher.reached, expected, false);
    return false;
  }
};

void
Watcher::Look(PTP_WAIT wait) {
  // set again first: a notification that comes while the fences are looked at has them looked at again
  SetThreadpoolWait(wait, reached, nullptr);
  std::vector<std::shared_ptr<Completion>> live;
  {
    std::lock_guard<mullion::mutex> lock(mutex_);
    // only the completion removes its entry. the last reference can go while this lock is held.
    live.reserve(watched_.size());
    for (auto &watched : watched_)
      if (auto completion = watched.lock())
        live.push_back(std::move(completion));
  }
  for (auto &completion : live)
    completion->Look();
}

class MTLD3D12FenceImpl : public MTLD3D12DeviceChild<MTLD3D12Fence> {
  D3D12_FENCE_FLAGS flags_;
  Completion *shared_ = nullptr; // owned by completion
  // the registered name of a shared fence's mach port, which its handles carry; empty for a fence that is not shared
  char mach_port_name_[54] = {};

public:
  MTLD3D12FenceImpl(
      MTLD3D12Device *pDevice, D3D12_FENCE_FLAGS flags, WMT::Reference<WMT::SharedEvent> &&event = {},
      const char (&mach_port_name)[54] = {}
  ) :
      MTLD3D12DeviceChild<MTLD3D12Fence>(pDevice),
      flags_(flags) {
    memcpy(mach_port_name_, mach_port_name, sizeof(mach_port_name_));
    if (event || (flags & (D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER))) {
      auto shared = std::make_shared<Completion>();
      shared->event = std::move(event);
      shared_ = shared.get();
      completion = std::move(shared);
    } else {
      completion = std::make_shared<Reached>();
    }
  }

  ~MTLD3D12FenceImpl() {
    std::lock_guard lock(device_->fences.mutex);
    device_->fences.values.erase(completion);
  }

  // a removed device has reached every fence it has (LoseDevice)
  HRESULT
  Initialize(UINT64 InitialValue) {
    if (shared_ && !(shared_->listener = device_->shared_events.Get()))
      return E_OUTOFMEMORY;
    if (shared_ && !shared_->event) {
      auto &event = shared_->event;
      if (!(event = device_->GetMTLDevice().newSharedEvent()))
        return E_OUTOFMEMORY;
      event.signalValue(InitialValue);
      if (!shareEvent(event, mach_port_name_))
        return E_FAIL;
    }
    // an opened fence has the value of the fence it opens, a created one its initial value
    completion->value = shared_ ? shared_->event.signaledValue() : InitialValue;
    std::lock_guard lock(device_->fences.mutex);
    if (FAILED(device_->RemovedReason()))
      return DXGI_ERROR_DEVICE_REMOVED;
    device_->fences.values.insert(completion);
    return S_OK;
  }

  void
  Signaled(uint64_t Value) override {
    // first the event, which GetCompletedValue reads: a thread Reach wakes may ask at once
    if (shared_)
      shared_->event.signalValue(Value);
    completion->Reach(Value);
  }

  HRESULT
  CreateSharedHandle(const SECURITY_ATTRIBUTES *attributes, const WCHAR *name, HANDLE *handle) override {
    return mach_port_name_[0] ? shareHandle(shared_->event, mach_port_name_, attributes, name, handle) : E_INVALIDARG;
  }

  ULONG STDMETHODCALLTYPE
  Release() {
    uint32_t refCount = --m_refCount;
    if (!refCount) {
      // pending signals keep the object alive after the last public release has unblocked its waiters
      completion->Reach(UINT64_MAX);
      ReleasePrivate();
    }
    return refCount;
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    return QueryObject<MTLD3D12DeviceChild, ID3D12Fence1, ID3D12Pageable, ID3D12Fence>(
        this, "ID3D12Fence", riid, ppvObject
    );
  }

  UINT64 STDMETHODCALLTYPE
  GetCompletedValue() {
    // "if the device has been removed, the return value will be UINT64_MAX" (ID3D12Fence::GetCompletedValue)
    if (FAILED(device_->RemovedReason()))
      return UINT64_MAX;
    return shared_ ? shared_->event.signaledValue() : completion->value.load();
  }

  HRESULT STDMETHODCALLTYPE
  SetEventOnCompletion(UINT64 Value, HANDLE Event) {
    if (Logger::logLevel() == LogLevel::Trace)
      TRACE("fence ", this, " at ", completion->value.load(), ": thread ", GetCurrentThreadId(),
            Event ? " sets an event at " : " waits for ", Value);
    if (!Event) {
      auto began = diag::profile ? diag::Now() : 0;
      // the last public release wakes the waiter and can destroy the fence before it resumes
      auto pending = completion;
      pending->Wait(Value);
      if (began)
        diag::Waited("fence", began, GetCurrentThreadId());
    } else if (diag::profile) {
      completion->Expect(Value, [Event, began = diag::Now(), thread = GetCurrentThreadId()] {
        diag::Waited("fence", began, thread);
        SetEvent(Event);
      });
    } else {
      completion->Expect(Value, [Event] { SetEvent(Event); });
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE
  Signal(UINT64 Value) {
    if (Logger::logLevel() == LogLevel::Trace)
      TRACE("fence ", this, " signaled to ", Value, " by thread ", GetCurrentThreadId());
    {
      // the value may be lower than a queue's signal gave: the GPU no longer says when it is there, nor which Signal
      // is the first to reach a value
      std::lock_guard<mullion::mutex> lock(following_mutex);
      following.clear();
      openers.clear();
    }
    Signaled(Value);
    return S_OK;
  }

  D3D12_FENCE_FLAGS STDMETHODCALLTYPE
  GetCreationFlags() {
    return flags_;
  }
};

HRESULT
CreateFence(MTLD3D12Device *pDevice, UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid, void **ppFence) {
  InitReturnPtr(ppFence);
  auto fence = Com(new MTLD3D12FenceImpl(pDevice, Flags));
  HRESULT hr = fence->Initialize(InitialValue);
  if (FAILED(hr))
    return hr;
  if (!ppFence)
    return S_FALSE;
  return fence->QueryInterface(riid, ppFence);
}

HRESULT
OpenFence(
    MTLD3D12Device *pDevice, WMT::Reference<WMT::SharedEvent> &&Event, const char (&MachPortName)[54], REFIID riid,
    void **ppFence
) {
  if (!Event)
    return E_INVALIDARG;
  auto fence = Com(new MTLD3D12FenceImpl(pDevice, D3D12_FENCE_FLAG_SHARED, std::move(Event), MachPortName));
  if (HRESULT hr = fence->Initialize(0); FAILED(hr))
    return hr;
  if (!ppFence)
    return S_FALSE;
  return fence->QueryInterface(riid, ppFence);
}

}; // namespace mullion