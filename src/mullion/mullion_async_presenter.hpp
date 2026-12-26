// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include "mullion_async_ring.hpp"
#include "mullion_presenter.hpp"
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

  struct Slot : AsyncPresentRing::Slot {
    WMT::Texture texture;
  };

  // one ordered producer. the texture is borrowed until publish or abort. signal ready_serial after the write
  // (Metal 3 command buffer or Metal 4 queue) before publishing. abort only an unsubmitted write
  std::optional<Slot> acquireSlot(const Presenter::PresentState &state);
  WMT::SharedEvent
  readyEvent() const {
    return ready_event_;
  }
  void publishSlot(const Slot &slot);
  void abortSlot(const Slot &slot);
  void syncBarrier();

private:
  enum class PresentStatus { Committed, Retry, Drop };

  void drain(std::unique_lock<mutex> &layer, unsigned count);
  bool rebuild(const WMTLayerProps &props, std::unique_lock<mutex> &layer);
  void releaseTextures();
  WMT::RenderPipelineState pipeline(WMTPixelFormat format);
  void run();
  PresentStatus present(const AsyncPresentRing::Slot &slot, bool &logged_error);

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
