#pragma once

#include "com/com_guid.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "dxgi_interfaces.h"
#include "thread.hpp"
#include <chrono>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <variant>

namespace mullion {

// the HWND reservation must outlive the factory call and cover both frontends (CreateSwapChainForHwnd, Remarks).
class FlipWindow final : public ComObjectWithInitialRef<IMTLWindowReservation> {
  inline static mullion::mutex mutex_;
  inline static mullion::condition_variable freed_;
  struct Active {};
  struct Retiring {};
  using Pending = std::reference_wrapper<IMTLDXGISwapChain>;
  inline static std::unordered_map<HWND, std::variant<Active, Pending, Retiring>> windows_;
  HWND window_ = nullptr;

  // nextDrawable, which a held present may wait in, gives up after a second
  static constexpr std::chrono::seconds kReleasedWait{3};
  // a queue that waits this long for a fence may wait for the thread that asks for the window (as in PresentFrame). not
  // at once: the queues of ResizeBuffers1 wait for each other, and another thread may be about to signal
  static constexpr std::chrono::milliseconds kFenceWait{50};
  static constexpr std::chrono::milliseconds kPoll{4};

  FlipWindow() = default;

public:
  ~FlipWindow() override {
    if (window_) {
      std::lock_guard lock(mutex_);
      windows_.erase(window_);
      freed_.notify_all();
    }
  }

  void STDMETHODCALLTYPE
  Released(IMTLDXGISwapChain *swapchain) final {
    std::lock_guard lock(mutex_);
    auto &owner = windows_.at(window_);
    // the destructor clears the borrowed chain before it drops any queue.
    if (!swapchain)
      owner = Retiring{};
    else if (std::holds_alternative<Active>(owner))
      owner = std::ref(*swapchain);
  }

  // the window for a new swap chain, null where another has it. a chain the application has released may still be kept
  // by a present its queue has not run yet (Wine's test_swapchain_present_count replaces a chain so, on Windows): the
  // window is free after that present, whatever else the queue has to do
  static Com<FlipWindow>
  Take(HWND window) {
    Com<FlipWindow> taken;
    std::unique_lock<mullion::mutex> lock(mutex_);
    const auto began = std::chrono::steady_clock::now();
    auto running = began;
    for (;;) {
      auto entry = windows_.find(window);
      if (entry == windows_.end()) {
        taken = Com<FlipWindow>::transfer(new FlipWindow);
        windows_.try_emplace(window);
        taken->window_ = window;
        return taken;
      }
      const auto now = std::chrono::steady_clock::now();
      if (std::holds_alternative<Active>(entry->second) || now - began >= kReleasedWait)
        return nullptr;
      if (auto *pending = std::get_if<Pending>(&entry->second)) {
        if (!pending->get().HoldsWork())
          running = now;
        else if (now - running >= kFenceWait)
          return nullptr;
        freed_.wait_for(lock, kPoll);
      } else {
        freed_.wait_for(lock, kReleasedWait - (now - began));
      }
    }
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **object) final {
    InitReturnPtr(object);
    if (!object)
      return E_POINTER;
    if (riid != __uuidof(IUnknown) && riid != __uuidof(IMTLWindowReservation))
      return E_NOINTERFACE;
    *object = ref(this);
    return S_OK;
  }
};

} // namespace mullion
