#pragma once

#include "mullion_diag.hpp"
#include "rc/util_rc.hpp"
#include "thread.hpp"
#include <dxgi1_3.h>
#include <variant>

namespace mullion {

// a queued present outlives the swap chain. only an application's waitable object needs a Windows handle.
class FrameLatency final : public RcObject<FrameLatency> {
  struct Pending {
    mullion::mutex lock;
    mullion::condition_variable changed;
    uint64_t count = 0;
  };
  std::variant<HANDLE, Pending> state_;

public:
  static constexpr UINT Default = 3;
  static constexpr UINT WaitableDefault = 1;

  explicit FrameLatency(bool waitable) {
    if (!waitable) {
      state_.emplace<Pending>();
      return;
    }
    auto handle = CreateSemaphore(nullptr, WaitableDefault, DXGI_MAX_SWAP_CHAIN_BUFFERS, nullptr);
    if (!handle)
      throw std::bad_alloc();
    state_ = handle;
  }

  ~FrameLatency() {
    if (auto h = handle()) {
      if (diag::profile)
        diag::LatencyClosed(h);
      CloseHandle(h);
    }
  }

  HANDLE handle() const {
    auto h = std::get_if<HANDLE>(&state_);
    return h ? *h : nullptr;
  }

  template <typename Held>
  bool reserve(bool no_wait, Held held) {
    auto *pending = std::get_if<Pending>(&state_);
    if (!pending)
      return true;
    std::unique_lock lock(pending->lock);
    if (pending->count >= Default) {
      if (no_wait)
        return false;
      // a held queue may need the presenting thread to signal its fence. still count the extra frame until it retires.
      auto began = diag::profile ? diag::Now() : 0;
      for (uint64_t start = GetTickCount64(), held_since = 0;;) {
        pending->changed.wait_for(lock, std::chrono::milliseconds(4));
        if (pending->count < Default)
          break;
        lock.unlock();
        auto now = GetTickCount64();
        held_since = !held() ? 0 : held_since ? held_since : now;
        lock.lock();
        if (pending->count < Default || (held_since && now - held_since >= 50) || now - start >= 1000)
          break;
      }
      if (began)
        diag::Waited("latency", began);
    }
    ++pending->count;
    return true;
  }

  void release() {
    if (auto h = handle()) {
      if (diag::profile)
        diag::LatencyReleased(h);
      ReleaseSemaphore(h, 1, nullptr);
      return;
    }
    auto &pending = std::get<Pending>(state_);
    std::lock_guard lock(pending.lock);
    if (pending.count-- == Default)
      pending.changed.notify_one();
  }
};

} // namespace mullion
