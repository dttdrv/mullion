// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include "mullion_async_ring.hpp"
#include "mullion_presenter.hpp"
#include <concepts>
#include <functional>
#include <unordered_map>

namespace mullion {

bool AsyncPresentEnabled();

class AsyncPresenter final : public RcObject<AsyncPresenter> {
public:
  using Residency = std::function<void(WMT::Texture, bool)>;

  explicit AsyncPresenter(Rc<Presenter> presenter, Residency residency = {});
  ~AsyncPresenter();

  bool isAsyncEligible(double after, const Presenter::PresentState &state, bool occluded) const;

  // a cancelled producer releases its reservation without advancing the GPU timeline
  class Slot : public AsyncPresentRing::Slot {
    friend class AsyncPresenter;
    Rc<AsyncPresenter> owner_;

    Slot(AsyncPresenter *owner, AsyncPresentRing::Slot slot, WMT::Texture texture) :
        AsyncPresentRing::Slot(slot), owner_(owner), texture(texture) {}

  public:
    WMT::Texture texture;
    Slot(Slot &&) = default;
    ~Slot() {
      if (owner_)
        owner_->abortSlot(*this);
    }
    template <typename Queue>
    void
    publish(WMT::Reference<Queue> &queue) {
      if constexpr (std::same_as<Queue, WMT::MTL4CommandQueue>)
        queue.signalEvent(owner_->ready_event_, ready_serial);
      owner_->publishSlot(*this);
      owner_ = nullptr;
    }
  };

  static bool
  committed(WMTCommandBufferStatus status) {
    return status >= WMTCommandBufferStatusCommitted && status <= WMTCommandBufferStatusCompleted;
  }

  using Write = std::optional<Slot>;

  // Metal 3 signals ready_serial on the writing buffer, Metal 4 on the queue after its commit
  Write acquireSlot(const Presenter::PresentState &state);
  WMT::SharedEvent
  readyEvent() const {
    return ready_event_;
  }
  void syncBarrier();

private:
  void publishSlot(const Slot &slot);
  void abortSlot(const Slot &slot);
  enum class PresentStatus { Committed, Retry, Drop };

  void drain(std::unique_lock<mutex> &layer, unsigned count);
  bool rebuild(const WMTLayerProps &props, std::unique_lock<mutex> &layer);
  void releaseTextures();
  WMT::RenderPipelineState pipeline(WMTPixelFormat format);
  void run();
  PresentStatus present(AsyncPresentRing::Slot &slot, bool &logged_error);

  Rc<Presenter> presenter_;
  Residency residency_;
  WMT::Reference<WMT::CommandQueue> queue_;
  WMT::Reference<WMT::SharedEvent> ready_event_, done_event_;
  std::unordered_map<WMTPixelFormat, WMT::Reference<WMT::RenderPipelineState>> pipelines_;
  WMT::RenderPipelineState copy_pipeline_;

  struct Frame {
    WMT::Reference<WMT::Texture> texture;
    WMTLayerProps props{};
    WMTColorSpace colorspace{};
  };
  std::array<Frame, kAsyncRingSlots> frames_;
  WMTTextureInfo info_{};

  // layer_mu_ before ring_mu_. a barrier closes admission while both locks are dropped for GPU waits.
  // the worker needs only ring_mu_ and pins its frame through commit with in_flight_present_
  mutex layer_mu_;
  condition_variable layer_cv_;
  bool barrier_ = false;
  bool writing_ = false;
  bool disabled_ = false;
  bool drain_timed_out_ = false;
  uint64_t last_ready_ = 0;

  mutex ring_mu_;
  condition_variable ring_cv_;
  AsyncPresentRing ring_;
  bool in_flight_present_ = false;
  bool stopping_ = false;
  uint64_t published_ = 0;
  uint64_t last_done_ = 0;
  thread worker_;
};

} // namespace mullion
