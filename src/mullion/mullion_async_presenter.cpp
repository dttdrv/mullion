// SPDX-License-Identifier: LGPL-2.1-or-later
#include "mullion_async_presenter.hpp"
#include "config/config.hpp"
#include "mullion_qos.hpp"
#include "util_env.hpp"
#include "util_win32_compat.h"
#include <chrono>
#include <cmath>

namespace mullion {

bool
AsyncPresentEnabled() {
  auto value = env::getEnvVar("MULLION_ASYNC_PRESENT");
  if (value == "1" || value == "0")
    return value == "1";
  return Config::getInstance().getOption<bool>("dxgi.asyncPresent", false);
}

AsyncPresenter::AsyncPresenter(Rc<Presenter> presenter, Residency residency) :
    presenter_(std::move(presenter)),
    residency_(std::move(residency)) {}

AsyncPresenter::~AsyncPresenter() {
  syncBarrier();
  if (worker_.joinable()) {
    {
      std::lock_guard lock(ring_mu_);
      stopping_ = true;
    }
    ring_cv_.notify_one();
    worker_.join();
  }
  releaseTextures();
}

bool
AsyncPresenter::isAsyncEligible(double after, const Presenter::PresentState &state, bool occluded) const {
  static const bool capture_enabled = env::getEnvVar("MTL_CAPTURE_ENABLED") == "1";
  const auto &props = state.layer_props;
  // a fractional layer size has no exact texture counterpart
  auto dimension = [](double size) {
    return size >= 1 && size <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && size == std::floor(size);
  };
  return after == 0.0 && !occluded && !capture_enabled && presenter_->hasLayer() && dimension(props.drawable_width) &&
         dimension(props.drawable_height);
}

WMT::RenderPipelineState
AsyncPresenter::pipeline(WMTPixelFormat format) {
  auto &cached = pipelines_[format];
  if (cached)
    return cached;

  auto pool = WMT::MakeAutoreleasePool();
  // the producer has already applied the swap chain transform, gamma, HDR and format conversions
  uint32_t on = true, off = false;
  WMTConstMemoryPointer enabled{}, disabled{};
  enabled.set(&on);
  disabled.set(&off);
  const WMTFunctionConstant constants[] = {
      {enabled, WMTDataTypeBool, kPresentFCIndex_BackbufferSizeMatched, 0},
      {disabled, WMTDataTypeBool, kPresentFCIndex_HDRPQ, 0},
      {disabled, WMTDataTypeBool, kPresentFCIndex_WithHDRMetadata, 0},
      {disabled, WMTDataTypeBool, kPresentFCIndex_BackbufferIsSRGB, 0},
      {disabled, WMTDataTypeBool, kPresentFCIndex_BackbufferIsMS, 0},
      {disabled, WMTDataTypeBool, kPresentFCIndex_GammaEnabled, 0},
      {disabled, WMTDataTypeBool, kPresentFCIndex_BackbufferIsXRBias, 0},
  };
  auto library = presenter_->library().getLibrary();
  WMT::Reference<WMT::Error> error;
  auto vertex = library.newFunction("vs_present_quad");
  auto fragment = library.newFunctionWithConstants("fs_present_quad", constants, std::size(constants), error);
  if (vertex && fragment) {
    WMTRenderPipelineInfo info;
    WMT::InitializeRenderPipelineInfo(info);
    info.colors[0].pixel_format = format;
    info.vertex_function = vertex;
    info.fragment_function = fragment;
    cached = presenter_->device().newRenderPipelineState(info, error);
  }
  if (!cached)
    WARN("async present pipeline failed: ", error ? error.description().getUTF8String() : "no pipeline");
  return cached;
}

void
AsyncPresenter::releaseTextures() {
  info_ = {};
  for (auto &frame : frames_) {
    // after a timeout the GPU may still need the Metal 4 residency set to cover these textures
    if (frame.texture && residency_ && !drain_timed_out_)
      residency_(frame.texture, false);
    frame.texture = nullptr;
  }
}

bool
AsyncPresenter::rebuild(const WMTLayerProps &props, std::unique_lock<mutex> &layer) {
  auto device = presenter_->device();
  WMTTextureInfo info{};
  info.type = WMTTextureType2D;
  info.pixel_format = props.pixel_format;
  info.width = uint32_t(props.drawable_width);
  info.height = uint32_t(props.drawable_height);
  info.depth = info.array_length = info.mipmap_level_count = info.sample_count = 1;
  info.options = WMTResourceStorageModePrivate;
  info.usage = WMTTextureUsage(WMTTextureUsageRenderTarget | WMTTextureUsageShaderRead);
  auto count =
      ChooseAsyncRingSlotCount(device.heapTextureSizeAndAlign(info).size, device.recommendedMaxWorkingSetSize());
  drain(layer, count);
  if (disabled_)
    return false;

  releaseTextures();
  if (!worker_.joinable()) {
    queue_ = device.newCommandQueue(64);
    ready_event_ = device.newSharedEvent();
    done_event_ = device.newSharedEvent();
    if (!queue_ || !ready_event_ || !done_event_) {
      WARN("could not create the async present queue or events");
      return false;
    }
    try {
      worker_ = thread([this] { run(); });
    } catch (const MTLD3DError &error) {
      ERR("async present: ", error.what());
      return false;
    }
  }
  copy_pipeline_ = pipeline(info.pixel_format);
  if (!copy_pipeline_)
    return false;
  for (unsigned i = 0; i < count; i++) {
    auto &texture = frames_[i].texture;
    texture = device.newTexture(info);
    if (!texture) {
      WARN("could not allocate ", count, " async present textures of size ", info.width, "x", info.height);
      releaseTextures();
      return false;
    }
    if (residency_)
      residency_(texture, true);
  }
  info_ = info;
  return true;
}

std::optional<AsyncPresenter::Slot>
AsyncPresenter::acquireSlot(const Presenter::PresentState &state) {
  std::unique_lock layer(layer_mu_);
  layer_cv_.wait(layer, [this] { return !barrier_ && !writing_; });
  if (disabled_)
    return {};
  const auto &props = state.layer_props;
  if (props.drawable_width != info_.width || props.drawable_height != info_.height ||
      props.pixel_format != info_.pixel_format) {
    if (!rebuild(props, layer))
      return {};
  }
  std::unique_lock lock(ring_mu_);
  auto take = [&] { return ring_.acquireSlot(ready_event_.signaledValue(), done_event_.signaledValue()); };
  auto slot = take();
  writing_ = true;
  if (!slot) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + 250ms;
    // keep the writer reservation across waits. the worker can claim or cancel a frame during either wait
    while (!slot) {
      auto target = ring_.nextReclaimable();
      auto remaining = ceil<milliseconds>(deadline - steady_clock::now());
      if (remaining <= 0ms || (!target.done_serial && !target.ready_serial)) {
        writing_ = false;
        layer_cv_.notify_all();
        return {};
      }
      lock.unlock();
      layer.unlock();
      // a newer frame can supersede a ready frame while the worker waits for a drawable
      if (target.ready_serial)
        ready_event_.waitUntilSignaledValue(target.ready_serial, std::min(remaining, 5ms).count());
      else
        done_event_.waitUntilSignaledValue(target.done_serial, std::min(remaining, 5ms).count());
      layer.lock();
      lock.lock();
      slot = take();
    }
  }
  auto &frame = frames_[slot->index];
  frame.props = props;
  frame.colorspace = state.colorspace;
  slot->present_id = state.present_id;
  return Slot{this, *slot, frame.texture};
}

void
AsyncPresenter::publishSlot(const Slot &slot) {
  std::lock_guard layer(layer_mu_);
  std::lock_guard lock(ring_mu_);
  if (!ring_.publishSlot(slot, slot.present_id))
    return;
  published_++;
  last_ready_ = slot.ready_serial;
  writing_ = false;
  layer_cv_.notify_all();
  ring_cv_.notify_one();
}

void
AsyncPresenter::abortSlot(const Slot &slot) {
  std::lock_guard layer(layer_mu_);
  std::lock_guard lock(ring_mu_);
  if (!ring_.abortSlot(slot))
    return;
  writing_ = false;
  layer_cv_.notify_all();
}

void
AsyncPresenter::syncBarrier() {
  std::unique_lock layer(layer_mu_);
  layer_cv_.wait(layer, [this] { return !barrier_ && !writing_; });
  if (last_ready_)
    drain(layer, 0);
}

void
AsyncPresenter::drain(std::unique_lock<mutex> &layer, unsigned count) {
  std::unique_lock lock(ring_mu_);
  barrier_ = true;
  layer.unlock();
  // discard unclaimed frames before waiting, so no new drawable can be acquired during the drain
  ring_.resetBarrier(count);
  ring_cv_.wait(lock, [this] { return !in_flight_present_; });
  lock.unlock();

  // on timeout either queue may still use the textures
  auto complete = [](WMT::SharedEvent event, uint64_t value) {
    if (!value || event.signaledValue() >= value)
      return true;
    event.waitUntilSignaledValue(value, 2000);
    return event.signaledValue() >= value;
  };
  bool copied = complete(done_event_, last_done_);
  bool rendered = complete(ready_event_, last_ready_);
  layer.lock();
  if (!copied || !rendered) {
    ERR("async present timed out draining GPU work, disabling async presentation");
    disabled_ = true;
    drain_timed_out_ = true;
  }
  last_ready_ = 0;
  barrier_ = false;
  layer_cv_.notify_all();
}

void
AsyncPresenter::run() {
  using namespace std::chrono;
  env::setThreadName("mullion-async-present");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  qos::Render();
  constexpr auto kMinRetryDelay = 16ms;
  constexpr auto kMaxRetryDelay = 250ms;
  auto retry_delay = kMinRetryDelay;
  bool retry_logged = false;
  std::unique_lock lock(ring_mu_);
  while (!stopping_) {
    auto claim = ring_.claimForPresent(ready_event_.signaledValue(), done_event_.signaledValue());
    if (!claim.slot) {
      retry_delay = kMinRetryDelay;
      retry_logged = false;
      if (claim.wait_ready) {
        lock.unlock();
        ready_event_.waitUntilSignaledValue(claim.wait_ready, 5);
        lock.lock();
      } else {
        ring_cv_.wait(lock);
      }
      continue;
    }
    const uint64_t observed = published_;
    in_flight_present_ = true;
    lock.unlock();
    auto status = present(*claim.slot, retry_logged);
    lock.lock();
    if (status == PresentStatus::Committed) {
      last_done_ = claim.slot->done_serial;
      retry_delay = kMinRetryDelay;
      retry_logged = false;
    } else {
      ring_.cancelPresent(*claim.slot, status == PresentStatus::Retry);
    }
    in_flight_present_ = false;
    ring_cv_.notify_all();
    if (status == PresentStatus::Retry && !stopping_) {
      if (ring_cv_.wait_for(lock, retry_delay, [&] { return stopping_ || published_ != observed; })) {
        retry_delay = kMinRetryDelay;
        retry_logged = false;
      } else {
        retry_delay = std::min(retry_delay * 2, kMaxRetryDelay);
      }
    }
  }
}

AsyncPresenter::PresentStatus
AsyncPresenter::present(AsyncPresentRing::Slot &slot, bool &logged_error) {
  if (!presenter_->hasLayer())
    return PresentStatus::Drop;
  auto pool = WMT::MakeAutoreleasePool();
  Presenter::PresentState state{};
  state.layer_props = frames_[slot.index].props;
  state.colorspace = frames_[slot.index].colorspace;
  auto drawable = presenter_->acquireDrawable(state);
  if (!drawable)
    return PresentStatus::Retry;
  {
    std::lock_guard lock(ring_mu_);
    // the ring's frames share their size and format. the drawable was made with the rest of the layer's state
    auto fits = [&](const auto &newer) {
      const auto &[texture, props, colorspace] = frames_[newer.index];
      return props.opaque == state.layer_props.opaque && props.contents_scale == state.layer_props.contents_scale &&
             props.display_sync_enabled == state.layer_props.display_sync_enabled && colorspace == state.colorspace;
    };
    if (!ring_.renewClaim(slot, ready_event_.signaledValue(), done_event_.signaledValue(), fits))
      return PresentStatus::Drop;
  }
  auto target = drawable.texture();
  auto cmdbuf = queue_.commandBuffer();
  if (!cmdbuf || !target) {
    if (!std::exchange(logged_error, true))
      ERR("async present could not obtain a render target or command buffer");
    return PresentStatus::Retry;
  }
  cmdbuf.encodeWaitForEvent(ready_event_, slot.ready_serial);
  RenderPassCommands<CommandModel::Implicit> batch({}, {});
  MullionPresentMetadata metadata{1.0f, 0, 0, MullionPresentation{}};
  if (!EncodePresentPass(
          cmdbuf, target, frames_[slot.index].texture, nullptr, metadata, copy_pipeline_, state.layer_props,
          batch, [](auto) {}, [](auto) {}
      )) {
    if (!std::exchange(logged_error, true))
      ERR("async present could not create a render encoder");
    return PresentStatus::Retry;
  }
  presenter_->schedule(cmdbuf, drawable, slot.present_id, 0);
  cmdbuf.encodeSignalEvent(done_event_, slot.done_serial);
  cmdbuf.commit();
  if (!committed(cmdbuf.status())) {
    if (!std::exchange(logged_error, true))
      ERR("async present could not commit the drawable copy");
    return PresentStatus::Retry;
  }
  return PresentStatus::Committed;
}

} // namespace mullion
