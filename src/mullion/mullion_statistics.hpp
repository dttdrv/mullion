#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>

namespace mullion {

using clock = std::chrono::high_resolution_clock;

#ifdef MULLION_DEBUG
struct RecordingStatistics {
  clock::duration sync_interval{};
  clock::duration commit_interval{};
  clock::duration present_latency_interval{};
  uint32_t sync_count = 0;
  uint32_t event_stall = 0;
  uint32_t latency = 0;
};

enum class ScalerType { None, Spatial, Temporal };

struct ScalerInfo {
  ScalerType type = ScalerType::None;
  uint32_t input_width, input_height, output_width, output_height;
  bool auto_exposure, motion_vector_highres;
};
#endif

struct FrameStatistics {
  uint32_t render_pass_count = 0;
  uint32_t render_pass_optimized = 0;
#ifdef MULLION_DEBUG
  RecordingStatistics recording;
  uint32_t command_buffer_count = 0;
  uint32_t clear_pass_count = 0;
  uint32_t clear_pass_optimized = 0;
  clock::duration encode_prepare_interval{};
  clock::duration encode_flush_interval{};
  clock::duration drawable_blocking_interval{};
  ScalerInfo last_scaler_info{};
#endif
};

#ifdef MULLION_DEBUG
// only completed frames enter the HUD. the encoder owns both the history and its current frame.
class FrameHistory {
  std::array<FrameStatistics, 15> frames_{};
  size_t next_ = 0, count_ = 0;

public:
  void push(const FrameStatistics &frame) {
    frames_[next_] = frame;
    next_ = (next_ + 1) % frames_.size();
    count_ = std::min(count_ + 1, frames_.size());
  }

  const FrameStatistics &last() const {
    return frames_[(next_ + frames_.size() - 1) % frames_.size()];
  }

  struct Summary {
    clock::duration commit{}, sync{}, latency{}, prepare{}, flush{}, drawable{}, max_commit{};
    uint32_t max_stalls = 0;
  };

  Summary summary() const {
    Summary result;
    for (size_t i = 0; i < count_; ++i) {
      auto &frame = frames_[i];
      result.commit += frame.recording.commit_interval;
      result.sync += frame.recording.sync_interval;
      result.latency += frame.recording.present_latency_interval;
      result.prepare += frame.encode_prepare_interval;
      result.flush += frame.encode_flush_interval;
      result.drawable += frame.drawable_blocking_interval;
      result.max_commit = std::max(result.max_commit, frame.recording.commit_interval);
      result.max_stalls = std::max(result.max_stalls, frame.recording.event_stall);
    }
    if (count_) {
      result.commit /= count_;
      result.sync /= count_;
      result.latency /= count_;
      result.prepare /= count_;
      result.flush /= count_;
      result.drawable /= count_;
    }
    return result;
  }
};
#endif

} // namespace mullion